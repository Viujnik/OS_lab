#include "controller.h"

#include "protocol.h"
#include "search.h"

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CONTROL_TIMEOUT_MS 1500
#define EXEC_TIMEOUT_MS 60000
#define POLL_INTERVAL_MS 100

extern char **environ;

typedef struct Node {
    int id;
    pid_t pid;
    struct Node *next;
} Node;

typedef struct Chain {
    /* У каждой ветки своя голова и свой сокет управляющего */
    Node *head;
    void *first_link;
    struct Chain *next;
} Chain;

typedef struct Pending {
    uint64_t serial;
    int target;
    int64_t deadline;
    Chain *chain;
    struct Pending *next;
} Pending;

typedef struct {
    void *context;
    const char *program;
    char directory[32];
    Chain *chains;
    int chain_count;
    zmq_pollitem_t *poll_items;
    int poll_capacity;
    Node *starting;
    Pending *pending;
    uint64_t serial;
} Controller;

typedef enum { COMMAND_LINE, TEXT_LINE, PATTERN_LINE } InputStage;

typedef struct {
    char *line;
    size_t length;
    size_t capacity;
    int invalid_line;
    int done;
    InputStage stage;
    int target;
    char *text;
    size_t text_length;
} Input;

static volatile sig_atomic_t interrupted;

/* Ставит флаг выхода при сигнале, чтобы цикл завершился и обычный код убрал ресурсы */
static void stop_controller(int signal_number)
{
    (void)signal_number;
    interrupted = 1;
}

/* Разбирает целое десятичное число и записывает его через id только при успехе */
int parse_id(const char *text, int *id)
{
    if (text == NULL || *text == '\0') {
        return -1;
    }
    char *end;
    errno = 0;
    long value = strtol(text, &end, 10);
    if (errno == ERANGE || *end != '\0' || value < INT_MIN || value > INT_MAX) {
        return -1;
    }
    *id = (int)value;
    return 0;
}

/* Возвращает монотонное время в миллисекундах для расчёта сроков ожидания */
static int64_t now_ms(void)
{
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return (int64_t)time.tv_sec * 1000 + time.tv_nsec / 1000000;
}

/* Ищет узел по ID во всех ветках и при необходимости возвращает также его цепочку */
static Node *find_node(const Controller *controller, int id, Chain **found_chain)
{
    for (Chain *chain = controller->chains; chain != NULL; chain = chain->next) {
        for (Node *node = chain->head; node != NULL; node = node->next) {
            if (node->id == id) {
                if (found_chain != NULL) {
                    *found_chain = chain;
                }
                return node;
            }
        }
    }
    return NULL;
}

/* Проверяет, есть ли путь по списку от головы до цели с положительным PID у каждого
   узла */
static int path_alive(const Chain *chain, int id)
{
    /* Если перед целью есть убитый процесс, сообщение до неё не дойдёт */
    for (Node *node = chain->head; node != NULL && node->pid > 0;
         node = node->next) {
        if (node->id == id) {
            return 1;
        }
    }
    return 0;
}

/* Забирает из ОС статусы завершённых процессов и помечает их записи через pid = 0 */
static void reap_children(Controller *controller)
{
    pid_t pid;
    while ((pid = waitpid(-1, NULL, WNOHANG)) > 0) {
        if (controller->starting != NULL && controller->starting->pid == pid) {
            controller->starting->pid = 0;
            continue;
        }
        for (Chain *chain = controller->chains; chain != NULL; chain = chain->next) {
            for (Node *node = chain->head; node != NULL; node = node->next) {
                if (node->pid == pid) {
                    node->pid = 0;
                    break;
                }
            }
        }
    }
}

/* Убирает из списка запросы с истёкшим сроком или оборванным путём и печатает ошибки */
static void discard_expired(Controller *controller)
{
    reap_children(controller);
    int64_t now = now_ms();
    Pending **link = &controller->pending;
    while (*link != NULL) {
        Pending *pending = *link;
        if (now >= pending->deadline || !path_alive(pending->chain, pending->target)) {
            printf("Error:%d: Node is unavailable\n", pending->target);
            *link = pending->next;
            free(pending);
        } else {
            link = &pending->next;
        }
    }
}

