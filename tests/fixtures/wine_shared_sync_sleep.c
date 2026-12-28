/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* The exact sleep header of patch 1082: a wait sleeps on its event's own cell. No signal is lost whatever the server does
 * with the word meanwhile. A sleep nobody ends fails here (LONG), where the console would go to the server after 100 ms and
 * hide it. The server's part (a lock, a queue, a pipe) is played here, as in wine_shared_sync_spin.c. */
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
static atomic_long wakes;
#ifdef __APPLE__
extern int __ulock_wait(uint32_t op, void *addr, uint64_t value, uint32_t us);
extern int __ulock_wake(uint32_t op, void *addr, uint64_t value);
#define PW_SYNC_SLEEP_WAIT(turn, seen, us) ((void)__ulock_wait(1, turn, seen, (uint32_t)(us)))
static void wake(uint32_t *turn, int count) { wakes++; if (count > 1000) { __ulock_wake(1 | 0x100, turn, 0); return; } while (count--) __ulock_wake(1, turn, 0); }
#else
#include <linux/futex.h>
#include <sys/syscall.h>
static void fwait(uint32_t *turn, uint32_t seen, uint64_t us) { struct timespec t = {(time_t)(us / 1000000), (long)(us % 1000000) * 1000}; syscall(SYS_futex, turn, FUTEX_WAIT_PRIVATE, seen, &t, 0, 0); }
#define PW_SYNC_SLEEP_WAIT(turn, seen, us) fwait(turn, seen, us)
static void wake(uint32_t *turn, int count) { wakes++; syscall(SYS_futex, turn, FUTEX_WAKE_PRIVATE, count, 0, 0, 0); }
#endif
#define PW_SYNC_SLEEP_WAKE(turn, count) wake(turn, count)
#include "ps5_sync_sleep.h"

#define LONG 4000000u /* us */
typedef struct { struct pw_sync_word w; int legacy; int pipe[2]; int queued; } event;
static pthread_mutex_t server = PTHREAD_MUTEX_INITIALIZER;
static atomic_int stop, bad;
static atomic_long slept, served;
static void ev_init(event *e, uint32_t kind, uint32_t most, int wakes)
{
    memset(e, 0, sizeof *e);
    pw_sync_word_init(&e->w, kind, 0, most), e->w.wakes = (uint32_t)wakes;
    pw_sync_word_publish(&e->w, 0);
    assert(!pipe(e->pipe));
}
static void ev_close(event *e) { close(e->pipe[0]), close(e->pipe[1]); }
/* under the server's lock: take the word, hand it back */
static void take(event *e) { uint32_t snap; if (pw_sync_word_freeze(&e->w, &snap)) { e->legacy = (int)snap; pw_sync_word_wake_frozen(&e->w); } }
static void give(event *e) { if (!e->queued) pw_sync_word_publish(&e->w, (uint32_t)e->legacy); }
static void satisfy(event *e) { char c = 1; while (e->queued && e->legacy) { e->queued--; if (e->w.kind != PW_SYNC_MANUAL_EVENT) e->legacy--; assert(write(e->pipe[1], &c, 1) == 1); } }
static void ev_signal(event *e, uint32_t n)
{
    uint32_t old;
    if (e->w.kind == PW_SYNC_SEMAPHORE ? pw_sync_word_try_release(&e->w, n, &old) : pw_sync_word_try_event(&e->w, 1, &old)) { pw_sync_word_wake_waiters(&e->w, old, n); return; }
    pthread_mutex_lock(&server);
    take(e);
    e->legacy = e->w.kind == PW_SYNC_SEMAPHORE ? e->legacy + (int)n : 1;
    satisfy(e), give(e);
    pthread_mutex_unlock(&server);
}
static void ev_wait(event *e, uint32_t *budget, uint32_t spin)
{
    char c;
    if (pw_sync_word_try_wait(&e->w)) return;
    const uint64_t start = ns();
    if (pw_sync_word_spin_wait(&e->w, budget, spin, 0, start)) return;
    slept++;
    if (pw_sync_word_sleep(&e->w, LONG)) return;
    if (ns() - start >= (uint64_t)LONG * 1000) { bad++; puts("FAIL a sleeper was forgotten"); }
    served++;
    pthread_mutex_lock(&server);
    take(e);
    if (e->legacy) { if (e->w.kind != PW_SYNC_MANUAL_EVENT) e->legacy--; give(e); pthread_mutex_unlock(&server); return; }
    e->queued++;
    pthread_mutex_unlock(&server);
    assert(read(e->pipe[0], &c, 1) == 1);
    pthread_mutex_lock(&server), take(e), give(e), pthread_mutex_unlock(&server);
}

