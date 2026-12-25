/*
 * Runs in place of a driver of the radio for telephones, under its name, and becomes that driver a little later. The drivers keep a
 * phone for themselves, so the receivers have to be first; a phone that they take is gone from this address then.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * enum-devices starts the drivers. It waits until one says that it runs (procmgr_daemon), and ends it, by the number that it was
 * started with, when the phone goes. So this says so at once, and execs the driver later. As a shell script, which cannot say
 * so, it did harm: if the phone went while the script still waited, enum-devices ended for good, and after that nothing got a driver.
 */
#include <libgen.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/procmgr.h>

enum { LONGEST = 60, FIRST = 3 };                   /* seconds: until a receiver runs, or never does; and for it to take the phone */

int main(int argc, char **argv)
{
    bool apple = strstr(argv[0], "/carplay/") != NULL;
    const char *waits = apple ? "/tmp/cp-waits" : "/tmp/aa-waits", *none = apple ? "/tmp/cp-none" : "";

    procmgr_daemon(0, PROCMGR_DAEMON_NOCLOSE);
    for (int n = 0; n < LONGEST && access(waits, F_OK) && access(none, F_OK); n++) {
        sleep(1);
    }
    if (access(none, F_OK)) {                       /* there: no receiver will come */
        sleep(FIRST);
    }
    argv[0] = basename(argv[0]);
    execvp(argv[0], argv);
    perror(argv[0]);
    return 1;
}
