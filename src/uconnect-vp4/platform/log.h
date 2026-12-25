/*
 * The log of a receiver lies in the radio's memory, and a phone can cause lines without end: a file that is full begins anew.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

enum { LOG_MOST = 512 << 10 };

/* Before each line, by whoever has the lock for them */
static void bound_log(void)
{
    struct stat s;

    if (!fstat(STDOUT_FILENO, &s) && S_ISREG(s.st_mode) && s.st_size > LOG_MOST && !ftruncate(STDOUT_FILENO, 0)) {
        lseek(STDOUT_FILENO, 0, SEEK_SET);
        puts("the log was full and begins anew");
    }
}
