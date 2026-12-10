#include "../config/config.h"
#include "../linux/reactor.h"
#include "../linux/runtime.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool prepare_stdio(void)
{
    for (int fd = 0; fd < 3; ++fd) {
        if (fcntl(fd, F_GETFD) >= 0) continue;
        if (errno != EBADF) return false;
        int replacement = open("/dev/null", O_RDWR);
        if (replacement < 0) return false;
        if (replacement != fd) {
            /* Single-threaded startup fills holes in order. */
            close(replacement);
            return false;
        }
    }
    return true;
}

int main(int argc, char **argv)
{
    bool check = argc == 3 && strcmp(argv[1], "--check-config") == 0;
    bool run = (argc == 3 || (argc == 5 && strcmp(argv[3], "--runtime-dir") == 0)) &&
               strcmp(argv[1], "--run") == 0;
    if (!check && !run) {
        fputs("usage: svcguardd --check-config FILE\n"
              "       svcguardd --run FILE [--runtime-dir DIR]\n", stderr);
        return 2;
    }
    if (run && !prepare_stdio()) return 1;
    if (run && (geteuid() == 0 || getuid() != geteuid() || getgid() != getegid())) {
        fputs("run the supervisor under its unprivileged service account\n", stderr);
        return 1;
    }
    struct config *cfg = calloc(1, sizeof(*cfg));
    if (!cfg) { perror("configuration allocation"); return 1; }
    int rc = 1;
    if (check) {
        if (config_load(argv[2], cfg, stderr)) {
            printf("valid configuration (%zu services)\n", cfg->count);
            rc = 0;
        }
    } else if (runtime_manifest(argv[2], cfg)) {
        umask(0077);
        rc = supervisor_run(cfg, argc == 5 ? argv[4] : "/run/svcguard");
    }
    free(cfg);
    return rc;
}
