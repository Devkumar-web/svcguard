#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Independent observation outside the daemon's event stream. */
static void write_snapshot(const char *path, int argc, char **argv)
{
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s.%ld", path, (long)getpid()) >= (int)sizeof(tmp))
        _exit(91);
    DIR *fds = opendir("/proc/self/fd");
    if (!fds) _exit(92);
    unsigned extra = 0;
    struct dirent *entry;
    while ((entry = readdir(fds))) {
        int fd = atoi(entry->d_name);
        if (fd > 2 && fd != dirfd(fds)) ++extra;
    }
    closedir(fds);
    FILE *f = fopen(tmp, "wx");
    if (!f) _exit(93);
    char cwd[PATH_MAX];
    struct stat null, st;
    int null_count = 0, masks = 0, ignored = 0;
    if (stat("/dev/null", &null) < 0) _exit(94);
    for (int i = 0; i < 3; ++i)
        if (!fstat(i, &st) && S_ISCHR(st.st_mode) && st.st_rdev == null.st_rdev) ++null_count;
    sigset_t mask;
    sigprocmask(SIG_SETMASK, NULL, &mask);
    for (int sig = 1; sig < NSIG; ++sig) {
        struct sigaction a;
        if (sigismember(&mask, sig) == 1) ++masks;
        if (!sigaction(sig, NULL, &a) && a.sa_handler == SIG_IGN) ++ignored;
    }
    fprintf(f, "pid=%ld\nppid=%ld\nextra=%u\nnull=%d\nmask=%d\nignored=%d\n"
            "cwd=%s\numask=%o\n", (long)getpid(), (long)getppid(), extra, null_count,
            masks, ignored, getcwd(cwd,sizeof(cwd)), (unsigned)umask(0077));
    for (char **env = environ; *env; ++env) fprintf(f, "env=%s\n", *env);
    for (int i = 3; i < argc; ++i) fprintf(f, "arg=%s\n", argv[i]);
    if (fclose(f) || rename(tmp, path)) _exit(95);
}

static void done(int sig) { (void)sig; _exit(0); }

int main(int argc, char **argv)
{
    if (argc < 2) return 90;
    if (!strcmp(argv[1], "exit")) return argc == 3 ? atoi(argv[2]) : 90;
    if (!strcmp(argv[1], "signal")) { raise(SIGUSR1); return 90; }
    if (argc < 3) return 90;
    if (!strcmp(argv[1], "append")) {
        int fd = open(argv[2], O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (fd < 0) return 96;
        int failed = write(fd, "started\n", 8) != 8;
        close(fd);
        return failed;
    }
    if (!strcmp(argv[1], "hold")) signal(SIGTERM, done);
    if (!strcmp(argv[1], "ignore")) signal(SIGTERM, SIG_IGN);
    write_snapshot(argv[2], argc, argv);
    if (!strcmp(argv[1], "snapshot")) return 0;
    if (!strcmp(argv[1], "gate") && argc == 4) {
        while (access(argv[3], F_OK) < 0 && errno == ENOENT)
            nanosleep(&(struct timespec){.tv_nsec=1000000}, NULL);
        return 0;
    }
    for (;;) pause();
}
