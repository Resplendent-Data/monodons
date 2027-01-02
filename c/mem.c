// Where tables live: blocks of bytes in memory, or in a database file that is mapped for reading. Blocks are written
// once and then read by any number of queries at a time.

// Blocks of a temporary store stay in memory while there is plenty of it. The place of such a block is its address with this bit.
#define HERE (1ull << 60)
#ifdef __wasm__
#include "wasm_shim.h"

typedef struct { uint64_t at, len; uint8_t *p; } Block;
typedef struct Mem {
    Block *blocks;
    size_t n, cap;
    uint64_t size;
    int refs, fd, bad;
    int *stop;
    char *dir;
    uint64_t *seen;
    size_t nseen, room;
    int sure, named;
} Mem;

static Mem *mem(uint64_t id) { return (Mem *)(uintptr_t)id; }
int *monodons_web_stop_at(uint64_t ses);
static void write_at(Mem *m, uint64_t at, const void *from, uint64_t n) { (void)m; (void)at; (void)from; (void)n; }
enum { STOPPED = 9999 };
static int stopped(Mem *m) {
    if (!m->stop || !*m->stop) return 0;
    m->bad = STOPPED;
    return 1;
}
uint64_t monodons_mem_new(void) {
    Mem *m = calloc(1, sizeof *m);
    m->refs = 1;
    m->fd = -1;
    return (uint64_t)(uintptr_t)m;
}
uint64_t monodons_mem_open(const uint8_t *path, size_t n, uint32_t how, uint8_t *err, size_t cap) {
    (void)path; (void)n; (void)how;
    const char *why = "Database files are not supported in browser WebAssembly";
    size_t k = strlen(why);
    if (k > cap) k = cap;
    if (k) memcpy(err, why, k);
    return 0;
}
void monodons_mem_keep(uint64_t id) { mem(id)->refs++; }
void monodons_mem_drop(uint64_t id) {
    Mem *m = mem(id);
    if (--m->refs > 0) return;
    for (size_t i = 0; i < m->n; i++) free(m->blocks[i].p);
    free(m->seen);
    free(m->blocks);
    free(m);
}
uint64_t monodons_mem_temp(const uint8_t *dir, size_t n, uint64_t most, uint64_t db, uint64_t work) {
    (void)work;
    (void)dir; (void)n; (void)most; (void)db;
    return monodons_mem_new();
}
void monodons_mem_heed(uint64_t id, uint64_t ses) { mem(id)->stop = monodons_web_stop_at(ses); }
uint64_t monodons_mem_share(uint64_t id, uint64_t held) { (void)id; (void)held; return 0; }
uint64_t monodons_mem_size(uint64_t id) { return mem(id)->size; }
uint64_t monodons_mem_all(uint64_t id) { return mem(id)->size; }
uint64_t monodons_mem_cost(uint64_t id) { Mem *m = mem(id); return m->size + m->n * 64; }
int32_t monodons_mem_on_disk(uint64_t id) { (void)id; return 0; }
void monodons_mem_used(uint64_t id, uint64_t slot, const uint64_t *at, size_t n, const uint64_t *len, size_t nlen) {
    (void)id; (void)slot; (void)at; (void)n; (void)len; (void)nlen;
}
void monodons_mem_reuse(uint64_t id, uint64_t refs, uint32_t all) { (void)id; (void)refs; (void)all; }
uint64_t monodons_mem_block(uint64_t id, uint64_t len) {
    Mem *m = mem(id);
    uint8_t *p = calloc(len ? (size_t)len : 1, 1);
    if (!p) return UINT64_MAX;
    if (m->n == m->cap) {
        size_t cap = m->cap ? m->cap * 2 : 16;
        Block *b = realloc(m->blocks, cap * sizeof *b);
        if (!b) { free(p); return UINT64_MAX; }
        m->blocks = b;
        m->cap = cap;
    }
    uint64_t at = m->size;
    m->blocks[m->n++] = (Block){at, len, p};
    m->size = at + len;
    return at;
}
void monodons_mem_put_begin(uint64_t id, uint64_t at) { (void)id; (void)at; }
void monodons_mem_put_end(uint64_t id) { (void)id; }
int32_t monodons_mem_flush(uint64_t id) { (void)id; return 0; }
int32_t monodons_mem_sync(uint64_t id) { (void)id; return 0; }
int32_t monodons_mem_spill(uint64_t id, const uint8_t *dir, size_t n) { (void)id; (void)dir; (void)n; return 0; }
int32_t monodons_mem_error(uint64_t id) { Mem *m = mem(id); return stopped(m) ? STOPPED : m->bad; }
void monodons_mem_reason(int32_t code, uint8_t *err, size_t cap) {
    const char *why = code == STOPPED ? "Interrupted" : "In-memory storage error";
    size_t k = strlen(why);
    memset(err, 0, cap);
    memcpy(err, why, k < cap ? k : cap);
}
static uint8_t *find(uint64_t id, uint64_t at, uint64_t len) {
    Mem *m = mem(id);
    if (!m->n) return NULL;
    size_t lo = 0, hi = m->n;
    while (hi - lo > 1) { size_t k = (lo + hi) / 2; if (m->blocks[k].at <= at) lo = k; else hi = k; }
    Block *b = &m->blocks[lo];
    if (at >= b->at && at - b->at + len <= b->len) return b->p + (at - b->at);
    return NULL;
}
#define LENGTH 14
#define SEAL 15
static uint64_t word(const uint8_t *p, size_t i) { uint64_t x; memcpy(&x, p + i * 8, 8); return x; }
static uint64_t sum_of(const uint8_t *p, size_t words) {
    uint64_t h[4] = {words, 1, 2, 3};
    const uint64_t k = 0x9E3779B97F4A7C15u;
    for (size_t i = 0; i < words; i++) {
        uint64_t x = (h[i & 3] ^ (i == SEAL ? 0 : word(p, i))) * k;
        h[i & 3] = x << 29 | x >> 35;
    }
    uint64_t r = 0;
    for (int j = 0; j < 4; j++) { r = (r ^ h[j]) * k; r ^= r >> 32; }
    return r ? r : 1;
}
void monodons_mem_seal(uint64_t id, uint64_t at, uint64_t len) {
    uint8_t *p = find(id, at, len);
    if (!p) return;
    memcpy(p + LENGTH * 8, &len, 8);
    uint64_t sum = sum_of(p, (size_t)(len / 8));
    memcpy(p + SEAL * 8, &sum, 8);
}
uint64_t monodons_mem_len(uint64_t id, uint64_t at) {
    const uint8_t *p = find(id, at, 128);
    uint64_t n = p ? word(p, LENGTH) : 0;
    return n <= mem(id)->size && at <= mem(id)->size - n ? n : 0;
}
void monodons_mem_mark(uint64_t id, uint64_t at) { (void)id; (void)at; }
uint32_t monodons_mem_sure(uint64_t id, uint32_t now) { Mem *m = mem(id); if (now) m->sure = 1; return (uint32_t)m->sure; }
uint32_t monodons_mem_sound(uint64_t id, uint64_t at) { (void)id; (void)at; return 1; }
uint8_t *monodons_mem_find(uint64_t id, uint64_t at, uint64_t len) { return find(id, at, len); }
void monodons_mem_put(uint64_t id, uint64_t at, const uint8_t *p, size_t n) { uint8_t *q = find(id, at, n); if (q && n) memcpy(q, p, n); }
void monodons_mem_get_begin(uint64_t id, uint64_t at, uint64_t len) { (void)id; (void)at; (void)len; }
void monodons_mem_get_end(uint64_t id) { (void)id; }
void monodons_mem_get(uint64_t id, uint64_t at, uint8_t *p, size_t n) { uint8_t *q = find(id, at, n); if (q && n) memcpy(p, q, n); }
void monodons_mem_get_some(uint64_t id, uint64_t at, const uint32_t *off, size_t noff, const uint32_t *rows, size_t n, uint8_t *out, size_t cap) {
    if (!n || !cap) return;
    const uint8_t *q = find(id, at + off[0], off[noff - 1] - off[0]);
    size_t p = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t from = off[rows[i]], len = off[rows[i] + 1] - from;
        if (!len || p + len > cap) continue;
        if (q) memcpy(out + p, q + (from - off[0]), len); else monodons_mem_get(id, at + from, out + p, len);
        p += len;
    }
}
#else
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__AVX2__)
#include <immintrin.h>
#endif

typedef struct { uint64_t at, len; uint8_t *p; } Block;
typedef struct Map { struct Map *next; uint8_t *p; size_t len; } Map;
typedef struct { uint64_t at, len; } Span;
typedef struct Mem {
    pthread_mutex_t mu;
    Block *blocks;               // not yet in the file, if there is one
    size_t n, cap;
    uint64_t size, saved;        // bytes in all, and at the start of the file
    int refs, fd, bad;           // `bad` is the first error a write to the file met
    int *stop;                   // of a temporary store: whether its query was told to stop, or NULL
    Map *maps;                   // the newest first; older ones may still be read
    char *dir;                   // of a temporary store: where its file goes, made when something is first put there
    uint64_t most;               // the bytes a temporary store may take, with the blocks on disk of the account `pays`, or 0
    uint32_t pays;
    uint64_t work, here;         // of a temporary store: the memory that what it keeps in memory has to leave, and how much that is
    uint64_t db, held;           // whose query it is for, and what that has in memory
    struct Mem *other;           // the next temporary store there is
    void *lent;                  // the caller's own columns, which arrow.c reads, and how to let go of them
    void (*unlend)(void *);
    uint64_t *seen;              // where the columns are that were read from the file and found whole: a hash table
    size_t nseen, room;
    int sure;                    // whether each of its columns has a check
    int named;                   // whether this is a database file, whose columns are checked before they are believed
    int alone;                   // a database file this process has a lock on, so that nobody else reads it
    int eye;                     // the same file opened once more without the lock, which mappings are made of; -1 when `fd` does for that
    Span *used, *gaps;           // the parts of the file its last list of tables names, and those that may be written again
    size_t nused, ngaps, gap;    // `gap` is the one that is written next
    uint64_t live, left;         // the bytes of all of these
    uint64_t slot;               // which of two places at the start of the file names that list
} Mem;

// Every temporary store, so that queries on one database can share its memory limit.
static Mem *temps;
static pthread_mutex_t temps_mu = PTHREAD_MUTEX_INITIALIZER;

void monodons_heap_ease(void);
int monodons_heap_fits(uint64_t n);
uint32_t monodons_heap_whose(void);
int64_t monodons_heap_filed(uint32_t a, int64_t n);
static Mem *mem(uint64_t id) { return (Mem *)(uintptr_t)id; }

