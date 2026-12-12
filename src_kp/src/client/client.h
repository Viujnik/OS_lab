#ifndef CHAT_CLIENT_H
#define CHAT_CLIENT_H

#include "shared_memory.h"

// Локальное состояние одного клиентского процесса
typedef struct {
    SharedMemoryMapping mapping;

    uint32_t client_id;
    uint64_t session_id;
    uint64_t next_request_id;

    pthread_t receiver_thread;
    bool receiver_started;

    // Защищает состояние ожидания ответа и остановки потока
    pthread_mutex_t response_mutex;
    pthread_cond_t response_changed;

    bool stop_receiver;
    bool receiver_stopped;
    int receiver_error;

    // Информация о запросе, ответ на который ожидает основной поток
    uint64_t pending_request_id;
    bool response_finished;
    int response_result;
    uint64_t response_progress;
} Client;

#define CLIENT_INITIALIZER \
    { .mapping = SHARED_MEMORY_MAPPING_INITIALIZER, \
      .client_id = UINT32_MAX, .next_request_id = 1 }

// Все публичные функции вызываются основным потоком клиента
// Возвращают 0 при успехе или положительный код ошибки

// Подключается к памяти, резервирует слот и регистрирует логин
int client_connect(Client *client, const char *login);

// Отправляет CMD_SEND, CMD_HISTORY, CMD_SEARCH или CMD_USERS
// Ждёт конечного ответа; EREMOTEIO означает отказ сервера (уже выведен)
int client_execute_command(Client *client,
                           MessageType type,
                           const char *recipient_login,
                           const char *text);

// Проверяет, работает ли поток приёма и не запрошена ли его остановка
int client_is_running(Client *client, bool *running);

// Запрашивает отключение, завершает поток приёма и освобождает слот
// При неудаче отправки CMD_LOGOUT всё равно пытается отключиться локально
int client_disconnect(Client *client);

#endif // CHAT_CLIENT_H
