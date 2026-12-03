#ifndef LAB678_PROTOCOL_H
#define LAB678_PROTOCOL_H

#include <stdint.h>
#include <zmq.h>

#define CONTROLLER_ID (-1)
#define ENDPOINT_SIZE 96

typedef enum {
    PING, SET_NEXT, EXEC,
    OK, UNAVAILABLE, FAILED
} MessageType;

/* За заголовком идут данные команды, в самом заголовке только числа */
typedef struct {
    uint64_t serial;
    MessageType type;
    int target;
    int value;
} Header;

typedef struct {
    zmq_msg_t frame;
    Header header;
} Packet;

typedef struct {
    char data[24];
    size_t length;
} Peer;

void node_endpoint(char endpoint[ENDPOINT_SIZE], const char *directory, int id);
void *open_socket(void *context, int type);
void *open_link(void *context, const char *directory, int own_id, int next_id);
void *open_inbox(void *context, const char *directory, int id);
void close_socket(void *socket);

int make_packet(Packet *packet, Header header, size_t payload_size);
char *packet_data(Packet *packet);
size_t packet_size(Packet *packet);
int forward_packet(void *socket, const Peer *peer, Packet *packet);
int send_packet(void *socket, const Peer *peer, Header header,
                const char *payload, size_t payload_size);
int receive_packet(void *socket, Peer *peer, Packet *packet);
void close_packet(Packet *packet);

#endif