/* 1. an engine handing work to its threads, the server taking words at random all the while */
#define W 4
static event go[W], done;
static atomic_int left; static atomic_long ran; static int rounds; static uint32_t spin;
static void work(int us) { const uint64_t t = ns() + (uint64_t)us * 1000; while (ns() < t) {} }
static void *worker(void *arg)
{
    const long me = (long)arg; uint32_t budget = 0;
    for (int i = 0; i < rounds; i++) { ev_wait(&go[me], &budget, spin); work((int)((i * 7 + me * 13) % 30)); ran++; if (--left == 0) ev_signal(&done, 1); }
    return NULL;
}
static void *meddler(void *arg)
{
    unsigned x = 1; (void)arg;
    while (!stop) { x = x * 1103515245u + 12345u; event *e = (x >> 16) % (W + 1) == W ? &done : &go[(x >> 16) % (W + 1)]; pthread_mutex_lock(&server); take(e); satisfy(e); give(e); pthread_mutex_unlock(&server); usleep(20 + (x >> 20) % 60); }
    return NULL;
}
static double engine(int wakeful, int server_too, uint32_t look)
{
    pthread_t th[W], m; uint32_t budget = 0; uint64_t sets = 0;
    stop = 0, ran = slept = served = 0, spin = look;
    ev_init(&done, PW_SYNC_AUTO_EVENT, 1, wakeful); for (int i = 0; i < W; i++) ev_init(&go[i], PW_SYNC_AUTO_EVENT, 1, wakeful);
    for (long i = 0; i < W; i++) assert(!pthread_create(&th[i], NULL, worker, (void *)i));
    if (server_too) pthread_create(&m, NULL, meddler, NULL);
    for (int r = 0; r < rounds; r++) { left = W; const uint64_t s = ns(); for (int i = 0; i < W; i++) ev_signal(&go[i], 1); sets += ns() - s; ev_wait(&done, &budget, look); work(r % 3 ? 5 : 40); }
    for (int i = 0; i < W; i++) pthread_join(th[i], NULL);
    stop = 1; if (server_too) pthread_join(m, NULL);
    if (ran != (long)rounds * W) bad++, printf("FAIL %ld jobs of %ld\n", (long)ran, (long)rounds * W);
    for (int i = 0; i < W; i++) { if (go[i].w.sleepers) bad++, puts("FAIL a sleeper still counted"); ev_close(&go[i]); }
    ev_close(&done);
    return (double)sets / 1e3 / rounds;
}

/* 2. a semaphore's count is conserved between many who release and many who wait */
static event sem; static atomic_long got; enum { EACH = 6000 };
static void *taker(void *arg) { uint32_t b = 0; (void)arg; for (int i = 0; i < EACH; i++) { ev_wait(&sem, &b, 2000); got++; } return NULL; }
static void *giver(void *arg) { long n = (long)arg; for (int i = 0; i < EACH; i += (int)n) { ev_signal(&sem, (uint32_t)n); if (i % 64 == 0) usleep(30); } return NULL; }

static event few; static atomic_int three;
static void *one(void *arg) { (void)arg; if (pw_sync_word_sleep(&few.w, LONG)) three++; return NULL; }

/* 3. a manual event set and reset at once still lets everyone go on who slept on it */
static event gate; static atomic_int through;
static void *crowd(void *arg) { (void)arg; if (pw_sync_word_sleep(&gate.w, LONG)) through++; return NULL; }

