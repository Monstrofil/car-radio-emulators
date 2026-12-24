/*
 * What the Vulkan process may still do. It holds a driver that compiles and
 * runs what the guest wrote, so it gets the files that a driver is loaded from
 * and, if it is to use a GPU, their device nodes; nothing else can be opened, no socket made, no
 * program started. Landlock and seccomp do that without privileges, and inside
 * other sandboxes as well.
 *
 * Left: whatever the kernel's GPU driver allows, reading /proc and /sys, and
 * processor time.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "confine.h"
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/landlock.h>
#include <linux/seccomp.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define FS_READ     (LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR)
#define FS_LOAD     (FS_READ | LANDLOCK_ACCESS_FS_EXECUTE)
#define FS_DEVICE   (FS_READ | LANDLOCK_ACCESS_FS_WRITE_FILE)
/* all that the first version knows: 13 kinds */
#define FS_ALL      ((LANDLOCK_ACCESS_FS_MAKE_SYM << 1) - 1)

static void allow(int rules, const char *path, uint64_t access)
{
    struct landlock_path_beneath_attr a = { .allowed_access = access };
    struct stat s;

    a.parent_fd = open(path, O_PATH | O_CLOEXEC);
    if (a.parent_fd < 0) {
        return;
    }
    if (!fstat(a.parent_fd, &s) && !S_ISDIR(s.st_mode)) {
        a.allowed_access &= ~LANDLOCK_ACCESS_FS_READ_DIR;
    }
    syscall(SYS_landlock_add_rule, rules, LANDLOCK_RULE_PATH_BENEATH, &a, 0);
    close(a.parent_fd);
}

static void allow_all(int rules, const char *pattern, uint64_t access)
{
    glob_t g;

    if (!glob(pattern, 0, NULL, &g)) {
        for (size_t i = 0; i < g.gl_pathc; i++) {
            allow(rules, g.gl_pathv[i], access);
        }
    }
    globfree(&g);
}

/* Directories that the caller's environment names; of a file, its own */
static void allow_list(int rules, const char *name, uint64_t access)
{
    const char *value = getenv(name);
    char *list = value ? strdup(value) : NULL, *rest = NULL;

    for (char *p = list ? strtok_r(list, ":", &rest) : NULL; p;
         p = strtok_r(NULL, ":", &rest)) {
        struct stat s;
        char *slash = strrchr(p, '/');

        if (!stat(p, &s) && !S_ISDIR(s.st_mode) && slash && slash != p) {
            *slash = 0;
        }
        if (*p == '/' && p[1]) {
            allow(rules, p, access);
        }
    }
    free(list);
}

static const char *confine_files(bool gpu)
{
    static const char *const load[] = {
        "/usr/lib", "/usr/lib64", "/usr/lib32", "/usr/local/lib", "/lib",
        "/lib64",
    };
    static const char *const read[] = {
        "/usr/share/vulkan", "/usr/share/glvnd", "/usr/share/drirc.d",
        "/usr/share/nvidia", "/usr/share/libdrm", "/usr/local/share/vulkan",
        "/etc/vulkan", "/etc/glvnd", "/etc/nvidia", "/etc/drirc",
        "/etc/ld.so.cache", "/etc/localtime", "/etc/X11", "/proc", "/sys",
        "/dev/urandom", "/dev/random", "/dev/zero",
    };
    static const char *const device[] = {
        "/dev/nvidia[0-9]*", "/dev/nvidiactl", "/dev/nvidia-uvm",
        "/dev/nvidia-modeset", "/dev/dri", "/dev/dxg",
    };
    static const char *const lists[] = {
        "LD_LIBRARY_PATH", "VK_ICD_FILENAMES", "VK_DRIVER_FILES",
        "VK_ADD_DRIVER_FILES", "VK_LAYER_PATH", "VK_ADD_LAYER_PATH",
    };
    struct landlock_ruleset_attr attr = { .handled_access_fs = FS_ALL };
    size_t size = sizeof(attr.handled_access_fs);
    long version = syscall(SYS_landlock_create_ruleset, NULL, 0,
                           LANDLOCK_CREATE_RULESET_VERSION);
    int rules;

    if (version < 1) {
        return "the kernel has no Landlock";
    }
    if (version >= 2) {
        attr.handled_access_fs |= LANDLOCK_ACCESS_FS_REFER;
    }
    if (version >= 3) {
        attr.handled_access_fs |= LANDLOCK_ACCESS_FS_TRUNCATE;
    }
    rules = syscall(SYS_landlock_create_ruleset, &attr, size, 0);
    if (rules < 0) {
        return "Landlock refuses the rules";
    }
#define EACH(list, i) \
    for (size_t i = 0; i < sizeof(list) / sizeof(list[0]); i++)
    EACH(load, i) {
        allow(rules, load[i], FS_LOAD);
    }
    EACH(read, i) {
        allow(rules, read[i], FS_READ);
    }
    allow(rules, "/dev/null", FS_DEVICE);
    EACH(device, i) {
        if (gpu) {
            allow_all(rules, device[i], FS_DEVICE);
        }
    }
    EACH(lists, i) {
        allow_list(rules, lists[i], FS_LOAD);
    }
#undef EACH
    if (syscall(SYS_landlock_restrict_self, rules, 0)) {
        close(rules);
        return "Landlock cannot be entered";
    }
    close(rules);
    return NULL;
}

