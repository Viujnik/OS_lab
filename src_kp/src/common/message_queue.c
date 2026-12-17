#define _POSIX_C_SOURCE 200809L

#include "message_queue.h"

#include <errno.h>
#include <stdbool.h>
#include <time.h>

#define QUEUE_RECHECK_MS 100

_Static_assert(CHAT_QUEUE_CAPACITY > 0 &&
               (CHAT_QUEUE_CAPACITY & (CHAT_QUEUE_CAPACITY - 1)) == 0,
               "Queue capacity must be a power of two");

int message_queue_init(MessageQueue *queue) {
    if (queue == NULL) {
        return EINVAL;
    }

    atomic_init(&queue->head, 0);
    atomic_init(&queue->tail, 0);

    if (!atomic_is_lock_free(&queue->head) ||
        !atomic_is_lock_free(&queue->tail)) {
        return ENOTSUP;
    }

    pthread_mutexattr_t attributes;
    int result = pthread_mutexattr_init(&attributes);

    if (result != 0) {
        return result;
    }

    result = pthread_mutexattr_setpshared(
        &attributes, PTHREAD_PROCESS_SHARED
    );

    if (result == 0) {
        result = pthread_mutexattr_setrobust(
            &attributes, PTHREAD_MUTEX_ROBUST
        );
    }

    if (result == 0) {
        result = pthread_mutex_init(&queue->mutex, &attributes);
    }

    pthread_mutexattr_destroy(&attributes);

    if (result != 0) {
        return result;
    }

    // Семафоры сообщают об изменении очереди, её состояние задают head и tail
    if (sem_init(&queue->available_messages, 1, 0) == -1) {
        int error = errno;
        pthread_mutex_destroy(&queue->mutex);
        return error;
    }

    if (sem_init(&queue->available_slots, 1, 0) == -1) {
        int error = errno;
        sem_destroy(&queue->available_messages);
        pthread_mutex_destroy(&queue->mutex);
        return error;
    }

    return 0;
}

// При гибели владельца состояние восстанавливается по опубликованным head и tail
static int lock_queue(MessageQueue *queue) {
    int result = pthread_mutex_lock(&queue->mutex);

    if (result == EOWNERDEAD) {
        result = pthread_mutex_consistent(&queue->mutex);

        if (result != 0) {
            pthread_mutex_unlock(&queue->mutex);
        }
    }

    return result;
}

static struct timespec add_milliseconds(struct timespec time, int milliseconds) {
    time.tv_sec += milliseconds / 1000;
    time.tv_nsec += (long)(milliseconds % 1000) * 1000000L;

    if (time.tv_nsec >= 1000000000L) {
        time.tv_sec++;
        time.tv_nsec -= 1000000000L;
    }

    return time;
}

static bool earlier_than(struct timespec left, struct timespec right) {
    return left.tv_sec < right.tv_sec ||
           (left.tv_sec == right.tv_sec && left.tv_nsec < right.tv_nsec);
}

// Ждёт нужное состояние и возвращается с захваченным мьютексом
// Периодическая проверка нужна, если процесс погиб до публикации уведомления
static int lock_queue_when_ready(
    MessageQueue *queue,
    bool writing,
    int timeout_ms
) {
    if (timeout_ms < -1) {
        return EINVAL;
    }

    struct timespec deadline = {0};

    if (timeout_ms > 0) {
        if (clock_gettime(CLOCK_REALTIME, &deadline) == -1) {
            return errno;
        }

        deadline = add_milliseconds(deadline, timeout_ms);
    }

    sem_t *event = writing ? &queue->available_slots
                           : &queue->available_messages;

    for (;;) {
        int result = lock_queue(queue);

        if (result != 0) {
            return result;
        }

        uint64_t count = queue->tail - queue->head;

        if (writing ? count < CHAT_QUEUE_CAPACITY : count > 0) {
            return 0;
        }

        result = pthread_mutex_unlock(&queue->mutex);

        if (result != 0) {
            return result;
        }

        if (timeout_ms == 0) {
            return EAGAIN;
        }

        struct timespec now;

        if (clock_gettime(CLOCK_REALTIME, &now) == -1) {
            return errno;
        }

        if (timeout_ms > 0 && !earlier_than(now, deadline)) {
            return ETIMEDOUT;
        }

        struct timespec wake_at = add_milliseconds(now, QUEUE_RECHECK_MS);

        if (timeout_ms > 0 && earlier_than(deadline, wake_at)) {
            wake_at = deadline;
        }

        if (sem_timedwait(event, &wake_at) == -1 &&
            errno != EINTR && errno != ETIMEDOUT) {
            return errno;
        }
    }
}

