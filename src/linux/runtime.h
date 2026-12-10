#ifndef SVCGUARD_RUNTIME_H
#define SVCGUARD_RUNTIME_H
#include <stdbool.h>
#include <stddef.h>
struct config;

struct runtime_dir {
    int dir, lock, marker, socket_node;
    bool socket_bound;
    char instance[33];
};
int runtime_private_dir(const char *path);
bool runtime_bind_control(struct runtime_dir *r, int listener);
bool runtime_manifest(const char *path, struct config *cfg);
bool runtime_acquire(struct runtime_dir *r, const char *path);
bool runtime_release(struct runtime_dir *r, bool clean);
/* The child validates the executable path again for each generation. */
int runtime_executable(const char *path, char *resolved, size_t capacity);
#endif
