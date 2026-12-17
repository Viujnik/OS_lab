#define _POSIX_C_SOURCE 200809L

#include "client.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define CLIENT_QUEUE_WAIT_MS 100
#define CLIENT_SEND_TIMEOUT_MS 1000
#define CLIENT_RESPONSE_TIMEOUT_SEC 10

// Резервирует слот и выдаёт новый идентификатор подключения
// Поток чтения консоли и отправки запросов - резервирует слот и запоминает client_id и session_id
static int reserve_client_slot(Client *client) {
    SharedMemory *shared = client->mapping.data;

    int result = pthread_mutex_lock(&shared->registry_mutex);

    if (result != 0) {
        return result;
    }

    if (!shared->running) {
        result = ESHUTDOWN;
    } else if (shared->next_session_id == 0) {
        result = EOVERFLOW;
    } else {
        result = ENOSPC;

        for (size_t i = 0; i < CHAT_MAX_CLIENTS; i++) {
            ClientSlot *slot = &shared->clients[i];

            if (slot->state != CLIENT_SLOT_FREE) {
                continue;
            }

            slot->pid = getpid();
            slot->session_id = shared->next_session_id++;
            slot->login[0] = '\0';
            slot->state = CLIENT_SLOT_RESERVED;

            client->client_id = (uint32_t)i;
            client->session_id = slot->session_id;

            result = 0;
            break;
        }
    }

    int unlock_error = pthread_mutex_unlock(
        &shared->registry_mutex
    );

    return unlock_error != 0 ? unlock_error : result;
}

// Вызывается только после завершения потока приёма
static int release_client_slot(Client *client) {
    SharedMemory *shared = client->mapping.data;

    int result = pthread_mutex_lock(&shared->registry_mutex);

    if (result != 0) {
        return result;
    }

    ClientSlot *slot = &shared->clients[client->client_id];

    if (slot->session_id != client->session_id ||
        slot->state == CLIENT_SLOT_FREE) {
        result = ESTALE;
    } else {
        slot->state = CLIENT_SLOT_CLOSING;

        Message discarded;

        // Под мьютексом реестра сервер не может добавить новый ответ
        do {
            result = message_queue_pop(
                &slot->inbox,
                &discarded,
                0
            );
        } while (result == 0);

        // Освобождаем слот только при успешном опустошении очереди
        if (result == EAGAIN) {
            slot->pid = 0;
            slot->session_id = 0;
            slot->login[0] = '\0';
            slot->state = CLIENT_SLOT_FREE;

            result = 0;
        }
    }

    int unlock_error = pthread_mutex_unlock(
        &shared->registry_mutex
    );

    return unlock_error != 0 ? unlock_error : result;
}

// Копирует строку только после проверки её длины
static int copy_request_string(
    char *destination,
    size_t capacity,
    const char *source
) {
    if (source == NULL || source[0] == '\0') {
        return EINVAL;
    }

    size_t length = strnlen(source, capacity);

    if (length == capacity) {
        return EMSGSIZE;
    }

    memcpy(destination, source, length + 1);

    return 0;
}

// Выводит запись истории или входящее личное сообщение
static void print_chat_message(const Message *message) {
    printf(
        "\n[#%llu, %lld] %s -> %s: %s\n",
        (unsigned long long)message->message_id,
        (long long)message->timestamp,
        message->sender_login,
        message->recipient_login,
        message->text
    );

    fflush(stdout);
}

// Передаёт результат команды ожидающему основному потоку
// Поток приёма - сверяет request_id, обновляет состояние ответа и будит основной поток
static int record_command_response(
    Client *client,
    const Message *message
) {
    int result = pthread_mutex_lock(&client->response_mutex);

    if (result != 0) {
        return result;
    }

    // Поздние ответы на завершённые по тайм-ауту запросы игнорируем
    if (client->pending_request_id != 0 &&
        client->pending_request_id == message->request_id &&
        !client->response_finished) {

        switch (message->type) {
            case RESP_HISTORY_ITEM:
                print_chat_message(message);
                break;

            case RESP_USER_ITEM:
                printf("%s\n", message->text);
                break;

            case RESP_OK:
                printf("%s\n", message->text);
                client->response_finished = true;
                break;

            case RESP_ERROR:
                fprintf(stderr, "Server: %s\n", message->text);
                client->response_result = EREMOTEIO;
                client->response_finished = true;
                break;

            case RESP_HISTORY_END:
            case RESP_USERS_END:
                printf("-- End --\n");
                client->response_finished = true;
                break;

            default:
                client->response_result = EPROTO;
                client->response_finished = true;
                break;
        }

        fflush(stdout);

        client->response_progress++;

        result = pthread_cond_signal(
            &client->response_changed
        );
    }

    int unlock_error = pthread_mutex_unlock(
        &client->response_mutex
    );

    return unlock_error != 0 ? unlock_error : result;
}