/* Находит ожидаемый EXEC по номеру serial, печатает его результат и удаляет запись */
static void print_exec_reply(Controller *controller, Packet *packet)
{
    Pending **link = &controller->pending;
    while (*link != NULL && (*link)->serial != packet->header.serial) {
        link = &(*link)->next;
    }
    if (*link == NULL) {
        return;
    }
    Pending *pending = *link;
    *link = pending->next;
    int id = pending->target;
    if (packet->header.type == OK) {
        printf("Ok:%d:", id);
        fwrite(packet_data(packet), 1, packet_size(packet), stdout);
        putchar('\n');
    } else if (packet->header.type == UNAVAILABLE) {
        printf("Error:%d: Node is unavailable\n", id);
    } else {
        printf("Error:%d: Search failed\n", id);
    }
    free(pending);
}

/* Читает кадр, возвращает статус ожидаемой служебной команды или печатает ответ на
   EXEC */
static int read_reply(Controller *controller, void *socket, uint64_t serial)
{
    Packet packet;
    if (receive_packet(socket, NULL, &packet) < 0) {
        return -1;
    }
    int result = -1;
    if (packet.header.serial == serial) {
        result = packet.header.type;
    } else {
        print_exec_reply(controller, &packet);
    }
    close_packet(&packet);
    return result;
}

/* Увеличивает массив для опроса сокетов и ввода, сохраняя старый при ошибке realloc */
static int reserve_poll_items(Controller *controller, int count)
{
    if (count <= controller->poll_capacity) {
        return 0;
    }
    int capacity = controller->poll_capacity <= INT_MAX / 2 ? controller->poll_capacity * 2 : count;
    if (capacity < count) {
        capacity = count;
    }
    zmq_pollitem_t *items = realloc(controller->poll_items, (size_t)capacity * sizeof *items);
    if (items == NULL) {
        return -1;
    }
    controller->poll_items = items;
    controller->poll_capacity = capacity;
    return 0;
}

/* Резервирует место для нового сокета в опросе и добавляет пустую цепочку в список */
static Chain *add_chain(Controller *controller)
{
    /* Один элемент для stdin, остальные для сокетов отдельных цепочек */
    if (controller->chain_count > INT_MAX - 2 ||
        reserve_poll_items(controller, controller->chain_count + 2) < 0) {
        return NULL;
    }
    Chain *chain = calloc(1, sizeof *chain);
    if (chain != NULL) {
        chain->next = controller->chains;
        controller->chains = chain;
        ++controller->chain_count;
    }
    return chain;
}

/* Убирает цепочку из списка, закрывает её первый сокет и освобождает запись */
static void drop_chain(Controller *controller, Chain *chain)
{
    Chain **position = &controller->chains;
    while (*position != chain) {
        position = &(*position)->next;
    }
    *position = chain->next;
    close_socket(chain->first_link);
    free(chain);
    --controller->chain_count;
}

/* Ожидает ответы всех цепочек и по запросу ввод, возвращает готовность ввода или
   ошибку */
static int poll_controller(Controller *controller, int watch_input, long timeout,
                           uint64_t serial, int *response)
{
    zmq_pollitem_t *items = controller->poll_items;
    int count = 0;
    if (watch_input) {
        items[count++] = (zmq_pollitem_t){.fd = STDIN_FILENO, .events = ZMQ_POLLIN};
    }
    for (Chain *chain = controller->chains; chain != NULL; chain = chain->next) {
        if (chain->first_link != NULL) {
            items[count++] = (zmq_pollitem_t){.socket = chain->first_link, .events = ZMQ_POLLIN};
        }
    }
    if (zmq_poll(items, count, timeout) < 0) {
        return -1;
    }
    for (int index = watch_input; index < count; ++index) {
        if (items[index].revents & ZMQ_POLLIN) {
            int result = read_reply(controller, items[index].socket, serial);
            if (result >= 0 && response != NULL) {
                *response = result;
            }
        }
    }
    return watch_input && (items[0].revents & (ZMQ_POLLIN | ZMQ_POLLERR));
}

