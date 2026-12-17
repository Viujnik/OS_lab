#define _GNU_SOURCE

#include "shared_memory.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void check_queue(void) {
    MessageQueue *queue = mmap(NULL, sizeof(*queue), PROT_READ | PROT_WRITE,
                               MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(queue != MAP_FAILED);
    assert(message_queue_init(queue) == 0);

    // Процесс погибает после копирования, до публикации tail
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        assert(pthread_mutex_lock(&queue->mutex) == 0);
        queue->messages[0].request_id = 1;
        _exit(0);
    }
    assert(waitpid(pid, NULL, 0) == pid);
    Message message;
    assert(message_queue_pop(queue, &message, 0) == EAGAIN);

    // Процесс погибает после публикации, но до уведомления семафора
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        const struct timespec delay = { .tv_nsec = 50000000L };
        nanosleep(&delay, NULL);
        assert(pthread_mutex_lock(&queue->mutex) == 0);
        queue->messages[0].request_id = 2;
        atomic_store_explicit(&queue->tail, 1, memory_order_release);
        _exit(0);
    }
    assert(message_queue_pop(queue, &message, 1000) == 0);
    assert(message.request_id == 2);
    assert(waitpid(pid, NULL, 0) == pid);

    // После гибели владельца сохраняются вместимость и порядок FIFO
    for (uint64_t i = 0; i < CHAT_QUEUE_CAPACITY; i++) {
        message = (Message){ .request_id = i + 10 };
        assert(message_queue_push(queue, &message, 0) == 0);
    }
    assert(message_queue_push(queue, &message, 0) == EAGAIN);
    for (uint64_t i = 0; i < CHAT_QUEUE_CAPACITY; i++) {
        assert(message_queue_pop(queue, &message, 0) == 0);
        assert(message.request_id == i + 10);
    }

    assert(message_queue_pop(queue, &message, 20) == ETIMEDOUT);
    assert(message_queue_destroy(queue) == 0);
    assert(munmap(queue, sizeof(*queue)) == 0);
    puts("PASS atomic queue publication and mutex owner death");
}

// Удерживаем реестр и inbox в точке отказа, пока тест не отправит SIGKILL
static void hold_client_locks(void) {
    SharedMemoryMapping mapping = SHARED_MEMORY_MAPPING_INITIALIZER;
    assert(shared_memory_attach(&mapping) == 0);
    SharedMemory *shared = mapping.data;
    assert(shared_memory_lock_registry(shared) == 0);

    size_t index = 0;
    for (; index < CHAT_MAX_CLIENTS; index++) {
        if (shared_memory_claim_client_slot(&mapping, index) == 0) {
            break;
        }
    }

    assert(index < CHAT_MAX_CLIENTS);
    ClientSlot *slot = &shared->clients[index];
    assert(shared_memory_clear_client_slot(slot) == 0);
    slot->pid = getpid();
    slot->session_id = shared->next_session_id++;
    strcpy(slot->login, "fault");
    slot->state = CLIENT_SLOT_ACTIVE;

    assert(pthread_mutex_lock(&slot->inbox.mutex) == 0);
    printf("%ld READY\n", (long)getpid());
    fflush(stdout);

    for (;;) {
        pause();
    }
}

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "hold") == 0) {
        hold_client_locks();
    } else {
        check_queue();
    }

    return 0;
}
