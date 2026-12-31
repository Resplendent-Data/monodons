#ifndef __wasm__
// Rows in and out through the Arrow C data interface, which every dataframe library speaks.
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct ArrowSchema {
    const char *format, *name, *metadata;
    int64_t flags, n_children;
    struct ArrowSchema **children, *dictionary;
    void (*release)(struct ArrowSchema *);
    void *private_data;
};
struct ArrowArray {
    int64_t length, null_count, offset, n_buffers, n_children;
    const void **buffers;
    struct ArrowArray **children, *dictionary;
    void (*release)(struct ArrowArray *);
    void *private_data;
};
struct ArrowArrayStream {
    int (*get_schema)(struct ArrowArrayStream *, struct ArrowSchema *);
    int (*get_next)(struct ArrowArrayStream *, struct ArrowArray *);
    const char *(*get_last_error)(struct ArrowArrayStream *);
    void (*release)(struct ArrowArrayStream *);
    void *private_data;
};

// ---------------------------------------------------------------- text for the caller

static _Thread_local struct { char *p; size_t n; } said;
void monodons_say(const uint8_t *p, size_t n) {
    free(said.p);
    said.p = malloc(n + 1);
    memcpy(said.p, p, n);
    said.p[n] = 0;
    said.n = n;
}
// ---------------------------------------------------------------- schemas out

static void free_schema(struct ArrowSchema *s) {
    for (int64_t i = 0; i < s->n_children; i++) { if (s->children[i]->release) s->children[i]->release(s->children[i]); free(s->children[i]); }
    if (s->dictionary) { if (s->dictionary->release) s->dictionary->release(s->dictionary); free(s->dictionary); }
    free(s->children);
    free(s->private_data);
    s->release = NULL;
}
// Fills `s` from fields written depth first: format, name and number of children, each ended by 0x1f. A format behind `@` is that of
// numbers of texts in a dictionary. With `views` other texts are said to come as views.
static const char *schema(struct ArrowSchema *s, const char *p, const char *end, int views) {
    const char *f[3];
    size_t n[3];
    for (int i = 0; i < 3; i++) {
        const char *e = p;
        while (e < end && *e != 0x1f) e++;
        f[i] = p; n[i] = (size_t)(e - p);
        p = e < end ? e + 1 : end;
    }
    char *text = malloc(n[0] + n[1] + 2);
    memcpy(text, f[0], n[0]); text[n[0]] = 0;
    // 0x1b and what follows stand for one character that would cut the text.
    char *to = text + n[0] + 1;
    for (size_t i = 0; i < n[1]; i++) *to++ = f[1][i] == 0x1b && i + 1 < n[1] ? "\x1b\x1f\x1e"[(f[1][++i] - '0') % 3] : f[1][i];
    *to = 0;
    memset(s, 0, sizeof *s);
    s->format = views && !strcmp(text, "u") ? "vu" : views && !strcmp(text, "z") ? "vz" : text; s->name = text + n[0] + 1;
    s->flags = 2;
    s->private_data = text;
    s->release = free_schema;
    s->n_children = strtoll(f[2], NULL, 10);
    s->children = calloc((size_t)s->n_children + 1, sizeof *s->children);
    if (*text == '@') {
        s->format = text + 1;
        s->dictionary = calloc(1, sizeof *s->dictionary);
        static const char texts[] = "u\x1f\x1f" "0\x1f";
        schema(s->dictionary, texts, texts + sizeof texts - 1, 0);
    }
    for (int64_t i = 0; i < s->n_children; i++) {
        s->children[i] = calloc(1, sizeof **s->children);
        p = schema(s->children[i], p, end, views);
        if (!strcmp(text, "+m")) { s->children[i]->flags = 0; s->children[i]->children[0]->flags = 0; }
    }
    return p;
}
void monodons_arrow_schema(uint64_t out, const uint8_t *p, size_t n, int32_t views) { schema((struct ArrowSchema *)(uintptr_t)out, (const char *)p, (const char *)p + n, views); }

// ---------------------------------------------------------------- rows out

// The buffers of all columns of a batch are cut from one block where that has room, since to map one for each of them takes as
// long as to fill it: threads wait for each other there. The block starts with how many arrays have something in it.
// `views` says that texts in it, and in arrays inside of it, are to be views; `size` is how many bytes those that are too long for one take.
typedef struct { const void *bufs[4]; char *block, *at, *end; size_t touched; int64_t size; int views; } Bufs;
enum { BLOCK_HEAD = 64 };
void *monodons_heap_open(size_t n, size_t *touched);
void monodons_heap_close(void *p, size_t n, size_t touched);
static void leave_block(char *block) { if (block && !__atomic_sub_fetch((int64_t *)(void *)block, 1, __ATOMIC_ACQ_REL)) free(block); }
static void uncut(const Bufs *b, const void *q) { if (q == &b->size) return; if (!b->block || (const char *)q < b->block || (const char *)q >= b->end) free((void *)(uintptr_t)q); }
static void free_array(struct ArrowArray *a) {
    Bufs *b = a->private_data;
    for (int64_t i = 0; i < a->n_children; i++) { if (a->children[i]->release) a->children[i]->release(a->children[i]); free(a->children[i]); }
    for (int64_t i = 0; i < a->n_buffers; i++) uncut(b, a->buffers[i]);
    if (a->dictionary) { if (a->dictionary->release) a->dictionary->release(a->dictionary); free(a->dictionary); }
    leave_block(b->block);
    free(a->children);
    free(b);
    a->release = NULL;
}
void monodons_heap_give(const void *p);
typedef struct { Bufs b; uint64_t id; int mine; } Borrowed;    // of `bufs` those whose bit is set in `mine` are not the caller's
static void free_borrowed(struct ArrowArray *a);
// Takes what an array holds off the account of the database that made it: from here on it is the caller's.
static void give(struct ArrowArray *a) {
    Bufs *b = a->private_data;
    if (a->release == free_borrowed) { for (int i = 0; i < 3; i++) if (((Borrowed *)a->private_data)->mine >> i & 1) monodons_heap_give(a->buffers[i]); return; }
    if (a->release != free_array) return;
    for (int64_t i = 0; i < a->n_children; i++) give(a->children[i]);
    for (int64_t i = 0; i < a->n_buffers; i++) if (a->buffers[i] && a->buffers[i] != &b->size && (!b->block || (const char *)a->buffers[i] < b->block || (const char *)a->buffers[i] >= b->end)) monodons_heap_give(a->buffers[i]);
    if (b->block) monodons_heap_give(b->block);
}
// Gives the columns that come to the batch at `up` one block, for at most about `bytes`.
void monodons_arrow_room(uint64_t up, uint64_t bytes) {
    Bufs *b = ((struct ArrowArray *)(uintptr_t)up)->private_data;
    char *p = monodons_heap_open(bytes, &b->touched);
    if (!p) return;
    *(int64_t *)(void *)p = 1;
    b->block = p; b->at = p + BLOCK_HEAD; b->end = p + bytes;
}
// `n` bytes for column `a` of the batch `p`.
static void *cut(struct ArrowArray *p, struct ArrowArray *a, size_t n) {
    Bufs *b = p->private_data, *own = a->private_data;
    n = (n + 63) & ~(size_t)63;
    // What is behind the last value is nobody's, but was somebody's before.
    size_t tail = n < 96 ? n : 96;
    if (!b->at || n > (size_t)(b->end - b->at)) { void *q = malloc(n); if (q) memset((char *)q + n - tail, 0, tail); return q; }
    void *q = b->at;
    memset((char *)q + n - tail, 0, tail);
    b->at += n;
    if (!own->block) { own->block = b->block; own->end = b->end; __atomic_fetch_add((int64_t *)(void *)b->block, 1, __ATOMIC_RELAXED); }
    return q;
}
static void *cut0(struct ArrowArray *p, struct ArrowArray *a, size_t n) { return memset(cut(p, a, n), 0, n); }
// Row `k`'s bit, 0 or 1, for the bitmap `q`: eight are put together before one byte is written, since a byte that is read again has to be waited for.
#define BIT(IS) { v |= (uint32_t)(IS) << (k & 7); if ((k & 7) == 7) { q[k >> 3] = (uint8_t)v; v = 0; } }
#define LAST_BITS() if (n & 7) q[n >> 3] = (uint8_t)v;
static uint64_t ones(const uint8_t *b, uint64_t n) { uint64_t s = 0; for (uint64_t k = 0; k < n; k++) s += b[k] != 0; return s; }
// One bit for each of `n` bytes, or for the first of them `n` times. The bits behind the last are zeros.
static uint8_t *bits(struct ArrowArray *p, struct ArrowArray *a, const uint8_t *b, uint64_t n, int one) {
    uint8_t *q = cut(p, a, n / 8 + 8), last = 0;
    uint64_t k = 0, m = n / 8;
    if (one) memset(q, b[0] ? 255 : 0, m); else for (; k < m; k++) {
        uint64_t x;
        memcpy(&x, b + 8 * k, 8);
        x |= x >> 4; x |= x >> 2; x |= x >> 1;
        q[k] = (uint8_t)((x & 0x0101010101010101u) * 0x0102040810204080u >> 56);
    }
    for (k = m * 8; k < n; k++) last |= (uint8_t)((b[one ? 0 : k] != 0) << (k & 7));
    q[m] = last;
    memset(q + m + 1, 0, 7);
    return q;
}
// The `n` bits from bit `at` on, without those before and after them, which are of other rows.
static uint8_t *some_bits(const uint8_t *b, size_t at, size_t n) {
    uint8_t *q = malloc(n / 8 + 8);
    size_t from = at >> 3, last = (at + n + 7) >> 3, m = (n + 7) / 8;
    int s = at & 7;
    for (size_t k = 0; k < m; k++) q[k] = (uint8_t)(b[from + k] >> s | (s && from + k + 1 < last ? b[from + k + 1] << (8 - s) : 0));
    if (n & 7) q[m - 1] &= (uint8_t)((1 << (n & 7)) - 1);
    return q;
}
// Starts an array of `n` rows at `at`, which has room for one, or for a new child of the one at `at` when `kids` says.
static struct ArrowArray *array(struct ArrowArray *a, uint64_t n, int64_t buffers, uint64_t kids) {
    memset(a, 0, sizeof *a);
    Bufs *b = calloc(1, sizeof *b);
    a->length = (int64_t)n;
    a->n_buffers = buffers;
    a->buffers = b->bufs;
    a->private_data = b;
    a->release = free_array;
    a->children = calloc(kids + 1, sizeof *a->children);
    return a;
}
// Arrays that are made before anybody asks for them. `whose` is the session they belong to.
typedef struct Early { struct ArrowArray a; uint64_t whose; struct Early *next, **at; } Early;
static struct { pthread_mutex_t mu; Early *first; } early = {.mu = PTHREAD_MUTEX_INITIALIZER};
uint64_t monodons_arrow_early(uint64_t whose) {
    Early *e = calloc(1, sizeof *e);
    e->whose = whose;
    pthread_mutex_lock(&early.mu);
    e->next = early.first; e->at = &early.first;
    if (e->next) e->next->at = &e->next;
    early.first = e;
    pthread_mutex_unlock(&early.mu);
    return (uint64_t)(uintptr_t)e;
}
void monodons_arrow_give(uint64_t at) { give((struct ArrowArray *)(uintptr_t)at); }
static void take_early(Early *e) { if (e->next) e->next->at = e->at; *e->at = e->next; }
void monodons_arrow_hand(uint64_t from, uint64_t to) {
    Early *e = (Early *)(uintptr_t)from;
    pthread_mutex_lock(&early.mu); take_early(e); pthread_mutex_unlock(&early.mu);
    Bufs *b = e->a.private_data;
    if (b && b->at) { monodons_heap_close(b->block, (size_t)(b->at - b->block), b->touched); b->at = NULL; }
    give(&e->a);
    *(struct ArrowArray *)(uintptr_t)to = e->a;
    free(e);
}
// Lets go of those nobody asked for.
void monodons_arrow_forget(uint64_t whose) {
    Early *out = NULL;
    pthread_mutex_lock(&early.mu);
    for (Early *e = early.first, *n; e; e = n) { n = e->next; if (e->whose == whose) { take_early(e); e->next = out; out = e; } }
    pthread_mutex_unlock(&early.mu);
    while (out) { Early *n = out->next; if (out->a.release) out->a.release(&out->a); free(out); out = n; }
}
int monodons_heap_lend(const void *p, size_t need);
// Clears the values of `size` bytes, or bits with 0, that lie under a NULL in an array that is ours: whoever gets it can read them, and a condition
// may have made them NULL so that nobody does.
static void clear_nulls(struct ArrowArray *a, size_t size) {
    const uint8_t *ok = a->buffers[0];
    uint8_t *v = (uint8_t *)(uintptr_t)a->buffers[1];
    size_t n = (size_t)a->length;
    if (!ok || !v || !a->null_count) return;
    // Eight at a time where there are so many, which a processor then does at once.
#define CLEAR(T) { \
        typedef T __attribute__((may_alias)) U; \
        U *q = (U *)(void *)v + i * 8; \
        const T is = ok[i]; \
        if (end - i * 8 == 8) for (int k = 0; k < 8; k++) q[k] &= (T)(is & (T)(1u << k) ? ~(T)0 : 0); \
        else for (size_t k = 0; k < end - i * 8; k++) q[k] &= (T)(0 - (T)(is >> k & 1)); \
    }
    for (size_t i = 0; i < (n + 7) / 8; i++) {
        size_t end = i * 8 + 8 < n ? i * 8 + 8 : n;
        if (ok[i] == 0xFF) continue;
        switch (size) {
        case 0: v[i] &= ok[i]; break;
        case 1: CLEAR(uint8_t) break;
        case 2: CLEAR(uint16_t) break;
        case 4: CLEAR(uint32_t) break;
        case 8: CLEAR(uint64_t) break;
        case 16: {
            typedef uint64_t __attribute__((may_alias)) U;
            U *q = (U *)(void *)v;
            for (size_t k = i * 8; k < end; k++) { const uint64_t keep = 0 - (uint64_t)(ok[i] >> (k & 7) & 1); q[2 * k] &= keep; q[2 * k + 1] &= keep; }
            break;
        }
        default: for (size_t k = i * 8; k < end; k++) if (!(ok[i] >> (k & 7) & 1)) memset(v + k * size, 0, size);
        }
    }
}
// Whether one of `n` values of 8 bytes says something though it is NULL.
static int says_under(const void *p, const uint8_t *ok, size_t n) {
    typedef uint64_t __attribute__((may_alias)) U;
    const U *v = p;
    uint64_t x = 0;
    for (size_t k = 0; k < n; k++) x |= v[k] & ((uint64_t)(ok[k] != 0) - 1);
    return x != 0;
}
// How many bytes a value of this kind takes: see `monodons_arrow_put`. 0 for bits, -1 where there are no such values.
static int size_of(uint32_t kind) {
    switch (kind) { case 'b': return 0; case '1': return 1; case '2': return 2; case '4': case 'f': return 4; case '8': case 'M': case 'E': case 'g': return 8; case 'd': case 'v': return 16; default: return -1; }
}
// Writes `n` texts one after another to where `to` says, which has room for 16 bytes more. Text `k` begins where `from` says for the number that is
// there in `codes`, or for `k`, or for the first of them with a `step` of 0. Most are short, and 16 bytes at once
// cost less than a call for as many as there are. A short dictionary ends too soon for that, so it is moved.
static void put_texts(uint8_t *restrict t, const int32_t *restrict to, const uint32_t *restrict from, const uint32_t *restrict codes, size_t step, size_t n, const uint8_t *restrict b, size_t nb) {
    uint8_t *own = NULL;
    if (nb < 4096 && nb < n) { own = malloc(nb + 16); memcpy(own, b, nb); b = own; nb += 16; }
    for (size_t k = 0; k < n; k++) {
        size_t w = (size_t)(to[k + 1] - to[k]), s = from[codes ? codes[k * step] : k * step];
        // By words, since compilers make one call out of two copies.
        if (w <= 16 && s + 16 <= nb) { uint64_t x, y; memcpy(&x, b + s, 8); memcpy(&y, b + s + 8, 8); memcpy(t + to[k], &x, 8); memcpy(t + to[k] + 8, &y, 8); }
        else if (w) memcpy(t + to[k], b + s, w);
    }
    memset(t + to[n], 0, 16);
    free(own);
}
// The bytes at `p`, copied unless they can stay where they are.
static void *kept(const void *p, size_t bytes) {
    if (bytes && monodons_heap_lend(p, bytes)) return (void *)(uintptr_t)p;
    void *q = malloc(bytes + 8);
    if (bytes) memcpy(q, p, bytes);
    memset((char *)q + bytes, 0, 8);
    return q;
}
static int in_views(const struct ArrowArray *a) { return ((const Bufs *)a->private_data)->views; }
void monodons_arrow_root(uint64_t out, uint64_t n, uint64_t kids, int32_t views) { ((Bufs *)array((struct ArrowArray *)(uintptr_t)out, n, 1, kids)->private_data)->views = views; }