/* Отправляет служебную команду и ждёт её serial до срока, параллельно читая ответы
   EXEC */
static MessageType call_node(Controller *controller, Chain *chain, int id,
                             MessageType type, int value)
{
    Header request = {.serial = ++controller->serial, .type = type,
                      .target = id, .value = value};
    if (send_packet(chain->first_link, NULL, request, NULL, 0) < 0) {
        return UNAVAILABLE;
    }

    int64_t deadline = now_ms() + CONTROL_TIMEOUT_MS;
    while (!interrupted) {
        int64_t remaining = deadline - now_ms();
        if (remaining <= 0) {
            break;
        }
        long timeout = remaining < POLL_INTERVAL_MS ? (long)remaining : POLL_INTERVAL_MS;
        int response = -1;
        poll_controller(controller, 0, timeout, request.serial, &response);
        if (response >= 0) {
            return (MessageType)response;
        }
        discard_expired(controller);
        Node *starting = controller->starting;
        int node_alive = starting != NULL && starting->id == id ? starting->pid > 0
                                                               : path_alive(chain, id);
        if (!node_alive) {
            break;
        }
    }
    return UNAVAILABLE;
}

/* Проверяет, остался ли незавершённый EXEC в заданной цепочке или во всех при NULL */
static int has_pending(const Controller *controller, const Chain *chain)
{
    for (Pending *pending = controller->pending; pending != NULL; pending = pending->next) {
        if (chain == NULL || pending->chain == chain) {
            return 1;
        }
    }
    return 0;
}

/* Дожидается ответов выбранной цепочки или истечения их срока перед сменой связей */
static void drain_searches(Controller *controller, const Chain *chain)
{
    /* Ответы идут назад по той же ветке, поэтому сначала ждём её поиски */
    while (!interrupted && has_pending(controller, chain)) {
        poll_controller(controller, 0, POLL_INTERVAL_MS, 0, NULL);
        discard_expired(controller);
    }
}

/* Переключает реальный сокет родителя, через SET_NEXT у Worker или напрямую у
   Controller */
static MessageType set_successor(Controller *controller, Chain *chain, Node *parent, Node *next)
{
    int next_id = next == NULL ? CONTROLLER_ID : next->id;
    if (parent != NULL) {
        return call_node(controller, chain, parent->id, SET_NEXT, next_id);
    }

    void *link = NULL;
    if (next != NULL) {
        link = open_link(controller->context, controller->directory, CONTROLLER_ID, next_id);
        if (link == NULL) {
            return FAILED;
        }
    }
    close_socket(chain->first_link);
    chain->first_link = link;
    return OK;
}

/* Завершает дочерний процесс по PID, забирает его статус и удаляет файл IPC-сокета */
static void stop_node(const Controller *controller, Node *node)
{
    if (node->pid > 0) {
        /* SIGKILL завершает и процесс, приостановленный через SIGSTOP */
        kill(node->pid, SIGKILL);
        while (waitpid(node->pid, NULL, 0) < 0 && errno == EINTR) {
        }
        node->pid = 0;
    }
    char endpoint[ENDPOINT_SIZE];
    node_endpoint(endpoint, controller->directory, node->id);
    unlink(endpoint + sizeof("ipc://") - 1);
}

/* Запускает тот же файл с аргументом --worker и записывает полученный от ОС PID */
static int start_node(const Controller *controller, Node *node)
{
    char id[24];
    char next_id[24];
    snprintf(id, sizeof id, "%d", node->id);
    snprintf(next_id, sizeof next_id, "%d",
             node->next == NULL ? CONTROLLER_ID : node->next->id);
    /* Запускаем тот же файл в режиме вычислительного узла */
    char *args[] = {(char *)controller->program, "--worker", (char *)controller->directory,
                    id, next_id, NULL};
    return posix_spawnp(&node->pid, controller->program, NULL, NULL, args, environ);
}

/* Проверяет ID и родителя, запускает процесс и записывает узел в список после ответа
   PING */
