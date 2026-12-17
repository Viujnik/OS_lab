#define _POSIX_C_SOURCE 200809L

#include "client.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum {
    INPUT_POLL_MS = 100,
    MAX_COMMAND_BYTES = CHAT_MAX_LOGIN_BYTES + CHAT_MAX_MESSAGE_BYTES + 32
};

static volatile sig_atomic_t stop_requested;

static void request_stop(int signal_number) {
    (void)signal_number;
    stop_requested = 1;
}

static void print_help(void) {
    puts("/send <login> <text>      Send a message");
    puts("/history <login>          Show conversation");
    puts("/search <login> <text>    Search conversation");
    puts("/users                    List connected users");
    puts("/help                     Show commands");
    puts("/exit                     Disconnect");
}

// Возвращает true, пока пользователь не запросил выход
// Поток чтения консоли и отправки запросов - разбирает команду и запускает её через client_execute_command
static bool handle_line(Client *client, char *line) {
    size_t length = strlen(line);
    if (length > 0 && line[length - 1] == '\r') {
        line[length - 1] = '\0';
    }

    char *args;
    char *command = strtok_r(line, " \t", &args);
    if (command == NULL) {
        return true;
    }
    args += strspn(args, " \t");

    MessageType type = MSG_INVALID;
    const char *usage = command;
    if (strcmp(command, "/send") == 0) {
        type = CMD_SEND;
        usage = "/send <login> <text>";
    } else if (strcmp(command, "/history") == 0) {
        type = CMD_HISTORY;
        usage = "/history <login>";
    } else if (strcmp(command, "/search") == 0) {
        type = CMD_SEARCH;
        usage = "/search <login> <text>";
    } else if (strcmp(command, "/users") == 0) {
        type = CMD_USERS;
    } else if (strcmp(command, "/help") != 0 && strcmp(command, "/exit") != 0) {
        fprintf(stderr, "Unknown command: %s. Use /help.\n", command);
        return true;
    }

    char *login = NULL;
    const char *text = NULL;
    if (type == CMD_SEND || type == CMD_SEARCH || type == CMD_HISTORY) {
        login = strtok_r(args, " \t", &args);
        args += strspn(args, " \t");
        if (type == CMD_SEND || type == CMD_SEARCH) {
            text = args;
        }
    }

    if ((type != MSG_INVALID && type != CMD_USERS && login == NULL) ||
        (text == NULL ? *args != '\0' : *text == '\0')) {
        fprintf(stderr, "Usage: %s\n", usage);
        return true;
    }

    if (type == MSG_INVALID) {
        if (strcmp(command, "/exit") == 0) {
            return false;
        }
        print_help();
        return true;
    }

    int result = client_execute_command(client, type, login, text);
    if (result != 0 && result != EREMOTEIO && result != ESHUTDOWN) {
        fprintf(stderr, "%s: %s\n", command, strerror(result));
    }
    return true;
}

static void finish_line(Client *client, char *line, size_t length,
                        bool invalid, bool *keep_running) {
    if (invalid) {
        fputs("Input line is too long or contains a NUL byte\n", stderr);
    } else {
        line[length] = '\0';
        *keep_running = handle_line(client, line);
    }
}

// Поток чтения консоли и отправки запросов - ждёт ввод через poll и проверяет, работает ли поток приёма
static int run_client(Client *client) {
    struct pollfd input = { .fd = STDIN_FILENO, .events = POLLIN };
    char chunk[4096];
    char line[MAX_COMMAND_BYTES + 1];
    size_t length = 0;
    bool invalid = false;
    bool keep_running = true;

    while (keep_running && !stop_requested) {
        bool connected;
        int result = client_is_running(client, &connected);
        if (result != 0 || !connected) {
            return result;
        }

        // Периодически проверяем соединение даже без ввода пользователя
        int ready = poll(&input, 1, INPUT_POLL_MS);
        if (ready == -1 && errno != EINTR) {
            return errno;
        }
        if (ready <= 0) {
            continue;
        }
        if (input.revents & POLLNVAL) {
            return EBADF;
        }
        if (input.revents & POLLERR) {
            return EIO;
        }

        ssize_t count = read(input.fd, chunk, sizeof(chunk));
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count < 0) {
            return errno;
        }
        if (count == 0) {
            finish_line(client, line, length, invalid, &keep_running);
            return 0;
        }

        for (ssize_t i = 0; i < count && keep_running && !stop_requested; i++) {
            if (chunk[i] == '\n') {
                finish_line(client, line, length, invalid, &keep_running);
                length = 0;
                invalid = false;
            } else if (chunk[i] == '\0' || length == MAX_COMMAND_BYTES) {
                invalid = true;
            } else if (!invalid) {
                line[length++] = chunk[i];
            }
        }
    }
    return 0;
}

// Поток чтения консоли и отправки запросов - подключается, вызывает run_client и затем client_disconnect
int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "Usage: %s <login>\n", argv[0]);
        return EXIT_FAILURE;
    }
    if (strcmp(argv[1], "--help") == 0) {
        printf("Usage: %s <login>\n", argv[0]);
        print_help();
        return EXIT_SUCCESS;
    }

    struct sigaction action = { .sa_handler = request_stop };
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) == -1 ||
        sigaction(SIGTERM, &action, NULL) == -1) {
        perror("Signal setup");
        return EXIT_FAILURE;
    }

    // Поток приёма выводит ответы сразу, в том числе при перенаправлении вывода
    setvbuf(stdout, NULL, _IOLBF, 0);
    Client client = CLIENT_INITIALIZER;
    int result = client_connect(&client, argv[1]);
    if (result != 0) {
        if (result != EREMOTEIO) {
            fprintf(stderr, "Connect: %s\n", strerror(result));
        }
        return EXIT_FAILURE;
    }

    if (isatty(STDIN_FILENO)) {
        puts("Type /help to see commands");
    }
    result = run_client(&client);
    int disconnect_result = client_disconnect(&client);
    if (result != 0) {
        fprintf(stderr, "Client: %s\n", strerror(result));
    } else if (disconnect_result != 0) {
        fprintf(stderr, "Disconnect: %s\n", strerror(disconnect_result));
    }
    return result == 0 && disconnect_result == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