uint64_t monodons_mem_new(void) {
    Mem *m = calloc(1, sizeof *m);
    pthread_mutex_init(&m->mu, NULL);
    m->refs = 1;
    m->fd = m->eye = -1;
    return (uint64_t)(uintptr_t)m;
}
// Opens a file: how 0 reads it, 1 also writes it and creates it if needed. Returns 0 and the reason in `err` when it cannot.
uint64_t monodons_mem_open(const uint8_t *path, size_t n, uint32_t how, uint8_t *err, size_t cap) {
    char *name = malloc(n + 1);
    memcpy(name, path, n);
    name[n] = 0;
    int fd = open(name, how ? O_RDWR | O_CREAT | O_CLOEXEC : O_RDONLY | O_CLOEXEC, 0644);
    int bad = fd < 0 ? errno : 0;
    // One writer or any number of readers; a file system without locks goes without. The system may let go of a killed writer's lock
    // only some 30 ms after it is gone, so whoever finds it taken asks again for 100 ms.
    int locked = 0, taken = 0;
    for (struct timespec from = {0}, now; !bad;) {
        locked = !flock(fd, (how ? LOCK_EX : LOCK_SH) | LOCK_NB), taken = !locked && errno == EWOULDBLOCK;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (!from.tv_sec) from = now;
        if (!taken || (now.tv_sec - from.tv_sec) * 1000 + (now.tv_nsec - from.tv_nsec) / 1000000 >= 100) break;
        nanosleep(&(struct timespec){0, 5000000}, NULL);
    }
    // Its size counts from here on: whoever had the lock may have written more.
    struct stat st;
    if (!bad && !taken && fstat(fd, &st)) bad = errno;
    int eye = -1;
#ifdef __linux__
    // A mapping holds the open file it is made of, and with it the lock. Linux may keep the memory of a process that began threads and
    // was killed right after for 100 ms and more after it is gone (its table for futexes is made anew), so mappings get an open file of their own.
    struct stat same;
    if (!bad && locked) eye = open(name, O_RDONLY | O_CLOEXEC);
    if (eye >= 0 && (fstat(eye, &same) || same.st_ino != st.st_ino || same.st_dev != st.st_dev)) { close(eye); eye = -1; }
#endif
    free(name);
    if (bad || taken) {
        if (fd >= 0) close(fd);
        const char *why = taken ? "Conflicting lock is held" : strerror(bad);
        size_t k = strlen(why);
        memset(err, 0, cap);
        memcpy(err, why, k < cap ? k : cap);
        return 0;
    }
    uint64_t id = monodons_mem_new();
    mem(id)->fd = fd;
    mem(id)->eye = eye;
    mem(id)->alone = how && locked;
    mem(id)->named = 1;
    mem(id)->size = mem(id)->saved = (uint64_t)st.st_size;
    return id;
}
void monodons_mem_lend(uint64_t id, void *what, void (*unlend)(void *)) { mem(id)->lent = what; mem(id)->unlend = unlend; }
void *monodons_mem_lent(uint64_t id) { return mem(id)->lent; }
void monodons_mem_keep(uint64_t id) { __atomic_add_fetch(&mem(id)->refs, 1, __ATOMIC_RELAXED); }
// Closing a nameless file of some gigabytes takes longer than many a query, so another thread does it. Whoever finds the disk full
// meanwhile waits for it, see `write_now`.
static pthread_mutex_t shut_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t shut_cv = PTHREAD_COND_INITIALIZER;
static int shutting;
static pid_t shutter;                // a forked child has none of these threads
static void *shut(void *fd) {
    close((int)(intptr_t)fd);
    pthread_mutex_lock(&shut_mu);
    shutting--;
    pthread_cond_broadcast(&shut_cv);
    pthread_mutex_unlock(&shut_mu);
    return NULL;
}
void monodons_close_later(int fd, uint64_t size) {
    if (size < 33554432) { close(fd); return; }
    pthread_mutex_lock(&shut_mu);
    if (shutter != getpid()) { shutter = getpid(); shutting = 0; }
    shutting++;
    pthread_mutex_unlock(&shut_mu);
    pthread_t th;
    if (pthread_create(&th, NULL, shut, (void *)(intptr_t)fd)) shut((void *)(intptr_t)fd); else pthread_detach(th);
}
// Waits until these files are gone, and tells whether there were any.
static int all_shut(void) {
    pthread_mutex_lock(&shut_mu);
    int some = shutting > 0 && shutter == getpid();
    while (some && shutting) pthread_cond_wait(&shut_cv, &shut_mu);
    pthread_mutex_unlock(&shut_mu);
    return some;
}
void monodons_mem_drop(uint64_t id) {
    Mem *m = mem(id);
    if (__atomic_sub_fetch(&m->refs, 1, __ATOMIC_ACQ_REL)) return;
    for (size_t i = 0; i < m->n; i++) free(m->blocks[i].p);
    while (m->maps) { Map *x = m->maps; m->maps = x->next; munmap(x->p, x->len); free(x); }
    if (m->eye >= 0) close(m->eye);
    if (m->fd >= 0 && m->named) close(m->fd); else if (m->fd >= 0) monodons_close_later(m->fd, m->size);
    if (m->lent) m->unlend(m->lent);
    int query = m->dir != NULL;
    if (query && m->most) monodons_heap_filed(m->pays, -(int64_t)m->size);
    if (query) {
        pthread_mutex_lock(&temps_mu);
        Mem **p = &temps;
        while (*p != m) p = &(*p)->other;
        *p = m->other;
        pthread_mutex_unlock(&temps_mu);
    }
    free(m->dir);
    free(m->seen);
    free(m->used);
    free(m->gaps);
    free(m->blocks);
    pthread_mutex_destroy(&m->mu);
    free(m);
    if (query) monodons_heap_ease();
}
int monodons_temp_file(const char *dir);
// A store for what a query cannot keep in memory. Its file has no name, so nothing is left behind.
// `work` is the memory its query works with, which what this store keeps in memory leaves alone.
uint64_t monodons_mem_temp(const uint8_t *dir, size_t n, uint64_t most, uint64_t db, uint64_t work) {
    uint64_t id = monodons_mem_new();
    char *d = malloc(n + 1);
    memcpy(d, dir, n);
    d[n] = 0;
    mem(id)->dir = d;
    mem(id)->most = most;
    mem(id)->work = work;
    mem(id)->pays = monodons_heap_whose();
    mem(id)->db = db;
    pthread_mutex_lock(&temps_mu);
    mem(id)->other = temps;
    temps = mem(id);
    pthread_mutex_unlock(&temps_mu);
    return id;
}
int *monodons_web_stop_at(uint64_t ses);
// From here on this temporary store does no more work once the session's query is told to stop, which counts as an error with
// the file: on a busy disk what is left to do could take seconds.
void monodons_mem_heed(uint64_t id, uint64_t ses) { mem(id)->stop = monodons_web_stop_at(ses); }
enum { STOPPED = 9999, AT_ONCE = 1048576 };
static int stopped(Mem *m) {
    if (!m->stop || !__atomic_load_n(m->stop, __ATOMIC_RELAXED)) return 0;
    __atomic_store_n(&m->bad, STOPPED, __ATOMIC_RELAXED);
    return 1;
}
// The first thing that goes wrong is what is told, unless the query is stopped: what fails after that fails because of it.
static void went_bad(Mem *m, int why) { int none = 0; __atomic_compare_exchange_n(&m->bad, &none, why, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED); }
// Says what the query of a temporary store has in memory, and returns what the other queries on its database have.
uint64_t monodons_mem_share(uint64_t id, uint64_t held) {
    uint64_t n = 0;
    pthread_mutex_lock(&temps_mu);
    mem(id)->held = held;
    for (Mem *m = temps; m; m = m->other) if (m != mem(id) && m->db == mem(id)->db) n += m->held;
    pthread_mutex_unlock(&temps_mu);
    return n;
}
uint64_t monodons_mem_size(uint64_t id) { return __atomic_load_n(&mem(id)->size, __ATOMIC_RELAXED); }
// The same with what a temporary store has in memory: no column of it can be longer.
uint64_t monodons_mem_all(uint64_t id) { return monodons_mem_size(id) + __atomic_load_n(&mem(id)->here, __ATOMIC_RELAXED); }
// The bytes a store in memory takes with what each block costs besides.
uint64_t monodons_mem_cost(uint64_t id) {
    Mem *m = mem(id);
    pthread_mutex_lock(&m->mu);
    uint64_t r = m->size + m->n * 64;
    pthread_mutex_unlock(&m->mu);
    return r;
}
int32_t monodons_mem_on_disk(uint64_t id) { return mem(id)->fd >= 0; }

// What the last list of tables names of a file: the bytes `len` at each `at`. Everything else is of no use to anybody who
// opens the file, or who looks at its tables from now on.
// `slot` is where the file says which list that is.
void monodons_mem_used(uint64_t id, uint64_t slot, const uint64_t *at, size_t n, const uint64_t *len, size_t nlen) {
    Mem *m = mem(id);
    if (!m->alone || n != nlen) return;
    Span *s = malloc((n ? n : 1) * sizeof *s);
    uint64_t live = 0;
    for (size_t i = 0; s && i < n; i++) { s[i] = (Span){at[i], (len[i] + 7) & ~7ull}; live += s[i].len; }
    pthread_mutex_lock(&m->mu);
    free(m->used);
    m->used = s;
    m->nused = s ? n : 0;
    m->live = live;
    m->slot = slot;
    if (!n) m->ngaps = m->left = 0;
    pthread_mutex_unlock(&m->mu);
}
static void write_now(Mem *m, uint64_t at, const void *from, uint64_t n);
static int by_place(const void *a, const void *b) {
    uint64_t x = ((const Span *)a)->at, y = ((const Span *)b)->at;
    return x < y ? -1 : x > y;
}
// Lets what is no longer used be written again, and cuts it off where it is at the end. Nothing happens while anybody but
// the `refs` tables of the last list has the file: a query may still read what a newer list leaves out, or have written
// what no list names yet. With `all`, little is worth it too.
void monodons_mem_reuse(uint64_t id, uint64_t refs, uint32_t all) {
    Mem *m = mem(id);
    if (!m->alone || !m->nused || (uint64_t)__atomic_load_n(&m->refs, __ATOMIC_ACQUIRE) != refs) return;
    pthread_mutex_lock(&m->mu);
    uint64_t size = __atomic_load_n(&m->size, __ATOMIC_RELAXED), idle = size - m->live - m->left;
    if (m->live + m->left > size || idle < (all ? 1 : m->live / 8 > 262144 ? m->live / 8 : 262144)) { pthread_mutex_unlock(&m->mu); return; }
    Span *g = malloc((m->nused + 1) * sizeof *g);
    size_t n = 0;
    uint64_t at = 0, left = 0;
    if (g) {
        qsort(m->used, m->nused, sizeof *m->used, by_place);
        for (size_t i = 0; i < m->nused; i++) {
            Span u = m->used[i];
            if (u.at > at) { g[n++] = (Span){at, u.at - at}; left += u.at - at; }
            if (u.at + u.len > at) at = u.at + u.len;
        }
        if (at < size && !m->n && !ftruncate(m->fd, (off_t)at)) {
            while (m->maps) { Map *x = m->maps; m->maps = x->next; munmap(x->p, x->len); free(x); }
            __atomic_store_n(&m->size, at, __ATOMIC_RELAXED);
            m->saved = at;
        }
        // The list before the last one names some of this. Should the last one turn out damaged, that must not be believed.
        static const uint8_t none[32];
        write_now(m, 8 + (1 - m->slot) * 32, none, sizeof none);
        free(m->gaps);
        m->gaps = g;
        m->ngaps = n;
        m->gap = 0;
        m->left = left;
    }
    pthread_mutex_unlock(&m->mu);
}
// A place for `len` bytes among those that may be written again, or all ones. Called with the lock held.
static uint64_t from_gaps(Mem *m, uint64_t len) {
    // From where the last one was found on, so that many blocks do not all look through the small ones.
    for (size_t i = 0; i < m->ngaps && i < 1024; i++) {
        size_t k = (m->gap + i) % m->ngaps;
        Span *g = &m->gaps[k];
        if (g->len < len) continue;
        uint64_t at = g->at;
        g->at += len;
        g->len -= len;
        m->left -= len;
        m->gap = k;
        return at;
    }
    return UINT64_MAX;
}

// Adds `len` bytes at the end and returns where they start, or all ones when there is no memory.
uint64_t monodons_mem_block(uint64_t id, uint64_t len) {
    Mem *m = mem(id);
    if (m->dir && len && monodons_heap_fits(len + m->work)) {
        uint8_t *p = malloc(len);
        if (p) {
            pthread_mutex_lock(&m->mu);
            int ok = m->n < m->cap;
            if (!ok) {
                size_t cap = m->cap ? m->cap * 2 : 64;
                Block *b = realloc(m->blocks, cap * sizeof *b);
                if (b) { m->blocks = b; m->cap = cap; ok = 1; }
            }
            if (ok) m->blocks[m->n++] = (Block){HERE | (uint64_t)(uintptr_t)p, len, p};
            if (ok) __atomic_store_n(&m->here, m->here + len, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&m->mu);
            if (ok) return HERE | (uint64_t)(uintptr_t)p;
            free(p);
        }
    }
    if (m->dir) {
        if (__atomic_load_n(&m->fd, __ATOMIC_ACQUIRE) < 0) {
            pthread_mutex_lock(&m->mu);
            if (m->fd < 0 && !m->bad) {
                int fd = monodons_temp_file(m->dir);
                // Unless told otherwise it leaves a tenth of what is free, as DuckDB does: others on this disk need some too.
                struct statvfs disk;
                if (fd >= 0 && !m->most && !fstatvfs(fd, &disk)) m->most = (uint64_t)disk.f_bavail * disk.f_frsize / 10 * 9 + 1 + (uint64_t)monodons_heap_filed(m->pays, 0);
                if (fd < 0) m->bad = errno; else __atomic_store_n(&m->fd, fd, __ATOMIC_RELEASE);
            }
            pthread_mutex_unlock(&m->mu);
            if (m->fd < 0) return UINT64_MAX;
        }
        if (m->most && (uint64_t)monodons_heap_filed(m->pays, (int64_t)len) > m->most) { monodons_heap_filed(m->pays, -(int64_t)len); return UINT64_MAX - 1; }
    }
    if (m->alone) {
        len = (len + 7) & ~7ull;
        pthread_mutex_lock(&m->mu);
        uint64_t at = len ? from_gaps(m, len) : UINT64_MAX;
        if (at == UINT64_MAX) at = __atomic_fetch_add(&m->size, len, __ATOMIC_RELAXED);
        pthread_mutex_unlock(&m->mu);
        return at;
    }
    if (m->fd >= 0) return __atomic_fetch_add(&m->size, len, __ATOMIC_RELAXED);
    uint8_t *p = calloc(len ? len : 1, 1);           // so that what lies between values is the same every time
    pthread_mutex_lock(&m->mu);
    if (p && m->n == m->cap) {
        size_t cap = m->cap ? m->cap * 2 : 16;
        Block *b = realloc(m->blocks, cap * sizeof *b);
        if (b) { m->blocks = b; m->cap = cap; } else { free(p); p = NULL; }
    }
    uint64_t at = UINT64_MAX;
    if (p) {
        at = m->size;
        m->blocks[m->n++] = (Block){at, len, p};
        __atomic_store_n(&m->size, at + len, __ATOMIC_RELAXED);
    }
    pthread_mutex_unlock(&m->mu);
    return at;
}

static void write_now(Mem *m, uint64_t at, const void *from, uint64_t n) {
    const uint8_t *p = from;
    while (n) {
        if (stopped(m)) return;
        ssize_t k = pwrite(m->fd, p, m->stop && n > AT_ONCE ? AT_ONCE : n, (off_t)at);
        if (k < 0 && errno == EINTR) continue;
        if (k < 0 && errno == ENOSPC && all_shut()) continue;
        if (k <= 0) { went_bad(m, k ? errno : ENOSPC); return; }
        p += k; at += (uint64_t)k; n -= (uint64_t)k;
    }
}
// A thread that puts many small pieces side by side, or reads them back, goes to the file in large steps instead.
#define STAGE ((size_t)262144)
typedef struct { Mem *m; uint64_t at, end; size_t n; uint8_t *buf; } Stage;
static __thread Stage out, in;
static void write_out(void) {
    if (out.n) write_now(out.m, out.at, out.buf, out.n);
    out.at += out.n;
    out.n = 0;
}
static void write_at(Mem *m, uint64_t at, const void *from, uint64_t n) {
    if (out.m != m) { write_now(m, at, from, n); return; }
    uint64_t end = out.at + out.n;
    if (at > end && at - end <= 64 && out.n + (at - end) < STAGE) { memset(out.buf + out.n, 0, at - end); out.n += at - end; }
    else if (at != end) { write_out(); out.at = at; }
    const uint8_t *p = from;
    while (n) {
        if (!out.n && n >= STAGE) {
            uint64_t k = n / STAGE * STAGE;
            write_now(m, out.at, p, k);
            out.at += k; p += k; n -= k;
            continue;
        }
        size_t k = STAGE - out.n < n ? STAGE - out.n : n;
        memcpy(out.buf + out.n, p, k);
        out.n += k; p += k; n -= k;
        if (out.n == STAGE) write_out();
    }
}
// This thread is about to put pieces from `at` on, up to the next `monodons_mem_put_end`.
void monodons_mem_put_begin(uint64_t id, uint64_t at) {
    if (!mem(id)->dir || at & HERE) return;
    uint8_t *b = malloc(STAGE);
    if (b) out = (Stage){.m = mem(id), .at = at, .buf = b};
}
void monodons_mem_put_end(uint64_t id) {
    if (out.m != mem(id)) return;
    // What is put there ends at a multiple of 8, and whoever reads it back reads up to there: behind it the file may end.
    while (out.n % 8) out.buf[out.n++] = 0;
    write_out();
    free(out.buf);
    out = (Stage){0};
}
// Moves blocks from memory to the file, and makes what was written there readable. Returns 0, or the error's number.
int32_t monodons_mem_flush(uint64_t id) {
    Mem *m = mem(id);
    if (m->fd < 0) return 0;
    pthread_mutex_lock(&m->mu);
    for (size_t i = 0; i < m->n; i++) {
        write_at(m, m->blocks[i].at, m->blocks[i].p, m->blocks[i].len);
        free(m->blocks[i].p);
    }
    m->n = 0;
    int bad = __atomic_exchange_n(&m->bad, 0, __ATOMIC_RELAXED);
    if (!bad) {
        // Padding at the end is part of the file too.
        struct stat st;
        uint64_t size = __atomic_load_n(&m->size, __ATOMIC_RELAXED);
        if (fstat(m->fd, &st) || ((uint64_t)st.st_size < size && ftruncate(m->fd, (off_t)size))) bad = errno;
        else m->saved = size;
    }
    pthread_mutex_unlock(&m->mu);
    return bad;
}
// Waits until the file has everything written so far, whatever happens to the machine.
int32_t monodons_mem_sync(uint64_t id) { return mem(id)->fd >= 0 && fsync(mem(id)->fd) ? errno : 0; }
// Gives a store in memory a nameless file in `dir`, and moves its blocks there. Nothing may be reading it yet.
int monodons_temp_file(const char *dir) {
    char name[1100];
    if (!*dir) { errno = ENOENT; return -1; }
    if (strlen(dir) > 1000) { errno = ENAMETOOLONG; return -1; }
    char *slash = name + sprintf(name, "%s", dir);
    // The directory need not be there, and goes again. Another process may take it away between two steps of this one.
    static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;
    int fd = -1, bad = 0;
    pthread_mutex_lock(&one);
    for (int i = 0; i < 100; i++) {
        *slash = 0;
        int made = !mkdir(name, 0700), there = made || errno == EEXIST;
        strcpy(slash, "/monodons-XXXXXX");
        fd = mkstemp(name);
        bad = errno;
        if (fd >= 0) unlink(name);
        *slash = 0;
        if (made) rmdir(name);
        if (fd >= 0 || bad != ENOENT || !there) break;
    }
    pthread_mutex_unlock(&one);
    if (fd < 0) { errno = bad; return -1; }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
}
int32_t monodons_mem_spill(uint64_t id, const uint8_t *dir, size_t n) {
    if (mem(id)->fd >= 0) return 0;
    char *d = malloc(n + 1);
    memcpy(d, dir, n);
    d[n] = 0;
    int fd = monodons_temp_file(d);
    free(d);
    if (fd < 0) return errno;
    mem(id)->fd = fd;
    return monodons_mem_flush(id);
}
// The first error a store met, which this forgets.
// What went wrong with a temporary store. It stays wrong: others may be about to ask whether what they have read is any good.
int32_t monodons_mem_error(uint64_t id) { Mem *m = mem(id); return stopped(m) ? STOPPED : __atomic_load_n(&m->bad, __ATOMIC_RELAXED); }
void monodons_mem_reason(int32_t code, uint8_t *err, size_t cap) {
    const char *why = strerror(code);
    size_t k = strlen(why);
    memset(err, 0, cap);
    memcpy(err, why, k < cap ? k : cap);
}

