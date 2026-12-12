#include "protocol.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

/* Пишет IPC-адрес узла в буфер по каталогу запуска и ID */
void node_endpoint(char endpoint[ENDPOINT_SIZE], const char *directory, int id)
{
    snprintf(endpoint, ENDPOINT_SIZE, "ipc://%s/n%d", directory, id);
}

/* Создаёт сокет указанного типа с закрытием без ожидания очереди или возвращает NULL */
void *open_socket(void *context, int type)
{
    void *socket = zmq_socket(context, type);
    int linger = 0;
    if (socket != NULL && zmq_setsockopt(socket, ZMQ_LINGER, &linger, sizeof linger) < 0) {
        close_socket(socket);
        return NULL;
    }
    return socket;
}

/* Создаёт DEALER с меткой собственного ID и подключает его к адресу следующего узла */
void *open_link(void *context, const char *directory, int own_id, int next_id)
{
    void *socket = open_socket(context, ZMQ_DEALER);
    if (socket == NULL) {
        return NULL;
    }

    /* Сосед увидит эту метку в ROUTER и по ней отправит ответ назад */
    char identity[24];
    int length = snprintf(identity, sizeof identity, "node%d", own_id);
    char endpoint[ENDPOINT_SIZE];
    node_endpoint(endpoint, directory, next_id);
    if (zmq_setsockopt(socket, ZMQ_ROUTING_ID, identity, (size_t)length) < 0 ||
        zmq_connect(socket, endpoint) < 0) {
        close_socket(socket);
        return NULL;
    }
    return socket;
}

/* Открывает ROUTER на собственном адресе и включает проверку отправки по метке */
void *open_inbox(void *context, const char *directory, int id)
{
    void *socket = open_socket(context, ZMQ_ROUTER);
    if (socket == NULL) {
        return NULL;
    }

    int enabled = 1;
    char endpoint[ENDPOINT_SIZE];
    node_endpoint(endpoint, directory, id);
    if (zmq_setsockopt(socket, ZMQ_ROUTER_HANDOVER, &enabled, sizeof enabled) < 0 ||
        zmq_setsockopt(socket, ZMQ_ROUTER_MANDATORY, &enabled, sizeof enabled) < 0 ||
        zmq_bind(socket, endpoint) < 0) {
        close_socket(socket);
        return NULL;
    }
    return socket;
}

/* Закрывает созданный сокет, а NULL оставляет без обработки */
void close_socket(void *socket)
{
    if (socket != NULL) {
        zmq_close(socket);
    }
}

/* Выделяет кадр с заголовком и местом под данные, сами данные пишет вызывающий код */
int make_packet(Packet *packet, Header header, size_t payload_size)
{
    if (zmq_msg_init_size(&packet->frame, sizeof header + payload_size) < 0) {
        return -1;
    }
    packet->header = header;
    memcpy(zmq_msg_data(&packet->frame), &header, sizeof header);
    return 0;
}

/* Возвращает адрес первого байта данных после заголовка внутри открытого кадра */
char *packet_data(Packet *packet)
{
    /* Данные начинаются сразу после заголовка внутри того же кадра */
    return (char *)zmq_msg_data(&packet->frame) + sizeof packet->header;
}

/* Возвращает число байтов данных в кадре за вычетом размера заголовка */
size_t packet_size(Packet *packet)
{
    return zmq_msg_size(&packet->frame) - sizeof packet->header;
}

/* Отдаёт готовый кадр в очередь, а для ROUTER сначала передаёт метку соединения */
int forward_packet(void *socket, const Peer *peer, Packet *packet)
{
    if (socket == NULL) {
        return -1;
    }
    /* Только ROUTER нужен отдельный кадр с адресом получателя */
    if (peer != NULL &&
        zmq_send(socket, peer->data, peer->length, ZMQ_SNDMORE | ZMQ_DONTWAIT) < 0) {
        return -1;
    }

    int result;
    do {
        result = zmq_msg_send(&packet->frame, socket, ZMQ_DONTWAIT);
    } while (result < 0 && errno == EINTR);
    return result < 0 ? -1 : 0;
}

/* Собирает кадр из заголовка и данных, отправляет и закрывает временный объект */
int send_packet(void *socket, const Peer *peer, Header header,
                const char *payload, size_t payload_size)
{
    Packet packet;
    if (make_packet(&packet, header, payload_size) < 0) {
        return -1;
    }
    if (payload_size != 0) {
        memcpy(packet_data(&packet), payload, payload_size);
    }
    int result = forward_packet(socket, peer, &packet);
    close_packet(&packet);
    return result;
}

/* Читает одну часть без ожидания, при ошибке закрывает начатый объект кадра */
static int receive_frame(void *socket, zmq_msg_t *frame)
{
    if (zmq_msg_init(frame) < 0) {
        return -1;
    }
    int result;
    do {
        result = zmq_msg_recv(frame, socket, ZMQ_DONTWAIT);
    } while (result < 0 && errno == EINTR);
    if (result < 0) {
        zmq_msg_close(frame);
        return -1;
    }
    return 0;
}

/* Сохраняет метку при чтении из ROUTER, затем читает кадр и копирует его заголовок */
int receive_packet(void *socket, Peer *peer, Packet *packet)
{
    /* ROUTER добавляет метку отправителя перед пакетом, сохраняем её для ответа */
    if (peer != NULL) {
        zmq_msg_t identity;
        if (receive_frame(socket, &identity) < 0) {
            return -1;
        }
        peer->length = zmq_msg_size(&identity);
        int more = zmq_msg_more(&identity);
        if (peer->length <= sizeof peer->data) {
            memcpy(peer->data, zmq_msg_data(&identity), peer->length);
        }
        zmq_msg_close(&identity);
        if (!more) {
            return -1;
        }
    }
    if (receive_frame(socket, &packet->frame) < 0) {
        return -1;
    }
    if (zmq_msg_size(&packet->frame) < sizeof packet->header ||
        (peer != NULL && peer->length > sizeof peer->data)) {
        close_packet(packet);
        return -1;
    }
    memcpy(&packet->header, zmq_msg_data(&packet->frame), sizeof packet->header);
    return 0;
}

/* Освобождает содержимое кадра ZeroMQ после чтения или попытки отправки */
void close_packet(Packet *packet)
{
    zmq_msg_close(&packet->frame);
}
