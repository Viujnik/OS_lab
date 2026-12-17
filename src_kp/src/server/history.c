#define _POSIX_C_SOURCE 200809L

#include "history.h"

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

// Проверяет строку, не читая больше её допустимого размера
static int validate_nonempty_string(const char *text, size_t max_bytes) {
    if (text == NULL || text[0] == '\0') {
        return EINVAL;
    }

    if (strnlen(text, max_bytes + 1) > max_bytes) {
        return EMSGSIZE;
    }

    return 0;
}

// Проверяет тип файла и наличие только целых записей
static int get_history_file_size(int fd, off_t *size) {
    struct stat info;

    if (fstat(fd, &info) == -1) {
        return errno;
    }

    if (!S_ISREG(info.st_mode)) {
        return EINVAL;
    }

    if (info.st_size<0 ||
                     info.st_size % (off_t) sizeof(HistoryRecord) != 0) {
        return EPROTO;
    }

    *size = info.st_size;
    return 0;
}

int history_open(History *history, const char *path) {
    if (history == NULL || history->fd != -1 ||
        path == NULL || path[0] == '\0') {
        return EINVAL;
    }

    int fd = open(
        path,
        O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC,
        0600
    );

    if (fd == -1) {
        return errno;
    }

    off_t size;
    int result = get_history_file_size(fd, &size);

    if (result != 0) {
        close(fd);
        return result;
    }

    history->fd = fd;
    history->damaged = false;

    return 0;
}

// Записывает все байты записи, учитывая частичную запись и EINTR
static int write_history_record(int fd, const HistoryRecord *record) {
    const unsigned char *bytes = (const unsigned char *) record;
    size_t written = 0;

    while (written < sizeof(*record)) {
        ssize_t result = write(
            fd,
            bytes + written,
            sizeof(*record) - written
        );

        if (result == -1) {
            if (errno == EINTR) {
                continue;
            }

            return errno;
        }

        if (result == 0) {
            return EIO;
        }

        written += (size_t) result;
    }

    return 0;
}

int history_append_message(History *history,
                           const char *sender_login,
                           const char *recipient_login,
                           const char *text,
                           HistoryRecord *saved_record) {
    if (history == NULL || history->fd < 0 || saved_record == NULL) {
        return EINVAL;
    }

    if (history->damaged) {
        return EIO;
    }

    int result = validate_nonempty_string(
        sender_login,
        CHAT_MAX_LOGIN_BYTES
    );

    if (result != 0) {
        return result;
    }

    result = validate_nonempty_string(
        recipient_login,
        CHAT_MAX_LOGIN_BYTES
    );

    if (result != 0) {
        return result;
    }

    result = validate_nonempty_string(text, CHAT_MAX_MESSAGE_BYTES);

    if (result != 0) {
        return result;
    }

    off_t original_size;
    result = get_history_file_size(history->fd, &original_size);

    if (result != 0) {
        return result;
    }

    struct timespec now;

    if (clock_gettime(CLOCK_REALTIME, &now) == -1) {
        return errno;
    }

    // Обнуляем запись, включая неиспользуемые части строк
    HistoryRecord record;
    memset(&record, 0, sizeof(record));

    record.message_id =
            (uint64_t)(original_size / (off_t) sizeof(record)) + 1;

    record.timestamp = (int64_t) now.tv_sec;

    memcpy(record.sender_login,
           sender_login,
           strlen(sender_login) + 1);

    memcpy(record.recipient_login,
           recipient_login,
           strlen(recipient_login) + 1);

    memcpy(record.text, text, strlen(text) + 1);

    result = write_history_record(history->fd, &record);

    if (result != 0) {
        // Удаляем возможный незавершённый хвост записи
        if (ftruncate(history->fd, original_size) == -1) {
            history->damaged = true;
            return EIO;
        }

        return result;
    }

    *saved_record = record;
    return 0;
}

