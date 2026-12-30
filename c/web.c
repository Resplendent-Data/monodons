#ifndef __wasm__
// Ranged reads over HTTP(S) and S3. How one answer is got from one address is behind `wire.h`.
//
// One background thread owns every transfer and keeps connections open between queries. A session belongs to one connection of the
// database: it says which bytes it will need ("ask"), copies them out ("read"), which waits only for what has not arrived, and says
// when it needs them no more ("skip"). What is fetched of a file lies in pieces that never overlap.
//
// No byte is handed out before the answer it came in was looked at: it has to be the bytes asked for, of a file as long as before, of
// the same version (ETag, or else the time of its last change). What was cut short is asked for again from there on.
#define _GNU_SOURCE  // strcasestr
#include "wire.h"
#include <ctype.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

void monodons_file_forget(uint64_t ses);

enum { QUEUED, RUNNING, DONE, FAILED };
enum { UNSEEN, BYTES, PAGE, NOTHING };   // what the body of an answer is
#define PIECE (4u * 1024 * 1024)         // the most that one request asks for
#define GAP (512u * 1024)                // so many bytes nobody needs are fetched too where that saves a request, if nobody says how many
#define EACH 64                          // transfers at once for a session
#define MAX_TRIES 5
#define ERR 300

// How to reach the buckets whose addresses begin with `scope`.
typedef struct Access { struct Access *next; char *scope, *endpoint, *region, *key, *secret, *token; int host, plain; } Access;
typedef struct Setup { struct Access *access; char *ca, *proxy, *proxy_user; int tries, patience, keep; uint64_t gap; } Setup;

typedef struct File {
    struct File *next;                   // with the same hash
    char *url;
    char *via;                           // where the server sent us
    char *region;                        // where the bucket says it is
    char *etag, *when;                   // the version read, as the first answer had it
    uint64_t size;
    int known, checked;                  // whether `size` is known; whether the file was looked at since the query began
    double seen;                         // when the server last said which version it has
    int plain;                           // the server does not know "the last bytes": ask for the size first
    struct Seg *segs;                    // by position
} File;
typedef struct Answer { long length, retry; int ranged, packed, marked; uint64_t from, to, total; char *etag, *when, *region; } Answer;
typedef struct Seg {
    struct Seg *next, *line;             // in the file; in the queue
    struct Session *ses;
    File *file;
    uint64_t at, len, got, pass;         // `got` bytes are there; `pass` more come before the rest
    uint64_t room, cost;                 // bytes allocated, and counted as held
    uint8_t *buf;
    double due, moved;                   // when to try again; when the last byte came
    pthread_cond_t came;                 // for those who wait for it
    uint64_t wants;                      // how many bytes have to be there for the first of them to go on
    int state, uses, waiters, tries, hops, turns, patience;
    int soon, fresh;                     // others wait for it; the end of a file that nobody looked at yet
    int lent, stop;                      // whether somebody asked for it ahead; whether nobody wants the rest of it any more
    int tail, whole;                     // the end of a file, until the answer says where it is; all of one, however long
    int body, enough, odd, ahead;        // see above; nothing more is needed; it may go better next time; counted as held
    int quiet;                           // the last try got no answer
    Answer ans;
    Wire *wire;
    char page[600];                      // how an error page begins
    size_t paged;
    char err[ERR], said[WIRE_SAID];      // what went wrong, and what else there is to say about it
} Seg;
#define SHELF 1024
typedef struct Session {
    struct Session *next;
    Setup *set;
    char *cfg, *only;                    // `only` has the files that may be read, each with a 0 byte after it
    size_t some;                         // how long that is; 0 when all may be
    File *files[SHELF];
    Seg *line, *last;                    // waiting to start, oldest first
    void *here;                          // files on this machine, see file.c
    int length;                          // of that line
    int running, closed, stopped, early, most;
    int any;                             // whether there may be files to clear at the start of a query
    uint64_t held, idle, budget, largest, requests, bytes, flag;
    uint64_t db, rested;                 // whose memory it takes, and the how manieth it was to end its last statement; 0 while one runs
    uint64_t tails, tailed;              // how many ends of files came, and how much that was
} Session;

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ended = PTHREAD_COND_INITIALIZER;    // for a session whose transfers have to end first
static const Net *net;                   // how the servers are asked
static Session *sessions;
static int active, most_active = 256;    // when so many run, a session only gets its share on top
enum { MOST_OPEN = 2048 };
static int most_open = MOST_OPEN;        // the most there may be with those; each can take three files, a socket and both ends of a pipe
static struct Seg *run[MOST_OPEN];       // those that run, in no order
static pid_t owner;

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static char *dup_n(const void *s, size_t n) { char *r = malloc(n + 1); memcpy(r, s, n); r[n] = 0; return r; }
static void put(char **to, char *s) { free(*to); *to = s; }

// ---------------------------------------------------------------- signatures

