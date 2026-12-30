// Changes to a table's columns where they lie: rows that are gone are marked in a mask instead of being left out of every
// column, and new values are put into a copy of the packed column without it being unpacked.
#ifdef __wasm__
#include "wasm_shim.h"
#else
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#endif

uint8_t *monodons_mem_find(uint64_t id, uint64_t at, uint64_t len);
uint64_t monodons_mem_block(uint64_t id, uint64_t len);

// A mask has a head like a column's: how many rows there are, 128, and how many of them are left. Then come a bit for every row,
// set when it is left, and for every 2048 rows how many are left before them.
#define HEAD 16
#define STEP 2048
#define MASK 128
typedef struct { uint64_t n, left; const uint64_t *bits; const uint32_t *before; } Left;
static uint64_t bit_words(uint64_t n) { return (n + 63) / 64; }
static uint64_t steps(uint64_t n) { return n / STEP + 1; }
static uint64_t mask_len(uint64_t n) { return HEAD * 8 + bit_words(n) * 8 + (steps(n) * 4 + 7) / 8 * 8; }
static int left_of(uint64_t id, uint64_t at, Left *l) {
    const uint8_t *p = monodons_mem_find(id, at, HEAD * 8);
    uint64_t h[3];
    if (!p) return 0;
    memcpy(h, p, sizeof h);
    if (h[1] != MASK || h[0] > UINT32_MAX || h[2] > h[0] || !(p = monodons_mem_find(id, at, mask_len(h[0])))) return 0;
    *l = (Left){h[0], h[2], (const uint64_t *)(p + HEAD * 8), (const uint32_t *)(p + (HEAD + bit_words(h[0])) * 8)};
    return 1;
}
// Makes the mask of `n` rows of which `gone` are gone, and those that the mask `old` says are, unless `old` is all ones. It goes to
// the store `to`; `out` gets how many rows are left and how long the mask is.
uint64_t monodons_mem_mask(uint64_t id, uint64_t old, uint64_t n, const uint32_t *gone, size_t k, uint64_t to, uint64_t *out, size_t two) {
    Left l;
    if (two < 2 || (old != UINT64_MAX && (!left_of(id, old, &l) || l.n != n))) return UINT64_MAX;
    uint64_t len = mask_len(n), at = monodons_mem_block(to, len), m = bit_words(n), left = 0;
    uint64_t *p = at == UINT64_MAX ? NULL : (uint64_t *)monodons_mem_find(to, at, len);
    if (!p) return UINT64_MAX;
    uint64_t *bits = p + HEAD;
    uint32_t *before = (uint32_t *)(bits + m);
    if (old != UINT64_MAX) { left_of(id, old, &l); memcpy(bits, l.bits, m * 8); } else {
        memset(bits, 255, m * 8);
        if (n % 64) bits[m - 1] = ((uint64_t)1 << n % 64) - 1;
    }
    for (size_t i = 0; i < k; i++) if (gone[i] < n) bits[gone[i] >> 6] &= ~((uint64_t)1 << (gone[i] & 63));
    for (uint64_t i = 0; i < m; i++) {
        if (i % (STEP / 64) == 0) before[i / (STEP / 64)] = (uint32_t)left;
        left += (uint64_t)__builtin_popcountll(bits[i]);
    }
    if (n % STEP == 0) before[n / STEP] = (uint32_t)left;
    p[0] = n; p[1] = MASK; p[2] = left;
    out[0] = left; out[1] = len;
    return at;
}
// Where the row is that has `k` others that are left before it.
static uint64_t nth(const Left *l, uint64_t k) {
    size_t lo = 0, hi = steps(l->n);
    while (hi - lo > 1) { size_t m = (lo + hi) / 2; if (l->before[m] <= k) lo = m; else hi = m; }
    k -= l->before[lo];
    uint64_t i = lo * (STEP / 64), m = bit_words(l->n);
    for (; i < m; i++) { uint64_t c = (uint64_t)__builtin_popcountll(l->bits[i]); if (k < c) break; k -= c; }
    if (i == m) return l->n;
    uint64_t w = l->bits[i];
    uint64_t at = i * 64;
    for (int half = 32; half; half /= 2) {
        uint64_t c = (uint64_t)__builtin_popcountll(w & (((uint64_t)1 << half) - 1));
        if (k >= c) { k -= c; w >>= half; at += (uint64_t)half; }
    }
    return at;
}
uint64_t monodons_mem_nth(uint64_t id, uint64_t at, uint64_t k) {
    Left l;
    return left_of(id, at, &l) && k < l.left ? nth(&l, k) : 0;
}
// The `n` rows that are left from the `from`th on lie among the rows `span[0]..span[1]`. Those that are gone between them go to `out`,
// counted from the first, if there is room for all. For all that are left, that is among all rows there are. Returns how many
// are gone between them, or -1 for a mask that is none.
int64_t monodons_mem_holes(uint64_t id, uint64_t at, uint64_t from, uint64_t n, uint64_t *span, size_t two, uint32_t *out, size_t room) {
    Left l;
    if (two < 2 || !left_of(id, at, &l) || from > l.left || n > l.left - from) return -1;
    if (!n) { span[0] = span[1] = 0; return 0; }
    if (n == l.left) { span[0] = 0; span[1] = l.n; } else {
        span[0] = nth(&l, from);
        span[1] = n == 1 ? span[0] + 1 : nth(&l, from + n - 1) + 1;
    }
    uint64_t a = span[0], b = span[1], all = b - a - n;
    if (!all || room < all) return (int64_t)all;
    size_t k = 0;
    for (uint64_t i = a / 64; i * 64 < b; i++) {
        uint64_t w = ~l.bits[i];
        if (i == a / 64) w &= ~(uint64_t)0 << a % 64;
        if (b < (i + 1) * 64) w &= ((uint64_t)1 << b % 64) - 1;
        for (; w && k < room; w &= w - 1) out[k++] = (uint32_t)(i * 64 + (uint64_t)__builtin_ctzll(w) - a);
    }
    return (int64_t)all;
}
// The rows `rows`, which ascend, once the rows `holes` are counted too; and the other way around, without those that are holes.
void monodons_rows_open(const uint32_t *rows, size_t n, const uint32_t *holes, size_t k, uint32_t *out, size_t room) {
    size_t j = 0;
    if (room < n) return;
    for (size_t i = 0; i < n; i++) {
        uint32_t x = rows[i] + (uint32_t)j;
        while (j < k && holes[j] <= x) { j++; x++; }
        out[i] = x;
    }
}
uint64_t monodons_rows_shut(const uint32_t *rows, size_t n, const uint32_t *holes, size_t k, uint32_t *out, size_t room) {
    size_t j = 0, m = 0;
    for (size_t i = 0; i < n && m < room; i++) {
        while (j < k && holes[j] < rows[i]) j++;
        out[m] = rows[i] - (uint32_t)j;
        m += !(j < k && holes[j] == rows[i]);
    }
    return m;
}
// Takes the values at `holes` out of `n` of them, which leaves the first `n - k`.
#define CLOSE(T) { \
    if (!k) return; \
    size_t to = holes[0]; \
    for (size_t i = 0; i < k; i++) { \
        size_t from = (size_t)holes[i] + 1, end = i + 1 < k ? holes[i + 1] : n; \
        if (end > n) return; \
        if (end - from < 16) { while (from < end) p[to++] = p[from++]; } else { memmove(p + to, p + from, (end - from) * sizeof(T)); to += end - from; } \
    } \
}
void monodons_close_i64(int64_t *p, size_t n, const uint32_t *holes, size_t k) CLOSE(int64_t)
void monodons_close_f64(double *p, size_t n, const uint32_t *holes, size_t k) CLOSE(double)
void monodons_close_u32(uint32_t *p, size_t n, const uint32_t *holes, size_t k) CLOSE(uint32_t)
void monodons_close_u8(uint8_t *p, size_t n, const uint32_t *holes, size_t k) CLOSE(uint8_t)
// The same for texts, of which `off` has `noff` places. Returns how many bytes are left.
uint64_t monodons_close_text(uint32_t *off, size_t noff, uint8_t *b, size_t nb, const uint32_t *holes, size_t k) {
    size_t n = noff - 1, to = k ? holes[0] : n;
    if (!k || off[n] > nb) return off[n];
    uint32_t at = off[to];
    for (size_t i = 0; i < k; i++) {
        size_t from = (size_t)holes[i] + 1, end = i + 1 < k ? holes[i + 1] : n;
        if (end > n) return off[n];
        uint32_t a = off[from], len = off[end] - a, less = a - at;
        if (len) memmove(b + at, b + a, len);
        for (size_t j = from; j < end; j++) off[to + (j - from)] = off[j] - less;
        to += end - from;
        at += len;
        off[to] = at;       // in the place of a hole or of one that was moved already
    }
    return at;
}
static inline uint64_t number_at(const uint8_t *p, uint32_t w, uint64_t j) { return w == 1 ? p[j] : w == 2 ? ((const uint16_t *)p)[j] : w == 4 ? ((const uint32_t *)p)[j] : ((const uint64_t *)p)[j]; }
// Where the rows with the ascending numbers `ids` are among `n` whose numbers are kept as `monodons_mem_get_i64` reads them:
// all ones for one that is not there, or that the mask at `mask` says is gone, unless that is all ones itself.
// Returns how many of them that are.
uint64_t monodons_mem_places(uint64_t id, uint64_t at, uint32_t w, int64_t base, uint64_t n, uint64_t mask, const int64_t *ids, size_t k, uint32_t *out, size_t room) {
    Left l;
    int some = mask != UINT64_MAX;
    const uint8_t *p = w ? monodons_mem_find(id, at, n * w) : NULL;
    if (room < k) return k;
    memset(out, 255, k * 4);
    if ((w && !p) || (some && (!left_of(id, mask, &l) || l.n != n))) return k;
    // Numbers that all differ and span no more than there are of them lie side by side.
    if (w && n) {
        uint64_t a = number_at(p, w, 0), z = number_at(p, w, n - 1);
        if (z >= a && z - a == n - 1) { base = (int64_t)((uint64_t)base + a); w = 0; }
    }
    if (!w) {
        for (size_t i = 0; i < k; i++) { uint64_t d = (uint64_t)ids[i] - (uint64_t)base; out[i] = d < n ? (uint32_t)d : UINT32_MAX; }
    } else {
        #define NUMBER(j) number_at(p, w, j)
        uint64_t j = 0;
        for (size_t i = 0; i < k && j < n; i++) {
            if (ids[i] < base) continue;
            uint64_t x = (uint64_t)ids[i] - (uint64_t)base, step = 1, hi = j;
            while (hi < n && NUMBER(hi) < x) { j = hi + 1; hi += step; step *= 2; }
            if (hi > n) hi = n;
            while (j < hi) { uint64_t m = (j + hi) / 2; if (NUMBER(m) < x) j = m + 1; else hi = m; }
            if (j < n && NUMBER(j) == x) out[i] = (uint32_t)j;
        }
    }
    if (some) for (size_t i = 0; i < k; i++) if (out[i] != UINT32_MAX && !(l.bits[out[i] >> 6] >> (out[i] & 63) & 1)) out[i] = UINT32_MAX;
    uint64_t lost = 0;
    for (size_t i = 0; i < k; i++) lost += out[i] == UINT32_MAX;
    return lost;
}
// Whether each of the numbers is greater than the one before.
uint32_t monodons_ascend(const int64_t *xs, size_t n) {
    for (size_t i = 1; i < n;) {
        size_t end = n - i > 1024 ? i + 1024 : n;
        uint64_t bad = 0;
        for (; i < end; i++) bad |= (uint64_t)(xs[i] <= xs[i - 1]);
        if (bad) return 0;
    }
    return 1;
}
// The least and the greatest of `n` numbers as they are kept, whatever is null among them.
void monodons_mem_span(uint64_t id, uint64_t at, uint32_t w, int64_t base, uint64_t n, int64_t *to, size_t two) {
    uint64_t lo = UINT64_MAX, hi = 0;
    if (two < 2) return;
    const void *p = w ? monodons_mem_find(id, at, n * w) : NULL;
    #define SPAN(T) { const T *q = p; T a = (T)~(T)0, b = 0; for (uint64_t i = 0; i < n; i++) { a = q[i] < a ? q[i] : a; b = q[i] > b ? q[i] : b; } lo = a; hi = b; }
    if (!w) { lo = 0; hi = n - 1; } else if (!p) { hi = UINT64_MAX; lo = 0; } else if (w == 1) SPAN(uint8_t) else if (w == 2) SPAN(uint16_t) else if (w == 4) SPAN(uint32_t) else SPAN(uint64_t)
    to[0] = (int64_t)(lo + (uint64_t)base);
    to[1] = (int64_t)(hi + (uint64_t)base);
}
// The least and the greatest of the numbers that are left and not null: `ok` has a byte for each row that is 0 for null, or is 0
// itself. Returns 0 when there are none.
#define ENDS(T) { const T *q = p; T a = (T)~(T)0, b = 0; \
    for (uint64_t from = 0; from < n; from += 64) { \
        uint64_t m = n - from < 64 ? n - from : 64, is = there(from, m, some ? &l : NULL, oks); \
        any |= is; \
        if (is == ~(uint64_t)0) for (int i = 0; i < 64; i++) { T x = q[from + (uint64_t)i]; a = x < a ? x : a; b = x > b ? x : b; } \
        else for (; is; is &= is - 1) { T x = q[from + (uint64_t)__builtin_ctzll(is)]; a = x < a ? x : a; b = x > b ? x : b; } \
    } lo = a; hi = b; }
