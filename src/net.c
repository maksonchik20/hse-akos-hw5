#include "net.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

volatile sig_atomic_t net_stopped;

int64_t net_milliseconds(void)
{
    struct timespec time;
    if (clock_gettime(CLOCK_MONOTONIC, &time) < 0) return -1;
    return (int64_t)time.tv_sec * 1000 + time.tv_nsec / 1000000;
}

static char *numbers(char *text, uint64_t *values, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        if (*text < '0' || *text > '9') return NULL;
        char *end;
        errno = 0;
        unsigned long long value = strtoull(text, &end, 10);
        if (errno || *end != (i + 1 == count ? '\n' : ' ')) return NULL;
        values[i] = (uint64_t)value;
        text = end + 1;
    }
    return text;
}

int net_socket(const char *ip, const char *port, int server)
{
    char *end;
    errno = 0;
    unsigned long number = strtoul(port, &end, 10);
    struct sockaddr_in address = {.sin_family = AF_INET};
    if (*port < '0' || *port > '9' || errno || *end || !number || number > 65535 ||
        inet_pton(AF_INET, ip, &address.sin_addr) != 1) { errno = EINVAL; return -1; }
    address.sin_port = htons((uint16_t)number);
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    int result = server ? bind(fd, (struct sockaddr *)&address, sizeof(address))
                        : connect(fd, (struct sockaddr *)&address, sizeof(address));
    if (!result) {
        int flags = fcntl(fd, F_GETFL);
        result = flags < 0 ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
    if (result < 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

int net_receive(int fd, Packet *packet, struct sockaddr_in *address)
{
    char text[512];
    socklen_t length = sizeof(*address);
    ssize_t size = recvfrom(fd, text, sizeof(text) - 1, 0, (struct sockaddr *)address, &length);
    if (size < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? 0 : -1;
    if (size == 0 || (size_t)size == sizeof(text) - 1 || memchr(text, 0, (size_t)size)) return 0;
    text[size] = 0;
    uint64_t v[7];
    char *end = numbers(text, v, 7);
    if (!end || *end || !v[0] || !v[1] || v[2] < ROLE_FLOWER || v[2] > ROLE_OBSERVER ||
        v[3] < CMD_JOIN || v[3] > CMD_READ || v[4] > GARDENER_FINISH || v[5] > MAX_ENTITIES ||
        (v[2] == ROLE_OBSERVER ? v[5] != 0 : v[5] == 0)) return 0;
    *packet = (Packet){.session = v[0], .seq = v[1], .role = (enum Role)v[2], .command = (enum Cmd)v[3],
                      .request = {.action = (enum Action)v[4], .id = (unsigned)v[5], .request = v[6]}};
    return 1;
}

int net_send(int fd, const struct sockaddr_in *address, const Answer *a)
{
    char text[1400];
    const Reply *r = &a->reply;
    int n = snprintf(text, sizeof(text),
        "%" PRIu64 " %" PRIu64 " %u %" PRIu64 " %" PRIu64 " %" PRIu64
        " %" PRIu64 " %" PRIu64 " %u\n%s",
        a->session, a->seq, (unsigned)a->status, r->request, r->wait_ms, r->age,
        r->wilt_after, r->dry_after, (unsigned)r->state, a->text);
    if (n < 0 || (size_t)n >= sizeof(text)) { errno = EMSGSIZE; return -1; }
    ssize_t sent = sendto(fd, text, (size_t)n, 0, (const struct sockaddr *)address, sizeof(*address));
    if (sent == n) return 0;
    if (sent >= 0) errno = EIO;
    return -1;
}

int net_post(int fd, const Packet *p)
{
    char text[256];
    int n = snprintf(text, sizeof(text), "%" PRIu64 " %" PRIu64 " %u %u %u %u %" PRIu64 "\n",
                     p->session, p->seq, (unsigned)p->role, (unsigned)p->command,
                     (unsigned)p->request.action, p->request.id, p->request.request);
    if (n < 0 || (size_t)n >= sizeof(text)) { errno = EMSGSIZE; return -1; }
    ssize_t sent = send(fd, text, (size_t)n, 0);
    if (sent == n) return 0;
    if (sent >= 0) errno = EIO;
    return -1;
}

static int receive_answer(int fd, Answer *a)
{
    char text[1400];
    ssize_t size = recv(fd, text, sizeof(text) - 1, 0);
    if (size < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? 0 : -1;
    if (size == 0 || (size_t)size == sizeof(text) - 1 || memchr(text, 0, (size_t)size)) return 0;
    text[size] = 0;
    uint64_t v[9];
    char *body = numbers(text, v, 9);
    if (!body || !v[0] || !v[1] || v[2] > STATUS_ERROR || v[8] > DEAD_OVERWATER ||
        strlen(body) >= sizeof(a->text)) return 0;
    *a = (Answer){.session = v[0], .seq = v[1], .status = (enum Status)v[2],
        .reply = {.request = v[3], .wait_ms = v[4], .age = v[5], .wilt_after = v[6],
                  .dry_after = v[7], .state = (enum State)v[8]}};
    memcpy(a->text, body, strlen(body) + 1);
    return 1;
}

int net_call(int fd, const Packet *packet, Answer *answer)
{
    int64_t now = net_milliseconds(), retry = now, deadline = now + 5000;
    if (now < 0) return -1;
    while (!net_stopped) {
        now = net_milliseconds();
        if (now < 0) return -1;
        if (now >= deadline) { errno = ETIMEDOUT; return -1; }
        if (now >= retry) {
            if (net_post(fd, packet) < 0) return -1;
            retry = now + 150; // Повторяем тот же seq: сервер не выполнит действие дважды.
        }
        struct pollfd waiter = {.fd = fd, .events = POLLIN};
        int timeout = (int)((retry < deadline ? retry : deadline) - now);
        int ready = poll(&waiter, 1, timeout);
        if (ready < 0 && errno != EINTR) return -1;
        if (ready <= 0) continue;
        int got = receive_answer(fd, answer);
        if (got < 0) return -1;
        if (got && answer->session == packet->session && answer->seq == packet->seq) return 0;
    }
    errno = EINTR;
    return -1;
}
