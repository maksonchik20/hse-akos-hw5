#ifndef NET_H
#define NET_H
#include "model.h"
#include <netinet/in.h>
#include <signal.h>

enum Role { ROLE_FLOWER = 1, ROLE_GARDENER, ROLE_OBSERVER };
enum Status { STATUS_OK, STATUS_WAIT, STATUS_BUSY, STATUS_STOP, STATUS_ERROR };
enum Cmd { CMD_JOIN = 1, CMD_MODEL, CMD_PING, CMD_LEAVE, CMD_READ };
typedef struct {
    uint64_t session, seq;
    enum Role role;
    enum Cmd command;
    Request request;
} Packet;
typedef struct {
    uint64_t session, seq;
    enum Status status;
    Reply reply;
    char text[1024];
} Answer;

extern volatile sig_atomic_t net_stopped;
int64_t net_milliseconds(void);
int net_socket(const char *ip, const char *port, int server);
int net_receive(int fd, Packet *packet, struct sockaddr_in *address);
int net_send(int fd, const struct sockaddr_in *address, const Answer *answer);
int net_post(int fd, const Packet *packet);
/* Номер seq увеличивает вызывающий код; при повторе пакет остаётся тем же. */
int net_call(int fd, const Packet *packet, Answer *answer);
#endif
