/* Test-only, guest-local paired experiment. Each seed supplies one worker
 * per profile. No pid or signal target is accepted from outside this batch. */
enum profile { STEADY, BURST, CRASH, BLOCKED, FORCED, PROFILES };
static const char *labels[]={"steady","burst","crash","blocked","forced"};
struct trial {
    int seed, reader, writer, handle, pid, replacement;
    enum profile kind;
    char input[80], observer[80];
    Tick first, sequence, due, onset, restore, recovered, delay, interval;
};
struct probe { Tick t, duration; bool ok, baseline; };

static void sample_file(struct trial *a) {
    FILE *f=fopen(RUN "next","wx");
    REQUIRE(f && fprintf(f,"%d\n",a->seed)>0 && !fclose(f));
    REQUIRE(!rename(RUN "next",a->input));
}

static void prepare(FILE *f,struct trial *a,int i,int seed,int timeout,const char *policy) {
    *a=(struct trial){.seed=seed,.kind=i%PROFILES,.writer=-1,.handle=-1};
    snprintf(a->input,sizeof a->input,RUN "in%d",i);
    snprintf(a->observer,sizeof a->observer,RUN "out%d",i);
    sample_file(a);
    struct sockaddr_un addr={.sun_family=AF_UNIX};
    strcpy(addr.sun_path,a->observer);
    a->reader=timed_socket(AF_UNIX,SOCK_DGRAM);
    REQUIRE(!bind(a->reader,(void*)&addr,sizeof addr));
    fprintf(f,"[service s%d]\nexec=%s\narg=--period-ms\narg=250\narg=--input\narg=%s\n"
              "arg=--observe\narg=%s\nautostart=true\nhealth=%s\nstartup_ms=3000\n"
              "timeout_ms=%d\nstop_ms=2000\n",i,a->kind==FORCED?"/usr/libexec/svcguard/stubborn":WORKER,
              a->input,a->observer,policy,timeout);
}

static void receive_samples(struct trial *a) {
    char buf[100];
    ssize_t n;
    while ((n=recv(a->reader,buf,sizeof buf-1,MSG_DONTWAIT))>0) {
        Tick t=now(),seq;
        int pid,value;
        char extra;
        buf[n]=0;
        REQUIRE(sscanf(buf,"%d %llu %d%c",&pid,&seq,&value,&extra)==3 && value==a->seed && pid>1);
        if (!a->first) {
            a->first=t;
            a->pid=pid;
            a->handle=syscall(SYS_pidfd_open,pid,0);
            REQUIRE(a->handle>=0);
        }
        if (a->pid==pid) {
            REQUIRE(seq==a->sequence+1);
            a->sequence=seq;
        } else if (!a->replacement) {
            REQUIRE(a->onset && seq==1);
            a->replacement=pid;
            if (t<=a->onset+30*SEC) a->recovered=t;
        }
    }
    REQUIRE(n<0 && (errno==EAGAIN || errno==EWOULDBLOCK));
}

static void inject(struct trial *a) {
    if (a->kind==CRASH) {
        a->onset=now();
        REQUIRE(!syscall(SYS_pidfd_send_signal,a->handle,SIGKILL,NULL,0));
    } else if (a->kind==STEADY) a->onset=now();
    else {
        REQUIRE(!mkfifo(RUN "fifo",0600));
        a->writer=open(RUN "fifo",O_RDWR|O_NONBLOCK|O_CLOEXEC);
        REQUIRE(a->writer>=0);
        a->onset=now();
        REQUIRE(!rename(RUN "fifo",a->input));
    }
}

/* A worker already reading the FIFO keeps its open inode. A fresh generation
 * opens the regular file. Bursts release the original blocked read as well. */
static void restore(struct trial *a) {
    if (a->kind==BURST) {
        if (now()<a->onset+a->delay) return;
    } else {
        char path[96];
        struct stat fifo,fd;
        REQUIRE(!fstat(a->writer,&fifo));
        bool held=false;
        for (int i=4;i<=6;i++) {
            snprintf(path,sizeof path,"/proc/%d/fd/%d",a->pid,i);
            if (!stat(path,&fd) && fd.st_dev==fifo.st_dev && fd.st_ino==fifo.st_ino) held=true;
        }
        if (!held) {
            struct pollfd p={.fd=a->handle,.events=POLLIN};
            if (!poll(&p,1,0)) return;
        }
    }
    sample_file(a);
    if (a->kind==BURST) REQUIRE(dprintf(a->writer,"%d\n",a->seed)>0);
    a->restore=now();
    /* Keep the writer open until the batch ends so EOF cannot release a hang. */
}

