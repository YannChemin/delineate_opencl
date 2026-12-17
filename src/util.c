/*
 * MODULE:     libdelineatecl
 * AUTHOR(S):  Yann Chemin
 * PURPOSE:    Errors, messages, timing, system queries, growable arrays, a
 *             worker pool and progress reporting (callback and MetaMonitor,
 *             https://github.com/YannChemin/MetaMonitor).
 *
 * SPDX-License-Identifier: Unlicense
 */

#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "internal.h"

int g_verbose = 0;

void set_err(char *err, size_t errlen, const char *fmt, ...)
{
    va_list ap;

    if (!err || !errlen)
        return;
    va_start(ap, fmt);
    vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

void msg(int level, const char *fmt, ...)
{
    va_list ap;

    if (g_verbose < level)
        return;
    fputs("delineatecl: ", stderr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

double now_s(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + 1e-9 * t.tv_nsec;
}

int num_cpus(void)
{
    const long n = sysconf(_SC_NPROCESSORS_ONLN);

    return n > 0 ? (int)n : 1;
}

long long mem_available(void)
{
    FILE *f = fopen("/proc/meminfo", "r");
    char line[256];
    long long kb = -1;

    if (!f)
        return 4LL << 30;
    while (fgets(line, sizeof(line), f))
        if (sscanf(line, "MemAvailable: %lld kB", &kb) == 1)
            break;
    fclose(f);
    return kb > 0 ? kb * 1024 : 4LL << 30;
}

int grow(void **p, int *cap, int need, size_t elem)
{
    int c = *cap;
    void *t;

    if (need <= c)
        return 0;
    while (c < need)
        c = c ? 2 * c : 64;
    t = realloc(*p, (size_t)c * elem);
    if (!t)
        return -1;
    *p = t;
    *cap = c;
    return 0;
}

/* ------------------------------------------------------------------------
 * Worker pool. */

struct job {
    void (*fn)(void *);
    void *arg;
    struct job *next;
};

struct pool {
    pthread_mutex_t mu;
    pthread_cond_t cv_job, cv_idle;
    struct job *head, *tail;
    int pending; /* Queued or running. */
    int stop, n;
    pthread_t *th;
};

static void *pool_main(void *arg)
{
    pool *p = arg;

    for (;;) {
        struct job *j;

        pthread_mutex_lock(&p->mu);
        while (!p->head && !p->stop)
            pthread_cond_wait(&p->cv_job, &p->mu);
        if (!p->head) {
            pthread_mutex_unlock(&p->mu);
            return NULL;
        }
        j = p->head;
        p->head = j->next;
        if (!p->head)
            p->tail = NULL;
        pthread_mutex_unlock(&p->mu);
        j->fn(j->arg);
        free(j);
        pthread_mutex_lock(&p->mu);
        if (--p->pending == 0)
            pthread_cond_broadcast(&p->cv_idle);
        pthread_mutex_unlock(&p->mu);
    }
}

pool *pool_create(int n)
{
    pool *p = calloc(1, sizeof(*p));

    if (!p)
        return NULL;
    pthread_mutex_init(&p->mu, NULL);
    pthread_cond_init(&p->cv_job, NULL);
    pthread_cond_init(&p->cv_idle, NULL);
    p->th = calloc((size_t)n, sizeof(pthread_t));
    for (int i = 0; p->th && i < n; i++)
        if (pthread_create(&p->th[i], NULL, pool_main, p) == 0)
            p->n++;
    if (p->n == 0) {
        free(p->th);
        free(p);
        return NULL;
    }
    return p;
}

void pool_submit(pool *p, void (*fn)(void *), void *arg)
{
    struct job *j = malloc(sizeof(*j));

    if (!j) { /* Out of memory: run it here. */
        fn(arg);
        return;
    }
    j->fn = fn;
    j->arg = arg;
    j->next = NULL;
    pthread_mutex_lock(&p->mu);
    if (p->tail)
        p->tail->next = j;
    else
        p->head = j;
    p->tail = j;
    p->pending++;
    pthread_cond_signal(&p->cv_job);
    pthread_mutex_unlock(&p->mu);
}

void pool_wait(pool *p)
{
    pthread_mutex_lock(&p->mu);
    while (p->pending > 0)
        pthread_cond_wait(&p->cv_idle, &p->mu);
    pthread_mutex_unlock(&p->mu);
}

int pool_pending(pool *p)
{
    int n;

    pthread_mutex_lock(&p->mu);
    n = p->pending;
    pthread_mutex_unlock(&p->mu);
    return n;
}

void pool_destroy(pool *p)
{
    if (!p)
        return;
    pool_wait(p);
    pthread_mutex_lock(&p->mu);
    p->stop = 1;
    pthread_cond_broadcast(&p->cv_job);
    pthread_mutex_unlock(&p->mu);
    for (int i = 0; i < p->n; i++)
        pthread_join(p->th[i], NULL);
    free(p->th);
    pthread_mutex_destroy(&p->mu);
    pthread_cond_destroy(&p->cv_job);
    pthread_cond_destroy(&p->cv_idle);
    free(p);
}

/* ------------------------------------------------------------------------
 * Progress: the callback, and a MetaMonitor slot
 * (https://github.com/YannChemin/MetaMonitor): a JSON file replaced
 * atomically, at most once a second. Best effort; never fails the run. */

static void mm_write(progress *pg, double frac, const char *detail,
                     const char *state)
{
    char tmp[sizeof(pg->slot) + 8];
    FILE *f;

    if (!pg->slot[0])
        return;
    snprintf(tmp, sizeof(tmp), "%s.tmp", pg->slot);
    {
        /* Dot-prefixed temporary name, which MetaMonitor ignores. */
        char *b = strrchr(tmp, '/');

        if (b) {
            memmove(b + 2, b + 1, strlen(b + 1) + 1);
            b[1] = '.';
        }
    }
    f = fopen(tmp, "w");
    if (!f)
        return;
    fprintf(f, "{\"name\":\"delineatecl\",\"percent\":%.1f,\"detail\":\"",
            100.0 * frac);
    for (const char *s = detail; s && *s; s++)
        if (*s != '"' && *s != '\\' && (unsigned char)*s >= 0x20)
            fputc(*s, f);
    fprintf(f, "\",\"state\":\"%s\",\"pid\":%ld}\n", state, (long)getpid());
    if (fclose(f) == 0)
        (void)rename(tmp, pg->slot);
    else
        (void)unlink(tmp);
}

void progress_init(progress *pg, const delineatecl_options *o, const char *name)
{
    const char *d = getenv("METAMONITOR_SPOOL");
    char buf[PATH_MAX];

    memset(pg, 0, sizeof(*pg));
    pg->o = o;
    pg->span = 1;
    pg->last = -1;
    if (getenv("DELINEATECL_NO_METAMONITOR"))
        return;
    if (!d) {
        const char *x = getenv("XDG_RUNTIME_DIR");

        if (x)
            snprintf(buf, sizeof(buf), "%s/metamonitor/slots", x);
        else
            snprintf(buf, sizeof(buf), "/run/user/%u/metamonitor/slots",
                     (unsigned)getuid());
        d = buf;
    }
    if (access(d, W_OK) == 0)
        snprintf(pg->slot, sizeof(pg->slot), "%s/delineatecl-%ld", d,
                 (long)getpid());
    (void)name;
}

void progress_stage(progress *pg, double base, double span)
{
    pg->base = base;
    pg->span = span;
}

void progress_report(progress *pg, const char *stage, double frac,
                     const char *detail)
{
    const double f = pg->base + pg->span * (frac < 0 ? 0 : frac > 1 ? 1 : frac);
    const double t = now_s();
    char line[320];

    snprintf(line, sizeof(line), "%s%s%s", stage, detail ? ": " : "",
             detail ? detail : "");
    if (pg->o && pg->o->progress)
        pg->o->progress(pg->o->progress_user, stage, f, detail);
    if (t - pg->last >= 1.0) {
        pg->last = t;
        mm_write(pg, f, line, "running");
    }
}

void progress_end(progress *pg, int ok, const char *detail)
{
    mm_write(pg, ok ? 1.0 : pg->base, detail, ok ? "done" : "failed");
}
