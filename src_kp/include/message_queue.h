#ifndef CHAT_MESSAGE_QUEUE_H
#define CHAT_MESSAGE_QUEUE_H

#include <stddef.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>

#include "protocol.h"

// Кольцевая очередь для обмена сообщениями между процессами
typedef struct {
    // Устойчивый мьютекс защищает массив сообщений и позиции
    pthread_mutex_t mutex;

    // Уведомления о появлении сообщений и свободного места
    sem_t available_messages;
    sem_t available_slots;

    // Счётчики чтения и записи, индекс ячейки берётся по модулю вместимости
    // Число готовых сообщений равно tail - head
    _Atomic uint64_t head;
    _Atomic uint64_t tail;

    Message messages[CHAT_QUEUE_CAPACITY];
} MessageQueue;

// Все функции возвращают 0 при успехе или положительный код ошибки

// Инициализирует пустую очередь и межпроцессные примитивы синхронизации
// Вызывается один раз до предоставления доступа к очереди другим участникам
int message_queue_init(MessageQueue *queue);

// Уничтожает примитивы синхронизации Память очереди не освобождает
// Вызывается только после прекращения работы всех участников с очередью
int message_queue_destroy(MessageQueue *queue);

// Очищает очередь после завершения её читателя
int message_queue_clear(MessageQueue *queue);

// timeout_ms задаёт ожидание сообщения или свободного места:
// -1 — без ограничения, 0 — без ожидания, >0 — время в миллисекундах
// Не ограничивает время захвата мьютекса

// Копирует сообщение в конец очереди
int message_queue_push(MessageQueue *queue,
                       const Message *message,
                       int timeout_ms);

// Извлекает первое сообщение и копирует его в предоставленную структуру
int message_queue_pop(MessageQueue *queue,
                      Message *message,
                      int timeout_ms);

#endif // CHAT_MESSAGE_QUEUE_H
