/*
 * A limit for the files that a guest makes QEMU write: the log (-D) and the
 * log files of character devices. A guest that reports an error in a loop, or
 * prints one, would otherwise fill the host's disk.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/lockable.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "chardev/char.h"
#include "log_limit.h"

#define LOG_LIMIT       (1 * GiB)
#define LOG_CHECK_MS    1000

static bool too_long(int fd)
{
    struct stat st;

    return !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > LOG_LIMIT;
}

static int limit_chardev(Object *obj, void *opaque)
{
    Chardev *chr = (Chardev *)object_dynamic_cast(obj, TYPE_CHARDEV);

    if (chr) {
        QEMU_LOCK_GUARD(&chr->chr_write_lock);
        if (chr->logfd >= 0 && too_long(chr->logfd)) {
            close(chr->logfd);
            chr->logfd = -1;
            warn_report("log file of chardev %s is full", chr->label);
        }
    }
    return 0;
}

static void limit_logs(void *opaque)
{
    QEMUTimer **timer = opaque;
    Object *chardevs = object_resolve_path("/chardevs", NULL);
    FILE *log = qemu_log_trylock();
    bool full = log && too_long(fileno(log));

    qemu_log_unlock(log);
    if (full) {
        warn_report("the log is full: logging ends");
        qemu_set_log(0, NULL);
    }
    if (chardevs) {
        object_child_foreach(chardevs, limit_chardev, NULL);
    }
    timer_mod(*timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + LOG_CHECK_MS);
}

void log_limit_start(void)
{
    static QEMUTimer *timer;

    if (!timer) {
        timer = timer_new_ms(QEMU_CLOCK_REALTIME, limit_logs, &timer);
        limit_logs(&timer);
    }
}
