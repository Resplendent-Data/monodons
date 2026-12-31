// Browser WebAssembly host layer for Monodons: in-memory virtual filesystem,
// session/cancel state, lightweight heap accounting, and unused native C-ABI stubs.
#ifdef __wasm__
#include "wasm_shim.h"

// ---------------------------------------------------------------- clock & rng

static uint64_t wasm_clock_ns = 1000000000ull;
static uint64_t wasm_rng = 0x9E3779B97F4A7C15ull;

void monodons_wasm_set_clock(uint64_t ns) {
    if (ns > wasm_clock_ns) wasm_clock_ns = ns;
    else wasm_clock_ns += 1000ull;
}

uint64_t monodons_mem_clock(void) {
    wasm_clock_ns += 1000ull;
    return wasm_clock_ns;
}

void monodons_wasm_seed_rng(uint64_t seed) {
    wasm_rng = seed ? seed : 0x9E3779B97F4A7C15ull;
}

uint64_t monodons_luck(void) {
    uint64_t x = wasm_rng;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    wasm_rng = x;
    return x * 0x2545F4914F6CDD1Dull;
}

uint64_t monodons_atlas(uint64_t mine) {
    static uint64_t kept = 0;
    if (!mine) return kept;
    if (!kept) kept = mine;
    return kept;
}

uint64_t monodons_dice(uint64_t mine) {
    static uint64_t kept = 0;
    if (!mine) return kept;
    if (!kept) kept = mine;
    return kept;
}

uint64_t monodons_zone(const uint8_t *name, size_t n, uint8_t *out, size_t cap) {
    (void)name; (void)n; (void)out; (void)cap;
    return 0;
}

uint64_t monodons_home(uint8_t *out, size_t cap) {
    if (cap >= 1) out[0] = '/';
    return cap >= 1 ? 1 : 0;
}

// ---------------------------------------------------------------- in-memory VFS

typedef struct {
    char *path;
    size_t path_len;
    uint8_t *data;
    size_t len;
} VfsFile;

static VfsFile *vfs_files = NULL;
static size_t vfs_count = 0;
static size_t vfs_cap = 0;

static void vfs_norm(const uint8_t *in, size_t n, const uint8_t **out, size_t *out_n) {
    while (n >= 2 && in[0] == '.' && in[1] == '/') { in += 2; n -= 2; }
    while (n >= 1 && in[0] == '/') { in += 1; n -= 1; }
    while (n >= 2 && in[0] == '.' && in[1] == '/') { in += 2; n -= 2; }
    *out = in;
    *out_n = n;
}

static VfsFile *vfs_find(const uint8_t *path, size_t n) {
    const uint8_t *p; size_t pn;
    vfs_norm(path, n, &p, &pn);
    for (size_t i = 0; i < vfs_count; i++) {
        if (vfs_files[i].path_len == pn && (pn == 0 || memcmp(vfs_files[i].path, p, pn) == 0)) {
            return &vfs_files[i];
        }
    }
    return NULL;
}

int32_t monodons_wasm_vfs_put(const uint8_t *path, size_t n, const uint8_t *data, size_t len) {
    const uint8_t *p; size_t pn;
    vfs_norm(path, n, &p, &pn);
    if (pn == 0) return -1;
    uint8_t *copy = malloc(len ? len : 1);
    if (!copy) return -1;
    if (len) memcpy(copy, data, len);
    VfsFile *f = vfs_find(p, pn);
    if (f) {
        free(f->data);
        f->data = copy;
        f->len = len;
        return 0;
    }
    if (vfs_count == vfs_cap) {
        size_t next = vfs_cap ? vfs_cap * 2 : 16;
        VfsFile *arr = realloc(vfs_files, next * sizeof *arr);
        if (!arr) { free(copy); return -1; }
        vfs_files = arr;
        vfs_cap = next;
    }
    char *name = malloc(pn + 1);
    if (!name) { free(copy); return -1; }
    memcpy(name, p, pn);
    name[pn] = 0;
    vfs_files[vfs_count++] = (VfsFile){name, pn, copy, len};
    return 0;
}

