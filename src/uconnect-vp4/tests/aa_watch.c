/*
 * Runs in the radio beside aa-receiver during long tests (bench_android_auto.py): says where the processor's time goes, each
 * second in which less than a fifth of it is left, and now and then how much memory, how many threads and files programs have.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * "aa_watch SECONDS LOG...": every SECONDS the second kind, with the size of all LOGs; and what is new in them, as it is. A line each:
 *   WATCH time gap idle  name/thread(priority) ms ...        gap: how long this second was. More than 1.1: even we had to wait
 *   USE time free  name=anonymous-kB/threads/files ... log=bytes
 */
#include <devctl.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/procfs.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum { THREADS = 3000, TOP = 6, MOST_LOGS = 4 };
typedef struct Thread { int pid, tid, priority; uint64_t used; } Thread;
static Thread old[THREADS], new[THREADS];
static int olds, news;

static uint64_t now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000ull + t.tv_nsec;
}

static int look_into(int pid)
{
    char path[32];
    snprintf(path, sizeof(path), "/proc/%d/as", pid);
    return open(path, O_RDONLY);
}

static const char *name(int pid, int fd)
{
    static struct { procfs_debuginfo info; char room[512]; } d;
    int own = fd < 0;

    memset(&d, 0, sizeof(d));
    fd = own ? look_into(pid) : fd;
    if (fd < 0 || devctl(fd, DCMD_PROC_MAPDEBUG_BASE, &d, sizeof(d), 0) != EOK || !d.info.path[0]) {
        strcpy(d.info.path, "?");
    }
    if (own && fd >= 0) {
        close(fd);
    }
    return basename(d.info.path);
}

static uint64_t used_by(const Thread *t, int *at)
{
    for (int i = 0; i < olds; i++, *at = (*at + 1) % olds) {        /* mostly in the same order as before */
        if (old[*at].pid == t->pid && old[*at].tid == t->tid) {
            return t->used > old[*at].used ? t->used - old[*at].used : 0;
        }
    }
    return t->used;
}

static void processor(double time, double gap)
{
    int best[TOP], bests = 0, at = 0;
    static uint64_t use[THREADS];
    uint64_t idle = 0;

    for (int i = 0; i < news; i++) {
        use[i] = used_by(&new[i], &at);
        if (new[i].pid == 1 && new[i].tid == 1) {
            idle = use[i];
            continue;
        }
        if (use[i] > 30000000) {
            int k = bests;

            if (bests < TOP) {
                bests++;
            } else if (use[best[--k]] >= use[i]) {
                continue;
            }
            for (best[k] = i; k > 0 && use[best[k - 1]] < use[best[k]]; k--) {
                int other = best[k - 1];
                best[k - 1] = best[k];
                best[k] = other;
            }
        }
    }
    if (olds && (idle < 200000000 || gap > 1.1)) {
        printf("WATCH %.1f gap %.2f idle %.0f ms ", time, gap, idle / 1e6);
        for (int k = 0; k < bests; k++) {
            const Thread *t = &new[best[k]];
            printf(" %s/%d(%d) %.0f", name(t->pid, -1), t->tid, t->priority, use[best[k]] / 1e6);
        }
        printf("\n");
    }
}

static int threads(int fd, int pid)
{
    procfs_status s;
    int n = 0;

    memset(&s, 0, sizeof(s));
    for (s.tid = 1; devctl(fd, DCMD_PROC_TIDSTATUS, &s, sizeof(s), 0) == EOK && news < THREADS; s.tid++, n++) {
        new[news++] = (Thread) { pid, s.tid, s.priority, s.sutime };
    }
    return n;
}

static void memory(int fd, int count)
{
    static procfs_mapinfo m[4000];
    static procfs_info info;
    uint64_t size = 0;
    int n = 0;

    if (devctl(fd, DCMD_PROC_PAGEDATA, m, sizeof(m), &n) == EOK) {
        n = n < (int)(sizeof(m) / sizeof(*m)) ? n : (int)(sizeof(m) / sizeof(*m));
        for (int i = 0; i < n; i++) {
            size += m[i].flags & MAP_ANON ? m[i].size : 0;
        }
    }
    devctl(fd, DCMD_PROC_INFO, &info, sizeof(info), 0);
    printf(" %s=%llu/%d/%u", name(0, fd), (unsigned long long)size >> 10, count, (unsigned)info.num_fdcons);
}

/* What is new in the log since the last time. A receiver that starts anew empties it */
static off_t follow(const char *path, off_t at)
{
    static char part[4096];
    struct stat s;
    int fd = open(path, O_RDONLY), n;

    if (fd < 0) {
        return 0;
    }
    if (!fstat(fd, &s) && s.st_size < at) {
        at = 0;
    }
    lseek(fd, at, SEEK_SET);
    while ((n = read(fd, part, sizeof(part))) > 0) {
        char *hole = memchr(part, 0, n);            /* the radio's /tmp makes a file longer first, and then fills it */
        int text = hole ? hole - part : n;

        fwrite(part, 1, text, stdout);
        at += text;
        if (text < n) {
            break;                                  /* the rest the next time */
        }
    }
    close(fd);
    return at;
}

int main(int argc, char **argv)
{
    struct sched_param urgent = { .sched_priority = 60 };
    int every = argc > 1 ? atoi(argv[1]) : 60;
    uint64_t last = now();
    off_t at[MOST_LOGS] = { 0 };
    int logs = argc - 2 < MOST_LOGS ? argc - 2 : MOST_LOGS;

    sched_setscheduler(0, SCHED_RR, &urgent);
    setvbuf(stdout, NULL, _IOFBF, 16384);
    for (int second = 1; ; second++) {
        for (int i = 0; i < 10; i++) {
            usleep(100000);
            for (int k = 0; k < logs; k++) {
                at[k] = follow(argv[2 + k], at[k]);
                fflush(stdout);
            }
        }
        uint64_t t = now();
        bool all = second % every == 0;
        struct dirent *e;
        struct stat s;
        DIR *d = opendir("/proc");

        news = 0;
        if (all) {
            printf("USE %.1f free=%lld", t / 1e9, stat("/proc", &s) ? -1LL : (long long)s.st_size >> 10);
        }
        while (d && (e = readdir(d))) {
            int pid = atoi(e->d_name), fd = pid ? look_into(pid) : -1;
            if (fd >= 0) {
                int count = threads(fd, pid);
                if (all && pid != 1) {
                    memory(fd, count);
                }
                close(fd);
            }
        }
        if (d) {
            closedir(d);
        }
        if (all) {
            long long size = 0;
            for (int k = 0; k < logs; k++) {
                size += stat(argv[2 + k], &s) ? 0 : (long long)s.st_size;
            }
            printf(" log=%lld\n", size);
        }
        processor(t / 1e9, (t - last) / 1e9);
        fflush(stdout);
        last = t;
        memcpy(old, new, news * sizeof(*new));
        olds = news;
    }
}