// The `len` bytes at `at`, or NULL when a damaged file names bytes it does not have.
static uint8_t *find(uint64_t id, uint64_t at, uint64_t len) {
    if (at & HERE) return (uint8_t *)(uintptr_t)(at & ~HERE);
    Mem *m = mem(id);
    uint8_t *p = NULL;
    pthread_mutex_lock(&m->mu);
    // What was put into a file since the last flush can be read as well once it is there.
    struct stat st;
    if (m->fd >= 0 && !m->n && !m->dir && at + len > m->saved && !fstat(m->fd, &st) && (uint64_t)st.st_size > m->saved) m->saved = (uint64_t)st.st_size;
    if (at < m->saved) {
        if (len <= m->saved - at) {
            if (!m->maps || m->maps->len < at + len) {
                uint8_t *q = mmap(NULL, m->saved, PROT_READ, MAP_SHARED, m->eye >= 0 ? m->eye : m->fd, 0);
                if (q != MAP_FAILED) {
                    Map *x = malloc(sizeof *x);
                    *x = (Map){m->maps, q, m->saved};
                    m->maps = x;
                }
            }
            if (m->maps && m->maps->len >= at + len) p = m->maps->p + at;
        }
    } else if (m->n) {
        size_t lo = 0, hi = m->n;
        while (hi - lo > 1) { size_t k = (lo + hi) / 2; if (m->blocks[k].at <= at) lo = k; else hi = k; }
        Block *b = &m->blocks[lo];
        if (at >= b->at && at - b->at + len <= b->len) p = b->p + (at - b->at);
    }
    pthread_mutex_unlock(&m->mu);
    return p;
}

// ---------------------------------------------------------------- whole or damaged

// A column in a database file has its length in word 14 of its head and a check over all its bytes in word 15. Files from
// before that have zeros there.
#define LENGTH 14
#define SEAL 15
static uint64_t word(const uint8_t *p, size_t i) { uint64_t x; memcpy(&x, p + i * 8, 8); return x; }
static uint64_t sum_of(const uint8_t *p, size_t words) {
    uint64_t h[4] = {words, 1, 2, 3};
    const uint64_t k = 0x9E3779B97F4A7C15u;
    for (size_t i = 0; i < words; i++) {
        uint64_t x = (h[i & 3] ^ (i == SEAL ? 0 : word(p, i))) * k;
        h[i & 3] = x << 29 | x >> 35;
    }
    uint64_t r = 0;
    for (int j = 0; j < 4; j++) { r = (r ^ h[j]) * k; r ^= r >> 32; }
    return r ? r : 1;
}
void monodons_mem_seal(uint64_t id, uint64_t at, uint64_t len) {
    uint8_t *p = find(id, at, len);
    if (!p) return;
    memcpy(p + LENGTH * 8, &len, 8);
    uint64_t sum = sum_of(p, len / 8);
    memcpy(p + SEAL * 8, &sum, 8);
}
// How long the column at `at` says it is, or 0 in files from before columns said so.
uint64_t monodons_mem_len(uint64_t id, uint64_t at) {
    const uint8_t *p = find(id, at, 128);
    uint64_t n = p ? word(p, LENGTH) : 0;
    return n <= mem(id)->size && at <= mem(id)->size - n ? n : 0;
}
static int seen(Mem *m, uint64_t at, int add) {          // called with the lock held
    if (add && m->nseen * 2 >= m->room) {
        size_t room = m->room ? m->room * 2 : 256;
        uint64_t *t = calloc(room, 8);
        if (!t) return 0;
        for (size_t i = 0; i < m->room; i++) if (m->seen[i]) { size_t k = m->seen[i] * 0x9E3779B97F4A7C15u >> 20 & (room - 1); while (t[k]) k = (k + 1) & (room - 1); t[k] = m->seen[i]; }
        free(m->seen);
        m->seen = t;
        m->room = room;
    }
    if (!m->room) return 0;
    size_t k = at * 0x9E3779B97F4A7C15u >> 20 & (m->room - 1);
    while (m->seen[k] && m->seen[k] != at) k = (k + 1) & (m->room - 1);
    if (m->seen[k]) return 1;
    if (add) { m->seen[k] = at; m->nseen++; }
    return 0;
}
void monodons_mem_mark(uint64_t id, uint64_t at) {
    Mem *m = mem(id);
    pthread_mutex_lock(&m->mu);
    seen(m, at, 1);
    pthread_mutex_unlock(&m->mu);
}
// Whether all columns of a database file have a check, after saying so when `now` is not 0.
uint32_t monodons_mem_sure(uint64_t id, uint32_t now) { Mem *m = mem(id); if (now) m->sure = 1; return (uint32_t)m->sure; }
// Whether the column at `at` is as it was written: 0 when it is not, 2 when nobody can say.
uint32_t monodons_mem_sound(uint64_t id, uint64_t at) {
    Mem *m = mem(id);
    if (!m->named) return 1;
    pthread_mutex_lock(&m->mu);
    int known = seen(m, at, 0);
    pthread_mutex_unlock(&m->mu);
    if (known) return 1;
    const uint8_t *p = find(id, at, 128);              // at any byte: the list of tables before it has any length
    if (!p) return 0;
    uint64_t len = word(p, LENGTH), sum = word(p, SEAL);
    if (!sum && !len) return m->sure ? 0 : 2;
    if (len % 8 || len < 128 || !(p = find(id, at, len)) || sum_of(p, len / 8) != sum) return 0;
    pthread_mutex_lock(&m->mu);
    seen(m, at, 1);
    pthread_mutex_unlock(&m->mu);
    return 1;
}

// For what works on columns where they lie: see edit.c.
uint8_t *monodons_mem_find(uint64_t id, uint64_t at, uint64_t len) { return mem(id)->dir ? NULL : find(id, at, len); }
void monodons_mem_put(uint64_t id, uint64_t at, const uint8_t *p, size_t n) {
    if (mem(id)->fd >= 0 && !(at & HERE)) { write_at(mem(id), at, p, n); return; }
    uint8_t *q = find(id, at, n); if (q && n) memcpy(q, p, n);
}
// Read rather than mapped, so that it never counts as this process's memory.
static void read_now(Mem *m, uint64_t at, uint8_t *p, size_t n) {
    while (n) {
        if (stopped(m)) { memset(p, 0, n); return; }
        ssize_t k = pread(m->fd, p, m->stop && n > AT_ONCE ? AT_ONCE : n, (off_t)at);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) { memset(p, 0, n); went_bad(m, k ? errno : EIO); return; }
        p += k; at += (uint64_t)k; n -= (size_t)k;
    }
}
// This thread is about to read the `len` bytes at `at` in order, up to the next `monodons_mem_get_end`.
void monodons_mem_get_begin(uint64_t id, uint64_t at, uint64_t len) {
    if (!mem(id)->dir || !len || at & HERE) return;
    uint8_t *b = malloc(len < STAGE ? len : STAGE);
    if (b) in = (Stage){.m = mem(id), .at = at, .end = at + len, .buf = b};
}
void monodons_mem_get_end(uint64_t id) {
    if (in.m != mem(id)) return;
    free(in.buf);
    in = (Stage){0};
}
void monodons_mem_get(uint64_t id, uint64_t at, uint8_t *p, size_t n) {
    Mem *m = mem(id);
    if (m->dir && !(at & HERE)) {
        while (n && in.m == m && at >= in.at && at + n <= in.end) {
            if (at < in.at + in.n) {
                size_t k = in.at + in.n - at < n ? in.at + in.n - at : n;
                memcpy(p, in.buf + (at - in.at), k);
                p += k; at += k; n -= k;
                continue;
            }
            if (n >= STAGE) break;
            in.at = at;
            in.n = in.end - at < STAGE ? in.end - at : STAGE;
            read_now(m, at, in.buf, in.n);
        }
        if (n) read_now(m, at, p, n);
        return;
    }
    uint8_t *q = find(id, at, n); if (q && n) memcpy(p, q, n);
}
// The texts of some rows, one after another: `off` says where each row's text lies from `at` on.
void monodons_mem_get_some(uint64_t id, uint64_t at, const uint32_t *off, size_t noff, const uint32_t *rows, size_t n, uint8_t *out, size_t cap) {
    if (!n || !cap) return;
    const uint8_t *q = mem(id)->dir && !(at & HERE) ? NULL : find(id, at + off[0], off[noff - 1] - off[0]);
    size_t p = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t from = off[rows[i]], len = off[rows[i] + 1] - from;
        if (!len || p + len > cap) continue;
        if (q) memcpy(out + p, q + (from - off[0]), len); else monodons_mem_get(id, at + from, out + p, len);
        p += len;
    }
}
#endif
void monodons_mem_put_u32(uint64_t id, uint64_t at, const uint32_t *p, size_t n) { monodons_mem_put(id, at, (const uint8_t *)p, n * 4); }
void monodons_mem_get_u32(uint64_t id, uint64_t at, uint32_t *p, size_t n) { monodons_mem_get(id, at, (uint8_t *)p, n * 4); }
void monodons_mem_put_f64(uint64_t id, uint64_t at, const double *p, size_t n) { monodons_mem_put(id, at, (const uint8_t *)p, n * 8); }
void monodons_mem_get_f64(uint64_t id, uint64_t at, double *p, size_t n) { monodons_mem_get(id, at, (uint8_t *)p, n * 8); }

