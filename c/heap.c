#ifndef __wasm__
// Memory in large blocks. The allocators of macOS and glibc keep what was freed, often several times what is in use, and all
// of it counts against a container. Here large blocks go back to the system when they are freed, but for a few that wait for
// the next one to ask. Blood's runtime and the C files beside this one get these functions in place of the system's, since the
// linker looks here first; nobody outside of this library does. Blocks of middle size are cut from pieces of 1 MB, where
// what is freed becomes one with what is free beside it, so that it serves any size: macOS keeps the most there ever was of
// each size. Small blocks still come from the system.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <sys/mount.h>
#include <malloc/malloc.h>
#define usable malloc_size
#else
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <malloc.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/vfs.h>
#define usable malloc_usable_size
#endif
#define OWN __attribute__((visibility("hidden")))

enum { HEAD = 64, SIZES = 160 };
#define PAGE ((size_t)16384)
// What stands before a large block. Its address ends in zeros, so a block of the system's is told apart by its own address
// or by the mark, which is on the same page.
typedef struct Big {
    uint64_t mark;
    size_t room, most;           // bytes mapped, and how many of them may have been touched
    struct Big *newer, *older;   // among those that wait; `newer` of one in use says what it consists of, see `Whole`, or is NULL when it is all memory
    struct Big *next, **at;      // among those that wait and are about as large; `next` is the size and `at` the account of one in use
    size_t lent;                 // how many others have it
} Big;
_Static_assert(sizeof(Big) <= HEAD, "the head has to fit");

// A lock that is held for some 100 ns, for which it does not pay to have the system put a thread to sleep and wake it.
static void lock_soon(pthread_mutex_t *mu) {
    for (int i = 0; i < 400; i++) {
        if (!pthread_mutex_trylock(mu)) return;
#ifdef __aarch64__
        for (int k = 0; k < 8; k++) __asm__ volatile("isb");
#elif defined(__x86_64__)
        for (int k = 0; k < 8; k++) __asm__ volatile("pause");
#endif
    }
    pthread_mutex_lock(mu);
}
static struct {
    pthread_mutex_t mu;
    Big *of[SIZES], *newest, *oldest;
    size_t waiting, used, high;  // bytes, the last the most in use since `monodons_heap_ease`
    size_t leaving;              // bytes of blocks another thread is giving back
} heap = {.mu = PTHREAD_MUTEX_INITIALIZER};