// ---- texts as views
// Polars has a text in 16 bytes: its length, and then all of it when that is no more than 12 bytes, or else its first four, the number of a buffer
// and where it begins there. Texts that come like that need no second copy. Until `view_texts` is through, a row says where its text is.
typedef union {
    struct { uint32_t len, near; const uint8_t *s; } at;      // `near` says that 16 bytes from there on cannot be read
    uint64_t view[2];
} Text;
static inline Text one_text(const uint8_t *s, size_t len, const uint8_t *end) { return (Text){.at = {(uint32_t)len, end - s < 16, s}}; }
enum { INSIDE = 12 };
// Turns `n` texts into views for column `a` of the batch `p`. The long ones have `bytes` in all, and stay where they are, behind `base`, or are copied.
static void view_texts(struct ArrowArray *p, struct ArrowArray *a, Text *restrict q, size_t n, uint64_t bytes, const uint8_t *base) {
    static const uint64_t lo[INSIDE + 1] = {0, 0xFF, 0xFFFF, 0xFFFFFF, 0xFFFFFFFF, 0xFFFFFFFFFF, 0xFFFFFFFFFFFF, 0xFFFFFFFFFFFFFF, ~0ull, ~0ull, ~0ull, ~0ull, ~0ull};
    static const uint32_t hi[INSIDE + 1] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFFFF, 0xFFFFFF, ~0u};
    Bufs *own = a->private_data;
    uint8_t *t = bytes && !base ? cut(p, a, bytes) : NULL;
    const uint8_t *last = NULL;
    uint64_t size = 0, put = 0;
    for (size_t k = 0; k < n; k++) {
        uint32_t len = q[k].at.len;
        const uint8_t *s = q[k].at.s;
        if (len <= INSIDE) {                  // the bytes behind it have to be zeros
            uint64_t x = 0;
            uint32_t y = 0;
            if (!q[k].at.near) { memcpy(&x, s, 8); memcpy(&y, s + 8, 4); x &= lo[len]; y &= hi[len]; }
            else if (len) { uint8_t z[INSIDE] = {0}; memcpy(z, s, len); memcpy(&x, z, 8); memcpy(&y, z + 8, 4); }
            q[k].view[0] = len | x << 32;
            q[k].view[1] = x >> 32 | (uint64_t)y << 32;
        } else {
            uint32_t head;
            memcpy(&head, s, 4);
            if (base) put = (uint64_t)(s - base);
            else if (s != last) { memcpy(t + size, s, len); put = size; size += len; last = s; }     // rows that find the same one come together
            q[k].view[0] = len | (uint64_t)head << 32;
            q[k].view[1] = put << 32;
        }
    }
    own->size = (int64_t)(base ? own->size : (int64_t)size);
    if (base) t = (uint8_t *)(uintptr_t)base;
    a->n_buffers = bytes ? 4 : 3;
    if (bytes) a->buffers[2] = t;
    a->buffers[a->n_buffers - 1] = &own->size;
}
// The texts of a column of ours as views. They stay where they are when every byte of their block is of a row that goes out: whoever gets it can read
// all of it, and is not to find there what a condition took away, or what lies under a NULL. Else those of the rows are put together, each word once.
static void put_views(struct ArrowArray *p, struct ArrowArray *a, size_t n, int one, const uint8_t *ok, const uint32_t *off, size_t noff, const uint8_t *b, size_t nb, const uint32_t *codes) {
    Text *q = cut(p, a, n * sizeof *q + 16), *of = q;
    size_t end = one || codes ? noff - 1 : n, m = n;
    uint64_t bytes = 0, used = 0;             // of the long ones, and of all
    // Of a dictionary far larger than the rows no word is worth looking for.
    int words = one || (codes && end / 16 <= n);
    a->buffers[1] = q;
    if (words) {
        uint32_t *id = one ? NULL : calloc(end + 1, sizeof *id);
        of = malloc(((one ? 1 : n < end ? n : end) + 1) * sizeof *of);
        of[0] = (Text){.at = {0, 1, NULL}};   // for a NULL
        m = 1;
        for (size_t k = 0; k < (one ? n != 0 : n); k++) {
            if (ok && !ok[k]) { q[k].at.len = 0; continue; }
            size_t c = codes ? codes[k] : k;
            if (one || !id[c]) {
                size_t len = off[c + 1] - off[c];
                if (id) id[c] = (uint32_t)m;
                of[m++] = one_text(b + off[c], len, b + nb);
                bytes += len > INSIDE ? len : 0;
                used += len;
            }
            q[k].at.len = one ? 1 : id[c];
        }
        free(id);
    } else for (size_t k = 0; k < n; k++) {
        if (ok && !ok[k]) { q[k] = (Text){.at = {0, 1, NULL}}; continue; }
        size_t c = codes ? codes[k] : k, len = off[c + 1] - off[c];
        q[k] = one_text(b + off[c], len, b + nb);
        bytes += len > INSIDE ? len : 0;
        used += len;
    }
    // Where a view says that a text begins has a sign.
    int stays = bytes && (words || !codes) && !off[0] && used == off[end] && used <= INT32_MAX && monodons_heap_lend(b, bytes);
    if (stays) ((Bufs *)a->private_data)->size = (int64_t)used;
    view_texts(p, a, of, m, bytes, stays ? b : NULL);
    if (!words) return;
    if (one) for (size_t k = 0; k < n; k++) q[k] = of[m - 1];
    else for (size_t k = 0; k < n; k++) q[k] = of[q[k].at.len];
    free(of);
}

#define PACK(T, X) { T *q = cut(p, a, n * sizeof(T) + 8); for (uint64_t k = 0; k < n; k++) { uint64_t j = one ? 0 : k; q[k] = (T)(X); } a->buffers[1] = q; }
// Adds a child to the array at `up` and returns it, or its dictionary if 256 was added to `kind`, which says what the values become;
// see `arrow_kind`.
uint64_t monodons_arrow_put(uint64_t up, uint32_t kind, uint64_t n, int32_t one, uint64_t kids, const uint8_t *ok, size_t nok,
        const int64_t *i, size_t ni, const int64_t *hi, size_t nhi, const double *f, size_t nf, const uint32_t *off, size_t noff,
        const uint8_t *b, size_t nb, const uint32_t *codes, size_t ncodes) {
    struct ArrowArray *p = (struct ArrowArray *)(uintptr_t)up;
    struct ArrowArray *a = calloc(1, sizeof *a);
    if (kind & 256) { p->dictionary = a; kind &= 255; } else p->children[p->n_children++] = a;
    (void)ni; (void)nf; (void)noff; (void)nb;
    array(a, n, kind == 'n' ? 0 : kind == 's' ? 1 : kind == 'u' ? 3 : 2, kids);
    int views = ((Bufs *)a->private_data)->views = in_views(p) && a != p->dictionary;
    if (nok && n && kind != 'n') {
        a->null_count = (int64_t)(one ? ok[0] ? 0 : n : n - ones(ok, n));
        if (a->null_count) a->buffers[0] = bits(p, a, ok, n, one);
    }
    switch (kind) {
    case 'n': a->null_count = (int64_t)n; break;
    case 's': break;
    case 'b': a->buffers[1] = bits(p, a, b, n, one && n); break;
    case '1': PACK(uint8_t, i[j]) break;
    case '2': PACK(uint16_t, i[j]) break;
    case '4': PACK(uint32_t, i[j]) break;
    case '8':
        if (!one && !(a->null_count && says_under(i, ok, n))) { a->buffers[1] = kept(i, n * 8); return (uint64_t)(uintptr_t)a; }
        PACK(int64_t, i[j])
        break;
    case 'M': PACK(int64_t, llabs(i[j]) == INT64_MAX ? i[j] : i[j] / 1000) break;
    case 'E': PACK(int64_t, llabs(i[j]) == INT64_MAX ? i[j] : i[j] / 1000000) break;
    case 'f': PACK(float, f[j]) break;
    case 'g':
        if (!one && !(a->null_count && says_under(f, ok, n))) { a->buffers[1] = kept(f, n * 8); return (uint64_t)(uintptr_t)a; }
        PACK(double, f[j])
        break;
    case 'd': {
        int64_t *q = cut(p, a, n * 16 + 16);
        for (uint64_t k = 0; k < n; k++) { uint64_t j = one ? 0 : k; q[2 * k] = i[j]; q[2 * k + 1] = nhi ? hi[j] : i[j] >> 63; }
        a->buffers[1] = q;
        break;
    }
    case 'v': {                                      // months and days, then nanoseconds
        int32_t *q = cut(p, a, n * 16 + 16);
        for (uint64_t k = 0; k < n; k++) {
            uint64_t j = one ? 0 : k;
            int64_t us = i[j], days = (int32_t)hi[j], day = 86400000000;
            if (us > INT64_MAX / 1000 || us < INT64_MIN / 1000) { days += us / day; us %= day; }  // more than nanoseconds hold
            int64_t ns = us * 1000;
            q[4 * k] = (int32_t)(hi[j] >> 32); q[4 * k + 1] = (int32_t)days;
            memcpy(q + 4 * k + 2, &ns, 8);
        }
        a->buffers[1] = q;
        break;
    }
    case 'l': {
        int32_t *q = cut(p, a, (n + 1) * 4 + 8);
        for (uint64_t k = 0; k <= n; k++) q[k] = (int32_t)off[k];
        a->buffers[1] = q;
        break;
    }
    case 'u': {
        if (views) { put_views(p, a, n, one, nok ? ok : NULL, off, noff, b, nb, ncodes ? codes : NULL); break; }
        int32_t *q;
        uint8_t *t;
        int more = n && off[0];               // text of no row, before the first or under a NULL
        if (a->null_count && !one && !ncodes) for (uint64_t k = 0; k < n; k++) more |= !ok[k] && off[k + 1] > off[k];
        if (!one && !ncodes && noff > n && !more) {
            q = kept(off, (n + 1) * 4);
            t = kept(b, n ? off[n] : 0);
        } else {
            q = cut(p, a, (n + 1) * 4 + 8);
            uint64_t len = 0;
            for (uint64_t k = 0; k < n; k++) {
                uint64_t j = one ? 0 : k, c = ncodes ? codes[j] : j;
                q[k] = (int32_t)len;
                len += (off[c + 1] - off[c]) & (nok ? 0 - (uint32_t)(ok[j] != 0) : ~0u);
            }
            q[n] = (int32_t)len;
            t = cut(p, a, len + 24);
            put_texts(t, q, off, ncodes ? codes : NULL, !one, n, b, nb);
        }
        a->buffers[1] = q;
        a->buffers[2] = t;
        break;
    }
    }
    if (size_of(kind) >= 0) clear_nulls(a, (size_t)size_of(kind));
    return (uint64_t)(uintptr_t)a;
}

// Adds the rows `sel` of a column to the array at `up`, where 0xFFFFFFFF stands for a null when `gaps` says so. Returns how
// many bytes that made, or -1 when it has more than `most` bytes of text, of which nothing is written then.
#define GATHER(T, X) { T *q = cut(p, a, n * sizeof(T) + 8); a->buffers[1] = q; made += n * sizeof(T); \
    if (gaps) for (size_t k = 0; k < n; k++) { size_t is = sel[k] != 0xFFFFFFFFu, j = sel[k] & (0 - is); T v = (T)(X); q[k] = is ? v : 0; } \
    else for (size_t k = 0; k < n; k++) { size_t j = sel[k]; q[k] = (T)(X); } }
