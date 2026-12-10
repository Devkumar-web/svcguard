#include "events.h"
#include <string.h>

bool event_append(struct event_ring *ring, const char *fields)
{
    size_t length = strlen(fields);
    if (length >= EVENT_FIELDS || ring->newest == UINT64_MAX) return false;
    memcpy(ring->records[ring->newest % EVENT_CAPACITY], fields, length + 1);
    ++ring->newest;
    return true;
}

uint64_t event_oldest(const struct event_ring *ring)
{
    if (!ring->newest) return 0;
    return ring->newest > EVENT_CAPACITY ? ring->newest - EVENT_CAPACITY + 1 : 1;
}

enum event_position event_after(const struct event_ring *ring, uint64_t cursor,
                                const char **fields)
{
    *fields = NULL;
    if (cursor > ring->newest) return EVENT_FUTURE;
    if (cursor == ring->newest) return EVENT_END;
    if (cursor + 1 < event_oldest(ring)) return EVENT_GAP;
    *fields = ring->records[cursor % EVENT_CAPACITY];
    return EVENT_NEXT;
}
