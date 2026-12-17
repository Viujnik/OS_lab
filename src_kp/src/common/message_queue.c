#define _POSIX_C_SOURCE 200809L

#include "message_queue.h"

#include <errno.h>
#include <time.h>

int message_queue_init(MessageQueue *queue) {
    if (queue == NULL) {
        return EINVAL;
    }

    queue->head = 0;
    queue->tail = 0;
    queue->count = 0;

    // Мьютекс должен быть доступен потокам разных процессов
    pthread_mutexattr_t attributes;
    int result = pthread_mutexattr_init(&attributes);

    if (result != 0) {
        return result;
    }

    result = pthread_mutexattr_setpshared(
        &attributes,
        PTHREAD_PROCESS_SHARED
    );

    if (result != 0) {
        pthread_mutexattr_destroy(&attributes);
        return result;
    }

    result = pthread_mutex_init(&queue->mutex, &attributes);
    pthread_mutexattr_destroy(&attributes);

    if (result != 0) {
        return result;
    }

    // Очередь пуста: читать нечего, все позиции свободны
    if (sem_init(&queue->available_messages, 1, 0) == -1) {
        int error = errno;

        pthread_mutex_destroy(&queue->mutex);

        return error;
    }

    if (sem_init(&queue->available_slots, 1,
                 CHAT_QUEUE_CAPACITY) == -1) {
        int error = errno;

        sem_destroy(&queue->available_messages);
        pthread_mutex_destroy(&queue->mutex);

        return error;
    }

    return 0;
}

// Получает одно разрешение. При EINTR повторяет ожидание,
// не увеличивая первоначальный срок ожидания
static int wait_for_semaphore_permission(
    sem_t *semaphore,
    int timeout_ms
) {
    if (timeout_ms < -1) {
        return EINVAL;
    }

    struct timespec deadline;

    if (timeout_ms > 0) {
        if (clock_gettime(CLOCK_REALTIME, &deadline) == -1) {
            return errno;
        }

        deadline.tv_sec += timeout_ms / 1000;
        deadline.tv_nsec +=
            (long)(timeout_ms % 1000) * 1000000L;

        // Переносим полную секунду из наносекунд в секунды
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000L;
        }
    }

    for (;;) {
        int result;

        if (timeout_ms == -1) {
            result = sem_wait(semaphore);
        } else if (timeout_ms == 0) {
            result = sem_trywait(semaphore);
        } else {
            result = sem_timedwait(semaphore, &deadline);
        }

        if (result == 0) {
            return 0;
        }

        if (errno != EINTR) {
            return errno;
        }
    }
}

int message_queue_push(
    MessageQueue *queue,
    const Message *message,
    int timeout_ms
) {
    if (queue == NULL || message == NULL) {
        return EINVAL;
    }

    // Резервируем свободную позицию до захвата мьютекса
    int result = wait_for_semaphore_permission(
        &queue->available_slots,
        timeout_ms
    );

    if (result != 0) {
        return result;
    }

    result = pthread_mutex_lock(&queue->mutex);

    if (result != 0) {
        // Запись не состоялась: возвращаем разрешение
        if (sem_post(&queue->available_slots) == -1) {
            return errno;
        }

        return result;
    }

    queue->messages[queue->tail] = *message;
    queue->tail = (queue->tail + 1) % CHAT_QUEUE_CAPACITY;
    queue->count++;

    result = pthread_mutex_unlock(&queue->mutex);

    if (result != 0) {
        return result;
    }

    // Публикуем готовое сообщение только после завершения записи
    if (sem_post(&queue->available_messages) == -1) {
        return errno;
    }

    return 0;
}

int message_queue_pop(
    MessageQueue *queue,
    Message *message,
    int timeout_ms
) {
    if (queue == NULL || message == NULL) {
        return EINVAL;
    }

    // Резервируем готовое сообщение до захвата мьютекса
    int result = wait_for_semaphore_permission(
        &queue->available_messages,
        timeout_ms
    );

    if (result != 0) {
        return result;
    }

    result = pthread_mutex_lock(&queue->mutex);

    if (result != 0) {
        // Чтение не состоялось: возвращаем разрешение
        if (sem_post(&queue->available_messages) == -1) {
            return errno;
        }

        return result;
    }

    *message = queue->messages[queue->head];
    queue->head = (queue->head + 1) % CHAT_QUEUE_CAPACITY;
    queue->count--;

    result = pthread_mutex_unlock(&queue->mutex);

    if (result != 0) {
        return result;
    }

    // Освобождённую позицию можно использовать для новой записи
    if (sem_post(&queue->available_slots) == -1) {
        return errno;
    }

    return 0;
}

int message_queue_destroy(MessageQueue *queue) {
    if (queue == NULL) {
        return EINVAL;
    }

    // Все участники уже должны прекратить работу с очередью
    // Пытаемся уничтожить все ресурсы, сохраняя первую ошибку
    int first_error = 0;

    if (sem_destroy(&queue->available_slots) == -1) {
        first_error = errno;
    }

    if (sem_destroy(&queue->available_messages) == -1 &&
        first_error == 0) {
        first_error = errno;
    }

    int result = pthread_mutex_destroy(&queue->mutex);

    if (first_error == 0) {
        first_error = result;
    }

    return first_error;
}