// Достаточно одного ожидающего уведомления, после него проверяется состояние
static int notify_queue(sem_t *event) {
    int pending;

    if (sem_getvalue(event, &pending) == -1) {
        return errno;
    }

    if (pending == 0 && sem_post(event) == -1) {
        return errno;
    }

    return 0;
}

int message_queue_push(
    MessageQueue *queue,
    const Message *message,
    int timeout_ms
) {
    if (queue == NULL || message == NULL) {
        return EINVAL;
    }

    int result = lock_queue_when_ready(queue, true, timeout_ms);

    if (result != 0) {
        return result;
    }

    uint64_t tail = queue->tail;
    queue->messages[tail % CHAT_QUEUE_CAPACITY] = *message;

    // Публикация tail завершает запись атомарно после копирования сообщения
    atomic_store_explicit(&queue->tail, tail + 1, memory_order_release);

    result = notify_queue(&queue->available_messages);
    int unlock_error = pthread_mutex_unlock(&queue->mutex);

    return unlock_error != 0 ? unlock_error : result;
}

int message_queue_pop(
    MessageQueue *queue,
    Message *message,
    int timeout_ms
) {
    if (queue == NULL || message == NULL) {
        return EINVAL;
    }

    int result = lock_queue_when_ready(queue, false, timeout_ms);

    if (result != 0) {
        return result;
    }

    uint64_t head = queue->head;
    *message = queue->messages[head % CHAT_QUEUE_CAPACITY];

    // После публикации head ячейку можно использовать для новой записи
    atomic_store_explicit(&queue->head, head + 1, memory_order_release);

    result = notify_queue(&queue->available_slots);
    int unlock_error = pthread_mutex_unlock(&queue->mutex);

    return unlock_error != 0 ? unlock_error : result;
}

int message_queue_clear(MessageQueue *queue) {
    if (queue == NULL) {
        return EINVAL;
    }

    int result = lock_queue(queue);

    if (result != 0) {
        return result;
    }

    // Все ранее опубликованные записи пропускаем одним изменением head
    atomic_store_explicit(&queue->head, queue->tail, memory_order_release);

    result = notify_queue(&queue->available_slots);
    int unlock_error = pthread_mutex_unlock(&queue->mutex);

    return unlock_error != 0 ? unlock_error : result;
}

int message_queue_destroy(MessageQueue *queue) {
    if (queue == NULL) {
        return EINVAL;
    }

    // Последний владелец мог погибнуть с захваченным мьютексом
    int result = lock_queue(queue);

    if (result != 0) {
        return result;
    }

    result = pthread_mutex_unlock(&queue->mutex);

    if (result != 0) {
        return result;
    }

    // Все участники уже должны прекратить работу с очередью
    int first_error = 0;

    if (sem_destroy(&queue->available_slots) == -1) {
        first_error = errno;
    }

    if (sem_destroy(&queue->available_messages) == -1 &&
        first_error == 0) {
        first_error = errno;
    }

    result = pthread_mutex_destroy(&queue->mutex);

    if (first_error == 0) {
        first_error = result;
    }

    return first_error;
}
