#include "net.h"
#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define OBSERVERS 64
#define PEERS (2 * MAX_ENTITIES + OBSERVERS)
#define LEASE_MS 2000

typedef struct {
    struct sockaddr_in address;
    uint64_t session, seq, last_seen;
    Answer cached;
    int active;
} Peer;

static void on_signal(int sig) { net_stopped = sig; }

static int same_address(const struct sockaddr_in *a, const struct sockaddr_in *b)
{
    return a->sin_port == b->sin_port && a->sin_addr.s_addr == b->sin_addr.s_addr;
}

static int locate(Peer *peers, const Config *c, const Packet *q, const struct sockaddr_in *from, uint64_t now)
{
    unsigned id = q->request.id;
    if (q->role == ROLE_FLOWER && id && id <= c->flowers) return (int)id - 1;
    if (q->role == ROLE_GARDENER && id && id <= c->gardeners) return MAX_ENTITIES + (int)id - 1;
    if (q->role != ROLE_OBSERVER || id) return -1;
    int available = -1;
    for (int i = 2 * MAX_ENTITIES; i < PEERS; ++i) {
        Peer *p = &peers[i];
        if (p->session == q->session && same_address(&p->address, from)) return i;
        if (available < 0 && (!p->active || now - p->last_seen >= LEASE_MS)) available = i;
    }
    return q->command == CMD_JOIN ? available : -1;
}

static int allowed(enum Role role, enum Action action)
{
    if (role == ROLE_FLOWER)
        return action == FLOWER_TICK || action == FLOWER_REQUEST || action == FLOWER_DRY || action == FLOWER_RECOVER;
    return role == ROLE_GARDENER &&
        (action == GARDENER_CHOOSE || action == GARDENER_CLAIM || action == GARDENER_FINISH);
}

static int read_record(Output *out, uint64_t offset, Answer *a)
{
    if (offset > INT64_MAX) { a->status = STATUS_ERROR; return 0; }
    ssize_t n = pread(out->fd, a->text, sizeof(a->text) - 1, (off_t)offset);
    if (n < 0) return -1;
    char *end = memchr(a->text, '\n', (size_t)n);
    if (end) n = end - a->text + 1;
    a->text[n] = '\0';
    a->reply.request = offset + (uint64_t)n;
    return (int)n;
}