int32_t monodons_wasm_vfs_remove(const uint8_t *path, size_t n) {
    const uint8_t *p; size_t pn;
    vfs_norm(path, n, &p, &pn);
    for (size_t i = 0; i < vfs_count; i++) {
        if (vfs_files[i].path_len == pn && memcmp(vfs_files[i].path, p, pn) == 0) {
            free(vfs_files[i].path);
            free(vfs_files[i].data);
            vfs_files[i] = vfs_files[--vfs_count];
            return 0;
        }
    }
    return -1;
}

void monodons_wasm_vfs_clear(void) {
    for (size_t i = 0; i < vfs_count; i++) {
        free(vfs_files[i].path);
        free(vfs_files[i].data);
    }
    free(vfs_files);
    vfs_files = NULL;
    vfs_count = 0;
    vfs_cap = 0;
}

static int32_t put_err(uint8_t *err, size_t cap, const char *why) {
    size_t k = strlen(why);
    if (k > cap) k = cap;
    if (k) memcpy(err, why, k);
    return (int32_t)k;
}

int32_t monodons_file_read(uint64_t ses, const uint8_t *path, size_t n, uint32_t tail, uint64_t at,
                           uint8_t *into, size_t len, uint64_t *size, size_t one, uint8_t *err, size_t cap) {
    (void)ses; (void)one;
    VfsFile *f = vfs_find(path, n);
    if (!f) return put_err(err, cap, "No such file or directory");
    uint64_t all = f->len;
    size[0] = all;
    if (tail) {
        if (len > all) len = (size_t)all;
        at = all - len;
    }
    if (at > all || len > all - at) return put_err(err, cap, "Unexpected end of file");
    if (len) memcpy(into, f->data + at, len);
    return 0;
}

int64_t monodons_file_open(uint64_t ses, const uint8_t *path, size_t n, uint8_t *err, size_t cap) {
    (void)ses;
    VfsFile *f = vfs_find(path, n);
    if (!f) return -(int64_t)put_err(err, cap, "No such file or directory");
    // Store index + 1 as a positive handle (VFS files remain stable during a query).
    size_t idx = (size_t)(f - vfs_files);
    return (int64_t)(idx + 1);
}

int32_t monodons_file_fill(int64_t handle, uint64_t at, uint8_t *into, size_t len, uint8_t *err, size_t cap) {
    if (handle <= 0 || (size_t)(handle - 1) >= vfs_count) return put_err(err, cap, "Bad file handle");
    VfsFile *f = &vfs_files[(size_t)(handle - 1)];
    if (at > f->len || len > f->len - at) return put_err(err, cap, "Unexpected end of file");
    if (len) memcpy(into, f->data + at, len);
    return 0;
}

void monodons_file_close(int64_t handle) { (void)handle; }
void monodons_file_forget(uint64_t ses) { (void)ses; }

uint64_t monodons_file_mark(uint64_t ses, uint32_t first) {
    (void)ses; (void)first;
    uint64_t h = 1;
    for (size_t i = 0; i < vfs_count; i++) {
        h = (h ^ (uint64_t)vfs_files[i].len) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 32;
    }
    return h;
}

int32_t monodons_path_kind(uint64_t ses, const uint8_t *path, size_t n) {
    (void)ses;
    if (vfs_find(path, n)) return 1;
    const uint8_t *p; size_t pn;
    vfs_norm(path, n, &p, &pn);
    if (pn == 0 || (pn == 1 && p[0] == '.')) return 2;
    while (pn > 0 && p[pn - 1] == '/') pn--;
    if (pn == 0) return 2;
    for (size_t i = 0; i < vfs_count; i++) {
        if (vfs_files[i].path_len > pn && memcmp(vfs_files[i].path, p, pn) == 0 && vfs_files[i].path[pn] == '/') {
            return 2;
        }
    }
    return 0;
}

int32_t monodons_path_facts(const uint8_t *path, size_t n, int64_t *out, size_t nout) {
    VfsFile *f = vfs_find(path, n);
    if (!f) return 2; // ENOENT
    if (nout >= 1) out[0] = (int64_t)f->len;
    if (nout >= 2) out[1] = 0;
    return 0;
}