typedef struct { uint32_t h[8]; uint8_t b[64]; uint64_t n; } Sha;
static void sha_block(Sha *s, const uint8_t *p) {
    static const uint32_t K[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    uint32_t w[64], v[8];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[i * 4] << 24 | p[i * 4 + 1] << 16 | p[i * 4 + 2] << 8 | p[i * 4 + 3];
#define R(x, n) ((x) >> (n) | (x) << (32 - (n)))
    for (int i = 16; i < 64; i++) w[i] = w[i - 16] + w[i - 7] + (R(w[i - 15], 7) ^ R(w[i - 15], 18) ^ w[i - 15] >> 3) + (R(w[i - 2], 17) ^ R(w[i - 2], 19) ^ w[i - 2] >> 10);
    memcpy(v, s->h, 32);
    for (int i = 0; i < 64; i++) {
        uint32_t a = v[7] + (R(v[4], 6) ^ R(v[4], 11) ^ R(v[4], 25)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + K[i] + w[i];
        uint32_t b = (R(v[0], 2) ^ R(v[0], 13) ^ R(v[0], 22)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
        memmove(v + 1, v, 28);
        v[4] += a;
        v[0] = a + b;
    }
#undef R
    for (int i = 0; i < 8; i++) s->h[i] += v[i];
}
static void sha_new(Sha *s) {
    static const uint32_t H[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(s->h, H, 32);
    s->n = 0;
}
static void sha_add(Sha *s, const void *d, size_t n) {
    const uint8_t *p = d;
    for (; n; n--) {
        s->b[s->n++ % 64] = *p++;
        if (s->n % 64 == 0) sha_block(s, s->b);
    }
}
static void sha_end(Sha *s, uint8_t out[32]) {
    uint64_t bits = s->n * 8;
    sha_add(s, "\x80", 1);
    while (s->n % 64 != 56) sha_add(s, "", 1);
    uint8_t l[8];
    for (int i = 0; i < 8; i++) l[i] = (uint8_t)(bits >> (56 - i * 8));
    sha_add(s, l, 8);
    for (int i = 0; i < 32; i++) out[i] = (uint8_t)(s->h[i / 4] >> (24 - i % 4 * 8));
}
static void mac(const void *key, size_t kn, const char *text, uint8_t out[32]) {
    uint8_t k[64] = {0}, x[64];
    Sha s;
    if (kn > 64) { sha_new(&s); sha_add(&s, key, kn); sha_end(&s, k); } else memcpy(k, key, kn);
    for (int i = 0; i < 64; i++) x[i] = k[i] ^ 0x36;
    sha_new(&s); sha_add(&s, x, 64); sha_add(&s, text, strlen(text)); sha_end(&s, out);
    for (int i = 0; i < 64; i++) x[i] = k[i] ^ 0x5c;
    sha_new(&s); sha_add(&s, x, 64); sha_add(&s, out, 32); sha_end(&s, out);
}
static void hex(const uint8_t *b, char *out) { for (int i = 0; i < 32; i++) sprintf(out + i * 2, "%02x", b[i]); }
static char *print(const char *f, ...) {
    va_list a, b;
    va_start(a, f);
    va_copy(b, a);
    int n = vsnprintf(NULL, 0, f, a);
    char *r = malloc((size_t)n + 1);
    vsnprintf(r, (size_t)n + 1, f, b);
    va_end(a);
    va_end(b);
    return r;
}

// Signs a GET of `url` (AWS Signature Version 4), whose path and query are already written the way they are signed. Ranges are left out
// of it, so nobody between has to leave them alone. Returns the lines of the request that say so.
static char *sign(const Access *a, const char *region, const char *url) {
    const char *host = strstr(url, "://") + 3, *path = host + strcspn(host, "/?"), *q = strchr(path, '?');
    size_t hn = (size_t)(path - host), pn = q ? (size_t)(q - path) : strlen(path);
    // The port is only named where it is not the usual one.
    if (hn > 4 && !strncmp(url, "https:", 6) && !strncmp(path - 4, ":443", 4)) hn -= 4;
    else if (hn > 3 && !strncmp(url, "http:", 5) && !strncmp(path - 3, ":80", 3)) hn -= 3;
    time_t t = time(NULL);
    struct tm g;
    gmtime_r(&t, &g);
    char day[16], at[24], sum[65], sig[65];
    strftime(day, sizeof day, "%Y%m%d", &g);
    strftime(at, sizeof at, "%Y%m%dT%H%M%SZ", &g);
    const char *names = *a->token ? "host;x-amz-content-sha256;x-amz-date;x-amz-security-token" : "host;x-amz-content-sha256;x-amz-date";
    char *token = *a->token ? print("x-amz-security-token:%s\n", a->token) : strdup("");
    char *can = print("GET\n%.*s%s\n%s\nhost:%.*s\nx-amz-content-sha256:UNSIGNED-PAYLOAD\nx-amz-date:%s\n%s\n%s\nUNSIGNED-PAYLOAD", (int)pn, path, pn ? "" : "/", q ? q + 1 : "", (int)hn, host, at, token, names);
    uint8_t k[32];
    Sha s;
    sha_new(&s); sha_add(&s, can, strlen(can)); sha_end(&s, k);
    hex(k, sum);
    char *text = print("AWS4-HMAC-SHA256\n%s\n%s/%s/s3/aws4_request\n%s", at, day, region, sum), *first = print("AWS4%s", a->secret);
    mac(first, strlen(first), day, k);
    mac(k, 32, region, k);
    mac(k, 32, "s3", k);
    mac(k, 32, "aws4_request", k);
    mac(k, 32, text, k);
    hex(k, sig);
    char *l = print("Authorization: AWS4-HMAC-SHA256 Credential=%s/%s/%s/s3/aws4_request, SignedHeaders=%s, Signature=%s\r\nx-amz-date: %s\r\nx-amz-content-sha256: UNSIGNED-PAYLOAD\r\n%s%s%s",
        a->key, day, region, names, sig, at, *a->token ? "x-amz-security-token: " : "", a->token, *a->token ? "\r\n" : "");
    free(token); free(can); free(text); free(first);
    return l;
}

// ---------------------------------------------------------------- addresses

static const char *const SCHEMES[] = {"s3://", "s3a://", "s3n://", "gs://", "gcs://", "r2://"};
static size_t bucket_at(const char *url) {
    for (size_t i = 0; i < sizeof SCHEMES / sizeof *SCHEMES; i++) if (!strncmp(url, SCHEMES[i], strlen(SCHEMES[i]))) return strlen(SCHEMES[i]);
    return 0;
}
// The longest scope that fits decides, as with DuckDB's secrets.
static const Access *access_to(const Setup *s, const char *url) {
    const Access *best = NULL;
    for (const Access *a = s->access; a; a = a->next) if (!strncmp(url, a->scope, strlen(a->scope)) && (!best || strlen(a->scope) > strlen(best->scope))) best = a;
    return best;
}
static const char *region_of(const File *f, const Access *a) { return f->region ? f->region : a->region; }
// s3://bucket/key as a plain address. The key is percent-encoded; what follows \x01 is a query that is written as it has to be.
static char *address(const Setup *set, const File *f) {
    const char *url = f->url;
    size_t skip = bucket_at(url);
    if (!skip) {
        // What an address may not contain is encoded, all else is the caller's business.
        char *r = malloc(strlen(url) * 3 + 1), *o = r;
        for (const char *p = url; *p; p++) if ((unsigned char)*p <= ' ' || (unsigned char)*p >= 127 || strchr("\"<>\\^`{|}", *p)) o += sprintf(o, "%%%02X", (unsigned char)*p); else *o++ = *p;
        *o = 0;
        return r;
    }
    const Access *a = access_to(set, url);
    const char *b = url + skip, *k = b + strcspn(b, "/\x01");
    int n = (int)(k - b), google = url[0] == 'g';
    const char *region = region_of(f, a), *end = *a->endpoint ? a->endpoint : google ? "storage.googleapis.com" : NULL;
    char *r = malloc(strlen(url) * 3 + (end ? strlen(end) : 0) + strlen(region) + 96), *o;
    int own = end && strstr(end, "amazonaws.com") && f->region;      // the bucket said that this endpoint is not where it is
    if (!end || own) {
        // A dot in the name would not fit the server's certificate.
        const char *zone = !strncmp(region, "cn-", 3) ? "amazonaws.com.cn" : "amazonaws.com", *way = a->plain ? "http" : "https";
        if (memchr(b, '.', (size_t)n) || a->host < 0) o = r + sprintf(r, "%s://s3.%s.%s/%.*s", way, region, zone, n, b);
        else o = r + sprintf(r, "%s://%.*s.s3.%s.%s", way, n, b, region, zone);
    } else {
        const char *h = strstr(end, "://"), *way = a->plain ? "http" : "https";
        size_t wn = h ? (size_t)(h - end) : strlen(way), hn = strlen(h ? h + 3 : end);
        if (h) way = end;
        h = h ? h + 3 : end;
        while (hn && h[hn - 1] == '/') hn--;
        // Stores of one's own mostly have one name for all buckets.
        int host = a->host ? a->host > 0 : strstr(end, "amazonaws.com") || strstr(end, "aliyuncs.com") || strstr(end, "myqcloud.com");
        if (host) o = r + sprintf(r, "%.*s://%.*s.%.*s", (int)wn, way, n, b, (int)hn, h);
        else o = r + sprintf(r, "%.*s://%.*s/%.*s", (int)wn, way, (int)hn, h, n, b);
    }
    if (*k != '/') *o++ = '/';
    for (; *k && *k != 1; k++) {
        unsigned char c = (unsigned char)*k;
        if (isalnum(c) && c < 128 || strchr("-_.~/", c)) *o++ = (char)c; else o += sprintf(o, "%%%02X", c);
    }
    strcpy(o, *k ? "?" : "");
    if (*k) strcat(o, k + 1);
    return r;
}
// MONODONS_WEB_ONLY names the hosts that may be asked, with commas between them; tests set it so that nothing ever leaves the machine.
static int may_ask(const char *url) {
    const char *only = getenv("MONODONS_WEB_ONLY"), *h = strstr(url, "://");
    if (!only) return 1;
    if (!h) return 0;
    h += 3;
    size_t n = strcspn(h, "/?#");
    for (size_t i = 0; i < n; i++) if (h[i] == '@') { h += i + 1; n -= i + 1; i = (size_t)-1; }
    if (strcspn(h, ":") < n) n = strcspn(h, ":");
    for (const char *p = only; *p;) {
        size_t k = strcspn(p, ",");
        if (k == n && !strncasecmp(p, h, n)) return 1;
        if (k && n > k + 1 && h[n - k - 1] == '.' && !strncasecmp(h + n - k, p, k)) return 1;     // a host below it
        p += k + (p[k] == ',');
    }
    return 0;
}

// ---------------------------------------------------------------- pieces

static void ans_clear(Answer *a) { free(a->etag); free(a->when); free(a->region); memset(a, 0, sizeof *a); a->length = -1; }
static void seg_free(Seg *s) { ans_clear(&s->ans); free(s->buf); pthread_cond_destroy(&s->came); free(s); }
// Whether bytes count as wanted soon, or are only kept because somebody may still want them.
static void count(Seg *s) {
    Session *q = s->ses;
    uint64_t cost = s->buf ? (s->state == RUNNING && s->tail && q->tails ? s->cost : s->len) : 0;
    int ahead = s->uses > 0 || s->fresh || s->waiters || s->state < DONE;
    if (s->ahead) q->held -= s->cost; else q->idle -= s->cost;
    s->cost = cost;
    s->ahead = ahead;
    if (ahead) q->held += cost; else q->idle += cost;
}
static void unline(Seg *s) {
    Session *q = s->ses;
    q->length--;
    Seg *was = NULL;
    for (Seg **p = &q->line; *p; was = *p, p = &(*p)->line) if (*p == s) {
        *p = s->line;
        if (q->last == s) q->last = was;
        break;
    }
}
static void drop(Seg *s) {
    if (s->state == QUEUED) unline(s);
    for (Seg **p = &s->file->segs; *p; p = &(*p)->next) if (*p == s) { *p = s->next; break; }
    if (s->ahead) s->ses->held -= s->cost; else s->ses->idle -= s->cost;
    seg_free(s);
}
// What somebody waits for goes first.
static void enqueue(Seg *s) {
    Session *q = s->ses;
    s->state = QUEUED;
    s->line = NULL;
    q->length++;
    if (s->waiters || s->soon) {
        Seg **p = &q->line;
        if (!s->waiters) while (*p && ((*p)->waiters || (*p)->soon)) p = &(*p)->line;
        if (!(s->line = *p)) q->last = s;
        *p = s;
        return;
    }
    if (q->last) q->last->line = s; else q->line = s;
    q->last = s;
}
static void insert(Seg *s) {
    Seg **p = &s->file->segs;
    while (*p && (*p)->at < s->at) p = &(*p)->next;
    s->next = *p;
    *p = s;
}

// ---------------------------------------------------------------- answers

static int header(const char *b, size_t n, const char *name, char **value) {
    size_t k = strlen(name);
    if (n <= k || strncasecmp(b, name, k)) return 0;
    const char *v = b + k, *e = b + n;
    while (v < e && (*v == ' ' || *v == '\t')) v++;
    while (e > v && (e[-1] == '\r' || e[-1] == '\n' || e[-1] == ' ' || e[-1] == '\t')) e--;
    *value = dup_n(v, (size_t)(e - v));
    return 1;
}
static const char ZONE[] = "abcdefghijklmnopqrstuvwxyz0123456789-";       // what a region can be made of; it becomes a part of the name of a host
static void on_head(void *u, const char *b, size_t n) {
    Seg *s = u;
    Answer *a = &s->ans;
    char *v = NULL;
    s->moved = now();
    if (n > 5 && !strncmp(b, "HTTP/", 5)) ans_clear(a);
    else if (header(b, n, "content-range:", &v)) {
        unsigned long long f, e, t;
        a->ranged = 1;
        a->from = a->total = UINT64_MAX;
        if (sscanf(v, "bytes %llu-%llu/%llu", &f, &e, &t) == 3) { a->from = f; a->to = e; a->total = t; }
        else if (sscanf(v, "bytes %llu-%llu/*", &f, &e) == 2) { a->from = f; a->to = e; }
        else if (sscanf(v, "bytes */%llu", &t) == 1) a->total = t;
    } else if (header(b, n, "content-length:", &v)) a->length = atol(v);
    else if (header(b, n, "content-encoding:", &v)) a->packed = *v && strcasecmp(v, "identity");
    else if (header(b, n, "transfer-encoding:", &v)) a->marked = strcasestr(v, "chunked") != NULL;
    else if (header(b, n, "retry-after:", &v)) a->retry = isdigit((unsigned char)*v) ? atol(v) : 1;
    else if (header(b, n, "etag:", &v)) { put(&a->etag, v); v = NULL; }
    else if (header(b, n, "last-modified:", &v)) { put(&a->when, v); v = NULL; }
    else if (header(b, n, "x-amz-bucket-region:", &v)) { size_t k = strspn(v, ZONE); if (k && k < 40 && !v[k]) { put(&a->region, v); v = NULL; } }
    free(v);
}
static int says(Seg *s, const char *f, ...) {
    va_list a;
    va_start(a, f);
    vsnprintf(s->err, ERR, f, a);
    va_end(a);
    return NOTHING;
}
static const char CHANGED[] = "the file changed while it was being read";
// Only a strong entity-tag can identify bytes across requests (RFC 9110, section 8.8.3).
static int strong_etag(const char *s) {
    if (!s || s[0] != '"') return 0;
    size_t n = strlen(s);
    if (n < 2 || s[n - 1] != '"') return 0;
    for (size_t i = 1; i + 1 < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c <= ' ' || c == '"' || c == 0x7f) return 0;
    }
    return 1;
}
// Whether an answer is about the version of the file that was read so far, which the first one decides.
static int same_file(Seg *s, uint64_t total) {
    File *f = s->file;
    Answer *a = &s->ans;
    if (f->checked) {
        if (total != UINT64_MAX) {
            if (f->known && total != f->size) return 0;
            f->size = total;
            f->known = 1;
        }
        // Some servers ignore If-Match. A range without the original validator could belong to another version.
        if (f->etag) {
            if (!a->etag || strcmp(f->etag, a->etag)) return 0;
            // A weak tag can stay the same when bytes change. Check Last-Modified too.
            if (strong_etag(f->etag)) return 1;
        }
        if (f->when) return a->when && !strcmp(f->when, a->when);
        return 1;
    }
    // What an earlier query left is of another version.
    for (Seg *x = f->segs, *n; x; x = n) { n = x->next; if (x != s) drop(x); }
    put(&f->etag, a->etag ? strdup(a->etag) : NULL);
    put(&f->when, a->when ? strdup(a->when) : NULL);
    f->checked = 1;
    f->seen = now();
    f->known = total != UINT64_MAX;
    if (f->known) f->size = total;
    return 1;
}
static int wrong(Seg *s) { s->odd = 1; return says(s, "the server sent other bytes than those asked for"); }
// Looks at the head of an answer, before the first byte of its body: what is to be done with that, and where it belongs. Called with
// the lock held.
static int judge(Seg *s, long code) {
    File *f = s->file;
    Answer *a = &s->ans;
    if (code != 200 && code != 206) return PAGE;
    if (code == 206) {
        if (s->whole || f->plain && s->tail) return s->whole ? says(s, "the server sent a part of what was asked for") : NOTHING;
        if (!a->ranged || a->from == UINT64_MAX || a->to < a->from) return says(s, "the server does not say which bytes it sent");
        uint64_t n = a->to - a->from + 1;
        // A length that differs is one of something else, such as what a proxy has packed.
        if (a->length >= 0 && (uint64_t)a->length > n || a->packed && (uint64_t)a->length != n) return wrong(s);
        if (s->tail) {
            if (a->total == UINT64_MAX) return says(s, "the server does not say how long the file is");
            // It may send less than that, but has to begin where it was told to.
            n = a->total - a->from;
            if (a->to >= a->total || n > s->len || n < s->len && a->from) return wrong(s);
            if (!same_file(s, a->total)) return says(s, CHANGED);
            for (Seg **p = &f->segs; *p; p = &(*p)->next) if (*p == s) { *p = s->next; break; }
            s->at = a->from;
            s->len = n;
            s->tail = 0;
            if (n < s->room / 2) { free(s->buf); s->room = n; s->buf = malloc(n); }
            insert(s);
            count(s);
            s->ses->tails++;
            s->ses->tailed += n;
            return BYTES;
        }
        if (a->from != s->at + s->got || n > s->len - s->got) return wrong(s);
        return same_file(s, a->total) ? BYTES : says(s, CHANGED);
    }
    // All of the file, by a server that knows nothing of ranges, or because it was asked for that.
    if (a->packed && !bucket_at(f->url)) return says(s, "the server sends the file packed");
    if (s->tail || s->whole) {
        // A body that just ends looks the same when it was cut short.
        if (a->length < 0 && !a->marked) return says(s, "the server does not say how long the file is");
        if (a->length >= 0 && (uint64_t)a->length > s->ses->largest) return says(s, "the server does not support range requests, and the file is too large to hold all of it");
        if (!same_file(s, a->length >= 0 ? (uint64_t)a->length : UINT64_MAX)) return says(s, CHANGED);
        s->whole = 1;
        s->tail = 0;
        s->at = s->got = 0;
        if (a->length >= 0 && (uint64_t)a->length > s->room) { free(s->buf); s->buf = malloc((size_t)a->length); s->room = (uint64_t)a->length; }
        s->len = a->length >= 0 ? (uint64_t)a->length : s->room;
        count(s);
        return BYTES;
    }
    if (!f->known || a->length < 0) return says(s, "the server does not support range requests");
    if (!same_file(s, (uint64_t)a->length)) return says(s, CHANGED);
    s->pass = s->at + s->got;
    return BYTES;
}
static void look(Seg *s) {
    long code = net->status(s->wire);
    pthread_mutex_lock(&mu);
    s->body = s->ses->closed ? NOTHING : judge(s, code);
    pthread_mutex_unlock(&mu);
}
// `n` more bytes are there.
static void come(Seg *s, size_t n) {
    __atomic_store_n(&s->got, s->got + n, __ATOMIC_SEQ_CST);
    // Whoever waits for the first of these bytes need not wait for the last, nor be woken before they are there. That is looked at without the
    // lock, since these are thousands of times a second: he writes down what he wants and then looks at `got`, here it is the other way round, so
    // one of the two sees the other. And the end of a transfer wakes him whatever was seen.
    if (!s->whole && s->got >= __atomic_load_n(&s->wants, __ATOMIC_SEQ_CST)) {
        pthread_mutex_lock(&mu);
        s->wants = UINT64_MAX;
        pthread_cond_broadcast(&s->came);
        pthread_mutex_unlock(&mu);
    }
}
static int on_body(void *u, const char *b, size_t n) {
    Seg *s = u;
    s->moved = now();
    if (!s->body) look(s);
    if (s->body == NOTHING) return 0;
    if (s->body == PAGE) {
        size_t k = sizeof s->page - 1 - s->paged < n ? sizeof s->page - 1 - s->paged : n;
        memcpy(s->page + s->paged, b, k);
        s->paged += k;
        return 1;
    }
    if (s->pass) {
        uint64_t k = s->pass < n ? s->pass : n;
        s->pass -= k;
        b += k;
        n -= (size_t)k;
    }
    if (n > s->len - s->got) {
        if (s->whole && s->ans.length < 0) {
            uint64_t room = s->room * 2 > s->got + n ? s->room * 2 : s->got + n;
            if (s->got + n > s->ses->largest) { says(s, "the server does not support range requests, and the file is too large to hold all of it"); return 0; }
            s->buf = realloc(s->buf, room);
            s->room = s->len = room;
        } else if (s->whole || !s->pass && s->ans.ranged) {
            says(s, "the server sent more than it said");
            s->body = NOTHING;
            return 0;
        } else {
            n = (size_t)(s->len - s->got);
            s->enough = 1;
        }
    }
    memcpy(s->buf + s->got, b, n);
    come(s, n);
    return !s->enough;
}
// Bytes that belong here one after the other need no other place first.
static char *room_for(void *u, size_t *n) {
    Seg *s = u;
    if (!s->body) look(s);
    if (s->body != BYTES || s->pass || s->got >= s->len) return NULL;
    *n = (size_t)(s->len - s->got);
    return (char *)s->buf + s->got;
}
static int on_room(void *u, size_t n, int more) {
    Seg *s = u;
    s->moved = now();
    // All of the file is on its way, of which this was the part that is wanted.
    if (more && s->got + n == s->len && !s->whole && !s->ans.ranged) s->enough = 1;
    come(s, n);
    return !s->enough;
}
static const Taker taker = {on_head, on_body, room_for, on_room};

// ---------------------------------------------------------------- requests

static void start(Seg *s) {
    Session *q = s->ses;
    File *f = s->file;
    char range[64], *lines = NULL;
    if (!s->buf) {
        s->room = s->len ? s->len : 1;
        s->buf = malloc(s->room);
        // Most files are shorter than what is asked for of their end.
        if (s->tail && q->tails) { s->cost = q->tailed / q->tails * 2 + 65536; if (s->cost > s->len) s->cost = s->len; q->held += s->cost; s->ahead = 1; }
    }
    if (s->whole) s->got = 0;
    s->state = RUNNING;
    count(s);
    s->body = UNSEEN;
    s->enough = s->odd = 0;
    s->pass = s->paged = 0;
    ans_clear(&s->ans);
    s->tries++;
    s->turns++;
    q->running++;
    q->requests++;
    active++;
    size_t bucket = bucket_at(f->url);
    char *url = f->via ? strdup(f->via) : address(q->set, f);
    if (s->tail && f->plain) snprintf(range, sizeof range, "0-0");
    else if (s->tail) snprintf(range, sizeof range, "-%llu", (unsigned long long)s->len);
    else snprintf(range, sizeof range, "%llu-%llu", (unsigned long long)(s->at + s->got), (unsigned long long)(s->at + s->len - 1));
    // The first try gives up soon on a server that says nothing, which another one mostly answers at once; the last one does not.
    int last = s->tries >= q->set->tries;
    s->patience = q->set->patience ? q->set->patience : last || s->tries > 3 ? 30 : 2 << s->tries;
    s->moved = now();
    run[active - 1] = s;
    // Nobody else gets to see the signature: a bucket that sends us on is not followed blindly, see `finish`.
    const Access *a = bucket ? access_to(q->set, f->url) : NULL;
    if (a && *a->key) lines = sign(a, region_of(f, a), url);
    // Every range must come from the version the footer came from. A file that an earlier query read may be as it was.
    if (strong_etag(f->etag) && !s->whole) put(&lines, print("%s%s: %s\r\n", lines ? lines : "", f->checked ? "If-Match" : "If-None-Match", f->etag));
    *s->said = 0;
    Ask ask = {
        .url = may_ask(url) ? url : "refused:", .range = s->whole ? NULL : range, .lines = lines ? lines : "", .ca = q->set->ca,
        .proxy = q->set->proxy, .proxy_user = q->set->proxy_user, .beside = *q->set->proxy ? "" : "127.0.0.1,localhost,::1",
        .as_is = bucket > 0,                               // a key can contain literal . and .. segments, and the path that is signed is the one to send
        .fresh = s->quiet,                                 // something in between may have forgotten all the connections that were kept, and tells nobody
        .patience = (s->patience < (last ? 15 : 5) ? s->patience : last ? 15 : 5) * 1000, .who = s, .said = s->said};
    s->wire = net->start(&ask);
    free(lines);
    free(url);
}

static void stop(Seg *s) {
    net->stop(s->wire);
    s->wire = NULL;
    s->ses->running--;
    active--;
    for (int i = 0; i < active; i++) if (run[i] == s) { run[i] = run[active]; break; }
}

static void again(Seg *s, double wait) {
    *s->err = 0;
    s->due = wait > 0 ? now() + wait : 0;
    enqueue(s);
    count(s);
}
static int near_host(const char *a, const char *b) {       // the same server, however it is asked
    const char *x = strstr(a, "://"), *y = strstr(b, "://");
    if (!x || !y) return 0;
    x += 3;
    y += 3;
    size_t n = strcspn(x, "/?#"), m = strcspn(y, "/?#");
    if (n == m && !strncasecmp(x, y, n) && x - a == y - b) return 1;
    // Amazon sends to the region where a new bucket is.
    const char zone[] = ".amazonaws.com";
    size_t z = sizeof zone - 1;
    return !strncmp(a, "https:", 6) && !strncmp(b, "https:", 6) && n > z && m > z && !memchr(y, '@', m) && !strncasecmp(x + n - z, zone, z) && !strncasecmp(y + m - z, zone, z);
}
// Programs look for these words, which are those of libcurl, as in DuckDB's errors.
static const char *const SAYS[] = {
    [WIRE_FINE] = "No error", [WIRE_ADDRESS] = "URL using bad/illegal format or missing URL", [WIRE_SCHEME] = "Unsupported protocol", [WIRE_HOST] = "Could not resolve hostname",
    [WIRE_CONNECT] = "Could not connect to server", [WIRE_LATE] = "Timeout was reached", [WIRE_NOTHING] = "Server returned nothing (no headers, no data)",
    [WIRE_SHORT] = "Transferred a partial file", [WIRE_SEND] = "Failed sending data to the peer", [WIRE_RECEIVE] = "Failure when receiving data from the peer",
    [WIRE_STOPPED] = "Failed writing received data to disk/application", [WIRE_ODD] = "Weird server reply", [WIRE_TLS] = "SSL connect error",
    [WIRE_CERTIFICATE] = "SSL peer certificate or SSH remote key was not OK", [WIRE_AUTHORITIES] = "Problem with the SSL CA cert (path? access rights?)",
    [WIRE_NO_TLS] = "https needs OpenSSL 3 (libssl.so.3), which is not installed", [WIRE_PROXY] = "Could not use the proxy"};
static void fault(Seg *s, int how) {
    // Such a connection is given up although the server took it.
    int low = net->files && how == WIRE_CONNECT ? open("/dev/null", O_RDONLY | O_CLOEXEC) : 0;
    if (low > 0) close(low);
    if (low >= net->files && net->files) { snprintf(s->err, ERR, "This process has %d files open, and with so many the libcurl of macOS reaches no server", net->files); return; }
    snprintf(s->err, ERR, *s->said ? "%s (%s)" : "%s", SAYS[how], s->said);
}
// Where not every file may be read, a server may only lead to one that may, or a bucket to where the same file is.
static int may_lead(const Session *q, const File *f, const char *was, const char *to) {
    if (!q->some) return 1;
    if (bucket_at(f->url)) {
        const char *x = strstr(was, "://") + 3, *y = strstr(to, "://") + 3;
        size_t n = strcspn(x, "./:"), hx = strcspn(x, "/?#"), hy = strcspn(y, "/?#"), k = strcspn(x + hx, "?#");
        return n == strcspn(y, "./:") && !strncasecmp(x, y, n) && k == strcspn(y + hy, "?#") && !memcmp(x + hx, y + hy, k);
    }
    int up = strstr(to, "..") || strchr(to, '\\') || strcasestr(to, "%2e") || strcasestr(to, "%5c") || strstr(to, "%25");
    for (const char *p = q->only; p < q->only + q->some; p += strlen(p) + 1) {
        size_t n = strlen(p);
        if (!strcmp(p, to) || (n && p[n - 1] == '/' && !up && !strncmp(p, to, n))) return 1;
    }
    return 0;
}
// The end of a file, if it is there and may stay for the next query: the server says which version it is.
static Seg *end_of(File *f) {
    // A redirect may lead elsewhere next time, even to another file with the same tag.
    if (f->via) return NULL;
    if (f->known && strong_etag(f->etag)) for (Seg *s = f->segs; s; s = s->next) if (s->state == DONE && !s->tail && !s->whole && s->at + s->len == f->size) return s;
    return NULL;
}
static void finish(Seg *s, int how) {
    Session *q = s->ses;
    File *f = s->file;
    long code = net->status(s->wire);
    char *to = net->leads(s->wire);
    // What did not come through before its body has said nothing yet that could be relied on.
    if (!s->body) s->body = q->closed || how != WIRE_FINE ? NOTHING : judge(s, code);
    stop(s);
    s->quiet = how == WIRE_LATE;
    s->state = FAILED;
    if (s->body == BYTES && s->whole && s->ans.length < 0 && how == WIRE_FINE) { f->size = s->len = s->got; f->known = 1; }
    if (s->body == BYTES) {
        if (s->enough) how = WIRE_FINE;
        q->bytes += s->got;
        // Where it turns out that the server counts otherwise than it says, nobody knows whether the bytes before that were right, and some may have
        // been read already.
        if (how == WIRE_ODD) { fault(s, how); count(s); free(to); return; }
        if (s->got == s->len && (how == WIRE_FINE || !s->whole)) {
            s->state = DONE;
            if (!s->whole) s->hops = 0;
            if (q->most < EACH) q->most++;
            count(s);
            free(to);
            if (s->lent && !s->uses && !s->waiters && s->at + s->len != f->size) drop(s);
            return;
        }
        // Cut short. What came is right, so the rest is asked for; that is no failure as long as it gets somewhere.
        if (!s->whole && s->got * 16 > s->len && s->turns < 40) s->tries = s->tries > 1 ? s->tries - 1 : 1;
        if (how == WIRE_FINE) how = WIRE_SHORT;
        if (s->tries < q->set->tries) { again(s, 0.05 * s->tries); free(to); return; }
        fault(s, how);
        count(s);
        free(to);
        return;
    }
    if (code == 304 && !f->checked && f->etag && how == WIRE_FINE) {
        // If-None-Match also matches weak tags. Only the same strong tag confirms the bytes of a range.
        Seg *x = end_of(f);
        if (x && s->ans.etag && !strcmp(f->etag, s->ans.etag)) {
            x->uses += s->uses;
            f->checked = 1;
            f->seen = now();
            count(x);
            s->state = FAILED;
            s->uses = 0;
            snprintf(s->err, ERR, "moved");
            if (!s->waiters) drop(s);
            free(to);
            return;
        }
        put(&f->etag, NULL);
        again(s, 0);
        free(to);
        return;
    }
    if (s->tail && !*s->err) {
        if (f->plain && code == 206 && s->ans.total != UINT64_MAX && s->ans.ranged) {
            // Now that its length is known, its end can be named.
            uint64_t n = s->len < s->ans.total ? s->len : s->ans.total;
            if (same_file(s, s->ans.total)) {
                s->tail = 0;
                s->at = f->size - n;
                s->len = n;
                again(s, 0);
                free(to);
                return;
            }
        }
        if (code == 416 && s->ans.ranged && s->ans.total == 0) {
            same_file(s, 0);
            s->len = s->got = 0;
            s->tail = 0;
            s->state = DONE;
            count(s);
            free(to);
            return;
        }
        if (f->plain == 0 && (code == 400 && !strstr(s->page, "<Region>") || code == 416 || code == 501 || how == WIRE_NOTHING && s->tries > 1)) { f->plain = 1; again(s, 0); free(to); return; }
    }
    // The bucket is somewhere else and says where.
    char *zone = strstr(s->page, "<Region>");
    if (zone && !s->ans.region) { size_t n = strspn(zone + 8, ZONE); if (n && n < 40) s->ans.region = dup_n(zone + 8, n); }
    if (bucket_at(f->url) && s->ans.region && strcmp(s->ans.region, region_of(f, access_to(q->set, f->url))) && !f->region && (code == 301 || code == 307 || code == 400 || code == 403)) {
        put(&f->region, strdup(s->ans.region));
        again(s, 0);
        free(to);
        return;
    }
    if (code >= 300 && code < 400 && to && how == WIRE_FINE) {
        char *was = f->via ? strdup(f->via) : address(q->set, f);
        int safe = !strncmp(to, "https:", 6) || (!strncmp(to, "http:", 5) && !strncmp(was, "http:", 5));
        if (bucket_at(f->url) && !near_host(was, to)) says(s, "HTTP status %ld: the bucket is on another server", code);
        else if (!safe) says(s, "HTTP status %ld: the server leads to an address without TLS", code);
        else if (!may_lead(q, f, was, to)) says(s, "not allowed");
        else if (++s->hops > 10) says(s, "HTTP status %ld: the server leads in circles", code);
        else if (f->checked) says(s, CHANGED);
        else {
            put(&f->etag, NULL);
            put(&f->via, to);
            s->tries--;
            again(s, 0);
            free(was);
            return;
        }
        free(was);
        free(to);
        count(s);
        return;
    }
    free(to);
    // An address the server gave us does not hold for ever. The first one leads to a new one.
    if (f->via && !f->checked && code >= 400 && code != 412 && code != 416 && s->tries < q->set->tries) { put(&f->via, NULL); again(s, 0); return; }
    if (s->odd && s->tries < q->set->tries) { again(s, 0.05 * s->tries); return; }
    if (!*s->err) {
        char *c = strstr(s->page, "<Code>");
        size_t n = c ? strspn(c + 6, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789") : 0;
        if (code == 412 || code == 416 && f->known) snprintf(s->err, ERR, "%s", CHANGED);
        else if (how != WIRE_FINE && code < 300) fault(s, how);
        else if (strstr(s->page, "Request has expired")) snprintf(s->err, ERR, "HTTP status %ld (the signed address has expired)", code);
        else if (n && n < 60 && !strncmp(c + 6 + n, "</Code>", 7)) snprintf(s->err, ERR, "HTTP status %ld (%.*s)", code, (int)n, c + 6);
        else snprintf(s->err, ERR, "HTTP status %ld", code);
        // Some turn connections away when there are too many.
        int busy = code == 429 || code == 503 || strstr(s->page, "SlowDown") != NULL || q->running > 4 && !code && (how == WIRE_CONNECT || how == WIRE_RECEIVE || how == WIRE_SEND || how == WIRE_NOTHING);
        int retry = busy || code == 408 || code == 425 || code == 500 || code == 502 || code == 504 || code >= 520 && code < 530 || strstr(s->page, "<Code>RequestTimeout</Code>")
            || (code < 300 && how != WIRE_FINE && how != WIRE_SCHEME && how != WIRE_ADDRESS && how != WIRE_CERTIFICATE && how != WIRE_AUTHORITIES && how != WIRE_NO_TLS && how != WIRE_PROXY);
        double wait = 0.05 * (1 << (s->tries < 5 ? s->tries : 5)) * (1 + (rand() % 100) / 100.0);
        // Too much at once: less from now on, and no sooner than it says.
        if (busy) q->most = q->most / 2 > 4 ? q->most / 2 : 4;
        if (s->ans.retry > 0 && wait < s->ans.retry) wait = s->ans.retry;
        if (retry && s->tries < q->set->tries + (busy && q->set->tries == MAX_TRIES ? 4 : 0) && s->ans.retry <= 60) { again(s, wait); return; }
    }
    count(s);
}
// The same, and wakes who waits for it. Nobody drops a piece that has such.
static void end(Seg *s, int how) {
    int some = s->waiters;
    // The reader can end the statement after the last byte but before this completion. Keep a finished range for shed().
    if (s->ses->closed && !some && (how != WIRE_FINE || s->body != BYTES || s->whole || s->got != s->len)) { stop(s); drop(s); return; }
    finish(s, how);
    if (some) pthread_cond_broadcast(&s->came);
}

// How many transfers a session has a right to: a part of all, as large as that of every other one that has something to do.
static int share(void) {
    int n = 0;
    for (Session *q = sessions; q; q = q->next) n += !q->closed && (q->running || q->line);
    return n && most_active / n > 1 ? most_active / n : 1;
}
// Starts what may start now. Sessions take turns, and what somebody waits for goes first. A few of them can have all transfers for as long
// as slow servers like, so another one does not wait for these to end but gets its share on top. The last eighth of all that may be open is
// for those that have none. Returns how long there is nothing to do.
static long begin_some(void) {
    long wait = 60000;
    double t = now();
    int fair = 0;
    for (int some = 1; some;) {
        some = 0;
        for (Session *q = sessions; q; q = q->next) {
            if (q->closed || !q->line || q->running >= EACH * 2) continue;
            if (active >= most_active) {
                if (!fair) fair = share();
                if (active >= most_open || q->running >= (active < most_open - most_open / 8 ? fair : 1)) continue;
            }
            Seg *pick = q->line;
            for (; pick && pick->due > t; pick = pick->line) { long w = (long)((pick->due - t) * 1000) + 1; if (w < wait) wait = w; }
            if (!pick) continue;
            uint64_t cost = pick->buf ? 0 : pick->tail && q->tails ? q->tailed / q->tails * 2 + 65536 : pick->len;
            // Small pieces take longer to begin than to come, so more of them go at once.
            if (q->running >= (q->most == EACH && cost <= 1024 * 1024 ? EACH * 2 : q->most)) continue;
            // What rows that are already read wait for may take as much again.
            if (!pick->waiters && q->held && q->held + cost > q->budget * (pick->soon ? 2 : 1)) continue;
            unline(pick);
            start(pick);
            some = 1;
        }
    }
    return wait;
}
static void *work(void *arg) {
    (void)arg;
    // OpenSSL writes to connections that the server may have closed, and the signal for that would end the whole program.
    sigset_t pipes;
    sigemptyset(&pipes);
    sigaddset(&pipes, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &pipes, NULL);
    for (;;) {
        pthread_mutex_lock(&mu);
        long wait = begin_some();
        pthread_mutex_unlock(&mu);
        int how, news = 0;
        net->turn();
        pthread_mutex_lock(&mu);
        for (Seg *s; (s = net->ended(&how)); news = 1) end(s, how);
        // A server that says nothing for long is given up.
        double t = now();
        for (int i = 0; i < active; i++) {
            Seg *s = run[i];
            if (s->stop) {
                s->stop = 0;
                if (!s->uses && !s->waiters) { stop(s); drop(s); news = 1; i--; continue; }
            }
            double left = s->moved + s->patience - t;
            if (left > 0) { if (left * 1000 < wait) wait = (long)(left * 1000) + 1; continue; }
            end(s, WIRE_LATE);
            news = 1;
            i--;
        }
        if (news) pthread_cond_broadcast(&ended);
        pthread_mutex_unlock(&mu);
        if (!news) net->wait(wait);
        // Transfers of a session that ended are dropped here, since only this thread may touch them.
        pthread_mutex_lock(&mu);
        for (Session *q = sessions; q; q = q->next) if (q->closed && q->running) {
            for (int i = 0; i < SHELF; i++) for (File *f = q->files[i]; f; f = f->next) for (Seg *s = f->segs; s; s = s->next) if (s->state == RUNNING) { stop(s); s->state = FAILED; pthread_cond_broadcast(&s->came); }
            pthread_cond_broadcast(&ended);
        }
        pthread_mutex_unlock(&mu);
    }
    return NULL;
}

// ---------------------------------------------------------------- sessions

static void empty(Session *q, uint64_t keep);
static void setup_free(Setup *s) {
    if (!s) return;
    for (Access *a = s->access, *n; a; a = n) { n = a->next; free(a->scope); free(a->endpoint); free(a->region); free(a->key); free(a->secret); free(a->token); free(a); }
    free(s->ca); free(s->proxy); free(s->proxy_user);
    free(s);
}
// A forked child has only the thread that forked, so the others may be in the middle of nothing then. Who has one of the two locks may wait for the other: whoever
// cannot get both gives back the one he has.
static void before_fork(void) {
    for (;;) {
        pthread_mutex_lock(&mu);
        pthread_mutex_t *busy = net ? net->busy : NULL;
        if (!busy || !pthread_mutex_trylock(busy)) return;
        pthread_mutex_unlock(&mu);
        pthread_mutex_lock(busy);
        if (!pthread_mutex_trylock(&mu)) return;
        pthread_mutex_unlock(busy);
    }
}
static void after_fork(void) { if (net && net->busy) pthread_mutex_unlock(net->busy); pthread_mutex_unlock(&mu); }
// In the child nobody waits, and nothing is on its way. Who needs one of those pieces finds that it is not there, and asks for it.
static void in_child(void) {
    const pthread_cond_t none = PTHREAD_COND_INITIALIZER;
    ended = none;
    active = 0;
    for (Session *q = sessions; q; q = q->next) {
        q->running = 0;
        for (int i = 0; q->any && i < SHELF; i++) for (File *f = q->files[i]; f; f = f->next) for (Seg *s = f->segs, *n; s; s = n) {
            n = s->next;
            s->came = none;
            s->waiters = 0;
            if (s->state < DONE) drop(s); else count(s);
        }
    }
    if (net && net->forked) net->forked();
    after_fork();
}
// Not when the library is loaded: what is registered last comes first, and who has this lock may ask for memory, for which `heap.c` has locks of its own.
static void heed_forks(void) { pthread_atfork(before_fork, after_fork, in_child); }
static char *field(const char **p, char end) {
    size_t n = 0;
    while ((*p)[n] && (*p)[n] != end && (*p)[n] != '\n') n++;
    char *r = dup_n(*p, n);
    // Nothing of it may end a line of a request.
    for (char *c = r; *c; c++) if ((unsigned char)*c < ' ') *c = ' ';
    *p += n + ((*p)[n] == end);
    return r;
}
static int number(const char **p) { char *s = field(p, '\t'); int n = atoi(s); free(s); return n; }
static const char *env(const char *a, const char *b) { const char *v = getenv(a); if (!v && b) v = getenv(b); return v ? v : ""; }
// How distant files are reached. The first line: how often to try, how many seconds to wait, whether to keep the ends of files for the next
// query (1) and without asking whether they are as they were (2), a file with certificates, a proxy and its user, and the gap. Then a line for each
// access: scope, endpoint, region, key, secret, token, whether buckets are hosts (1) or paths (-1), whether to do without TLS.
void monodons_web_setup(uint64_t ses, const uint8_t *cfg, size_t n) {
    Session *q = (Session *)(uintptr_t)ses;
    if (q->cfg && strlen(q->cfg) == n && !memcmp(q->cfg, cfg, n)) return;
    char *text = dup_n(cfg, n);
    const char *p = text;
    Setup *s = calloc(1, sizeof *s);
    s->tries = number(&p) + 1;
    if (s->tries <= 0) s->tries = MAX_TRIES;
    s->patience = number(&p);
    s->keep = number(&p);
    s->ca = field(&p, '\t');
    s->proxy = field(&p, '\t');
    s->proxy_user = field(&p, '\t');
    char *gap = field(&p, '\t');
    s->gap = *gap ? strtoull(gap, NULL, 10) : GAP;
    free(gap);
    while (*p == '\n') {
        p++;
        if (!*p) break;
        Access *a = calloc(1, sizeof *a);
        char **to[] = {&a->scope, &a->endpoint, &a->region, &a->key, &a->secret, &a->token};
        for (int i = 0; i < 6; i++) *to[i] = field(&p, '\t');
        a->host = number(&p);
        a->plain = number(&p);
        // Like DuckDB, what is not said comes from the environment, but never half of a key.
        if (!*a->scope && !*a->key && !*a->secret) { put(&a->key, strdup(env("AWS_ACCESS_KEY_ID", NULL))); put(&a->secret, strdup(env("AWS_SECRET_ACCESS_KEY", NULL))); put(&a->token, strdup(env("AWS_SESSION_TOKEN", NULL))); }
        if (!*a->region) put(&a->region, strdup(env("AWS_REGION", "AWS_DEFAULT_REGION")));
        if (!*a->region) put(&a->region, strdup("us-east-1"));
        a->next = s->access;
        s->access = a;
    }
    pthread_mutex_lock(&mu);
    if (q->set) { int most = q->most; empty(q, 0); q->most = most; }
    Setup *old = q->set;
    char *was = q->cfg;
    q->set = s;
    q->cfg = text;
    pthread_mutex_unlock(&mu);
    setup_free(old);
    free(was);
}
// Which files may be read at all. What was read while more were allowed is forgotten, and so is where servers led.
void monodons_web_only(uint64_t ses, const uint8_t *files, size_t n) {
    Session *q = (Session *)(uintptr_t)ses;
    if (q->some == n && (!n || !memcmp(q->only, files, n))) return;
    char *old = q->only, *now = dup_n(files, n);
    pthread_mutex_lock(&mu);
    int most = q->most;
    empty(q, 0);
    q->most = most;
    q->only = now;
    q->some = n;
    pthread_mutex_unlock(&mu);
    free(old);
}
uint64_t monodons_web_open(const uint8_t *cfg, size_t n) {
    Session *q = calloc(1, sizeof *q);
    q->most = EACH;
    q->budget = 64u << 20;
    q->largest = 1u << 30;
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, heed_forks);
    monodons_web_setup((uint64_t)(uintptr_t)q, cfg, n);
    pthread_mutex_lock(&mu);
    q->next = sessions;
    sessions = q;
    pthread_mutex_unlock(&mu);
    return (uint64_t)(uintptr_t)q;
}
// A statement of this database starts to read: how much may be fetched before it is needed, and how large a file may be that a server
// only hands out whole. From here on nobody else takes its files away, see `monodons_web_rest`.
void monodons_web_room(uint64_t ses, uint64_t db, uint64_t ahead, uint64_t whole) {
    Session *q = (Session *)(uintptr_t)ses;
    // Other sessions count this one too, even before its first request.
    pthread_mutex_lock(&mu);
    q->db = db;
    q->rested = 0;
    q->budget = ahead;
    q->largest = whole;
    pthread_mutex_unlock(&mu);
}
void **monodons_web_files(uint64_t ses) { return &((Session *)(uintptr_t)ses)->here; }

static void file_free(File *f) {
    while (f->segs) drop(f->segs);
    free(f->url); free(f->via); free(f->region); free(f->etag); free(f->when);
    free(f);
}
// Forgets the files of a session, except for the ends of those that say which version they are, if `keep` allows for so many bytes.
// What the last query did not look at stays as well, since between two queries on a file others come that read none or another one, but
// only where there is room beside those it did. Called with the lock held and no transfers running.
static void shed(Session *q, uint64_t keep) {
    int any = 0;
    uint64_t spare = keep;
    for (int i = 0; q->any && i < SHELF; i++) for (File *f = q->files[i]; f; f = f->next) {
        Seg *s = f->checked ? end_of(f) : NULL;
        if (s) spare -= s->len < spare ? s->len : spare;
    }
    for (int i = 0; q->any && i < SHELF; i++) for (File **p = &q->files[i]; *p;) {
        File *f = *p;
        Seg *end = q->set && q->set->keep ? end_of(f) : NULL;
        uint64_t *room = f->checked ? &keep : &spare;
        if (end && end->len > *room) end = NULL;
        if (end) *room -= end->len;
        for (Seg *s = f->segs, *n; s; s = n) {
            n = s->next;
            s->uses = s->fresh = s->waiters = 0;
            if (s == end) count(s); else drop(s);
        }
        if (!f->segs) { *p = f->next; file_free(f); continue; }
        any = 1;
        f->checked = q->set->keep == 2;
        p = &f->next;
    }
    __atomic_store_n(&q->any, any, __ATOMIC_RELEASE);
}
// Ends what a session is reading, and forgets its files as above.
static void empty(Session *q, uint64_t keep) {
    q->closed = 1;
    if (q->running && owner == getpid()) {
        net->wake();
        while (q->running) pthread_cond_wait(&ended, &mu);
    }
    shed(q, keep);
    q->line = q->last = NULL;
    q->length = 0;
    q->closed = 0;
    q->most = EACH;
}
// Starts a new query: files may have changed since the last one. Whoever has the statement may do that ahead of its start, with
// `early`, so that being told to stop before the start counts. Says whether there was anything left to do.
uint32_t monodons_web_begin(uint64_t ses, uint32_t early) {
    Session *q = (Session *)(uintptr_t)ses;
    int done = q->early && !early;
    q->early = (int)early;
    if (done) return 0;
    __atomic_store_n(&q->stopped, 0, __ATOMIC_RELAXED);
    if (!__atomic_load_n(&q->any, __ATOMIC_ACQUIRE)) {
        q->most = EACH;
        return 1;
    }
    pthread_mutex_lock(&mu);
    empty(q, q->budget / 2);
    pthread_mutex_unlock(&mu);
    return 1;
}
void monodons_web_close(uint64_t ses) {
    Session *q = (Session *)(uintptr_t)ses;
    monodons_file_forget(ses);
    pthread_mutex_lock(&mu);
    if (q->set) q->set->keep = 0;
    empty(q, 0);
    for (Session **p = &sessions; *p; p = &(*p)->next) if (*p == q) { *p = q->next; break; }
    pthread_mutex_unlock(&mu);
    setup_free(q->set);
    free(q->cfg);
    free(q->only);
    free(q);
}

// Called with the lock held, before the first request of a process. Returns what is missing, or NULL.
static const char *boot(void) {
    if (owner != getpid()) {                         // first use, or a forked child that has no worker thread
        const Net *n = &monodons_own_net;
#ifdef __APPLE__
        // Tests ask for the other one here as well.
        if (!getenv("MONODONS_OWN_NET")) n = &monodons_apple_net;
#endif
        const char *no = net ? NULL : n->load();
        if (no) return no;
        if (!net) net = n;
        owner = getpid();
        struct rlimit r;
        if (getrlimit(RLIMIT_NOFILE, &r)) r.rlim_cur = MOST_OPEN * 3 + 32;
        if (net->files && r.rlim_cur > (rlim_t)net->files) r.rlim_cur = (rlim_t)net->files;    // see `fault`
        if (r.rlim_cur < MOST_OPEN * 3 + 32) most_open = r.rlim_cur > 56 ? (int)(r.rlim_cur - 32) / 3 : 8;
        if (most_active > most_open - most_open / 8) most_active = most_open - most_open / 8;
        net->boot(&taker, most_active < 128 ? most_active : 128, most_open);
        pthread_t th;
        pthread_create(&th, NULL, work, NULL);
        pthread_detach(th);
    }
    return NULL;
}

static File *file_of(Session *q, const uint8_t *url, size_t n) {
    uint64_t h = 14695981039346656037u;
    for (size_t i = 0; i < n; i++) h = (h ^ url[i]) * 1099511628211u;
    File **shelf = &q->files[(h ^ h >> 32) % SHELF];
    for (File *f = *shelf; f; f = f->next) if (strlen(f->url) == n && !memcmp(f->url, url, n)) return f;
    File *f = calloc(1, sizeof *f);
    f->url = dup_n(url, n);
    f->next = *shelf;
    __atomic_store_n(&q->any, 1, __ATOMIC_RELEASE);
    return *shelf = f;
}
static Seg *add(Session *q, File *f, uint64_t at, uint64_t len, int uses, int tail, int soon) {
    Seg *s = calloc(1, sizeof *s);
    s->ses = q; s->file = f; s->at = at; s->len = len; s->uses = uses; s->tail = tail; s->soon = soon;
    s->came = (pthread_cond_t)PTHREAD_COND_INITIALIZER;
    s->wants = UINT64_MAX;
    s->ans.length = -1;
    s->ahead = 1;
    if (tail) { s->at = UINT64_MAX; }                // after all whose place is known
    insert(s);
    const char *no = boot();
    if (!no) {
        enqueue(s);
        net->wake();
    } else {
        s->state = FAILED;
        snprintf(s->err, ERR, "%s", no);
    }
    return s;
}
static Seg *tail_of(File *f) { for (Seg *s = f->segs; s; s = s->next) if (s->tail) return s; return NULL; }
static Seg *piece_at(File *f, uint64_t at) { for (Seg *s = f->segs; s && s->at <= at; s = s->next) if (!s->tail && at < s->at + s->len) return s; return NULL; }
// Asks for all of `at..to` that is not there or on its way, in pieces that are not too large.
static void fetch(Session *q, File *f, uint64_t at, uint64_t to, int soon) {
    while (at < to) {
        Seg *s = f->segs;
        while (s && (s->tail || s->at + s->len <= at)) s = s->next;
        if (s && s->at <= at) { at = s->at + s->len; continue; }
        uint64_t end = s && !s->tail && s->at < to ? s->at : to, n = end - at, k = (n + PIECE - 1) / PIECE;
        for (uint64_t i = 0; i < k; i++) add(q, f, at + n * i / k, n * (i + 1) / k - n * i / k, 0, 0, soon);
        at = end;
    }
}
static void lease(File *f, uint64_t at, uint64_t to, int by) {
    for (Seg *s = f->segs, *n; s && s->at < to; s = n) {
        n = s->next;
        if (s->tail || s->at + s->len <= at) continue;
        s->uses += by;
        if (by > 0) s->lent = 1;
        if (s->uses < 0) s->uses = 0;
        if (s->uses == 0 && !s->waiters && s->at + s->len != f->size) {
            if (s->state != RUNNING) { drop(s); continue; }
            // Ending a transfer costs a connection, so one that is nearly done may finish.
            if (s->len - __atomic_load_n(&s->got, __ATOMIC_RELAXED) > 1024 * 1024) { s->stop = 1; net->wake(); }
        }
        count(s);
    }
}
// The bytes of a file until `at + len`, of which `at` have come. Returns 0, or how much of `err` says why not.
static int await(Seg *s, uint64_t upto, uint8_t *err, size_t cap) {
    Session *q = s->ses;
    s->waiters++;
    count(s);
    if (s->state == QUEUED) {
        unline(s);
        enqueue(s);
        net->wake();
    }
    int there;
    for (;;) {
        // In this order, see `on_body`.
        if (upto < s->wants) __atomic_store_n(&s->wants, upto, __ATOMIC_SEQ_CST);
        there = s->state == DONE || !s->tail && !s->whole && s->state < FAILED && __atomic_load_n(&s->got, __ATOMIC_SEQ_CST) >= upto;
        if (there || s->state == FAILED || q->stopped) break;
        pthread_cond_wait(&s->came, &mu);
    }
    s->waiters--;
    count(s);
    if (there) return 0;
    if (s->state != FAILED) { memcpy(err, "interrupted", 11); return 11; }
    size_t n = strlen(s->err);
    if (n > cap) n = cap;
    memcpy(err, s->err, n);
    return n ? (int)n : 1;
}

// Tells the query of a session to stop, from any thread.
void monodons_web_stop(uint64_t ses) {
    Session *q = (Session *)(uintptr_t)ses;
    pthread_mutex_lock(&mu);
    __atomic_store_n(&q->stopped, 1, __ATOMIC_RELAXED);
    for (int i = 0; i < SHELF; i++) for (File *f = q->files[i]; f; f = f->next) for (Seg *s = f->segs; s; s = s->next) if (s->waiters) pthread_cond_broadcast(&s->came);
    pthread_mutex_unlock(&mu);
}
void monodons_web_tie(uint64_t ses, uint64_t flag) { ((Session *)(uintptr_t)ses)->flag = flag; }
uint64_t monodons_web_tied(uint64_t ses) { return ((Session *)(uintptr_t)ses)->flag; }
int *monodons_web_stop_at(uint64_t ses) { return &((Session *)(uintptr_t)ses)->stopped; }
int32_t monodons_web_stopped(uint64_t ses) { return __atomic_load_n(&((Session *)(uintptr_t)ses)->stopped, __ATOMIC_RELAXED); }

static int by_at(const void *a, const void *b) { const uint64_t *x = a, *y = b; return x[0] < y[0] ? -1 : x[0] > y[0]; }
// Starts reading `n` spans, each a position and a length, that will all be read; before all others, if that is `soon`. Each is to be
// skipped once when it is not needed any more.
void monodons_web_ask(uint64_t ses, const uint8_t *url, size_t un, const uint64_t *spans, size_t n, uint32_t soon) {
    Session *q = (Session *)(uintptr_t)ses;
    n /= 2;
    uint64_t *v = malloc(n * 16 + 1);
    memcpy(v, spans, n * 16);
    qsort(v, n, 16, by_at);
    pthread_mutex_lock(&mu);
    File *f = file_of(q, url, un);
    uint64_t gap = q->set->gap;
    for (size_t i = 0, j; i < n; i = j) {
        uint64_t to = v[i * 2] + v[i * 2 + 1];
        for (j = i + 1; j < n && (v[j * 2] <= to || v[j * 2] - to <= gap); j++) if (v[j * 2] + v[j * 2 + 1] > to) to = v[j * 2] + v[j * 2 + 1];
        fetch(q, f, v[i * 2], to, (int)soon);
    }
    for (size_t i = 0; i < n; i++) if (v[i * 2 + 1]) lease(f, v[i * 2], v[i * 2] + v[i * 2 + 1], 1);
    pthread_mutex_unlock(&mu);
    free(v);
}
// Says of spans that were asked for that they are not needed any more.
void monodons_web_skip(uint64_t ses, const uint8_t *url, size_t un, const uint64_t *spans, size_t n) {
    Session *q = (Session *)(uintptr_t)ses;
    pthread_mutex_lock(&mu);
    File *f = file_of(q, url, un);
    uint64_t was = q->held;
    for (size_t i = 0; i + 1 < n; i += 2) if (spans[i + 1]) lease(f, spans[i], spans[i] + spans[i + 1], -1);
    if (q->line && q->held < was) net->wake();
    pthread_mutex_unlock(&mu);
}
// Whether spans that were asked for have come, or failed.
int32_t monodons_web_ready(uint64_t ses, const uint8_t *url, size_t un, const uint64_t *spans, size_t n) {
    Session *q = (Session *)(uintptr_t)ses;
    pthread_mutex_lock(&mu);
    File *f = file_of(q, url, un);
    int yes = 1;
    for (size_t i = 0; yes && i + 1 < n; i += 2) for (Seg *s = f->segs; s && s->at < spans[i] + spans[i + 1]; s = s->next) if (!s->tail && s->at + s->len > spans[i] && s->state < DONE) { yes = 0; break; }
    pthread_mutex_unlock(&mu);
    return yes;
}
// Lets go of all that was asked for, when a statement is over.
void monodons_web_rest(uint64_t ses) {
    Session *q = (Session *)(uintptr_t)ses;
    if (!__atomic_load_n(&q->any, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&mu);
    if (owner != getpid()) { pthread_mutex_unlock(&mu); return; }
    // All connections of a database share what may be kept for later. Those that asked for nothing for longest go without first.
    static uint64_t rests;
    uint64_t most = q->budget / 2, all = 0;
    // Another statement in the same script starts without web_begin. End transfers and reset checked here too.
    empty(q, most);
    q->rested = ++rests;
    for (Session *p = sessions; p; p = p->next) if (p->db == q->db && p->rested) all += p->idle;
    while (all > most) {
        Session *old = q;
        for (Session *p = sessions; p; p = p->next) if (p->db == q->db && p->rested && p->idle && p->rested < old->rested) old = p;
        if (old == q) break;
        all -= old->idle;
        shed(old, 0);
    }
    pthread_mutex_unlock(&mu);
}
// For what reads only the heads of files and no rows, such as CREATE VIEW: a file whose end is there counts as looked at if that was
// less than `ms` ago; with 0 none does. Says whether there was one.
uint32_t monodons_web_trust(uint64_t ses, uint32_t ms) {
    Session *q = (Session *)(uintptr_t)ses;
    uint32_t any = 0;
    if (!__atomic_load_n(&q->any, __ATOMIC_ACQUIRE)) return 0;
    pthread_mutex_lock(&mu);
    double since = now() - ms / 1e3;
    if (q->set->keep == 1) {
        // Retry with only complete ends: a 304 says nothing about a range that failed or is still on its way.
        if (!ms) empty(q, q->budget / 2);
        else for (int i = 0; i < SHELF; i++) for (File *f = q->files[i]; f; f = f->next)
            if (!f->checked && f->seen > since && end_of(f)) any = 1, f->checked = 1;
    }
    pthread_mutex_unlock(&mu);
    return any;
}
// Starts reading the last `len` bytes.
void monodons_web_ask_tail(uint64_t ses, const uint8_t *url, size_t n, uint64_t len) {
    Session *q = (Session *)(uintptr_t)ses;
    pthread_mutex_lock(&mu);
    File *f = file_of(q, url, n);
    if (!f->checked && !tail_of(f)) add(q, f, 0, len, 0, 1, 0)->fresh = 1;
    pthread_mutex_unlock(&mu);
}
// Lets go of the ends of files that were read, first of those that are not a whole file and have to be asked again anyway.
static void tidy(Session *q, File *but) {
    if (q->idle <= q->budget) return;
    for (int all = 0; all < 2; all++) for (int i = 0; i < SHELF; i++) for (File *f = q->files[i]; f; f = f->next) if (f != but) for (Seg *s = f->segs, *n; s; s = n) {
        n = s->next;
        if (!s->ahead && s->state == DONE && !s->waiters && (all || s->len < f->size)) { drop(s); if (q->idle <= q->budget / 4 * 3) return; }
    }
}
// Waits for a file's length, and says how many of its last bytes are there with it. Returns 0, or how many bytes of `err` say what went wrong.
int32_t monodons_web_size(uint64_t ses, const uint8_t *url, size_t n, uint64_t len, uint64_t *size, size_t one, uint8_t *err, size_t cap) {
    (void)one;
    Session *q = (Session *)(uintptr_t)ses;
    monodons_web_ask_tail(ses, url, n, len);
    pthread_mutex_lock(&mu);
    File *f = file_of(q, url, n);
    int r = 0;
    tidy(q, f);
    if (!f->checked || !f->known) {
        Seg *s = tail_of(f);
        for (Seg *x = f->segs; !s && x; x = x->next) if (x->whole) s = x;
        if (s) r = await(s, 0, err, cap);
        else if (!f->checked) r = snprintf((char *)err, cap, "%s", f->segs && *f->segs->err ? f->segs->err : "it could not be read");
        // An earlier query's copy took its place.
        if (r == 5 && f->checked && !memcmp(err, "moved", 5)) r = 0;
        if (s && s->state == FAILED && !s->waiters && f->checked && r == 0) drop(s);
    } else for (Seg *s = f->segs; s && !r; s = s->next) if (s->whole) r = await(s, 0, err, cap);
    if (!r && !f->known) r = snprintf((char *)err, cap, "the server does not say how long the file is");
    size[0] = f->size;
    size[1] = 0;
    for (Seg *s = f->segs; s; s = s->next) {
        if (s->fresh) { s->fresh = 0; count(s); }
        if (s->state == DONE && !s->tail && s->at + s->len == f->size) size[1] = s->len;
    }
    pthread_mutex_unlock(&mu);
    return r;
}
// Copies bytes out, waiting for them if needed.
int32_t monodons_web_read(uint64_t ses, const uint8_t *url, size_t n, uint64_t at, uint8_t *into, size_t len, uint8_t *err, size_t cap) {
    Session *q = (Session *)(uintptr_t)ses;
    int r = 0;
    if (!len) return 0;
    pthread_mutex_lock(&mu);
    File *f = file_of(q, url, n);
    fetch(q, f, at, at + len, 0);
    while (len && !r) {
        Seg *s = piece_at(f, at);
        if (!s) { fetch(q, f, at, at + len, 0); continue; }
        uint64_t off = at - s->at, k = s->len - off < len ? s->len - off : len;
        if (!(r = await(s, off + k, err, cap))) {
            s->waiters++;        // keeps the bytes while the lock is released
            pthread_mutex_unlock(&mu);
            memcpy(into, s->buf + off, (size_t)k);
            pthread_mutex_lock(&mu);
            s->waiters--;
            into += k;
            at += k;
            len -= (size_t)k;
            // What nobody asked for ahead was only for this. A file's end stays, since small files are nothing else.
            if (s->uses <= 0 && !s->waiters && s->state == DONE && at >= s->at + s->len && s->at + s->len != f->size) drop(s); else count(s);
        }
    }
    pthread_mutex_unlock(&mu);
    return r;
}
// Reads all of what a server says to an address, such as a list of a bucket's files; without `into` it only asks for that. Returns its
// length, or below zero how many bytes of `err` say what went wrong.
int64_t monodons_web_page(uint64_t ses, const uint8_t *url, size_t n, uint8_t *into, size_t len, uint8_t *err, size_t cap) {
    Session *q = (Session *)(uintptr_t)ses;
    pthread_mutex_lock(&mu);
    File *f = file_of(q, url, n);
    if (!f->segs) add(q, f, 0, 65536, 1, 0, 0)->whole = 1;
    int64_t r = 0;
    if (cap) {
        Seg *s = f->segs;
        r = await(s, 0, err, cap);
        if (r) r = -r;
        else {
            r = (int64_t)s->len;
            if (s->len <= len) memcpy(into, s->buf, s->len);
        }
    }
    pthread_mutex_unlock(&mu);
    return r;
}
void monodons_web_stats(uint64_t ses, uint64_t *out, size_t n) {
    Session *q = (Session *)(uintptr_t)ses;
    pthread_mutex_lock(&mu);
    if (n > 0) out[0] = q->requests;
    if (n > 1) out[1] = q->bytes;
    pthread_mutex_unlock(&mu);
}
#endif