int64_t monodons_arrow_gather(uint64_t up, uint32_t kind, const uint32_t *restrict sel, size_t n, int32_t gaps, uint64_t most,
        const uint8_t *restrict ok, size_t nok, const int64_t *restrict i, size_t ni, const int64_t *restrict hi, size_t nhi, const double *restrict f, size_t nf,
        const uint32_t *restrict off, size_t noff, const uint8_t *restrict b, size_t nb, const uint32_t *restrict codes, size_t ncodes) {
    struct ArrowArray *p = (struct ArrowArray *)(uintptr_t)up;
    struct ArrowArray *a = calloc(1, sizeof *a);
    int64_t made = 0;
    (void)ni; (void)nf; (void)noff;
    p->children[p->n_children++] = a;
    array(a, n, kind == 'u' ? 3 : 2, 0);
    if (nok || gaps) {
        uint8_t *q = cut0(p, a, n / 8 + 8);
        int64_t nulls = 0;
        uint32_t v = 0;
        // Without a branch on whether a row is there, which nobody can foresee.
        for (size_t k = 0; k < n; k++) {
            size_t is = !gaps || sel[k] != 0xFFFFFFFFu;
            if (nok) is &= ok[sel[k] & (0 - is)] != 0;
            BIT(is)
            nulls += !is;
        }
        LAST_BITS()
        if (nulls) { a->buffers[0] = q; a->null_count = nulls; made += (int64_t)n / 8; } else uncut(a->private_data, q);
    }
    switch (kind) {
    case 'b': {
        uint8_t *q = cut0(p, a, n / 8 + 8);
        uint32_t v = 0;
        a->buffers[1] = q;
        for (size_t k = 0; k < n; k++) BIT((!gaps || sel[k] != 0xFFFFFFFFu) && b[sel[k]])
        LAST_BITS()
        clear_nulls(a, 0);
        return made + (int64_t)n / 8;
    }
    case '1': GATHER(uint8_t, i[j]) break;
    case '2': GATHER(uint16_t, i[j]) break;
    case '4': GATHER(uint32_t, i[j]) break;
    case '8': GATHER(int64_t, i[j]) break;
    case 'M': GATHER(int64_t, llabs(i[j]) == INT64_MAX ? i[j] : i[j] / 1000) break;
    case 'E': GATHER(int64_t, llabs(i[j]) == INT64_MAX ? i[j] : i[j] / 1000000) break;
    case 'f': GATHER(float, f[j]) break;
    case 'g': GATHER(double, f[j]) break;
    case 'd': {
        int64_t *q = cut(p, a, n * 16 + 16);
        a->buffers[1] = q;
        for (size_t k = 0; k < n; k++) {
            size_t j = sel[k];
            if (gaps && j == 0xFFFFFFFFu) q[2 * k] = q[2 * k + 1] = 0; else { q[2 * k] = i[j]; q[2 * k + 1] = nhi ? hi[j] : i[j] >> 63; }
        }
        clear_nulls(a, 16);
        return made + (int64_t)n * 16;
    }
    default: {
        if (in_views(p)) {
            Text *q = cut(p, a, n * sizeof *q + 16);
            uint64_t len = 0;
            a->buffers[1] = q;
            for (size_t k = 0; k < n; k++) {
                size_t is = !gaps || sel[k] != 0xFFFFFFFFu, j = sel[k] & (0 - is);
                if (nok) is &= ok[j] != 0;
                if (ncodes) j = codes[j];
                size_t w = (off[j + 1] - off[j]) & (0 - is);
                q[k] = one_text(b + off[j], w, b + nb);
                len += w > INSIDE ? w : 0;
                if (len > most) return -1;
            }
            view_texts(p, a, q, n, len, NULL);
            return made + (int64_t)(len + n * sizeof *q);
        }
        // Where each value begins goes before its place, so that the bytes need no second look at the column.
        uint32_t *from = malloc(n * 4 + 8);
        int32_t *q = cut(p, a, (n + 1) * 4 + 8);
        a->buffers[1] = q;
        uint64_t len = 0;
        for (size_t k = 0; k < n; k++) {
            size_t is = !gaps || sel[k] != 0xFFFFFFFFu, j = sel[k] & (0 - is);
            q[k] = (int32_t)len;
            if (nok) is &= ok[j] != 0;
            if (ncodes) j = codes[j];
            from[k] = off[j];
            len += (off[j + 1] - off[j]) & (0 - is);
            if (len > most) { free(from); return -1; }
        }
        q[n] = (int32_t)len;
        uint8_t *t = cut(p, a, len + 24);
        a->buffers[2] = t;
        put_texts(t, q, from, NULL, 1, n, b, nb);
        free(from);
        return made + (int64_t)(len + n * 4);
    }
    }
    clear_nulls(a, (size_t)size_of(kind));
    return made;
}
// Gives an array up that was not finished.
uint64_t monodons_arrow_length(uint64_t at) {
    const struct ArrowArray *a = (const struct ArrowArray *)(uintptr_t)at;
    for (int64_t k = 0; k < a->n_children; k++) if (a->children[k]->length != a->length) return (uint64_t)a->children[k]->length;
    return (uint64_t)a->length;
}
void monodons_arrow_drop(uint64_t from) { struct ArrowArray a; monodons_arrow_hand(from, (uint64_t)(uintptr_t)&a); if (a.release) a.release(&a); }

// ---------------------------------------------------------------- rows in

typedef struct { const struct ArrowSchema *s; const struct ArrowArray *a; int64_t at, n; } Node;
typedef struct {
    struct ArrowArrayStream *in;
    struct ArrowSchema schema;
    Node *nodes;                 // a field and those inside it, depth first
    size_t n, cap;
    void *held;                  // what `hold` gave out
} Reader;
static Reader *reader(uint64_t h) { return (Reader *)(uintptr_t)h; }

static void add_text(const char *s) {
    size_t n = strlen(s);
    said.p = realloc(said.p, said.n + n + 1);
    memcpy(said.p + said.n, s, n + 1);
    said.n += n;
}
// Whether a field has this extension type. Metadata is a count, and then each key and value behind its length.
static int extension_is(const struct ArrowSchema *s, const char *name) {
    const char *p = s->metadata;
    int32_t count, len[2];
    if (!p || s->dictionary) return 0;
    memcpy(&count, p, 4); p += 4;
    for (int32_t i = 0; i < count; i++) {
        const char *part[2];
        for (int j = 0; j < 2; j++) { memcpy(&len[j], p, 4); part[j] = p + 4; p += 4 + len[j]; }
        if (len[0] == 20 && !memcmp(part[0], "ARROW:extension:name", 20)) return (size_t)len[1] == strlen(name) && !memcmp(part[1], name, strlen(name));
    }
    return 0;
}
static int is_bool8(const struct ArrowSchema *s) { return !strcmp(s->format, "c") && extension_is(s, "arrow.bool8"); }
static int is_text(const char *f) { return strchr("uUzZ", *f) || (*f == 'v' && f[1]); }
static void describe(const struct ArrowSchema *s, const char *name) {
    char num[32];
    const char *f = s->format;
    // What is stored in another way is what its values are.
    if (s->dictionary && !is_text(s->dictionary->format)) { describe(s->dictionary, name); return; }
    if (!strcmp(f, "+r")) { describe(s->children[1], name); return; }
    add_text(s->dictionary ? "&" : "");
    add_text(!strcmp(f, "w:16") && extension_is(s, "arrow.uuid") ? "uuid" : strchr("uUv", *f) && extension_is(s, "arrow.json") ? "json" : is_bool8(s) ? "bool8"
        : s->dictionary ? s->dictionary->format : !strncmp(f, "+v", 2) ? "+l" : f);
    add_text("\x1f");
    for (const char *c = name ? name : ""; *c; c++) { const char one[2] = {*c, 0}; add_text(*c == 0x1b ? "\x1b" "0" : *c == 0x1f ? "\x1b" "1" : *c == 0x1e ? "\x1b" "2" : one); }
    snprintf(num, sizeof num, "\x1f%lld\x1f", (long long)s->n_children);
    add_text(num);
    for (int64_t i = 0; i < s->n_children; i++) describe(s->children[i], s->children[i]->name);
}
// Starts reading a stream, whose fields are then in `monodons_text`: format, name and number of children, depth first.
// Returns 0 when the stream fails, with the reason there instead.
uint64_t monodons_arrow_open(uint64_t stream) {
    Reader *r = calloc(1, sizeof *r);
    r->in = (struct ArrowArrayStream *)(uintptr_t)stream;
    if (r->in->get_schema(r->in, &r->schema)) {
        const char *e = r->in->get_last_error(r->in);
        if (!e) e = "the Arrow stream has no schema";
        monodons_say((const uint8_t *)e, strlen(e));
        free(r);
        return 0;
    }
    monodons_say((const uint8_t *)"", 0);
    for (int64_t i = 0; i < r->schema.n_children; i++) describe(r->schema.children[i], r->schema.children[i]->name);
    return (uint64_t)(uintptr_t)r;
}
void monodons_arrow_said(uint8_t *out, size_t cap) { if (said.n && cap) memcpy(out, said.p, said.n < cap ? said.n : cap); }
uint64_t monodons_arrow_said_len(void) { return said.n; }

static int is_ok(const struct ArrowArray *a, int64_t j) { const uint8_t *q = a->n_buffers ? a->buffers[0] : NULL; return !q || q[j >> 3] >> (j & 7) & 1; }
// Memory that lasts as long as the batch.
static void *hold(Reader *r, size_t n) {
    void **p = calloc(1, n + 16);
    *p = r->held;
    r->held = p;
    return p + 2;
}
static void let_go(Reader *r) { while (r->held) { void **p = r->held; r->held = *p; free(p); } }

static int64_t whole(const struct ArrowSchema *s, const struct ArrowArray *a, int64_t j) {
    const void *p = a->buffers[1];
    switch (*s->format) {
    case 'c': return ((const int8_t *)p)[j];
    case 'C': return ((const uint8_t *)p)[j];
    case 's': return ((const int16_t *)p)[j];
    case 'S': return ((const uint16_t *)p)[j];
    case 'i': return ((const int32_t *)p)[j];
    case 'I': return ((const uint32_t *)p)[j];
    default: return ((const int64_t *)p)[j];
    }
}
// The bytes a value of a format takes, or 0 for text and what has no values of its own.
static size_t width(const char *f) {
    switch (*f) {
    case 'c': case 'C': return 1;
    case 's': case 'S': case 'e': return 2;
    case 'i': case 'I': case 'f': return 4;
    case 'l': case 'L': case 'g': return 8;
    case 'w': return (size_t)strtoll(f + 2, NULL, 10);
    case 'd': { const char *c = strchr(f, ','); c = c ? strchr(c + 1, ',') : NULL; return c ? (size_t)strtoll(c + 1, NULL, 10) / 8 : 16; }
    case 't': return !strcmp(f, "tdD") || !strcmp(f, "tts") || !strcmp(f, "ttm") || !strcmp(f, "tiM") ? 4 : !strcmp(f, "tin") ? 16 : 8;
    }
    return 0;
}
static const uint8_t *text_at(const char *f, const struct ArrowArray *a, int64_t j, uint64_t *len);

// Copies the values at `idx` of an array, where -1 is a null, to one with nothing but plain layouts inside.
static Node take(Reader *r, const struct ArrowSchema *s, const struct ArrowArray *a, const int64_t *idx, int64_t n) {
    int64_t *to = NULL;
    if (s->dictionary) {
        to = hold(r, (size_t)n * 8 + 8);
        for (int64_t k = 0; k < n; k++) to[k] = idx[k] >= 0 && is_ok(a, idx[k]) ? a->dictionary->offset + whole(s, a, idx[k]) : -1;
        return take(r, s->dictionary, a->dictionary, to, n);
    }
    const char *f = s->format;
    if (!strcmp(f, "+r")) {
        const struct ArrowSchema *es = s->children[0];
        const struct ArrowArray *e = a->children[0], *v = a->children[1];
        to = hold(r, (size_t)n * 8 + 8);
        int64_t at = 0;
        for (int64_t k = 0; k < n; k++) {
            int64_t x = idx[k];
            if (x < 0) { to[k] = -1; continue; }
            if (!(at < e->length && whole(es, e, e->offset + at) > x && (!at || whole(es, e, e->offset + at - 1) <= x))) {
                int64_t lo = 0, hi = e->length;
                while (lo < hi) { int64_t m = (lo + hi) / 2; if (whole(es, e, e->offset + m) > x) hi = m; else lo = m + 1; }
                at = lo;
            }
            to[k] = at < e->length ? v->offset + at : -1;
        }
        return take(r, s->children[1], v, to, n);
    }
    struct ArrowSchema *t = hold(r, sizeof *t);
    struct ArrowArray *b = hold(r, sizeof *b);
    const void **bufs = hold(r, 3 * sizeof *bufs);
    *t = *s;
    b->length = n;
    b->null_count = -1;
    b->buffers = bufs;
    b->n_buffers = 3;
    uint8_t *ok = hold(r, (size_t)n / 8 + 8);
    for (int64_t k = 0; k < n; k++) if (idx[k] >= 0 && is_ok(a, idx[k])) ok[k >> 3] |= (uint8_t)(1 << (k & 7));
    bufs[0] = ok;
#define THERE(k) (ok[(k) >> 3] >> ((k) & 7) & 1)
    if (*f == '+') {
        int64_t kids = s->n_children;
        t->children = hold(r, (size_t)kids * sizeof *t->children + 8);
        b->children = hold(r, (size_t)kids * sizeof *b->children + 8);
        b->n_children = kids;
        int64_t many = n, w = f[1] == 'w' ? strtoll(f + 3, NULL, 10) : 1;
        if (f[1] == 'l' || f[1] == 'L' || f[1] == 'm' || f[1] == 'v') {
            int large = f[1] == 'L' || (f[1] == 'v' && f[2] == 'L'), sized = f[1] == 'v';
#define AT(p, j) (large ? ((const int64_t *)(p))[j] : ((const int32_t *)(p))[j])
#define SIZE(j) (sized ? AT(a->buffers[2], j) : AT(a->buffers[1], (j) + 1) - AT(a->buffers[1], j))
            many = 0;
            for (int64_t k = 0; k < n; k++) if (THERE(k)) many += SIZE(idx[k]);
            int64_t *wide = hold(r, (size_t)(n + 1) * 8), p = 0;
            int32_t *thin = (int32_t *)wide;
            to = hold(r, (size_t)many * 8 + 8);
            for (int64_t k = 0; k < n; k++) {
                if (f[1] == 'm') thin[k] = (int32_t)p; else wide[k] = p;
                if (THERE(k)) { int64_t from = a->children[0]->offset + AT(a->buffers[1], idx[k]); for (int64_t c = SIZE(idx[k]); c > 0; c--) to[p++] = from++; }
            }
            if (f[1] == 'm') thin[n] = (int32_t)p; else { wide[n] = p; t->format = "+L"; }
            bufs[1] = wide;
        } else {
            many = n * w;
            to = hold(r, (size_t)many * 8 + 8);
        }
        for (int64_t i = 0; i < kids; i++) {
            if (f[1] == 's' || f[1] == 'w') for (int64_t k = 0; k < many; k++) to[k] = THERE(k / w) ? a->children[i]->offset + idx[k / w] * w + k % w : -1;
            Node c = take(r, s->children[i], a->children[i], to, many);
            t->children[i] = (struct ArrowSchema *)c.s;
            b->children[i] = (struct ArrowArray *)c.a;
        }
        return (Node){t, b, 0, n};
    }
    if (*f == 'n') return (Node){t, b, 0, n};
    if (*f == 'b') {
        uint8_t *q = hold(r, (size_t)n / 8 + 8);
        for (int64_t k = 0; k < n; k++) if (THERE(k) && ((const uint8_t *)a->buffers[1])[idx[k] >> 3] >> (idx[k] & 7) & 1) q[k >> 3] |= (uint8_t)(1 << (k & 7));
        bufs[1] = q;
    } else if (is_text(f)) {
        int64_t *o = hold(r, (size_t)(n + 1) * 8);
        uint64_t len;
        for (int64_t k = 0; k < n; k++) { len = 0; if (THERE(k)) text_at(f, a, idx[k], &len); o[k + 1] = o[k] + (int64_t)len; }
        uint8_t *q = hold(r, (size_t)o[n] + 8);
        for (int64_t k = 0; k < n; k++) if (o[k + 1] > o[k]) memcpy(q + o[k], text_at(f, a, idx[k], &len), (size_t)(o[k + 1] - o[k]));
        bufs[1] = o; bufs[2] = q;
        t->format = strchr(f, 'z') || *f == 'Z' ? "Z" : "U";
    } else {
        size_t w = width(f);
        uint8_t *q = hold(r, (size_t)n * w + 16);
        for (int64_t k = 0; k < n; k++) if (THERE(k)) memcpy(q + (size_t)k * w, (const uint8_t *)a->buffers[1] + (size_t)idx[k] * w, w);
        bufs[1] = q;
    }
    return (Node){t, b, 0, n};
}
// Whether a column is laid out in a way only `take` knows.
static int is_odd(const struct ArrowSchema *s) { return s->dictionary ? !is_text(s->dictionary->format) || s->dictionary->dictionary : !strcmp(s->format, "+r") || !strncmp(s->format, "+v", 2); }