// Integers are kept as distances from the smallest, in 1, 2, 4 or 8 bytes, or in none when each is one more than the
// last. Returns the width.
// The same for the temporary file, where 3 stands for rows' places, a morsel and a row in it, which fit 4 bytes together.
uint32_t monodons_mem_tight(const int64_t *p, size_t n, int64_t *base, size_t one) {
    uint32_t monodons_mem_width(const int64_t *, size_t, int64_t *, size_t);
    uint32_t w = monodons_mem_width(p, n, base, one);
    uint64_t b = (uint64_t)*base >> 32 << 32, low = 0, far = 0;
    if (w != 8) return w;
    for (size_t i = 0; i < n; i++) { uint64_t d = (uint64_t)p[i] - b; low |= d & 0xFFFFFFFF; far |= d >> 32; }
    if (low >> 17 || far >> 15) return w;
    *base = (int64_t)b;
    return 3;
}
// The bytes that hold each of the numbers `p` counts up to: 1 or 2, or 4 for the numbers as they are.
uint32_t monodons_mem_len_width(const uint32_t *p, size_t n) {
    uint32_t all = 0;
    if (n < 2 || p[0]) return 4;
    for (size_t i = 1; i < n; i++) all |= p[i] - p[i - 1];
    return all < 256 ? 1 : all < 65536 ? 2 : 4;
}
// Puts how much `p` goes up each time in `w` bytes, or the numbers themselves unless `up`; and reads that again.
void monodons_mem_put_small(uint64_t id, uint64_t at, uint32_t w, uint32_t up, const uint32_t *p, size_t n) {
    uint16_t some[4096];
    if (up) n--;
    for (size_t from = 0; from < n; from += 4096) {
        size_t k = n - from < 4096 ? n - from : 4096;
        const uint32_t *s = p + from;
        if (w == 1 && up) for (size_t i = 0; i < k; i++) ((uint8_t *)some)[i] = (uint8_t)(s[i + 1] - s[i]);
        else if (up) for (size_t i = 0; i < k; i++) some[i] = (uint16_t)(s[i + 1] - s[i]);
        else if (w == 1) for (size_t i = 0; i < k; i++) ((uint8_t *)some)[i] = (uint8_t)s[i];
        else for (size_t i = 0; i < k; i++) some[i] = (uint16_t)s[i];
        monodons_mem_put(id, at + from * w, (const uint8_t *)some, k * w);
    }
}
void monodons_mem_get_small(uint64_t id, uint64_t at, uint32_t w, uint32_t up, uint32_t *p, size_t n) {
    uint16_t some[4096];
    uint32_t sum = 0;
    if (up) { *p++ = 0; n--; }
    for (size_t from = 0; from < n; from += 4096) {
        size_t k = n - from < 4096 ? n - from : 4096;
        uint32_t *d = p + from;
        monodons_mem_get(id, at + from * w, (uint8_t *)some, k * w);
        if (w == 1 && up) for (size_t i = 0; i < k; i++) d[i] = sum += ((uint8_t *)some)[i];
        else if (up) for (size_t i = 0; i < k; i++) d[i] = sum += some[i];
        else if (w == 1) for (size_t i = 0; i < k; i++) d[i] = ((uint8_t *)some)[i];
        else for (size_t i = 0; i < k; i++) d[i] = some[i];
    }
}
uint32_t monodons_mem_width(const int64_t *p, size_t n, int64_t *base, size_t one) {
    (void)one;
    int64_t lo = n ? p[0] : 0, hi = lo;
    uint64_t steps = 0;
    for (size_t i = 0; i < n; i++) { if (p[i] < lo) lo = p[i]; if (p[i] > hi) hi = p[i]; steps |= (uint64_t)p[i] - (uint64_t)p[0] - i; }
    uint64_t d = (uint64_t)hi - (uint64_t)lo;
    *base = lo;
    // Numbers that count up, unless they went past the largest and on from the smallest.
    if (!steps && (!n || lo == p[0])) return 0;
    return d < 256 ? 1 : d < 65536 ? 2 : d < 4294967296u ? 4 : 8;
}
#define EACH(T, body) { T *q = (T *)find(id, at, n * sizeof(T)); if (q) for (size_t i = 0; i < n; i++) body; }
void monodons_mem_put_i64(uint64_t id, uint64_t at, uint32_t w, int64_t base, const int64_t *p, size_t n) {
    uint64_t b = (uint64_t)base;
    if (w && mem(id)->fd >= 0 && !(at & HERE)) {
        uint64_t some[4096];
        for (size_t from = 0; from < n; from += 4096) {
            size_t k = n - from < 4096 ? n - from : 4096, each = w == 3 ? 4 : w;
            const int64_t *s = p + from;
            if (w == 1) for (size_t i = 0; i < k; i++) ((uint8_t *)some)[i] = (uint8_t)((uint64_t)s[i] - b);
            else if (w == 2) for (size_t i = 0; i < k; i++) ((uint16_t *)some)[i] = (uint16_t)((uint64_t)s[i] - b);
            else if (w == 4) for (size_t i = 0; i < k; i++) ((uint32_t *)some)[i] = (uint32_t)((uint64_t)s[i] - b);
            else if (w == 3) for (size_t i = 0; i < k; i++) { uint64_t d = (uint64_t)s[i] - b; ((uint32_t *)some)[i] = (uint32_t)(d >> 32 << 17 | (d & 0x1FFFF)); }
            else for (size_t i = 0; i < k; i++) some[i] = (uint64_t)s[i] - b;
            write_at(mem(id), at + from * each, some, k * each);
        }
        return;
    }
    if (w == 1) EACH(uint8_t, q[i] = (uint8_t)((uint64_t)p[i] - b))
    else if (w == 2) EACH(uint16_t, q[i] = (uint16_t)((uint64_t)p[i] - b))
    else if (w == 4) EACH(uint32_t, q[i] = (uint32_t)((uint64_t)p[i] - b))
    else if (w == 3) EACH(uint32_t, { uint64_t d = (uint64_t)p[i] - b; q[i] = (uint32_t)(d >> 32 << 17 | (d & 0x1FFFF)); })
    else if (w == 8) EACH(uint64_t, q[i] = (uint64_t)p[i] - b)
}
void monodons_mem_get_i64(uint64_t id, uint64_t at, uint32_t w, int64_t base, int64_t *p, size_t n) {
    uint64_t b = (uint64_t)base;
    if (w && mem(id)->dir && !(at & HERE)) {
        uint64_t some[4096];
        for (size_t from = 0; from < n; from += 4096) {
            size_t k = n - from < 4096 ? n - from : 4096, each = w == 3 ? 4 : w;
            monodons_mem_get(id, at + from * each, (uint8_t *)some, k * each);
            int64_t *d = p + from;
            if (w == 1) for (size_t i = 0; i < k; i++) d[i] = (int64_t)(((uint8_t *)some)[i] + b);
            else if (w == 2) for (size_t i = 0; i < k; i++) d[i] = (int64_t)(((uint16_t *)some)[i] + b);
            else if (w == 4) for (size_t i = 0; i < k; i++) d[i] = (int64_t)(((uint32_t *)some)[i] + b);
            else if (w == 3) for (size_t i = 0; i < k; i++) { uint64_t q = ((uint32_t *)some)[i]; d[i] = (int64_t)(((q >> 17 << 32) | (q & 0x1FFFF)) + b); }
            else for (size_t i = 0; i < k; i++) d[i] = (int64_t)(some[i] + b);
        }
        return;
    }
    if (w == 0) for (size_t i = 0; i < n; i++) p[i] = (int64_t)(b + i);
    else if (w == 1) EACH(uint8_t, p[i] = (int64_t)(q[i] + b))
    else if (w == 2) EACH(uint16_t, p[i] = (int64_t)(q[i] + b))
    else if (w == 4) EACH(uint32_t, p[i] = (int64_t)(q[i] + b))
    else if (w == 3) EACH(uint32_t, { uint64_t d = q[i]; p[i] = (int64_t)(((d >> 17 << 32) | (d & 0x1FFFF)) + b); })
    else EACH(uint64_t, p[i] = (int64_t)(q[i] + b))
}
// The same for the rows `rows` alone, and for floats and the bytes that say what is null. Returns 0 when they cannot be
// looked at where they are.
#define PICK(T, X) { const T *q = p; for (size_t i = 0; i < n; i++) { size_t j = rows[i]; out[i] = X; } }
uint32_t monodons_mem_pick(uint64_t id, uint64_t at, uint32_t w, int64_t base, const uint32_t *rows, size_t n, int64_t *out, size_t m) {
    uint64_t b = (uint64_t)base;
    if (!n || m < n || mem(id)->dir) return 0;
    if (!w) { for (size_t i = 0; i < n; i++) out[i] = (int64_t)(b + rows[i]); return 1; }
    const void *p = find(id, at, ((uint64_t)rows[n - 1] + 1) * w);
    if (!p) return 0;
    if (w == 1) PICK(uint8_t, (int64_t)(q[j] + b)) else if (w == 2) PICK(uint16_t, (int64_t)(q[j] + b)) else if (w == 4) PICK(uint32_t, (int64_t)(q[j] + b)) else PICK(uint64_t, (int64_t)(q[j] + b))
    return 1;
}
uint32_t monodons_mem_pick_f64(uint64_t id, uint64_t at, const uint32_t *rows, size_t n, double *out, size_t m) {
    const void *p = !n || m < n || mem(id)->dir ? NULL : find(id, at, ((uint64_t)rows[n - 1] + 1) * 8);
    if (p) PICK(double, q[j])
    return p != NULL;
}
uint32_t monodons_mem_pick_u8(uint64_t id, uint64_t at, const uint32_t *rows, size_t n, uint8_t *out, size_t m) {
    const void *p = !n || m < n || mem(id)->dir ? NULL : find(id, at, (uint64_t)rows[n - 1] + 1);
    if (p) PICK(uint8_t, q[j])
    return p != NULL;
}
// Which rows of a column have a value: a bit each from bit `bit` on, or a byte each, or all of them when neither is given.
typedef struct { const uint8_t *bits; int64_t bit; const uint8_t *bytes; } There;
static inline int is_there(const There *t, size_t j) {
    size_t b = (size_t)t->bit + j;
    return t->bits ? t->bits[b >> 3] >> (b & 7) & 1 : t->bytes ? t->bytes[j] : 1;
}
// 64 bytes that are 0 or 1 as bits.
static inline uint64_t bits_of(const uint8_t *b) {
#if defined(__aarch64__)
    static const int8_t by[16] = {0, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 7};
    const int8x16_t s = vld1q_s8(by);
    const uint8x16_t p = vpaddq_u8(vshlq_u8(vld1q_u8(b), s), vshlq_u8(vld1q_u8(b + 16), s)), q = vpaddq_u8(vshlq_u8(vld1q_u8(b + 32), s), vshlq_u8(vld1q_u8(b + 48), s));
    const uint8x16_t r = vpaddq_u8(p, q);
    return vgetq_lane_u64(vreinterpretq_u64_u8(vpaddq_u8(r, r)), 0);
#elif defined(__AVX2__)
    const __m256i p = _mm256_slli_epi16(_mm256_loadu_si256((const void *)b), 7), q = _mm256_slli_epi16(_mm256_loadu_si256((const void *)(b + 32)), 7);
    return (uint32_t)_mm256_movemask_epi8(p) | (uint64_t)(uint32_t)_mm256_movemask_epi8(q) << 32;
#else
    uint64_t m = 0, w;
    for (int k = 0; k < 8; k++) { memcpy(&w, b + 8 * k, 8); m |= (w * 0x0102040810204080u >> 56) << (8 * k); }
    return m;
#endif
}
// The same for the `n`, at most 64, rows from `from` on.
static inline uint64_t there_from(const There *t, size_t from, size_t n) {
    if (t->bits) {
        size_t b = (size_t)t->bit + from, s = b & 7;
        uint8_t w[16] = {0};
        uint64_t x, y;
        memcpy(w, t->bits + (b >> 3), (s + n + 7) >> 3);
        memcpy(&x, w, 8); memcpy(&y, w + 8, 8);
        return s ? x >> s | y << (64 - s) : x;
    }
    if (!t->bytes) return ~(uint64_t)0;
    if (n == 64) return bits_of(t->bytes + from);
    uint8_t w[64] = {0};
    memcpy(w, t->bytes + from, n);
    return bits_of(w);
}
// How many of eight bits are set, and which, a byte for each from the lowest on.
#define IN_4(b) (((b) & 1) + ((b) >> 1 & 1) + ((b) >> 2 & 1) + ((b) >> 3 & 1))
#define IN_8(b) (IN_4(b) + IN_4((b) >> 4))
#define BIT_AT(b, i) ((uint64_t)((b) >> (i) & 1 ? (i) : 0) << 8 * (IN_8((b) & ((1 << (i)) - 1)) & 7))
#define PLACES(b) (BIT_AT(b, 1) | BIT_AT(b, 2) | BIT_AT(b, 3) | BIT_AT(b, 4) | BIT_AT(b, 5) | BIT_AT(b, 6) | BIT_AT(b, 7))
#define OF_4(f, b) f(b), f((b) + 1), f((b) + 2), f((b) + 3)
#define OF_16(f, b) OF_4(f, b), OF_4(f, (b) + 4), OF_4(f, (b) + 8), OF_4(f, (b) + 12)
#define OF_64(f, b) OF_16(f, b), OF_16(f, (b) + 16), OF_16(f, (b) + 32), OF_16(f, (b) + 48)
static const uint8_t SET_IN[256] = {OF_64(IN_8, 0), OF_64(IN_8, 64), OF_64(IN_8, 128), OF_64(IN_8, 192)};
static const uint64_t SET_OF[256] = {OF_64(PLACES, 0), OF_64(PLACES, 64), OF_64(PLACES, 128), OF_64(PLACES, 192)};
// Adds the rows whose bits are set in `m`, which starts with row `from`, to the `k` in `to`, or only counts them where there is no `to`.
static inline size_t add_rows(uint64_t m, size_t from, uint32_t *to, size_t k) {
    const int some = __builtin_popcountll(m);
    if (!to) return k + (size_t)some;
    if (some == 64) { for (size_t i = 0; i < 64; i++) to[k + i] = (uint32_t)(from + i); return k + 64; }
    if (some > 10) {
        // Nobody could guess which are set, so eight at a time are written whether they count or not. `to` has room for all rows up to
        // the last one that is set; where few were left out so far that may be too little for the last eight.
        const size_t room = from + 64 - (size_t)__builtin_clzll(m);
        for (size_t j = 0; j < 64; j += 8) {
            if (k + 8 > room) { m = m >> j << j; break; }
            const size_t b = m >> j & 255;
            const uint8_t *at = (const uint8_t *)&SET_OF[b];
            for (size_t i = 0; i < 8; i++) to[k + i] = (uint32_t)(from + j) + at[i];
            k += SET_IN[b];
            if (j == 56) return k;
        }
    }
    for (; m; m &= m - 1) to[k++] = (uint32_t)(from + (size_t)__builtin_ctzll(m));
    return k;
}
// Finds the rows whose whole number `q[row * step]` is from `lo` to `hi`, or with `not` is not, at the width it has: among
// the rows below `n`, or the `n` rows `pick` if there are such. Rows without a value never count. They go to `to`, which
// has room for `n`, in order, unless it is NULL; returns how many there are.
#define WITHIN(U, STEP) { \
    const U *p = q, a = (U)lo, d = (U)((U)hi - (U)lo); \
    if (pick) { \
        if (!t->bits && !t->bytes) for (size_t i = 0; i < n; i++) { if (STEP == 2 && i + 16 < n) __builtin_prefetch(&p[(size_t)pick[i + 16] * STEP]); size_t j = pick[i]; if (to) to[k] = pick[i]; k += (size_t)(((U)(p[j * STEP] - a) <= d) != not); } \
        else for (size_t i = 0; i < n; i++) { size_t j = pick[i]; if (to) to[k] = pick[i]; k += (size_t)((((U)(p[j * STEP] - a) <= d) != not) & is_there(t, j)); } \
        return k; \
    } \
    if (!to && !t->bits && !t->bytes) { \
        /* How many there are is quicker known than which. As many at once as a number of this width can count. */ \
        const size_t some = sizeof(U) == 1 ? 192 : 1024; \
        for (size_t from = 0; from < n; from += some) { \
            const size_t end = n - from < some ? n : from + some; \
            U c = 0; \
            for (size_t i = from; i < end; i++) c = (U)(c + (U)((U)(p[i * STEP] - a) <= d)); \
            k += not ? end - from - c : c; \
        } \
        return k; \
    } \
    for (size_t from = 0; from < n; from += 64) { \
        size_t m = n - from < 64 ? n - from : 64; \
        if (m == 64) for (size_t i = 0; i < 64; i++) hit[i] = (U)(p[(from + i) * STEP] - a) <= d; \
        else for (size_t i = 0; i < m; i++) hit[i] = (U)(p[(from + i) * STEP] - a) <= d; \
        uint64_t x = bits_of(hit); \
        if (not) x = ~x; \
        if (m < 64) x &= ((uint64_t)1 << m) - 1; \
        if (x) k = add_rows(x & there_from(t, from, m), from, to, k); \
    } \
    return k; \
}
#define WITHIN_AS(U, LEAST, MOST) { \
    if (lo < (LEAST)) lo = LEAST; \
    if (hi > (MOST)) hi = MOST; \
    if (lo > hi) { if (!not) return 0; not = 0; lo = LEAST; hi = MOST; } \
    if (step == 1) WITHIN(U, 1) else WITHIN(U, 2) \
}
static size_t within(const void *q, int width, int sign, size_t step, __int128 lo, __int128 hi, int not, const There *t, const uint32_t *pick, size_t n, uint32_t *to) {
    uint8_t hit[64] = {0};
    size_t k = 0;
    if (width == 1) { if (sign) WITHIN_AS(uint8_t, INT8_MIN, INT8_MAX) else WITHIN_AS(uint8_t, 0, UINT8_MAX) }
    if (width == 2) { if (sign) WITHIN_AS(uint16_t, INT16_MIN, INT16_MAX) else WITHIN_AS(uint16_t, 0, UINT16_MAX) }
    if (width == 4) { if (sign) WITHIN_AS(uint32_t, INT32_MIN, INT32_MAX) else WITHIN_AS(uint32_t, 0, UINT32_MAX) }
    if (sign) WITHIN_AS(uint64_t, INT64_MIN, INT64_MAX) else WITHIN_AS(uint64_t, 0, UINT64_MAX)
}
int64_t monodons_within(const void *q, int width, int sign, size_t step, int64_t lo, int64_t hi, int not, const uint8_t *bits, int64_t bit, const uint32_t *pick, size_t n, uint32_t *to) {
    There t = {bits, bit, NULL};
    return (int64_t)within(q, width, sign, step, lo, hi, not, &t, pick, n, to);
}
// The same for floats of 4 or 8 bytes. `lo` and `hi` are floats as numbers that sort the way they do, see `real_key`: past those
// of the infinities lies NaN, which is the greatest.
static double real_of(int64_t k) {
    const uint64_t b = k < 0 ? (uint64_t)k ^ INT64_MAX : (uint64_t)k;
    double v;
    memcpy(&v, &b, 8);
    return v;
}
// Whether `IS` holds for each value `v` of the up to 64 from `from` on.
#define HITS(IS) { \
    if (m == 64) for (size_t i = 0; i < 64; i++) { const double v = p[from + i]; hit[i] = (uint8_t)(IS); } \
    else for (size_t i = 0; i < m; i++) { const double v = p[from + i]; hit[i] = (uint8_t)(IS); } \
}
#define WITHIN_REAL(T) { \
    const T *p = q; \
    if (pick) { \
        for (size_t i = 0; i < n; i++) { const size_t j = pick[i]; const double v = p[j]; if (to) to[k] = pick[i]; k += (size_t)((((v >= a) & (v <= d)) | (nan & (v != v))) != not) & (size_t)is_there(t, j); } \
        return k; \
    } \
    for (size_t from = 0; from < n; from += 64) { \
        const size_t m = n - from < 64 ? n - from : 64; \
        /* One side is mostly open, and a NaN is above all numbers: then it is one comparison. */ \
        if (nan && !none) HITS(!(v < a)) \
        else if (!nan && !none && lo <= start) HITS(v <= d) \
        else HITS(((v >= a) & (v <= d)) | (nan & (v != v))) \
        uint64_t x = bits_of(hit); \
        if (not) x = ~x; \
        if (m < 64) x &= ((uint64_t)1 << m) - 1; \
        if (x) k = add_rows(x & there_from(t, from, m), from, to, k); \
    } \
    return k; \
}
static size_t within_real(const void *q, int width, int64_t lo, int64_t hi, int not, const There *t, const uint32_t *pick, size_t n, uint32_t *to) {
    const int64_t end = 0x7FF0000000000000, start = -end - 1;
    const int nan = hi > end;
    uint8_t hit[64] = {0};
    size_t k = 0;
    // -1 would be -0.0, which is 0.0.
    if (hi == -1) hi = -2;
    if (lo == -1) lo = 0;
    const int none = lo > hi || lo > end || hi < start;
    const double a = real_of(none ? end : lo < start ? start : lo), d = real_of(none ? start : nan ? end : hi);
    if (width == 4) WITHIN_REAL(float) else WITHIN_REAL(double)
}
int64_t monodons_within_real(const void *q, int width, int64_t lo, int64_t hi, int not, const uint8_t *bits, int64_t bit, const uint32_t *pick, size_t n, uint32_t *to) {
    There t = {bits, bit, NULL};
    return (int64_t)within_real(q, width, lo, hi, not, &t, pick, n, to);
}
// For the first `n` floats of a stored column, as `monodons_mem_within`.
int64_t monodons_mem_within_real(uint64_t id, uint64_t at, uint64_t ok, uint64_t n, int64_t lo, int64_t hi, uint32_t not, const uint32_t *pick, size_t m, uint32_t *to, size_t room) {
    if (!n || (room && room < (m ? m : n)) || mem(id)->dir) return -1;
    const void *q = find(id, at, n * 8);
    There t = {NULL, 0, ok ? find(id, ok, n) : NULL};
    if (!q || (ok && !t.bytes)) return -1;
    return (int64_t)within_real(q, 8, lo, hi, (int)not, &t, m ? pick : NULL, m ? m : n, room ? to : NULL);
}
// The same for texts that are the `len` bytes `x`, or with `not` are others. Text `j` is what lies between two of the places
// `at`, of 4 or 8 bytes each, in `text`; or `at` has views of 16 bytes and `more` the buffers they lead to.
typedef struct { int width; const void *at; const uint8_t *text; const void *const *more; } Texts;
static inline uint64_t text_len(const Texts *s, size_t j) {
    if (s->width == 4) { const uint32_t *o = s->at; return o[j + 1] - o[j]; }
    if (s->width == 8) { const int64_t *o = s->at; return (uint64_t)(o[j + 1] - o[j]); }
    return ((const uint32_t *)s->at)[4 * j];
}
static inline int text_is(const Texts *s, size_t j, const uint8_t *x, size_t len) {
    if (!len) return 1;
    if (s->width == 4) return !memcmp(s->text + ((const uint32_t *)s->at)[j], x, len);
    if (s->width == 8) return !memcmp(s->text + ((const int64_t *)s->at)[j], x, len);
    const uint32_t *v = (const uint32_t *)s->at + 4 * j;
    return !memcmp(len <= 12 ? (const uint8_t *)(v + 1) : (const uint8_t *)s->more[v[2]] + v[3], x, len);
}
// Which of the texts `is` says, from `from` on, are the `len` bytes `x`. Up to 8 bytes are compared as one number, where there are
// 8 to read before `end`, and texts of one byte that lie side by side all at once.
static uint64_t texts_are(const Texts *s, size_t from, uint64_t is, const uint8_t *x, size_t len, uint64_t end) {
    if (len == 1 && is == ~(uint64_t)0 && s->width != 16) {
        const uint8_t *b = s->text + (s->width == 4 ? ((const uint32_t *)s->at)[from] : (uint64_t)((const int64_t *)s->at)[from]);
        uint8_t hit[64], c = x[0];
        for (size_t i = 0; i < 64; i++) hit[i] = b[i] == c;
        return bits_of(hit);
    }
    uint64_t want = 0, mask = len >= 8 ? ~(uint64_t)0 : ((uint64_t)1 << 8 * len) - 1;
    if (len <= 8) memcpy(&want, x, len);
    if (len > 8 && s->width == 4) {
        // Of long ones the last 8 bytes tell nearly all apart: those that begin alike seldom end alike.
        const uint32_t *o = (const uint32_t *)s->at + from;
        const uint8_t *b = s->text + (len - 8);
        uint64_t last, w, y = 0;
        memcpy(&last, x + (len - 8), 8);
        if (is == ~(uint64_t)0) for (size_t i = 0; i < 64; i++) { memcpy(&w, b + o[i], 8); y |= (uint64_t)(w == last) << i; }
        else for (uint64_t z = is; z; z &= z - 1) { size_t i = (size_t)__builtin_ctzll(z); memcpy(&w, b + o[i], 8); y |= (uint64_t)(w == last) << i; }
        is = y;
    }
    for (uint64_t y = is; y; y &= y - 1) {
        size_t i = (size_t)__builtin_ctzll(y), j = from + i;
        int yes;
        if (len <= 8 && s->width != 16) {
            uint64_t o = s->width == 4 ? ((const uint32_t *)s->at)[j] : (uint64_t)((const int64_t *)s->at)[j], w;
            if (o + 8 <= end) { memcpy(&w, s->text + o, 8); yes = (w & mask) == want; } else yes = text_is(s, j, x, len);
        } else yes = text_is(s, j, x, len);
        is &= ~((uint64_t)!yes << i);
    }
    return is;
}
static size_t same_texts(const Texts *s, const uint8_t *x, size_t len, int not, const There *t, const uint32_t *pick, size_t n, uint32_t *to) {
    uint8_t hit[64] = {0};
    size_t k = 0;
    if (pick) {
        for (size_t i = 0; i < n; i++) { size_t j = pick[i]; if (to) to[k] = pick[i]; k += (size_t)(is_there(t, j) && (text_len(s, j) == len && text_is(s, j, x, len)) != not); }
        return k;
    }
    const uint64_t end = s->width == 4 ? ((const uint32_t *)s->at)[n] : s->width == 8 ? (uint64_t)((const int64_t *)s->at)[n] : 0;
    for (size_t from = 0; from < n; from += 64) {
        size_t m = n - from < 64 ? n - from : 64;
        if (m < 64) memset(hit, 0, 64);
        if (s->width == 4) { const uint32_t *o = (const uint32_t *)s->at + from; uint32_t l = (uint32_t)len; for (size_t i = 0; i < m; i++) hit[i] = o[i + 1] - o[i] == l; }
        else if (s->width == 8) { const int64_t *o = (const int64_t *)s->at + from; for (size_t i = 0; i < m; i++) hit[i] = o[i + 1] - o[i] == (int64_t)len; }
        else { const uint32_t *v = (const uint32_t *)s->at + 4 * from; for (size_t i = 0; i < m; i++) hit[i] = v[4 * i] == (uint32_t)len; }
        uint64_t ok = there_from(t, from, m), is = bits_of(hit) & ok;
        if (m < 64) ok &= ((uint64_t)1 << m) - 1;
        if (len && is) is = texts_are(s, from, is, x, len, end);
        if (not) is = ok & ~is;
        if (is) k = add_rows(is, from, to, k);
    }
    return k;
}
int64_t monodons_same_texts(int width, const void *at, const uint8_t *text, const void *const *more, const uint8_t *x, size_t len, int not, const uint8_t *bits, int64_t bit, const uint32_t *pick, size_t n, uint32_t *to) {
    if (len > UINT32_MAX) return -1;
    Texts s = {width, at, text, more};
    There t = {bits, bit, NULL};
    return (int64_t)same_texts(&s, x, len, not, &t, pick, n, to);
}
// A LIKE pattern of nothing but text and `%`: the `k` texts between, of `len` bytes each, one after the other in `x`, and whether
// anything may come before the first and after the last.
typedef struct { const uint8_t *x; const uint32_t *len; size_t k; int before, after; } Like;
typedef uint8_t Bytes64 __attribute__((vector_size(64)));
typedef uint64_t Words8 __attribute__((vector_size(64)));
// Where the `len` bytes `x` are first between `s` and `end`, or NULL. Looks for the first and the last of them at once, which is
// seldom wrong. What lies there before `safe` may be read too, even after `end`.
static const uint8_t *seek(const uint8_t *s, const uint8_t *end, const uint8_t *safe, const uint8_t *x, size_t len) {
    if ((size_t)(end - s) < len) return NULL;
    const size_t d = len - 1;
    const uint8_t a = x[0], z = x[d], *last = end - d;
    uint8_t hit[64];
    uint64_t w[2];
    for (; s < last && (size_t)(safe - s) >= 64 + d; s += 64) {
        Bytes64 first, final;
        memcpy(&first, s, 64); memcpy(&final, s + d, 64);
        const Bytes64 both = (Bytes64)(first == a) & (Bytes64)(final == z) & 1;
        if (!__builtin_reduce_or((Words8)both)) continue;
        memcpy(hit, &both, 64);
        for (uint64_t m = bits_of(hit); m; m &= m - 1) {
            const uint8_t *p = s + __builtin_ctzll(m);
            if (p >= last) return NULL;
            if (!memcmp(p, x, len)) return p;
        }
    }
    if (s >= last) return NULL;
    for (; (size_t)(end - s) >= 16 + d; s += 16) {
        for (size_t i = 0; i < 16; i++) hit[i] = (s[i] == a) & (s[i + d] == z);
        memcpy(w, hit, 16);
        if (w[0] | w[1]) for (size_t i = 0; i < 16; i++) if (hit[i] && !memcmp(s + i, x, len)) return s + i;
    }
    for (; (size_t)(end - s) >= len; s++) if (*s == a && s[d] == z && !memcmp(s, x, len)) return s;
    return NULL;
}
static int like_fits(const Like *l, const uint8_t *s, size_t n, const uint8_t *safe) {
    const uint8_t *end = s + n, *x = l->x;
    if (!safe) safe = end;
    size_t k = l->k, i = 0;
    if (!l->before) {
        if (n < l->len[0] || memcmp(s, x, l->len[0])) return 0;
        s += l->len[0]; x += l->len[0]; i = 1;
        if (k == 1 && !l->after) return s == end;
    }
    if (!l->after) {
        size_t m = l->len[--k];
        const uint8_t *y = l->x;
        for (size_t j = 0; j < k; j++) y += l->len[j];
        if ((size_t)(end - s) < m || memcmp(end - m, y, m)) return 0;
        end -= m;
    }
    for (; i < k; i++) { if (!(s = seek(s, end, safe, x, l->len[i]))) return 0; s += l->len[i]; x += l->len[i]; }
    return 1;
}
static inline const uint8_t *text_at(const Texts *s, size_t j, size_t *n) {
    *n = text_len(s, j);
    if (s->width == 4) return s->text + ((const uint32_t *)s->at)[j];
    if (s->width == 8) return s->text + ((const int64_t *)s->at)[j];
    const uint32_t *v = (const uint32_t *)s->at + 4 * j;
    return *n <= 12 ? (const uint8_t *)(v + 1) : (const uint8_t *)s->more[v[2]] + v[3];
}
static inline size_t rows_there(const There *t, size_t from, size_t to_row, uint32_t *to, size_t k) {
    if (!to && !t->bits && !t->bytes) return k + (from < to_row ? to_row - from : 0);
    if (!t->bits && !t->bytes) { for (; from < to_row; from++) to[k++] = (uint32_t)from; return k; }
    for (; from < to_row; from++) { if (to) to[k] = (uint32_t)from; k += (size_t)is_there(t, from); }
    return k;
}
// `like` where the longest text that may be anywhere, `x` of `len` bytes, is looked for in all rows at once.
static inline __attribute__((always_inline)) size_t like_far(const Texts *s, int width, const Like *l, const uint8_t *x, size_t len, int not, const There *t, size_t n, uint32_t *to) {
    #define PLACE(j) (width == 4 ? (uint64_t)((const uint32_t *)s->at)[j] : (uint64_t)((const int64_t *)s->at)[j])
    const int sure = l->k == 1 && l->before && l->after;
    size_t k = 0, i = 0, done = 0;
    if (PLACE(n) == PLACE(0)) return not ? rows_there(t, 0, n, to, 0) : 0;
    const uint8_t *p = s->text + PLACE(0), *end = s->text + PLACE(n);
    while ((p = seek(p, end, end, x, len))) {
        const uint64_t at = (uint64_t)(p - s->text);
        while (PLACE(i + 1) <= at) i++;
        const uint8_t *next = s->text + PLACE(i + 1);
        // It may begin in one row and end in another.
        if (p + len <= next && is_there(t, i) && (sure || like_fits(l, s->text + PLACE(i), (size_t)(PLACE(i + 1) - PLACE(i)), end))) {
            if (not) { k = rows_there(t, done, i, to, k); done = i + 1; } else { if (to) to[k] = (uint32_t)i; k++; }
        }
        p = next;
    }
    #undef PLACE
    return not ? rows_there(t, done, n, to, k) : k;
}
// The same as `same_texts` for a pattern.
static size_t like(const Texts *s, const Like *l, int not, const There *t, const uint32_t *pick, size_t n, uint32_t *to) {
    size_t k = 0, m;
    if (pick) {
        // Where the last row wanted ends.
        const uint8_t *safe = !n || s->width == 16 ? NULL : s->text + (s->width == 4 ? (uint64_t)((const uint32_t *)s->at)[pick[n - 1] + 1] : (uint64_t)((const int64_t *)s->at)[pick[n - 1] + 1]);
        for (size_t i = 0; i < n; i++) {
            size_t j = pick[i];
            if (to) to[k] = pick[i];
            if (is_there(t, j)) { const uint8_t *p = text_at(s, j, &m); k += (size_t)(like_fits(l, p, m, safe) != not); }
        }
        return k;
    }
    if (s->width != 16) {
        const uint8_t *x = l->x, *far = NULL;
        size_t len = 0;
        for (size_t i = 0; i < l->k; x += l->len[i++]) if ((i || l->before) && (i + 1 < l->k || l->after) && l->len[i] > len) { far = x; len = l->len[i]; }
        if (far) return s->width == 4 ? like_far(s, 4, l, far, len, not, t, n, to) : like_far(s, 8, l, far, len, not, t, n, to);
    }
    // One text that all begin with, of up to 8 bytes: compared as one number where there are 8 to read.
    const size_t len = l->len[0];
    const int quick = s->width != 16 && l->k == 1 && !l->before && l->after && len <= 8;
    const uint64_t end = !quick ? 0 : s->width == 4 ? ((const uint32_t *)s->at)[n] : (uint64_t)((const int64_t *)s->at)[n];
    uint64_t want = 0, mask = len >= 8 ? ~(uint64_t)0 : ((uint64_t)1 << 8 * len) - 1;
    if (quick) memcpy(&want, l->x, len);
    for (size_t from = 0; from < n; from += 64) {
        size_t c = n - from < 64 ? n - from : 64;
        uint64_t ok = there_from(t, from, c), is = 0;
        if (c < 64) ok &= ((uint64_t)1 << c) - 1;
        for (uint64_t y = ok; y; y &= y - 1) {
            int i = __builtin_ctzll(y);
            const uint8_t *p = text_at(s, from + (size_t)i, &m);
            uint64_t w;
            int yes;
            if (quick && (uint64_t)(p - s->text) + 8 <= end) { memcpy(&w, p, 8); yes = m >= len && (w & mask) == want; } else yes = like_fits(l, p, m, NULL);
            is |= (uint64_t)yes << i;
        }
        if (not) is = ok & ~is;
        if (is) k = add_rows(is, from, to, k);
    }
    return k;
}
// The rows whose text, by its first 8 bytes, does not come after the 8 bytes `x`, or with `not` not before them. Zeros stand for the bytes a
// shorter one lacks.
static size_t up_to(const Texts *s, const uint8_t *x, int not, const There *t, const uint32_t *pick, size_t n, uint32_t *to) {
    const size_t last = pick ? pick[n - 1] + (size_t)1 : n;
    const uint64_t end = s->width == 4 ? ((const uint32_t *)s->at)[last] : s->width == 8 ? (uint64_t)((const int64_t *)s->at)[last] : 0;
    uint64_t bar;
    size_t k = 0, m;
    memcpy(&bar, x, 8);
    bar = __builtin_bswap64(bar);
    for (size_t i = 0; i < n; i++) {
        const size_t j = pick ? pick[i] : i;
        const uint8_t *p = text_at(s, j, &m);
        uint64_t w = 0;
        if (m >= 8 || s->width == 16 || (uint64_t)(p - s->text) + 8 <= end) { memcpy(&w, p, 8); w = __builtin_bswap64(w); if (m < 8) w = m ? w >> (64 - 8 * m) << (64 - 8 * m) : 0; }
        else for (size_t b = 0; b < m; b++) w |= (uint64_t)p[b] << (56 - 8 * b);
        if (to) to[k] = (uint32_t)j;
        k += (size_t)((not ? w >= bar : w <= bar) & is_there(t, j));
    }
    return k;
}
// `how` has 1 if anything may come before, 2 if after, and 4 for the rows that do not fit; or 8 for `up_to`.
int64_t monodons_like(int width, const void *at, const uint8_t *text, const void *const *more, const uint8_t *x, const uint32_t *len, size_t parts, uint32_t how, const uint8_t *bits, int64_t bit, const uint32_t *pick, size_t n, uint32_t *to) {
    if (!parts) return -1;
    Texts s = {width, at, text, more};
    Like l = {x, len, parts, (int)(how & 1), (int)(how >> 1 & 1)};
    There t = {bits, bit, NULL};
    if (how & 8) return (int64_t)up_to(&s, x, (int)(how >> 2 & 1), &t, pick, n, to);
    return (int64_t)like(&s, &l, (int)(how >> 2 & 1), &t, pick, n, to);
}
// Adds up the whole numbers `q[i * step] + base` at the width they have: `to` holds how many there are, the two halves of
// their sum, the least and the greatest, and goes on from what it says. `what` asks for the sum with 1 and for the ends
// with 2. A number counts if its bit from `bit` on is set in `bits`, or its byte is 1 in `bytes`, where these are given.
#define FOLD_AS(T, SUM, LEAST, MOST) { \
    const T *p = (const T *)q + from * step; \
    T lo = MOST, hi = LEAST; \
    if (what & 1 && sizeof(T) < 8) { \
        SUM s = 0; \
        if (ok) for (size_t i = 0; i < k; i++) s += (SUM)p[i * step] & -(SUM)ok[i]; else for (size_t i = 0; i < k; i++) s += (SUM)p[i * step]; \
        sum += s; \
    } else if (what & 1) { \
        int64_t low = 0, high = 0;                         /* halves of 32 bits, which cannot overflow */ \
        if (ok) for (size_t i = 0; i < k; i++) { T v = p[i * step] & -(T)ok[i]; low += (int64_t)(v & (T)0xFFFFFFFF); high += (int64_t)(v >> (sizeof(T) * 4)); } \
        else for (size_t i = 0; i < k; i++) { T v = p[i * step]; low += (int64_t)(v & (T)0xFFFFFFFF); high += (int64_t)(v >> (sizeof(T) * 4)); } \
        sum += (__int128)high * 4294967296 + low; \
    } \
    if (what & 2) { \
        if (ok) for (size_t i = 0; i < k; i++) { T v = p[i * step], a = ok[i] ? v : MOST, b = ok[i] ? v : LEAST; lo = a < lo ? a : lo; hi = b > hi ? b : hi; } \
        else for (size_t i = 0; i < k; i++) { T v = p[i * step]; lo = v < lo ? v : lo; hi = v > hi ? v : hi; } \
        if (there) { __int128 a = (__int128)lo + base, b = (__int128)hi + base; if (a < to[3]) to[3] = (int64_t)a; if (b > to[4]) to[4] = (int64_t)b; } \
    } \
}
void monodons_fold(const void *q, int width, int sign, size_t step, int64_t base, const uint8_t *bits, int64_t bit, const uint8_t *bytes, uint32_t what, int64_t *to, size_t n) {
    uint8_t some[1024];
    int64_t count = 0;
    __int128 sum = 0;
    for (size_t from = 0; from < n; from += 1024) {
        size_t k = n - from < 1024 ? n - from : 1024;
        const uint8_t *ok = bytes ? bytes + from : bits ? some : NULL;
        if (bits) for (size_t i = 0; i < k; i++) { size_t j = (size_t)bit + from + i; some[i] = bits[j >> 3] >> (j & 7) & 1; }
        int64_t there = (int64_t)k;
        if (ok) { there = 0; for (size_t i = 0; i < k; i++) there += ok[i]; }
        count += there;
        if (width == 1) { if (sign) FOLD_AS(int8_t, int32_t, INT8_MIN, INT8_MAX) else FOLD_AS(uint8_t, int32_t, 0, UINT8_MAX) }
        else if (width == 2) { if (sign) FOLD_AS(int16_t, int32_t, INT16_MIN, INT16_MAX) else FOLD_AS(uint16_t, int32_t, 0, UINT16_MAX) }
        else if (width == 4) { if (sign) FOLD_AS(int32_t, int64_t, INT32_MIN, INT32_MAX) else FOLD_AS(uint32_t, int64_t, 0, UINT32_MAX) }
        else if (sign) FOLD_AS(int64_t, int64_t, INT64_MIN, INT64_MAX) else FOLD_AS(uint64_t, int64_t, 0, UINT64_MAX)
    }
    sum += (__int128)base * count + (((__int128)to[2] * 4294967296 * 4294967296) + (uint64_t)to[1]);
    to[0] += count; to[1] = (int64_t)(uint64_t)sum; to[2] = (int64_t)(sum >> 64);
}
// The same for numbers as `monodons_mem_get_i64` reads them, with a byte each at `ok` unless that is 0. Returns 0 when they
// cannot be looked at where they are.
uint32_t monodons_mem_fold(uint64_t id, uint64_t at, uint32_t w, int64_t base, uint64_t ok, uint64_t n, uint32_t what, int64_t *to, size_t five) {
    if (!w || !n || five < 5 || mem(id)->dir) return 0;
    const void *q = find(id, at, n * w);
    const uint8_t *bytes = ok ? find(id, ok, n) : NULL;
    if (!q || (ok && !bytes)) return 0;
    monodons_fold(q, (int)w, 0, 1, base, NULL, 0, bytes, what, to, n);
    return 1;
}
// Adds the floats of 4 or 8 bytes that have a value to the one whose bits are `to[1]`, and how many those are to `to[0]`. That is row
// after row, as another order can change the last digits. With `loose` the order is free, and sixteen sums take turns.
#define LANES 16
static double add_block(const double *v, size_t n, double *lane) {
    size_t i = 0;
    for (; i + LANES <= n; i += LANES) for (size_t j = 0; j < LANES; j++) lane[j] += v[i + j];
    double rest = 0;
    for (; i < n; i++) rest += v[i];
    return rest;
}
void monodons_add_reals(const void *q, int width, const uint8_t *bits, int64_t bit, const uint8_t *bytes, int loose, int64_t *to, size_t n) {
    double was, sum, lane[LANES] = {0}, own[1024];
    int64_t count = 0;
    memcpy(&was, &to[1], 8);
    sum = was;
    for (size_t from = 0; from < n; from += 1024) {
        const size_t m = n - from < 1024 ? n - from : 1024;
        const double *v = own;
        if (width == 4) { const float *p = (const float *)q + from; for (size_t i = 0; i < m; i++) own[i] = p[i]; }
        else if (bits || bytes) memcpy(own, (const double *)q + from, m * 8);
        else v = (const double *)q + from;
        if (bits || bytes) {
            // What lies under a NULL can be anything.
            for (size_t i = 0; i < m; i++) {
                const size_t j = from + i, b = (size_t)bit + j;
                const uint64_t is = bytes ? bytes[j] != 0 : bits[b >> 3] >> (b & 7) & 1;
                uint64_t x;
                memcpy(&x, &own[i], 8);
                x &= 0 - is;
                memcpy(&own[i], &x, 8);
                count += (int64_t)is;
            }
        } else count += (int64_t)m;
        if (loose) sum += add_block(v, m, lane); else for (size_t i = 0; i < m; i++) sum += v[i];
    }
    if (loose) {
        for (size_t j = 0; j < LANES; j++) sum += lane[j];
        // Sums that went past the largest float in some order may not have in the usual one.
        if (!(sum - sum == 0)) { monodons_add_reals(q, width, bits, bit, bytes, 0, to, n); return; }
    }
    to[0] += count;
    memcpy(&to[1], &sum, 8);
}
// For the first `n` floats of a stored column, with a byte each at `ok` unless that is 0. Returns 0 when they cannot be looked at where they are.
uint32_t monodons_mem_add_reals(uint64_t id, uint64_t at, uint64_t ok, uint64_t n, uint32_t loose, int64_t *to, size_t two) {
    if (!n || two < 2 || mem(id)->dir) return 0;
    const void *q = find(id, at, n * 8);
    const uint8_t *bytes = ok ? find(id, ok, n) : NULL;
    if (!q || (ok && !bytes)) return 0;
    monodons_add_reals(q, 8, NULL, 0, bytes, (int)loose, to, n);
    return 1;
}
// What quantiles look for among numbers: how many there are goes to `tell[0]`, how many are below `lo` to `tell[1]`, and those up to `hi`
// go to `to`, 8 bytes each. Begins with row `tell[2]` and says there how far it got, which is less than `n` rows when `to` is full.
// `flip` has the uppermost bit where numbers have no sign, which `lo` and `hi` are then without. Floats have `lo` and `hi` as `within_real`.
// So few are between them that rows are looked at sixteen at a time first; compilers make of eight at once what the processor has.
typedef double Reals8 __attribute__((vector_size(64)));
typedef int64_t Longs8 __attribute__((vector_size(64)));
#define LONGS(T) static inline Longs8 longs_##T(const T *p, size_t step) { \
    typedef T Few __attribute__((vector_size(8 * sizeof(T)))); \
    Few x; \
    if (step == 1) memcpy(&x, p, sizeof x); else x = (Few){p[0], p[step], p[2 * step], p[3 * step], p[4 * step], p[5 * step], p[6 * step], p[7 * step]}; \
    return __builtin_convertvector(x, Longs8); \
}
LONGS(int8_t) LONGS(uint8_t) LONGS(int16_t) LONGS(uint16_t) LONGS(int32_t) LONGS(uint32_t) LONGS(int64_t)
static inline Reals8 reals_double(const double *p) { Reals8 x; memcpy(&x, p, sizeof x); return x; }
static inline Reals8 reals_float(const float *p) { typedef float Few __attribute__((vector_size(32))); Few x; memcpy(&x, p, sizeof x); return __builtin_convertvector(x, Reals8); }
static inline uint64_t bits_in(double v) { uint64_t b; memcpy(&b, &v, 8); return b; }
// `ONE` and `EIGHT` are what comes from row `j` on. Of either, `LOW` says whether it is below, and `IN` or `IN8` if it is between.
#define BELT(T, V, V8, ONE, EIGHT, LOW, IN, IN8, WORD) { \
    const T *p = q; \
    Longs8 low = {0}; \
    for (size_t m; i < n && room - k >= 16; i += m) { \
        m = n - i < 16 ? n - i : 16; \
        const uint64_t all = ((uint64_t)1 << m) - 1, is = t ? there_from(t, i, m) & all : all; \
        there += __builtin_popcountll(is); \
        if (is == 0xFFFF) { \
            Longs8 some = {0}; \
            for (size_t j = i; j < i + 16; j += 8) { const V8 v = EIGHT; const Longs8 l = LOW; low -= l; some |= IN8; } \
            if (some[0] | some[1] | some[2] | some[3] | some[4] | some[5] | some[6] | some[7]) for (size_t j = i; j < i + 16; j++) { const V v = ONE; to[k] = WORD; k += (size_t)(IN); } \
        } else for (size_t j = i; j < i + m; j++) if (is >> (j - i) & 1) { const V v = ONE; below += LOW; to[k] = WORD; k += (size_t)(IN); } \
    } \
    for (int j = 0; j < 8; j++) below += low[j]; \
}
#define BELT_STEP(T, STEP) BELT(T, int64_t, Longs8, ((int64_t)p[j * STEP] + base) ^ flip, (longs_##T(p + j * STEP, STEP) + base) ^ flip, v < lo, (v >= lo) & (v <= hi), ~l & (v <= hi), (uint64_t)(v ^ flip))
#define BELT_INTS(T) { if (step == 1) BELT_STEP(T, 1) else BELT_STEP(T, 2) }
#define BELT_REALS(T) { if (nan) BELT(T, double, Reals8, p[j], reals_##T(p + j), v < a, !(v < a), ~l, bits_in(v)) else BELT(T, double, Reals8, p[j], reals_##T(p + j), v < a, (v >= a) & (v <= d), ~l & (v <= d), bits_in(v)) }
int64_t monodons_belt(const void *q, int real, int width, int sign, size_t step, int64_t base, int64_t flip, const uint8_t *bits, int64_t bit, const uint8_t *bytes, int64_t lo, int64_t hi, size_t n, uint64_t *to, size_t room, int64_t *tell) {
    const There has = {bits, bit, bytes}, *t = bits || bytes ? &has : NULL;
    size_t k = 0, i = (size_t)tell[2];
    int64_t there = 0, below = 0;
    if (real) {
        // Up to the greatest word there is means up to NaN, which nothing is above.
        const int64_t end = 0x7FF0000000000000, start = -end - 1;
        const int nan = hi > end;
        const double a = real_of(lo < start ? start : lo), d = real_of(nan ? end : hi);
        if (width == 4) BELT_REALS(float) else BELT_REALS(double)
    } else if (width == 1) { if (sign) BELT_INTS(int8_t) else BELT_INTS(uint8_t) }
    else if (width == 2) { if (sign) BELT_INTS(int16_t) else BELT_INTS(uint16_t) }
    else if (width == 4) { if (sign) BELT_INTS(int32_t) else BELT_INTS(uint32_t) }
    else BELT_INTS(int64_t)
    tell[0] += there;
    tell[1] += below;
    tell[2] = (int64_t)i;
    return (int64_t)k;
}
// For the first `n` numbers of a stored column, with a byte each at `ok` unless that is 0. Returns -1 when they cannot be looked at where they are.
int64_t monodons_mem_belt(uint64_t id, uint64_t at, uint64_t ok, uint64_t n, uint32_t real, uint32_t w, int64_t base, int64_t flip, int64_t lo, int64_t hi, uint64_t *to, size_t room, int64_t *tell, size_t three) {
    if (!n || !w || room < 16 || three < 3 || mem(id)->dir) return -1;
    const void *q = find(id, at, n * w);
    const uint8_t *bytes = ok ? find(id, ok, n) : NULL;
    if (!q || (ok && !bytes)) return -1;
    return monodons_belt(q, (int)real, (int)w, 0, 1, base, flip, NULL, 0, bytes, lo, hi, n, to, room, tell);
}
// `within` for the first `n` numbers as `monodons_mem_get_i64` reads them, or the rows `pick`, with a byte each at `ok` unless
// that is 0. With no room in `to` it only counts them. Returns -1 when they cannot be looked at where they are.
int64_t monodons_mem_within(uint64_t id, uint64_t at, uint32_t w, int64_t base, uint64_t ok, uint64_t n, int64_t lo, int64_t hi, uint32_t not, const uint32_t *pick, size_t m, uint32_t *to, size_t room) {
    if (!n || (room && room < (m ? m : n)) || mem(id)->dir) return -1;
    if (!room) to = NULL;
    const void *q = w ? find(id, at, n * w) : NULL;
    There t = {NULL, 0, ok ? find(id, ok, n) : NULL};
    if ((w && !q) || (ok && !t.bytes)) return -1;
    if (!w) {                                          // each is one more than the last
        const __int128 a = (__int128)lo - base, b = (__int128)hi - base;
        size_t k = 0, from = 0, end = m ? m : n;
        if (!m && !not) { if (a > 0) from = a < (__int128)n ? (size_t)a : n; if (b < (__int128)n - 1) end = b < 0 ? 0 : (size_t)b + 1; }
        for (size_t i = from; i < end; i++) { size_t j = m ? pick[i] : i; if (to) to[k] = (uint32_t)j; k += (((__int128)j >= a && (__int128)j <= b) != (int)not) && (!ok || t.bytes[j]); }
        return (int64_t)k;
    }
    return (int64_t)within(q, (int)w, 0, 1, (__int128)lo - base, (__int128)hi - base, (int)not, &t, m ? pick : NULL, m ? m : n, to);
}
// The first `n` texts, whose places are at `at` and count from `text` on. Returns 0 when they cannot be looked at where they are.
static int texts_of(uint64_t id, uint64_t at, uint64_t text, uint64_t ok, uint64_t n, Texts *s, There *t) {
    static const uint8_t none[1];
    if (!n || mem(id)->dir) return 0;
    const uint32_t *o = (const uint32_t *)find(id, at, (n + 1) * 4);
    *t = (There){NULL, 0, ok ? find(id, ok, n) : NULL};
    if (!o || (ok && !t->bytes)) return 0;
    const uint8_t *b = o[n] > o[0] ? find(id, text + o[0], o[n] - o[0]) : none;
    if (!b) return 0;
    *s = (Texts){4, o, b - (o[n] > o[0] ? o[0] : 0), NULL};
    return 1;
}