static int run(int fd, const Config *c, Output *out, Model *model, Peer *peers)
{
    uint64_t tick = 0, start = 0;
    size_t registered = 0;
    const char *reason = NULL;
    int code = 0;
    if (io_text(1, "READY\n") < 0) return 1;
    for (;;) {
        int64_t timestamp = net_milliseconds();
        if (timestamp < 0) { io_error("чтение времени"); return 1; }
        uint64_t now = (uint64_t)timestamp;
        if (!reason) {
            if (start) tick = (now - start) / c->delay_ms;
            if (net_stopped) { reason = "interrupted"; code = 130; }
            else if (model_all_inactive(model)) reason = "all_inactive";
            else if (c->duration && tick >= c->duration) { tick = c->duration; reason = "time_limit"; }
            if (reason) {
                if (model_summary(model, tick, reason) < 0) { io_error("запись итогов"); code = 1; }
                printf("Сервер завершает сеанс: %s\n", reason);
            }
        }
        if (reason) {
            int connected = 0;
            for (int i = 0; i < PEERS; ++i)
                connected += peers[i].active && now - peers[i].last_seen < LEASE_MS;
            if (!connected) break;
        }
        struct pollfd poller = {.fd = fd, .events = POLLIN};
        int ready = poll(&poller, 1, 20);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) { io_error("ожидание UDP"); code = 1; break; }
        if (!ready) continue;
        Packet q;
        struct sockaddr_in from;
        int got = net_receive(fd, &q, &from);
        if (got < 0) { io_error("приём UDP"); code = 1; break; }
        if (!got) continue;
        Answer a = {.session = q.session, .seq = q.seq, .status = STATUS_OK};
        int index = locate(peers, c, &q, &from, now);
        if (index < 0) {
            a.status = STATUS_ERROR;
            net_send(fd, &from, &a);
            continue;
        }
        Peer *p = &peers[index];
        int known = p->session == q.session && same_address(&p->address, &from);
        /* Повтор датаграммы получает прежний ответ, не повторяя полив. */
        if (known && q.seq == p->seq) {
            if (p->active) p->last_seen = now;
            net_send(fd, &from, &p->cached);
            continue;
        }
        if (q.command == CMD_JOIN && !known) {
            if (reason) a.status = STATUS_STOP;
            else if (p->active && now - p->last_seen < LEASE_MS) a.status = STATUS_BUSY;
            else if (q.seq != 1) a.status = STATUS_ERROR;
            if (a.status != STATUS_OK) { net_send(fd, &from, &a); continue; }
            if (q.role != ROLE_OBSERVER && !p->session) ++registered;
            p->active = 1;
            p->address = from;
            p->session = q.session;
            p->seq = 0;
            printf("Подключён клиент: role=%d id=%u\n", q.role, q.request.id);
            if (!start && registered == c->flowers + c->gardeners) start = now;
        } else if (!known || !p->active ||
                   (q.seq != p->seq + 1 && !(q.command == CMD_LEAVE && q.seq > p->seq))) {
            a.status = STATUS_ERROR;
            net_send(fd, &from, &a);
            continue;
        }
        p->last_seen = now;
        if (q.command == CMD_LEAVE) {
            p->active = 0;
            printf("Отключён клиент: role=%d id=%u\n", q.role, q.request.id);
        } else if (q.command == CMD_READ && q.role == ROLE_OBSERVER) {
            int n = read_record(out, q.request.request, &a);
            if (n < 0) { io_error("чтение журнала"); a.status = STATUS_ERROR; }
            else if (!n && reason) a.status = STATUS_STOP;
        } else if (reason) {
            a.status = STATUS_STOP;
        } else if (q.command == CMD_MODEL && allowed(q.role, q.request.action)) {
            if (!start) a.status = STATUS_WAIT;
            else if (model_handle(model, &q.request, tick, &a.reply) < 0) {
                io_error("обработка команды");
                a.status = STATUS_STOP;
                reason = "error"; code = 1;
                model_summary(model, tick, reason);
            }
        } else if (q.command != CMD_JOIN && q.command != CMD_PING) {
            a.status = STATUS_ERROR;
        }
        p->seq = q.seq;
        p->cached = a;
        net_send(fd, &from, &a);
    }
    return code;
}

int main(int argc, char **argv)
{
    if (argc != 4) {
        int help = argc == 2 && !strcmp(argv[1], "--help");
        io_text(help ? 1 : 2, "Запуск: server IP PORT CONFIG\n");
        return help ? 0 : 2;
    }
    Config c;
    if (config_load(&c, argv[3]) < 0) return 2;
    struct sigaction action = {0};
    sigemptyset(&action.sa_mask);
    action.sa_handler = on_signal;
    if (sigaction(SIGINT, &action, NULL) || sigaction(SIGTERM, &action, NULL)) return 1;
    action.sa_handler = SIG_IGN;
    if (sigaction(SIGPIPE, &action, NULL)) return 1;
    setvbuf(stdout, NULL, _IOLBF, 0);
    int fd = net_socket(argv[1], argv[2], 1);
    if (fd < 0) { io_error("открытие UDP-сервера"); return 1; }
    Output out = {-1};
    Model *model = NULL;
    Peer *peers = NULL;
    int code = 1;
    if (output_open(&out, argv[3]) < 0) goto cleanup;
    model = model_create(&c, &out);
    peers = calloc(PEERS, sizeof(*peers));
    if (!model || !peers) { io_error("создание модели"); goto cleanup; }
    code = run(fd, &c, &out, model, peers);
cleanup:
    free(peers);
    model_destroy(model);
    if (output_close(&out) < 0 || close(fd) < 0) code = 1;
    return code;
}
