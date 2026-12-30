#ifndef __wasm__
// Files on this machine. A query sees each file as it was when it first opened it, even when another takes its place.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_OPEN 128                                 // files that stay open between two reads, over all queries

typedef struct Local {
    struct Local *next, *older, *newer;              // in one query; among those open and idle
    char *path;
    int fd, users, gone;
    struct stat was;
} Local;

void **monodons_web_files(uint64_t ses);                // where a session keeps its list

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static Local *oldest, *newest;
static int idle;

static struct timespec changed(const struct stat *s) {
#ifdef __APPLE__
    return s->st_mtimespec;
#else
    return s->st_mtim;
#endif
}
static int same(const struct stat *a, const struct stat *b) {
    struct timespec x = changed(a), y = changed(b);
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino && a->st_size == b->st_size && x.tv_sec == y.tv_sec && x.tv_nsec == y.tv_nsec;
}

// All of these are called with the lock held. Nobody opens, closes or looks up a file meanwhile: that can take as long as a disk or another
// machine likes, and every read of every query comes by here.
static void rest(Local *f) {
    f->newer = NULL;
    f->older = newest;
    if (newest) newest->newer = f; else oldest = f;
    newest = f;
    idle++;
}
static void wake(Local *f) {
    if (f->older) f->older->newer = f->newer; else oldest = f->newer;
    if (f->newer) f->newer->older = f->older; else newest = f->older;
    idle--;
}
// Takes the file that was idle longest off the list, for the caller to close, or returns -1.
static int take_oldest(void) {
    Local *f = oldest;
    if (!f) return -1;
    wake(f);
    int fd = f->fd;
    f->fd = -1;
    return fd;
}
// Closes and frees a file no list has any more, without the lock.
static void drop(Local *f) {
    if (f->fd >= 0) close(f->fd);
    free(f->path);
    free(f);
}

static int fails(uint8_t *err, size_t cap, const char *why) {
    size_t n = strlen(why);
    if (n > cap) n = cap;
    memcpy(err, why, n);
    return (int)n;
}

// The number in `/dev/fd/7`, a file somebody has open already, or -1.
static int number_of(const char *path) {
    const char *at = !strncmp(path, "/dev/fd/", 8) ? path + 8 : !strncmp(path, "/proc/self/fd/", 14) ? path + 14 : "";
    if (*at < '0' || *at > '9') return -1;
    char *end;
    long n = strtol(at, &end, 10);
    return *end || n > 1 << 20 ? -1 : (int)n;
}
// Opens a path. Another number does for a file that is open, which spares looking the path up.
static int open_path(const char *path) {
    int n = number_of(path), how = n < 0 ? -1 : fcntl(n, F_GETFL);
    int fd = how < 0 || (how & O_ACCMODE) == O_WRONLY ? -1 : fcntl(n, F_DUPFD_CLOEXEC, 3);
    return fd >= 0 ? fd : open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
}
// What is at a path now, compared with what it was. The path of an open file may stand for itself and not for the file.
static int stat_path(const char *path, struct stat *st) {
    int n = number_of(path);
    return n >= 0 && !fstat(n, st) ? 0 : stat(path, st);
}