static void walk(Reader *r, const struct ArrowSchema *s, const struct ArrowArray *a, int64_t at, int64_t n) {
    if (is_odd(s)) {
        int64_t *idx = hold(r, (size_t)n * 8 + 8);
        for (int64_t k = 0; k < n; k++) idx[k] = at + k;
        Node x = take(r, s, a, idx, n);
        s = x.s; a = x.a; at = 0;
    }
    if (r->n == r->cap) { r->cap = r->cap ? r->cap * 2 : 64; r->nodes = realloc(r->nodes, r->cap * sizeof *r->nodes); }
    r->nodes[r->n++] = (Node){s, a, at, n};
    const char *f = s->format;
    if (s->dictionary || *f != '+') return;
    int64_t from = at, len = n;
    if (f[1] == 'l' || f[1] == 'm') { const int32_t *o = a->buffers[1]; from = o ? o[at] : 0; len = o ? o[at + n] - from : 0; }
    else if (f[1] == 'L') { const int64_t *o = a->buffers[1]; from = o ? o[at] : 0; len = o ? o[at + n] - from : 0; }
    else if (f[1] == 'w') { int64_t w = strtoll(f + 3, NULL, 10); from = at * w; len = n * w; }
    for (int64_t i = 0; i < s->n_children; i++) walk(r, s->children[i], a->children[i], a->children[i]->offset + from, len);
}
// ---------------------------------------------------------------- tables left where the caller has them

typedef struct { size_t batch; int64_t from, n; } Slice;
typedef struct { size_t first, count; int64_t rows; } Group;
typedef struct {
    struct ArrowSchema schema;
    struct ArrowArray *batches;
    Slice *slices;
    Group *groups;
    size_t nb, ns, ng, cb, cs, cg;
    uint64_t *start;                          // the first row of each slice, and one more
    uint32_t *by; int step;                   // the slice that every row at a multiple of 1 << step is in, about two for each slice
    int frame;                                // whether it is of pandas, whose rows may change after the query
} Lent;
void monodons_mem_keep(uint64_t id);
void monodons_mem_drop(uint64_t id);
void monodons_mem_lend(uint64_t id, void *what, void (*unlend)(void *));
void *monodons_mem_lent(uint64_t id);
static Lent *lent(uint64_t id) { return (Lent *)monodons_mem_lent(id); }
#define MORE(p, n, cap) if ((n) == (cap)) { (cap) = (cap) ? (cap) * 2 : 16; (p) = realloc((p), (cap) * sizeof *(p)); }