#if defined(__x86_64__)
#define THIS_ARCH   AUDIT_ARCH_X86_64
#elif defined(__aarch64__)
#define THIS_ARCH   AUDIT_ARCH_AARCH64
#endif

static const char *confine_calls(void)
{
#ifdef THIS_ARCH
#define LOAD(field) BPF_STMT(BPF_LD | BPF_W | BPF_ABS, \
                             offsetof(struct seccomp_data, field))
#define DENY(call)  BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (call), 0, 1), \
                    BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM)
    struct sock_filter filter[] = {
        LOAD(arch),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, THIS_ARCH, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
        LOAD(nr),
#ifdef __x86_64__
        /* the numbers of the x32 interface would go round the list */
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x40000000, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
#endif
        /* the socket to the renderer is there already */
        DENY(SYS_socket), DENY(SYS_connect), DENY(SYS_bind), DENY(SYS_listen),
        DENY(SYS_accept), DENY(SYS_accept4),
        DENY(SYS_execve), DENY(SYS_execveat),
        DENY(SYS_ptrace), DENY(SYS_process_vm_readv),
        DENY(SYS_process_vm_writev), DENY(SYS_kill), DENY(SYS_tkill),
        DENY(SYS_pidfd_open), DENY(SYS_pidfd_getfd),
        DENY(SYS_pidfd_send_signal), DENY(SYS_rt_sigqueueinfo),
        DENY(SYS_rt_tgsigqueueinfo),
        DENY(SYS_bpf), DENY(SYS_perf_event_open), DENY(SYS_userfaultfd),
        DENY(SYS_unshare), DENY(SYS_setns), DENY(SYS_mount), DENY(SYS_umount2),
        DENY(SYS_open_by_handle_at), DENY(SYS_keyctl), DENY(SYS_add_key),
        DENY(SYS_request_key), DENY(SYS_io_uring_setup),
        DENY(SYS_shmget), DENY(SYS_msgget),
        /* abort() sends itself a signal, others are not its business */
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_tgkill, 0, 4),
        LOAD(args[0]),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)getpid(), 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog program = {
        .len = sizeof(filter) / sizeof(filter[0]), .filter = filter,
    };

    if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program)) {
        return "seccomp is not possible";
    }
    return NULL;
#else
    return "no list of system calls for this processor";
#endif
}

const char *confine(size_t memory, bool gpu)
{
    struct rlimit none = { 0, 0 }, most = { memory, memory };
    const char *files, *calls;
    int score = open("/proc/self/oom_score_adj", O_WRONLY | O_CLOEXEC);

    /* the first to go if the host has no memory left */
    if (score >= 0) {
        if (write(score, "1000", 4) < 0) {
            /* then not */
        }
        close(score);
    }
    setrlimit(RLIMIT_CORE, &none);      /* it has the guest's memory in it */
    if (memory) {
        setrlimit(RLIMIT_DATA, &most);
    }
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)) {
        return "new privileges cannot be ruled out";
    }
    files = confine_files(gpu);
    calls = confine_calls();
    return files ? files : calls;
}
