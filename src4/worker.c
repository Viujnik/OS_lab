#include "worker.h"

#include "protocol.h"
#include "search.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    void *context;
    const char *directory;
    int id;
    void *inbox;
    Peer parent;
    void *next;
    void *search;
} Worker;

/* Читает задание из PAIR, разделяет текст и образец и возвращает ответ тем же сокетом */
static void *search_loop(void *socket)
{
    zmq_pollitem_t item = {.socket = socket, .events = ZMQ_POLLIN};
    for (;;) {
        if (zmq_poll(&item, 1, -1) < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        Packet packet;
        if (receive_packet(socket, NULL, &packet) < 0) {
            continue;
        }

        Header response = packet.header;
        size_t size = packet_size(&packet);
        /* value даёт границу между текстом и образцом внутри кадра */
        size_t text_length = (size_t)response.value;
        char *result = NULL;
        if (text_length <= MAX_TEXT_LENGTH && text_length < size &&
            size - text_length <= MAX_TEXT_LENGTH) {
            char *data = packet_data(&packet);
            result = find_substring(data, text_length, data + text_length,
                                    size - text_length);
        }
        close_packet(&packet);

        response.type = result == NULL ? FAILED : OK;
        send_packet(socket, NULL, response, result, result == NULL ? 0 : strlen(result));
        free(result);
    }
    close_socket(socket);
    return NULL;
}

/* Открывает сокет к новому ребёнку до закрытия старого, ID −1 снимает связь */
static int change_next(Worker *worker, int id)
{
    void *next = NULL;
    if (id != CONTROLLER_ID) {
        next = open_link(worker->context, worker->directory, worker->id, id);
        if (next == NULL) {
            return -1;
        }
    }
    /* Закрываем старую связь только после того, как создали новую */
    close_socket(worker->next);
    worker->next = next;
    return 0;
}

/* Пересылает чужую команду вниз, а свою выполняет либо передаёт потоку поиска */
static void handle_request(Worker *worker, Packet *packet)
{
    Header response = packet->header;
    if (response.target != worker->id) {
        if (forward_packet(worker->next, NULL, packet) == 0) {
            return;
        }
        response.type = UNAVAILABLE;
    } else if (response.type == EXEC) {
        /* Поиск уйдёт по PAIR, основной поток сразу вернётся в цикл */
        if (forward_packet(worker->search, NULL, packet) == 0) {
            return;
        }
        response.type = FAILED;
    } else if (response.type == SET_NEXT) {
        response.type = change_next(worker, response.value) == 0 ? OK : FAILED;
    } else {
        response.type = response.type == PING ? OK : FAILED;
    }
    send_packet(worker->inbox, &worker->parent, response, NULL, 0);
}

/* Пересылает готовые ответы вверх и затем читает запрос из ROUTER вместе с меткой
   родителя */
static int route_messages(Worker *worker)
{
    pid_t controller = getppid();
    if (controller == 1) {
        return 1;
    }

    while (getppid() == controller) {
        zmq_pollitem_t items[] = {
            {.socket = worker->inbox, .events = ZMQ_POLLIN},
            {.socket = worker->next, .events = worker->next == NULL ? 0 : ZMQ_POLLIN},
            {.socket = worker->search, .events = ZMQ_POLLIN},
        };
        if (zmq_poll(items, 3, 250) < 0) {
            if (errno == EINTR) {
                continue;
            }
            return 1;
        }

        Packet packet;
        /* Сначала забираем готовый ответ, затем читаем команду, которая может сменить next */
        for (int i = 1; i <= 2; ++i) {
            if ((items[i].revents & ZMQ_POLLIN) &&
                receive_packet(items[i].socket, NULL, &packet) == 0) {
                forward_packet(worker->inbox, &worker->parent, &packet);
                close_packet(&packet);
            }
        }
        Peer parent;
        if ((items[0].revents & ZMQ_POLLIN) &&
            receive_packet(worker->inbox, &parent, &packet) == 0) {
            worker->parent = parent;
            handle_request(worker, &packet);
            close_packet(&packet);
        }
    }
    return 0;
}

/* Создаёт сокеты и поток поиска, запускает пересылку и закрывает ресурсы при выходе */
int run_worker(const char *directory, int id, int next_id)
{
    Worker worker = {.context = zmq_ctx_new(), .directory = directory, .id = id};
    if (worker.context == NULL) {
        return 1;
    }

    /* inproc связывает два потока через их отдельные сокеты в одном процессе */
    const char *search_endpoint = "inproc://search";
    worker.inbox = open_inbox(worker.context, directory, id);
    worker.search = open_socket(worker.context, ZMQ_PAIR);
    void *thread_socket = open_socket(worker.context, ZMQ_PAIR);
    int status = 1;
    pthread_t thread;
    if (worker.inbox != NULL && worker.search != NULL && thread_socket != NULL &&
        change_next(&worker, next_id) == 0 &&
        zmq_bind(worker.search, search_endpoint) == 0 &&
        zmq_connect(thread_socket, search_endpoint) == 0 &&
        pthread_create(&thread, NULL, search_loop, thread_socket) == 0) {
        status = route_messages(&worker);
        zmq_ctx_shutdown(worker.context);
        pthread_join(thread, NULL);
    } else {
        close_socket(thread_socket);
    }
    close_socket(worker.next);
    close_socket(worker.search);
    close_socket(worker.inbox);
    zmq_ctx_term(worker.context);
    return status;
}
