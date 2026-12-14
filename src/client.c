#include "net.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef ROLE
#error Select ROLE_FLOWER, ROLE_GARDENER or ROLE_OBSERVER
#endif

static void stop_client(int signal_number) { net_stopped = signal_number; }

static int call(int fd, Packet *p, enum Cmd command, Answer *answer)
{
    p->command = command;
    ++p->seq;
    if (net_call(fd, p, answer) < 0) return -1;
    if (answer->status == STATUS_STOP) {
        p->command = CMD_LEAVE;
        ++p->seq;
        net_post(fd, p);
    } else if (answer->status == STATUS_BUSY || answer->status == STATUS_ERROR) {
        io_text(2, answer->text[0] ? answer->text : "Сервер отклонил запрос.\n");
    }
    return answer->status;
}

static int pause_client(int fd, Packet *packet, uint64_t ms)
{
    while (ms && !net_stopped) {
        uint64_t part = ms > 100 ? 100 : ms;
        struct timespec delay = {0, (long)part * 1000000L};
        if (nanosleep(&delay, NULL) < 0 && errno != EINTR) return -1;
        if (net_stopped) break;
        ms -= part;
        if (ms || part == 100) {
            Answer answer;
            int status = call(fd, packet, CMD_PING, &answer);
            if (status != STATUS_OK && status != STATUS_WAIT) return status;
        }
    }
    return net_stopped ? -1 : STATUS_OK;
}

static int print_local(const Packet *p, const Reply *r, enum State *last_state, uint64_t *last_request)
{
    if (*last_state == r->state && *last_request == r->request) return 0;
    static const char *names[] = {"NORMAL", "WILTING", "WATERING", "RECOVERING", "DRIED", "DEAD_OVERWATER"};
    char text[160];
    snprintf(text, sizeof(text), "%s %u: state=%s request=%" PRIu64 "\n",
             ROLE == ROLE_FLOWER ? "Цветок" : "Садовник", p->request.id, names[r->state], r->request);
    *last_state = r->state;
    *last_request = r->request;
    return io_text(1, text);
}

static int run_client(int fd, Packet *packet)
{
    Answer answer;
    int status = call(fd, packet, CMD_JOIN, &answer);
    if (status != STATUS_OK && status != STATUS_WAIT) return status;
    packet->request.action = ROLE == ROLE_FLOWER ? FLOWER_TICK : GARDENER_CHOOSE;
    enum State last_state = (enum State)-1;
    uint64_t last_request = UINT64_MAX;
    while (!net_stopped) {
        enum Cmd command = ROLE == ROLE_OBSERVER ? CMD_READ : CMD_MODEL;
        status = call(fd, packet, command, &answer);
        if (status != STATUS_OK && status != STATUS_WAIT) return status;
        if (status == STATUS_WAIT) {
            status = pause_client(fd, packet, 50);
            if (status != STATUS_OK) return status;
            continue;
        }
        if (ROLE == ROLE_OBSERVER) {
            if (io_text(1, answer.text) < 0) return -1;
            packet->request.request = answer.reply.request;
            status = pause_client(fd, packet, answer.text[0] ? 0 : 30);
        } else {
            Reply view = answer.reply;
            if (ROLE == ROLE_FLOWER) {
                packet->request.action = flower_action(&view);
                if (packet->request.action != FLOWER_TICK) {
                    status = call(fd, packet, CMD_MODEL, &answer);
                    if (status != STATUS_OK) return status;
                    view = answer.reply;
                }
                packet->request.action = FLOWER_TICK;
            }
            if (print_local(packet, &view, &last_state, &last_request) < 0) return -1;
            if (ROLE == ROLE_FLOWER && (view.state == DRIED || view.state == DEAD_OVERWATER)) {
                while (!net_stopped) {
                    status = pause_client(fd, packet, 100);
                    if (status != STATUS_OK) return status;
                }
                break;
            }
            uint64_t wait = view.wait_ms;
            if (ROLE == ROLE_GARDENER) {
                if (view.state == WATERING) {
                    packet->request.action = GARDENER_FINISH;
                    wait = wait ? wait : 1;
                } else if (packet->request.action == GARDENER_CHOOSE && view.request) {
                    packet->request.action = GARDENER_CLAIM;
                    packet->request.request = view.request;
                    wait = 1;
                } else {
                    packet->request.action = GARDENER_CHOOSE;
                    packet->request.request = 0;
                    wait = 10;
                }
            }
            status = pause_client(fd, packet, wait);
        }
        if (status != STATUS_OK) return status;
    }
    return -1;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        io_text(1, ROLE == ROLE_OBSERVER ? "observer IP PORT\n" : "flower/gardener IP PORT ID\n");
        return 0;
    }
    if (argc != (ROLE == ROLE_OBSERVER ? 3 : 4)) {
        io_text(2, ROLE == ROLE_OBSERVER ? "Запуск: observer IP PORT\n" : "Запуск: flower/gardener IP PORT ID\n");
        return 2;
    }
    unsigned long id = 0;
    if (ROLE != ROLE_OBSERVER) {
        char *end;
        errno = 0;
        id = strtoul(argv[3], &end, 10);
        if (argv[3][0] < '0' || argv[3][0] > '9' || errno || *end || !id || id > MAX_ENTITIES) {
            io_text(2, "Номер участника должен быть от 1 до 1000.\n"); return 2;
        }
    }
    struct sigaction action = {0};
    sigemptyset(&action.sa_mask);
    action.sa_handler = stop_client;
    if (sigaction(SIGINT, &action, NULL) || sigaction(SIGTERM, &action, NULL)) return 1;
    action.sa_handler = SIG_IGN;
    if (sigaction(SIGPIPE, &action, NULL)) return 1;
    int fd = net_socket(argv[1], argv[2], 0);
    if (fd < 0) { io_error("адрес сервера / UDP"); return 2; }
    struct timespec now;
    if (clock_gettime(CLOCK_REALTIME, &now) < 0) { close(fd); return 1; }
    uint64_t session = (uint64_t)now.tv_sec * 1000000000 + (uint64_t)now.tv_nsec;
    Packet packet = {.session = session ? session : 1, .role = ROLE, .request = {.id = (unsigned)id}};
    int status = run_client(fd, &packet);
    if (status != STATUS_STOP) {
        if (!net_stopped && status < 0) io_error("обмен UDP");
        packet.command = CMD_LEAVE;
        ++packet.seq;
        net_post(fd, &packet);
    }
    close(fd);
    if (net_stopped) return 130;
    return status == STATUS_STOP ? 0 : status == STATUS_BUSY ? 2 : 1;
}
