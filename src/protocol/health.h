#ifndef SVCGUARD_HEALTH_H
#define SVCGUARD_HEALTH_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { HEALTH_FRAME = 96 };
enum health_kind { HEALTH_READY, HEALTH_PROGRESS };
struct health_packet {
    enum health_kind kind;
    uint64_t sequence, sample_ns;
};

bool health_parse(const char *data, size_t length, struct health_packet *packet);
enum health_read { HR_EMPTY, HR_PACKET, HR_CLOSED, HR_INVALID, HR_ERROR };
enum health_read health_receive(int fd, struct health_packet *packet);
/* Returns 1 on delivery, 0 on backpressure, -1 on channel failure. */
int health_send(int fd, const struct health_packet *packet);
#endif
