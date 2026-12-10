#ifndef SVCGUARD_CONFIG_H
#define SVCGUARD_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

enum {
    SG_SERVICES = 32, SG_NAME = 32, SG_TEXT = 256, SG_ARGS = 16,
    SG_FILE_BYTES = 65536, SG_LINE_BYTES = 1024, SG_MIN_MS = 10, SG_MAX_MS = 60000
};

enum health_mode { HEALTH_PROCESS, HEALTH_FIXED, HEALTH_ADAPTIVE };

struct service_config {
    char name[SG_NAME + 1];
    char executable[SG_TEXT];
    char args[SG_ARGS][SG_TEXT];
    size_t arg_count;
    bool autostart;
    enum health_mode health;
    unsigned startup_ms, timeout_ms, stop_ms;
};

struct config {
    struct service_config services[SG_SERVICES];
    size_t count;
};

bool config_service_name(const char *text);
/* The caller discards the entire output on error. Diagnostics never echo values. */
bool config_load_at(int dir, const char *path, struct config *config, FILE *diagnostics);
bool config_load(const char *path, struct config *config, FILE *diagnostics);

#endif