// Цикл единственного читателя клиентской входящей очереди
// Поток приёма - читает только inbox своего слота, разделяет события и ответы
static int receive_client_messages(Client *client) {
    SharedMemory *shared = client->mapping.data;

    MessageQueue *inbox =
        &shared->clients[client->client_id].inbox;

    for (;;) {
        int result = pthread_mutex_lock(
            &client->response_mutex
        );

        if (result != 0) {
            return result;
        }

        bool stopping = client->stop_receiver;

        result = pthread_mutex_unlock(
            &client->response_mutex
        );

        if (result != 0) {
            return result;
        }

        if (stopping) {
            return 0;
        }

        Message message;

        result = message_queue_pop(
            inbox,
            &message,
            CLIENT_QUEUE_WAIT_MS
        );

        if (result != 0 && result != ETIMEDOUT) {
            return result;
        }

        if (result == 0 &&
            message.client_id == client->client_id &&
            message.session_id == client->session_id) {

            if (message.type == EVENT_SERVER_SHUTDOWN) {
                return ESHUTDOWN;
            }

            if (message.type == EVENT_MESSAGE) {
                print_chat_message(&message);
            } else {
                result = record_command_response(
                    client,
                    &message
                );

                if (result != 0) {
                    return result;
                }
            }
        }

        // Проверяем флаг даже при постоянном потоке сообщений
        bool running;

        result = shared_memory_is_running(shared, &running);

        if (result != 0) {
            return result;
        }

        if (!running) {
            return ESHUTDOWN;
        }
    }
}

// Точка входа pthread: публикует причину завершения потока
// Поток приёма - вход pthread, при выходе выставляет receiver_stopped и receiver_error
static void *client_receiver_thread(void *argument) {
    Client *client = argument;

    int result = receive_client_messages(client);

    if (result == ESHUTDOWN) {
        printf("\nServer stopped\n");
        fflush(stdout);
    }

    if (pthread_mutex_lock(&client->response_mutex) == 0) {
        client->receiver_error = result;
        client->receiver_stopped = true;

        pthread_cond_signal(&client->response_changed);
        pthread_mutex_unlock(&client->response_mutex);
    }

    return NULL;
}

// Ждёт конечного ответа. Каждая запись истории продлевает ожидание
// Вызывается с захваченным response_mutex
// Поток чтения консоли и отправки запросов - ждёт итог на response_changed, при ожидании отпускает response_mutex
static int wait_for_command_response(Client *client) {
    struct timespec deadline;

    uint64_t observed_progress = client->response_progress;

    if (clock_gettime(CLOCK_REALTIME, &deadline) == -1) {
        return errno;
    }

    deadline.tv_sec += CLIENT_RESPONSE_TIMEOUT_SEC;

    while (!client->response_finished &&
           !client->receiver_stopped) {

        int result = pthread_cond_timedwait(
            &client->response_changed,
            &client->response_mutex,
            &deadline
        );

        if (client->response_finished ||
            client->receiver_stopped) {
            break;
        }

        if (result != 0 && result != ETIMEDOUT) {
            return result;
        }

        if (client->response_progress != observed_progress) {
            observed_progress = client->response_progress;

            // Сервер продолжает передачу: обновляем срок ожидания
            if (clock_gettime(CLOCK_REALTIME, &deadline) == -1) {
                return errno;
            }

            deadline.tv_sec += CLIENT_RESPONSE_TIMEOUT_SEC;
        } else if (result == ETIMEDOUT) {
            return ETIMEDOUT;
        }
    }

    if (client->response_finished) {
        return client->response_result;
    }

    return client->receiver_error != 0
        ? client->receiver_error
        : ESHUTDOWN;
}

// Назначает идентификатор, отправляет команду и ждёт её результата
// Поток чтения консоли и отправки запросов - ставит pending_request_id до записи в requests и затем ждёт ответ
static int send_request_and_wait(
    Client *client,
    Message *request
) {
    if (client->next_request_id == 0) {
        return EOVERFLOW;
    }

    request->client_id = client->client_id;
    request->session_id = client->session_id;
    request->request_id = client->next_request_id++;

    int result = pthread_mutex_lock(
        &client->response_mutex
    );

    if (result != 0) {
        return result;
    }

    if (client->receiver_stopped ||
        client->stop_receiver) {
        pthread_mutex_unlock(&client->response_mutex);
        return ESHUTDOWN;
    }

    // Устанавливаем ожидаемый номер до отправки:
    // ответ сервера может прийти сразу
    client->pending_request_id = request->request_id;
    client->response_finished = false;
    client->response_result = 0;
    client->response_progress = 0;

    result = pthread_mutex_unlock(
        &client->response_mutex
    );

    if (result != 0) {
        return result;
    }

    result = message_queue_push(
        &client->mapping.data->requests,
        request,
        CLIENT_SEND_TIMEOUT_MS
    );

    int lock_error = pthread_mutex_lock(
        &client->response_mutex
    );

    if (lock_error != 0) {
        return lock_error;
    }

    if (result == 0) {
        result = wait_for_command_response(client);
    }

    client->pending_request_id = 0;

    int unlock_error = pthread_mutex_unlock(
        &client->response_mutex
    );

    return unlock_error != 0 ? unlock_error : result;
}