static void create_node(Controller *controller, int id, int parent_id)
{
    if (find_node(controller, id, NULL) != NULL) {
        puts("Error: Already exists");
        return;
    }
    Chain *chain = NULL;
    Node *parent = find_node(controller, parent_id, &chain);
    if (parent_id != CONTROLLER_ID && parent == NULL) {
        puts("Error: Parent not found");
        return;
    }
    reap_children(controller);
    if (parent != NULL && (!path_alive(chain, parent_id) ||
                           call_node(controller, chain, parent_id, PING, 0) != OK)) {
        puts("Error: Parent is unavailable");
        return;
    }
    if (parent != NULL) {
        drain_searches(controller, chain);
    }
    if (interrupted) {
        return;
    }

    Node *node = malloc(sizeof *node);
    if (node == NULL) {
        puts("Error: Out of memory");
        return;
    }
    if (parent == NULL) {
        chain = add_chain(controller);
        if (chain == NULL) {
            puts("Error: Out of memory");
            free(node);
            return;
        }
    }
    /* position указывает на сам указатель, который обновим после соединения */
    Node **position = parent == NULL ? &chain->head : &parent->next;
    *node = (Node){.id = id, .next = *position};
    if (start_node(controller, node) != 0) {
        puts("Error: Cannot start node");
        if (parent == NULL) {
            drop_chain(controller, chain);
        }
        free(node);
        return;
    }

    controller->starting = node;
    /* Записываем нового узла в список только после ответа на ping */
    MessageType linked = set_successor(controller, chain, parent, node);
    int reachable = linked == OK && call_node(controller, chain, id, PING, 0) == OK;
    controller->starting = NULL;
    if (!reachable) {
        if (parent == NULL) {
            drop_chain(controller, chain);
        } else if (linked != FAILED) {
            set_successor(controller, chain, parent, *position);
        }
        stop_node(controller, node);
        free(node);
        puts(linked == UNAVAILABLE ? "Error: Parent is unavailable" : "Error: Cannot start node");
        return;
    }
    *position = node;
    printf("Ok: %ld\n", (long)node->pid);
}

/* Дожидается ответов ветки, соединяет родителя с ребёнком узла и завершает удаляемый
   процесс */
static void remove_node(Controller *controller, int id)
{
    Chain *chain;
    Node *node = find_node(controller, id, &chain);
    if (node == NULL) {
        puts("Error: Not found");
        return;
    }

    Node *parent = NULL;
    Node **position = &chain->head;
    while (*position != node) {
        parent = *position;
        position = &parent->next;
    }
    reap_children(controller);
    if (!path_alive(chain, id) || call_node(controller, chain, id, PING, 0) != OK) {
        puts("Error: Node is unavailable");
        return;
    }
    drain_searches(controller, chain);
    if (interrupted) {
        return;
    }

    MessageType linked = set_successor(controller, chain, parent, node->next);
    if (linked != OK) {
        if (linked == UNAVAILABLE) {
            set_successor(controller, chain, parent, node);
        }
        puts(linked == UNAVAILABLE ? "Error: Node is unavailable" : "Error: Cannot reconnect nodes");
        return;
    }
    *position = node->next;
    stop_node(controller, node);
    free(node);
    if (chain->head == NULL) {
        drop_chain(controller, chain);
    }
    puts("Ok");
}

/* Ищет узел, проверяет путь по PID и печатает результат реального обмена PING */
static void ping_node(Controller *controller, int id)
{
    Chain *chain;
    if (find_node(controller, id, &chain) == NULL) {
        puts("Error: Not found");
        return;
    }
    reap_children(controller);
    int available = path_alive(chain, id) && call_node(controller, chain, id, PING, 0) == OK;
    printf("Ok: %d\n", available);
}

/* Собирает кадр с текстом и образцом, отправляет его голове ветки и сохраняет
   ожидание */
