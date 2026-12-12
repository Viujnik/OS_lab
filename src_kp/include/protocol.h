#ifndef CHAT_PROTOCOL_H
#define CHAT_PROTOCOL_H

#include <stdint.h>

#include "config.h"

// Команды клиента, ответы сервера и самостоятельные события сервера
typedef enum {
    MSG_INVALID = 0,

    // Запросы клиента к серверу
    CMD_LOGIN,
    CMD_LOGOUT,
    CMD_SEND,
    CMD_HISTORY,
    CMD_SEARCH,
    CMD_USERS,

    // Ответы сервера на запросы клиента
    RESP_OK,
    RESP_ERROR,
    RESP_HISTORY_ITEM,
    RESP_HISTORY_END,
    RESP_USER_ITEM,
    RESP_USERS_END,

    // События, не требующие предварительного запроса клиента
    EVENT_MESSAGE,
    EVENT_SERVER_SHUTDOWN
} MessageType;

// Единица обмена через очередь в общей памяти
typedef struct {
    // Одно из значений перечисления MessageType
    uint32_t type;

    // Индекс слота отправителя запроса или получателя ответа/события
    uint32_t client_id;

    // Идентификатор подключения, которому принадлежит слот
    uint64_t session_id;

    // Номер запроса; 0 для самостоятельных событий
    uint64_t request_id;

    // Идентификатор сохранённого сообщения; 0, если неприменим
    uint64_t message_id;

    // Время сообщения в секундах Unix; 0, если неприменимо
    int64_t timestamp;

    // Логин отправителя или логин при регистрации
    char sender_login[CHAT_MAX_LOGIN_BYTES + 1];

    // Логин получателя или собеседника при запросе истории
    char recipient_login[CHAT_MAX_LOGIN_BYTES + 1];

    // Текст сообщения, поисковый запрос или строковые данные ответа
    char text[CHAT_MAX_MESSAGE_BYTES + 1];
} Message;

#endif // CHAT_PROTOCOL_H