uint64_t monodons_path_real(const uint8_t *path, size_t n, uint8_t *out, size_t cap) {
    const uint8_t *p; size_t pn;
    vfs_norm(path, n, &p, &pn);
    if (pn + 1 > cap) return 0;
    out[0] = '/';
    if (pn) memcpy(out + 1, p, pn);
    return pn + 1;
}

int64_t monodons_dir_list(const uint8_t *path, size_t n, uint8_t *out, size_t cap) {
    const uint8_t *p; size_t pn;
    vfs_norm(path, n, &p, &pn);
    if (pn == 1 && p[0] == '.') pn = 0;
    while (pn > 0 && p[pn - 1] == '/') pn--;
    size_t used = 0;
    for (size_t i = 0; i < vfs_count; i++) {
        const char *fp = vfs_files[i].path;
        size_t fl = vfs_files[i].path_len;
        const char *sub = fp;
        size_t sub_len = fl;
        if (pn > 0) {
            if (fl <= pn || memcmp(fp, p, pn) != 0 || fp[pn] != '/') continue;
            sub = fp + pn + 1;
            sub_len = fl - pn - 1;
        }
        // Only direct children; nested entries surface as directories.
        const char *slash = memchr(sub, '/', sub_len);
        uint8_t kind = slash ? 2 : 1;
        size_t name_len = slash ? (size_t)(slash - sub) : sub_len;
        if (name_len == 0) continue;
        if (used + name_len + 2 <= cap) {
            out[used] = kind;
            memcpy(out + used + 1, sub, name_len);
            out[used + 1 + name_len] = 0;
        }
        used += name_len + 2;
    }
    return (int64_t)used;
}

// ---------------------------------------------------------------- Web session

typedef struct {
    uint64_t flag;
    int stopped;
} WasmSession;

uint64_t monodons_web_open(const uint8_t *cfg, size_t n) {
    (void)cfg; (void)n;
    WasmSession *s = calloc(1, sizeof *s);
    return (uint64_t)(uintptr_t)s;
}
void monodons_web_setup(uint64_t ses, const uint8_t *cfg, size_t n) { (void)ses; (void)cfg; (void)n; }
void monodons_web_room(uint64_t ses, uint64_t db, uint64_t ahead, uint64_t whole) { (void)ses; (void)db; (void)ahead; (void)whole; }
void monodons_web_close(uint64_t ses) { free((void *)(uintptr_t)ses); }
void monodons_web_ask(uint64_t ses, const uint8_t *url, size_t un, const uint64_t *spans, size_t n, uint32_t soon) { (void)ses; (void)url; (void)un; (void)spans; (void)n; (void)soon; }
void monodons_web_skip(uint64_t ses, const uint8_t *url, size_t un, const uint64_t *spans, size_t n) { (void)ses; (void)url; (void)un; (void)spans; (void)n; }
int32_t monodons_web_ready(uint64_t ses, const uint8_t *url, size_t un, const uint64_t *spans, size_t n) { (void)ses; (void)url; (void)un; (void)spans; (void)n; return 0; }
void monodons_web_rest(uint64_t ses) { (void)ses; }
int64_t monodons_web_page(uint64_t ses, const uint8_t *url, size_t un, uint8_t *into, size_t len, uint8_t *err, size_t cap) {
    (void)ses; (void)url; (void)un; (void)into; (void)len;
    return -(int64_t)put_err(err, cap, "Remote HTTP/S3 reads are not available in browser WebAssembly");
}
void monodons_web_ask_tail(uint64_t ses, const uint8_t *url, size_t un, uint64_t len) { (void)ses; (void)url; (void)un; (void)len; }
uint32_t monodons_web_trust(uint64_t ses, uint32_t ms) { (void)ses; (void)ms; return 0; }
int32_t monodons_web_size(uint64_t ses, const uint8_t *url, size_t un, uint64_t tail, uint64_t *size, size_t one, uint8_t *err, size_t cap) {
    (void)ses; (void)url; (void)un; (void)tail; (void)one;
    if (size) size[0] = 0;
    return put_err(err, cap, "Remote HTTP/S3 reads are not available in browser WebAssembly");
}
int32_t monodons_web_read(uint64_t ses, const uint8_t *url, size_t un, uint64_t at, uint8_t *into, size_t len, uint8_t *err, size_t cap) {
    (void)ses; (void)url; (void)un; (void)at; (void)into; (void)len;
    return put_err(err, cap, "Remote HTTP/S3 reads are not available in browser WebAssembly");
}
uint32_t monodons_web_begin(uint64_t ses, uint32_t early) {
    (void)early;
    WasmSession *s = (WasmSession *)(uintptr_t)ses;
    if (s) s->stopped = 0;
    return 0;
}
void monodons_web_stop(uint64_t ses) {
    WasmSession *s = (WasmSession *)(uintptr_t)ses;
    if (s) s->stopped = 1;
}
int32_t monodons_web_stopped(uint64_t ses) {
    WasmSession *s = (WasmSession *)(uintptr_t)ses;
    return s ? s->stopped : 0;
}
int *monodons_web_stop_at(uint64_t ses) {
    WasmSession *s = (WasmSession *)(uintptr_t)ses;
    return s ? &s->stopped : NULL;
}
void monodons_web_tie(uint64_t ses, uint64_t flag) {
    WasmSession *s = (WasmSession *)(uintptr_t)ses;
    if (s) s->flag = flag;
}
uint64_t monodons_web_tied(uint64_t ses) {
    WasmSession *s = (WasmSession *)(uintptr_t)ses;
    return s ? s->flag : 0;
}
void monodons_web_stats(uint64_t ses, uint64_t *out, size_t n) {
    (void)ses;
    for (size_t i = 0; i < n; i++) out[i] = 0;
}
void monodons_web_only(uint64_t ses, const uint8_t *files, size_t n) { (void)ses; (void)files; (void)n; }