static void unlend(void *what) {
    Lent *l = what;
    for (size_t i = 0; i < l->nb; i++) if (l->batches[i].release) l->batches[i].release(&l->batches[i]);
    if (l->schema.release) l->schema.release(&l->schema);
    free(l->batches);
    free(l->slices);
    free(l->groups);
    free(l->start);
    free(l->by);
    free(l);
}
static int width_of(const char *f) {
    if (*f == 'v') return 16;
    if (*f == 'w') return (int)strtoll(f + 2, NULL, 10);
    if (*f == 'd') return 16;
    if (*f == 't') return f[1] == 'i' ? 16 : (f[1] == 'd' && f[2] == 'D') || (f[1] == 't' && (f[2] == 's' || f[2] == 'm')) ? 4 : 8;
    switch (*f) { case 'c': case 'C': case 'b': return 1; case 's': case 'S': return 2; case 'i': case 'I': case 'f': case 'u': case 'z': return 4; default: return 8; }
}
// About how many bytes `n` values of a column take; exact is not needed, quick is.
static uint64_t weigh(const struct ArrowSchema *s, const struct ArrowArray *a, int64_t at, int64_t n) {
    const char *f = s->format;
    if (n <= 0) return 0;
    if (s->dictionary) return (uint64_t)n * 4 + (a->dictionary->length <= n ? weigh(s->dictionary, a->dictionary, a->dictionary->offset, a->dictionary->length) : (uint64_t)n * 16);
    if (*f == 'n') return 0;
    if (!strcmp(f, "+r")) return (uint64_t)n * 16;
    if (*f == '+') {
        uint64_t all = 0;
        if (f[1] == 'v') {
            int64_t many = 0;
            for (int64_t j = at; j < at + n; j++) if (is_ok(a, j)) many += f[2] == 'L' ? ((const int64_t *)a->buffers[2])[j] : ((const int32_t *)a->buffers[2])[j];
            const struct ArrowArray *c = a->children[0];
            return (uint64_t)n * 4 + (c->length ? (uint64_t)((double)weigh(s->children[0], c, c->offset, c->length) / (double)c->length * (double)many) : 0);
        }
        int64_t from = at, len = n;
        if (f[1] == 'l' || f[1] == 'm') { const int32_t *o = a->buffers[1]; from = o ? o[at] : 0; len = o ? o[at + n] - from : 0; }
        else if (f[1] == 'L') { const int64_t *o = a->buffers[1]; from = o ? o[at] : 0; len = o ? o[at + n] - from : 0; }
        else if (f[1] == 'w') { int64_t w = strtoll(f + 3, NULL, 10); from = at * w; len = n * w; }
        for (int64_t i = 0; i < s->n_children; i++) all += weigh(s->children[i], a->children[i], a->children[i]->offset + from, len);
        return all + (f[1] == 's' ? 0 : (uint64_t)n * 4);
    }
    uint64_t text = 0;
    if ((*f == 'u' || *f == 'z') && a->buffers[1]) { const int32_t *o = a->buffers[1]; text = (uint64_t)(o[at + n] - o[at]); }
    if ((*f == 'U' || *f == 'Z') && a->buffers[1]) { const int64_t *o = a->buffers[1]; text = (uint64_t)(o[at + n] - o[at]); }
    if (*f == 'v' && a->n_buffers > 3 && a->length > 0) {      // long texts are in buffers of their own, whose sizes come last
        const int64_t *z = a->buffers[a->n_buffers - 1];
        double long_ones = 0;
        for (int64_t i = 0; z && i < a->n_buffers - 3; i++) long_ones += (double)z[i];
        text = (uint64_t)(long_ones / (double)(a->length + a->offset) * (double)n);
    }
    return text + (uint64_t)n * (uint64_t)width_of(f);
}
// Whether a timestamp or a duration in seconds or milliseconds, however deep, is too far away for microseconds.
static int too_far(const struct ArrowSchema *s, const struct ArrowArray *a, int64_t at, int64_t n) {
    const char *f = s->format;
    if (n <= 0) return 0;
    if (s->dictionary) return too_far(s->dictionary, a->dictionary, a->dictionary->offset, a->dictionary->length);
    if (!strncmp(f, "tss", 3) || !strncmp(f, "tsm", 3) || !strcmp(f, "tDs") || !strcmp(f, "tDm")) {
        const int64_t *q = (const int64_t *)a->buffers[1] + at, most = INT64_MAX / (f[2] == 's' ? 1000000 : 1000);
        for (int64_t i = 0; i < n; i++) if ((q[i] > most || q[i] < -most) && !(f[1] == 's' && (q[i] == INT64_MAX || q[i] == -INT64_MAX)) && is_ok(a, at + i)) return 1;
        return 0;
    }
    if (*f != '+') return 0;
    int64_t from = at, len = n;
    int all = f[1] == 'r' || f[1] == 'v';      // these name their values in any order
    if (f[1] == 'l' || f[1] == 'm') { const int32_t *o = a->buffers[1]; from = o ? o[at] : 0; len = o ? o[at + n] - from : 0; }
    else if (f[1] == 'L') { const int64_t *o = a->buffers[1]; from = o ? o[at] : 0; len = o ? o[at + n] - from : 0; }
    else if (f[1] == 'w') { int64_t w = strtoll(f + 3, NULL, 10); from = at * w; len = n * w; }
    for (int64_t i = 0; i < s->n_children; i++) { const struct ArrowArray *c = a->children[i]; if (too_far(s->children[i], c, all ? c->offset : c->offset + from, all ? c->length : len)) return 1; }
    return 0;
}
// Whether the notes on a schema have the one that pyarrow makes of a pandas DataFrame.
static int names_pandas(const char *m) {
    int32_t n, len;
    if (!m) return 0;
    memcpy(&n, m, 4); m += 4;
    for (int32_t i = 0; i < n * 2; i++) {
        memcpy(&len, m, 4); m += 4;
        if (!(i & 1) && len == 6 && !memcmp(m, "pandas", 6)) return 1;
        m += len;
    }
    return 0;
}
static void add_slice(Lent *l, size_t batch, int64_t from, int64_t n) {
    MORE(l->slices, l->ns, l->cs)
    l->slices[l->ns++] = (Slice){batch, from, n};
    l->groups[l->ng - 1].count++;
    l->groups[l->ng - 1].rows += n;
}
static void add_group(Lent *l) {
    MORE(l->groups, l->ng, l->cg)
    l->groups[l->ng++] = (Group){l->ns, 0, 0};
}
// Takes over the rest of a stream and leaves its columns where they are, for the store `id` to read them in groups of
// about `rows` rows and at most about `bytes` bytes. Returns the number of groups, -2 when the stream fails, or -3 when a
// timestamp does not fit.
int64_t monodons_arrow_lend(uint64_t h, uint64_t id, uint64_t rows, uint64_t bytes) {
    Reader *r = reader(h);
    Lent *l = calloc(1, sizeof *l);
    int64_t most = (int64_t)rows;
    int open = 0;                             // whether the last group takes more small batches
    for (;;) {
        struct ArrowArray b;
        memset(&b, 0, sizeof b);
        if (r->in->get_next(r->in, &b)) {
            const char *e = r->in->get_last_error(r->in);
            if (!e) e = "the Arrow stream failed";
            monodons_say((const uint8_t *)e, strlen(e));
            unlend(l);
            return -2;
        }
        if (!b.release) break;
        MORE(l->batches, l->nb, l->cb)
        l->batches[l->nb++] = b;
        int64_t n = b.length;
        if (n <= 0) continue;
        uint64_t all = 0;
        for (int64_t i = 0; i < r->schema.n_children; i++) {
            if (too_far(r->schema.children[i], b.children[i], b.children[i]->offset + b.offset, n)) { unlend(l); return -3; }
            all += weigh(r->schema.children[i], b.children[i], b.children[i]->offset + b.offset, n);
        }
        int64_t step = most, parts = (int64_t)(all / bytes) + 1;
        if (n / parts < step) step = n / parts > 0 ? n / parts : 1;
        if (step * 2 > n && n <= most) step = n;
        if (n * 2 < most && parts == 1) {
            if (!open || l->groups[l->ng - 1].rows + n > most) { add_group(l); open = 1; }
            add_slice(l, l->nb - 1, 0, n);
            continue;
        }
        open = 0;
        for (int64_t from = 0; from < n; from += step) { add_group(l); add_slice(l, l->nb - 1, from, n - from < step ? n - from : step); }
    }
    l->schema = r->schema;
    l->frame = names_pandas(l->schema.metadata);
    memset(&r->schema, 0, sizeof r->schema);
    l->start = malloc((l->ns + 1) * 8);
    l->start[0] = 0;
    for (size_t i = 0; i < l->ns; i++) l->start[i + 1] = l->start[i] + (uint64_t)l->slices[i].n;
    for (l->step = 0; l->start[l->ns] >> l->step > 2 * l->ns; l->step++) {}
    l->by = malloc(((l->start[l->ns] >> l->step) + 2) * 4);
    for (uint64_t k = 0, i = 0; k <= l->start[l->ns] >> l->step; k++) { while (i + 1 < l->ns && l->start[i + 1] <= k << l->step) i++; l->by[k] = (uint32_t)i; }
    monodons_mem_lend(id, l, unlend);
    return (int64_t)l->ng;
}
uint64_t monodons_arrow_group_rows(uint64_t id, uint64_t g) { return (uint64_t)lent(id)->groups[g].rows; }
uint64_t monodons_arrow_slices(uint64_t id, uint64_t g) { return lent(id)->groups[g].count; }
uint64_t monodons_arrow_group_bytes(uint64_t id, uint64_t g, uint64_t field) {
    Lent *l = lent(id);
    uint64_t all = 0;
    for (size_t k = 0; k < l->groups[g].count; k++) {
        Slice *s = &l->slices[l->groups[g].first + k];
        const struct ArrowArray *b = &l->batches[s->batch], *a = b->children[field];
        all += weigh(l->schema.children[field], a, a->offset + b->offset + s->from, s->n);
    }
    return all;
}
uint64_t monodons_arrow_view(uint64_t id, uint64_t g, uint64_t k, uint64_t field, uint64_t from, uint64_t n);
void monodons_arrow_unview(uint64_t h);
uint64_t monodons_arrow_ok(uint64_t h, uint64_t k, uint8_t *out, size_t n);
uint64_t monodons_arrow_group_nulls(uint64_t id, uint64_t g, uint64_t field) {
    Lent *l = lent(id);
    uint64_t nulls = 0;
    for (size_t k = 0; k < l->groups[g].count; k++) {
        Slice *s = &l->slices[l->groups[g].first + k];
        const struct ArrowArray *b = &l->batches[s->batch], *a = b->children[field];
        const struct ArrowSchema *as = l->schema.children[field];
        if (!strcmp(as->format, "n")) { nulls += (uint64_t)s->n; continue; }
        if (!strcmp(as->format, "+r") || (as->dictionary && (is_odd(as) || (a->dictionary->n_buffers && a->dictionary->buffers[0] && a->dictionary->null_count)))) {
            uint64_t v = monodons_arrow_view(id, g, k, field, 0, (uint64_t)s->n);
            uint8_t *ok = malloc((size_t)s->n + 1);
            nulls += monodons_arrow_ok(v, 0, ok, (size_t)s->n);
            free(ok);
            monodons_arrow_unview(v);
            continue;
        }
        const uint8_t *q = a->n_buffers ? a->buffers[0] : NULL;
        if (!q || a->null_count == 0) continue;
        for (int64_t j = a->offset + b->offset + s->from, end = j + s->n; j < end;) {
            if (!(j & 7) && end - j >= 64) { uint64_t w; memcpy(&w, q + (j >> 3), 8); nulls += 64 - (uint64_t)__builtin_popcountll(w); j += 64; }
            else { nulls += !(q[j >> 3] >> (j & 7) & 1); j++; }
        }
    }
    return nulls;
}
uint64_t monodons_arrow_slice_rows(uint64_t id, uint64_t g, uint64_t k) { Lent *l = lent(id); return (uint64_t)l->slices[l->groups[g].first + k].n; }
// A reader of `n` rows from `from` on of one slice of one column of a group, for the functions below. Any number of
// threads may have one.
uint64_t monodons_arrow_view(uint64_t id, uint64_t g, uint64_t k, uint64_t field, uint64_t from, uint64_t n) {
    Lent *l = lent(id);
    Slice *s = &l->slices[l->groups[g].first + k];
    const struct ArrowArray *b = &l->batches[s->batch], *a = b->children[field];
    Reader *r = calloc(1, sizeof *r);
    walk(r, l->schema.children[field], a, a->offset + b->offset + s->from + (int64_t)from, (int64_t)n);
    return (uint64_t)(uintptr_t)r;
}
void monodons_arrow_unview(uint64_t h) { let_go(reader(h)); free(reader(h)->nodes); free(reader(h)); }
void monodons_arrow_close(uint64_t h) {
    Reader *r = reader(h);
    if (r->schema.release) r->schema.release(&r->schema);
    if (r->in->release) r->in->release(r->in);
    free(r->nodes);
    free(r);
}
// Bits per value of a column that goes out as it came in, 32 for a text's offsets, or 0 when it has to be read.
static int same_out(const struct ArrowSchema *s) {
    const char *f = s->format;
    if (s->dictionary || is_bool8(s)) return 0;
    if (!strcmp(f, "tdD") || !strcmp(f, "u") || !strcmp(f, "z")) return 32;
    if (!strcmp(f, "ttu") || !strncmp(f, "tsu:", 4)) return 64;
    if (!f[0] || f[1]) return 0;
    switch (*f) { case 'b': return 1; case 'c': case 'C': return 8; case 's': case 'S': return 16; case 'i': case 'I': case 'f': return 32; case 'l': case 'L': case 'g': return 64; default: return 0; }
}
// Whether `monodons_arrow_pass` can take rows of a column of a group.
uint32_t monodons_arrow_passes(uint64_t id, uint64_t g, uint64_t field) { Lent *l = lent(id); return l->groups[g].count == 1 && same_out(l->schema.children[field]); }
static void free_borrowed(struct ArrowArray *a) {
    Borrowed *b = a->private_data;
    uint64_t id = b->id;
    for (int i = 0; i < 3; i++) if (b->mine >> i & 1) free((void *)(uintptr_t)b->b.bufs[i]);
    free(a->children);
    free(b);
    a->release = NULL;
    if (id) monodons_mem_drop(id);
}
#define PASS(T) { const T *restrict v = (const T *)c->buffers[1] + at; T *restrict q = cut(p, a, n * sizeof(T) + 8); a->buffers[1] = q; made += (int64_t)(n * sizeof(T)); for (size_t k = 0; k < n; k++) q[k] = v[sel[k]]; }
// Adds the rows `sel` after row `from` of a group's column to the array at `up`, straight from where the caller has them, or with
// `all` the `most` rows from there on, which then stay where they are. Returns as `monodons_arrow_gather`.
int64_t monodons_arrow_pass(uint64_t up, uint64_t id, uint64_t g, uint64_t field, uint64_t from, int32_t all, uint64_t most, const uint32_t *restrict sel, size_t n) {
    Lent *l = lent(id);
    Slice *s = &l->slices[l->groups[g].first];
    const struct ArrowArray *b = &l->batches[s->batch], *c = b->children[field];
    const struct ArrowSchema *cs = l->schema.children[field];
    struct ArrowArray *p = (struct ArrowArray *)(uintptr_t)up;
    size_t at = (size_t)(c->offset + b->offset + s->from) + from;
    const uint8_t *bits = c->null_count != 0 ? c->buffers[0] : NULL;
    int width = same_out(cs), text = *cs->format == 'u' || *cs->format == 'z';
    if (all && l->frame) return -2;
    int views = text && in_views(p);
    const uint8_t *vals = c->buffers[1];
    const int32_t *offs = text ? (const int32_t *)c->buffers[1] : NULL;
    static const uint8_t none[8];
    int64_t gone = 0;                         // how many are NULL
    if (all && bits) for (size_t j = at; j < at + most; j++) if (!(bits[j >> 3] >> (j & 7) & 1)) {
        // What lies under a NULL goes to nobody, so that such rows are picked instead.
        if (text ? offs[j + 1] > offs[j] : width == 1 ? vals[j >> 3] >> (j & 7) & 1 : memcmp(vals + j * (size_t)(width / 8), none, (size_t)width / 8)) return -2;
        gone++;
    }
    struct ArrowArray *a = calloc(1, sizeof *a);
    p->children[p->n_children++] = a;
    if (all) {
        // Nothing of the rows before and after them goes along: whoever gets a buffer can read all of it.
        Borrowed *w = calloc(1, sizeof *w);
        w->id = id;
        if (gone) { w->b.bufs[0] = some_bits(bits, at, most); w->mine = 1; }
        a->length = (int64_t)most;
        a->null_count = gone;
        a->n_buffers = text ? 3 : 2;
        a->buffers = w->b.bufs;
        a->private_data = w;
        a->release = free_borrowed;
        a->children = calloc(1, sizeof *a->children);
        if (text) {
            uint64_t len = 0;
            const uint8_t *t = c->buffers[2] && most ? (const uint8_t *)c->buffers[2] + offs[at] : NULL, *end = t ? t + (offs[at + most] - offs[at]) : NULL;
            w->mine |= 2;
            if (views) {
                Text *q = malloc(most * sizeof *q + 16);
                for (size_t k = 0; k < most; k++) {
                    size_t j = at + k;
                    q[k] = t ? one_text(t + (offs[j] - offs[at]), (size_t)(offs[j + 1] - offs[j]), end) : (Text){.at = {0, 1, NULL}};
                    len += q[k].at.len > INSIDE ? q[k].at.len : 0;
                }
                w->b.size = end - t;
                w->b.bufs[1] = q;
                view_texts(p, a, q, most, len, t);
            } else {
                int32_t *q = malloc((most + 1) * 4);
                q[0] = 0;
                for (size_t k = 0; k < most; k++) q[k + 1] = offs[at + k + 1] - offs[at];
                len = (uint64_t)q[most];
                w->b.bufs[1] = q;
                w->b.bufs[2] = len ? t : none;
            }
            if (!len) w->id = 0;              // nothing in it is the caller's
        } else if (width == 1) {
            w->b.bufs[1] = some_bits(vals, at, most);
            w->mine |= 2;
            w->id = 0;
        } else w->b.bufs[1] = vals + at * (size_t)(width / 8);
        if (w->id) monodons_mem_keep(id);
        return 0;
    }
    int64_t made = 0;
    array(a, n, text ? 3 : 2, 0);
    if (bits) {
        uint8_t *q = cut0(p, a, n / 8 + 8);
        int64_t nulls = 0;
        uint32_t v = 0;
        for (size_t k = 0; k < n; k++) { size_t j = at + sel[k], is = bits[j >> 3] >> (j & 7) & 1; BIT(is) nulls += !is; }
        LAST_BITS()
        if (nulls) { a->buffers[0] = q; a->null_count = nulls; made += (int64_t)n / 8; } else uncut(a->private_data, q);
    }
    if (text) {
        const int32_t *o = (const int32_t *)c->buffers[1];
        const uint8_t *t = c->buffers[2];
        if (views) {
            Text *q = cut(p, a, n * sizeof *q + 16);
            const uint8_t *end = n ? t + o[(size_t)(c->offset + b->offset + s->from + s->n)] : t;
            uint64_t len = 0;
            a->buffers[1] = q;
            for (size_t k = 0; k < n; k++) {
                size_t j = at + sel[k], w = bits && !(bits[j >> 3] >> (j & 7) & 1) ? 0 : (size_t)(o[j + 1] - o[j]);
                q[k] = one_text(t + o[j], w, end);
                len += w > INSIDE ? w : 0;
                if (len > most) return -1;
            }
            view_texts(p, a, q, n, len, NULL);
            return made + (int64_t)(len + n * sizeof *q);
        }
        uint32_t *where = malloc(n * 4 + 8);
        int32_t *q = cut(p, a, (n + 1) * 4 + 8);
        uint64_t len = 0;
        size_t first = o ? (size_t)o[at] : 0, end = first;
        a->buffers[1] = q;
        for (size_t k = 0; k < n; k++) {
            size_t j = at + sel[k], w = (size_t)(o[j + 1] - o[j]);
            q[k] = (int32_t)len;
            where[k] = (uint32_t)((size_t)o[j] - first);
            if (bits && !(bits[j >> 3] >> (j & 7) & 1)) w = 0;
            if ((size_t)o[j] + w > end) end = (size_t)o[j] + w;
            len += w;
            if (len > most) { free(where); return -1; }
        }
        q[n] = (int32_t)len;
        uint8_t *x = cut(p, a, len + 24);
        a->buffers[2] = x;
        put_texts(x, q, where, NULL, 1, n, t + first, end - first);
        free(where);
        return made + (int64_t)(len + n * 4);
    }
    switch (width) {
    case 1: {
        const uint8_t *x = c->buffers[1];
        uint8_t *q = cut0(p, a, n / 8 + 8);
        uint32_t v = 0;
        a->buffers[1] = q;
        for (size_t k = 0; k < n; k++) { size_t j = at + sel[k]; BIT(x[j >> 3] >> (j & 7) & 1) }
        LAST_BITS()
        clear_nulls(a, 0);
        return made + (int64_t)n / 8;
    }
    case 8: PASS(uint8_t) break;
    case 16: PASS(uint16_t) break;
    case 32: PASS(uint32_t) break;
    default: PASS(uint64_t)
    }
    clear_nulls(a, (size_t)width / 8);
    return made;
}
// ---- rows of a whole table by their numbers, wherever they are
// One column of a slice, whose values are found with the number a row has in the table.
typedef struct { const uint8_t *v, *bits, *text, *end; int64_t off; } Far;
// Only of a table that somebody lent: one of our own has no slices.
uint32_t monodons_arrow_reaches(uint64_t id, uint64_t field) { Lent *l = lent(id); return l && l->ns <= 1024 && l->start[l->ns] < 0xFFFFFFFFu && same_out(l->schema.children[field]); }
static Far *far_of(Lent *l, uint64_t field, int *bits) {
    Far *w = malloc((l->ns + 1) * sizeof *w);
    const char *f = l->schema.children[field]->format;
    *bits = 0;
    for (size_t i = 0; i < l->ns; i++) {
        Slice *s = &l->slices[i];
        const struct ArrowArray *b = &l->batches[s->batch], *c = b->children[field];
        w[i].off = c->offset + b->offset + s->from - (int64_t)l->start[i];
        w[i].v = c->buffers[1];
        w[i].bits = c->null_count != 0 ? c->buffers[0] : NULL;
        *bits |= w[i].bits != NULL;
        w[i].text = *f == 'u' || *f == 'z' ? c->buffers[2] : NULL;
        w[i].end = w[i].text ? w[i].text + ((const int32_t *)c->buffers[1])[c->offset + b->offset + s->from + s->n] : NULL;
    }
    return w;
}
// What it takes to find the slice that a row is in, by value, so that it stays at hand.
typedef struct { const uint32_t *by; const uint64_t *start; const Far *w; int step; } Find;
static inline Find finder(const Lent *l, const Far *w) { return (Find){ l->by, l->start, w, l->step }; }
static inline const Far *far_at(Find s, uint64_t r) { size_t i = s.by[r >> s.step]; while (s.start[i + 1] <= r) i++; return s.w + i; }
static inline int far_ok(const Far *x, uint64_t r) { size_t j = (size_t)((int64_t)r + x->off); return !x->bits || (x->bits[j >> 3] >> (j & 7) & 1); }
// So many values are asked for before the first is looked at: they lie anywhere in the table, and memory brings many at a time.
enum { AHEAD = 32 };
// A table in one piece needs no search.
#define FAR(T, TO) if (l->ns == 1 && !gaps) { \
    const T *restrict first = (const T *)(const void *)w->v + w->off; \
    enum { is = 1 }; \
    size_t k = 0; \
    for (; k + AHEAD < n; k++) { __builtin_prefetch(first + sel[k + AHEAD]); T v = first[sel[k]]; TO; } \
    for (; k < n; k++) { T v = first[sel[k]]; TO; } \
} else for (size_t z = 0; z < n; z += AHEAD) { \
    const T *at[AHEAD]; \
    size_t end = n - z < AHEAD ? n : z + AHEAD; \
    for (size_t k = z; k < end; k++) { size_t is = !gaps || sel[k] != 0xFFFFFFFFu; uint64_t r = sel[k] & (0 - is); const Far *x = far_at(s, r); at[k - z] = (const T *)(const void *)x->v + ((int64_t)r + x->off); __builtin_prefetch(at[k - z]); } \
    for (size_t k = z; k < end; k++) { size_t is = !gaps || sel[k] != 0xFFFFFFFFu; T v = *at[k - z]; TO; } }
