#define _GNU_SOURCE
#include "runtime.h"
#include "../protocol/control.h"
#include "../config/config.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

static bool trusted(uid_t owner)
{
    return owner == 0 || owner == geteuid();
}

static int deny(void)
{
    errno = EPERM;
    return -1;
}

static int check_directory(int fd)
{
    struct stat st;
    if (fstat(fd, &st) < 0)
        return -1;
    if (!trusted(st.st_uid) || ((st.st_mode & 0022) && !(st.st_mode & S_ISVTX)))
        return deny();
    return 0;
}

/* Follow directory components by FD. A trusted sticky temporary directory
 * may contain a private, owner-controlled directory. Runtime and config
 * paths disallow symlinks. The executable resolver also checks link targets. */
static int directory(const char *path)
{
    char full[PATH_MAX];
    if (*path == '/') {
        if (strlen(path) >= sizeof(full)) { errno = ENAMETOOLONG; return -1; }
        strcpy(full, path);
    } else {
        if (!getcwd(full, sizeof(full)))
            return -1;
        size_t n = strlen(full);
        if (strlen(path) + n + 2 > sizeof(full)) { errno = ENAMETOOLONG; return -1; }
        full[n] = '/';
        strcpy(full + n + 1, path);
    }
    int fd = open("/", O_PATH | O_DIRECTORY | O_CLOEXEC);
    char *save = NULL;
    for (char *part = strtok_r(full, "/", &save); fd >= 0; part = strtok_r(NULL, "/", &save)) {
        if (check_directory(fd) < 0) {
            int error = errno; close(fd); errno = error; return -1;
        }
        if (!part)
            break;
        int next = openat(fd, part, O_PATH | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        int error = errno;
        close(fd);
        fd = next;
        errno = error;
    }
    return fd;
}

static int parent_dir(const char *path, const char **leaf)
{
    char parent[PATH_MAX];
    const char *slash = strrchr(path, '/');
    *leaf = slash ? slash + 1 : path;
    if (!**leaf || strcmp(*leaf, ".") == 0 || strcmp(*leaf, "..") == 0) {
        errno = EINVAL; return -1;
    }
    if (!slash)
        return directory(".");
    size_t n = slash == path ? 1 : (size_t)(slash - path);
    if (n >= sizeof(parent)) { errno = ENAMETOOLONG; return -1; }
    memcpy(parent, path, n);
    parent[n] = 0;
    return directory(parent);
}

bool runtime_manifest(const char *path, struct config *cfg)
{
    const char *leaf;
    int dir = parent_dir(path, &leaf);
    if (dir < 0) { perror("configuration directory"); return false; }
    bool ok = config_load_at(dir, leaf, cfg, stderr);
    close(dir);
    return ok;
}

/* Resolve every link target one component at a time. Checking just realpath's
 * final result would discard information about writable intermediate paths.
 * The trusted deployment owner keeps the release tree stable during launch. */
int runtime_executable(const char *path, char *resolved, size_t capacity)
{
    char pending[PATH_MAX], target[PATH_MAX];
    if (path[0] != '/' || capacity < 2) { errno = EINVAL; return -1; }
    if (strlen(path) >= sizeof(pending)) { errno = ENAMETOOLONG; return -1; }
    strcpy(pending, path);
    strcpy(resolved, "/");
    unsigned links = 0;
    char *part = pending;
    while (*part) {
        while (*part == '/') ++part;
        if (!*part) break;
        char *rest = part + strcspn(part, "/");
        bool more = *rest != 0;
        if (more) *rest++ = 0;
        if (strcmp(part, ".") == 0 || strcmp(part, "..") == 0) {
            if (part[1] == '.') {
                char *slash = strrchr(resolved, '/');
                if (slash == resolved) resolved[1] = 0;
                else *slash = 0;
            }
            part = rest;
            continue;
        }
        size_t parent_length = strlen(resolved);
        size_t separator = parent_length != 1;
        if (parent_length + separator + strlen(part) >= capacity) {
            errno = ENAMETOOLONG; return -1;
        }
        if (separator) resolved[parent_length] = '/';
        strcpy(resolved + parent_length + separator, part);
        struct stat st;
        if (lstat(resolved, &st) < 0) return -1;
        if (!trusted(st.st_uid)) return deny();
        if (S_ISLNK(st.st_mode)) {
            if (++links > 40) { errno = ELOOP; return -1; }
            ssize_t n = readlink(resolved, target, sizeof(target));
            if (n < 0) return -1;
            size_t tail = strlen(rest);
            if ((size_t)n + more + tail >= sizeof(pending)) {
                errno = ENAMETOOLONG; return -1;
            }
            memmove(pending + n + more, rest, tail + 1);
            memcpy(pending, target, (size_t)n);
            if (more) pending[n] = '/';
            resolved[target[0] == '/' ? 1 : parent_length] = 0;
            part = pending;
            continue;
        }
        if (more) {
            if (!S_ISDIR(st.st_mode)) { errno = ENOTDIR; return -1; }
            if ((st.st_mode & 0022) && !(st.st_mode & S_ISVTX)) return deny();
        } else {
            if (!S_ISREG(st.st_mode) || (st.st_mode & (0022 | S_ISUID | S_ISGID)))
                return deny();
            if (getxattr(resolved, "security.capability", NULL, 0) >= 0) return deny();
            if (errno == ENODATA || errno == ENOTSUP) return 0;
            return -1;
        }
        part = rest;
    }
    errno = EACCES;
    return -1;
}

static bool same_file(int dir, const char *name, int fd)
{
    struct stat a, b;
    if (fstat(fd, &a) < 0 || fstatat(dir, name, &b, AT_SYMLINK_NOFOLLOW) < 0)
        return false;
    if (a.st_dev != b.st_dev || a.st_ino != b.st_ino || a.st_nlink != 1) {
        errno = ESTALE;
        return false;
    }
    return true;
}

int runtime_private_dir(const char *path)
{
    int fd = directory(path);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) == 0) {
        if (st.st_uid == geteuid() && (st.st_mode & 07777) == 0700) return fd;
        errno = EPERM;
    }
    int error = errno;
    close(fd);
    errno = error;
    return -1;
}