// Читает одну полную запись по байтовому смещению
static int read_history_record(int fd,
                               off_t offset,
                               HistoryRecord *record) {
    unsigned char *bytes = (unsigned char *) record;
    size_t received = 0;

    while (received < sizeof(*record)) {
        ssize_t result = pread(
            fd,
            bytes + received,
            sizeof(*record) - received,
            offset + (off_t) received
        );

        if (result == -1) {
            if (errno == EINTR) {
                continue;
            }

            return errno;
        }

        if (result == 0) {
            return EPROTO;
        }

        received += (size_t) result;
    }

    // Не используем повреждённые записи как C-строки
    uint64_t expected_id =
            (uint64_t)(offset / (off_t) sizeof(*record)) + 1;

    if (record->message_id != expected_id ||
        validate_nonempty_string(record->sender_login,
                                 CHAT_MAX_LOGIN_BYTES) != 0 ||
        validate_nonempty_string(record->recipient_login,
                                 CHAT_MAX_LOGIN_BYTES) != 0 ||
        validate_nonempty_string(record->text,
                                 CHAT_MAX_MESSAGE_BYTES) != 0) {
        return EPROTO;
    }

    return 0;
}

// Диалог включает сообщения, отправленные в обоих направлениях
static bool record_belongs_to_dialog(const HistoryRecord *record,
                                     const char *user_login,
                                     const char *peer_login) {
    return
            (strcmp(record->sender_login, user_login) == 0 &&
             strcmp(record->recipient_login, peer_login) == 0)
            ||
            (strcmp(record->sender_login, peer_login) == 0 &&
             strcmp(record->recipient_login, user_login) == 0);
}

// Общий обход истории: query == NULL означает отсутствие текстового фильтра
static int scan_dialog_records(History *history,
                               const char *user_login,
                               const char *peer_login,
                               const char *query,
                               HistoryRecordVisitor visitor,
                               void *context) {
    if (history == NULL || history->fd < 0 || visitor == NULL) {
        return EINVAL;
    }

    if (history->damaged) {
        return EIO;
    }

    int result = validate_nonempty_string(
        user_login,
        CHAT_MAX_LOGIN_BYTES
    );

    if (result != 0) {
        return result;
    }

    result = validate_nonempty_string(
        peer_login,
        CHAT_MAX_LOGIN_BYTES
    );

    if (result != 0) {
        return result;
    }

    if (query != NULL) {
        result = validate_nonempty_string(
            query,
            CHAT_MAX_MESSAGE_BYTES
        );

        if (result != 0) {
            return result;
        }
    }

    off_t file_size;
    result = get_history_file_size(history->fd, &file_size);

    if (result != 0) {
        return result;
    }

    for (off_t offset = 0; offset < file_size; offset += (off_t) sizeof(HistoryRecord)) {
        HistoryRecord record;

        result = read_history_record(
            history->fd,
            offset,
            &record
        );

        if (result != 0) {
            return result;
        }

        if (!record_belongs_to_dialog(&record,
                                      user_login,
                                      peer_login)) {
            continue;
        }

        if (query != NULL && strstr(record.text, query) == NULL) {
            continue;
        }

        // Передаём одну подходящую запись вызывающей стороне
        result = visitor(&record, context);

        if (result != 0) {
            return result;
        }
    }

    return 0;
}

int history_read_dialog(History *history,
                        const char *user_login,
                        const char *peer_login,
                        HistoryRecordVisitor visitor,
                        void *context) {
    return scan_dialog_records(
        history,
        user_login,
        peer_login,
        NULL,
        visitor,
        context
    );
}

int history_search_dialog(History *history,
                          const char *user_login,
                          const char *peer_login,
                          const char *query,
                          HistoryRecordVisitor visitor,
                          void *context) {
    if (query == NULL) {
        return EINVAL;
    }

    return scan_dialog_records(
        history,
        user_login,
        peer_login,
        query,
        visitor,
        context
    );
}

int history_close(History *history) {
    if (history == NULL || history->fd < 0) {
        return EINVAL;
    }

    int fd = history->fd;
    *history = (History) HISTORY_INITIALIZER;

    if (close(fd) == -1) {
        return errno;
    }

    return 0;
}