static inline uint64_t there(uint64_t from, uint64_t m, const Left *l, const uint8_t *ok) {
    uint64_t is = l ? l->bits[from / 64] : m < 64 ? ((uint64_t)1 << m) - 1 : ~(uint64_t)0;
    if (ok && is) {
        uint64_t x = 0, w;
        if (m == 64) for (int k = 0; k < 8; k++) { memcpy(&w, ok + from + 8 * k, 8); x |= (w * 0x0102040810204080u >> 56) << (8 * k); }
        else for (uint64_t i = 0; i < m; i++) x |= (uint64_t)(ok[from + i] != 0) << i;
        is &= x;
    }
    return is;
}
uint32_t monodons_mem_ends(uint64_t id, uint64_t at, uint32_t w, int64_t base, uint64_t n, uint64_t ok, uint64_t mask, int64_t *to, size_t two) {
    Left l;
    int some = mask != UINT64_MAX;
    const void *p = w ? monodons_mem_find(id, at, n * w) : NULL;
    const uint8_t *oks = ok ? monodons_mem_find(id, ok, n) : NULL;
    uint64_t lo = 0, hi = 0, any = 0;
    if (two < 2 || !p || (ok && !oks) || (some && (!left_of(id, mask, &l) || l.n != n))) return 0;
    if (w == 1) ENDS(uint8_t) else if (w == 2) ENDS(uint16_t) else if (w == 4) ENDS(uint32_t) else ENDS(uint64_t)
    to[0] = (int64_t)(lo + (uint64_t)base);
    to[1] = (int64_t)(hi + (uint64_t)base);
    return any != 0;
}
// The same for texts: in which rows the first and the last of an order by their bytes are.
static inline uint64_t first_bytes(const uint8_t *s, uint32_t len) {
    uint64_t x = 0;
    if (len >= 8) memcpy(&x, s, 8); else if (len) memcpy(&x, s, len);
    return __builtin_bswap64(x);
}
static int text_cmp(const uint8_t *a, uint32_t n, const uint8_t *b, uint32_t m) {
    int c = memcmp(a, b, n < m ? n : m);
    return c ? c : n < m ? -1 : n > m;
}
// The rows `skip`, which ascend, do not count.
uint32_t monodons_mem_text_ends(uint64_t id, uint64_t at, uint64_t text, uint64_t n, uint64_t ok, uint64_t mask, const uint32_t *skip, size_t nskip, uint32_t *rows, size_t two) {
    Left l;
    size_t z = 0;
    int some = mask != UINT64_MAX;
    const uint32_t *o = (const uint32_t *)monodons_mem_find(id, at, (n + 1) * 4);
    const uint8_t *oks = ok ? monodons_mem_find(id, ok, n) : NULL;
    if (two < 2 || !o || (ok && !oks) || (some && (!left_of(id, mask, &l) || l.n != n))) return 0;
    const uint8_t *s = o[n] ? monodons_mem_find(id, text, o[n]) : (const uint8_t *)"";
    if (!s) return 0;
    uint64_t least = 0, most = 0;
    int any = 0;
    const uint64_t safe = o[n] < 8 ? 0 : o[n] - 7;       // from here on fewer than 8 bytes follow
    for (uint64_t from = 0; from < n; from += 64) {
        uint64_t m = n - from < 64 ? n - from : 64;
        uint64_t is = there(from, m, some ? &l : NULL, oks);
        for (; z < nskip && skip[z] < from + m; z++) is &= ~((uint64_t)1 << (skip[z] & 63));
        for (; is; is &= is - 1) {
            uint32_t i = (uint32_t)(from + (uint64_t)__builtin_ctzll(is)), len = o[i + 1] - o[i];
            uint64_t x;
            if (o[i] < safe && len) {
                memcpy(&x, s + o[i], 8);
                x = __builtin_bswap64(x) & ~(uint64_t)0 << (len < 8 ? 64 - 8 * len : 0);
            } else x = first_bytes(s + o[i], len);
            if (!any) { any = 1; rows[0] = rows[1] = i; least = most = x; continue; }
            if (x < least || (x == least && text_cmp(s + o[i], len, s + o[rows[0]], o[rows[0] + 1] - o[rows[0]]) < 0)) { least = x; rows[0] = i; }
            if (x > most || (x == most && text_cmp(s + o[i], len, s + o[rows[1]], o[rows[1] + 1] - o[rows[1]]) > 0)) { most = x; rows[1] = i; }
        }
    }
    return (uint32_t)any;
}
// Copies `n` numbers kept with the width `w` above `base` to a place where they have the width `w2` above `base2`, which has room for
// all of them, and puts `xs` in the rows `rows`; where `ok` is 0, nothing in particular. Without `at`, all are `base` before that.
uint32_t monodons_mem_patch_i64(uint64_t id, uint64_t at, uint32_t w, int64_t base, uint64_t n, uint64_t to, uint64_t at2, uint32_t w2, int64_t base2, const uint32_t *rows, size_t k, const int64_t *xs, size_t nxs, const uint8_t *ok, size_t nok) {
    const uint8_t *p = at && w ? monodons_mem_find(id, at, n * w) : NULL;
    uint8_t *q = monodons_mem_find(to, at2, n * w2);
    if (!q || (at && w && !p) || nxs < k || (nok && nok < k)) return 0;
    uint64_t d = (uint64_t)base - (uint64_t)base2, b = (uint64_t)base2;
    #define COPY(T, U) { const T *s = (const T *)p; U *t = (U *)q; for (uint64_t i = 0; i < n; i++) t[i] = (U)(s[i] + d); }
    #define FROM(U) { if (!at) { U *t = (U *)q; for (uint64_t i = 0; i < n; i++) t[i] = (U)d; } else if (!w) { U *t = (U *)q; for (uint64_t i = 0; i < n; i++) t[i] = (U)(i + d); } \
        else if (w == 1) COPY(uint8_t, U) else if (w == 2) COPY(uint16_t, U) else if (w == 4) COPY(uint32_t, U) else COPY(uint64_t, U) }
    if (at && w == w2 && !d) memcpy(q, p, n * w); else if (w2 == 1) FROM(uint8_t) else if (w2 == 2) FROM(uint16_t) else if (w2 == 4) FROM(uint32_t) else FROM(uint64_t)
    #define PUT(U) { U *t = (U *)q; if (nok) { for (size_t i = 0; i < k; i++) t[rows[i]] = ok[i] ? (U)((uint64_t)xs[i] - b) : 0; } else for (size_t i = 0; i < k; i++) t[rows[i]] = (U)((uint64_t)xs[i] - b); }
    if (w2 == 1) PUT(uint8_t) else if (w2 == 2) PUT(uint16_t) else if (w2 == 4) PUT(uint32_t) else PUT(uint64_t)
    return 1;
}
// The same for floats, for bytes and for codes; without `at` all are `same` before. Without `xs`, every row gets `one`.
uint32_t monodons_mem_patch_f64(uint64_t id, uint64_t at, uint64_t n, double same, uint64_t to, uint64_t at2, const uint32_t *rows, size_t k, const double *xs, size_t nxs) {
    const double *p = at ? (const double *)monodons_mem_find(id, at, n * 8) : NULL;
    double *q = (double *)monodons_mem_find(to, at2, n * 8);
    if (!q || (at && !p) || nxs < k) return 0;
    if (p) memcpy(q, p, n * 8); else for (uint64_t i = 0; i < n; i++) q[i] = same;
    for (size_t i = 0; i < k; i++) q[rows[i]] = xs[i];
    return 1;
}
uint32_t monodons_mem_patch_u8(uint64_t id, uint64_t at, uint64_t n, uint32_t same, uint64_t to, uint64_t at2, const uint32_t *rows, size_t k, const uint8_t *xs, size_t nxs, uint32_t one) {
    const uint8_t *p = at ? monodons_mem_find(id, at, n) : NULL;
    uint8_t *q = monodons_mem_find(to, at2, n);
    if (!q || (at && !p) || (nxs && nxs < k)) return 0;
    if (p) memcpy(q, p, n); else memset(q, (int)same, n);
    if (nxs) for (size_t i = 0; i < k; i++) q[rows[i]] = xs[i]; else for (size_t i = 0; i < k; i++) q[rows[i]] = (uint8_t)one;
    return 1;
}
uint32_t monodons_mem_patch_u32(uint64_t id, uint64_t at, uint64_t n, uint64_t to, uint64_t at2, const uint32_t *rows, size_t k, const uint32_t *xs, size_t nxs, uint32_t more) {
    const uint32_t *p = at ? (const uint32_t *)monodons_mem_find(id, at, n * 4) : NULL;
    uint32_t *q = (uint32_t *)monodons_mem_find(to, at2, n * 4);
    if (!q || (at && !p) || (nxs && nxs < k)) return 0;
    if (p) memcpy(q, p, n * 4); else memset(q, 0, n * 4);
    if (nxs) for (size_t i = 0; i < k; i++) q[rows[i]] = xs[i] + more; else for (size_t i = 0; i < k; i++) q[rows[i]] = more;
    return 1;
}
// How many bytes the texts of the rows `rows` take, of `n` whose places are at `at`; all ones when that is not what lies there.
uint64_t monodons_mem_text_len(uint64_t id, uint64_t at, uint64_t n, const uint32_t *rows, size_t k) {
    const uint32_t *o = (const uint32_t *)monodons_mem_find(id, at, (n + 1) * 4);
    uint64_t all = 0;
    if (!o) return UINT64_MAX;
    for (size_t i = 0; i < k; i++) all += o[rows[i] + 1] - o[rows[i]];
    return all;
}
// Puts `n` texts of `s`, which the places `o` lie between, to `t` and their places from 0 on to `q`, with those of the rows `rows` replaced by
// the texts of `b` that the `k + 1` places `off` lie between. `nb` is where those end. Returns whether they take `room` bytes.
static int put_texts(const uint32_t *o, const uint8_t *s, uint64_t n, const uint32_t *rows, size_t k, const uint32_t *off, const uint8_t *b, uint64_t nb, uint32_t *q, uint8_t *t, uint64_t room) {
    uint64_t j = 0, w = 0;
    for (size_t i = 0; i <= k; i++) {
        uint64_t r = i < k ? rows[i] : n;
        if (r < j || r > n || (i < k && r == n)) return 0;
        uint32_t a = o[j], len = o[r] - a, more = (uint32_t)w - a;
        if (w + len > room) return 0;
        if (len) memcpy(t + w, s + a, len);
        for (uint64_t x = j; x < r; x++) q[x] = o[x] + more;
        w += len;
        if (i == k) break;
        uint32_t m = off[i + 1] - off[i];
        if (w + m > room) return 0;
        q[r] = (uint32_t)w;
        if (m && m <= 16 && w + 16 <= room && (uint64_t)off[i] + 16 <= nb) memcpy(t + w, b + off[i], 16); else if (m) memcpy(t + w, b + off[i], m);
        w += m;
        j = r + 1;
    }
    q[n] = (uint32_t)w;
    return w == room;
}
// Copies `n` texts, whose places are at `at` and count from `text` on, to `at2` and `text2`, with those of the rows `rows` replaced by
// the texts of `b` that the `k + 1` places `off` lie between.
uint32_t monodons_mem_patch_text(uint64_t id, uint64_t at, uint64_t text, uint64_t n, uint64_t to, uint64_t at2, uint64_t text2, uint64_t room, const uint32_t *rows, size_t k, const uint32_t *off, size_t noff, const uint8_t *b, size_t nb) {
    const uint32_t *o = (const uint32_t *)monodons_mem_find(id, at, (n + 1) * 4);
    uint32_t *q = (uint32_t *)monodons_mem_find(to, at2, (n + 1) * 4);
    if (!o || !q || noff < k + 1 || off[k] > nb) return 0;
    const uint8_t *s = o[n] ? monodons_mem_find(id, text, o[n]) : (const uint8_t *)"";
    uint8_t *t = room ? monodons_mem_find(to, text2, room) : (uint8_t *)"";
    return s && t && put_texts(o, s, n, rows, k, off, b, nb, q, t, room);
}
// The texts of the rows `rows` of `n`, one after another in `out`, and where they lie in `off`. Returns their bytes, or all ones.
uint64_t monodons_mem_pick_text(uint64_t id, uint64_t at, uint64_t text, uint64_t n, const uint32_t *rows, size_t k, uint32_t *off, size_t noff, uint8_t *out, size_t room) {
    const uint32_t *o = (const uint32_t *)monodons_mem_find(id, at, (n + 1) * 4);
    if (!o || noff < k + 1) return UINT64_MAX;
    uint64_t w = 0;
    const uint8_t *s = o[n] ? monodons_mem_find(id, text, o[n]) : (const uint8_t *)"";
    if (!s) return UINT64_MAX;
    for (size_t i = 0; i < k; i++) {
        uint32_t a = o[rows[i]], len = o[rows[i] + 1] - a;
        if (w + len > room) return UINT64_MAX;
        if (len) memcpy(out + w, s + a, len);
        off[i] = (uint32_t)w;
        w += len;
    }
    off[k] = (uint32_t)w;
    return w;
}

