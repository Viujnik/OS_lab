#ifndef CHAT_HISTORY_H
#define CHAT_HISTORY_H

#include <stdbool.h>
#include <stdint.h>

#include "config.h"

// Одна сохранённая запись личной переписки
typedef struct {
    uint64_t message_id;
    int64_t timestamp; // Время отправки в секундах Unix

    char sender_login[CHAT_MAX_LOGIN_BYTES + 1];
    char recipient_login[CHAT_MAX_LOGIN_BYTES + 1];
    char text[CHAT_MAX_MESSAGE_BYTES + 1];
} HistoryRecord;

// Локальное состояние файлового хранилища сервера
typedef struct {
    int fd;
    bool damaged;
} History;

#define HISTORY_INITIALIZER \
    { .fd = -1, .damaged = false }

// Функция обработки одной найденной записи
// Возвращает 0 для продолжения или код ошибки для остановки поиска
// Указатель record действителен только во время вызова
typedef int (*HistoryRecordVisitor)(
    const HistoryRecord *record,
    void *context
);

// Все функции возвращают 0 при успехе или положительный код ошибки
// Хранилище используется одним серверным потоком

// Открывает существующий файл истории или создаёт новый
int history_open(History *history, const char *path);

// Сохраняет сообщение и записывает результат с ID и временем
// в предоставленную структуру saved_record
int history_append_message(History *history,
                           const char *sender_login,
                           const char *recipient_login,
                           const char *text,
                           HistoryRecord *saved_record);

// Передаёт функции visitor все записи диалога двух пользователей
// в порядке их сохранения
int history_read_dialog(History *history,
                        const char *user_login,
                        const char *peer_login,
                        HistoryRecordVisitor visitor,
                        void *context);

// Передаёт только записи диалога, содержащие заданную подстроку
// Поиск чувствителен к регистру
int history_search_dialog(History *history,
                          const char *user_login,
                          const char *peer_login,
                          const char *query,
                          HistoryRecordVisitor visitor,
                          void *context);

// Закрывает файловый дескриптор истории
int history_close(History *history);

#endif // CHAT_HISTORY_H