// ---- whose memory it is
// Every database has an account, so that its memory limit holds for what there really is and not only for what queries count. A block
// is on the account of the database that the thread worked for that asked for it, whoever frees it. Blocks from the system's allocator
// are too small to matter, and nobody counts them. 0 is no account.
// The other connections to a database have an account each as well, but what they ask for is on that of the first one, which has the limit.
// Theirs says how much of it they asked for and whose turn it is among their own threads. There is no connection
// without one. Each has up to three of the 65,535 boxes that Blood's runtime has in all, and without a box left no query runs.
enum { ACCOUNTS = 1 << 14, LOT = 1 << 17, OPEN = 1, SHUT = 2 };
typedef struct {
    _Alignas(128) int64_t used, soft, most;   // bytes in memory; from where on blocks are to lie on disk, 0 for never; and the most there may be, 0 for any number
    uint32_t of, users;                      // the account that has the limit; how many connections there are with this one
    int64_t asked;                           // what the statement of this connection took and did not give back
    uint64_t flag;                           // of this connection, which goes up when it is the one that asks for too much
    uint32_t blamed, sure, looks;            // who asks for more than there may be; whether he was told; and how often he was let off
    uint32_t state;
    int spent;                               // it needed more than there is in memory and on disk
    int64_t away, filed;                     // bytes of blocks on disk, and of the other temporary files
    int64_t disk, said;                      // the most of the first, and of both together, 0 for any number
    uint64_t turn;                           // which thread of a query that is over may go on: see `in_turn`
    uint32_t tickets, serving;               // the next waiter to join the line and the one at its head
    int64_t apart, spare;                    // bytes that stay free of `most` while blocks lie on disk; and those that `most` has on top of the limit
    struct { uint64_t flag; int64_t n; } waits[8];   // how often a statement waited for a page from disk; the connection's flag says which
    char *dir;
} Account;
static Account accounts[ACCOUNTS];
static uint32_t in_all;                  // the last one that was ever used, for whoever looks at all: the others take no memory
static pthread_mutex_t accounts_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t freed = ACCOUNTS;         // the first one that was closed since somebody looked for a free one
static void watch(void);
static _Thread_local int has_turn;       // see `in_turn`
static _Thread_local size_t look_in;     // bytes until the next look at the process in `is_over`
static _Thread_local int was_over;
static void turn_back(void);
static void call_over(void);
static void not_me(Account *x, uint32_t a);
static void watch_from_now(void);
static void wipe(void);
// Whom a thread works for: the account of the database, and that of the connection.
static _Thread_local uint32_t whose, mine;
static _Thread_local int64_t owed;       // what this thread has not yet put on that account
static inline int alone(const Account *x) { return __atomic_load_n(&x->users, __ATOMIC_RELAXED) == 1; }
// The most an account may have in memory now. What lies on disk needs some too while it is written: when memory is full of what cannot go
// there, the system finds nothing to take away in time and ends the process instead.
// Where none can go to disk at all, a query needs some while it does not yet know that it is over.
static inline int64_t most_now(uint32_t a) {
    Account *x = &accounts[a];
    int64_t most = __atomic_load_n(&x->most, __ATOMIC_RELAXED);
    if (!most) return 0;
    int all = __atomic_load_n(&x->soft, __ATOMIC_RELAXED) && __atomic_load_n(&x->away, __ATOMIC_RELAXED) <= 0;
    return all ? most : most - __atomic_load_n(&x->apart, __ATOMIC_RELAXED);
}
// Who asks for what is not there is to blame, and among several who do so at a time the one that has taken most.
static void blame_me(void) {
    Account *x = &accounts[whose];
    uint32_t b = __atomic_load_n(&x->blamed, __ATOMIC_RELAXED);
    while (b != mine && (!b || __atomic_load_n(&accounts[b].asked, __ATOMIC_RELAXED) < __atomic_load_n(&accounts[mine].asked, __ATOMIC_RELAXED)))
        if (__atomic_compare_exchange_n(&x->blamed, &b, mine, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
}
static void charge_now(uint32_t a, int64_t n) {
    int64_t now = __atomic_add_fetch(&accounts[a].used, n, __ATOMIC_RELAXED), most = most_now(a);
    if (a == whose) __atomic_add_fetch(&accounts[mine].asked, n, __ATOMIC_RELAXED);
    if (n <= 0 || !most || now <= most) return;
    if (a == whose) blame_me();
    watch();
}
static inline void charge(uint32_t a, int64_t n) {
    if (!a) return;
    if (a == whose && (owed += n, owed <= LOT && owed >= -LOT)) return;
    if (a == whose) { n = owed; owed = 0; }
    charge_now(a, n);
}
// The threads that worked for somebody, so that it can be told whose pages come from disk. A thread keeps its place until it ends.
enum { CREW = 512 };
static struct Hand { int32_t tid; uint32_t whose; int64_t seen; uint64_t flag; } crew[CREW];     // `seen` is 1 more than what it had waited
#ifdef __linux__
static _Thread_local struct Hand *hand;
static pid_t crew_of;                    // a forked child has other threads
static void sign_up(uint32_t a, uint64_t f) {
    int32_t me = 0;
    if (!hand || crew_of != getpid()) {
        me = (int32_t)syscall(SYS_gettid);
        hand = NULL;
        for (int i = 0; i < CREW && !hand; i++) {
            int32_t none = 0;
            if (__atomic_compare_exchange_n(&crew[i].tid, &none, me, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) hand = &crew[i];
        }
        crew_of = getpid();
    }
    if (!hand) return;
    __atomic_store_n(&hand->whose, a, __ATOMIC_RELAXED);
    __atomic_store_n(&hand->flag, f, __ATOMIC_RELAXED);
}
#endif
void monodons_heap_for(uint32_t a, uint64_t f) {
    if (a >= ACCOUNTS) a = 0;
    if (a != mine) {
        if (has_turn) turn_back();
        look_in = 0;
        int64_t n = owed;
        owed = 0;
        if (whose && n) charge_now(whose, n);
        if (!a && __atomic_load_n(&accounts[whose].blamed, __ATOMIC_RELAXED) == mine) call_over();
        mine = a;
        whose = accounts[a].of;
    }
#ifdef __linux__
    if (a && accounts[whose].soft) sign_up(whose, f);
#else
    (void)f;
#endif
}
// A new account, or 0 when there are too many. One that was closed is used again once hardly a block is left on it. `of` is the account of
// a connection to the same database, or 0 for the first one.
uint32_t monodons_heap_account(uint32_t of) {
    static uint32_t from = 1;                // none before it is free
    uint32_t a = 0, held = 0;
    if (of >= ACCOUNTS) return 0;
    pthread_mutex_lock(&accounts_mu);
    if (freed < from) from = freed;
    freed = ACCOUNTS;
    for (uint32_t i = from; i < ACCOUNTS && !a; i++) {
        int64_t n = __atomic_load_n(&accounts[i].used, __ATOMIC_RELAXED);
        if (accounts[i].state != OPEN && (accounts[i].state != SHUT || (n < (1 << 20) && !__atomic_load_n(&accounts[i].away, __ATOMIC_RELAXED)))) a = i;
        else if (accounts[i].state != OPEN && !held) held = i;
    }
    from = held ? held : a ? a + 1 : ACCOUNTS;
    if (a) {
        Account *x = &accounts[a];
        x->used = x->soft = x->most = x->filed = x->disk = x->said = x->apart = x->asked = x->spent = 0;
        memset(x->waits, 0, sizeof x->waits);
        x->flag = 0;
        x->blamed = x->sure = x->looks = 0;
        __atomic_store_n(&x->turn, 0, __ATOMIC_RELAXED);
        x->tickets = x->serving = 0;
        __atomic_store_n(&x->users, 0, __ATOMIC_RELAXED);
        x->of = of ? accounts[of].of : a;
        __atomic_add_fetch(&accounts[x->of].users, 1, __ATOMIC_RELAXED);
        x->state = OPEN;
        if (a > in_all) __atomic_store_n(&in_all, a, __ATOMIC_RELAXED);
    }
    pthread_mutex_unlock(&accounts_mu);
    return a;
}
static void shut(uint32_t a) {
    accounts[a].state = SHUT;
    accounts[a].soft = accounts[a].most = accounts[a].asked = 0;
    if (a < freed) freed = a;
}
// The connection with this account is gone. The database's stays until the last one is.
void monodons_heap_shut(uint32_t a) {
    if (!a || a >= ACCOUNTS) return;
    pthread_mutex_lock(&accounts_mu);
    uint32_t of = accounts[a].of;
    if (a != of) shut(a);
    if (!__atomic_sub_fetch(&accounts[of].users, 1, __ATOMIC_RELAXED)) shut(of);
    pthread_mutex_unlock(&accounts_mu);
}
// What the process holds, the way a container counts it, or 0 when nobody can say.
static int64_t held_now(void) {
#ifdef __APPLE__
    task_vm_info_data_t t;
    mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    return task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&t, &n) ? 0 : (int64_t)t.phys_footprint;
#else
    char b[128];
    long size, all, shared;
    int fd = open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
    ssize_t n = fd < 0 ? -1 : read(fd, b, sizeof b - 1);
    if (fd >= 0) close(fd);
    if (n <= 0) return 0;
    b[n] = 0;
    return sscanf(b, "%ld %ld %ld", &size, &all, &shared) == 3 ? (int64_t)(all - shared) * getpagesize() : 0;
#endif
}

// Whether the account this thread works for has little left.
static inline int nearly_full(size_t n) {
    int64_t most = whose ? __atomic_load_n(&accounts[whose].soft, __ATOMIC_RELAXED) : 0;
    if (whose && !most) most = __atomic_load_n(&accounts[whose].most, __ATOMIC_RELAXED);
    return most && __atomic_load_n(&accounts[whose].used, __ATOMIC_RELAXED) + (int64_t)n > most / 4 * 3;
}
// How many bytes may wait: as many as were in use before and are not now, so that a query which frees and asks again and again gets the same
// memory while the most it ever takes does not grow. Fresh memory is dear, above all where the system gives it out in pieces of 4 KB.
// In any case an eighth of what is in use, and at least 3 MB. An account with plenty left has a quarter of that wait once much was in
// use: work on many rows puts them away some hundred megabytes at a time and asks for as many again. Once it is short it is a part of what may lie in memory: a scan
// frees the columns of one row group and asks for the same again with the next. At most 1 GB, and 64 MB where nobody set a limit.
#ifndef WAIT_SHORT
#define WAIT_SHORT 3
#endif
static size_t may_wait(void) {
    size_t n = heap.used / 8, was = heap.high > heap.used ? heap.high - heap.used : 0, lo = 3 << 20, hi = 64 << 20;
    if (n < was) n = was;
    int64_t soft = whose ? __atomic_load_n(&accounts[whose].soft, __ATOMIC_RELAXED) : 0, left = soft - __atomic_load_n(&accounts[whose].used, __ATOMIC_RELAXED);
    if (soft) hi = 1 << 30;
    if (left > (256 << 20) && heap.high > (96 << 20) && n < (size_t)(left / 4)) n = (size_t)(left / 4);
    if (nearly_full(0)) {
        int64_t most = __atomic_load_n(&accounts[whose].soft, __ATOMIC_RELAXED);
        if (!most) return lo;
        most /= WAIT_SHORT;
        if (hi > (size_t)most) hi = (size_t)most;
    }
    return n < lo || hi < lo ? lo : n > hi ? hi : n;
}

// A block that grows gets room for twice as much, and what nobody has written to yet takes no memory. How much of what was asked for
// is like that shows in what the process holds: `idle` is what it held less at the last look while little was in use.
static int64_t idle;
#ifndef PART
#define PART 60
#endif
#ifndef APART
#define APART 12
#endif
static int64_t asked_now(void) { return (int64_t)(__atomic_load_n(&heap.used, __ATOMIC_RELAXED) + __atomic_load_n(&heap.waiting, __ATOMIC_RELAXED)); }
// Sets the most bytes an account may have, 0 for any number, and how many may come on top for work that nobody counts; then where on
// disk there is more, how much of it, and how much all files there may have. Called when a statement of the connection with this account and flag
// begins. What others do at the time goes on.
static void set_dir(uint32_t a, const uint8_t *dir, size_t n);
void monodons_heap_limit(uint32_t a, uint64_t most, uint64_t spare, const uint8_t *dir, size_t n, uint64_t disk, uint64_t said, uint64_t f) {
    if (!a || a >= ACCOUNTS) return;
    Account *x = &accounts[accounts[a].of];
    if (most) watch_from_now();
    set_dir(accounts[a].of, dir, n);
    accounts[a].flag = f;
    __atomic_store_n(&accounts[a].asked, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&x->disk, (int64_t)disk, __ATOMIC_RELAXED);
    __atomic_store_n(&x->said, (int64_t)said, __ATOMIC_RELAXED);
    int blamed = __atomic_load_n(&x->blamed, __ATOMIC_RELAXED) == a;
    if (blamed) not_me(x, a);
    if (blamed || alone(x)) __atomic_store_n(&x->spent, 0, __ATOMIC_RELAXED);
    for (int i = 0; i < 8; i++) if (__atomic_load_n(&x->waits[i].flag, __ATOMIC_RELAXED) == f) __atomic_store_n(&x->waits[i].n, 0, __ATOMIC_RELAXED);
    // Pages of the file take memory too until it is short, so they get a part of it: with little, what is used at random would
    // be read again and again. The same part is what a query can still have once the disk is full.
    __atomic_store_n(&x->soft, most && disk ? (int64_t)(most / 100 * PART) : 0, __ATOMIC_RELAXED);
    __atomic_store_n(&x->most, most ? (int64_t)(most + spare) : 0, __ATOMIC_RELAXED);
    __atomic_store_n(&x->apart, (int64_t)(most / 100 * APART), __ATOMIC_RELAXED);
    __atomic_store_n(&x->spare, (int64_t)spare, __ATOMIC_RELAXED);
    if (most && asked_now() < (64 << 20)) __atomic_store_n(&idle, asked_now() - held_now(), __ATOMIC_RELAXED);
}
static int over(uint32_t a, int64_t more) {
    int64_t most = most_now(a), used = __atomic_load_n(&accounts[a].used, __ATOMIC_RELAXED) + more;
    if (!most || used <= most) return 0;
    int64_t held = held_now(), none = held ? asked_now() - held - __atomic_load_n(&idle, __ATOMIC_RELAXED) : 0;
    return used - (none > 0 ? none : 0) > most;
}
// Whether the database this thread works for has more than it may, by the fault of this connection.
int32_t monodons_heap_over(void) {
    Account *x = &accounts[whose];
    if (!whose || (!alone(x) && __atomic_load_n(&x->sure, __ATOMIC_RELAXED) != mine)) return 0;
    return over(whose, owed);
}

// Counts how often the threads of each account waited for a page. What is read in a row comes ahead of time and hardly counts, but
// what is used at random may take a wait for every row, and such a query would go on for hours. When nobody looked for a while, or never
// at a thread, what it has waited since then may be the caller's doing, so counting only begins.
#ifndef MOST_WAITS
#define MOST_WAITS 50000
#endif
void monodons_flag_too_much(uint64_t flag);
static void count_waits(int begin) {
#ifdef __linux__
    for (int i = 0; i < CREW; i++) {
        struct Hand *h = &crew[i];
        int32_t tid = __atomic_load_n(&h->tid, __ATOMIC_ACQUIRE);
        if (!tid) continue;
        char b[600];
        snprintf(b, sizeof b, "/proc/self/task/%d/stat", tid);
        int fd = open(b, O_RDONLY | O_CLOEXEC);
        ssize_t n = fd < 0 ? -1 : read(fd, b, sizeof b - 1);
        if (fd >= 0) close(fd);
        if (n <= 0) {                        // the thread has ended
            if (fd >= 0 || errno == ENOENT) { h->seen = 0; __atomic_store_n(&h->tid, 0, __ATOMIC_RELEASE); }
            continue;
        }
        b[n] = 0;
        long long now = 0;
        char *p = strrchr(b, ')');
        if (!p || sscanf(p + 1, " %*c %*d %*d %*d %*d %*d %*u %*u %*u %lld", &now) != 1) continue;
        int64_t more = h->seen && !begin ? now + 1 - h->seen : 0;
        h->seen = now + 1;
        if (more <= 0) continue;
        Account *x = &accounts[__atomic_load_n(&h->whose, __ATOMIC_RELAXED)];
        uint64_t f = __atomic_load_n(&h->flag, __ATOMIC_RELAXED);
        int k = 0;                           // its place, or that of whom has waited least
        for (int j = 0; j < 8 && x->waits[k].flag != f; j++) if (x->waits[j].flag == f || x->waits[j].n < x->waits[k].n) k = j;
        if (x->waits[k].flag != f) { x->waits[k].flag = f; x->waits[k].n = 0; }
        if (__atomic_add_fetch(&x->waits[k].n, more, __ATOMIC_RELAXED) > MOST_WAITS && x->away) monodons_flag_too_much(f);
    }
#endif
}

// While an account is past what it may have, a thread looks every half a millisecond whether that is so in earnest, and then puts the
// flag up of the query that is to blame. Loops that take long look at that flag; most of them could not ask themselves. While blocks are
// on disk it looks now and then how much they are waited for.
static struct { pthread_mutex_t mu; pthread_cond_t cv; int awake; pid_t pid; } watcher = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER};
// Whether to wait a little: the account is hardly past its limit, and another connection has taken more than the one to blame. If that asks for
// more as well, it is the one that has to stop.
static int patient(uint32_t a, uint32_t b) {
    Account *x = &accounts[a];
    int64_t n = __atomic_load_n(&accounts[b].asked, __ATOMIC_RELAXED);
    if (alone(x) || __atomic_load_n(&x->used, __ATOMIC_RELAXED) - most_now(a) > x->apart / 2 || ++x->looks > 40) return 0;
    for (uint32_t i = 1; i <= __atomic_load_n(&in_all, __ATOMIC_RELAXED); i++) if (accounts[i].of == a && __atomic_load_n(&accounts[i].asked, __ATOMIC_RELAXED) > n) return 1;
    return 0;
}
static void nobody(Account *x) {
    __atomic_store_n(&x->blamed, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&x->sure, 0, __ATOMIC_RELAXED);
    x->looks = 0;
}
// The watcher has this lock while it tells somebody, so that nobody hears of it when another statement has begun.
static pthread_mutex_t telling = PTHREAD_MUTEX_INITIALIZER;
static void not_me(Account *x, uint32_t a) {
    pthread_mutex_lock(&telling);
    if (__atomic_load_n(&x->blamed, __ATOMIC_RELAXED) == a) nobody(x);
    pthread_mutex_unlock(&telling);
}
// When its call is over, a connection asks for nothing. If it is alone and has too much, it hears so at its next call.
static void call_over(void) {
    Account *x = &accounts[whose];
    if (alone(x) && over(whose, 0) && accounts[mine].flag) monodons_flag_too_much(accounts[mine].flag);
    not_me(x, mine);
}
static void *watching(void *x) {
    (void)x;
    int64_t last = 0;
    for (;;) {
        int any = 0, away = 0;
        struct timespec t;
        clock_gettime(CLOCK_REALTIME, &t);
        int64_t now = (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
        for (uint32_t a = 1; a <= __atomic_load_n(&in_all, __ATOMIC_RELAXED); a++) away |= __atomic_load_n(&accounts[a].away, __ATOMIC_RELAXED) > 0;
        if (away && (now >= last + 20 || now < last)) { count_waits(now > last + 500 || now < last); wipe(); last = now; }
        for (uint32_t a = 1; a <= __atomic_load_n(&in_all, __ATOMIC_RELAXED); a++) {
            Account *x = &accounts[a];
            int64_t most = most_now(a);
            uint32_t b = __atomic_load_n(&x->blamed, __ATOMIC_RELAXED);
            int spent = __atomic_exchange_n(&x->spent, 0, __ATOMIC_RELAXED), full = most && (spent || __atomic_load_n(&x->used, __ATOMIC_RELAXED) > most);
            any |= full;
            if (!b) continue;
            if (full && patient(a, b)) { if (spent) __atomic_store_n(&x->spent, 1, __ATOMIC_RELAXED); continue; }
            if (!full) { not_me(x, b); continue; }
            if (!spent && !over(a, 0)) continue;
            pthread_mutex_lock(&telling);
            if (__atomic_load_n(&x->blamed, __ATOMIC_RELAXED) == b) {
                __atomic_store_n(&x->sure, b, __ATOMIC_RELAXED);
                if (accounts[b].flag) monodons_flag_too_much(accounts[b].flag);
            }
            pthread_mutex_unlock(&telling);
        }
        if (any) { struct timespec t = {0, 500000}; nanosleep(&t, NULL); continue; }
        pthread_mutex_lock(&watcher.mu);
        __atomic_store_n(&watcher.awake, 0, __ATOMIC_RELEASE);
        if (away) {
            t.tv_nsec += 20000000;
            if (t.tv_nsec >= 1000000000) { t.tv_nsec -= 1000000000; t.tv_sec++; }
            if (!watcher.awake) pthread_cond_timedwait(&watcher.cv, &watcher.mu, &t);
            __atomic_store_n(&watcher.awake, 1, __ATOMIC_RELEASE);
        } else while (!watcher.awake) pthread_cond_wait(&watcher.cv, &watcher.mu);
        pthread_mutex_unlock(&watcher.mu);
    }
    return NULL;
}
static void watch(void) {
    if (__atomic_load_n(&watcher.awake, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&watcher.mu);
    watcher.awake = 1;
    pthread_cond_signal(&watcher.cv);
    pthread_mutex_unlock(&watcher.mu);
}
// Called when a statement begins, for whoever wakes the thread up may hold locks that making it takes too. A forked child has none.
static void watch_from_now(void) {
    pid_t me = getpid();
    pthread_t th;
    if (__atomic_load_n(&watcher.pid, __ATOMIC_ACQUIRE) == me) return;
    pthread_mutex_lock(&watcher.mu);
    int fresh = watcher.pid != me;
    if (fresh) watcher.awake = 1;
    __atomic_store_n(&watcher.pid, me, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&watcher.mu);
    if (!fresh) return;
    if (pthread_create(&th, NULL, watching, NULL)) __atomic_store_n(&watcher.pid, 0, __ATOMIC_RELEASE); else pthread_detach(th);
}

// From which size a block is large. The system's allocator would keep too many of them. On disk each has to be mapped by itself, of which a process
// may only do so many.
#define LEAST ((size_t)65536)
static inline int full(size_t n);
static inline size_t large(size_t n) { return full(n) ? 4 * LEAST : LEAST; }

static struct {
    void *(*malloc)(size_t), *(*calloc)(size_t, size_t), *(*realloc)(void *, size_t);
    void (*free)(void *);
    int (*align)(void **, size_t, size_t);
} sys;
#ifdef __GLIBC__
extern void *__libc_malloc(size_t), *__libc_calloc(size_t, size_t), *__libc_realloc(void *, size_t), *__libc_memalign(size_t, size_t);
extern void __libc_free(void *);
static int align_sys(void **p, size_t a, size_t n) { return (*p = __libc_memalign(a, n)) ? 0 : ENOMEM; }
#endif
__attribute__((noinline, cold)) static void find_sys(void) {
#ifdef __GLIBC__
    sys.calloc = __libc_calloc; sys.realloc = __libc_realloc; sys.free = __libc_free; sys.align = align_sys;
    __atomic_store_n(&sys.malloc, __libc_malloc, __ATOMIC_RELEASE);
#else
    sys.calloc = (void *(*)(size_t, size_t))dlsym(RTLD_NEXT, "calloc"); sys.realloc = (void *(*)(void *, size_t))dlsym(RTLD_NEXT, "realloc");
    sys.free = (void (*)(void *))dlsym(RTLD_NEXT, "free"); sys.align = (int (*)(void **, size_t, size_t))dlsym(RTLD_NEXT, "posix_memalign");
    __atomic_store_n(&sys.malloc, (void *(*)(size_t))dlsym(RTLD_NEXT, "malloc"), __ATOMIC_RELEASE);
#endif
}
#define SYS() do { if (__builtin_expect(!__atomic_load_n(&sys.malloc, __ATOMIC_ACQUIRE), 0)) find_sys(); } while (0)
static uint64_t mark(const Big *b) { return (uint64_t)(uintptr_t)b ^ 0xB10DB10C5EED5EEDu; }
static Big *big(void *p) {
    if (((uintptr_t)p & 4095) != HEAD) return NULL;
    Big *b = (Big *)((char *)p - HEAD);
    return b->mark == mark(b) ? b : NULL;
}
// Four sizes for each doubling. Returns which one holds `n` bytes, and its bytes.
static int size_for(size_t n, size_t *room) {
    int top = 63 - __builtin_clzll((unsigned long long)n - 1);
    size_t step = (size_t)1 << (top - 2);
    *room = (n + step - 1) & ~(step - 1);
    int k = (top - 16) * 4 + (int)((*room >> (top - 2)) & 7) - (*room >> (top + 1) ? -4 : 4);
    return k < 0 ? 0 : k < SIZES ? k : SIZES - 1;
}

static void in_use(int64_t more) {
    lock_soon(&heap.mu);
    heap.used += (size_t)more;
    if (heap.used > heap.high) heap.high = heap.used;
    pthread_mutex_unlock(&heap.mu);
}

// The other way round, for all but the first and the last.
static size_t room_of(int k) { return (size_t)(5 + (k - 1) % 4) << (14 + (k - 1) / 4); }

// ---- blocks on disk
// What is asked for on an account that is full comes from a file without a name, as long as there is room for that. Whoever uses it
// does not notice, and the system writes it out when it needs the memory, which is why it does not count. So work that nobody taught
// to spill does so too, only slower; a query fails once this is full as well. Parts of the file that are free again wait for the next
// block of their size, and the file goes when nothing is in it.
int monodons_temp_file(const char *dir);
void monodons_close_later(int fd, uint64_t size);
typedef struct { uint64_t *at; uint32_t n, cap; } Parts;
// One for each directory that somebody uses. Where a block is says which in its top bits.
typedef struct {
    char *dir;                   // NULL while there is no file
    int fd, keeps;               // `keeps`: see `keeps_room`
    uint64_t size, end, live;    // bytes the file has, that were handed out so far, and that are in use
    uint64_t parts;              // in how many parts those are
    Parts free[SIZES];
} File;
enum { FILES = 32, FILE_BIT = 56 };
static struct {
    pthread_mutex_t mu;
    uint32_t age;                // how many forks ago: a child has its parent's blocks, which it must not write to
    File of[FILES];
} disk = {.mu = PTHREAD_MUTEX_INITIALIZER};
#ifndef LONGER
#define LONGER ((uint64_t)16 << 20)
#endif
#ifndef ZERO_FROM
#define ZERO_FROM (1 << 18)
#endif
static void set_dir(uint32_t a, const uint8_t *dir, size_t n) {
    pthread_mutex_lock(&disk.mu);
    char *was = accounts[a].dir;
    int same = was && strlen(was) == n && !memcmp(was, dir, n);
    pthread_mutex_unlock(&disk.mu);
    if (same) return;
    char *d = malloc(n + 1);
    if (!d) return;
    memcpy(d, dir, n);
    d[n] = 0;
    pthread_mutex_lock(&disk.mu);
    was = accounts[a].dir;
    accounts[a].dir = d;
    pthread_mutex_unlock(&disk.mu);
    free(was);
}
// What the process holds past what was asked for here since little was in use: small blocks, and whatever the caller does. Looked up
// every millisecond.
static int64_t others(void) {
    static int64_t n, at;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    int64_t now = t.tv_sec * 1000 + t.tv_nsec / 1000000;
    if (__atomic_exchange_n(&at, now, __ATOMIC_RELAXED) != now) {
        int64_t held = held_now(), x = held ? held - asked_now() + __atomic_load_n(&idle, __ATOMIC_RELAXED) : 0;
        __atomic_store_n(&n, x > 0 ? x : 0, __ATOMIC_RELAXED);
    }
    return __atomic_load_n(&n, __ATOMIC_RELAXED);
}
#ifndef FEW_MORE
#define FEW_MORE 4
#endif
// Whether `n` more bytes should not come from memory: 1 when it is time for the disk, 2 when memory is full. What waits, what is free in
// pieces and what nobody counts takes memory too. It may not be this account's, but then a query only gets slower.
static int64_t unused(void);
static int empty_out(void);
static inline int full(size_t n) {
    if (!nearly_full(n)) return 0;
    Account *x = &accounts[whose];
    int64_t soft = __atomic_load_n(&x->soft, __ATOMIC_RELAXED), now;
    if (!soft) return 0;
    now = __atomic_load_n(&x->used, __ATOMIC_RELAXED) + owed + (int64_t)n + unused() + others();
    if (now <= soft) return 0;
    if (now > most_now(whose)) return 2;
    // Most blocks are what a chunk is made in, filled at once and soon given back. On disk each is written out for nothing, 15 GB of them in a
    // query with 2 GB of rows. So one stays in memory while a few more like it fit, below what is left to an account with blocks on disk.
    int64_t low = __atomic_load_n(&x->most, __ATOMIC_RELAXED) - __atomic_load_n(&x->spare, __ATOMIC_RELAXED) - __atomic_load_n(&x->apart, __ATOMIC_RELAXED);
    return now + FEW_MORE * (int64_t)n > low;
}
// When the disk refuses a block that memory has room for, that is set aside at once, for several threads may be told so at the same time.
// Whoever was told gives it back when the block is on the account.
static _Thread_local int64_t promised;
static void promise_kept(void) { if (promised) { __atomic_sub_fetch(&accounts[whose].used, promised, __ATOMIC_RELAXED); promised = 0; } }
// Blood cannot be told that there is no more memory: the process ends. So a query that is over gets what it asks for until it hears of that, but not
// all its threads at a time, each with what it is at: that was 3 GB at a limit of 128 MB. One goes on, and the others wait until enough was given
// back, for whoever hears that it is over gives back all it has. The one may itself wait for something that one of the others holds, or do something else by now.
// So it is the next one's turn when it has ended, when it sleeps until somebody wakes it, when it says so because it looks again and again whether something
// is there (`monodons_heap_wait`), or when it had `TURN` ms of a processor and did not ask. How long that took
// says nothing: on a full machine, or once a container has used up its share of the processors, nobody gets to do anything for 100 ms, and
// then all of them went on at once. After `AT_MOST` ms at the front of the line it is the waiter's turn in any case. Where a sandbox does not say whether a thread sleeps, one does whose
// clock stands still while whoever looks is woken on time, `STILL` times in a row; and where there is no such clock, `BLIND` ms have to do. Nobody may hold a lock of this file here.
#ifndef TURN
#define TURN 20
#endif
#ifndef AT_MOST
#define AT_MOST 500
#endif
#define STILL 20
#define BLIND 10
static inline uint32_t self(void) {
#ifdef __linux__
    return (uint32_t)syscall(SYS_gettid);
#else
    return pthread_mach_thread_np(pthread_self());
#endif
}
// How many microseconds of a processor a thread of this process has had, -1 when there is none with that number, or -2 when nobody can say. `sleeps` gets whether
// it waits for somebody to wake it, or -1 when nobody can say: who waits for the disk or for a processor does not.
static int64_t work_of(uint32_t who, int *sleeps) {
    *sleeps = 0;
#ifdef __linux__
    struct timespec t;
    // The clock that pthread_getcpuclockid gives, which must not be asked for a thread that has ended. A sandbox may refuse it, for this thread as well.
    if (clock_gettime((clockid_t)(~who << 3 | 6), &t)) return errno == EINVAL && !clock_gettime((clockid_t)(~self() << 3 | 6), &t) ? -1 : -2;
    char b[600];
    snprintf(b, sizeof b, "/proc/self/task/%u/stat", who);
    int fd = open(b, O_RDONLY | O_CLOEXEC);
    ssize_t n = fd < 0 ? -1 : read(fd, b, sizeof b - 1);
    if (fd >= 0) close(fd);
    b[n > 0 ? n : 0] = 0;
    char *p = strrchr(b, ')');
    *sleeps = !p || p[1] != ' ' ? -1 : p[2] == 'S';
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
#else
    thread_basic_info_data_t i;
    mach_msg_type_number_t n = THREAD_BASIC_INFO_COUNT;
    if (thread_info(who, THREAD_BASIC_INFO, (thread_info_t)&i, &n)) return -1;
    *sleeps = i.run_state == TH_STATE_WAITING;
    return ((int64_t)i.user_time.seconds + i.system_time.seconds) * 1000000 + i.user_time.microseconds + i.system_time.microseconds;
#endif
}
static inline int told(void) { return mine && __atomic_load_n(&accounts[whose].sure, __ATOMIC_RELAXED) == mine; }
static int past(size_t n) {
    Account *x = &accounts[whose];
    int64_t most = most_now(whose);
    if (__atomic_load_n(&x->soft, __ATOMIC_RELAXED)) return full(n) == 2;
    return most && __atomic_load_n(&x->used, __ATOMIC_RELAXED) + owed + (int64_t)n > most;
}
// Whether the query is over, as far as anybody knows. Where nothing can go to disk that is not said by a refusal, and the watcher may not have had a processor
// since. Look even with other connections open: they may all be idle. Only the watcher decides which one to stop.
static inline int is_over(size_t n) {
    if (told()) return 1;
    if (!nearly_full(n) || __atomic_load_n(&accounts[whose].soft, __ATOMIC_RELAXED) || !past(n)) return 0;
    // A block that takes us over may be freed before we ever charge it. Bound the cost of both answers.
    if (n <= look_in) { look_in -= n; return was_over; }
    was_over = over(whose, owed + (int64_t)n);
    look_in = LOT;
    return was_over;
}
// `turn` has the thread whose turn it is in its upper half, and in the lower one a number that changes whenever that thread asks.
__attribute__((noinline, cold)) static void in_turn(size_t n) {
    if (!past(n)) return;
    // Even when the disk refuses, a small query must not hold up the one the watcher is waiting to see ask again.
    Account *x = &accounts[mine];
    const uint32_t me = self();
    uint64_t own = __atomic_load_n(&x->turn, __ATOMIC_RELAXED);
    if (own >> 32 == me && __atomic_compare_exchange_n(&x->turn, &own, (uint64_t)me << 32 | (uint32_t)(own + 1), 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        has_turn = 1;
        return;
    }
    // Only the first waiter times the holder. Otherwise all those whose wait ran out together go on at once.
    // A holder that lost its turn joins at the back. Pass the place on even if there is room again or a caller
    // cancelled the thread: otherwise a cancellation at nanosleep would leave everyone behind it waiting forever.
    int cancel;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel);
    uint32_t ticket = __atomic_fetch_add(&x->tickets, 1, __ATOMIC_RELAXED);
    while (__atomic_load_n(&x->serving, __ATOMIC_ACQUIRE) != ticket) {
        struct timespec z = {0, 500000};
        nanosleep(&z, NULL);
    }
    uint64_t seen = 0;
    int64_t until = 0, since = 0, had = 0, last = 0;
    int slept = 0, sleeps, on_time = 0;
    long nap = 200000;
    while (past(n)) {
        struct timespec t;
        uint64_t w = __atomic_load_n(&x->turn, __ATOMIC_RELAXED);
        uint64_t next = (uint64_t)me << 32 | (uint32_t)(w + 1);
        const uint32_t who = (uint32_t)(w >> 32);
        int go = !who || who == me;
        if (!go) {
            clock_gettime(CLOCK_MONOTONIC, &t);
            int64_t now = (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
            if (!until) until = now + AT_MOST;
            // Another request renews the turn, never the wait. At the deadline even a renewal racing us must give way.
            if (now >= until) { __atomic_store_n(&x->turn, next, __ATOMIC_RELAXED); has_turn = 1; break; }
            int64_t work = work_of(who, &sleeps);
            if (w != seen) { seen = w; since = now; had = work; slept = 0; nap = 200000; } else slept = sleeps > 0 || (sleeps < 0 && on_time && work == last) ? slept + 1 : 0;
            last = work;
            go = work == -1 || work - had > TURN * 1000 || slept > (sleeps < 0 ? STILL : 5) || (work == -2 && now - since > BLIND);
        }
        if (go) {
            if (!__atomic_compare_exchange_n(&x->turn, &w, next, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) continue;
            has_turn = 1;
            break;
        }
        struct timespec z = {0, nap}, up;
        nanosleep(&z, NULL);
        clock_gettime(CLOCK_MONOTONIC, &up);
        on_time = (up.tv_sec - t.tv_sec) * 1000000000 + up.tv_nsec - t.tv_nsec < nap + 1000000;
        if (nap < 2000000) nap *= 2;         // the one needs the processor more than those who look
    }
    __atomic_store_n(&x->serving, ticket + 1, __ATOMIC_RELEASE);
    pthread_setcancelstate(cancel, NULL);
}
// Whoever has the turn and goes on to work for somebody else gives it back.
__attribute__((noinline, cold)) static void turn_back(void) {
    Account *x = &accounts[mine];
    uint64_t w = __atomic_load_n(&x->turn, __ATOMIC_RELAXED);
    has_turn = 0;
    if (w >> 32 == self()) __atomic_compare_exchange_n(&x->turn, &w, (uint64_t)(uint32_t)(w + 1), 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}
// The thread is about to look later whether what it waits for is there, which one of those who wait for their turn may have to make.
void monodons_heap_wait(void) { if (has_turn) turn_back(); }
// Whether the system makes who writes to a mapped file wait for the disk by what its container may have. Where it does not, memory fills with
// what is not written yet, and the process is ended for it: so it is under the first version of cgroups, and on xfs before Linux 5.4.
static int paced(void) {
#ifdef __linux__
    static int known;                    // 1 for no and 2 for yes
    int is = __atomic_load_n(&known, __ATOMIC_RELAXED);
    if (is) return is - 1;
    struct utsname u;
    int major = 0, minor = 0;
    is = 1 + (!uname(&u) && sscanf(u.release, "%d.%d", &major, &minor) == 2 && (major > 5 || (major == 5 && minor >= 4)));
    char b[8192];
    int fd = open("/proc/self/cgroup", O_RDONLY | O_CLOEXEC);
    ssize_t n = fd < 0 ? 0 : read(fd, b, sizeof b - 1);
    if (fd >= 0) close(fd);
    b[n > 0 ? n : 0] = 0;
    // A line has a number, the controllers of the first version, and a path; of the second one it has none.
    for (char *l = b, *end; *l; l = end) {
        end = strchr(l, '\n');
        if (end) *end++ = 0; else end = l + strlen(l);
        char *c = strchr(l, ':'), *p = c ? strchr(c + 1, ':') : NULL;
        if (!p) continue;
        *p = 0;
        for (char *w = c; w; w = strchr(w + 1, ',')) if (!strcmp(w + 1, "memory") || !strncmp(w + 1, "memory,", 7)) is = 1;
    }
    __atomic_store_n(&known, is, __ATOMIC_RELAXED);
    return is - 1;
#else
    return 1;
#endif
}
// Whether a file has its room for certain once that is set aside. A page that finds none when it is written ends the process, with the
// queries of everybody else, so this has to be known: a file system that writes to another place each time cannot promise it, and one
// in memory is of no use. An overlay does not say what it lies on. Of those that may be, only ext4 and xfs count files and tell where
// the parts of one are.
static int sure_place(int fd) {
#ifdef __linux__
    struct statfs f;
    if (!paced() || fstatfs(fd, &f)) return 0;
    if (f.f_type == 0xEF53 || f.f_type == 0x58465342) return 1;
    struct fiemap m = {.fm_length = FIEMAP_MAX_OFFSET};
    return f.f_type == 0x794c7630 && f.f_files && !ioctl(fd, FS_IOC_FIEMAP, &m);
#else
    return fd >= 0;
#endif
}
// How many of `most` bytes the disk of a directory has room for, as far as that shows without a file there: 0 where no block may lie. Looked
// up once a second, for whoever wants to know before it begins whether something large can be done.
uint64_t monodons_heap_disk(const uint8_t *dir, size_t n, uint64_t most) {
    static struct { char dir[512]; int64_t at; uint64_t room; } seen;
    struct timespec t;
    struct statfs f;
    if (!paced()) return 0;
    if (!most || !n || n >= sizeof seen.dir) return most;
    clock_gettime(CLOCK_MONOTONIC, &t);
    pthread_mutex_lock(&disk.mu);
    if (seen.at != t.tv_sec + 1 || strlen(seen.dir) != n || memcmp(seen.dir, dir, n)) {
        memcpy(seen.dir, dir, n);
        seen.dir[n] = 0;
        seen.at = t.tv_sec + 1;
        seen.room = UINT64_MAX;
        if (!statfs(seen.dir, &f)) {
            seen.room = (uint64_t)f.f_bavail * (uint64_t)f.f_bsize / 2;
#ifdef __linux__
            if (f.f_type != 0xEF53 && f.f_type != 0x58465342 && !(f.f_type == 0x794c7630 && f.f_files)) seen.room = 0;
#endif
        }
    }
    uint64_t room = seen.room;
    pthread_mutex_unlock(&disk.mu);
    return room < most ? room : most;
}
// Writes zeros to a new part of the file, past the system's cache. A file system knows only what its disk says it has, and a disk that shares its room with
// others may have less: then the one copy of a page would be lost when it is written, long after it was handed out. Now the disk says so here.
#ifdef __linux__
// Whether `FALLOC_FL_ZERO_RANGE` keeps the same room, which then need not be read before it is written to. On ext4 it does; XFS takes other room, for
// which nobody has asked the disk. An overlay, as a container's own files are on, hands on what the file below it says of itself, and only ext4 says this.
static int keeps_room(int fd) {
    unsigned flags[2] = {0, 0};
    return !ioctl(fd, FS_IOC_GETFLAGS, flags) && (flags[0] & FS_EXTENT_FL);
}
static int is_there(int fd, uint64_t from, uint64_t to) {
    enum { ONCE = 1 << 20 };
    static const char *zeros;
    if (!zeros) {
        void *p = mmap(NULL, ONCE, PROT_READ, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED) return 0;
        zeros = p;
    }
    int how = fcntl(fd, F_GETFL), ok = how >= 0 && !fcntl(fd, F_SETFL, how | O_DIRECT);
    while (ok && from < to) {
        ssize_t n = pwrite(fd, zeros, to - from < ONCE ? to - from : ONCE, (off_t)from);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) ok = 0; else from += (uint64_t)n;
    }
    if (how >= 0) fcntl(fd, F_SETFL, how);
    return ok;
}
#endif
// Makes the file longer. Half of what is free on the disk is for others, but for a query that is about to end, which may have more.
static int longer(File *d, uint64_t n, int last) {
    struct statfs f;
    struct stat st;
    if (fstatfs(d->fd, &f) || fstat(d->fd, &st)) return 0;
    uint64_t has = (uint64_t)st.st_blocks * 512, room = (uint64_t)f.f_bavail * (uint64_t)f.f_bsize + has, most = last ? room / 8 * 7 : room / 2;
    uint64_t more = n > LONGER ? n : LONGER;
    if (has + more > most) more = most > has ? (most - has) >> 20 << 20 : 0;
    if (more < n) return 0;
    uint64_t size = d->size + more;
#ifdef __APPLE__
    fstore_t s = {.fst_flags = F_ALLOCATEALL, .fst_posmode = F_PEOFPOSMODE, .fst_length = (off_t)(size - d->size)};
    if (fcntl(d->fd, F_PREALLOCATE, &s) || ftruncate(d->fd, (off_t)size)) return 0;
#else
    off_t at = (off_t)d->size, len = (off_t)(size - d->size);
    if (fallocate(d->fd, 0, at, len)) return 0;
    if (!is_there(d->fd, d->size, size)) { fallocate(d->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, at, len); return 0; }
    if (d->keeps) fallocate(d->fd, FALLOC_FL_ZERO_RANGE | FALLOC_FL_KEEP_SIZE, at, len);
#endif
    d->size = size;
    return 1;
}
// Of a free part: something is in it that `wipe` has to look at, and whether it may be anything but zeros.
#define USED ((uint64_t)1)
#define DIRTY ((uint64_t)2)
#define PLACE(x) ((x) & ~(USED | DIRTY))
// Gives the disk back what free parts take, for a block that none of them is large enough for. Returns how much that was.
static uint64_t give_up(File *d) {
    uint64_t sum = 0;
    for (int k = 0; k < SIZES - 1; k++) {
        Parts *f = &d->free[k];
        for (; f->n; f->n--) {
            uint64_t at = PLACE(f->at[f->n - 1]), room = room_of(k);
#ifdef __APPLE__
            struct fpunchhole h = {.fp_offset = (off_t)at, .fp_length = (off_t)room};
            if (fcntl(d->fd, F_PUNCHHOLE, &h)) return sum;
#else
            if (fallocate(d->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)at, (off_t)room)) return sum;
#endif
            sum += room;
        }
    }
    return sum;
}
static void put_free(Parts *f, uint64_t at) {
    if (f->n == f->cap) {
        uint64_t *more = sys.realloc(f->at, (f->cap * 2 + 16) * sizeof *more);
        if (!more) return;
        f->at = more;
        f->cap = f->cap * 2 + 16;
    }
    f->at[f->n++] = at;
}
// Forgets a file nobody uses, which the caller has to close.
static int empty(File *d) {
    int fd = d->fd;
    sys.free(d->dir);
    d->dir = NULL;
    d->size = d->end = 0;
    for (int i = 0; i < SIZES; i++) d->free[i].n = 0;
    return fd;
}
// The file for a directory, or NULL when there can be none.
static File *file_in(const char *dir) {
    File *d = NULL;
    for (int i = 0; i < FILES; i++) {
        File *f = &disk.of[i];
        if (f->dir && !strcmp(f->dir, dir)) return f;
        if (!f->dir && !d) d = f;
    }
    size_t n = strlen(dir) + 1;
    int fd = d && n > 1 ? monodons_temp_file(dir) : -1;
    if (fd < 0) return NULL;
    char *name = sure_place(fd) ? sys.malloc(n) : NULL;
    if (!name) { close(fd); return NULL; }
    memcpy(name, dir, n);
    d->dir = name;
    d->fd = fd;
#ifdef __linux__
    d->keeps = keeps_room(fd);
#endif
    return d;
}
static void disk_back(uint32_t a, uint64_t place, size_t room) {
    File *d = &disk.of[place >> FILE_BIT];
    uint64_t at = place & (((uint64_t)1 << FILE_BIT) - 1), size = 0;
    size_t same;
    int k = size_for(room, &same), fd = -1;
    pthread_mutex_lock(&disk.mu);
    put_free(&d->free[k], at | DIRTY | (room >= ZERO_FROM ? USED : 0));
    d->live -= room;
    d->parts--;
    if (!d->live) { size = d->size; fd = empty(d); }
    pthread_mutex_unlock(&disk.mu);
    __atomic_sub_fetch(&accounts[a].away, (int64_t)room, __ATOMIC_RELAXED);
    if (fd >= 0) monodons_close_later(fd, size);
}
// Nobody needs what is in free parts of a file, so it is neither to be written nor to be read again; the room stays set aside. The
// system may wait for the disk here, so the watcher does it. A part that is needed meanwhile is taken as it is.
static void wipe(void) {
#ifdef __linux__
    pthread_mutex_lock(&disk.mu);
    for (int i = 0; i < FILES; i++) for (int k = 0; k < SIZES - 1; k++) {
        File *d = &disk.of[i];
        Parts *f = &d->free[k];
        for (uint32_t j = 0; d->dir && j < f->n; j++) {
            if (!(f->at[j] & USED)) continue;
            uint64_t at = PLACE(f->at[j]), size;
            size_t room = room_of(k);
            int fd = d->fd;
            if (!d->keeps) break;
            f->at[j] = f->at[--f->n];
            d->live += room;                 // so that the file stays
            pthread_mutex_unlock(&disk.mu);
            int bad = fallocate(fd, FALLOC_FL_ZERO_RANGE | FALLOC_FL_KEEP_SIZE, (off_t)at, (off_t)room);
            pthread_mutex_lock(&disk.mu);
            put_free(f, bad ? at | DIRTY : at);
            d->live -= room;
            j = UINT32_MAX;                  // the list may be another by now
            if (d->live) continue;
            size = d->size;
            fd = empty(d);
            pthread_mutex_unlock(&disk.mu);
            monodons_close_later(fd, size);
            pthread_mutex_lock(&disk.mu);
        }
    }
    pthread_mutex_unlock(&disk.mu);
#endif
}
// Maps `room` bytes, one of the sizes of `size_for`, to `where` or anywhere. NULL when there is no room for them; what was there before
// stays. `need` is what `full` said. A query that finds no more disk goes on in memory. When that is full too it is over, but until it
// hears of that it gets what is left of the disk rather than more memory than it may have. `zeros` gets whether nothing else is in it.
static void *disk_get(uint32_t a, size_t room, void *where, uint64_t *at, int need, int *zeros) {
    Account *x = &accounts[a];
    size_t same;
    int k = size_for(room, &same), last = 0, again = 0;
    int64_t away = __atomic_add_fetch(&x->away, (int64_t)room, __ATOMIC_RELAXED), most = __atomic_load_n(&x->disk, __ATOMIC_RELAXED);
    int64_t said = __atomic_load_n(&x->said, __ATOMIC_RELAXED), all = away + __atomic_load_n(&x->filed, __ATOMIC_RELAXED);
    if (away == (int64_t)room) watch();
    int ok = away <= most && (!said || all <= said / 2);
more:
    // It may copy what it has a few times more before it hears of it, which has to go somewhere: up to four times as much, if nobody said how much.
    if (!ok && need == 2) { last = 1; ok = said ? all <= said : (away - (int64_t)room) / 4 <= most; }
    SYS();
    pthread_mutex_lock(&disk.mu);
    File *d = ok && x->dir ? file_in(x->dir) : NULL;
    int none = ok && !d, fd = -1;
    uint64_t from = 0;
    if (d) {
        Parts *f = &d->free[k];
        *zeros = 1;                          // as all of a file that nobody had yet
        if (k < SIZES - 1 && f->n) { from = f->at[--f->n]; *zeros = !(from & DIRTY); from = PLACE(from); }
        else if (d->end + room <= d->size || longer(d, room, last) || (give_up(d) && longer(d, room, last)) || (need == 2 && (last = 1) && longer(d, room, 1))) { from = d->end; d->end += room; }
        else ok = 0;
        if (ok) { d->live += room; d->parts++; }
        fd = d->fd;
        if (!d->live) close(empty(d));
        *at = from | (uint64_t)(d - disk.of) << FILE_BIT;
    } else ok = 0;
    pthread_mutex_unlock(&disk.mu);
    if (last) { blame_me(); __atomic_store_n(&x->spent, 1, __ATOMIC_RELAXED); watch(); }
    if (!ok) {
        // The rest of the statement does not ask again before memory is full, or at all.
        __atomic_store_n(&x->soft, none ? 0 : most_now(a), __ATOMIC_RELAXED);
        if (need == 1 && !none && !again) {
            promised = (int64_t)room;
            if (__atomic_add_fetch(&x->used, promised, __ATOMIC_RELAXED) > most_now(a)) { promise_kept(); need = 2; again = 1; goto more; }
        }
        __atomic_sub_fetch(&x->away, (int64_t)room, __ATOMIC_RELAXED);
        return NULL;
    }
    void *p = mmap(where, room, PROT_READ | PROT_WRITE, MAP_SHARED | (where ? MAP_FIXED : 0), fd, (off_t)from);
    if (p == MAP_FAILED) { disk_back(a, *at, room); return NULL; }
    return p;
}

// What a block consists of that is not all in memory, one part after the other. A block that grows gets another part, so nothing of it
// is copied, for which all of it would have to come back from disk.
typedef struct Whole {
    struct Whole *next, **at;    // among all that have something on disk, under the lock of `disk`
    Big *of;
    uint32_t age, whom;          // see `disk`; whose room on disk it takes
    size_t have, held;           // bytes of all parts, and of those in memory
    int n;
    struct { uint64_t place; size_t room; } part[46];
} Whole;
#define IN_MEMORY UINT64_MAX
static Whole *wholes;
static void listed(Big *b, Whole *w) {
    pthread_mutex_lock(&disk.mu);
    w->of = b;
    w->at = &wholes;
    w->next = wholes;
    if (w->next) w->next->at = &w->next;
    wholes = w;
    pthread_mutex_unlock(&disk.mu);
}
static Whole *whole(const Big *b) { return (Whole *)b->newer; }
static Whole *whole_new(size_t held) {
    SYS();
    Whole *w = sys.malloc(sizeof *w);
    if (!w) return NULL;
    w->age = disk.age;
    w->whom = whose;
    w->have = w->held = held;
    w->n = 0;
    return w;
}
// Another part for at least `n` more bytes, on disk if there is room.
static int extend(Big *b, Whole *w, size_t n, int need) {
    size_t room;
    uint64_t place;
    int zeros;
    size_for(n < LEAST ? LEAST : n, &room);
    if (w->n == (int)(sizeof w->part / sizeof *w->part) || w->have + room > b->room || w->whom != whose || w->age != disk.age) return 0;
    if (is_over(room)) in_turn(room);
    if (!disk_get(whose, room, (char *)b + w->have, &place, need, &zeros)) {
        if (!promised) in_turn(room);
        place = IN_MEMORY;
        w->held += room;
        charge((uint32_t)(uintptr_t)b->at, (int64_t)room);
        promise_kept();
        in_use((int64_t)room);
    }
    pthread_mutex_lock(&disk.mu);            // no child is to see half of it
    w->part[w->n].place = place;
    w->part[w->n++].room = room;
    w->have += room;
    pthread_mutex_unlock(&disk.mu);
    return 1;
}
// Before its addresses are given back: they may be somebody else's right after that.
static void unlisted(Whole *w) {
    pthread_mutex_lock(&disk.mu);
    if (w->next) w->next->at = w->at;
    *w->at = w->next;
    pthread_mutex_unlock(&disk.mu);
}
static void parts_back(Whole *w) {
    if (w->age == disk.age) for (int i = 0; i < w->n; i++) if (w->part[i].place != IN_MEMORY) disk_back(w->whom, w->part[i].place, w->part[i].room);
    sys.free(w);
}

static void take_out(Big *b) {
    if (b->next) b->next->at = b->at;
    *b->at = b->next;
    if (b->newer) b->newer->older = b->older; else heap.newest = b->older;
    if (b->older) b->older->newer = b->newer; else heap.oldest = b->newer;
    heap.waiting -= b->most;
}
// Those that waited longest, until no more than `most` bytes wait. They are linked by `next`.
static Big *surplus(size_t most) {
    Big *out = NULL;
    while (heap.waiting > most && heap.oldest) { Big *b = heap.oldest; take_out(b); b->next = out; out = b; }
    return out;
}
static void unmap_all(Big *b) { while (b) { Big *n = b->next; munmap(b, b->room); b = n; } }

// A block on disk, with addresses for `spare` bytes, or NULL when there is no room for `n`.
static Big *away_new(size_t n, size_t room, size_t spare, int need, int *zeros) {
    size_t more = room;
    if (spare > n) size_for(spare + HEAD, &more);
    Big *b = mmap(NULL, more, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if ((void *)b == MAP_FAILED && more > room) b = mmap(NULL, more = room, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if ((void *)b == MAP_FAILED) return NULL;
    Big to = {.room = more};
    Whole *w = whole_new(0);
    uint64_t place;
    if (!w || !disk_get(whose, room, b, &place, need, zeros)) { if (w) sys.free(w); munmap(b, more); return NULL; }
    w->part[0].place = place;
    w->part[0].room = room;
    w->n = 1;
    w->have = room;
    to.most = room;
    to.next = (Big *)(uintptr_t)n;
    to.at = (Big **)(uintptr_t)whose;        // its next part may be in memory
    to.newer = (Big *)w;
    *b = to;
    b->mark = mark(b);
    listed(b, w);
    return b;
}
// Takes out a block that waits and has room for `n` bytes, which are of size `k`. The caller holds the lock.
static Big *fitting(int k, size_t n) {
    Big *b = heap.of[k];
    if (!b && k + 1 < SIZES) b = heap.of[k + 1];
    if (b && b->room < n + HEAD) b = NULL;   // the last size has no upper end
    if (b) take_out(b);
    return b;
}
// Gives back what only waits, the oldest first, until `n` bytes more need not lie on disk, and says whether there was any.
static int make_room(size_t n) {
    int any = empty_out();
    // What another thread is giving back is gone in some milliseconds, which is less than a file takes.
    for (int i = 0; i < 1000 && __atomic_load_n(&heap.leaving, __ATOMIC_RELAXED) && full(n); i++) {
        nanosleep(&(struct timespec){0, 100000}, NULL);
        any = 1;
    }
    while (full(n)) {
        lock_soon(&heap.mu);
        Big *x = heap.waiting ? surplus(heap.waiting - 1) : NULL;
        pthread_mutex_unlock(&heap.mu);
        if (!x) break;
        unmap_all(x);
        any = 1;
    }
    return any;
}
// With `touched`, that gets how much of the block others may have used, and `monodons_heap_close` says later how much this one did.
static void *big_get(size_t n, size_t spare, int *fresh, size_t *touched) {
    size_t room, more;
    if (n > SIZE_MAX / 4) { errno = ENOMEM; return NULL; }
    int k = size_for(n + HEAD, &room);
    if (is_over(n)) in_turn(n);
    int need = full(n);
    Big *b = NULL;
    if (need) {
        // One that waits is in memory already. Without one the others make room, for a block on disk is far dearer than fresh pages.
        lock_soon(&heap.mu);
        b = fitting(k, n);
        pthread_mutex_unlock(&heap.mu);
        need = full(n);
        if (need && make_room(n)) need = full(n);
        if (need && b) { munmap(b, b->room); b = NULL; need = full(n); }
    }
    int zeros;
    Big *d = need ? away_new(n, room, spare, need, &zeros) : NULL;
    if (d) {
        b = d;
        if (fresh) *fresh = zeros;
        if (touched) *touched = b->most;
        return (char *)b + HEAD;
    }
    if (need && !promised) in_turn(n);
    lock_soon(&heap.mu);
    if (!b) b = fitting(k, n);
    heap.used += n;
    if (heap.used > heap.high) heap.high = heap.used;
    Big *x = b ? NULL : surplus(may_wait());
    pthread_mutex_unlock(&heap.mu);
    unmap_all(x);
    if (fresh) *fresh = !b;
    if (!b) {
        void *p = MAP_FAILED;
        if (spare > n) {
            size_for(spare + HEAD, &more);
            p = mmap(NULL, more, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
        }
        if (p != MAP_FAILED) room = more; else p = mmap(NULL, room, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED) {
            promise_kept();
            lock_soon(&heap.mu); heap.used -= n; x = surplus(0); pthread_mutex_unlock(&heap.mu);
            if (x) { unmap_all(x); return big_get(n, 0, fresh, touched); }
            errno = ENOMEM;
            return NULL;
        }
#ifdef __linux__
        // One call for all pages costs half of what a fault for each does. Kernels before 5.14 refuse, and then they come one by one.
        // Not when memory is short: a query has to have time to hear that it is over.
        if (!touched && !spare && !need) madvise(p, n + HEAD, 23);
#endif
        b = p;
        b->room = room;
        b->most = 0;
        b->lent = 0;
    }
    b->next = (Big *)(uintptr_t)n;           // the bytes asked for, while it is in use
    b->at = (Big **)(uintptr_t)whose;
    b->newer = NULL;
    charge(whose, (int64_t)n);
    promise_kept();
    if (touched) *touched = b->most;
    if (b->most < n + HEAD) b->most = n + HEAD;
    b->mark = mark(b);
    return (char *)b + HEAD;
}
static void *big_new(size_t n, size_t spare, int *fresh) { return big_get(n, spare, fresh, NULL); }
// A large block for at most `n` bytes, of which it is not known yet how many it will be, and what was used of it in the end.
void *monodons_heap_open(size_t n, size_t *touched) { return big_get(n, 0, NULL, touched); }
void monodons_heap_close(void *p, size_t n, size_t touched) {
    Big *b = big(p);
    if (!b) return;
    size_t was = (size_t)(uintptr_t)b->next;
    b->next = (Big *)(uintptr_t)n;
    b->most = touched > n + HEAD ? touched : n + HEAD;
    if (b->newer) return;
    charge((uint32_t)(uintptr_t)b->at, (int64_t)n - (int64_t)was);
    in_use((int64_t)n - (int64_t)was);
}
// How many bytes of a block in use are in memory.
static size_t in_memory(const Big *b) { return b->newer ? whole(b)->held : (size_t)(uintptr_t)b->next; }
// Whether a large block may stay as it is for somebody else, who frees it too: only the last of the two calls to `free` counts.
// Not when much of it is empty. Nobody writes to it any more.
int monodons_heap_lend(const void *p, size_t need) {
    Big *b = big((void *)(uintptr_t)p);
    if (!b || need < (size_t)(uintptr_t)b->next / 4 * 3) return 0;
    __atomic_fetch_add(&b->lent, 1, __ATOMIC_RELAXED);
    return 1;
}
static void big_free(Big *b) {
    if (b->newer && whole(b)->age != disk.age) return;
    if (__atomic_load_n(&b->lent, __ATOMIC_ACQUIRE) && __atomic_fetch_sub(&b->lent, 1, __ATOMIC_ACQ_REL)) return;
    b->lent = 0;                 // both may have come at once
    size_t n = in_memory(b), room;
    if (b->newer) {
        Whole *w = whole(b);
        charge((uint32_t)(uintptr_t)b->at, -(int64_t)n);
        in_use(-(int64_t)n);
        unlisted(w);
        munmap(b, b->room);
        parts_back(w);
        return;
    }
    charge((uint32_t)(uintptr_t)b->at, -(int64_t)n);
    b->mark = 0;
    size_for(b->most, &room);
    // Nobody who asks for as much as is used of it would find it otherwise.
    if (room < b->room / 4 && b->most <= (32 << 20) && !munmap((char *)b + room, b->room - room)) b->room = room;
    int k = size_for(b->room, &room);
    lock_soon(&heap.mu);
    heap.used -= n;
    // Less is in use now, so fewer of the others may wait, also when this one does not.
    if (b->most > may_wait() / 2) { Big *x = surplus(may_wait()); pthread_mutex_unlock(&heap.mu); munmap(b, b->room); unmap_all(x); return; }
    b->at = &heap.of[k];
    b->next = heap.of[k];
    if (b->next) b->next->at = &b->next;
    heap.of[k] = b;
    b->newer = NULL;
    b->older = heap.newest;
    if (heap.newest) heap.newest->newer = b; else heap.oldest = b;
    heap.newest = b;
    heap.waiting += b->most;
    Big *x = surplus(may_wait());
    pthread_mutex_unlock(&heap.mu);
    unmap_all(x);
}

// ---- blocks of middle size
enum { UNIT = 1024, UNITS = 1024, ORDERS = 10, TEAMS = 4 };
#define PIECE ((size_t)UNIT * UNITS)
#define RANGE ((size_t)64 << 30)         // addresses only: what is not used costs nothing
#ifndef MIDDLE_FROM
#define MIDDLE_FROM 1024
#endif
#define MIDDLE ((size_t)MIDDLE_FROM)
// A piece starts with this. Free units are in blocks of 1, 2, 4 … units, each at a multiple of its size.
typedef struct Piece {
    struct Piece *next, **at;                // among those of its team whose largest free block is as large
    uint32_t team, used, some;               // units in use; bit `o`: there is a free block of 2^o units
    int32_t gap;                             // the largest free block is of 2^(gap - 1) units, 0: there is none
    uint16_t count[ORDERS], len[UNITS];      // free blocks of each size; the units of the block that starts at each unit
    uint16_t who[UNITS];                     // and its account
    uint64_t away, whom;                     // where on disk it is, plus 1, or 0; as `older` of a large block there
    uint64_t open[ORDERS][UNITS / 64];       // which blocks are free
} Piece;
// Blood's runtime does not give back every block up to this size: each thread keeps some of them for the next that asks (`buf_cache_depth`),
// which may be something that stays as long as its connection. On disk each would hold a whole piece until then, and with it the file and all the room that ever had.
// So they go there only when memory is full and the query would end for want of it.
#define KEPT ((size_t)4104)
enum { OWN_UNITS = (sizeof(Piece) + UNIT - 1) / UNIT };
static struct {
    char *base;                              // set once, NULL before; at a multiple of PIECE
    int none;                                // there is no such range
    pthread_mutex_t mu;
    uint32_t made, spare;                    // pieces taken from the range so far, and how many of them are out of use
    uint16_t out[RANGE / PIECE];
} mid = {.mu = PTHREAD_MUTEX_INITIALIZER};
// The last team is that of the pieces on disk. `open` is how many units are free in a team's pieces.
static struct Team { _Alignas(128) pthread_mutex_t mu; Piece *by[ORDERS + 1]; int empty; int64_t open; } teams[TEAMS + 1] = {
    {.mu = PTHREAD_MUTEX_INITIALIZER}, {.mu = PTHREAD_MUTEX_INITIALIZER}, {.mu = PTHREAD_MUTEX_INITIALIZER}, {.mu = PTHREAD_MUTEX_INITIALIZER}, {.mu = PTHREAD_MUTEX_INITIALIZER}};

static int64_t unused(void) {
    int64_t n = 0;
    for (int i = 0; i < TEAMS; i++) n += __atomic_load_n(&teams[i].open, __ATOMIC_RELAXED);
    return n * UNIT + (int64_t)__atomic_load_n(&heap.waiting, __ATOMIC_RELAXED) + (int64_t)__atomic_load_n(&heap.leaving, __ATOMIC_RELAXED);
}
static inline Piece *piece_of(void *p) {
    char *b = __atomic_load_n(&mid.base, __ATOMIC_RELAXED);
    return b && (uintptr_t)p - (uintptr_t)b < RANGE ? (Piece *)((uintptr_t)p & ~(uintptr_t)(PIECE - 1)) : NULL;
}
static inline size_t mid_size(Piece *c, void *p) { return (size_t)c->len[((uintptr_t)p & (PIECE - 1)) / UNIT] * UNIT; }
static void open_up(Piece *c, uint32_t u, uint32_t n) {
    while (n) {
        int o = u ? __builtin_ctz(u) : ORDERS - 1, m = 31 - __builtin_clz(n);
        if (o > m) o = m;
        uint32_t at = u;
        u += 1u << o;
        n -= 1u << o;
        for (; o < ORDERS - 1; o++) {        // becomes one with its other half, if that is free
            uint32_t b = (at >> o) ^ 1;
            if (!(c->open[o][b / 64] >> (b % 64) & 1)) break;
            c->open[o][b / 64] &= ~(1ull << (b % 64));
            if (!--c->count[o]) c->some &= ~(1u << o);
            at &= ~(1u << o);
        }
        c->open[o][(at >> o) / 64] |= 1ull << ((at >> o) % 64);
        c->count[o]++;
        c->some |= 1u << o;
    }
}
static void put_in(struct Team *t, Piece *c) {
    int g = c->some ? 32 - __builtin_clz(c->some) : 0;
    if (c->at) {
        if (g == c->gap) return;
        if (c->next) c->next->at = c->at;
        *c->at = c->next;
    }
    c->gap = g;
    c->at = &t->by[g];
    c->next = t->by[g];
    if (c->next) c->next->at = &c->next;
    t->by[g] = c;
}
static void piece_out(Piece *c) { lock_soon(&mid.mu); mid.out[mid.spare++] = (uint16_t)(((char *)c - mid.base) / PIECE); pthread_mutex_unlock(&mid.mu); }
static Piece *piece_new(uint32_t team, int need) {
    lock_soon(&mid.mu);
    if (!mid.base && !mid.none) {
        char *p = mmap(NULL, RANGE + PIECE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
        if (p == MAP_FAILED) mid.none = 1;
        else __atomic_store_n(&mid.base, (char *)(((uintptr_t)p + PIECE - 1) & ~(uintptr_t)(PIECE - 1)), __ATOMIC_RELEASE);
    }
    Piece *c = NULL;
    if (!mid.none && (mid.spare || mid.made < RANGE / PIECE)) c = (Piece *)(mid.base + PIECE * (mid.spare ? mid.out[--mid.spare] : mid.made++));
    pthread_mutex_unlock(&mid.mu);
    if (!c) return NULL;
    if (team == TEAMS) {
        uint64_t at;
        int zeros;
        if (!disk_get(whose, PIECE, c, &at, need, &zeros)) { promise_kept(); piece_out(c); return NULL; }
        if (!zeros) memset(c, 0, sizeof(Piece));
        c->away = at + 1;
        c->whom = (uint64_t)disk.age << 32 | whose;
    } else {
        lock_soon(&heap.mu);
        heap.used += PIECE;
        if (heap.used > heap.high) heap.high = heap.used;
        pthread_mutex_unlock(&heap.mu);
    }
    c->team = team;
    open_up(c, OWN_UNITS, UNITS - OWN_UNITS);
    return c;
}
// Gives the memory back, but keeps the addresses. It is all zeros the next time.
static void piece_drop(Piece *c) {
    uint64_t at = c->away, whom = c->whom;
#ifdef __APPLE__
    int ok = mmap(c, PIECE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED | MAP_NORESERVE, -1, 0) != MAP_FAILED;
#else
    int ok = at ? mmap(c, PIECE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED | MAP_NORESERVE, -1, 0) != MAP_FAILED : !madvise(c, PIECE, MADV_DONTNEED);
#endif
    if (at && !ok) return;                   // the addresses still are the file's, so neither is used again
    if (!ok) memset(c, 0, sizeof(Piece));
    if (at) disk_back((uint32_t)whom, at - 1, PIECE); else { lock_soon(&heap.mu); heap.used -= PIECE; pthread_mutex_unlock(&heap.mu); }
    piece_out(c);
}
static void *mid_new(size_t n) {
    uint32_t units = (uint32_t)((n + UNIT - 1) / UNIT), k = units > 1 ? 32 - (uint32_t)__builtin_clz(units - 1) : 0;
    uint32_t me = (uint32_t)(((uint64_t)(uintptr_t)pthread_self() * 0x9E3779B97F4A7C15u) >> 40) % TEAMS;
    if (is_over(n)) in_turn(n);
    int away = full(n);
    if (away && make_room(n)) away = full(n);
    if (n <= KEPT && away < 2) away = 0;
again:
    if (away) { me = TEAMS; lock_soon(&teams[me].mu); }
    else for (int i = 0; pthread_mutex_trylock(&teams[me].mu); i++) {
        if (i == TEAMS) { lock_soon(&teams[me].mu); break; }
        me = (me + 1) % TEAMS;
    }
    struct Team *t = &teams[me];
    Piece *c = NULL;
    // The fullest that has room, so that others may become empty.
    if (!away) for (uint32_t g = k + 1; g <= ORDERS && !c; g++) c = t->by[g];
    else {                                   // one of its own, whose file is where it wants it
        uint64_t mine = (uint64_t)disk.age << 32 | whose;
        int looks = 0;
        for (uint32_t g = k + 1; g <= ORDERS && !c; g++) for (c = t->by[g]; c && c->whom != mine; c = ++looks < 64 ? c->next : NULL) {}
    }
    if (!c) {
        c = piece_new(me, away);
        if (c) t->open += UNITS - OWN_UNITS;
        if (!c) { pthread_mutex_unlock(&t->mu); if (away) { in_turn(n); away = 0; me = 0; goto again; } SYS(); return sys.malloc(n); }
    } else if (!c->used) t->empty--;
    int o = __builtin_ctz(c->some >> k) + (int)k;
    uint32_t w = 0;
    while (!c->open[o][w]) w++;
    uint32_t u = (w * 64 + (uint32_t)__builtin_ctzll(c->open[o][w])) << o;
    c->open[o][w] &= c->open[o][w] - 1;
    if (!--c->count[o]) c->some &= ~(1u << o);
    if (units < 1u << o) open_up(c, u + units, (1u << o) - units);
    c->len[u] = (uint16_t)units;
    c->who[u] = away ? 0 : (uint16_t)whose;
    c->used += units;
    t->open -= units;
    put_in(t, c);
    pthread_mutex_unlock(&t->mu);
    if (!away) charge(whose, (int64_t)units * UNIT);
    return (char *)c + (size_t)u * UNIT;
}
// Empty pieces a team keeps while memory is not short. Rows that go to the temporary file leave as many as the next ones take, and
// fresh pages are dear.
#ifndef EMPTY_KEPT
#define EMPTY_KEPT 16
#endif
// Gives back all but one of each team, and says whether there were any.
static int empty_out(void) {
    int any = 0;
    for (int i = 0; i < TEAMS; i++) {
        struct Team *t = &teams[i];
        Piece *out = NULL;
        lock_soon(&t->mu);
        for (Piece *c = t->by[ORDERS], *n; c && t->empty > 1; c = n) {
            n = c->next;
            if (c->used) continue;
            t->empty--;
            t->open -= UNITS - OWN_UNITS;
            if (c->next) c->next->at = c->at;
            *c->at = c->next;
            c->next = out;
            out = c;
        }
        pthread_mutex_unlock(&t->mu);
        while (out) { Piece *n = out->next; piece_drop(out); out = n; any = 1; }
    }
    return any;
}
static void mid_free(Piece *c, void *p) {
    if (c->away && c->whom >> 32 != disk.age) return;
    struct Team *t = &teams[c->team];
    uint32_t u = (uint32_t)(((uintptr_t)p & (PIECE - 1)) / UNIT);
    charge(c->who[u], -(int64_t)c->len[u] * UNIT);
    lock_soon(&t->mu);
    c->used -= c->len[u];
    t->open += c->len[u];
    open_up(c, u, c->len[u]);
    int drop = !c->used && (c->away || t->empty >= (nearly_full(0) ? 1 : EMPTY_KEPT));
    if (drop) {
        t->open -= UNITS - OWN_UNITS;
        if (c->next) c->next->at = c->at;
        *c->at = c->next;
    } else {
        if (!c->used) t->empty++;
        put_in(t, c);
    }
    pthread_mutex_unlock(&t->mu);
    if (drop) piece_drop(c);
}

OWN void *malloc(size_t n) {
    if (n >= MIDDLE) return n >= LEAST && n >= large(n) ? big_new(n, 0, NULL) : mid_new(n);
    SYS();
    return sys.malloc(n);
}
OWN void free(void *p) {
    Piece *c = piece_of(p);
    if (c) { mid_free(c, p); return; }
    Big *b = big(p);
    if (b) { big_free(b); return; }
    SYS();
    sys.free(p);
}
OWN void *calloc(size_t a, size_t b) {
    size_t n;
    int fresh;
    if (__builtin_mul_overflow(a, b, &n)) { errno = ENOMEM; return NULL; }
    if (n < MIDDLE) { SYS(); return sys.calloc(a, b); }
    void *p = n < LEAST || n < large(n) ? (fresh = 0, mid_new(n)) : big_new(n, 0, &fresh);
    if (p && !fresh) memset(p, 0, n);
    return p;
}
OWN int posix_memalign(void **p, size_t align, size_t n) {
    if (n >= MIDDLE && align <= HEAD) return (*p = malloc(n)) ? 0 : ENOMEM;
    SYS();
    return sys.align(p, align, n);
}
// What grew once is likely to grow again, and room that is never touched costs nothing. Large blocks get so much of it that they are not
// copied again, for which they would need their memory twice.
static size_t room_to_grow(size_t was, size_t n) { return n <= was ? 0 : n < (1 << 20) ? n * 2 : n < (128 << 20) ? n * 64 : n < SIZE_MAX / 64 ? n * 8 : 0; }
OWN void *realloc(void *p, size_t n) {
    Piece *c = piece_of(p);
    if (c) {
        size_t had = mid_size(c, p);
        if (n <= had && n >= MIDDLE && n >= had / 2 && (n > KEPT || !c->away)) return p;
        void *q = malloc(n ? n : 1);
        if (q) { memcpy(q, p, had < n ? had : n); mid_free(c, p); }
        return q;
    }
    Big *b = p ? big(p) : NULL;
    if (!b) {
        SYS();
        if (n < MIDDLE) return sys.realloc(p, n);
        void *q = malloc(n);
        if (p && q) { size_t had = usable(p); memcpy(q, p, had < n ? had : n); sys.free(p); }
        return q;
    }
    size_t was = (size_t)(uintptr_t)b->next;
    if (n > was && is_over(n - was)) in_turn(n - was);
    if (n + HEAD <= b->room && n >= LEAST && n >= was / 2 && !__atomic_load_n(&b->lent, __ATOMIC_ACQUIRE)) {
        Whole *w = whole(b);
        int need = n >= was + (1 << 20) ? full(n - was) : 0;
        if (!w && need && (w = whole_new((was + HEAD + PAGE - 1) & ~(PAGE - 1)))) {
            // What it has stays in memory, and the rest of its last page is all it gets there.
            int64_t rest = (int64_t)w->held - (int64_t)was;
            if (extend(b, w, n + HEAD - w->have, need)) {
                b->newer = (Big *)w;
                listed(b, w);
                charge((uint32_t)(uintptr_t)b->at, rest);
                in_use(rest);
            } else { sys.free(w); w = NULL; }
        }
        if (w && (n + HEAD <= w->have || extend(b, w, n + HEAD - w->have, need ? need : 1))) {
            b->next = (Big *)(uintptr_t)n;
            if (b->most < w->have) b->most = w->have;
            return p;
        }
        if (!w) {
            b->next = (Big *)(uintptr_t)n;
            if (b->most < n + HEAD) b->most = n + HEAD;
            charge((uint32_t)(uintptr_t)b->at, (int64_t)n - (int64_t)was);
            in_use((int64_t)n - (int64_t)was);
            return p;
        }
    }
    void *q = n >= LEAST ? big_new(n, room_to_grow(was, n), NULL) : malloc(n ? n : 1);
    if (!q) return NULL;
    memcpy(q, p, was < n ? was : n);
    big_free(b);
    return q;
}

// Takes a block off its account: it goes to the caller, who asked for it and keeps it as long as he likes.
void monodons_heap_give(const void *q) {
    void *p = (void *)(uintptr_t)q;
    Piece *c = piece_of(p);
    if (c) {
        uint32_t u = (uint32_t)(((uintptr_t)p & (PIECE - 1)) / UNIT);
        charge(c->who[u], -(int64_t)c->len[u] * UNIT);
        c->who[u] = 0;
        return;
    }
    Big *b = p ? big(p) : NULL;
    if (!b) return;
    charge((uint32_t)(uintptr_t)b->at, -(int64_t)in_memory(b));
    b->at = NULL;
}

// The other files of an account take of the same room on disk.
uint32_t monodons_heap_whose(void) { return whose; }
// Whether the account this thread works for has memory for `n` more bytes without putting any on disk.
int monodons_heap_fits(uint64_t n) {
    int64_t soft = whose ? __atomic_load_n(&accounts[whose].soft, __ATOMIC_RELAXED) : 0;
    return soft && n < (uint64_t)soft && __atomic_load_n(&accounts[whose].used, __ATOMIC_RELAXED) + owed + (int64_t)n + unused() + others() < soft;
}
int64_t monodons_heap_filed(uint32_t a, int64_t n) { return __atomic_add_fetch(&accounts[a].filed, n, __ATOMIC_RELAXED) + __atomic_load_n(&accounts[a].away, __ATOMIC_RELAXED); }
// What an account has in memory and on disk, for tests.
void monodons_heap_now(uint32_t a, int64_t *to) { to[0] = __atomic_load_n(&accounts[a].used, __ATOMIC_RELAXED); to[1] = __atomic_load_n(&accounts[a].away, __ATOMIC_RELAXED); }
// What lies on disk, for tests: the bytes of all files, how many of them are in use and in how many parts, then how many of those are
// pieces and how many bytes of these somebody has. Once no query runs, nothing does.
void monodons_heap_away(uint64_t *to, size_t n) {
    if (n < 5) return;
    memset(to, 0, 5 * sizeof *to);
    lock_soon(&teams[TEAMS].mu);
    for (int i = 0; i <= ORDERS; i++) for (Piece *c = teams[TEAMS].by[i]; c; c = c->next) { to[3]++; to[4] += (uint64_t)c->used * UNIT; }
    pthread_mutex_unlock(&teams[TEAMS].mu);
    pthread_mutex_lock(&disk.mu);
    for (int i = 0; i < FILES; i++) { to[0] += disk.of[i].size; to[1] += disk.of[i].live; to[2] += disk.of[i].parts; }
    pthread_mutex_unlock(&disk.mu);
}
// Giving back some hundred megabytes takes longer than many a query, so another thread does it. They count as long as they are there.
#define LEAVES 33554432
static void *leave(void *list) {
    for (Big *b = list, *n; b; b = n) {
        size_t most = b->most;
        n = b->next;
        munmap(b, b->room);
        __atomic_fetch_sub(&heap.leaving, most, __ATOMIC_RELAXED);
    }
    return NULL;
}
// Called when a query is over. After a large one the system's allocator gives back what it kept too.
void monodons_heap_ease(void) {
    empty_out();
    lock_soon(&heap.mu);
    int much = heap.high > (64 << 20) && heap.used < heap.high / 4;
    heap.high = heap.used;
    size_t were = heap.waiting;
    Big *x = surplus(may_wait());
    size_t go = were - heap.waiting;
    if (go >= LEAVES) __atomic_fetch_add(&heap.leaving, go, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&heap.mu);
    pthread_t th;
    if (go < LEAVES) unmap_all(x); else if (pthread_create(&th, NULL, leave, x)) leave(x); else pthread_detach(th);
#ifdef __GLIBC__
    if (much) malloc_trim(0);
#else
    (void)much;
#endif
}

// In the order in which a thread that has one of them asks for the next.
static void locked(void) {
    pthread_mutex_lock(&telling);
    pthread_mutex_lock(&accounts_mu);
    for (int i = 0; i <= TEAMS; i++) pthread_mutex_lock(&teams[i].mu);
    pthread_mutex_lock(&disk.mu);
    pthread_mutex_lock(&mid.mu);
    pthread_mutex_lock(&heap.mu);
    pthread_mutex_lock(&watcher.mu);
}
static void unlocked(void) {
    pthread_mutex_unlock(&watcher.mu);
    pthread_mutex_unlock(&heap.mu);
    pthread_mutex_unlock(&mid.mu);
    pthread_mutex_unlock(&disk.mu);
    for (int i = 0; i <= TEAMS; i++) pthread_mutex_unlock(&teams[i].mu);
    pthread_mutex_unlock(&accounts_mu);
    pthread_mutex_unlock(&telling);
}
// Puts a part of the file where it is already, but what is written to it from now on stays in this process.
static void own(void *p, uint64_t place, size_t room) {
    int fd = disk.of[place >> FILE_BIT].fd;
    off_t at = (off_t)(place & (((uint64_t)1 << FILE_BIT) - 1));
    if (mmap(p, room, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED | MAP_NORESERVE, fd, at) == MAP_FAILED) mprotect(p, room, PROT_READ);
}
// The file is the parent's. Its blocks can be read here as long as the parent keeps them, but not freed, and nothing written to them may
// reach the parent: letting go of a value already writes to it.
static void in_child(void) {
    for (Whole *w = wholes; w; w = w->next) {
        if (w->age != disk.age) continue;
        size_t end = w->have;                // the parts lie one after the other, behind what was in memory at first
        for (int i = w->n; i--; end -= w->part[i].room) if (w->part[i].place != IN_MEMORY) own((char *)w->of + end - w->part[i].room, w->part[i].place, w->part[i].room);
    }
    for (uint32_t i = 0; i < mid.made; i++) {
        Piece *c = (Piece *)(mid.base + PIECE * i);
        if (c->away && c->whom >> 32 == disk.age) own(c, c->away - 1, PIECE);
    }
    disk.age++;
    for (int i = 0; i < FILES; i++) if (disk.of[i].dir) { disk.of[i].live = disk.of[i].parts = 0; close(empty(&disk.of[i])); }
    for (int i = 0; i <= ORDERS; i++) teams[TEAMS].by[i] = NULL;
    for (uint32_t i = 0; i <= in_all; i++) {
        accounts[i].away = accounts[i].turn = 0;
        accounts[i].tickets = accounts[i].serving = 0;
    }
    has_turn = 0;
    look_in = 0;
    memset(crew, 0, sizeof crew);
    heap.leaving = 0;                    // the thread that gave them back is the parent's
    pthread_cond_t none = PTHREAD_COND_INITIALIZER;
    watcher.cv = none;                       // the parent's thread may wait for it
    unlocked();
}
__attribute__((constructor)) static void at_fork(void) { pthread_atfork(locked, unlocked, in_child); }
#endif