// ---------------------------------------------------------------- which rows may have a text

// Behind the parts of a column of texts that is a key there can be a sieve: for every `rows` rows so many blocks of 256 bits, in which each of
// their texts sets 8 bits of one block. A text whose bits are not all set is in none of these rows; with 16 bits for each row, one in a thousand
// seems to be there and is not. Word 13 of the column's head says how far behind it the sieve begins, or 0. It has a head of its own, with a
// check, so that it is believed before anything of the column is read: how many rows there are, 256, that distance once more, `rows` and `blocks`.
#define SIFTED 13
#define SIEVE 256
typedef struct { uint64_t n, rows, blocks; const uint32_t *bits; } Sieve;
static uint64_t sieve_blocks(uint64_t rows) { return (rows + 15) / 16; }
uint64_t monodons_mem_sieve_len(uint64_t n, uint64_t rows) { return 128 + (n + rows - 1) / rows * sieve_blocks(rows) * 32; }
// Every byte counts: which ones of a key tell it from others is anybody's guess.
static inline uint64_t text_hash(const uint8_t *s, uint32_t len) {
    const uint64_t k = 0x9E3779B97F4A7C15u;
    uint64_t h = (len + 1) * 0xD6E8FEB86659FD93u, w = 0;
    uint32_t i = 0;
    for (; i + 8 <= len; i += 8) { memcpy(&w, s + i, 8); h = (h ^ w) * k; h ^= h >> 32; }
    if (i < len) {
        w = 0;
        if (len >= 8) memcpy(&w, s + len - 8, 8); else for (uint32_t j = i; j < len; j++) w = w << 8 | s[j];
        h = (h ^ w) * k; h ^= h >> 32;
    }
    h *= 0xBF58476D1CE4E5B9u;
    return h ^ h >> 32;
}
static const uint32_t SALT[8] = {0x47b6137bu, 0x44974d91u, 0x8824ad5bu, 0xa2b7289du, 0x705495c7u, 0x2df1424bu, 0x9efc4947u, 0x5c6bfb31u};
static inline uint64_t sieve_block(const Sieve *v, uint64_t piece, uint64_t h) { return (piece * v->blocks + ((h >> 32) * v->blocks >> 32)) * 8; }
static inline int may_have(const Sieve *v, uint64_t piece, uint64_t h) {
    const uint32_t *b = v->bits + sieve_block(v, piece, h);
    uint32_t miss = 0;
    for (int i = 0; i < 8; i++) miss |= ~b[i] & (uint32_t)1 << ((uint32_t)h * SALT[i] >> 27);
    return !miss;
}
uint32_t monodons_mem_sound(uint64_t id, uint64_t at);
// The sieve of the column at `col`, if it has one that can be believed.
static int sieve_of(uint64_t id, uint64_t col, Sieve *v) {
    if (mem(id)->dir) return 0;
    const uint8_t *p = find(id, col, 128);
    uint64_t far = p ? word(p, SIFTED) : 0;
    if (!far || far % 8 || monodons_mem_sound(id, col + far) != 1 || !(p = find(id, col + far, 128))) return 0;
    *v = (Sieve){word(p, 0), word(p, 3), word(p, 4), NULL};
    if (word(p, 1) != SIEVE || word(p, 2) != far || !v->rows || v->blocks != sieve_blocks(v->rows) || v->n > UINT32_MAX || !(p = find(id, col + far, monodons_mem_sieve_len(v->n, v->rows)))) return 0;
    v->bits = (const uint32_t *)(p + 128);
    return 1;
}
// Makes the sieve of a column of `n` texts one after another, the parts of which end `far` behind its head, where there is room for it.
void monodons_mem_sieve(uint64_t id, uint64_t col, uint64_t far, uint64_t rows) {
    uint8_t *p = find(id, col, far), *q;
    int64_t h[16];
    if (!p) return;
    memcpy(h, p, sizeof h);
    const uint64_t n = (uint64_t)h[0], len = monodons_mem_sieve_len(n, rows);
    if (h[1] || h[4] || h[7] || h[10] || (uint64_t)h[11] != n + 1 || !(q = find(id, col + far, len))) return;
    const uint8_t *ok = h[2] ? p + 128 : NULL, *s = p + 128 + ((uint64_t)h[2] + 7) / 8 * 8;
    const uint32_t *o = (const uint32_t *)(s + ((uint64_t)h[3] + 7) / 8 * 8);
    uint32_t *bits = (uint32_t *)(q + 128);
    const Sieve v = {n, rows, sieve_blocks(rows), bits};
    for (uint64_t i = 0; i < n; i++) {
        if (ok && !ok[i]) continue;
        uint64_t x = text_hash(s + o[i], o[i + 1] - o[i]);
        uint32_t *b = bits + sieve_block(&v, i / rows, x);
        for (int j = 0; j < 8; j++) b[j] |= (uint32_t)1 << ((uint32_t)x * SALT[j] >> 27);
    }
    const uint64_t head[5] = {n, SIEVE, far, rows, v.blocks};
    memcpy(q, head, sizeof head);
    monodons_mem_seal(id, col + far, len);
    memcpy(p + SIFTED * 8, &far, 8);
}
// Copies such a column, `len` bytes long, with a sieve behind it, and returns where it is, or all ones.
uint64_t monodons_mem_copy_sifted(uint64_t id, uint64_t at, uint64_t len, uint64_t to, uint64_t rows) {
    const uint8_t *p = find(id, at, len);
    if (!p) return UINT64_MAX;
    uint64_t r = monodons_mem_block(to, len + monodons_mem_sieve_len(word(p, 0), rows));
    uint8_t *q = r == UINT64_MAX ? NULL : find(to, r, len);
    if (!q) return UINT64_MAX;
    memcpy(q, p, len);
    monodons_mem_sieve(to, r, len, rows);
    return r;
}
// How many rows of the column at `col` lie among those that may have one of the `k` texts that lie side by side in `x`, or all ones without a sieve.
uint64_t monodons_mem_sift(uint64_t id, uint64_t col, const uint8_t *x, size_t all, const uint32_t *lens, size_t k) {
    Sieve v;
    uint64_t h[64], left = 0;
    (void)all;
    if (!k || k > 64 || !sieve_of(id, col, &v)) return UINT64_MAX;
    for (size_t i = 0; i < k; x += lens[i++]) h[i] = text_hash(x, lens[i]);
    for (uint64_t p = 0; p * v.rows < v.n; p++) for (size_t i = 0; i < k; i++) if (may_have(&v, p, h[i])) { left += v.n - p * v.rows < v.rows ? v.n - p * v.rows : v.rows; break; }
    return left;
}

