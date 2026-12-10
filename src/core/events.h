#ifndef SVCGUARD_EVENTS_H
#define SVCGUARD_EVENTS_H
#include <stdbool.h>
#include <stdint.h>

enum { EVENT_CAPACITY = 256, EVENT_FIELDS = 512 };
struct event_ring {
    uint64_t newest;
    char records[EVENT_CAPACITY][EVENT_FIELDS];
};
enum event_position { EVENT_NEXT, EVENT_GAP, EVENT_END, EVENT_FUTURE };
bool event_append(struct event_ring *ring, const char *fields);
uint64_t event_oldest(const struct event_ring *ring);
enum event_position event_after(const struct event_ring *ring, uint64_t cursor,
                                const char **fields);
#endif
