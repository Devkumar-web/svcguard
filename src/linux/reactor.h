#ifndef SVCGUARD_REACTOR_H
#define SVCGUARD_REACTOR_H
struct config;
int supervisor_run(const struct config *config, const char *runtime_path);
#endif
