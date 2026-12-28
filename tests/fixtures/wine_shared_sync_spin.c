/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* The exact spin header of patch 1081: an engine's job threads against one that hands them work, on the shared word and
 * with the server's part (a lock, a queue and a pipe) played here. No signal lost or taken twice. */
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
static inline uint64_t ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec; }
#define PW_SYNC_SPIN_TICKS_PER_US 1000u
#define PW_SYNC_SPIN_CLOCK() ns()
#define PW_SYNC_SPIN_PAUSE() ((void)0)
#include "ps5_sync_spin.h"

/* the ordinary server's half: a waiter registers under the lock (the word becomes the server's), sleeps in a pipe */
typedef struct { struct pw_sync_word w; int legacy; int pipe[2]; int waiting; } event;
static pthread_mutex_t server = PTHREAD_MUTEX_INITIALIZER;
static atomic_long slept;
static uint32_t MAX;
static void ev_init(event *e) { pw_sync_word_init(&e->w, PW_SYNC_AUTO_EVENT, 0, 1); pw_sync_word_publish(&e->w, 0); assert(!pipe(e->pipe)); e->waiting = 0; }
static void ev_set(event *e)
{
    uint32_t old, snap; char c = 1;
    if (pw_sync_word_try_event(&e->w, 1, &old)) return;
    pthread_mutex_lock(&server);
    if (pw_sync_word_freeze(&e->w, &snap)) e->legacy = (int)snap;
    if (e->waiting) { e->waiting = 0; assert(write(e->pipe[1], &c, 1) == 1); } else e->legacy = 1;
    if (!e->waiting) pw_sync_word_publish(&e->w, (uint32_t)e->legacy);
    pthread_mutex_unlock(&server);
}
static void ev_wait(event *e, uint32_t *budget)
{
    uint32_t snap; char c;
    if (pw_sync_word_try_wait(&e->w)) return;
    const uint64_t start = ns();
    if (pw_sync_word_spin_wait(&e->w, budget, MAX, 0, start)) return;
    pthread_mutex_lock(&server);
    if (pw_sync_word_freeze(&e->w, &snap)) e->legacy = (int)snap;
    if (e->legacy) { e->legacy = 0; pw_sync_word_publish(&e->w, 0); pthread_mutex_unlock(&server); return; }
    e->waiting = 1;
    pthread_mutex_unlock(&server);
    slept++;
    assert(read(e->pipe[0], &c, 1) == 1);
    pw_sync_spin_slept(budget, MAX, start);
}
#define W 4
static event go[W], done; static atomic_int left; static atomic_long ran; static int rounds;
static void work(int us) { const uint64_t t = ns() + (uint64_t)us * 1000; while (ns() < t) {} }
static void *worker(void *arg)
{
    const long me = (long)arg; uint32_t budget = 0;
    for (int i = 0; i < rounds; i++) { ev_wait(&go[me], &budget); work((int)((i * 7 + me * 13) % 30)); ran++; if (--left == 0) ev_set(&done); }
    return NULL;
}
static double setting; /* us a round the thread that hands out the work spends on it */
static double run(uint32_t max, int gap)
{
    uint64_t sets = 0;
    pthread_t th[W]; uint32_t budget = 0; MAX = max; slept = ran = 0;
    ev_init(&done); for (int i = 0; i < W; i++) ev_init(&go[i]);
    for (long i = 0; i < W; i++) assert(!pthread_create(&th[i], NULL, worker, (void *)i));
    const uint64_t t = ns();
    for (int r = 0; r < rounds; r++) { left = W; const uint64_t s = ns(); for (int i = 0; i < W; i++) ev_set(&go[i]); sets += ns() - s; ev_wait(&done, &budget); work(r % 50 == 49 ? 2000 : gap); }
    const double us = (double)(ns() - t) / 1e3 / rounds;
    setting = (double)sets / 1e3 / rounds;
    for (int i = 0; i < W; i++) pthread_join(th[i], NULL);
    assert(ran == (long)rounds * W);
    for (int i = 0; i < W; i++) close(go[i].pipe[0]), close(go[i].pipe[1]);
    close(done.pipe[0]), close(done.pipe[1]);
    return us;
}
int main(void)
{
    struct pw_sync_word w; uint32_t b = 0, old;
    pw_sync_word_init(&w, PW_SYNC_AUTO_EVENT, 0, 1);
    uint64_t t, took = ~0ull;
    for (int i = 0; i < 1000 && took >= 20000; i++) { /* the server's: at once (the shortest: a busy PC takes the core away) */
        t = ns(); assert(!pw_sync_word_spin_wait(&w, &b, 50000, 0, t) && b == 0); t = ns() - t;
        if (t < took) took = t;
    }
    assert(took < 20000);
    pw_sync_word_publish(&w, 0);
    t = ns(); assert(!pw_sync_word_spin_wait(&w, &b, 50000, 0, t)); assert(ns() - t >= 50000 && b == 0);
    pw_sync_spin_slept(&b, 50000, ns() - 9000000); assert(b == 25000); /* 9 ms: half as long the next time */
    took = ~0ull;
    for (int i = 0; i < 1000 && took >= 40000; i++) { /* the caller's timeout is shorter */
        t = ns(); assert(!pw_sync_word_spin_wait(&w, &b, 50000, 3000, t)); t = ns() - t; assert(t >= 3000);
        if (t < took) took = t;
    }
    assert(took < 40000);
    for (int i = 0; i < 9; i++) pw_sync_spin_slept(&b, 50000, ns() - 9000000);
    assert(b == 3125); /* never below a sixteenth */
    pw_sync_spin_slept(&b, 50000, ns() - 70000); assert(b == 50000); /* slept, but looking would have caught it */
    b = 3125;
    assert(pw_sync_word_try_event(&w, 1, &old) && pw_sync_word_spin_wait(&w, &b, 50000, 0, ns()) && b == 50000 && pw_sync_word_load(&w) == 0);
    assert(!pw_sync_word_spin_wait(&w, &b, 0, 0, ns())); /* off */
    /* every round of every try has to come out right (run's own asserts: each job once, none lost); how many sleeps are
     * saved depends on the PC having cores to spare just then, so that gets a few tries */
    rounds = 3000;
    double set0 = 0, set1 = 0;
    long s0 = 0, s1 = 0;
    int tries = 0;
    do {
        run(0, 10), set0 = setting, s0 = slept;
        run(50000, 10), set1 = setting, s1 = slept;
    } while (s1 >= s0 * 3 / 4 && ++tries < 8);
    printf("sync spin: handing out %d jobs took %.2f us and %.1f sleeps, now %.2f us and %.1f\n", W, set0, (double)s0 / rounds,
           set1, (double)s1 / rounds);
    assert(s1 < s0);
    return 0;
}