// How many rows from `sel[k]` on follow one another in the table and lie in the slice `x`, when all of `sel` do.
static inline size_t far_run(Find s, const Far *x, const uint32_t *sel, size_t k, size_t n) { uint64_t left = s.start[x - s.w + 1] - sel[k]; return left < n - k ? (size_t)left : n - k; }
static int in_a_row(const uint32_t *sel, size_t n) {
    uint32_t off = 0;
    if (!n || sel[n - 1] - sel[0] != n - 1) return 0;
    for (size_t k = 0; k < n; k++) off |= sel[k] ^ (sel[0] + (uint32_t)k);
    return !off;
}
// Adds the rows `sel` of a whole table's column to the array at `up`. Returns as `monodons_arrow_gather`.
int64_t monodons_arrow_reach(uint64_t up, uint64_t id, uint64_t field, int32_t gaps, uint64_t most, const uint32_t *restrict sel, size_t n) {
    Lent *l = lent(id);
    struct ArrowArray *p = (struct ArrowArray *)(uintptr_t)up, *a = calloc(1, sizeof *a);
    int width = same_out(l->schema.children[field]), bits;
    Far *w = far_of(l, field, &bits);
    const Find s = finder(l, w);
    int text = w[0].text != NULL || *l->schema.children[field]->format == 'u' || *l->schema.children[field]->format == 'z';
    int64_t made = 0;
    int row = !gaps && width > 1 && in_a_row(sel, n);
    p->children[p->n_children++] = a;
    array(a, n, text ? 3 : 2, 0);
    if (bits || gaps) {
        uint8_t *q = cut0(p, a, n / 8 + 8);
        int64_t nulls = 0;
        for (size_t k = 0; k < n; k++) { size_t is = sel[k] != 0xFFFFFFFFu && far_ok(far_at(s, sel[k]), sel[k]); q[k >> 3] |= (uint8_t)(is << (k & 7)); nulls += !is; }
        if (nulls) { a->buffers[0] = q; a->null_count = nulls; made += (int64_t)n / 8; } else uncut(a->private_data, q);
    }
    if (text && row && !bits && !in_views(p)) {
        int32_t *q = cut(p, a, (n + 1) * 4 + 8);
        uint64_t len = 0;
        a->buffers[1] = q;
        for (size_t k = 0, m; k < n; k += m) {
            const Far *x = far_at(s, sel[k]);
            const int32_t *restrict o = (const int32_t *)(const void *)x->v + ((int64_t)sel[k] + x->off);
            m = far_run(s, x, sel, k, n);
            if (len + (uint64_t)(o[m] - o[0]) > most) { free(w); return -1; }
            for (size_t i = 0; i < m; i++) q[k + i] = o[i] - o[0] + (int32_t)len;
            len += (uint64_t)(o[m] - o[0]);
        }
        q[n] = (int32_t)len;
        uint8_t *t = cut(p, a, len + 24);
        a->buffers[2] = t;
        for (size_t k = 0, m; k < n; k += m) {
            const Far *x = far_at(s, sel[k]);
            m = far_run(s, x, sel, k, n);
            memcpy(t + q[k], x->text + ((const int32_t *)(const void *)x->v)[(int64_t)sel[k] + x->off], (size_t)(q[k + m] - q[k]));
        }
        free(w);
        return made + (int64_t)(len + n * 4);
    }
    if (text) {
        const Far *in[AHEAD];
        uint64_t len = 0;
        if (in_views(p)) {
            Text *q = cut(p, a, n * sizeof *q + 16);
            a->buffers[1] = q;
            for (size_t k = 0; k < n; k++) {
                if (k % AHEAD == 0) for (size_t j = k; j < n && j < k + AHEAD; j++) if (sel[j] != 0xFFFFFFFFu) {
                    const Far *x = in[j - k] = far_at(s, sel[j]);
                    __builtin_prefetch((const int32_t *)(const void *)x->v + ((int64_t)sel[j] + x->off));
                }
                if (sel[k] == 0xFFFFFFFFu || !far_ok(in[k % AHEAD], sel[k])) { q[k] = (Text){.at = {0, 1, NULL}}; continue; }
                const Far *x = in[k % AHEAD];
                const int32_t *o = (const int32_t *)(const void *)x->v + ((int64_t)sel[k] + x->off);
                q[k] = one_text(x->text + o[0], (size_t)(o[1] - o[0]), x->end);
                __builtin_prefetch(q[k].at.s);
                len += q[k].at.len > INSIDE ? q[k].at.len : 0;
                if (len > most) { free(w); return -1; }
            }
            free(w);
            view_texts(p, a, q, n, len, NULL);
            return made + (int64_t)(len + n * sizeof *q);
        }
        const uint8_t **from = malloc(n * sizeof *from + 8);
        int32_t *q = cut(p, a, (n + 1) * 4 + 8);
        a->buffers[1] = q;
        for (size_t k = 0; k < n; k++) {
            if (k % AHEAD == 0) for (size_t j = k; j < n && j < k + AHEAD; j++) if (sel[j] != 0xFFFFFFFFu) {
                const Far *x = in[j - k] = far_at(s, sel[j]);
                __builtin_prefetch((const int32_t *)(const void *)x->v + ((int64_t)sel[j] + x->off));
            }
            q[k] = (int32_t)len;
            if (sel[k] == 0xFFFFFFFFu) { from[k] = NULL; continue; }
            const Far *x = in[k % AHEAD];
            const int32_t *o = (const int32_t *)(const void *)x->v + ((int64_t)sel[k] + x->off);
            size_t one = far_ok(x, sel[k]) ? (size_t)(o[1] - o[0]) : 0;
            from[k] = x->text + o[0];
            // By its last bit it is known that 16 bytes cannot be read there.
            if (x->text + o[0] + 16 > x->end) q[k] |= (int32_t)0x80000000;
            len += one;
            if (len > most) { free(from); free(w); return -1; }
        }
        q[n] = (int32_t)len;
        uint8_t *t = cut(p, a, len + 24);
        a->buffers[2] = t;
        for (size_t k = 0; k < n; k++) {
            if (k + AHEAD < n) __builtin_prefetch(from[k + AHEAD]);
            int near = q[k] < 0;
            q[k] &= 0x7FFFFFFF;
            size_t one = (size_t)((q[k + 1] & 0x7FFFFFFF) - q[k]);
            if (one <= 16 && one && !near) { uint64_t y, z; memcpy(&y, from[k], 8); memcpy(&z, from[k] + 8, 8); memcpy(t + q[k], &y, 8); memcpy(t + q[k] + 8, &z, 8); }
            else if (one) memcpy(t + q[k], from[k], one);
        }
        memset(t + len, 0, 16);
        free(from);
        free(w);
        return made + (int64_t)(len + n * 4);
    }
#define FAR_OUT(T) { T *restrict q = cut(p, a, n * sizeof(T) + 8); a->buffers[1] = q; made += (int64_t)(n * sizeof(T)); \
    if (row) for (size_t i = 0, m; i < n; i += m) { const Far *x = far_at(s, sel[i]); m = far_run(s, x, sel, i, n); memcpy(q + i, (const T *)(const void *)x->v + ((int64_t)sel[i] + x->off), m * sizeof(T)); } \
    else FAR(T, q[k] = is ? v : 0) }
    switch (width) {
    case 1: {
        uint8_t *q = cut0(p, a, n / 8 + 8);
        a->buffers[1] = q;
        for (size_t k = 0; k < n; k++) if (sel[k] != 0xFFFFFFFFu) { const Far *x = far_at(s, sel[k]); size_t j = (size_t)((int64_t)sel[k] + x->off); q[k >> 3] |= (uint8_t)((x->v[j >> 3] >> (j & 7) & 1) << (k & 7)); }
        made += (int64_t)n / 8;
        break;
    }
    case 8: FAR_OUT(uint8_t) break;
    case 16: FAR_OUT(uint16_t) break;
    case 32: FAR_OUT(uint32_t) break;
    default: FAR_OUT(uint64_t)
    }
    clear_nulls(a, (size_t)width / 8);
    free(w);
    return made;
}
static uint64_t far_nulls(const Lent *l, const Far *w, const uint32_t *restrict sel, size_t n, uint8_t *restrict ok) {
    const Find s = finder(l, w);
    uint64_t nulls = 0;
    for (size_t k = 0; k < n; k++) { ok[k] = sel[k] != 0xFFFFFFFFu && far_ok(far_at(s, sel[k]), sel[k]); nulls += !ok[k]; }
    return nulls;
}
uint64_t monodons_arrow_reach_nulls(uint64_t id, uint64_t field, const uint32_t *sel, size_t n, uint8_t *ok, size_t nok) {
    int bits;
    Far *w = far_of(lent(id), field, &bits);
    uint64_t nulls = far_nulls(lent(id), w, sel, nok < n ? nok : n, ok);
    free(w);
    return nulls;
}
// The same as numbers: which of the three gets them depends on the type. Returns how many are null, for which `ok` has 0.
uint64_t monodons_arrow_reach_nums(uint64_t id, uint64_t field, int32_t gaps, const uint32_t *restrict sel, size_t n, int64_t *restrict i, size_t ni, double *restrict f, size_t nf, uint8_t *restrict b, size_t nb, uint8_t *restrict ok, size_t nok) {
    Lent *l = lent(id);
    int bits;
    Far *w = far_of(l, field, &bits);
    const Find s = finder(l, w);
    const char *c = l->schema.children[field]->format;
    (void)ni; (void)nf; (void)nb; (void)nok;
    uint64_t nulls = far_nulls(l, w, sel, n, ok);
    switch (*c) {
    case 'b': for (size_t k = 0; k < n; k++) { b[k] = 0; if (sel[k] != 0xFFFFFFFFu) { const Far *x = far_at(s, sel[k]); size_t j = (size_t)((int64_t)sel[k] + x->off); b[k] = x->v[j >> 3] >> (j & 7) & 1; } } break;
    case 'c': FAR(int8_t, i[k] = is ? v : 0) break;
    case 'C': FAR(uint8_t, i[k] = is ? v : 0) break;
    case 's': FAR(int16_t, i[k] = is ? v : 0) break;
    case 'S': FAR(uint16_t, i[k] = is ? v : 0) break;
    case 'i': FAR(int32_t, i[k] = is ? v : 0) break;
    case 'I': FAR(uint32_t, i[k] = is ? v : 0) break;
    case 'f': FAR(float, f[k] = is ? v : 0) break;
    case 'g': FAR(double, f[k] = is ? v : 0) break;
    default: if (!strcmp(c, "tdD")) FAR(int32_t, i[k] = is ? v : 0) else FAR(int64_t, i[k] = is ? v : 0)
    }
    free(w);
    return nulls;
}
// The same for texts: without room in `out` where each of them ends, and how many bytes they are together; then the bytes.
uint64_t monodons_arrow_reach_text(uint64_t id, uint64_t field, const uint32_t *restrict sel, size_t n, uint32_t *restrict off, size_t noff, uint8_t *restrict out, size_t nout) {
    Lent *l = lent(id);
    int bits;
    Far *w = far_of(l, field, &bits);
    const Find s = finder(l, w);
    uint64_t len = 0;
    for (size_t k = 0; k < n; k++) {
        if (!nout && k < noff) off[k] = (uint32_t)len;
        if (sel[k] == 0xFFFFFFFFu) continue;
        const Far *x = far_at(s, sel[k]);
        if (!far_ok(x, sel[k])) continue;
        const int32_t *o = (const int32_t *)(const void *)x->v + ((int64_t)sel[k] + x->off);
        size_t one = (size_t)(o[1] - o[0]);
        if (nout) memcpy(out + len, x->text + o[0], one);
        len += one;
    }
    if (!nout && n < noff) off[n] = (uint32_t)len;
    free(w);
    return len;
}
uint64_t monodons_arrow_rows(uint64_t h, uint64_t k) { return (uint64_t)reader(h)->nodes[k].n; }
uint32_t monodons_arrow_is_bool8(uint64_t h, uint64_t k) { return is_bool8(reader(h)->nodes[k].s); }
void monodons_arrow_bools(uint64_t h, uint64_t k, uint8_t *out, size_t n) {
    Node *d = &reader(h)->nodes[k];
    const uint8_t *q = d->a->buffers[1];
    for (size_t i = 0; i < n; i++) { size_t j = (size_t)d->at + i; out[i] = q[j >> 3] >> (j & 7) & 1; }
}
static int64_t floor_div(int64_t a, int64_t b) { int64_t q = a / b; return a % b < 0 ? q - 1 : q; }
#define COPY(T, X) { const T *q = (const T *)d->a->buffers[1] + d->at; for (size_t i = 0; i < n; i++) out[i] = (int64_t)(X); }
// Whole numbers, and dates in days, times and timestamps in microseconds.
void monodons_arrow_ints(uint64_t h, uint64_t k, int64_t *out, size_t n) {
    Node *d = &reader(h)->nodes[k];
    const char *f = d->s->format;
    if (!n) return;
    if (*f == 't') {
        if (f[1] == 'd' && f[2] == 'D') COPY(int32_t, q[i])
        else if (f[1] == 'd') COPY(int64_t, floor_div(q[i], 86400000))
        else if (f[1] == 't' && f[2] == 's') COPY(int32_t, (int64_t)q[i] * 1000000)
        else if (f[1] == 't' && f[2] == 'm') COPY(int32_t, (int64_t)q[i] * 1000)
        else if (f[2] == 's' || f[2] == 'm') {
            const int64_t *q = (const int64_t *)d->a->buffers[1] + d->at, by = f[2] == 's' ? 1000000 : 1000;
            // Infinite in every unit; `lend` has refused what microseconds cannot hold.
            for (size_t i = 0; i < n; i++) if (q[i] == INT64_MAX || q[i] == -INT64_MAX) out[i] = q[i]; else (void)__builtin_mul_overflow(q[i], by, &out[i]);
        }
        else if (f[2] == 'u') COPY(int64_t, q[i])
        else COPY(int64_t, q[i])
        return;
    }
    switch (*f) {
    case 'c': COPY(int8_t, q[i]) break;
    case 'C': COPY(uint8_t, q[i]) break;
    case 's': COPY(int16_t, q[i]) break;
    case 'S': COPY(uint16_t, q[i]) break;
    case 'i': COPY(int32_t, q[i]) break;
    case 'I': COPY(uint32_t, q[i]) break;
    default: COPY(int64_t, q[i])
    }
}
int64_t monodons_within(const void *q, int width, int sign, size_t step, int64_t lo, int64_t hi, int not, const uint8_t *bits, int64_t bit, const uint32_t *pick, size_t n, uint32_t *to);
int64_t monodons_like(int width, const void *at, const uint8_t *text, const void *const *more, const uint8_t *x, const uint32_t *len, size_t parts, uint32_t how, const uint8_t *bits, int64_t bit, const uint32_t *pick, size_t n, uint32_t *to);
int64_t monodons_same_texts(int width, const void *at, const uint8_t *text, const void *const *more, const uint8_t *x, size_t len, int not, const uint8_t *bits, int64_t bit, const uint32_t *pick, size_t n, uint32_t *to);
void monodons_fold(const void *q, int width, int sign, size_t step, int64_t base, const uint8_t *bits, int64_t bit, const uint8_t *bytes, uint32_t what, int64_t *to, size_t n);
// The whole numbers of a view as they lie: how wide each is, whether it has a sign, and how many places the next one is
// away. NULL when they mean something else than they say.
static const void *plain_ints(const Node *d, int *w, int *sign, size_t *step) {
    const char *f = d->s->format;
    *step = 1;
    *sign = !strchr("CSI", *f);
    if (d->s->dictionary) return NULL;
    if (*f == 'c' || *f == 'C') *w = 1;
    else if (*f == 's' || *f == 'S') *w = 2;
    else if (*f == 'i' || *f == 'I' || !strcmp(f, "tdD")) *w = 4;
    else if (*f == 'l' || !strncmp(f, "tsu", 3) || !strcmp(f, "ttu")) *w = 8;
    else if (*f == 'd' && !strchr(strchr(f, ',') + 1, ',')) *w = 8, *step = 2;  // the lower half of 128 bits, which is all there is to those of up to 18 digits
    else return NULL;
    return (const uint8_t *)d->a->buffers[1] + (size_t)d->at * (size_t)*w * *step;
}
// Adds up the numbers of the first field of a view where they are, as `monodons_fold`. Returns 0 when they need to be read first.
uint32_t monodons_arrow_fold(uint64_t h, uint32_t what, int64_t *to, size_t five) {
    Node *d = &reader(h)->nodes[0];
    size_t step;
    int w, sign;
    const void *q = d->n > 0 && five >= 5 ? plain_ints(d, &w, &sign, &step) : NULL;
    if (!q) return 0;
    monodons_fold(q, w, sign, step, 0, d->a->null_count != 0 ? d->a->buffers[0] : NULL, d->at, NULL, what, to, (size_t)d->n);
    return 1;
}
// Finds the rows of a view whose number is from `lo` to `hi`, or with `not` is not, among all or the rows `pick`, as `within`
// in mem.c. With no room in `to` it only counts them. Returns how many, or -1 when they need to be read first.
int64_t monodons_arrow_within(uint64_t h, int64_t lo, int64_t hi, uint32_t not, const uint32_t *pick, size_t m, uint32_t *to, size_t room) {
    Node *d = &reader(h)->nodes[0];
    size_t step, n = m ? m : (size_t)d->n;
    int w, sign;
    const void *q = n && (!room || n <= room) ? plain_ints(d, &w, &sign, &step) : NULL;
    if (!q) return -1;
    return monodons_within(q, w, sign, step, lo, hi, (int)not, d->a->null_count != 0 ? d->a->buffers[0] : NULL, d->at, m ? pick : NULL, n, room ? to : NULL);
}
// The same for floats, between numbers that stand for them as `within_real` in mem.c wants them.
int64_t monodons_within_real(const void *q, int width, int64_t lo, int64_t hi, int not, const uint8_t *bits, int64_t bit, const uint32_t *pick, size_t n, uint32_t *to);
static const void *plain_reals(const Node *d, int *w) {
    const char f = *d->s->format;
    if (d->s->dictionary || (f != 'f' && f != 'g')) return NULL;
    *w = f == 'f' ? 4 : 8;
    return (const uint8_t *)d->a->buffers[1] + (size_t)d->at * (size_t)*w;
}
void monodons_add_reals(const void *q, int width, const uint8_t *bits, int64_t bit, const uint8_t *bytes, int loose, int64_t *to, size_t n);
// Adds up the floats of a view where they are, as `monodons_add_reals`. Returns 0 when they need to be read first.
uint32_t monodons_arrow_add_reals(uint64_t h, uint32_t loose, int64_t *to, size_t two) {
    Node *d = &reader(h)->nodes[0];
    int w;
    const void *q = d->n > 0 && two >= 2 ? plain_reals(d, &w) : NULL;
    if (!q) return 0;
    monodons_add_reals(q, w, d->a->null_count != 0 ? d->a->buffers[0] : NULL, d->at, NULL, (int)loose, to, (size_t)d->n);
    return 1;
}
int64_t monodons_arrow_within_real(uint64_t h, int64_t lo, int64_t hi, uint32_t not, const uint32_t *pick, size_t m, uint32_t *to, size_t room) {
    Node *d = &reader(h)->nodes[0];
    size_t n = m ? m : (size_t)d->n;
    int w;
    const void *q = n && (!room || n <= room) ? plain_reals(d, &w) : NULL;
    if (!q) return -1;
    return monodons_within_real(q, w, lo, hi, (int)not, d->a->null_count != 0 ? d->a->buffers[0] : NULL, d->at, m ? pick : NULL, n, room ? to : NULL);
}
int64_t monodons_belt(const void *q, int real, int width, int sign, size_t step, int64_t base, int64_t flip, const uint8_t *bits, int64_t bit, const uint8_t *bytes, int64_t lo, int64_t hi, size_t n, uint64_t *to, size_t room, int64_t *tell);
// What a quantile looks for among the numbers of a view, as `monodons_belt`, or -1 when they need to be read first.
int64_t monodons_arrow_belt(uint64_t h, int64_t flip, int64_t lo, int64_t hi, uint64_t *to, size_t room, int64_t *tell, size_t three) {
    Node *d = &reader(h)->nodes[0];
    size_t step = 1;
    int w = 0, sign = 1, real = 1;
    const void *q = d->n > 0 && room >= 16 && three >= 3 ? plain_reals(d, &w) : NULL;
    if (!q && d->n > 0 && room >= 16 && three >= 3) { real = 0; q = plain_ints(d, &w, &sign, &step); }
    if (!q) return -1;
    return monodons_belt(q, real, w, sign, step, 0, flip, d->a->null_count != 0 ? d->a->buffers[0] : NULL, d->at, NULL, lo, hi, (size_t)d->n, to, room, tell);
}
// How wide the places of the texts of a view are, or 0 when they do not lie there as texts.
static int plain_texts(const Node *d) {
    const char *f = d->s->format;
    int w = !strcmp(f, "u") ? 4 : !strcmp(f, "U") ? 8 : !strcmp(f, "vu") ? 16 : 0;
    return d->s->dictionary || !d->a->buffers[1] ? 0 : w;
}
#define WHERE(d, w) w, (const uint8_t *)(d)->a->buffers[1] + (d)->at * w, (d)->a->buffers[2], (d)->a->buffers + 2
#define NULLS(d) (d)->a->null_count != 0 ? (d)->a->buffers[0] : NULL, (d)->at
// The same for texts that are the `len` bytes `x`.
int64_t monodons_arrow_same_texts(uint64_t h, const uint8_t *x, size_t len, uint32_t not, const uint32_t *pick, size_t m, uint32_t *to, size_t room) {
    Node *d = &reader(h)->nodes[0];
    size_t n = m ? m : (size_t)d->n;
    int w = plain_texts(d);
    if (!w || !n || (room && n > room)) return -1;
    return monodons_same_texts(WHERE(d, w), x, len, (int)not, NULLS(d), m ? pick : NULL, n, room ? to : NULL);
}
// And for those a pattern fits, as `monodons_like`.
int64_t monodons_arrow_like(uint64_t h, const uint8_t *x, size_t all, const uint32_t *len, size_t parts, uint32_t how, const uint32_t *pick, size_t m, uint32_t *to, size_t room) {
    Node *d = &reader(h)->nodes[0];
    size_t n = m ? m : (size_t)d->n;
    int w = plain_texts(d);
    (void)all;
    if (!w || !n || (room && n > room)) return -1;
    return monodons_like(WHERE(d, w), x, len, parts, how, NULLS(d), m ? pick : NULL, n, room ? to : NULL);
}
// The numbers of the rows `rows` of the first field of a view, from where they are, into `out`, with the upper halves of
// 128 bits in `hi` if there is room, or into `real`; and in `ok` which of them are not null. Returns 0 when they need to be
// read first.
#define PICK(T, TO) { const T *q = p; for (size_t i = 0; i < n; i++) TO[i] = q[(size_t)rows[i] * step]; }
uint32_t monodons_arrow_pick(uint64_t h, const uint32_t *rows, size_t n, int64_t *out, size_t nout, int64_t *hi, size_t nhi, double *real, size_t nreal, uint8_t *ok, size_t nok) {
    Node *d = &reader(h)->nodes[0];
    const char *f = d->s->format;
    size_t step = 1;
    int w, sign;
    if (nreal) {
        if (d->s->dictionary || (*f != 'f' && *f != 'g')) return 0;
        const void *p = (const uint8_t *)d->a->buffers[1] + (size_t)d->at * (*f == 'f' ? 4 : 8);
        if (*f == 'f') PICK(float, real) else PICK(double, real)
    } else {
        const void *p = plain_ints(d, &w, &sign, &step);
        if (!p || !nout || (nhi && step != 2)) return 0;
        if (nhi) { const int64_t *q = p; for (size_t i = 0; i < n; i++) hi[i] = q[2 * (size_t)rows[i] + 1]; }
        if (w == 1) { if (sign) PICK(int8_t, out) else PICK(uint8_t, out) }
        else if (w == 2) { if (sign) PICK(int16_t, out) else PICK(uint16_t, out) }
        else if (w == 4) { if (sign) PICK(int32_t, out) else PICK(uint32_t, out) }
        else PICK(int64_t, out)
    }
    if (nok) for (size_t i = 0; i < n; i++) ok[i] = (uint8_t)is_ok(d->a, d->at + rows[i]);
    return 1;
}
// How many bytes the texts of the first field of a view have, of all `n` rows or of those in `rows`, and in `ok` if there is room which of
// them are not null. Returns 0 when they need to be read first.
uint32_t monodons_arrow_lens(uint64_t h, const uint32_t *rows, size_t m, int64_t *out, size_t n, uint8_t *ok, size_t nok) {
    Node *d = &reader(h)->nodes[0];
    const int w = plain_texts(d);
    if (!w) return 0;
    const void *p = (const uint8_t *)d->a->buffers[1] + (size_t)d->at * (size_t)w;
#define LENS(LEN) { if (m) for (size_t i = 0; i < n; i++) { const size_t j = rows[i]; out[i] = LEN; } else for (size_t j = 0; j < n; j++) out[j] = LEN; }
    if (w == 4) { const uint32_t *o = p; LENS((int64_t)(o[j + 1] - o[j])) }
    else if (w == 8) { const int64_t *o = p; LENS(o[j + 1] - o[j]) }
    else { const uint32_t *v = p; LENS((int64_t)v[4 * j]) }
    if (nok) for (size_t i = 0; i < n; i++) {
        ok[i] = (uint8_t)is_ok(d->a, d->at + (int64_t)(m ? rows[i] : i));
        if (!ok[i]) out[i] = 0;
    }
    return 1;
}
static double half(uint16_t x) {
    int e = x >> 10 & 31, m = x & 1023;
    double v = e == 31 ? (m ? NAN : INFINITY) : e ? ldexp(1024 + m, e - 25) : ldexp(m, -24);
    return x >> 15 ? -v : v;
}
void monodons_arrow_floats(uint64_t h, uint64_t k, double *out, size_t n) {
    Node *d = &reader(h)->nodes[k];
    if (*d->s->format == 'f') { const float *q = (const float *)d->a->buffers[1] + d->at; for (size_t i = 0; i < n; i++) out[i] = q[i]; }
    else if (*d->s->format == 'e') { const uint16_t *q = (const uint16_t *)d->a->buffers[1] + d->at; for (size_t i = 0; i < n; i++) out[i] = half(q[i]); }
    else if (n) memcpy(out, (const double *)d->a->buffers[1] + d->at, n * 8);
}
// Months and days, and microseconds, of an interval or a duration.
static void spans(Node *d, int64_t *us, int64_t *md, size_t n) {
    const char *f = d->s->format;
    const uint8_t *q = (const uint8_t *)d->a->buffers[1] + (size_t)d->at * width(f);
    int64_t by = !strcmp(f, "tDs") ? 1000000 : !strcmp(f, "tDm") ? 1000 : 1;
    for (size_t i = 0; i < n; i++) {
        int32_t w[4] = {0};
        int64_t v = 0;
        us[i] = md[i] = 0;
        if (!is_ok(d->a, d->at + (int64_t)i)) continue;
        if (f[1] == 'D') {
            memcpy(&v, q + 8 * i, 8);
            if (f[2] == 'n') us[i] = v / 1000; else us[i] = v * by;         // `lend` has refused what does not fit
            continue;
        }
        if (f[2] == 'M') memcpy(w, q + 4 * i, 4);
        else if (f[2] == 'D') { memcpy(w + 1, q + 8 * i, 8); us[i] = (int64_t)w[2] * 1000; }
        else { memcpy(w, q + 16 * i, 16); memcpy(&v, w + 2, 8); us[i] = v / 1000; }
        md[i] = (int64_t)((uint64_t)(uint32_t)w[0] << 32 | (uint32_t)w[1]);
    }
}
// Decimals of 32, 64 or 128 bits, and intervals.
void monodons_arrow_wide(uint64_t h, uint64_t k, int64_t *lo, size_t n, int64_t *hi, size_t m) {
    Node *d = &reader(h)->nodes[k];
    if (!n) return;
    if (*d->s->format == 't') { spans(d, lo, hi, n); return; }
    size_t w = width(d->s->format);
    if (w < 16) {
        for (size_t i = 0; i < n; i++) {
            lo[i] = w == 4 ? ((const int32_t *)d->a->buffers[1])[d->at + (int64_t)i] : ((const int64_t *)d->a->buffers[1])[d->at + (int64_t)i];
            if (m) hi[i] = lo[i] >> 63;
        }
        return;
    }
    const int64_t *q = (const int64_t *)d->a->buffers[1] + 2 * d->at;
    for (size_t i = 0; i < n; i++) { lo[i] = q[2 * i]; if (m) hi[i] = q[2 * i + 1]; }
}
// Where each list starts among its children's values, and where the last one ends.
void monodons_arrow_offs(uint64_t h, uint64_t k, uint32_t *out, size_t n) {
    Node *d = &reader(h)->nodes[k];
    const char *f = d->s->format;
    if (f[1] == 'w') { int64_t w = strtoll(f + 3, NULL, 10); for (size_t i = 0; i < n; i++) out[i] = (uint32_t)((int64_t)i * w); }
    else if (!d->a->buffers[1]) memset(out, 0, n * 4);
    else if (f[1] == 'L') { const int64_t *q = (const int64_t *)d->a->buffers[1] + d->at; for (size_t i = 0; i < n; i++) out[i] = (uint32_t)(q[i] - q[0]); }
    else { const int32_t *q = (const int32_t *)d->a->buffers[1] + d->at; for (size_t i = 0; i < n; i++) out[i] = (uint32_t)(q[i] - q[0]); }
}
// Text number `j` of an array in any of its forms.
static const uint8_t *text_at(const char *f, const struct ArrowArray *a, int64_t j, uint64_t *len) {
    if (*f == 'v') {
        const uint8_t *v = (const uint8_t *)a->buffers[1] + 16 * j;
        int32_t w[4];
        memcpy(w, v, 16);
        *len = (uint64_t)w[0];
        return w[0] <= 12 ? v + 4 : (const uint8_t *)a->buffers[2 + w[2]] + w[3];
    }
    if (*f == 'U' || *f == 'Z') { const int64_t *o = a->buffers[1]; *len = (uint64_t)(o[j + 1] - o[j]); return (const uint8_t *)a->buffers[2] + o[j]; }
    if (*f == 'w') { int64_t w = strtoll(f + 2, NULL, 10); *len = (uint64_t)w; return (const uint8_t *)a->buffers[1] + j * w; }
    const int32_t *o = a->buffers[1];
    *len = (uint64_t)(o[j + 1] - o[j]);
    return (const uint8_t *)a->buffers[2] + o[j];
}
// Whether a column comes out with its dictionary. One that is larger than what is read of it is looked up instead.
static int by_dict(const Node *d) { return d->s->dictionary && d->a->dictionary->length > 0 && d->a->dictionary->length <= d->n; }
int32_t monodons_arrow_has_nulls(uint64_t h, uint64_t k) {
    Node *d = &reader(h)->nodes[k];
    if (!strcmp(d->s->format, "n")) return 1;
    return (d->a->n_buffers && d->a->buffers[0] && d->a->null_count != 0) || (d->s->dictionary && d->a->dictionary->buffers[0] && d->a->dictionary->null_count != 0);
}
// Writes 1 for each value there is and 0 for each null. Returns how many are null.
uint64_t monodons_arrow_ok(uint64_t h, uint64_t k, uint8_t *out, size_t n) {
    Node *d = &reader(h)->nodes[k];
    const uint8_t *q = d->a->n_buffers ? d->a->buffers[0] : NULL;
    uint64_t nulls = 0;
    if (!strcmp(d->s->format, "n")) { memset(out, 0, n); return n; }
    if (!q) memset(out, 1, n);
    else for (size_t i = 0, j = (size_t)d->at; i < n;) {
        if ((j & 7) || n - i < 8) { nulls += !(out[i++] = q[j >> 3] >> (j & 7) & 1); j++; continue; }
        // Eight at a time: each byte keeps its own bit of the eight, which then moves to the lowest place.
        uint64_t x = q[j >> 3] * 0x0101010101010101u & 0x8040201008040201u;
        x = (x + 0x7F7F7F7F7F7F7F7Fu | x) >> 7 & 0x0101010101010101u;
        memcpy(out + i, &x, 8);
        nulls += 8 - (x * 0x0101010101010101u >> 56);
        i += 8;
        j += 8;
    }
    if (d->s->dictionary && d->a->dictionary->buffers[0]) {
        const struct ArrowArray *t = d->a->dictionary;
        for (size_t i = 0; i < n; i++) if (out[i] && !is_ok(t, t->offset + whole(d->s, d->a, d->at + (int64_t)i))) { out[i] = 0; nulls++; }
    }
    return nulls;
}
// How many bytes of text there are, or of a dictionary's texts.
uint64_t monodons_arrow_text_len(uint64_t h, uint64_t k) {
    Node *d = &reader(h)->nodes[k];
    uint64_t all = 0, len;
    const char *f = d->s->format;
    if (d->s->dictionary && !by_dict(d)) {
        const struct ArrowArray *t = d->a->dictionary;
        for (int64_t j = d->at; j < d->at + d->n; j++) if (is_ok(d->a, j)) {
            int64_t c = t->offset + whole(d->s, d->a, j);
            if (is_ok(t, c)) { text_at(d->s->dictionary->format, t, c, &len); all += len; }
        }
        return all;
    }
    if (strchr("uzUZ", *f) && !d->s->dictionary && d->n) {
        const int32_t *o = d->a->buffers[1];
        const int64_t *l = d->a->buffers[1];
        int large = *f == 'U' || *f == 'Z';
        const uint8_t *q = d->a->buffers[0];
        all = large ? (uint64_t)(l[d->at + d->n] - l[d->at]) : (uint64_t)(o[d->at + d->n] - o[d->at]);
        // Nulls may have a text as well, which nobody is to see.
        if (q) for (int64_t j = d->at; j < d->at + d->n; j++) {
            if (!(j & 7) && q[j >> 3] == 255 && j + 8 <= d->at + d->n) { j += 7; continue; }
            if (!(q[j >> 3] >> (j & 7) & 1)) all -= large ? (uint64_t)(l[j + 1] - l[j]) : (uint64_t)(o[j + 1] - o[j]);
        }
        return all;
    }
    if (d->s->dictionary) {
        const struct ArrowArray *t = d->a->dictionary;
        for (int64_t j = 0; j < t->length; j++) if (is_ok(t, t->offset + j)) { text_at(d->s->dictionary->format, t, t->offset + j, &len); all += len; }
        return all;
    }
    for (int64_t j = d->at; j < d->at + d->n; j++) if (is_ok(d->a, j)) { text_at(d->s->format, d->a, j, &len); all += len; }
    return all;
}
uint64_t monodons_arrow_dict_len(uint64_t h, uint64_t k) { Node *d = &reader(h)->nodes[k]; return by_dict(d) ? (uint64_t)d->a->dictionary->length : 0; }
void monodons_arrow_text(uint64_t h, uint64_t k, uint32_t *off, size_t noff, uint8_t *out, size_t cap) {
    Node *d = &reader(h)->nodes[k];
    const struct ArrowArray *a = d->s->dictionary ? d->a->dictionary : d->a;
    const char *f = d->s->dictionary ? d->s->dictionary->format : d->s->format;
    int64_t at = d->s->dictionary ? a->offset : d->at;
    uint64_t p = 0, len;
    off[0] = 0;
    if (d->s->dictionary && !by_dict(d)) {
        for (size_t i = 0; i + 1 < noff; i++) {
            int64_t j = d->at + (int64_t)i, c;
            if (is_ok(d->a, j) && is_ok(a, c = at + whole(d->s, d->a, j))) {
                const uint8_t *t = text_at(f, a, c, &len);
                if (len && p + len <= cap) memcpy(out + p, t, len);
                p += len;
            }
            off[i + 1] = (uint32_t)p;
        }
        return;
    }
    // `cap` is how long the texts that are there are together: when all are, nulls have none.
    if ((*f == 'U' || *f == 'Z') && noff > 1 && (uint64_t)(((const int64_t *)a->buffers[1])[at + (int64_t)noff - 1] - ((const int64_t *)a->buffers[1])[at]) == cap) {
        const int64_t *o = (const int64_t *)a->buffers[1] + at;
        for (size_t i = 0; i < noff; i++) off[i] = (uint32_t)(o[i] - o[0]);
        if (cap) memcpy(out, (const uint8_t *)a->buffers[2] + o[0], cap);
        return;
    }
    if ((*f == 'u' || *f == 'z') && noff > 1 && (uint64_t)(((const int32_t *)a->buffers[1])[at + (int64_t)noff - 1] - ((const int32_t *)a->buffers[1])[at]) == cap) {
        const int32_t *o = (const int32_t *)a->buffers[1] + at;
        for (size_t i = 0; i < noff; i++) off[i] = (uint32_t)(o[i] - o[0]);
        if (cap) memcpy(out, (const uint8_t *)a->buffers[2] + o[0], cap);
        return;
    }
    for (size_t i = 0; i + 1 < noff; i++) {
        if (is_ok(a, at + (int64_t)i)) {
            const uint8_t *t = text_at(f, a, at + (int64_t)i, &len);
            if (len && p + len <= cap) memcpy(out + p, t, len);
            p += len;
        }
        off[i + 1] = (uint32_t)p;
    }
}
// The texts of some rows of a view alone: how many bytes they have, and then the texts, where null rows have none.
static const uint8_t *text_of(const Node *d, int64_t j, uint64_t *len) {
    const struct ArrowArray *t = d->a;
    const char *f = d->s->format;
    *len = 0;
    if (!is_ok(t, j)) return NULL;
    if (d->s->dictionary) { j = d->a->dictionary->offset + whole(d->s, t, j); t = d->a->dictionary; f = d->s->dictionary->format; if (!is_ok(t, j)) return NULL; }
    return text_at(f, t, j, len);
}
// For each of the rows, when nothing is to be asked of one but for its place.
#define EACH_PLAIN(T, ...) { const T *o = (const T *)d->a->buffers[1] + d->at; for (size_t i = 0; i < n && i + 1 < noff; i++) { size_t j = rows[i]; if (ok && !is_ok(d->a, d->at + (int64_t)j)) len = 0; else { from = (uint64_t)o[j]; len = (uint64_t)(o[j + 1] - o[j]); } __VA_ARGS__ } }
uint64_t monodons_arrow_some_len(uint64_t h, uint64_t k, const uint32_t *rows, size_t n) {
    Node *d = &reader(h)->nodes[k];
    uint64_t all = 0, len, from = 0;
    size_t noff = n + 1;
    int form = plain_texts(d), ok = d->a->null_count != 0 && d->a->buffers[0];
    if (form == 4) { EACH_PLAIN(int32_t, all += len;) return all; }
    if (form == 8) { EACH_PLAIN(int64_t, all += len;) return all; }
    for (size_t i = 0; i < n; i++) { text_of(d, d->at + rows[i], &len); all += len; }
    return all;
}
void monodons_arrow_some(uint64_t h, uint64_t k, const uint32_t *rows, size_t n, uint32_t *off, size_t noff, uint8_t *out, size_t cap) {
    Node *d = &reader(h)->nodes[k];
    uint64_t p = 0, len, from = 0;
    off[0] = 0;
    int form = plain_texts(d), ok = d->a->null_count != 0 && d->a->buffers[0];
    if (n && (form == 4 || form == 8) && d->a->buffers[2]) {
        const uint8_t *b = d->a->buffers[2];
        uint64_t end = form == 4 ? (uint64_t)((const int32_t *)d->a->buffers[1])[d->a->offset + d->a->length] : (uint64_t)((const int64_t *)d->a->buffers[1])[d->a->offset + d->a->length];
        // Most are short, and 32 bytes at once cost less than a call for as many as there are. What is too much of it lies where the next ones go.
        #define PUT if (len <= 32 && p + 32 <= cap && from + 32 <= end) { uint64_t x[4]; memcpy(x, b + from, 32); memcpy(out + p, x, 32); } else if (len && p + len <= cap) memcpy(out + p, b + from, len); p += len; off[i + 1] = (uint32_t)p;
        if (form == 4) EACH_PLAIN(int32_t, PUT) else EACH_PLAIN(int64_t, PUT)
        #undef PUT
        return;
    }
    for (size_t i = 0; i < n && i + 1 < noff; i++) {
        const uint8_t *t = text_of(d, d->at + rows[i], &len);
        if (len && p + len <= cap) memcpy(out + p, t, len);
        p += len;
        off[i + 1] = (uint32_t)p;
    }
}
// Numbers the different texts of a view that has few of them, in the order they come: `out` gets each row's number and `first`
// the row where each text was first. Returns how many there are, or -1 when there is no dictionary worth having.
int64_t monodons_arrow_words(uint64_t h, uint32_t *out, size_t n, uint32_t *first, size_t most) {
    Node *d = &reader(h)->nodes[0];
    const char *f = d->s->format;
    int form = !strcmp(f, "u") ? 4 : !strcmp(f, "U") ? 8 : !strcmp(f, "vu") ? 16 : 0;
    if (!form || d->s->dictionary || n > (size_t)d->n || !d->a->buffers[1]) return -1;
    size_t words = 0, at = (size_t)d->at;
    const uint8_t *ok = d->a->null_count != 0 ? d->a->buffers[0] : NULL, *text = form == 16 ? NULL : d->a->buffers[2];
    const uint32_t *o = form == 4 ? (const uint32_t *)d->a->buffers[1] + at : NULL, *v = form == 16 ? (const uint32_t *)d->a->buffers[1] + 4 * at : NULL;
    const int64_t *l = form == 8 ? (const int64_t *)d->a->buffers[1] + at : NULL;
    // Flags and the like are a byte each, which can be its own place in a table.
    uint64_t other = ok != NULL;
    for (size_t i = 0; i < n && !other; i += 1024) {
        size_t m = i + 1024 < n ? i + 1024 : n;
        if (o) for (size_t j = i; j < m; j++) other |= (o[j + 1] - o[j]) ^ 1;
        else if (l) for (size_t j = i; j < m; j++) other |= (uint64_t)(l[j + 1] - l[j]) ^ 1;
        else for (size_t j = i; j < m; j++) other |= v[4 * j] ^ 1;
    }
    if (!other) {
        const uint8_t *b = o ? text + o[0] : l ? text + l[0] : (const uint8_t *)(v + 1);
        size_t step = v ? 16 : 1;
        uint32_t code[256] = {0};
        for (size_t i = 0; i < n; i++) {
            uint32_t c = code[b[i * step]];
            if (!c) { if (words == most) return -1; first[words] = (uint32_t)i; c = code[b[i * step]] = (uint32_t)++words; }
            out[i] = c - 1;
        }
        return words ? (int64_t)words : -1;
    }
    struct { const uint8_t *p; uint64_t key; uint32_t len; } word[512];
    uint16_t slot[2048] = {0};
    size_t some = 0;
    if (most > 512) most = 512;
    for (size_t i = 0; i < n; i++) {
        out[i] = 0;
        if (ok && !(ok[(at + i) >> 3] >> ((at + i) & 7) & 1)) continue;
        uint64_t len, key = 0, end = 0;
        const uint8_t *p;
        if (o) { p = text + o[i]; len = o[i + 1] - o[i]; } else if (l) { p = text + l[i]; len = (uint64_t)(l[i + 1] - l[i]); } else p = text_at(f, d->a, d->at + (int64_t)i, &len);
        if (len > UINT32_MAX) return -1;
        // Up to eight bytes the number is the text itself, longer ones are compared.
        if (len > 8) { memcpy(&key, p, 8); memcpy(&end, p + len - 8, 8); key ^= (end << 23 | end >> 41) * 0x9E3779B97F4A7C15u; }
        else if (len >= 4) { memcpy(&key, p, 4); memcpy(&end, p + len - 4, 4); key |= end << 32; }
        else if (len) key = p[0] | (uint64_t)p[len >> 1] << 8 | (uint64_t)p[len - 1] << 16;
        some += len > 0;
        size_t s = (key ^ len) * 0x9E3779B97F4A7C15u >> 53;
        uint32_t c;
        while ((c = slot[s]) && (word[c - 1].key != key || word[c - 1].len != len || (len > 8 && memcmp(word[c - 1].p, p, len)))) s = (s + 1) & 2047;
        if (!c) {
            // Were nearly every text another one, but for empty ones, it would show early.
            if (words == most || words > 64 + some / 2) return -1;
            word[words].p = p; word[words].key = key; word[words].len = (uint32_t)len;
            first[words] = (uint32_t)i;
            c = slot[s] = (uint16_t)++words;
        }
        out[i] = c - 1;
    }
    return words ? (int64_t)words : -1;
}
void monodons_arrow_codes(uint64_t h, uint64_t k, uint32_t *out, size_t n) {
    Node *d = &reader(h)->nodes[k];
    int64_t *t = malloc(n * 8 + 8);
    uint8_t *ok = malloc(n + 1);
    monodons_arrow_ints(h, k, t, n);
    monodons_arrow_ok(h, k, ok, n);
    (void)d;
    for (size_t i = 0; i < n; i++) out[i] = ok[i] ? (uint32_t)t[i] : 0;
    free(t);
    free(ok);
}