// Освобождает ресурсы подключения, в том числе при отказе регистрации
// Локальные мьютекс и условная переменная уже инициализированы
// Поток чтения консоли и отправки запросов - запрашивает остановку, ждёт pthread_join, затем освобождает слот и память
static int close_client_connection(Client *client) {
    if (client->receiver_started) {
        int result = pthread_mutex_lock(
            &client->response_mutex
        );

        if (result != 0) {
            return result;
        }

        client->stop_receiver = true;

        result = pthread_mutex_unlock(
            &client->response_mutex
        );

        if (result != 0) {
            return result;
        }

        // Поток должен прекратить обращаться к общей памяти
        result = pthread_join(
            client->receiver_thread,
            NULL
        );

        if (result != 0) {
            return result;
        }

        client->receiver_started = false;
    }

    int first_error = 0;

    if (client->client_id != UINT32_MAX) {
        first_error = release_client_slot(client);
    }

    if (client->mapping.data != NULL) {
        int result = shared_memory_detach(
            &client->mapping
        );

        if (first_error == 0) {
            first_error = result;
        }
    }

    int result = pthread_cond_destroy(
        &client->response_changed
    );

    if (first_error == 0) {
        first_error = result;
    }

    result = pthread_mutex_destroy(
        &client->response_mutex
    );

    if (first_error == 0) {
        first_error = result;
    }

    *client = (Client)CLIENT_INITIALIZER;

    return first_error;
}

// Поток чтения консоли и отправки запросов - подключает память, резервирует слот, запускает приём и отправляет CMD_LOGIN
int client_connect(Client *client, const char *login) {
    if (client == NULL ||
        client->mapping.fd != -1 ||
        client->mapping.data != NULL ||
        client->receiver_started) {
        return EINVAL;
    }

    Message request = {
        .type = CMD_LOGIN
    };

    int result = copy_request_string(
        request.sender_login,
        sizeof(request.sender_login),
        login
    );

    if (result != 0) {
        return result;
    }

    // Эти примитивы используются только потоками данного клиента
    result = pthread_mutex_init(
        &client->response_mutex,
        NULL
    );

    if (result != 0) {
        return result;
    }

    result = pthread_cond_init(
        &client->response_changed,
        NULL
    );

    if (result != 0) {
        pthread_mutex_destroy(&client->response_mutex);
        return result;
    }

    result = shared_memory_attach(&client->mapping);

    if (result == 0) {
        result = reserve_client_slot(client);
    }

    if (result == 0) {
        // Поток приёма должен работать до отправки CMD_LOGIN
        result = pthread_create(
            &client->receiver_thread,
            NULL,
            client_receiver_thread,
            client
        );

        if (result == 0) {
            client->receiver_started = true;

            result = send_request_and_wait(
                client,
                &request
            );
        }
    }

    if (result != 0) {
        int cleanup_error = close_client_connection(client);

        if (cleanup_error != 0) {
            return cleanup_error;
        }
    }

    return result;
}

int client_execute_command(
    Client *client,
    MessageType type,
    const char *recipient_login,
    const char *text
) {
    if (client == NULL || !client->receiver_started) {
        return EINVAL;
    }

    Message request = {
        .type = type
    };

    int result;

    switch (type) {
        case CMD_SEND:
        case CMD_SEARCH:
            result = copy_request_string(
                request.text,
                sizeof(request.text),
                text
            );

            if (result != 0) {
                return result;
            }

            /* fall through */

        case CMD_HISTORY:
            result = copy_request_string(
                request.recipient_login,
                sizeof(request.recipient_login),
                recipient_login
            );

            if (result != 0) {
                return result;
            }

            break;

        case CMD_USERS:
            break;

        default:
            return EINVAL;
    }

    return send_request_and_wait(client, &request);
}

int client_is_running(Client *client, bool *running) {
    if (client == NULL ||
        running == NULL ||
        !client->receiver_started) {
        return EINVAL;
    }

    int result = pthread_mutex_lock(
        &client->response_mutex
    );

    if (result != 0) {
        return result;
    }

    *running = !client->receiver_stopped &&
               !client->stop_receiver;

    // Обычную остановку сервера не считаем ошибкой потока
    int receiver_error = client->receiver_stopped &&
                         client->receiver_error != ESHUTDOWN
        ? client->receiver_error
        : 0;

    result = pthread_mutex_unlock(
        &client->response_mutex
    );

    return result != 0 ? result : receiver_error;
}

// Поток чтения консоли и отправки запросов - при работающем соединении отправляет CMD_LOGOUT, затем освобождает ресурсы
int client_disconnect(Client *client) {
    if (client == NULL || !client->receiver_started) {
        return EINVAL;
    }

    bool running;

    int result = client_is_running(client, &running);

    if (result == 0 && running) {
        Message request = {
            .type = CMD_LOGOUT
        };

        result = send_request_and_wait(client, &request);

        if (result == ESHUTDOWN) {
            result = 0;
        }
    }

    // Освобождаем локальные ресурсы даже при отсутствии ответа сервера
    int cleanup_error = close_client_connection(client);

    return cleanup_error != 0 ? cleanup_error : result;
}