// ---------------------------------------------------------------- new values beside a column

// A few rows of a column of texts, lists or structs can have others beside it. These have a head like a column's: how many rows the column has,
// 32, where it is and how long, how many rows are others, and how long all of this is. Then come which rows these are, ascending, and a
// column with their values. This one is of texts, one after another: see `write_col` in table.blood for its parts.
#define BESIDE 32
typedef struct { uint64_t n, at, len, k, own; const uint32_t *rows; const uint8_t *vals; } Beside;
static uint64_t pad8(uint64_t n) { return (n + 7) / 8 * 8; }
static int beside(uint64_t id, uint64_t at, Beside *b) {
    const uint8_t *p = monodons_mem_find(id, at, HEAD * 8);
    uint64_t h[6];
    if (!p) return 0;
    memcpy(h, p, sizeof h);
    if (h[1] != BESIDE || !h[4] || h[4] > h[0] || h[0] > UINT32_MAX || h[5] < HEAD * 16 + pad8(h[4] * 4) || !(p = monodons_mem_find(id, at, h[5]))) return 0;
    *b = (Beside){h[0], h[2], h[3], h[4], h[5], (const uint32_t *)(p + HEAD * 8), p + HEAD * 8 + pad8(h[4] * 4)};
    return 1;
}
// Whether what lies beside a column can be: rows of it, in order, and as many values.
uint32_t monodons_mem_beside(uint64_t id, uint64_t at) {
    Beside b;
    uint64_t n;
    if (!beside(id, at, &b)) return 0;
    memcpy(&n, b.vals, 8);
    for (uint64_t i = 1; i < b.k; i++) if (b.rows[i] <= b.rows[i - 1]) return 0;
    return n == b.k && b.rows[b.k - 1] < b.n;
}
static uint64_t first_from(const uint32_t *rows, uint64_t k, uint64_t x) {
    uint64_t lo = 0, hi = k;
    while (lo < hi) { uint64_t m = (lo + hi) / 2; if (rows[m] < x) lo = m + 1; else hi = m; }
    return lo;
}
// Which of the `n` rows from `from` on have others beside the column: they go to `out`, counted from `from`, if there is room, and `first` gets
// where the first of them is among all. Returns how many.
uint64_t monodons_mem_others(uint64_t id, uint64_t at, uint64_t from, uint64_t n, uint64_t *first, size_t one, uint32_t *out, size_t room) {
    Beside b;
    if (!one || !beside(id, at, &b)) return 0;
    uint64_t lo = first_from(b.rows, b.k, from), k = first_from(b.rows + lo, b.k - lo, from + n);
    first[0] = lo;
    if (room >= k) for (uint64_t i = 0; i < k; i++) out[i] = b.rows[lo + i] - (uint32_t)from;
    return k;
}
// For each of the rows `pick` where it is among the `k` rows `rows`, or all ones; both ascend. Returns how many are.
uint64_t monodons_rows_which(const uint32_t *pick, size_t m, const uint32_t *rows, size_t k, uint32_t *out, size_t room) {
    size_t j = 0;
    uint64_t found = 0;
    if (room < m) return 0;
    for (size_t i = 0; i < m; i++) {
        if (j < k && rows[j] < pick[i]) {
            // Of few rows among many, the next one is far away.
            size_t step = 1, hi = j;
            while (hi < k && rows[hi] < pick[i]) { j = hi + 1; hi += step; step *= 2; }
            if (hi > k) hi = k;
            while (j < hi) { size_t h = (j + hi) / 2; if (rows[h] < pick[i]) j = h + 1; else hi = h; }
        }
        int is = j < k && rows[j] == pick[i];
        out[i] = is ? (uint32_t)j : UINT32_MAX;
        found += (uint64_t)is;
    }
    return found;
}
// Joins rows found in a column with those found among the others beside it: `hits` without any of the `k` rows `rows`, and `rows[x]` for each `x` of `own`.
uint64_t monodons_rows_join(const uint32_t *hits, size_t n, const uint32_t *rows, size_t k, const uint32_t *own, size_t m, uint32_t *out, size_t room) {
    size_t i = 0, j = 0, x = 0, w = 0;
    while (w < room && (i < n || x < m)) {
        if (x < m && (i == n || rows[own[x]] <= hits[i])) { out[w++] = rows[own[x++]]; continue; }
        while (j < k && rows[j] < hits[i]) j++;
        if (j == k || rows[j] != hits[i]) out[w++] = hits[i];
        i++;
    }
    return w;
}
// Lays the texts of `b` that the `k + 1` places `off` lie between beside a column of `n` texts at `base`, as those of the rows `rows`, together with
// what `old` has beside it already, unless that is all ones. `ok` has a byte each that is 0 for null, or nothing. It goes to the store `to`,
// and `out` gets how long it is. Returns all ones without memory, and one less when it would be `most` rows or more.
uint64_t monodons_mem_lay_texts(uint64_t id, uint64_t old, uint64_t to, uint64_t base, uint64_t len, uint64_t n, uint64_t most, const uint32_t *rows, size_t k, const uint32_t *off, size_t noff, const uint8_t *b, size_t nb, const uint8_t *ok, size_t nok, uint64_t *out, size_t one) {
    Beside was = {0};
    uint64_t h[HEAD] = {0};
    const uint32_t *o = NULL;
    const uint8_t *s = NULL, *oks = NULL;
    if (!one || !k || noff < k + 1 || off[k] > nb || (nok && nok < k)) return UINT64_MAX;
    #define PARTS(h) (HEAD * 8 + pad8((h)[2]) + pad8((h)[3]))
    if (old != UINT64_MAX) {
        if (!beside(id, old, &was)) return UINT64_MAX;
        memcpy(h, was.vals, sizeof h);
        // Only texts one after another are ever laid there.
        if (h[0] != was.k || h[1] || h[4] || h[7] || h[10] || h[11] != was.k + 1 || PARTS(h) + pad8(h[11] * 4) > was.own - HEAD * 8 - pad8(was.k * 4)) return UINT64_MAX;
        oks = h[2] ? was.vals + HEAD * 8 : NULL;
        s = was.vals + HEAD * 8 + pad8(h[2]);
        o = (const uint32_t *)(was.vals + PARTS(h));
    }
    // How much there will be: of a row that is there already the old text goes.
    uint64_t both = 0, bytes = (uint64_t)off[k] - off[0] + h[3], j = 0;
    for (size_t i = 0; i < k; i++) {
        while (j < was.k && was.rows[j] < rows[i]) j++;
        if (j < was.k && was.rows[j] == rows[i]) { both++; bytes -= o[j + 1] - o[j]; }
    }
    uint64_t all = was.k + k - both, gaps = oks || nok ? all : 0;
    if (all >= most || bytes > UINT32_MAX) return UINT64_MAX - 1;
    uint64_t v[HEAD] = {all, 0, gaps, bytes, 0, 0, 0, 0, 0, 0, 0, all + 1}, start = HEAD * 8 + pad8(all * 4), own = start + PARTS(v) + pad8((all + 1) * 4);
    uint64_t at = monodons_mem_block(to, own);
    uint8_t *p = at == UINT64_MAX ? NULL : monodons_mem_find(to, at, own);
    if (!p) return UINT64_MAX;
    const uint64_t head[6] = {n, BESIDE, base, len, all, own};
    memcpy(p, head, sizeof head);
    memcpy(p + start, v, sizeof v);
    uint32_t *r = (uint32_t *)(p + HEAD * 8), *q = (uint32_t *)(p + start + PARTS(v));
    uint8_t *g = p + start + HEAD * 8, *t = g + pad8(gaps);
    uint64_t w = 0, x = 0;
    j = 0;
    for (size_t i = 0; i <= k; i++) {
        uint64_t e = j;
        while (e < was.k && (i == k || was.rows[e] < rows[i])) e++;
        if (e > j) {                                   // those before the next new one, all at once
            uint32_t a = o[j], m = o[e] - a;
            if (m) memcpy(t + w, s + a, m);
            for (uint64_t y = j; y < e; y++) q[x + y - j] = o[y] - a + (uint32_t)w;
            memcpy(r + x, was.rows + j, (e - j) * 4);
            if (gaps) { if (oks) memcpy(g + x, oks + j, e - j); else memset(g + x, 1, e - j); }
            w += m; x += e - j; j = e;
        }
        if (i == k) break;
        if (j < was.k && was.rows[j] == rows[i]) j++;
        uint32_t m = off[i + 1] - off[i];
        r[x] = rows[i];
        q[x] = (uint32_t)w;
        if (gaps) g[x] = nok ? ok[i] != 0 : 1;
        if (m) memcpy(t + w, b + off[i], m);
        w += m; x++;
    }
    q[all] = (uint32_t)w;
    out[0] = own;
    return at;
}
typedef struct { const uint32_t *o; const uint8_t *s; uint64_t end; } Row;
// `n` texts whose places are at `at` and count from `text` on, so that `s + o[i]` is where the `i`th begins.
static int lie(uint64_t id, uint64_t at, uint64_t text, uint64_t n, Row *r) {
    const uint32_t *o = (const uint32_t *)monodons_mem_find(id, at, (n + 1) * 4);
    const uint8_t *s = !o ? NULL : o[n] > o[0] ? monodons_mem_find(id, text + o[0], o[n] - o[0]) : (const uint8_t *)"";
    if (!s) return 0;
    *r = (Row){o, s - (o[n] > o[0] ? o[0] : 0), o[n]};
    return 1;
}
// `n` texts at `at` and `text` with those of the `k` rows `rows` replaced by the ones at `at2` and `text2`: they go to `out` and where they lie to
// `off`. Returns how many bytes that are, after which there has to be as much room in `out`, or all ones.
uint64_t monodons_mem_texts_over(uint64_t id, uint64_t at, uint64_t text, uint64_t n, uint64_t at2, uint64_t text2, const uint32_t *rows, size_t k, uint32_t *off, size_t noff, uint8_t *out, size_t room) {
    Row a, b;
    if (noff < n + 1 || !lie(id, at, text, n, &a) || !lie(id, at2, text2, k, &b)) return UINT64_MAX;
    uint64_t all = a.o[n] - a.o[0] + (uint64_t)(b.o[k] - b.o[0]);
    for (size_t i = 0; i < k; i++) { if (rows[i] >= n) return UINT64_MAX; all -= a.o[rows[i] + 1] - a.o[rows[i]]; }
    if (!room && all) return all;
    return all <= room && put_texts(a.o, a.s, n, rows, k, b.o, b.s, b.end, off, out, all) ? all : UINT64_MAX;
}
// The same for the rows `pick` of them alone: `which` says where the text of each is among the `k` at `at2` and `text2`, or is all ones.
uint64_t monodons_mem_pick_over(uint64_t id, uint64_t at, uint64_t text, uint64_t n, uint64_t at2, uint64_t text2, uint64_t k, const uint32_t *pick, size_t m, const uint32_t *which, size_t nw, uint32_t *off, size_t noff, uint8_t *out, size_t room) {
    Row a, b;
    uint64_t w = 0;
    if (nw < m || noff < m + 1 || !lie(id, at, text, n, &a) || !lie(id, at2, text2, k, &b)) return UINT64_MAX;
    for (size_t i = 0; i < m; i++) {
        const Row *r = which[i] == UINT32_MAX ? &a : &b;
        uint32_t j = which[i] == UINT32_MAX ? pick[i] : which[i];
        if (j >= (r == &a ? n : k)) return UINT64_MAX;
        uint32_t len = r->o[j + 1] - r->o[j];
        off[i] = (uint32_t)w;
        if (len && w + len <= room) memcpy(out + w, r->s + r->o[j], len);
        w += len;
    }
    if (w > UINT32_MAX) return UINT64_MAX;
    off[m] = (uint32_t)w;
    return w;
}