bool runtime_bind_control(struct runtime_dir *r, int fd)
{
    struct sockaddr_un address;
    socklen_t length;
    if (ctl_address(r->dir, &address, &length) < 0) return false;
    mode_t old = umask(0177);
    int rc = bind(fd, (struct sockaddr *)&address, length);
    int error = errno;
    umask(old);
    if (rc < 0) { errno = error; return false; }
    r->socket_bound = true;
    r->socket_node = openat(r->dir, "control.sock", O_PATH | O_CLOEXEC | O_NOFOLLOW);
    struct stat st;
    if (r->socket_node < 0 || fstat(r->socket_node, &st) < 0) return false;
    if (!S_ISSOCK(st.st_mode) || (st.st_mode & 07777) != 0600 ||
        st.st_uid != geteuid() || st.st_nlink != 1) {
        close(r->socket_node);
        r->socket_node = -1;
        errno = ESTALE;
        return false;
    }
    return listen(fd, CTL_CLIENTS) == 0;
}

bool runtime_acquire(struct runtime_dir *r, const char *path)
{
    r->dir = runtime_private_dir(path);
    if (r->dir < 0) return false;
    struct stat st;
    r->lock = openat(r->dir, "instance.lock", O_RDWR | O_CREAT | O_CLOEXEC |
                     O_NOFOLLOW | O_NONBLOCK, 0600);
    if (r->lock < 0 || fstat(r->lock, &st) < 0)
        return false;
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 07777) != 0600) {
        errno = EPERM; return false;
    }
    if (flock(r->lock, LOCK_EX | LOCK_NB) < 0) {
        if (errno == EWOULDBLOCK) {
            fputs("runtime directory already has a supervisor\n", stderr);
            errno = EWOULDBLOCK;
        }
        return false;
    }
    if (!same_file(r->dir, "instance.lock", r->lock)) return false;
    if (fstatat(r->dir, "control.sock", &st, AT_SYMLINK_NOFOLLOW) == 0) {
        errno = EEXIST; return false;
    }
    if (errno != ENOENT)
        return false;
    unsigned char id[16];
    ssize_t n;
    do { n = getrandom(id, sizeof(id), 0); } while (n < 0 && errno == EINTR);
    if (n != sizeof(id)) { if (n >= 0) errno = EIO; return false; }
    char record[34];
    for (size_t i = 0; i < sizeof(id); ++i)
        snprintf(record + 2*i, 3, "%02x", id[i]);
    memcpy(r->instance, record, sizeof(r->instance));
    record[32] = '\n';
    r->marker = openat(r->dir, "active", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC |
                       O_NOFOLLOW, 0600);
    if (r->marker < 0) {
        if (errno == EEXIST) {
            fputs("unclean runtime: existing active marker; fresh boot required\n", stderr);
            errno = EEXIST;
        }
        return false;
    }
    do { n = write(r->marker, record, 33); } while (n < 0 && errno == EINTR);
    if (n != 33) { if (n >= 0) errno = EIO; return false; }
    return true;
}

bool runtime_release(struct runtime_dir *r, bool clean)
{
    bool ok = true;
    if (r->socket_bound) {
        ok = r->socket_node >= 0 && same_file(r->dir, "instance.lock", r->lock) &&
             same_file(r->dir, "control.sock", r->socket_node) &&
             unlinkat(r->dir, "control.sock", 0) == 0;
        if (r->socket_node >= 0) close(r->socket_node);
    }
    if (r->marker >= 0) {
        if (clean && ok)
            ok = same_file(r->dir, "instance.lock", r->lock) &&
                 same_file(r->dir, "active", r->marker) && unlinkat(r->dir, "active", 0) == 0;
        close(r->marker);
    }
    if (r->lock >= 0) close(r->lock);
    if (r->dir >= 0) close(r->dir);
    return ok;
}
