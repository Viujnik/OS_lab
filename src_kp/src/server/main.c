#define _POSIX_C_SOURCE 200809L

#include "server.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define SERVER_SHUTDOWN_ATTEMPTS 100

static volatile sig_atomic_t stop_requested = 0;

// Обработчик сигнала только запрашивает остановку
// Освобождение ресурсов выполняется в основном потоке
static void request_server_shutdown(int signal_number) {
    (void)signal_number;
    stop_requested = 1;
}

// Настраивает корректное завершение по Ctrl+C и SIGTERM
static int install_shutdown_signal_handlers(void) {
    struct sigaction action = {0};

    action.sa_handler = request_server_shutdown;
    sigemptyset(&action.sa_mask);

    if (sigaction(SIGINT, &action, NULL) == -1 ||
        sigaction(SIGTERM, &action, NULL) == -1) {
        return errno;
    }

    return 0;
}

// Поток сервера — открывает историю и общую память, запускает цикл, координирует остановку
int main(void) {
    int result = install_shutdown_signal_handlers();

    if (result != 0) {
        fprintf(stderr, "Signal setup: %s\n", strerror(result));
        return EXIT_FAILURE;
    }

    // Каталог для постоянного хранения переписок
    if (mkdir("data", 0700) == -1 && errno != EEXIST) {
        perror("mkdir");
        return EXIT_FAILURE;
    }

    Server server = SERVER_INITIALIZER;

    result = server_start(&server, "data/messages.dat");

    if (result != 0) {
        fprintf(stderr, "Server start: %s\n", strerror(result));
        return EXIT_FAILURE;
    }

    printf("Server started\n");

    int run_result = server_run(&server, &stop_requested);

    if (run_result != 0) {
        fprintf(stderr, "Server run: %s\n", strerror(run_result));
    }

    printf("Server is stopping...\n");

    int stop_result = server_stop(&server);

    if (stop_result != 0) {
        fprintf(stderr, "Server stop: %s\n", strerror(stop_result));
    }

    // Даём клиентам время завершить потоки и отключить память
    const struct timespec delay = {
        .tv_sec = 0,
        .tv_nsec = 100000000L
    };

    for (int attempt = 0; ; attempt++) {
        result = server_destroy(&server);

        if (result != EBUSY ||
            attempt == SERVER_SHUTDOWN_ATTEMPTS) {
            break;
        }

        nanosleep(&delay, NULL);
    }

    if (result != 0) {
        fprintf(stderr, "Server destroy: %s\n", strerror(result));
        return EXIT_FAILURE;
    }

    printf("Server stopped\n");

    return run_result == 0 && stop_result == 0
        ? EXIT_SUCCESS
        : EXIT_FAILURE;
}
