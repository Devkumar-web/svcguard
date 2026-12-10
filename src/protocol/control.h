#ifndef SVCGUARD_CONTROL_H
#define SVCGUARD_CONTROL_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/un.h>
#include "../config/config.h"

enum { CTL_FRAME = 1024, CTL_INSTANCE = 32, CTL_FIELDS = 32, CTL_CLIENTS = 16 };
#define CTL_TIMEOUT_NS UINT64_C(1000000000)
enum ctl_verb { CTL_STATUS, CTL_START, CTL_STOP, CTL_RESTART, CTL_EVENT };
struct ctl_request {
    enum ctl_verb verb;
    char name[SG_NAME + 1], instance[CTL_INSTANCE + 1];
    uint64_t number;
};
struct ctl_reply {
    bool ok;
    char *type;
    size_t count;
    struct { char *key, *value; } fields[CTL_FIELDS];
};
bool ctl_number(const char *text, uint64_t *value);
bool ctl_instance(const char *text);
bool ctl_parse_request(char *text, struct ctl_request *request);
bool ctl_encode_request(const struct ctl_request *request, char frame[CTL_FRAME+1]);
bool ctl_parse_reply(char *text, struct ctl_reply *reply);
const char *ctl_field(const struct ctl_reply *reply, const char *key);
bool ctl_reply_number(const struct ctl_reply *reply, const char *key, uint64_t *value);
int ctl_address(int directory, struct sockaddr_un *address, socklen_t *length);
int ctl_peer(int fd);
int ctl_receive(int fd, char frame[CTL_FRAME+1]);
int ctl_send(int fd, const char *frame);
#endif