int main(void)
{
    uint32_t old, budget = 0;
    event e;
    ev_init(&e, PW_SYNC_AUTO_EVENT, 1, 0);
    uint64_t t = ns(); assert(!pw_sync_word_sleep(&e.w, LONG) && ns() - t < 50000000); /* a server that doesn't wake: at once */
    e.w.wakes = 1;
    t = ns(); assert(!pw_sync_word_sleep(&e.w, 3000)); t = (ns() - t) / 1000; assert(t >= 3000 && t < 200000 && !e.w.sleepers);
    assert(pw_sync_word_try_event(&e.w, 1, &old) && pw_sync_word_sleep(&e.w, 3000) && pw_sync_word_load(&e.w) == 0);
    long w0 = wakes; pw_sync_word_try_event(&e.w, 1, &old), pw_sync_word_wake_waiters(&e.w, old, 1); assert(wakes == w0); /* nobody asleep: no call */
    ev_close(&e);
    rounds = 6000;
    for (int s = 0; s < 2; s++) { engine(1, 1, s ? 20000 : 0); printf("sync sleep: %d rounds with the server taking words, spin %d us: %ld sleeps, %ld went to the server\n", rounds, s ? 20 : 0, (long)slept, (long)served); }
    rounds = 3000;
    const double was = engine(0, 0, 0), is = engine(1, 0, 0);
    printf("sync sleep: waking %d threads: %.1f us through the server, %.1f on the cell (%ld sleeps, %ld went to the server)\n", W, was, is, (long)slept, (long)served);
    ev_init(&sem, PW_SYNC_SEMAPHORE, 1 << 20, 1);
    pthread_t a[6], m; stop = 0;
    for (int i = 0; i < 3; i++) pthread_create(&a[i], NULL, taker, NULL);
    for (long i = 0; i < 3; i++) pthread_create(&a[3 + i], NULL, giver, (void *)(i + 1));
    (void)m; for (int i = 0; i < 6; i++) pthread_join(a[i], NULL);
    printf("sync sleep: semaphore: %ld of %d taken, %u left\n", (long)got, 3 * EACH, (unsigned)pw_sync_word_load(&sem.w));
    if (got != 3 * EACH || (uint32_t)pw_sync_word_load(&sem.w)) bad++, puts("FAIL the semaphore's count");
    ev_close(&sem);
    for (int r = 0; r < 60; r++) { /* one release of three lets three sleepers go, also when some of the count was there */
        ev_init(&few, PW_SYNC_SEMAPHORE, 9, 1), three = 0;
        for (int i = 0; i < 4; i++) pthread_create(&a[i], NULL, one, NULL);
        while (__atomic_load_n(&few.w.sleepers, __ATOMIC_SEQ_CST) < 4) usleep(50);
        usleep(200);
        t = ns();
        ev_signal(&few, 1), ev_signal(&few, 3);
        for (int i = 0; i < 4; i++) pthread_join(a[i], NULL);
        if (three != 4 || ns() - t > 1000000000u) { bad++; printf("FAIL %d of 4 got their share\n", (int)three); break; }
        ev_close(&few);
    }
    for (int r = 0; r < 60; r++) {
        ev_init(&gate, PW_SYNC_MANUAL_EVENT, 1, 1), through = 0;
        for (int i = 0; i < 5; i++) pthread_create(&a[i], NULL, crowd, NULL);
        while (__atomic_load_n(&gate.w.sleepers, __ATOMIC_SEQ_CST) < 5) usleep(50);
        usleep(200);
        assert(pw_sync_word_try_event(&gate.w, 1, &old)); pw_sync_word_wake_waiters(&gate.w, old, 1); assert(pw_sync_word_try_event(&gate.w, 0, &old));
        for (int i = 0; i < 5; i++) pthread_join(a[i], NULL);
        if (through != 5) { bad++; printf("FAIL set and reset: %d of 5 went on\n", (int)through); break; }
        ev_close(&gate);
    }
    (void)budget;
    puts(bad ? "sync sleep: FAILED" : "sync sleep: ok");
    return bad != 0;
}