// The file at a path, open until `leave`. NULL when there is none, or when it is not a `plain` file but has to be, with the
// reason in `err` and its length in `k`.
static Local *enter(uint64_t ses, const uint8_t *path, size_t n, int plain, uint8_t *err, size_t cap, int *k) {
    void **files = monodons_web_files(ses);
    struct stat st;
    char *name = NULL;
    int fd = -1, bad = 0;
    for (int opened = 0;; opened = 1) {
        pthread_mutex_lock(&mu);
        Local *f = *files, *before = NULL;
        while (f && (strlen(f->path) != n || memcmp(f->path, path, n))) { before = f; f = f->next; }
        if (before && f) { before->next = f->next; f->next = *files; *files = f; }  // the next read is likely to want it too
        int other = 0;
        if (f && f->fd >= 0) { if (!f->users) wake(f); }  // perhaps since another thread was quicker, and then what that one found counts
        else if (!opened || bad || (other = f && !same(&f->was, &st))) f = NULL;
        else {
            if (!f) {
                f = calloc(1, sizeof *f);
                f->path = name;
                name = NULL;
                f->next = *files;
                *files = f;
            }
            f->fd = fd;
            f->was = st;
            fd = -1;
        }
        if (f) f->users++;
        pthread_mutex_unlock(&mu);
        if (f || opened) {
            if (fd >= 0) close(fd);
            free(name);
            if (!f) *k = fails(err, cap, other ? "the file changed while it was being read" : strerror(bad));
            return f;
        }
        name = malloc(n + 1);
        memcpy(name, path, n);
        name[n] = 0;
        if (strlen(name) != n) bad = ENOENT;
        for (int waits = 0; !bad && (fd = open_path(name)) < 0;) {
            int why = errno;
            if (why == EINTR) continue;
            if (why != EMFILE && why != ENFILE) { bad = why; break; }
            pthread_mutex_lock(&mu);
            int old = take_oldest();
            pthread_mutex_unlock(&mu);
            // With none idle, one that another thread is just closing may do.
            if (old >= 0) close(old); else if (waits++ < 100) usleep(200); else bad = why;
        }
        if (!bad && fstat(fd, &st)) bad = errno; else if (!bad && plain && !S_ISREG(st.st_mode)) bad = EISDIR;
        if (bad && fd >= 0) { close(fd); fd = -1; }
    }
}
static void leave(Local *f) {
    int old = -1;
    pthread_mutex_lock(&mu);
    if (--f->users) f = NULL;
    else if (!f->gone) {
        rest(f);
        f = NULL;
        if (idle > MAX_OPEN) old = take_oldest();
    }
    pthread_mutex_unlock(&mu);
    if (old >= 0) close(old);
    if (f) drop(f);
}
// Reads `len` bytes at `at`. Returns 0 or the length of an error.
int *monodons_web_stop_at(uint64_t ses);
// Once `stop` is not 0 the rest stays as it is; whoever has one asks about it afterwards.
static int fill(Local *f, uint64_t at, uint8_t *into, size_t len, uint8_t *err, size_t cap, const int *stop) {
    size_t got = 0;
    int bad = 0;
    while (got < len) {
        size_t want = len - got > (1u << 25) ? 1u << 25 : len - got;
        if (stop && got && __atomic_load_n(stop, __ATOMIC_RELAXED)) return 0;
        ssize_t k = pread(f->fd, into + got, want, (off_t)(at + got));
        if (k < 0 && errno == EINTR) continue;
        if (k < 0) bad = errno;
        if (k <= 0) break;
        got += (size_t)k;
    }
    struct stat st;
    int other = !bad && (fstat(f->fd, &st) || !same(&f->was, &st));
    return bad ? fails(err, cap, strerror(bad)) : other ? fails(err, cap, "the file changed while it was being read")
        : got < len ? fails(err, cap, "Unexpected end of file") : 0;
}

// Reads `len` bytes at `at`, or up to the last `len` when `tail`, and tells the file's size. Returns 0 or the length of an error.
int32_t monodons_file_read(uint64_t ses, const uint8_t *path, size_t n, uint32_t tail, uint64_t at, uint8_t *into, size_t len, uint64_t *size, size_t one, uint8_t *err, size_t cap) {
    (void)one;
    int k = 0;
    Local *f = enter(ses, path, n, 0, err, cap, &k);
    if (!f) return k;
    uint64_t all = size[0] = (uint64_t)f->was.st_size;
    if (tail) { if (len > all) len = all; at = all - len; }
    k = fill(f, at, into, len, err, cap, monodons_web_stop_at(ses));
    leave(f);
    return k;
}
// The same for several reads in a row: a file, or minus the length of an error.
int64_t monodons_file_open(uint64_t ses, const uint8_t *path, size_t n, uint8_t *err, size_t cap) {
    int k = 0;
    Local *f = enter(ses, path, n, 0, err, cap, &k);
    return f ? (int64_t)(intptr_t)f : -(int64_t)k;
}
int32_t monodons_file_fill(int64_t f, uint64_t at, uint8_t *into, size_t len, uint8_t *err, size_t cap) { return fill((Local *)(intptr_t)f, at, into, len, err, cap, NULL); }
void monodons_file_close(int64_t f) { leave((Local *)(intptr_t)f); }

