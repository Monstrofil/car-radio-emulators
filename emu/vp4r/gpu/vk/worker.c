/*
 * The renderer's thread: see worker.h.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "worker.h"
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <time.h>

typedef enum {
    JOB_NONE, JOB_OPEN, JOB_WORK, JOB_RESET, JOB_DROP, JOB_SAVE, JOB_LOAD,
    JOB_CLOSE,
} Job;

struct SgxWorker {
    SgxHost host;
    SgxOptions options;
    SgxWorkerHooks hooks;
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    atomic_bool cancel;
    /*
     * Under the lock. While there is a job, what it needs and the renderer are
     * the thread's; else the machine's.
     */
    Job job;
    SgxGpu *gpu;
    SgxWork work;
    uint32_t scene;
    const void *data;
    void *saved;
    size_t size;
    bool ok;
};

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static void do_work(SgxWorker *w)
{
    SgxWork *k = &w->work;
    SgxStats before, after;

    k->started = now();
    sgx_gpu_stats(w->gpu, &before);
    k->complete = k->transfer ? sgx_gpu_transfer(w->gpu, &k->copy) :
                                sgx_gpu_render(w->gpu, &k->render);
    sgx_gpu_stats(w->gpu, &after);
    k->draws = after.draws - before.draws;
    k->left_out = after.skipped - before.skipped;
    k->seconds = now() - k->started;
}

static void *worker(void *opaque)
{
    SgxWorker *w = opaque;
    Job job;

    if (w->hooks.begin) {
        w->hooks.begin(w->hooks.opaque);
    }
    pthread_mutex_lock(&w->lock);
    do {
        while (w->job == JOB_NONE) {
            pthread_cond_wait(&w->changed, &w->lock);
        }
        job = w->job;
        pthread_mutex_unlock(&w->lock);
        switch (job) {
        case JOB_OPEN:
            w->gpu = sgx_gpu_new(&w->host, &w->options);
            break;
        case JOB_WORK:
            do_work(w);
            break;
        case JOB_RESET:
            sgx_gpu_reset(w->gpu);
            break;
        case JOB_DROP:
            sgx_gpu_drop(w->gpu, w->scene);
            break;
        case JOB_SAVE:
            w->saved = sgx_gpu_save(w->gpu, &w->size);
            break;
        case JOB_LOAD:
            w->ok = sgx_gpu_load(w->gpu, w->data, w->size);
            break;
        case JOB_CLOSE:
            sgx_gpu_free(w->gpu);
            break;
        case JOB_NONE:
            break;
        }
        pthread_mutex_lock(&w->lock);
        w->job = JOB_NONE;
        pthread_cond_broadcast(&w->changed);
        if (job == JOB_WORK && w->hooks.done) {
            w->hooks.done(w->hooks.opaque);
        }
    } while (job != JOB_CLOSE);
    pthread_mutex_unlock(&w->lock);
    if (w->hooks.end) {
        w->hooks.end(w->hooks.opaque);
    }
    return NULL;
}

/* With the lock. "limit": seconds until the job is asked to give up; 0: none */
static void wait_idle(SgxWorker *w, double limit)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    t.tv_sec += (time_t)limit;
    while (w->job != JOB_NONE) {
        if (!limit || atomic_load(&w->cancel)) {
            pthread_cond_wait(&w->changed, &w->lock);
        } else if (pthread_cond_timedwait(&w->changed, &w->lock, &t) ==
                   ETIMEDOUT) {
            atomic_store(&w->cancel, true);
        }
    }
    atomic_store(&w->cancel, false);
}

/* With the lock: have the thread do something, and wait for it. */
static void do_job(SgxWorker *w, Job job)
{
    w->job = job;
    pthread_cond_broadcast(&w->changed);
    wait_idle(w, 0);
}

SgxWorker *sgx_worker_new(const SgxHost *host, const SgxOptions *options,
                          const SgxWorkerHooks *hooks)
{
    SgxWorker *w = calloc(1, sizeof(*w));
    pthread_condattr_t monotonic;
    sigset_t all, old;
    int error;

    if (!w) {
        return NULL;
    }
    w->host = *host;
    w->options = *options;
    w->options.cancel = &w->cancel;
    w->hooks = *hooks;
    pthread_mutex_init(&w->lock, NULL);
    pthread_condattr_init(&monotonic);
    pthread_condattr_setclock(&monotonic, CLOCK_MONOTONIC);
    pthread_cond_init(&w->changed, &monotonic);
    pthread_condattr_destroy(&monotonic);
    /* signals are for the machine's threads */
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old);
    error = pthread_create(&w->thread, NULL, worker, w);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (error) {
        pthread_cond_destroy(&w->changed);
        pthread_mutex_destroy(&w->lock);
        free(w);
        return NULL;
    }
    pthread_mutex_lock(&w->lock);
    do_job(w, JOB_OPEN);
    pthread_mutex_unlock(&w->lock);
    if (!w->gpu) {
        sgx_worker_free(w);
        return NULL;
    }
    return w;
}

void sgx_worker_free(SgxWorker *w)
{
    if (!w) {
        return;
    }
    pthread_mutex_lock(&w->lock);
    wait_idle(w, 1);
    do_job(w, JOB_CLOSE);
    pthread_mutex_unlock(&w->lock);
    pthread_join(w->thread, NULL);
    pthread_cond_destroy(&w->changed);
    pthread_mutex_destroy(&w->lock);
    free(w);
}

const char *sgx_worker_name(const SgxWorker *w)
{
    return sgx_gpu_name(w->gpu);
}

void sgx_worker_start(SgxWorker *w, const SgxWork *work)
{
    pthread_mutex_lock(&w->lock);
    wait_idle(w, 0);
    w->work = *work;
    w->job = JOB_WORK;
    pthread_cond_broadcast(&w->changed);
    pthread_mutex_unlock(&w->lock);
}

bool sgx_worker_working(SgxWorker *w)
{
    bool working;

    pthread_mutex_lock(&w->lock);
    working = w->job != JOB_NONE;
    pthread_mutex_unlock(&w->lock);
    return working;
}

const SgxWork *sgx_worker_wait(SgxWorker *w, double limit)
{
    pthread_mutex_lock(&w->lock);
    wait_idle(w, limit);
    pthread_mutex_unlock(&w->lock);
    return &w->work;
}

void sgx_worker_reset(SgxWorker *w)
{
    pthread_mutex_lock(&w->lock);
    wait_idle(w, 1);
    do_job(w, JOB_RESET);
    pthread_mutex_unlock(&w->lock);
}

void sgx_worker_drop(SgxWorker *w, uint32_t scene)
{
    pthread_mutex_lock(&w->lock);
    wait_idle(w, 0);
    w->scene = scene;
    do_job(w, JOB_DROP);
    pthread_mutex_unlock(&w->lock);
}

void *sgx_worker_save(SgxWorker *w, size_t *size)
{
    void *saved;

    pthread_mutex_lock(&w->lock);
    wait_idle(w, 0);
    do_job(w, JOB_SAVE);
    saved = w->saved;
    *size = w->size;
    w->saved = NULL;
    pthread_mutex_unlock(&w->lock);
    return saved;
}

bool sgx_worker_load(SgxWorker *w, const void *data, size_t size)
{
    bool ok;

    pthread_mutex_lock(&w->lock);
    wait_idle(w, 0);
    w->data = data;
    w->size = size;
    do_job(w, JOB_LOAD);
    ok = w->ok;
    pthread_mutex_unlock(&w->lock);
    return ok;
}