// ---------------------------------------------------------------- Heap accounting

uint32_t monodons_heap_account(uint32_t of) { return of ? of : 1; }
void monodons_heap_shut(uint32_t a) { (void)a; }
void monodons_heap_limit(uint32_t a, uint64_t most, uint64_t spare, const uint8_t *dir, size_t n, uint64_t disk, uint64_t said, uint64_t flag) {
    (void)a; (void)most; (void)spare; (void)dir; (void)n; (void)disk; (void)said; (void)flag;
}
uint64_t monodons_heap_disk(const uint8_t *dir, size_t n, uint64_t most) { (void)dir; (void)n; (void)most; return 0; }
int32_t monodons_heap_over(void) { return 0; }
void monodons_heap_away(uint64_t *to, size_t n) { for (size_t i = 0; i < n; i++) to[i] = 0; }
void monodons_heap_for(uint32_t a, uint64_t flag) { (void)a; (void)flag; }

// ---------------------------------------------------------------- Unused Arrow & Deep stubs

void monodons_say(const uint8_t *p, size_t n) { (void)p; (void)n; }
void monodons_arrow_rest(uint64_t conn, uint64_t schema, uint64_t out, uint64_t state) { (void)conn; (void)schema; (void)out; (void)state; }
void monodons_arrow_said(uint8_t *out, size_t n) { (void)out; (void)n; }
uint64_t monodons_arrow_said_len(void) { return 0; }
void monodons_arrow_schema(uint64_t out, const uint8_t *p, size_t n, int32_t views) { (void)out; (void)p; (void)n; (void)views; }
void monodons_arrow_hand(uint64_t from, uint64_t to) { (void)from; (void)to; }
uint64_t monodons_arrow_length(uint64_t at) { (void)at; return 0; }
void monodons_arrow_forget(uint64_t whose) { (void)whose; }
uint64_t monodons_arrow_open(uint64_t stream) { (void)stream; return 0; }
int64_t monodons_arrow_lend(uint64_t h, uint64_t id, uint64_t rows, uint64_t bytes) { (void)h; (void)id; (void)rows; (void)bytes; return -1; }
void monodons_arrow_close(uint64_t h) { (void)h; }
void monodons_arrow_give(uint64_t at) { (void)at; }
uint64_t monodons_arrow_early(uint64_t whose) { (void)whose; return 0; }
void monodons_arrow_root(uint64_t to, uint64_t n, uint64_t kids, int32_t views) { (void)to; (void)n; (void)kids; (void)views; }
uint64_t monodons_arrow_put(uint64_t up, uint32_t kind, uint64_t n, int32_t one, uint64_t kids,
                            const uint8_t *ok, size_t nok, const int64_t *i, size_t ni, const int64_t *hi, size_t nhi,
                            const double *f, size_t nf, const uint32_t *off, size_t noff, const uint8_t *b, size_t nb,
                            const uint32_t *codes, size_t nc) {
    (void)up; (void)kind; (void)n; (void)one; (void)kids; (void)ok; (void)nok; (void)i; (void)ni;
    (void)hi; (void)nhi; (void)f; (void)nf; (void)off; (void)noff; (void)b; (void)nb; (void)codes; (void)nc;
    return 0;
}
int64_t monodons_arrow_gather(uint64_t up, uint32_t kind, const uint32_t *sel, size_t nsel, int32_t gaps, uint64_t most,
                              const uint8_t *ok, size_t nok, const int64_t *i, size_t ni, const int64_t *hi, size_t nhi,
                              const double *f, size_t nf, const uint32_t *off, size_t noff, const uint8_t *b, size_t nb,
                              const uint32_t *codes, size_t nc) {
    (void)up; (void)kind; (void)sel; (void)nsel; (void)gaps; (void)most; (void)ok; (void)nok; (void)i; (void)ni;
    (void)hi; (void)nhi; (void)f; (void)nf; (void)off; (void)noff; (void)b; (void)nb; (void)codes; (void)nc;
    return -1;
}
void monodons_arrow_drop(uint64_t at) { (void)at; }
void monodons_arrow_room(uint64_t up, uint64_t bytes) { (void)up; (void)bytes; }
uint32_t monodons_arrow_reaches(uint64_t id, uint64_t field) { (void)id; (void)field; return 0; }
int64_t monodons_arrow_reach(uint64_t up, uint64_t id, uint64_t field, int32_t gaps, uint64_t most, const uint32_t *sel, size_t nsel) {
    (void)up; (void)id; (void)field; (void)gaps; (void)most; (void)sel; (void)nsel; return -1;
}
uint64_t monodons_arrow_reach_nums(uint64_t id, uint64_t field, int32_t gaps, const uint32_t *sel, size_t nsel,
                                   int64_t *i, size_t ni, double *f, size_t nf, uint8_t *b, size_t nb, uint8_t *ok, size_t nok) {
    (void)id; (void)field; (void)gaps; (void)sel; (void)nsel; (void)i; (void)ni; (void)f; (void)nf; (void)b; (void)nb; (void)ok; (void)nok;
    return 0;
}
uint64_t monodons_arrow_reach_nulls(uint64_t id, uint64_t field, const uint32_t *sel, size_t nsel, uint8_t *ok, size_t nok) {
    (void)id; (void)field; (void)sel; (void)nsel; (void)ok; (void)nok; return 0;
}
uint64_t monodons_arrow_reach_text(uint64_t id, uint64_t field, const uint32_t *sel, size_t nsel, uint32_t *off, size_t noff, uint8_t *out, size_t nout) {
    (void)id; (void)field; (void)sel; (void)nsel; (void)off; (void)noff; (void)out; (void)nout; return 0;
}
uint32_t monodons_arrow_passes(uint64_t id, uint64_t g, uint64_t field) { (void)id; (void)g; (void)field; return 0; }
int64_t monodons_arrow_pass(uint64_t up, uint64_t id, uint64_t g, uint64_t field, uint64_t from, int32_t all, uint64_t most, const uint32_t *sel, size_t nsel) {
    (void)up; (void)id; (void)g; (void)field; (void)from; (void)all; (void)most; (void)sel; (void)nsel; return -1;
}
uint64_t monodons_arrow_group_rows(uint64_t id, uint64_t g) { (void)id; (void)g; return 0; }
uint64_t monodons_arrow_group_bytes(uint64_t id, uint64_t g, uint64_t field) { (void)id; (void)g; (void)field; return 0; }
uint64_t monodons_arrow_group_nulls(uint64_t id, uint64_t g, uint64_t field) { (void)id; (void)g; (void)field; return 0; }
uint64_t monodons_arrow_slices(uint64_t id, uint64_t g) { (void)id; (void)g; return 0; }
uint64_t monodons_arrow_slice_rows(uint64_t id, uint64_t g, uint64_t k) { (void)id; (void)g; (void)k; return 0; }
int64_t monodons_arrow_within(uint64_t h, int64_t lo, int64_t hi, uint32_t not_, const uint32_t *pick, size_t npick, uint32_t *to, size_t nto) {
    (void)h; (void)lo; (void)hi; (void)not_; (void)pick; (void)npick; (void)to; (void)nto; return -1;
}
int64_t monodons_arrow_belt(uint64_t h, int64_t flip, int64_t lo, int64_t hi, uint64_t *to, size_t room, int64_t *tell, size_t three) {
    (void)h; (void)flip; (void)lo; (void)hi; (void)to; (void)room; (void)tell; (void)three; return -1;
}
uint32_t monodons_arrow_add_reals(uint64_t h, uint32_t loose, int64_t *to, size_t two) { (void)h; (void)loose; (void)to; (void)two; return 0; }
int64_t monodons_arrow_within_real(uint64_t h, int64_t lo, int64_t hi, uint32_t not_, const uint32_t *pick, size_t npick, uint32_t *to, size_t nto) {
    (void)h; (void)lo; (void)hi; (void)not_; (void)pick; (void)npick; (void)to; (void)nto; return -1;
}
int64_t monodons_arrow_same_texts(uint64_t h, const uint8_t *x, size_t nx, uint32_t not_, const uint32_t *pick, size_t npick, uint32_t *to, size_t nto) {
    (void)h; (void)x; (void)nx; (void)not_; (void)pick; (void)npick; (void)to; (void)nto; return -1;
}
int64_t monodons_arrow_like(uint64_t h, const uint8_t *x, size_t nx, const uint32_t *len, size_t nlen, uint32_t how, const uint32_t *pick, size_t npick, uint32_t *to, size_t nto) {
    (void)h; (void)x; (void)nx; (void)len; (void)nlen; (void)how; (void)pick; (void)npick; (void)to; (void)nto; return -1;
}
uint32_t monodons_arrow_pick(uint64_t h, const uint32_t *rows, size_t nrows, int64_t *out, size_t nout, int64_t *hi, size_t nhi, double *real, size_t nreal, uint8_t *ok, size_t nok) {
    (void)h; (void)rows; (void)nrows; (void)out; (void)nout; (void)hi; (void)nhi; (void)real; (void)nreal; (void)ok; (void)nok; return 0;
}
uint32_t monodons_arrow_lens(uint64_t h, const uint32_t *rows, size_t nrows, int64_t *out, size_t nout, uint8_t *ok, size_t nok) {
    (void)h; (void)rows; (void)nrows; (void)out; (void)nout; (void)ok; (void)nok; return 0;
}
uint32_t monodons_arrow_fold(uint64_t h, uint32_t what, int64_t *to, size_t nto) { (void)h; (void)what; (void)to; (void)nto; return 0; }
uint64_t monodons_arrow_view(uint64_t id, uint64_t g, uint64_t k, uint64_t field, uint64_t from, uint64_t n) { (void)id; (void)g; (void)k; (void)field; (void)from; (void)n; return 0; }
void monodons_arrow_unview(uint64_t h) { (void)h; }
uint64_t monodons_arrow_rows(uint64_t h, uint64_t k) { (void)h; (void)k; return 0; }
int32_t monodons_arrow_has_nulls(uint64_t h, uint64_t k) { (void)h; (void)k; return 0; }
uint64_t monodons_arrow_ok(uint64_t h, uint64_t k, uint8_t *out, size_t nout) { (void)h; (void)k; (void)out; (void)nout; return 0; }
uint32_t monodons_arrow_is_bool8(uint64_t h, uint64_t k) { (void)h; (void)k; return 0; }
void monodons_arrow_bools(uint64_t h, uint64_t k, uint8_t *out, size_t nout) { (void)h; (void)k; (void)out; (void)nout; }
void monodons_arrow_ints(uint64_t h, uint64_t k, int64_t *out, size_t nout) { (void)h; (void)k; (void)out; (void)nout; }
void monodons_arrow_floats(uint64_t h, uint64_t k, double *out, size_t nout) { (void)h; (void)k; (void)out; (void)nout; }
void monodons_arrow_wide(uint64_t h, uint64_t k, int64_t *lo, size_t nlo, int64_t *hi, size_t nhi) { (void)h; (void)k; (void)lo; (void)nlo; (void)hi; (void)nhi; }
void monodons_arrow_offs(uint64_t h, uint64_t k, uint32_t *out, size_t nout) { (void)h; (void)k; (void)out; (void)nout; }
uint64_t monodons_arrow_text_len(uint64_t h, uint64_t k) { (void)h; (void)k; return 0; }
uint64_t monodons_arrow_dict_len(uint64_t h, uint64_t k) { (void)h; (void)k; return 0; }
void monodons_arrow_text(uint64_t h, uint64_t k, uint32_t *off, size_t noff, uint8_t *out, size_t nout) { (void)h; (void)k; (void)off; (void)noff; (void)out; (void)nout; }
void monodons_arrow_codes(uint64_t h, uint64_t k, uint32_t *out, size_t nout) { (void)h; (void)k; (void)out; (void)nout; }
uint64_t monodons_arrow_some_len(uint64_t h, uint64_t k, const uint32_t *rows, size_t nrows) { (void)h; (void)k; (void)rows; (void)nrows; return 0; }
void monodons_arrow_some(uint64_t h, uint64_t k, const uint32_t *rows, size_t nrows, uint32_t *off, size_t noff, uint8_t *out, size_t nout) {
    (void)h; (void)k; (void)rows; (void)nrows; (void)off; (void)noff; (void)out; (void)nout;
}
int64_t monodons_arrow_words(uint64_t h, uint32_t *codes, size_t ncodes, uint32_t *first, size_t nfirst) {
    (void)h; (void)codes; (void)ncodes; (void)first; (void)nfirst; return -1;
}
int32_t monodons_deep_call(uint32_t what, uint64_t conn, const uint8_t *a, size_t an, const uint8_t *b, size_t bn, uint64_t n) {
    (void)what; (void)conn; (void)a; (void)an; (void)b; (void)bn; (void)n; return 1;
}
void monodons_deep_ease(void) {}

// ---------------------------------------------------------------- Minimal POSIX / WASI shims for stdlib defaults

int32_t __wasi_clock_time_get(uint32_t id, uint64_t precision, uint64_t *out) {
    (void)id; (void)precision;
    if (out) *out = monodons_mem_clock();
    return 0;
}
int32_t getentropy(uint8_t *buf, size_t len) {
    for (size_t i = 0; i < len; ) {
        uint64_t r = monodons_luck();
        for (int b = 0; b < 8 && i < len; b++, i++) buf[i] = (uint8_t)(r >> (b * 8));
    }
    return 0;
}
int32_t open(const char *path, int32_t flags, ...) { (void)path; (void)flags; return -1; }
int32_t close(int32_t fd) { (void)fd; return -1; }
int32_t mkdir(const char *path, uint32_t mode) { (void)path; (void)mode; return -1; }
int32_t rmdir(const char *path) { (void)path; return -1; }
int32_t unlink(const char *path) { (void)path; return -1; }
int32_t rename(const char *from, const char *to) { (void)from; (void)to; return -1; }
int32_t fstatat(int32_t dirfd, const char *name, void *st, int32_t flags) { (void)dirfd; (void)name; (void)st; (void)flags; return -1; }

#endif