// Which texts are one of `k`, 64 at most, that lie side by side in `x` and have the lengths `lens`. The length and the last 8 bytes
// lead to the few that a text can be.
static size_t texts_in(const Texts *s, const uint8_t *x, const uint32_t *lens, size_t k, const There *t, const uint32_t *pick, size_t n, uint32_t *to) {
    #define SPOT(w, l) ((((w) ^ (uint64_t)(l) * 0x9E3779B97F4A7C15u) * 0xD6E8FEB86659FD93u) >> 54)
    uint8_t first[1024] = {0}, next[65];
    const uint8_t *at[65];
    for (size_t i = 0; i < k; x += lens[i++]) {
        uint64_t w = 0;
        uint32_t l = lens[i];
        if (l) memcpy(&w, l < 8 ? x : x + l - 8, l < 8 ? l : 8);
        uint8_t *f = &first[SPOT(w, l)];
        at[i + 1] = x; next[i + 1] = *f; *f = (uint8_t)(i + 1);
    }
    const uint32_t *o = (const uint32_t *)s->at;
    size_t m = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t j = pick ? pick[i] : (uint32_t)i, end = o[j + 1], l = end - o[j];
        uint64_t w = 0;
        // What lies before the first text may not be there to read.
        if (end - o[0] >= 8) { memcpy(&w, s->text + end - 8, 8); if (l < 8) w = l ? w >> (64 - 8 * l) : 0; } else if (l) memcpy(&w, s->text + o[j], l);
        for (uint8_t c = first[SPOT(w, l)]; c; c = next[c]) if (lens[c - 1] == l && (!l || !memcmp(at[c], s->text + o[j], l))) { to[m] = j; m += (size_t)is_there(t, j); break; }
    }
    #undef SPOT
    return m;
}
// The same for `n` rows from `from` on of a column with a sieve: only those are looked at that may have one of the texts.
static int64_t by_pieces(uint64_t id, const Sieve *v, uint64_t from, uint64_t at, uint64_t text, uint64_t ok, uint64_t n, const uint8_t *x, const uint32_t *lens, size_t k, uint32_t *to) {
    uint64_t h[64], end = from + n;
    const uint8_t *y = x, *z = x;
    size_t found = 0;
    if (end > v->n) return -1;
    for (size_t i = 0; i < k; y += lens[i++]) h[i] = text_hash(y, lens[i]);
    for (uint64_t p = from / v->rows; p * v->rows < end; p++) {
        size_t some = 0, i = 0, only = 0;
        for (y = x; i < k; y += lens[i++]) if (may_have(v, p, h[i]) && !some++) { only = i; z = y; }
        if (!some) continue;
        uint64_t a = p * v->rows > from ? p * v->rows - from : 0, b = ((p + 1) * v->rows < end ? (p + 1) * v->rows : end) - from;
        Texts s;
        There t;
        if (!texts_of(id, at + a * 4, text, ok ? ok + a : 0, b - a, &s, &t)) return -1;
        uint32_t *here = to ? to + found : NULL;
        size_t m = some == 1 ? same_texts(&s, z, lens[only], 0, &t, NULL, b - a, here) : texts_in(&s, x, lens, k, &t, NULL, b - a, here);
        if (a && here) for (size_t j = 0; j < m; j++) here[j] += (uint32_t)a;
        found += m;
    }
    return (int64_t)found;
}
int64_t monodons_mem_same_texts(uint64_t id, uint64_t col, uint64_t from, uint64_t at, uint64_t text, uint64_t ok, uint64_t n, const uint8_t *x, size_t len, uint32_t not, const uint32_t *pick, size_t m, uint32_t *to, size_t room) {
    Texts s;
    There t;
    Sieve v;
    if ((room && room < (m ? m : n)) || len > UINT32_MAX) return -1;
    const uint32_t l = (uint32_t)len;
    if (!not && !m && n && sieve_of(id, col, &v)) return by_pieces(id, &v, from, at, text, ok, n, x, &l, 1, room ? to : NULL);
    if (!texts_of(id, at, text, ok, n, &s, &t)) return -1;
    return (int64_t)same_texts(&s, x, len, (int)not, &t, m ? pick : NULL, m ? m : n, room ? to : NULL);
}
int64_t monodons_mem_texts_in(uint64_t id, uint64_t col, uint64_t from, uint64_t at, uint64_t text, uint64_t ok, uint64_t n, const uint8_t *x, size_t all, const uint32_t *lens, size_t k, const uint32_t *pick, size_t m, uint32_t *to, size_t room) {
    Texts s;
    There t;
    Sieve v;
    (void)all;
    if (room < (m ? m : n) || k > 64) return -1;
    if (!m && n && k && sieve_of(id, col, &v)) return by_pieces(id, &v, from, at, text, ok, n, x, lens, k, to);
    if (!texts_of(id, at, text, ok, n, &s, &t) || s.width != 4) return -1;
    return (int64_t)texts_in(&s, x, lens, k, &t, m ? pick : NULL, m ? m : n, to);
}
// Which of the first `n` rows of a column of texts with a sieve have one of the texts of `b` that the places `off` lie between: `rows` gets them, those with the same
// text in order. Returns how many, or all ones without a sieve or when there is no room for all.
uint64_t monodons_mem_texts_meet(uint64_t id, uint64_t col, uint64_t at, uint64_t text, uint64_t ok, uint64_t n, const uint32_t *off, size_t noff, const uint8_t *b, size_t nb, uint32_t *rows, size_t room) {
    Sieve v;
    size_t k = noff ? noff - 1 : 0, found = 0;
    if (!k || off[k] > nb || !sieve_of(id, col, &v) || n > v.n || v.rows > 65536) return UINT64_MAX;
    uint64_t *h = malloc(k * 8);
    uint32_t *some = malloc(v.rows * 4);
    for (size_t i = 0; h && some && i < k; i++) h[i] = text_hash(b + off[i], off[i + 1] - off[i]);
    int bad = !h || !some;
    for (uint64_t p = 0; !bad && p * v.rows < n; p++) for (size_t i = 0; i < k; i++) {
        if (!may_have(&v, p, h[i])) continue;
        uint64_t a = p * v.rows, m = n - a < v.rows ? n - a : v.rows;
        Texts s;
        There t;
        if (!texts_of(id, at + a * 4, text, ok ? ok + a : 0, m, &s, &t)) { bad = 1; break; }
        size_t got = same_texts(&s, b + off[i], off[i + 1] - off[i], 0, &t, NULL, m, some);
        if (found + got > room) { bad = 1; break; }
        for (size_t j = 0; j < got; j++) rows[found++] = some[j] + (uint32_t)a;
    }
    free(h);
    free(some);
    return bad ? UINT64_MAX : found;
}
int64_t monodons_mem_like(uint64_t id, uint64_t at, uint64_t text, uint64_t ok, uint64_t n, const uint8_t *x, size_t all, const uint32_t *len, size_t parts, uint32_t how, const uint32_t *pick, size_t m, uint32_t *to, size_t room) {
    Texts s;
    There t;
    (void)all;
    if ((room && room < (m ? m : n)) || !parts || !texts_of(id, at, text, ok, n, &s, &t)) return -1;
    if (how & 8) return (int64_t)up_to(&s, x, (int)(how >> 2 & 1), &t, m ? pick : NULL, m ? m : n, room ? to : NULL);
    Like l = {x, len, parts, (int)(how & 1), (int)(how >> 1 & 1)};
    return (int64_t)like(&s, &l, (int)(how >> 2 & 1), &t, m ? pick : NULL, m ? m : n, room ? to : NULL);
}
// Copies `len` bytes to the end of another store and returns where they start.
uint64_t monodons_mem_copy(uint64_t from, uint64_t at, uint64_t len, uint64_t to) {
    uint64_t r = monodons_mem_block(to, len);
    if (r == UINT64_MAX) return r;
    uint8_t *a = find(from, at, len);
    if (a && len) monodons_mem_put(to, r, a, len);
    return r;
}
#ifdef __wasm__
uint64_t monodons_mem_cores(void) { return 1; }
uint64_t monodons_mem_long(void) { return 53; }
uint64_t monodons_mem_ram(void) { return 256ull * 1024 * 1024; }
void monodons_mem_rest(uint64_t us) { (void)us; }
void monodons_mem_nap(void) {}
#else
// What Linux's control groups allow this process. Up to two numbers from a file; "max" means no limit and gives 0.
static int numbers_in(const char *path, long long v[2]) {
    FILE *f = fopen(path, "r");
    v[0] = v[1] = 0;
    if (!f) return 0;
    int n = fscanf(f, "%lld %lld", &v[0], &v[1]);
    fclose(f);
    return n > 0;
}
static uint64_t least(uint64_t a, uint64_t b) { return !a || (b && b < a) ? b : a; }
// The least number of a control group and all those around it, or 0. Version 2 has one tree of them, where `kind` is empty, and
// version 1 one for each kind. A container mostly sees its own group as the outermost one, whatever /proc says its name is.
static uint64_t allowed(const char *kind, uint64_t (*in)(const char *dir)) {
    char line[4096], dir[4400];
    int k = snprintf(dir, sizeof dir, "/sys/fs/cgroup%s%s", *kind ? "/" : "", kind);
    uint64_t best = in(dir);
    FILE *f = fopen("/proc/self/cgroup", "r");
    while (f && fgets(line, sizeof line, f)) {
        // "4:cpu,cpuacct:/a/b", or "0::/a/b" in version 2.
        char *kinds = strchr(line, ':'), *path = kinds ? strchr(kinds + 1, ':') : NULL;
        if (!path) continue;
        *path++ = 0;
        path[strcspn(path, "\n")] = 0;
        int mine = !*kind && !kinds[1];
        for (char *at = kinds + 1; *kind && at; at = strchr(at, ',') ? strchr(at, ',') + 1 : NULL) mine |= strcspn(at, ",") == strlen(kind) && !strncmp(at, kind, strlen(kind));
        if (!mine || strstr(path, "..") || strlen(path) + (size_t)k >= sizeof dir) continue;
        strcpy(dir + k, path);
        for (char *end; (end = strrchr(dir + k, '/')); *end = 0) if (end[1]) best = least(best, in(dir));
    }
    if (f) fclose(f);
    return best;
}
static uint64_t bytes_in(const char *dir) {
    char p[4500];
    long long a[2], b[2];
    snprintf(p, sizeof p, "%s/memory.max", dir);
    numbers_in(p, a);
    snprintf(p, sizeof p, "%s/memory.limit_in_bytes", dir);
    numbers_in(p, b);
    return least(a[0] > 0 ? (uint64_t)a[0] : 0, b[0] > 0 ? (uint64_t)b[0] : 0);
}
static uint64_t cores_in(const char *dir) {
    char p[4500];
    long long a[2], b[2];
    snprintf(p, sizeof p, "%s/cpu.max", dir);
    if (!numbers_in(p, a) || a[0] <= 0 || a[1] <= 0) {
        snprintf(p, sizeof p, "%s/cpu.cfs_quota_us", dir);
        numbers_in(p, a);
        snprintf(p, sizeof p, "%s/cpu.cfs_period_us", dir);
        numbers_in(p, b);
        a[1] = b[0];
    }
    return a[0] > 0 && a[1] > 0 ? (uint64_t)((a[0] + a[1] - 1) / a[1]) : 0;
}
// What `read` finds takes a dozen files to find out and hardly ever changes, but every statement asks. So it is looked up once a second.
uint64_t monodons_mem_clock(void);
typedef struct { uint64_t at, was; } Known;
static uint64_t known(Known *k, uint64_t (*read)(void)) {
    uint64_t now = monodons_mem_clock() / 1000000000u + 1;
    if (__atomic_load_n(&k->at, __ATOMIC_ACQUIRE) != now) {
        __atomic_store_n(&k->was, read(), __ATOMIC_RELAXED);
        __atomic_store_n(&k->at, now, __ATOMIC_RELEASE);
    }
    return __atomic_load_n(&k->was, __ATOMIC_RELAXED);
}
static uint64_t find_cores(void) {
    uint64_t n = 0;
#ifdef __linux__
    n = least(allowed("", cores_in), allowed("cpu", cores_in));
    cpu_set_t set;
    if (!sched_getaffinity(0, sizeof set, &set)) n = least(n, (uint64_t)CPU_COUNT(&set));
#endif
    return n;
}
// How many processors this process may use at once, or 0 when nothing says that these are fewer than there are.
uint64_t monodons_mem_cores(void) { static Known k; return known(&k, find_cores); }
// How many bits `long double` keeps here, in which DuckDB divides some sums: 64 on x86, 113 on ARM's Linux, 53 on a Mac.
uint64_t monodons_mem_long(void) { return __LDBL_MANT_DIG__; }
static uint64_t find_ram(void) {
    uint64_t n = (uint64_t)sysconf(_SC_PHYS_PAGES) * (uint64_t)sysconf(_SC_PAGESIZE);
#ifdef __linux__
    n = least(n, least(allowed("", bytes_in), allowed("memory", bytes_in)));
#endif
    return n;
}
// The memory this process may use: the machine's, or its container's when that is less.
uint64_t monodons_mem_ram(void) { static Known k; return known(&k, find_ram); }
uint64_t monodons_mem_clock(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}
void monodons_heap_wait(void);
void monodons_mem_rest(uint64_t us) { monodons_heap_wait(); struct timespec t = {(time_t)(us / 1000000), (long)(us % 1000000) * 1000}; nanosleep(&t, NULL); }
void monodons_mem_nap(void) { monodons_heap_wait(); struct timespec t = {0, 20000}; nanosleep(&t, NULL); }
#endif

