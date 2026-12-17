#define _POSIX_C_SOURCE 200809L

#include "server.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define SERVER_QUEUE_WAIT_MS 100
#define SERVER_SEND_RETRIES 100
#define SERVER_SEND_RETRY_NS 10000000L

// Адрес конкретного подключения, а не просто клиентского слота
typedef struct {
    uint32_t client_id;
    uint64_t session_id;
} ClientAddress;

// Данные, необходимые для передачи найденных записей клиенту
typedef struct {
    Server *server;
    const Message *request;
    int send_error;
} HistoryResponseContext;

// Освобождает мьютекс и сохраняет результат предыдущей операции
static int unlock_registry(SharedMemory *shared, int result) {
    int error = pthread_mutex_unlock(&shared->registry_mutex);
    return error != 0 ? error : result;
}

// Проверяет длину логина и допустимые символы
static bool valid_login(const char *login) {
    size_t length = strnlen(login, CHAT_MAX_LOGIN_BYTES + 1);

    if (length == 0 || length > CHAT_MAX_LOGIN_BYTES) {
        return false;
    }

    for (size_t i = 0; i < length; i++) {
        char c = login[i];

        if (!((c >= 'a' && c <= 'z') ||
              (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') ||
              c == '_' || c == '-')) {
            return false;
        }
    }

    return true;
}

// Проверяет наличие непустого текста допустимого размера
static bool valid_text(const char *text) {
    size_t length = strnlen(text, CHAT_MAX_MESSAGE_BYTES + 1);

    return length > 0 && length <= CHAT_MAX_MESSAGE_BYTES;
}

// Проверяет поколение слота и записывает без ожидания места в очереди
static int try_send_message_to_client(
    Server *server,
    const Message *message
) {
    SharedMemory *shared = server->mapping.data;

    if (message->client_id >= CHAT_MAX_CLIENTS) {
        return EINVAL;
    }

    int result = shared_memory_lock_registry(shared);

    if (result != 0) {
        return result;
    }

    ClientSlot *slot = &shared->clients[message->client_id];

    // Слот мог быть освобождён или занят другим подключением
    if (slot->state == CLIENT_SLOT_FREE ||
        slot->session_id != message->session_id) {
        return unlock_registry(shared, ESTALE);
    }

    // Не ждём свободное место, удерживая мьютекс реестра
    result = message_queue_push(&slot->inbox, message, 0);

    return unlock_registry(shared, result);
}

// При заполнении очереди ждём вне мьютекса реестра
static int send_message_to_client(
    Server *server,
    const Message *message
) {
    const struct timespec delay = {
        .tv_sec = 0,
        .tv_nsec = SERVER_SEND_RETRY_NS
    };

    for (int attempt = 0; ; attempt++) {
        int result = try_send_message_to_client(server, message);

        if (result != EAGAIN) {
            return result;
        }

        if (attempt == SERVER_SEND_RETRIES) {
            return ETIMEDOUT;
        }

        nanosleep(&delay, NULL);
    }
}

// Копирует постоянные данные истории в транспортное сообщение
static void copy_history_record_to_message(
    Message *message,
    const HistoryRecord *record
) {
    message->message_id = record->message_id;
    message->timestamp = record->timestamp;

    memcpy(message->sender_login,
           record->sender_login,
           sizeof(message->sender_login));

    memcpy(message->recipient_login,
           record->recipient_login,
           sizeof(message->recipient_login));

    memcpy(message->text,
           record->text,
           sizeof(message->text));
}

// Ответ адресован исходному подключению и связан с его запросом
static int send_command_response(
    Server *server,
    const Message *request,
    MessageType type,
    const char *text,
    const HistoryRecord *record
) {
    Message response = {0};

    response.type = type;
    response.client_id = request->client_id;
    response.session_id = request->session_id;
    response.request_id = request->request_id;

    if (record != NULL) {
        copy_history_record_to_message(&response, record);
    }

    // Для подтверждений и ошибок используем текст ответа
    if (text != NULL) {
        snprintf(response.text, sizeof(response.text), "%s", text);
    }

    return send_message_to_client(server, &response);
}

// Проверяет логин и регистрирует зарезервированное подключение
// Поток сервера — проверяет CMD_LOGIN, переводит RESERVED в ACTIVE и отвечает клиенту
static int register_client(Server *server, const Message *request) {
    SharedMemory *shared = server->mapping.data;

    int result = shared_memory_lock_registry(shared);

    if (result != 0) {
        return result;
    }

    ClientSlot *slot = &shared->clients[request->client_id];

    if (slot->session_id != request->session_id ||
        slot->state != CLIENT_SLOT_RESERVED) {
        return unlock_registry(shared, ESTALE);
    }

    const char *error = NULL;

    if (!shared->running) {
        error = "Server is stopping";
    } else if (!valid_login(request->sender_login)) {
        error = "Invalid login";
    } else {
        // Среди активных клиентов не должно быть одинаковых логинов
        for (size_t i = 0; i < CHAT_MAX_CLIENTS; i++) {
            ClientSlot *other = &shared->clients[i];

            if (other->state == CLIENT_SLOT_ACTIVE &&
                strcmp(other->login, request->sender_login) == 0) {
                error = "Login is already connected";
                break;
            }
        }
    }

    if (error == NULL) {
        strcpy(slot->login, request->sender_login);
        slot->state = CLIENT_SLOT_ACTIVE;
    }

    result = unlock_registry(shared, 0);

    if (result != 0) {
        return result;
    }

    return send_command_response(
        server,
        request,
        error == NULL ? RESP_OK : RESP_ERROR,
        error == NULL ? "Connected" : error,
        NULL
    );
}

// Логин отправителя берём из реестра, а не из запроса клиента
static int get_registered_client_login(
    Server *server,
    const Message *request,
    char login[CHAT_MAX_LOGIN_BYTES + 1]
) {
    SharedMemory *shared = server->mapping.data;

    int result = shared_memory_lock_registry(shared);

    if (result != 0) {
        return result;
    }

    ClientSlot *slot = &shared->clients[request->client_id];

    if (slot->state != CLIENT_SLOT_ACTIVE ||
        slot->session_id != request->session_id) {
        return unlock_registry(shared, ESTALE);
    }

    memcpy(login, slot->login, CHAT_MAX_LOGIN_BYTES + 1);

    return unlock_registry(shared, 0);
}

// Находит адрес активного подключения по логину пользователя
static int find_connected_client_by_login(
    Server *server,
    const char *login,
    ClientAddress *address
) {
    SharedMemory *shared = server->mapping.data;

    int result = shared_memory_lock_registry(shared);

    if (result != 0) {
        return result;
    }

    for (size_t i = 0; i < CHAT_MAX_CLIENTS; i++) {
        ClientSlot *slot = &shared->clients[i];

        if (slot->state == CLIENT_SLOT_ACTIVE &&
            strcmp(slot->login, login) == 0) {

            address->client_id = (uint32_t)i;
            address->session_id = slot->session_id;

            return unlock_registry(shared, 0);
        }
    }

    return unlock_registry(shared, ENOENT);
}

// Запрещает новые операции подключения и подтверждает отключение
static int disconnect_client(
    Server *server,
    const Message *request
) {
    SharedMemory *shared = server->mapping.data;

    int result = shared_memory_lock_registry(shared);

    if (result != 0) {
        return result;
    }

    ClientSlot *slot = &shared->clients[request->client_id];

    if (slot->session_id != request->session_id ||
        slot->state != CLIENT_SLOT_ACTIVE) {
        return unlock_registry(shared, ESTALE);
    }

    // Слот освободит клиент после завершения своего потока приёма
    slot->state = CLIENT_SLOT_CLOSING;

    result = unlock_registry(shared, 0);

    if (result != 0) {
        return result;
    }

    return send_command_response(
        server, request, RESP_OK, "Disconnected", NULL
    );
}

// Сохраняет личное сообщение и доставляет его получателю
// Поток сервера — сохраняет сообщение, ставит событие получателю и подтверждает отправку
static int deliver_private_message(
    Server *server,
    const Message *request,
    const char *sender_login
) {
    if (!valid_login(request->recipient_login) ||
        !valid_text(request->text)) {

        return send_command_response(
            server, request, RESP_ERROR,
            "Invalid recipient or text", NULL
        );
    }

    ClientAddress recipient;

    int result = find_connected_client_by_login(
        server,
        request->recipient_login,
        &recipient
    );

    if (result == ENOENT) {
        return send_command_response(
            server, request, RESP_ERROR,
            "Recipient is offline", NULL
        );
    }

    if (result != 0) {
        return result;
    }

    // Сначала сохраняем сообщение и получаем его ID и время
    HistoryRecord record;

    result = history_append_message(
        &server->history,
        sender_login,
        request->recipient_login,
        request->text,
        &record
    );

    if (result != 0) {
        return send_command_response(
            server, request, RESP_ERROR,
            strerror(result), NULL
        );
    }

    // Получателю отправляем самостоятельное событие
    Message event = {0};

    event.type = EVENT_MESSAGE;
    event.client_id = recipient.client_id;
    event.session_id = recipient.session_id;

    copy_history_record_to_message(&event, &record);

    result = send_message_to_client(server, &event);

    if (result != 0 &&
        result != ESTALE &&
        result != ETIMEDOUT) {
        return result;
    }

    // Сообщение уже сохранено, даже если получатель недоступен
    return send_command_response(
        server,
        request,
        RESP_OK,
        result == 0
            ? "Saved and queued for recipient"
            : "Saved; live delivery unavailable",
        &record
    );
}

// Callback: передаёт одну найденную запись истории клиенту
static int send_history_record_to_client(
    const HistoryRecord *record,
    void *context
) {
    HistoryResponseContext *response = context;

    response->send_error = send_command_response(
        response->server,
        response->request,
        RESP_HISTORY_ITEM,
        NULL,
        record
    );

    return response->send_error;
}

// Передаёт клиенту всю переписку или результаты поиска
// Поток сервера — передаёт записи истории по одной и завершает ответ через RESP_HISTORY_END
static int send_dialog_history(
    Server *server,
    const Message *request,
    const char *user_login
) {
    if (!valid_login(request->recipient_login) ||
        (request->type == CMD_SEARCH &&
         !valid_text(request->text))) {

        return send_command_response(
            server, request, RESP_ERROR,
            "Invalid dialog or query", NULL
        );
    }

    HistoryResponseContext context = {
        .server = server,
        .request = request
    };

    int result;

    if (request->type == CMD_SEARCH) {
        result = history_search_dialog(
            &server->history,
            user_login,
            request->recipient_login,
            request->text,
            send_history_record_to_client,
            &context
        );
    } else {
        result = history_read_dialog(
            &server->history,
            user_login,
            request->recipient_login,
            send_history_record_to_client,
            &context
        );
    }

    // Отличаем ошибку передачи результата от ошибки чтения файла
    if (context.send_error != 0) {
        return context.send_error;
    }

    if (result != 0) {
        return send_command_response(
            server, request, RESP_ERROR,
            strerror(result), NULL
        );
    }

    // Отмечаем завершение передачи даже при отсутствии записей
    return send_command_response(
        server, request, RESP_HISTORY_END, NULL, NULL
    );
}

// Формирует снимок списка активных пользователей и отправляет клиенту
static int send_connected_users(
    Server *server,
    const Message *request
) {
    SharedMemory *shared = server->mapping.data;

    char logins[CHAT_MAX_CLIENTS][CHAT_MAX_LOGIN_BYTES + 1];
    size_t count = 0;

    int result = shared_memory_lock_registry(shared);

    if (result != 0) {
        return result;
    }

    // Копируем логины в локальную память сервера
    for (size_t i = 0; i < CHAT_MAX_CLIENTS; i++) {
        if (shared->clients[i].state == CLIENT_SLOT_ACTIVE) {
            memcpy(logins[count++],
                   shared->clients[i].login,
                   CHAT_MAX_LOGIN_BYTES + 1);
        }
    }

    result = unlock_registry(shared, 0);

    if (result != 0) {
        return result;
    }

    // Отправляем список, не удерживая мьютекс реестра
    for (size_t i = 0; i < count; i++) {
        result = send_command_response(
            server, request,
            RESP_USER_ITEM, logins[i], NULL
        );

        if (result != 0) {
            return result;
        }
    }

    return send_command_response(
        server, request, RESP_USERS_END, NULL, NULL
    );
}

// Проверяет адрес отправителя и направляет команду в нужную функцию
// Поток сервера - сверяет адрес запроса и выбирает обработчик CMD_*
static int dispatch_client_command(
    Server *server,
    const Message *request
) {
    // Некорректному адресу нельзя безопасно отправить ответ
    if (request->client_id >= CHAT_MAX_CLIENTS ||
        request->session_id == 0 ||
        request->request_id == 0) {
        return 0;
    }

    // Регистрация выполняется до перехода подключения в ACTIVE
    if (request->type == CMD_LOGIN) {
        return register_client(server, request);
    }

    char login[CHAT_MAX_LOGIN_BYTES + 1];

    int result = get_registered_client_login(
        server, request, login
    );

    if (result != 0) {
        return result;
    }

    switch (request->type) {
        case CMD_LOGOUT:
            return disconnect_client(server, request);

        case CMD_SEND:
            return deliver_private_message(server, request, login);

        case CMD_HISTORY:
        case CMD_SEARCH:
            return send_dialog_history(server, request, login);

        case CMD_USERS:
            return send_connected_users(server, request);

        default:
            return send_command_response(
                server, request, RESP_ERROR,
                "Unknown command", NULL
            );
    }
}

int server_start(Server *server, const char *history_path) {
    if (server == NULL ||
        server->mapping.fd != -1 ||
        server->mapping.data != NULL ||
        server->mapping.is_server ||
        server->history.fd != -1) {
        return EINVAL;
    }

    // Сначала подготавливаем хранилище, затем открываем доступ клиентам
    int result = history_open(&server->history, history_path);

    if (result != 0) {
        return result;
    }

    result = shared_memory_create(&server->mapping);

    if (result != 0) {
        history_close(&server->history);
    }

    return result;
}

// Поток сервера — извлекает запросы из requests и обрабатывает их последовательно
int server_run(
    Server *server,
    const volatile sig_atomic_t *stop_requested
) {
    if (server == NULL ||
        server->mapping.data == NULL ||
        !server->mapping.is_server ||
        server->history.fd < 0 ||
        stop_requested == NULL) {
        return EINVAL;
    }

    while (!*stop_requested) {
        Message request;

        int result = message_queue_pop(
            &server->mapping.data->requests,
            &request,
            SERVER_QUEUE_WAIT_MS
        );

        if (result != 0 && result != ETIMEDOUT) {
            return result;
        }

        // Проверяем отключённые процессы даже при пустой очереди запросов
        int reap_result = shared_memory_reap_clients(&server->mapping);

        if (reap_result != 0) {
            return reap_result;
        }

        if (result == ETIMEDOUT) {
            continue;
        }

        result = dispatch_client_command(server, &request);

        // Проблема отдельного клиента не должна останавливать сервер
        if (result == ESTALE || result == ETIMEDOUT) {
            fprintf(
                stderr,
                "Client %u: response unavailable (%s)\n",
                (unsigned)request.client_id,
                strerror(result)
            );

            continue;
        }

        if (result != 0) {
            return result;
        }
    }

    return 0;
}

// Поток сервера — сбрасывает running и уведомляет подключённых клиентов
int server_stop(Server *server) {
    if (server == NULL) {
        return EINVAL;
    }

    // Запрещаем новые подключения и сообщаем об остановке
    int result = shared_memory_stop(&server->mapping);

    if (result != 0) {
        return result;
    }

    SharedMemory *shared = server->mapping.data;

    result = shared_memory_lock_registry(shared);

    if (result != 0) {
        return result;
    }

    int first_error = 0;

    for (size_t i = 0; i < CHAT_MAX_CLIENTS; i++) {
        ClientSlot *slot = &shared->clients[i];

        if (slot->state == CLIENT_SLOT_FREE) {
            continue;
        }

        Message event = {0};

        event.type = EVENT_SERVER_SHUTDOWN;
        event.client_id = (uint32_t)i;
        event.session_id = slot->session_id;

        // При остановке не ждём места в заполненных очередях
        result = message_queue_push(&slot->inbox, &event, 0);

        if (result != 0 &&
            result != EAGAIN &&
            first_error == 0) {
            first_error = result;
        }
    }

    return unlock_registry(shared, first_error);
}

int server_destroy(Server *server) {
    if (server == NULL) {
        return EINVAL;
    }

    int result = shared_memory_destroy(&server->mapping);

    // Например, клиенты ещё подключены: ресурсы сохраняем для повтора
    if (server->mapping.data != NULL) {
        return result;
    }

    int close_result = history_close(&server->history);

    return result != 0 ? result : close_result;
}