// ---------------------------------------------------------------- the rows of a statement as a stream

// Arrow takes many small arrays from a stream in a fraction of the time Python needs to ask for each. The stream ends after
// `SOME` of them, so that Python gets to look at its signals. `state` is 0 while there may be more, 2 after the last one,
// and what `monodons_next` returned if that failed.
enum { SOME = 64 };
typedef struct Rest { uint64_t conn; struct ArrowSchema *of; int32_t *state; int left; } Rest;
extern int32_t monodons_next(uint64_t conn, uint64_t out, uint32_t all);
static int rest_schema(struct ArrowArrayStream *s, struct ArrowSchema *out) {
    Rest *r = s->private_data;
    *out = *r->of;               // it is asked for once
    r->of->release = NULL;
    return 0;
}
static int rest_next(struct ArrowArrayStream *s, struct ArrowArray *out) {
    Rest *r = s->private_data;
    memset(out, 0, sizeof *out);
    if (*r->state || !r->left--) return 0;
    int32_t got = monodons_next(r->conn, (uint64_t)(uintptr_t)out, 1);
    if (got == 1) return 0;
    memset(out, 0, sizeof *out);
    *r->state = got;
    return got == 2 ? 0 : 5;
}
static const char *rest_error(struct ArrowArrayStream *s) { (void)s; return "the engine says why"; }
static void rest_release(struct ArrowArrayStream *s) { free(s->private_data); s->release = NULL; }
void monodons_arrow_rest(uint64_t conn, uint64_t schema, uint64_t out, uint64_t state) {
    struct ArrowArrayStream *s = (struct ArrowArrayStream *)(uintptr_t)out;
    Rest *r = malloc(sizeof *r);
    *r = (Rest){conn, (struct ArrowSchema *)(uintptr_t)schema, (int32_t *)(uintptr_t)state, SOME};
    *s = (struct ArrowArrayStream){rest_schema, rest_next, rest_error, rest_release, r};
}
#endif
