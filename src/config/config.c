#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum field { EXEC, ARG, AUTOSTART, HEALTH, STARTUP, TIMEOUT, STOP, FIELD_COUNT };
static const char *const keys[] = {
    "exec", "arg", "autostart", "health", "startup_ms", "timeout_ms", "stop_ms"
};

struct parser {
    struct config *config;
    struct service_config *service;
    unsigned seen;
};

static char *trim(char *text)
{
    text += strspn(text, " \t");
    size_t length = strlen(text);
    while (length && (text[length - 1] == ' ' || text[length - 1] == '\t'))
        text[--length] = '\0';
    return text;
}

static const char *finish_section(const struct parser *p)
{
    if (!p->service)
        return NULL;
    if (!(p->seen & (1u << EXEC)))
        return "service requires exec";
    if (p->service->health == HEALTH_PROCESS && (p->seen & (1u << TIMEOUT)))
        return "timeout_ms requires fixed or adaptive health";
    return NULL;
}

bool config_service_name(const char *text)
{
    if (!text || *text < 'a' || *text > 'z') return false;
    size_t n = strlen(text);
    return n <= SG_NAME && strspn(text, "abcdefghijklmnopqrstuvwxyz0123456789_-") == n;
}

static const char *begin_section(struct parser *p, char *line)
{
    const char *error = finish_section(p);
    if (error)
        return error;
    size_t length = strlen(line);
    if (strncmp(line, "[service ", 9) || line[length - 1] != ']')
        return "expected [service NAME]";
    line[length - 1] = '\0';
    const char *name = line + 9;
    if (!config_service_name(name))
        return "invalid service name";
    if (p->config->count == SG_SERVICES)
        return "too many services";
    for (size_t i = 0; i < p->config->count; ++i)
        if (!strcmp(p->config->services[i].name, name))
            return "duplicate service name";
    p->service = &p->config->services[p->config->count++];
    *p->service = (struct service_config){
        .startup_ms = 3000, .timeout_ms = 1000, .stop_ms = 2000
    };
    strcpy(p->service->name, name);
    p->seen = 0;
    return NULL;
}

static bool parse_ms(const char *value, unsigned *out)
{
    if (*value == '\0' || value[strspn(value, "0123456789")] != '\0')
        return false;
    errno = 0;
    unsigned long number = strtoul(value, NULL, 10);
    if (errno || number < SG_MIN_MS || number > SG_MAX_MS)
        return false;
    *out = (unsigned)number;
    return true;
}

static const char *set_field(struct parser *p, enum field field, const char *value)
{
    struct service_config *s = p->service;
    if (!*value || strchr(value, '\t'))
        return "expected nonempty printable value";
    if (field != ARG && (p->seen & (1u << field)))
        return "duplicate setting";
    p->seen |= 1u << field;
    switch (field) {
    case EXEC:
        if (value[0] != '/' || strlen(value) >= SG_TEXT)
            return "exec requires an absolute path of at most 255 bytes";
        strcpy(s->executable, value);
        break;
    case ARG:
        if (s->arg_count == SG_ARGS || strlen(value) >= SG_TEXT)
            return "argument count or length exceeds limit";
        strcpy(s->args[s->arg_count++], value);
        break;
    case AUTOSTART:
        if (strcmp(value, "true") && strcmp(value, "false"))
            return "autostart expects true or false";
        s->autostart = !strcmp(value, "true");
        break;
    case HEALTH:
        if (!strcmp(value, "process")) s->health = HEALTH_PROCESS;
        else if (!strcmp(value, "fixed")) s->health = HEALTH_FIXED;
        else if (!strcmp(value, "adaptive")) s->health = HEALTH_ADAPTIVE;
        else return "unknown health mode";
        break;
    case STARTUP:
    case TIMEOUT:
    case STOP: {
        unsigned *ms = field == STARTUP ? &s->startup_ms :
                       field == TIMEOUT ? &s->timeout_ms : &s->stop_ms;
        if (!parse_ms(value, ms))
            return "duration must be an integer in 10..60000 ms";
        break;
    }
    default:
        return "unknown setting";
    }
    return NULL;
}

static const char *parse_line(struct parser *p, char *line)
{
    line = trim(line);
    if (!*line || *line == '#')
        return NULL;
    if (*line == '[')
        return begin_section(p, line);
    if (!p->service)
        return "setting outside a service";
    char *equals = strchr(line, '=');
    if (!equals)
        return "expected key=value";
    *equals = '\0';
    const char *key = trim(line);
    const char *value = trim(equals + 1);
    for (enum field field = EXEC; field < FIELD_COUNT; ++field)
        if (!strcmp(key, keys[field]))
            return set_field(p, field, value);
    return "unknown setting";
}

static bool parse_bytes(char *data, size_t size, struct config *config, FILE *diag)
{
    struct parser p = { .config = config };
    size_t offset = 0, number = 0;
    const char *error = NULL;
    while (offset < size && !error) {
        ++number;
        char *line = data + offset;
        char *newline = memchr(line, '\n', size - offset);
        size_t length = newline ? (size_t)(newline - line) : size - offset;
        offset += length + (newline != NULL);
        if (newline && length && line[length - 1] == '\r')
            --length;
        if (length > SG_LINE_BYTES)
            error = "line exceeds 1024 bytes";
        for (size_t i = 0; i < length && !error; ++i) {
            unsigned char c = (unsigned char)line[i];
            if (c != '\t' && (c < 32 || c > 126))
                error = "unexpected control or non-ASCII byte";
        }
        line[length] = '\0';
        if (!error)
            error = parse_line(&p, line);
    }
    if (!error)
        error = config->count ? finish_section(&p) : "no service sections";
    if (error)
        fprintf(diag, "configuration near line %zu: %s\n", number ? number : 1, error);
    return !error;
}

bool config_load_at(int dir, const char *path, struct config *config, FILE *diag)
{
    config->count = 0;
    int fd = openat(dir, path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        fprintf(diag, "cannot open configuration: %s\n", strerror(errno));
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) ||
        (st.st_uid != 0 && st.st_uid != geteuid()) || (st.st_mode & 0022)) {
        fputs("expected a regular owner-controlled configuration file\n", diag);
        close(fd);
        return false;
    }
    char *data = malloc(SG_FILE_BYTES + 1);
    if (!data) {
        fputs("unable to allocate configuration buffer\n", diag);
        close(fd);
        return false;
    }
    size_t used = 0;
    bool ok = true;
    while (used <= SG_FILE_BYTES) {
        ssize_t n = read(fd, data + used, SG_FILE_BYTES + 1 - used);
        if (n == 0)
            break;
        if (n < 0) {
            if (errno == EINTR)
                continue;
            fprintf(diag, "configuration read failed: %s\n", strerror(errno));
            ok = false;
            break;
        }
        used += (size_t)n;
    }
    close(fd);
    if (used > SG_FILE_BYTES) {
        fputs("configuration exceeds 65536 bytes\n", diag);
        ok = false;
    }
    if (ok)
        ok = parse_bytes(data, used, config, diag);
    free(data);
    return ok;
}

bool config_load(const char *path, struct config *config, FILE *diag)
{
    return config_load_at(AT_FDCWD, path, config, diag);
}