// What is at a path: 0 nothing, 1 a file, 2 a directory, 3 a link to a directory.
static int kind_of(const char *path) {
    struct stat st, link;
    if (stat(path, &st)) return 0;
    if (!S_ISDIR(st.st_mode)) return 1;
    return !lstat(path, &link) && S_ISLNK(link.st_mode) ? 3 : 2;
}
// Who asks about a file is going to read it, so it is opened at once for the session `ses`.
int32_t monodons_path_kind(uint64_t ses, const uint8_t *path, size_t n) {
    uint8_t err[64];
    int no;
    Local *f = enter(ses, path, n, 1, err, sizeof err, &no);
    if (f) { leave(f); return 1; }
    char *p = strndup((const char *)path, n);
    int k = strlen(p) == n ? kind_of(p) : 0;
    free(p);
    return k;
}
// How long the file at a path is and when it was last changed, in microseconds since 1970; or an error.
int32_t monodons_path_facts(const uint8_t *path, size_t n, int64_t *out) {
    char *p = strndup((const char *)path, n);
    struct stat st;
    int bad = strlen(p) != n ? ENOENT : stat(p, &st) ? errno : 0;
    free(p);
    if (bad) return bad;
    out[0] = st.st_size;
#ifdef __APPLE__
    out[1] = (int64_t)st.st_mtimespec.tv_sec * 1000000 + st.st_mtimespec.tv_nsec / 1000;
#else
    out[1] = (int64_t)st.st_mtim.tv_sec * 1000000 + st.st_mtim.tv_nsec / 1000;
#endif
    return 0;
}
// The path a path leads to once all links are followed. What is not there yet counts as in its directory, but not a link to nowhere:
// whoever writes to that makes a file where it leads. Returns the length, or 0 when that cannot be told.
size_t monodons_path_real(const uint8_t *path, size_t n, uint8_t *out, size_t cap) {
    char *p = strndup((const char *)path, n), *r = NULL, *rest = p + strlen(p);
    struct stat st;
    if (strlen(p) == n) for (;;) {
        char was = *rest;
        *rest = 0;
        r = realpath(*p ? p : was ? "/" : ".", NULL);
        *rest = was;
        if (r || (errno != ENOENT && errno != ENOTDIR)) break;
        *rest = 0;
        int link = !lstat(p, &st) && S_ISLNK(st.st_mode);
        *rest = was;
        if (link) break;
        // One name less; a relative one is in the directory we are in.
        while (rest > p && rest[-1] == '/') rest--;
        while (rest > p && rest[-1] != '/') rest--;
        if (rest == p) { r = realpath(".", NULL); break; }
        if (rest > p + 1) rest--;
    }
    size_t len = r ? strlen(r) : 0;
    while (*rest == '/') rest++;
    size_t more = r ? strlen(rest) : 0, all = len + (more ? more + 1 : 0);
    if (all > cap) all = 0;
    if (all) { memcpy(out, r, len); if (more) { out[len] = '/'; memcpy(out + len + 1, rest, more); } }
    free(r);
    free(p);
    return all;
}
// The names in a directory, each after its kind, which for a link to a file is 4, and before a 0 byte. Returns how many bytes they take, of which `out` gets those
// that fit, or minus an error.
int64_t monodons_dir_list(const uint8_t *path, size_t n, uint8_t *out, size_t cap) {
    char *p = malloc(n + 2 + sizeof(((struct dirent *)0)->d_name));
    memcpy(p, path, n);
    p[n] = 0;
    DIR *d = opendir(n ? p : ".");
    if (!d) { int e = errno; free(p); return -(int64_t)e; }
    size_t at = n, used = 0;
    if (n && p[n - 1] != '/') p[at++] = '/';
    for (struct dirent *e; (e = readdir(d));) {
        size_t len = strlen(e->d_name);
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        memcpy(p + at, e->d_name, len + 1);
        int k = e->d_type == DT_REG ? 1 : e->d_type == DT_DIR ? 2 : kind_of(p);
        struct stat link;
        if (k == 1 && e->d_type != DT_REG && !lstat(p, &link) && S_ISLNK(link.st_mode)) k = 4;
        if (!k) continue;
        if (used + len + 2 <= cap) { out[used] = (uint8_t)k; memcpy(out + used + 1, e->d_name, len + 1); }
        used += len + 2;
    }
    closedir(d);
    free(p);
    return (int64_t)used;
}
// Reads the file of the time zone `name`. Returns how many bytes there are, of which `out` gets those that fit, or 0 when no file is
// spelled like that.
uint64_t monodons_zone(const uint8_t *name, size_t n, uint8_t *out, size_t cap) {
    char path[128];
    if (n >= 64 || memchr(name, 0, n)) return 0;
    snprintf(path, sizeof path, "/usr/share/zoneinfo/%.*s", (int)n, (const char *)name);
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return 0;
    struct stat st;
    uint64_t all = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= 1 << 20 ? (uint64_t)st.st_size : 0;
#ifdef __APPLE__
    // The disk may not mind the case of names, but says how they are written.
    char real[PATH_MAX];
    if (all && !fcntl(fd, F_GETPATH, real)) {
        size_t m = strlen(real);
        if (m > n && !strncasecmp(real + m - n, (const char *)name, n) && memcmp(real + m - n, name, n)) all = 0;
    }
#endif
    if (all && all <= cap && pread(fd, out, all, 0) != (ssize_t)all) all = 0;
    close(fd);
    return all;
}
// Where the time zones are that this process has read, once `mine` or that of somebody quicker became the one for all.
uint64_t monodons_atlas(uint64_t mine) {
    static uint64_t kept;
    uint64_t there = 0;
    if (!mine) return __atomic_load_n(&kept, __ATOMIC_ACQUIRE);
    return __atomic_compare_exchange_n(&kept, &there, mine, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ? mine : there;
}
// The same for the dice.
uint64_t monodons_dice(uint64_t mine) {
    static uint64_t kept;
    uint64_t there = 0;
    if (!mine) return __atomic_load_n(&kept, __ATOMIC_ACQUIRE);
    return __atomic_compare_exchange_n(&kept, &there, mine, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ? mine : there;
}
uint64_t monodons_luck(void) {
    uint64_t x = 0;
    return getentropy(&x, sizeof x) ? 0 : x;
}
// Where `~` is. Returns its length.
uint64_t monodons_home(uint8_t *out, size_t cap) {
    const char *h = getenv("HOME");
    size_t n = h ? strlen(h) : 0;
    if (n > cap) return 0;
    if (n) memcpy(out, h, n);
    return n;
}

// A number for the files of a query as they are now, or with `first` as they were when it opened them. Then nobody may ask for its rows for long, so they are not
// left open; they are opened again as long as they are the same.
uint64_t monodons_file_mark(uint64_t ses, uint32_t first) {
    uint64_t h = 1;
    pthread_mutex_lock(&mu);
    size_t n = 0, k = 0;
    for (Local *f = *monodons_web_files(ses); f; f = f->next) n++;
    struct Seen { const char *path; struct stat was; int fd; } *seen = malloc((n ? n : 1) * sizeof *seen);  // they stay until this session forgets them
    for (Local *f = *monodons_web_files(ses); f; f = f->next) {
        seen[k] = (struct Seen){f->path, f->was, -1};
        if (first && f->fd >= 0 && !f->users) { wake(f); seen[k].fd = f->fd; f->fd = -1; }
        k++;
    }
    pthread_mutex_unlock(&mu);
    for (k = 0; k < n; k++) {
        struct stat now = seen[k].was;
        if (!first && stat_path(seen[k].path, &now)) now.st_size = -1;
        if (seen[k].fd >= 0) close(seen[k].fd);
        struct timespec t = changed(&now);
        uint64_t parts[5] = {(uint64_t)now.st_dev, (uint64_t)now.st_ino, (uint64_t)now.st_size, (uint64_t)t.tv_sec, (uint64_t)t.tv_nsec};
        for (int i = 0; i < 5; i++) { h = (h ^ parts[i]) * 0x9E3779B97F4A7C15u; h ^= h >> 32; }
    }
    free(seen);
    return h;
}
// Forgets the files of a query.
void monodons_file_forget(uint64_t ses) {
    void **files = monodons_web_files(ses);
    if (!*files) return;                             // its own statement is over, and nobody else adds any
    Local *over = NULL;
    pthread_mutex_lock(&mu);
    Local *f = *files;
    *files = NULL;
    while (f) {
        Local *next = f->next;
        if (f->users) f->gone = 1;
        else {
            if (f->fd >= 0) wake(f);
            f->next = over;
            over = f;
        }
        f = next;
    }
    pthread_mutex_unlock(&mu);
    while (over) { Local *next = over->next; drop(over); over = next; }
}
#endif
