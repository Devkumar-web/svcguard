#define _GNU_SOURCE
#include "protocol/control.h"
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define RUN "/run/svcguard/"
#define MANIFEST RUN "study.conf"
#define WORKER "/usr/libexec/svcguard/sensor-worker"
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr,"SG_ERROR line=%d %s errno=%d\n",__LINE__,#x,errno); exit(1); } } while (0)

static int timed_socket(int family, int type) {
    int fd = socket(family,type|SOCK_CLOEXEC,0);
    REQUIRE(fd >= 0);
    struct timeval limit = {.tv_sec=1};
    REQUIRE(!setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&limit,sizeof limit));
    REQUIRE(!setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&limit,sizeof limit));
    return fd;
}

static bool ping(void) {
    int fd = timed_socket(AF_INET,SOCK_STREAM);
    struct sockaddr_in addr = {.sin_family=AF_INET,.sin_port=htons(6380),
                               .sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
    const char request[]="*1\r\n$4\r\nPING\r\n";
    char reply[7];
    bool ok = !connect(fd,(void*)&addr,sizeof addr) &&
        send(fd,request,sizeof request-1,MSG_NOSIGNAL)==sizeof request-1 &&
        recv(fd,reply,sizeof reply,MSG_WAITALL)==sizeof reply &&
        !memcmp(reply,"+PONG\r\n",sizeof reply);
    close(fd);
    return ok;
}

typedef unsigned long long Tick;
#define MS 1000000ULL
#define SEC (1000*MS)

static Tick now(void) {
    struct timespec ts;
    REQUIRE(!clock_gettime(CLOCK_MONOTONIC,&ts));
    return ts.tv_sec*SEC+ts.tv_nsec;
}

static char frame[CTL_FRAME+1];
static struct ctl_reply reply;
static void request(const char *cmd) {
    int fd=timed_socket(AF_UNIX,SOCK_SEQPACKET);
    struct sockaddr_un addr={.sun_family=AF_UNIX,.sun_path=RUN "control.sock"};
    REQUIRE(!connect(fd,(void*)&addr,sizeof addr) && !ctl_peer(fd));
    REQUIRE(!ctl_send(fd,cmd));
    struct pollfd p={.fd=fd,.events=POLLIN};
    REQUIRE(poll(&p,1,1500)==1 && !ctl_receive(fd,frame));
    close(fd);
    REQUIRE(ctl_parse_reply(frame,&reply) && reply.ok);
}

static Tick number(const char *key) {
    uint64_t n;
    REQUIRE(ctl_reply_number(&reply,key,&n));
    return n;
}

static void status(int i) {
    char cmd[64];
    snprintf(cmd,sizeof cmd,"V1 STATUS s%d",i);
    request(cmd);
    REQUIRE(!strcmp(reply.type,"STATUS"));
}

static pid_t launch(FILE *f) {
    REQUIRE(!ferror(f) && !fclose(f));
    f=fopen(MANIFEST,"r");
    REQUIRE(f);
    char line[256];
    while (fgets(line,sizeof line,f)) printf("SG_CONFIG %s",line);
    REQUIRE(!ferror(f) && !fclose(f));
    pid_t pid=fork();
    REQUIRE(pid>=0);
    if (!pid) {
        int fd=open("/dev/null",O_RDWR);
        if (fd<0 || dup2(fd,1)<0 || dup2(fd,2)<0) _exit(125);
        close(fd);
        execl("/usr/bin/svcguardd","svcguardd","--run",MANIFEST,(char*)NULL);
        _exit(127);
    }
    Tick until=now()+5*SEC;
    while (access(RUN "control.sock",F_OK)) {
        REQUIRE(now()<until && !waitpid(pid,NULL,WNOHANG));
        usleep(10000);
    }
    usleep(50000);
    return pid;
}

static void finish(pid_t pid) {
    REQUIRE(!kill(pid,SIGTERM));
    int code;
    Tick until=now()+10*SEC;
    pid_t r;
    while (!(r=waitpid(pid,&code,WNOHANG))) {
        REQUIRE(now()<until);
        usleep(10000);
    }
    REQUIRE(r==pid && WIFEXITED(code) && !WEXITSTATUS(code));
    REQUIRE(access(RUN "control.sock",F_OK) && errno==ENOENT);
    REQUIRE(access(RUN "active",F_OK) && errno==ENOENT);
}

static int entries(pid_t pid,bool children) {
    char path[128];
    snprintf(path,sizeof path,"/proc/%d/fd",pid);
    DIR *dir=opendir(children?"/proc":path);
    REQUIRE(dir);
    struct dirent *ent;
    int count=0;
    while ((ent=readdir(dir))) {
        int id;
        if (sscanf(ent->d_name,"%d",&id)!=1) continue;
        if (!children) { count++; continue; }
        snprintf(path,sizeof path,"/proc/%d/stat",id);
        FILE *f=fopen(path,"r");
        if (!f) continue;
        char line[1024];
        int parent;
        if (fgets(line,sizeof line,f) && strrchr(line,')') &&
            sscanf(strrchr(line,')')+1," %*c %d",&parent)==1 && parent==pid) count++;
        fclose(f);
    }
    closedir(dir);
    return count;
}

static void resource(pid_t pid) {
    char path[128],line[2048];
    snprintf(path,sizeof path,"/proc/%d/stat",pid);
    FILE *f=fopen(path,"r");
    REQUIRE(f && fgets(line,sizeof line,f) && strrchr(line,')'));
    fclose(f);
    char *part=strtok(strrchr(line,')')+1," ");
    Tick ticks=0;
    for (int i=3;i<=15;i++) {
        REQUIRE(part);
        if (i>=14) ticks+=strtoull(part,NULL,10);
        part=strtok(NULL," ");
    }
    Tick t=now();
    snprintf(path,sizeof path,"/proc/%d/smaps_rollup",pid);
    f=fopen(path,"r");
    REQUIRE(f);
    unsigned rss=0;
    while (fgets(line,sizeof line,f)) if (sscanf(line,"Rss: %u",&rss)==1) break;
    fclose(f);
    REQUIRE(rss);
    int fds=entries(pid,false),children=entries(pid,true);
    request("V1 EVENT - 0");
    printf("SG_RESOURCE %llu,%u,%llu,%ld,%d,%d,%llu,%llu\n",t,rss,ticks,
           sysconf(_SC_CLK_TCK),fds,children,number("overwritten"),number("newest"));
}

static void soak(int workers,int seconds) {
    FILE *f=fopen(MANIFEST,"w");
    REQUIRE(f);
    for (int i=0;i<(workers?workers:1);i++)
        fprintf(f,"[service s%d]\nexec=" WORKER "\narg=--period-ms\narg=250\narg=--phase\narg=aligned\nautostart=%s\n"
                  "health=fixed\nstartup_ms=3000\ntimeout_ms=1000\nstop_ms=2000\n",i,workers?"true":"false");
    pid_t pid=launch(f);
    sleep(3);
    Tick seq[8]={0};
    Tick start=now();
    for (int s=0;s<=seconds;s+=5) {
        Tick due=start+s*SEC;
        struct timespec ts={due/SEC,due%SEC};
        REQUIRE(!clock_nanosleep(CLOCK_MONOTONIC,TIMER_ABSTIME,&ts,NULL));
        resource(pid);
        if (s%60) continue;
        for (int i=0;i<workers;i++) {
            status(i);
            REQUIRE(number("generation")==1 && !number("retry_count") &&
                    number("progress_sequence")>seq[i] && !strcmp(ctl_field(&reply,"state"),"RUNNING"));
            seq[i]=number("progress_sequence");
        }
    }
    printf("SG_ELAPSED %llu\n",now()-start);
    finish(pid);
}

#include "study.inc"

int main(int argc,char **argv) {
    REQUIRE(argc==2 && getuid()==410);
    setvbuf(stdout,NULL,_IOLBF,0);
    if (!strcmp(argv[1],"ping")) {
        REQUIRE(ping());
        puts("SG_PONG");
    } else if (!strcmp(argv[1],"soak")) soak(8,3600);
    else if (!strcmp(argv[1],"idle")) soak(0,60);
    else if (!strcmp(argv[1],"load")) soak(8,60);
    else if (!strcmp(argv[1],"demo")) batch(101,1,1000,"fixed");
    else if (!strcmp(argv[1],"pilot")) study(true);
    else if (!strcmp(argv[1],"study")) study(false);
    else return 1;
    return 0;
}