static void submit_exec(Controller *controller, const Input *input,
                        const char *pattern, size_t pattern_length)
{
    int id = input->target;
    Chain *chain;
    if (find_node(controller, id, &chain) == NULL) {
        printf("Error:%d: Not found\n", id);
        return;
    }
    reap_children(controller);
    if (!path_alive(chain, id)) {
        printf("Error:%d: Node is unavailable\n", id);
        return;
    }

    Header header = {.serial = ++controller->serial, .type = EXEC,
                     .target = id, .value = (int)input->text_length};
    Pending *pending = malloc(sizeof *pending);
    Packet packet;
    if (pending == NULL || make_packet(&packet, header, input->text_length + pattern_length) < 0) {
        printf("Error:%d: Out of memory\n", id);
        free(pending);
        return;
    }
    memcpy(packet_data(&packet), input->text, input->text_length);
    memcpy(packet_data(&packet) + input->text_length, pattern, pattern_length);
    int sent = forward_packet(chain->first_link, NULL, &packet);
    close_packet(&packet);
    if (sent < 0) {
        printf("Error:%d: Node is unavailable\n", id);
        free(pending);
        return;
    }
    *pending = (Pending){.serial = header.serial, .target = id,
                         .chain = chain,
                         .deadline = now_ms() + EXEC_TIMEOUT_MS, .next = controller->pending};
    controller->pending = pending;
}

/* Проверяет, что каждый байт строки является латинской буквой или цифрой */
static int is_alphanumeric(const char *text, size_t length)
{
    for (size_t i = 0; i < length; ++i) {
        char ch = text[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
              (ch >= '0' && ch <= '9'))) {
            return 0;
        }
    }
    return 1;
}

/* Разбирает слова команды, проверяет аргументы и для exec переключает ввод на текст */
static void handle_command(Controller *controller, Input *input)
{
    char *save;
    char *command = strtok_r(input->line, " \t", &save);
    if (command == NULL) {
        return;
    }
    char *argument = strtok_r(NULL, " \t", &save);
    if (strcmp(command, "exit") == 0 && argument == NULL) {
        input->done = 1;
        return;
    }
    int id;
    if (parse_id(argument, &id) < 0) {
        puts("Error: Invalid command");
        return;
    }
    char *parent_text = strtok_r(NULL, " \t", &save);
    if (strcmp(command, "create") == 0) {
        int parent = CONTROLLER_ID;
        if (id == CONTROLLER_ID || (parent_text != NULL && parse_id(parent_text, &parent) < 0) ||
            strtok_r(NULL, " \t", &save) != NULL) {
            puts("Error: Invalid command");
        } else {
            create_node(controller, id, parent);
        }
    } else if (parent_text != NULL) {
        puts("Error: Invalid command");
    } else if (strcmp(command, "remove") == 0) {
        remove_node(controller, id);
    } else if (strcmp(command, "ping") == 0) {
        ping_node(controller, id);
    } else if (strcmp(command, "exec") == 0) {
        input->target = id;
        input->stage = TEXT_LINE;
    } else {
        puts("Error: Invalid command");
    }
}

/* Обрабатывает завершённую строку по текущей стадии и передаёт поиск после ввода
   образца */
static void finish_line(Controller *controller, Input *input)
{
    if (input->length > 0 && input->line[input->length - 1] == '\r') {
        --input->length;
    }
    if (input->length > MAX_TEXT_LENGTH) {
        input->invalid_line = 1;
    }
    if (input->line != NULL) {
        input->line[input->length] = '\0';
    }

    if (input->stage == TEXT_LINE) {
        if (!input->invalid_line && is_alphanumeric(input->line, input->length)) {
            /* Передаём буфер строки в text и читаем образец в новый буфер */
            input->text = input->line == NULL ? strdup("") : input->line;
            input->text_length = input->length;
            input->line = NULL;
            input->capacity = 0;
        }
        input->stage = PATTERN_LINE;
    } else if (input->stage == PATTERN_LINE) {
        if (input->text == NULL || input->invalid_line || input->length == 0 ||
            !is_alphanumeric(input->line, input->length)) {
            printf("Error:%d: Invalid text or pattern\n", input->target);
        } else {
            submit_exec(controller, input, input->line, input->length);
        }
        free(input->text);
        input->text = NULL;
        input->stage = COMMAND_LINE;
    } else if (input->invalid_line) {
        puts("Error: Invalid command");
    } else if (input->length != 0) {
        handle_command(controller, input);
    }
    input->length = 0;
    input->invalid_line = 0;
}