static void export_events(void) {
    for (unsigned cursor=0;;cursor++) {
        char cmd[64];
        snprintf(cmd,sizeof cmd,"V1 EVENT - %u",cursor);
        request(cmd);
        REQUIRE(!number("overwritten"));
        if (!strcmp(reply.type,"END")) break;
        REQUIRE(!strcmp(reply.type,"EVENT") && number("sequence")==cursor+1);
        printf("SG_EVENT");
        for (size_t j=0;j<reply.count;j++)
            printf(" %s=%s",reply.fields[j].key,reply.fields[j].value);
        putchar('\n');
    }
}

static void batch(int base,int seeds,int timeout,const char *policy) {
    struct trial a[30];
    struct probe probes[1200];
    int n=seeds*PROFILES, count=0;
    printf("SG_BATCH %d %d %s\n",base,timeout,policy);
    FILE *f=fopen(MANIFEST,"wx");
    REQUIRE(f);
    for (int i=0;i<n;i++) prepare(f,&a[i],i,base+i/PROFILES,timeout,policy);
    fprintf(f,"[service kv]\nexec=/opt/redis-project/server\nautostart=true\nhealth=process\n");
    Tick start=now(),next=start+SEC,origin=0;
    pid_t daemon=launch(f);
    for (;;) {
        bool warm=true,complete=true;
        for (int i=0;i<n;i++) {
            struct trial *x=&a[i];
            receive_samples(x);
            if (x->sequence<35) warm=false;
            if (!origin) continue;
            if (!x->onset && now()>=x->due) inject(x);
            if (x->writer>=0 && !x->restore) restore(x);
            if (!x->onset || (now()<x->onset+30*SEC &&
                (now()<x->onset+5*SEC || (x->kind>=CRASH && !x->recovered)))) complete=false;
        }
        if (origin && complete) break;
        REQUIRE(now()<start+55*SEC);
        if (!origin && warm) {
            for (int i=0;i<n;i++) {
                status(i);
                REQUIRE(number("pid")== (Tick)a[i].pid && number("generation")==1 &&
                        number("progress_sequence")>=33 && (!strcmp(policy,"fixed") || number("window")==32));
                a[i].interval=number("interval_ms");
            }
            origin=now();
            for (int i=0;i<n;i++) {
                unsigned v=(unsigned)a[i].seed*2654435761u;
                a[i].due=origin+(10+(v>>16)%151)*MS;
                a[i].delay=(300+v%601)*MS;
            }
        }
        if (now()>=next) {
            REQUIRE(count<1200);
            struct probe *p=&probes[count++];
            p->t=now();
            p->baseline=!origin;
            p->ok=ping();
            p->duration=now()-p->t;
            next=p->t+50*MS;
        }
        usleep(3000);
    }
    Tick end=now();
    request("V1 STATUS kv");
    REQUIRE(number("generation")==1 && !strcmp(ctl_field(&reply,"state"),"RUNNING"));
    Tick lag=number("max_timer_lag_ns");
    for (int i=0;i<n;i++) {
        struct trial *x=&a[i];
        status(i);
        if (x->recovered) REQUIRE(number("generation")>=2 && number("pid")== (Tick)x->replacement);
        printf("SG_TRIAL %d,%d,%s,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%d,%d,%llu,%llu,%llu\n",
               i,x->seed,labels[x->kind],start,x->first,x->onset,x->restore,x->recovered,end,
               x->delay,x->interval,x->pid,x->replacement,number("generation"),lag,x->due-origin);
    }
    export_events();
    finish(daemon);
    for (int i=0;i<count;i++) printf("SG_PROBE %llu,%llu,%d,%d\n",probes[i].t,probes[i].duration,
                                      probes[i].ok,probes[i].baseline);
    for (int i=0;i<n;i++) {
        close(a[i].reader);
        close(a[i].handle);
        if (a[i].writer>=0) close(a[i].writer);
        REQUIRE(!unlink(a[i].observer) && !unlink(a[i].input));
    }
    REQUIRE(!unlink(MANIFEST));
    puts("SG_BATCH_END");
}

static void study(bool pilot) {
    const int thresholds[]={1000,500,2000};
    for (int t=0;t<(pilot?1:3);t++)
        for (int b=0;b<(pilot?1:5);b++)
            for (int p=0;p<2;p++)
                batch(pilot?101:1+6*b,pilot?2:6,thresholds[t],(p+b+t)%2?"adaptive":"fixed");
}