// ---------------------------------------------------------------- keys

// Numbers of a column as they are kept: `w` bytes each above `base`, or each one more than the last when `w` is 0.
#define KEPT(p, w, j) ((w) == 1 ? ((const uint8_t *)(p))[j] : (w) == 2 ? ((const uint16_t *)(p))[j] : (w) == 4 ? ((const uint32_t *)(p))[j] : ((const uint64_t *)(p))[j])
static int stays(const Left *l, const uint8_t *oks, uint64_t i) { return (!l || (l->bits[i >> 6] >> (i & 63) & 1)) && (!oks || oks[i]); }
// How many of the ascending numbers there are below `x`, and in `span` where the first other one is: without those that the mask says are gone.
uint64_t monodons_mem_below(uint64_t id, uint64_t at, uint32_t w, int64_t base, uint64_t n, uint64_t mask, int64_t x, uint64_t *span, size_t one) {
    Left l;
    int some = mask != UINT64_MAX;
    const uint8_t *p = w ? monodons_mem_find(id, at, n * w) : NULL;
    if (!one || (w && !p) || (some && (!left_of(id, mask, &l) || l.n != n))) return UINT64_MAX;
    uint64_t lo = 0, hi = n, d = x > base ? (uint64_t)x - (uint64_t)base : 0;
    if (!w) lo = d < n ? d : n; else while (lo < hi) { uint64_t m = (lo + hi) / 2; if (KEPT(p, w, m) < d) lo = m + 1; else hi = m; }
    span[0] = lo;
    if (!some) return lo;
    uint64_t k = l.before[lo / STEP];
    for (uint64_t i = lo / STEP * (STEP / 64); i < lo / 64; i++) k += (uint64_t)__builtin_popcountll(l.bits[i]);
    if (lo % 64) k += (uint64_t)__builtin_popcountll(l.bits[lo / 64] & (((uint64_t)1 << lo % 64) - 1));
    return k;
}
// In how many of the rows `from..to` that are left and not null is one of the `m` numbers `v`, which ascend and are all different. With room
// for them, `rows` gets which rows these are and `which` the place of their number in `v`. All ones when that cannot be said.
uint64_t monodons_mem_meet(uint64_t id, uint64_t at, uint32_t w, int64_t base, uint64_t n, uint64_t ok, uint64_t mask, uint64_t from, uint64_t to, const int64_t *v, size_t m, uint32_t *rows, size_t room, uint32_t *which, size_t room2) {
    Left l;
    int some = mask != UINT64_MAX;
    const void *p = w ? monodons_mem_find(id, at, n * w) : NULL;
    const uint8_t *oks = ok ? monodons_mem_find(id, ok, n) : NULL;
    if (to > n || (w && !p) || (ok && !oks) || (some && (!left_of(id, mask, &l) || l.n != n))) return UINT64_MAX;
    const Left *left = some ? &l : NULL;
    uint64_t found = 0, most = w == 0 ? n - 1 : w == 8 ? UINT64_MAX : ((uint64_t)1 << w * 8) - 1;
    size_t a = 0, b = m;
    while (a < b && v[a] < base) a++;
    while (b > a && (uint64_t)v[b - 1] - (uint64_t)base > most) b--;
    if (a == b || from >= to || !n) return 0;
    #define TAKE(i, k) { if (found < room) rows[found] = (uint32_t)(i); if (found < room2) which[found] = (uint32_t)(k); found++; }
    if (!w) {
        for (size_t k = a; k < b; k++) { uint64_t r = (uint64_t)v[k] - (uint64_t)base; if (r >= from && r < to && stays(left, oks, r)) TAKE(r, k) }
        return found;
    }
    const uint64_t first = (uint64_t)v[a] - (uint64_t)base, span = (uint64_t)v[b - 1] - (uint64_t)v[a], many = b - a;
    // A bit for each number between the first and the last, if that is not too much, or else for what is made of each.
    int lg = 12;
    const int plain = span < 65536 + many * 64;
    if (plain) while (((uint64_t)1 << lg) <= span) lg++; else while (((uint64_t)1 << lg) < many * 16 && lg < 26) lg++;
    uint64_t *bits = many > 1 ? calloc(((size_t)1 << lg) / 64, 8) : NULL;
    if (many > 1 && !bits) return UINT64_MAX;
    #define SPOT(x) (plain ? (x) : (x) * 0x9E3779B97F4A7C15u >> (64 - lg))
    if (bits) for (size_t k = a; k < b; k++) { uint64_t s = SPOT((uint64_t)v[k] - (uint64_t)v[a]); bits[s >> 6] |= (uint64_t)1 << (s & 63); }
    #define MEET(T) { const T *q = p, lo = (T)first, wide = (T)span; \
        for (uint64_t i = from; i < to;) { \
            uint64_t e = (i | 63) + 1 < to ? (i | 63) + 1 : to; \
            T any = 0; \
            for (uint64_t j = i; j < e; j++) any |= (T)((T)(q[j] - lo) <= wide); \
            if (any) for (uint64_t j = i; j < e; j++) { \
                uint64_t x = (T)(q[j] - lo); \
                if (x > span) continue; \
                size_t k = a; \
                if (bits) { \
                    uint64_t s = SPOT(x); \
                    if (!(bits[s >> 6] >> (s & 63) & 1)) continue; \
                    if (!plain || room2) { size_t c = a, d = b; while (d - c > 1) { size_t h = (c + d) / 2; if ((uint64_t)v[h] - (uint64_t)v[a] <= x) c = h; else d = h; } if ((uint64_t)v[c] - (uint64_t)v[a] != x) continue; k = c; } \
                } \
                if (stays(left, oks, j)) TAKE(j, k) \
            } \
            i = e; \
        } }
    if (w == 1) MEET(uint8_t) else if (w == 2) MEET(uint16_t) else if (w == 4) MEET(uint32_t) else MEET(uint64_t)
    free(bits);
    return found;
}
// How many of the numbers `xs` are among the `m` numbers `v`, which ascend; both as they come out of hashing.
uint64_t monodons_hashes_among(const uint64_t *xs, size_t n, const int64_t *v, size_t m) {
    int lg = 12;
    while (((uint64_t)1 << lg) < (uint64_t)m * 16 && lg < 26) lg++;
    uint64_t *bits = calloc(((size_t)1 << lg) / 64, 8), found = 0;
    if (!bits) return UINT64_MAX;
    for (size_t k = 0; k < m; k++) { uint64_t s = (uint64_t)v[k] >> (64 - lg); bits[s >> 6] |= (uint64_t)1 << (s & 63); }
    for (size_t i = 0; i < n; i++) {
        uint64_t s = xs[i] >> (64 - lg);
        if (!(bits[s >> 6] >> (s & 63) & 1)) continue;
        size_t a = 0, b = m;
        while (b - a > 1) { size_t h = (a + b) / 2; if (v[h] <= (int64_t)xs[i]) a = h; else b = h; }
        found += m && v[a] == (int64_t)xs[i];
    }
    free(bits);
    return found;
}
// Whether the numbers that are left and not null each are greater than the one before.
uint32_t monodons_mem_rising(uint64_t id, uint64_t at, uint32_t w, uint64_t n, uint64_t ok, uint64_t mask) {
    Left l;
    int some = mask != UINT64_MAX;
    if (!w) return 1;
    const void *p = monodons_mem_find(id, at, n * w);
    const uint8_t *oks = ok ? monodons_mem_find(id, ok, n) : NULL;
    if (!p || (ok && !oks) || (some && (!left_of(id, mask, &l) || l.n != n))) return 0;
    #define RISING(T) { const T *q = p; \
        if (!oks && !some) { for (uint64_t i = 1; i < n;) { uint64_t e = i + 1024 < n ? i + 1024 : n; T bad = 0; for (; i < e; i++) bad |= (T)(q[i] <= q[i - 1]); if (bad) return 0; } return 1; } \
        T last = 0; int any = 0; \
        for (uint64_t from = 0; from < n; from += 64) for (uint64_t is = there(from, n - from < 64 ? n - from : 64, some ? &l : NULL, oks); is; is &= is - 1) { \
            T x = q[from + (uint64_t)__builtin_ctzll(is)]; if (any && x <= last) return 0; last = x; any = 1; \
        } return 1; }
    if (w == 1) RISING(uint8_t) else if (w == 2) RISING(uint16_t) else if (w == 4) RISING(uint32_t) else RISING(uint64_t)
}
// Sets a bit in `bits` for each number that is left and not null, counted from `lo`. Returns 0 when one of them has its bit already or lies elsewhere.
uint32_t monodons_mem_apart(uint64_t id, uint64_t at, uint32_t w, int64_t base, uint64_t n, uint64_t ok, uint64_t mask, int64_t lo, uint64_t *bits, size_t words) {
    Left l;
    int some = mask != UINT64_MAX;
    const void *p = w ? monodons_mem_find(id, at, n * w) : NULL;
    const uint8_t *oks = ok ? monodons_mem_find(id, ok, n) : NULL;
    if ((w && !p) || (ok && !oks) || (some && (!left_of(id, mask, &l) || l.n != n))) return 0;
    const uint64_t d = (uint64_t)base - (uint64_t)lo, all = (uint64_t)words * 64;
    #define APART(X) { for (uint64_t from = 0; from < n; from += 64) for (uint64_t is = there(from, n - from < 64 ? n - from : 64, some ? &l : NULL, oks); is; is &= is - 1) { \
        uint64_t j = from + (uint64_t)__builtin_ctzll(is), x = (uint64_t)(X) + d; \
        if (x >= all || (bits[x >> 6] >> (x & 63) & 1)) return 0; \
        bits[x >> 6] |= (uint64_t)1 << (x & 63); \
    } }
    if (!w) APART(j) else if (w == 1) APART(((const uint8_t *)p)[j]) else if (w == 2) APART(((const uint16_t *)p)[j]) else if (w == 4) APART(((const uint32_t *)p)[j]) else APART(((const uint64_t *)p)[j])
    return 1;
}