/* Дописывает кусок строки в растущий буфер или помечает строку испорченной */
static void append_input(Input *input, const char *data, size_t length)
{
    if (input->invalid_line || length == 0) {
        return;
    }
    /* Допускаем один лишний байт для \r в переводе строки CRLF */
    size_t size = input->length + length;
    if (size > MAX_TEXT_LENGTH + 1 || memchr(data, '\0', length) != NULL) {
        input->invalid_line = 1;
        return;
    }
    if (size + 1 > input->capacity) {
        size_t capacity = input->capacity * 2;
        if (capacity < size + 1) {
            capacity = size + 1;
        }
        char *line = realloc(input->line, capacity);
        if (line == NULL) {
            input->invalid_line = 1;
            return;
        }
        input->line = line;
        input->capacity = capacity;
    }
    memcpy(input->line + input->length, data, length);
    input->length = size;
}

/* Читает порцию stdin, выделяет завершённые строки и сохраняет остаток до следующего
   чтения */
static int read_input(Controller *controller, Input *input)
{
    char buffer[8192];
    ssize_t size = read(STDIN_FILENO, buffer, sizeof buffer);
    if (size <= 0) {
        if (size < 0 && (errno == EINTR || errno == EAGAIN)) {
            return 1;
        }
        if (input->length != 0 || input->invalid_line) {
            finish_line(controller, input);
        }
        if (input->stage != COMMAND_LINE) {
            printf("Error:%d: Expected text and pattern\n", input->target);
        }
        return 0;
    }

    const char *start = buffer;
    const char *end = buffer + size;
    while (start < end && !interrupted && !input->done) {
        const char *newline = memchr(start, '\n', (size_t)(end - start));
        const char *line_end = newline == NULL ? end : newline;
        append_input(input, start, (size_t)(line_end - start));
        if (newline == NULL) {
            break;
        }
        finish_line(controller, input);
        start = newline + 1;
    }
    return !input->done;
}

/* Чередует приём ответов, проверку сроков и чтение команд до завершения работы */
static void event_loop(Controller *controller)
{
    Input input = {0};
    while (!interrupted) {
        int input_ready = poll_controller(controller, 1, POLL_INTERVAL_MS, 0, NULL);
        if (input_ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("poll");
            break;
        }
        discard_expired(controller);
        if (input_ready && !read_input(controller, &input)) {
            drain_searches(controller, NULL);
            break;
        }
    }
    free(input.text);
    free(input.line);
}

/* Готовит контекст и каталог, запускает цикл команд и убирает процессы и сокеты при
   выходе */
int run_controller(const char *program)
{
    Controller controller = {.program = program, .directory = "/tmp/lab678.XXXXXX",
                             .context = zmq_ctx_new()};
    if (controller.context == NULL) {
        perror("zmq_ctx_new");
        return 1;
    }
    if (mkdtemp(controller.directory) == NULL) {
        perror("mkdtemp");
        zmq_ctx_term(controller.context);
        return 1;
    }
    if (reserve_poll_items(&controller, 1) < 0) {
        perror("realloc");
        zmq_ctx_term(controller.context);
        rmdir(controller.directory);
        return 1;
    }

    struct sigaction action = {.sa_handler = stop_controller};
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
    setvbuf(stdout, NULL, _IOLBF, 0);
    event_loop(&controller);

    while (controller.pending != NULL) {
        Pending *pending = controller.pending;
        controller.pending = pending->next;
        free(pending);
    }
    while (controller.chains != NULL) {
        Chain *chain = controller.chains;
        while (chain->head != NULL) {
            Node *node = chain->head;
            chain->head = node->next;
            stop_node(&controller, node);
            free(node);
        }
        drop_chain(&controller, chain);
    }
    free(controller.poll_items);
    zmq_ctx_term(controller.context);
    rmdir(controller.directory);
    return 0;
}