// Tables of whole-number keys that several threads make together, see src/dense.blood. What is needed next is asked for ahead, since keys lie anywhere.
enum { AHEAD = 32 };
uint64_t monodons_mem_spot64(uint64_t *xs, size_t n) { (void)n; return (uint64_t)(uintptr_t)xs; }
void monodons_mem_set_keys(uint64_t at, uint64_t words, int64_t lo, const int64_t *xs, size_t n, const uint8_t *ok, size_t nok, uint64_t from, uint64_t to) {
    uint64_t *cells = (uint64_t *)(uintptr_t)at;
    for (uint64_t i = from; i < to && i < n; i++) {
        if (i + AHEAD < to) __builtin_prefetch((void *)(uintptr_t)(at + (((uint64_t)xs[i + AHEAD] - (uint64_t)lo) >> 6) * 16), 1);
        uint64_t q = (uint64_t)xs[i] - (uint64_t)lo, b = (uint64_t)1 << (q & 63);
        // What a null has in its place may lie anywhere. Looking is cheaper than writing where keys come again.
        if ((nok && !ok[i]) || q >> 6 >= words || __atomic_load_n(cells + (q >> 6) * 2, __ATOMIC_RELAXED) & b) continue;
        __atomic_fetch_or(cells + (q >> 6) * 2, b, __ATOMIC_RELAXED);
    }
}
uint64_t monodons_mem_spot32(uint32_t *xs, size_t n) { (void)n; return (uint64_t)(uintptr_t)xs; }
// A row goes where its key comes among all, which is `key_no`.
void monodons_mem_put_rows(uint64_t at, uint64_t room, const uint64_t *cells, size_t nc, int64_t lo, const int64_t *xs, size_t n, const uint8_t *ok, size_t nok, uint64_t from, uint64_t to) {
    uint32_t *order = (uint32_t *)(uintptr_t)at;
    if (to > n) to = n;
    for (uint64_t i = from, k[AHEAD]; i < to; i += AHEAD) {
        uint64_t m = to - i < AHEAD ? to - i : AHEAD;
        for (uint64_t j = 0; j < m; j++) {
            uint64_t q = (uint64_t)xs[i + j] - (uint64_t)lo, p = (q >> 6) * 2;
            k[j] = (nok && !ok[i + j]) || p >= nc ? room : cells[p + 1] + (uint64_t)__builtin_popcountll(cells[p] & (((uint64_t)1 << (q & 63)) - 1));
            if (k[j] < room) __builtin_prefetch(order + k[j], 1);
        }
        for (uint64_t j = 0; j < m; j++) if (k[j] < room) order[k[j]] = (uint32_t)(i + j);
    }
}
// The same where keys come again: `next` says of each where its next row goes, for this thread alone.
void monodons_mem_deal_rows(uint64_t at, uint64_t room, uint32_t *next, size_t keys, const uint64_t *cells, size_t nc, int64_t lo, const int64_t *xs, size_t n, const uint8_t *ok, size_t nok, uint64_t from, uint64_t to) {
    uint32_t *order = (uint32_t *)(uintptr_t)at;
    for (uint64_t i = from; i < to && i < n; i++) {
        uint64_t q = (uint64_t)xs[i] - (uint64_t)lo, p = (q >> 6) * 2;
        if ((nok && !ok[i]) || p >= nc) continue;
        uint64_t k = cells[p + 1] + (uint64_t)__builtin_popcountll(cells[p] & (((uint64_t)1 << (q & 63)) - 1));
        if (k < keys && next[k] < room) order[next[k]++] = (uint32_t)i;
    }
}
