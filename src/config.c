#include "config.h"
#include "io.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    const char *name, *value;
    uint64_t *target, minimum, maximum;
    const uint64_t *count;
} Option;

static int invalid(const char *name)
{
    io_text(2, "Ошибка параметра: ");
    io_text(2, name);
    io_text(2, ".\n");
    return -1;
}

static char *trim(char *text)
{
    while (isspace((unsigned char)*text)) ++text;
    size_t n = strlen(text);
    while (n && isspace((unsigned char)text[n - 1])) text[--n] = '\0';
    return text;
}

static int read_config(const char *path, char *text, size_t capacity)
{
    int fd;
    do { fd = open(path, O_RDONLY); } while (fd < 0 && errno == EINTR);
    if (fd < 0) return io_error("открытие конфигурации");
    size_t used = 0;
    int result = 0;
    while (used < capacity - 1) {
        ssize_t n = read(fd, text + used, capacity - 1 - used);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            result = io_error("чтение конфигурации");
            break;
        }
        if (!n) break;
        used += (size_t)n;
    }
    if (close(fd) < 0) result = io_error("закрытие конфигурации");
    if (result < 0) return -1;
    if (used == capacity - 1 || memchr(text, 0, used)) return invalid("размер или содержимое файла");
    text[used] = '\0';
    return 0;
}

static int numbers(const char *text, uint64_t *values, uint64_t count,
                   uint64_t minimum, uint64_t maximum)
{
    size_t n = 0;
    for (;;) {
        while (isspace((unsigned char)*text)) ++text;
        if (n >= (count ? count : 1) || !isdigit((unsigned char)*text)) return -1;
        char *end;
        errno = 0;
        unsigned long long value = strtoull(text, &end, 10);
        if (errno || value < minimum || value > maximum) return -1;
        values[n++] = (uint64_t)value;
        while (isspace((unsigned char)*end)) ++end;
        if (!*end) break;
        if (*end != ',') return -1;
        text = end + 1;
    }
    if (n != 1 && n != count) return -1;
    for (size_t i = n; i < count; ++i) values[i] = values[0];
    return 0;
}

int config_load(Config *c, const char *path)
{
    memset(c, 0, sizeof(*c));
    /* Сначала читаем численность, затем списки скоростей. */
    Option options[] = {
        {"flowers", NULL, &c->flowers, 0, MAX_ENTITIES, NULL},
        {"gardeners", NULL, &c->gardeners, 0, MAX_ENTITIES, NULL},
        {"request-threshold", NULL, &c->request_threshold, 1, 1000000, NULL},
        {"death-threshold", NULL, &c->death_threshold, 1, 1000000, NULL},
        {"water-duration", NULL, &c->water_duration, 1, 1000000, NULL},
        {"recovery-duration", NULL, &c->recovery_duration, 1, 1000000, NULL},
        {"protection-interval", NULL, &c->protection_interval, 0, 1000000, NULL},
        {"duration", NULL, &c->duration, 0, 1000000, NULL},
        {"delay-ms", NULL, &c->delay_ms, 1, 60000, NULL},
        {"dry-rates", NULL, c->dry_rates, 1, 1000000, &c->flowers},
        {"speeds", NULL, c->speeds, 1, 1000000, &c->gardeners}
    };
    const size_t count = sizeof(options) / sizeof(options[0]);
    char text[65536], *rest;
    if (read_config(path, text, sizeof(text)) < 0) return -1;
    for (char *line = strtok_r(text, "\n", &rest); line; line = strtok_r(NULL, "\n", &rest)) {
        char *comment = strchr(line, '#');
        if (comment) *comment = '\0';
        char *key = trim(line);
        if (!*key) continue;
        char *value = strchr(key, '=');
        if (!value) return invalid("ожидается key=value");
        *value++ = '\0';
        key = trim(key);
        size_t i = 0;
        while (i < count && strcmp(options[i].name, key)) ++i;
        if (i == count || options[i].value) return invalid(key);
        options[i].value = trim(value);
    }
    for (size_t i = 0; i < count; ++i) {
        Option *o = &options[i];
        if (!o->value || numbers(o->value, o->target, o->count ? *o->count : 1,
                                 o->minimum, o->maximum) < 0) return invalid(o->name);
    }
    return c->request_threshold < c->death_threshold ? 0 : invalid("пороги заявки и засыхания");
}
