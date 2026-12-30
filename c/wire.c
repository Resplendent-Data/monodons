#ifndef __wasm__
// HTTP/1.1 over sockets, as far as reading files needs it: see `wire.h`. TLS is OpenSSL's, which is loaded when the first https address is asked
// for. Nothing here waits, but for `own_wait`; names are looked up by threads of their own, since nothing else can do that without waiting.
#define _GNU_SOURCE
#include "wire.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define HEAD_MOST (256u * 1024)          // the longest head of an answer
#define TURN_MOST (1024u * 1024)         // what one connection may take before the others get their turn
#define NAME_KEPT 60                     // seconds until a name is looked up again,
#define NONE_KEPT 0.05                   // and one that nobody knew
#define LINE_KEPT 100                    // seconds until a connection that is not used is given up; most servers do so sooner
#define TRUST_KEPT 300                   // seconds until certificates are read again, since the file may have got new ones
#define HEDGE 0.2                        // seconds until the next address of a host is tried beside the last
enum { NUMBERS = 8, RACE = 4 };

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static char *copy(const char *s, size_t n) { char *r = malloc(n + 1); memcpy(r, s, n); r[n] = 0; return r; }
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

// ---------------------------------------------------------------- OpenSSL

// Its functions as version 3 has them. Its headers are not needed to build this, nor is it there on every machine.
#define TLS_CALLS(X) \
    X(const void *, TLS_client_method, (void)) X(int, OPENSSL_init_ssl, (uint64_t, const void *)) \
    X(void *, SSL_CTX_new, (const void *)) X(void, SSL_CTX_free, (void *)) X(long, SSL_CTX_ctrl, (void *, int, long, void *)) \
    X(uint64_t, SSL_CTX_set_options, (void *, uint64_t)) X(void, SSL_CTX_set_verify, (void *, int, void *)) \
    X(int, SSL_CTX_set_default_verify_paths, (void *)) X(int, SSL_CTX_load_verify_locations, (void *, const char *, const char *)) \
    X(int, SSL_CTX_set_alpn_protos, (void *, const unsigned char *, unsigned)) X(void, SSL_CTX_set_default_read_buffer_len, (void *, size_t)) \
    X(void *, SSL_CTX_get0_param, (void *)) X(void *, SSL_new, (void *)) X(void, SSL_free, (void *)) X(int, SSL_set_fd, (void *, int)) \
    X(long, SSL_ctrl, (void *, int, long, void *)) X(int, SSL_set1_host, (void *, const char *)) X(void, SSL_set_hostflags, (void *, unsigned)) \
    X(void *, SSL_get0_param, (void *)) X(int, SSL_connect, (void *)) X(int, SSL_read, (void *, void *, int)) X(int, SSL_peek, (void *, void *, int)) \
    X(int, SSL_write, (void *, const void *, int)) X(int, SSL_shutdown, (void *)) X(int, SSL_get_error, (const void *, int)) \
    X(long, SSL_get_verify_result, (const void *)) X(int, X509_VERIFY_PARAM_set1_ip_asc, (void *, const char *)) \
    X(int, X509_VERIFY_PARAM_set_flags, (void *, unsigned long)) X(const char *, X509_verify_cert_error_string, (long)) \
    X(const char *, X509_get_default_cert_file, (void)) X(const char *, X509_get_default_cert_dir, (void)) \
    X(void, ERR_clear_error, (void)) X(unsigned long, ERR_peek_last_error, (void)) X(const char *, ERR_reason_error_string, (unsigned long))
#define X(r, f, a) static r (*f) a;
TLS_CALLS(X)
#undef X
enum { AGAIN_READ = 2, AGAIN_WRITE = 3, CLOSED = 6 };      // what SSL_get_error says
// OpenSSL takes itself apart when the process ends, which is no moment for this thread to be in it. So all that calls it holds `busy`, and does
// not call it any more once `leaving` is set, which happens before that: what was registered last is called first.
static pthread_mutex_t busy = PTHREAD_MUTEX_INITIALIZER;
static int leaving;
static pid_t owner;
static void leave(void) {
    if (owner != getpid()) return;       // a forked child without a thread, where nobody will ever give the lock back
    pthread_mutex_lock(&busy);
    leaving = 1;
    pthread_mutex_unlock(&busy);
}
static int tls_there;                    // -1 when it is not
static int tls_load(void) {
    if (tls_there) return tls_there > 0;
#ifdef __APPLE__
    static const char *const at[] = {"/opt/homebrew/opt/openssl@3/lib/libssl.3.dylib", "/usr/local/opt/openssl@3/lib/libssl.3.dylib"};
#else
    static const char *const at[] = {"libssl.so.3"};
#endif
    void *lib = NULL;
    for (size_t i = 0; !lib && i < sizeof at / sizeof *at; i++) lib = dlopen(at[i], RTLD_NOW | RTLD_LOCAL);
    tls_there = -1;
    if (!lib) return 0;
#define X(r, f, a) if (!(*(void **)&f = dlsym(lib, #f))) return 0;
    TLS_CALLS(X)
#undef X
    // The process may end while OpenSSL gets ready, so ours is there before. That of OpenSSL would then come first, hence without it (OPENSSL_INIT_NO_ATEXIT);
    // it is there all the same where the program had OpenSSL before us, and then ours has to come once more.
    atexit(leave);
    if (!OPENSSL_init_ssl(0x80000, NULL)) return 0;
    atexit(leave);
    tls_there = 1;
    return 1;
}
// Whom to trust, by the file that says so.
typedef struct Trust { struct Trust *next; char *ca; void *ctx; double made; } Trust;
static Trust *trusts;
static void why(char *said, const char *what) {
    const char *r = ERR_reason_error_string(ERR_peek_last_error());
    snprintf(said, WIRE_SAID, "%s%s", what, r ? r : "no reason was given");
}
static void *trust(const char *ca, int *how, char *said) {
    Trust **p = &trusts, *t;
    while (*p && strcmp((*p)->ca, ca)) p = &(*p)->next;
    if ((t = *p)) {
        if (now() - t->made < TRUST_KEPT) return t->ctx;
        *p = t->next;
        SSL_CTX_free(t->ctx);            // connections that use it still hold it
        free(t->ca);
        free(t);
    }
    ERR_clear_error();
    void *ctx = SSL_CTX_new(TLS_client_method());
    *how = WIRE_TLS;
    if (!ctx) { why(said, ""); return NULL; }
    SSL_CTX_ctrl(ctx, 123, 0x0303, NULL);                  // SSL_CTX_set_min_proto_version: TLS 1.2
    SSL_CTX_ctrl(ctx, 33, 1 | 2, NULL);                    // SSL_CTX_set_mode: a write may take a part, and go on from another place
    SSL_CTX_ctrl(ctx, 41, 1, NULL);                        // SSL_CTX_set_read_ahead: many records at a time,
    SSL_CTX_set_default_read_buffer_len(ctx, 128 * 1024);  // so many bytes of them
    SSL_CTX_set_options(ctx, (uint64_t)1 << 30);           // SSL_OP_NO_RENEGOTIATION
    SSL_CTX_set_verify(ctx, 1, NULL);                      // SSL_VERIFY_PEER
    SSL_CTX_set_alpn_protos(ctx, (const unsigned char *)"\x08http/1.1", 9);
    // Who names a certificate as good means that one, whoever signed it.
    X509_VERIFY_PARAM_set_flags(SSL_CTX_get0_param(ctx), 0x80000);
    if (*ca) {
        if (!SSL_CTX_load_verify_locations(ctx, ca, NULL)) { *how = WIRE_AUTHORITIES; why(said, ""); SSL_CTX_free(ctx); return NULL; }
    } else {
        SSL_CTX_set_default_verify_paths(ctx);
        // An OpenSSL that did not come with the system looks where it was built.
        static const char *const others[] = {"/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/ca-bundle.pem", "/etc/ssl/cert.pem"};
        if (!getenv("SSL_CERT_FILE") && !getenv("SSL_CERT_DIR") && access(X509_get_default_cert_file(), R_OK) && access(X509_get_default_cert_dir(), R_OK))
            for (size_t i = 0; i < sizeof others / sizeof *others; i++) if (!access(others[i], R_OK)) { SSL_CTX_load_verify_locations(ctx, others[i], NULL); break; }
    }
    t = calloc(1, sizeof *t);
    t->ca = strdup(ca);
    t->ctx = ctx;
    t->made = now();
    t->next = trusts;
    trusts = t;
    return ctx;
}

// ---------------------------------------------------------------- addresses

typedef struct Place { char *host, *user; const char *port_at, *path; size_t port_n; int port, tls, number; } Place;
static void place_free(Place *p) { free(p->host); free(p->user); memset(p, 0, sizeof *p); }
static int digit(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }
// What was percent-encoded, or NULL if that says what no name can hold.
static char *decoded(const char *s, size_t n) {
    char *r = malloc(n + 1), *o = r;
    for (size_t i = 0; i < n; i++) {
        int a, b;
        if (s[i] == '%' && i + 2 < n && (a = digit(s[i + 1])) >= 0 && (b = digit(s[i + 2])) >= 0) { *o++ = (char)(a * 16 + b); i += 2; } else *o++ = s[i];
        if (!o[-1]) { free(r); return NULL; }
    }
    *o = 0;
    return r;
}
static int is_number(const char *host) { unsigned char b[16]; return inet_pton(AF_INET, host, b) == 1 || inet_pton(AF_INET6, host, b) == 1; }
// Takes an address apart. `path` stays a part of it, with its query and all that comes after.
static int place(const char *url, Place *p) {
    memset(p, 0, sizeof *p);
    if (!strncasecmp(url, "https://", 8)) { p->tls = 1; p->port = 443; url += 8; }
    else if (!strncasecmp(url, "http://", 7)) { p->port = 80; url += 7; }
    else return strstr(url, "://") ? WIRE_SCHEME : strchr(url, ':') ? WIRE_SCHEME : WIRE_ADDRESS;
    size_t n = strcspn(url, "/?#"), user = 0;
    p->path = url + n;
    for (const char *c = url; *c; c++) if ((unsigned char)*c <= ' ' || *c == 127) return WIRE_ADDRESS;     // it would end the line of the request
    for (size_t i = 0; i < n; i++) if (url[i] == '@') user = i + 1;
    if (user > 1) {
        if (!(p->user = decoded(url, user - 1))) return WIRE_ADDRESS;
        // Who has no password has an empty one.
        if (!memchr(url, ':', user - 1)) { char *u = print("%s:", p->user); free(p->user); p->user = u; }
    }
    url += user;
    n -= user;
    size_t k;
    if (*url == '[') {
        const char *e = memchr(url, ']', n);
        if (!e) return WIRE_ADDRESS;
        p->host = copy(url + 1, (size_t)(e - url) - 1);
        k = (size_t)(e - url) + 1;
        if (!is_number(p->host) || k < n && url[k] != ':') return WIRE_ADDRESS;
    } else {
        k = 0;
        while (k < n && url[k] != ':') k++;
        if (!(p->host = decoded(url, k))) return WIRE_ADDRESS;
        for (const char *c = p->host; *c; c++) if ((unsigned char)*c <= ' ' || *c == 127 || strchr("/\\?#@[]<>^`{|}\":%", *c)) return WIRE_ADDRESS;
    }
    if (!*p->host || strlen(p->host) > 253) return WIRE_ADDRESS;
    p->number = is_number(p->host);
    if (k + 1 < n) {
        long port = 0;
        for (size_t i = k + 1; i < n; i++) { if (!isdigit((unsigned char)url[i]) || (port = port * 10 + url[i] - '0') > 65535) return WIRE_ADDRESS; }
        if (!port) return WIRE_ADDRESS;
        p->port = (int)port;
    }
    return WIRE_FINE;
}
// Host and port as a server is to be told them: the port only where it is not the usual one.
static char *authority(const Place *p, int always) {
    const char *a = strchr(p->host, ':') ? "[" : "", *b = *a ? "]" : "";
    return always || p->port != (p->tls ? 443 : 80) ? print("%s%s%s:%d", a, p->host, b, p->port) : print("%s%s%s", a, p->host, b);
}
// Takes the . and .. out of a path, up to its query, in place (RFC 3986, section 5.2.4).
static void straighten(char *path) {
    size_t n = strcspn(path, "?#"), o = 0;
    char *r = malloc(n + 1);
    for (size_t i = 0; i < n;) {         // each turn takes one "/segment"
        size_t k = i + 1;
        while (k < n && path[k] != '/') k++;
        size_t m = k - i - 1;
        int dots = m == 1 && path[i + 1] == '.' ? 1 : m == 2 && path[i + 1] == '.' && path[i + 2] == '.' ? 2 : 0;
        if (dots == 2) while (o && r[--o] != '/') {}
        if (!dots) { memcpy(r + o, path + i, k - i); o += k - i; }
        else if (k == n) r[o++] = '/';
        i = k;
    }
    memcpy(path, r, o);
    memmove(path + o, path + n, strlen(path + n) + 1);
    free(r);
}
// Where a server leads to, seen from the address that was asked.
static char *join(const char *base, const char *to, size_t n) {
    char *t = malloc(n * 3 + 1), *o = t;
    for (size_t i = 0; i < n && to[i] != '#'; i++) if ((unsigned char)to[i] <= ' ' || (unsigned char)to[i] >= 127) o += sprintf(o, "%%%02X", (unsigned char)to[i]); else *o++ = to[i];
    *o = 0;
    size_t scheme = 0;
    while (isalnum((unsigned char)t[scheme]) || scheme && strchr("+-.", t[scheme]) && t[scheme]) scheme++;
    char *r;
    const char *host = strstr(base, "://") + 3;
    size_t path = strcspn(host, "/?#"), dir;
    if (scheme && isalpha((unsigned char)*t) && t[scheme] == ':') { for (size_t i = 0; i < scheme; i++) t[i] = (char)tolower((unsigned char)t[i]); return t; }
    if (!strncmp(t, "//", 2)) r = print("%.*s%s", (int)(host - 2 - base), base, t);
    else if (*t == '/') r = print("%.*s%s", (int)(host + path - base), base, t);
    else if (*t == '?' || !*t) r = print("%.*s%s%s", (int)(host + path + strcspn(host + path, *t ? "?#" : "#") - base), base, host[path] == '/' || !*t ? "" : "/", t);
    else {
        dir = strcspn(host + path, "?#");
        while (dir && host[path + dir - 1] != '/') dir--;
        r = print("%.*s%s%s", (int)(host + path + dir - base), base, dir ? "" : "/", t);
    }
    free(t);
    char *h = strstr(r, "://") + 3;
    h += strcspn(h, "/?#");
    if (*h == '/') straighten(h);
    return r;
}
static char *base64(const char *s) {
    static const char A[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t n = strlen(s);
    char *r = malloc(n / 3 * 4 + 5), *o = r;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)(unsigned char)s[i] << 16 | (i + 1 < n ? (uint32_t)(unsigned char)s[i + 1] << 8 : 0) | (i + 2 < n ? (unsigned char)s[i + 2] : 0);
        *o++ = A[v >> 18];
        *o++ = A[v >> 12 & 63];
        *o++ = i + 1 < n ? A[v >> 6 & 63] : '=';
        *o++ = i + 2 < n ? A[v & 63] : '=';
    }
    *o = 0;
    return r;
}

// Whether a list as in `no_proxy` names a host: itself, a domain it is in, or a net that its number is in.
static int named(const char *host, const char *list) {
    if (!strcmp(list, "*")) return 1;
    size_t n = strlen(host);
    while (n && host[n - 1] == '.') n--;
    unsigned char a[16], b[16];
    int kind = inet_pton(AF_INET, host, a) == 1 ? AF_INET : inet_pton(AF_INET6, host, a) == 1 ? AF_INET6 : 0;
    for (const char *p = list; *p;) {
        size_t k = strcspn(p, ", \t");
        char one[300];
        if (k && k < sizeof one) {
            memcpy(one, p, k);
            one[k] = 0;
            if (kind) {
                char *net = strchr(one, '/'), *x = one;
                if (net) *net = 0;
                if (*x == '[') { x++; x[strcspn(x, "]")] = 0; }
                int most = kind == AF_INET ? 32 : 128, bits = net ? atoi(net + 1) : most;
                if (inet_pton(kind, x, b) == 1 && bits >= 0 && bits <= most && !memcmp(a, b, (size_t)bits / 8) && (bits % 8 == 0 || !((a[bits / 8] ^ b[bits / 8]) >> (8 - bits % 8)))) return 1;
            } else {
                const char *x = one[0] == '.' ? one + 1 : one;
                size_t m = strlen(x);
                while (m && x[m - 1] == '.') m--;
                if (m && m <= n && !strncasecmp(host + n - m, x, m) && (m == n || host[n - m - 1] == '.')) return 1;
            }
        }
        p += k;
        p += strspn(p, ", \t");
    }
    return 0;
}
static const char *env(const char *a, const char *b) { const char *v = getenv(a); if (!v || !*v) v = b ? getenv(b) : NULL; return v ? v : ""; }

// ---------------------------------------------------------------- names

typedef struct Number { struct sockaddr_storage a; socklen_t n; } Number;
typedef struct Name { struct Name *next; char *host; int port, asked, n; double when; Number at[NUMBERS]; } Name;     // while `asked` nobody knows yet
static Name *names, *answers;            // the second are for `turn` to take over
static pthread_mutex_t answers_mu = PTHREAD_MUTEX_INITIALIZER;
// Which file numbers are ours. A forked child closes them at once, or the servers would think that somebody is still there, and before it can have closed
// them itself and opened others under the same numbers.
enum { FILES = 65536 };
static unsigned char ours[FILES];
static int highest;
static void mine(int fd) { if (fd < FILES) { ours[fd] = 1; if (fd > highest) highest = fd; } }
static void shut(int fd) { if (fd < FILES) ours[fd] = 0; close(fd); }
static int bell[2] = {-1, -1}, rung;
// There is none while no file number is free.
static int hang_bell(void) {
    int b[2];
    if (pipe(b)) return 0;
    for (int i = 0; i < 2; i++) { mine(b[i]); fcntl(b[i], F_SETFD, FD_CLOEXEC); fcntl(b[i], F_SETFL, O_NONBLOCK); }
    bell[0] = b[0];
    // In this order: who rings from here on is heard, and what was said before is looked at next.
    __atomic_store_n(&bell[1], b[1], __ATOMIC_SEQ_CST);
    __atomic_store_n(&rung, 0, __ATOMIC_SEQ_CST);
    return 1;
}
static void own_wake(void) {
    // One ring is enough until it was heard.
    if (!__atomic_exchange_n(&rung, 1, __ATOMIC_SEQ_CST) && write(__atomic_load_n(&bell[1], __ATOMIC_SEQ_CST), "", 1) < 0) {}
}
// The numbers of a host, the two kinds taking turns, so that one that leads nowhere does not hold up the other.
static void look_up(Name *n, int flags) {
    char port[8];
    snprintf(port, sizeof port, "%d", n->port);
    struct addrinfo want = {0}, *all = NULL;
    want.ai_socktype = SOCK_STREAM;
    want.ai_flags = AI_NUMERICSERV | flags;
    if (getaddrinfo(n->host, port, &want, &all)) return;
    struct addrinfo *of[2] = {all, all};
    int kind = all ? all->ai_family : 0;
    for (int turn = 0, none = 0; n->n < NUMBERS && none < 2; turn ^= 1) {
        while (of[turn] && (of[turn]->ai_family == kind) == turn) of[turn] = of[turn]->ai_next;
        if (!of[turn]) { none++; continue; }
        none = 0;
        if (of[turn]->ai_addrlen <= sizeof n->at->a) { memcpy(&n->at[n->n].a, of[turn]->ai_addr, of[turn]->ai_addrlen); n->at[n->n++].n = of[turn]->ai_addrlen; }
        of[turn] = of[turn]->ai_next;
    }
    freeaddrinfo(all);
}
static void *looker(void *p) {
    Name *n = p;
    look_up(n, 0);
    pthread_mutex_lock(&answers_mu);
    n->next = answers;
    answers = n;
    pthread_mutex_unlock(&answers_mu);
    own_wake();
    return NULL;
}
static Name *new_name(const char *host, int port) { Name *n = calloc(1, sizeof *n); n->host = strdup(host); n->port = port; return n; }
static void name_free(Name *n) { free(n->host); free(n); }
static Name *name_of(const char *host, int port) {
    double t = now();
    for (Name **p = &names; *p;) {
        Name *n = *p;
        // That there is no such host may be over soon, but those who asked together hear it together.
        if (!n->asked && t - n->when > (n->n ? NAME_KEPT : NONE_KEPT)) { *p = n->next; name_free(n); continue; }
        if (n->port == port && !strcasecmp(n->host, host)) return n;
        p = &n->next;
    }
    Name *n = new_name(host, port);
    n->next = names;
    n->when = t;
    names = n;
    size_t k = strlen(host);
    if (is_number(host)) look_up(n, AI_NUMERICHOST);
    // Names below localhost are this machine (RFC 6761), which not every system knows.
    else if (!strcasecmp(host, "localhost") || k > 10 && !strcasecmp(host + k - 10, ".localhost")) {
        struct sockaddr_in *a = (void *)&n->at[0].a;
        struct sockaddr_in6 *b = (void *)&n->at[1].a;
        a->sin_family = AF_INET; a->sin_port = htons((uint16_t)port); a->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        b->sin6_family = AF_INET6; b->sin6_port = htons((uint16_t)port); b->sin6_addr = in6addr_loopback;
        n->at[0].n = sizeof *a;
        n->at[1].n = sizeof *b;
        n->n = 2;
    } else {
        Name *ask = new_name(host, port);
        pthread_t th;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        n->asked = 1;
        if (pthread_create(&th, &at, looker, ask)) { look_up(n, 0); n->asked = 0; name_free(ask); }
        pthread_attr_destroy(&at);
    }
    return n;
}
static void forget_name(const char *host, int port) {
    for (Name **p = &names; *p; p = &(*p)->next) if (!(*p)->asked && (*p)->port == port && !strcasecmp((*p)->host, host)) { Name *n = *p; *p = n->next; name_free(n); return; }
}

// ---------------------------------------------------------------- connections

typedef struct Line { struct Line *next; char *key; void *ssl; double since; int fd, used; } Line;
static Line *idle;                       // the one used last comes first
static int idles, lines, kept, most;
static void line_free(Line *l, int polite) {
    if (l->ssl && !leaving) { ERR_clear_error(); if (polite) SSL_shutdown(l->ssl); SSL_free(l->ssl); }
    shut(l->fd);
    free(l->key);
    free(l);
    lines--;
}
static int drop_oldest(void) {
    Line **p = &idle;
    if (!*p) return 0;
    while ((*p)->next) p = &(*p)->next;
    Line *l = *p;
    *p = NULL;
    idles--;
    line_free(l, 1);
    return 1;
}
// Whether the server may still be there. What it says unasked is its goodbye, or would be taken for the next answer. With TLS that may have come already
// without anybody having seen it, as OpenSSL reads ahead, and what has come may be for OpenSSL alone: so only it can say.
static int alive(Line *l) {
    struct pollfd f = {l->fd, POLLIN, 0};
    int n = poll(&f, 1, 0);
    if (!l->ssl) return n == 0;
    if (n && f.revents & (POLLERR | POLLNVAL)) return 0;
    char c;
    ERR_clear_error();
    int r = SSL_peek(l->ssl, &c, 1);
    return r <= 0 && SSL_get_error(l->ssl, r) == AGAIN_READ;
}
static Line *take(const char *key) {
    double t = now();
    for (Line **p = &idle; *p;) {
        Line *l = *p;
        int old = t - l->since > LINE_KEPT;
        if (!old && strcmp(l->key, key)) { p = &l->next; continue; }
        *p = l->next;
        idles--;
        if (!old && alive(l)) return l;
        line_free(l, old);
    }
    return NULL;
}
static void keep(Line *l) {
    l->since = now();
    l->used++;
    l->next = idle;
    idle = l;
    if (++idles > kept) drop_oldest();
}

// ---------------------------------------------------------------- requests

enum { BEGIN, NAMING, JOINING, TELLING, HEARING, GREETING, ASKING, HEAD, BODY, OVER };     // TELLING and HEARING are for a proxy that is to lead on
enum { NONE, LENGTH, CHUNKS, REST };     // how long a body is
enum { SIZE, EXTRA, DATA, DATA_END, TRAILER, TRAILER_LINE };       // where in a chunked one
struct Wire {
    struct Wire *next;                   // of those that ended
    int at;                              // in `all`
    void *who;
    char *said, *url, *ca, *key;
    Place to, by;                        // whom to ask, and the proxy, if it has a host
    char *ask, *tell;                    // the request, and what the proxy is told first
    const char *out;                     // what of them still has to go
    size_t out_n;
    int step, how, told;                 // `told`: it is in the list of those that ended
    int fresh, ready, more, want;        // `more`: there is something to do without waiting; `want`: what to wait for
    double until, hedge;                 // when connecting has to be done; when to try another address as well
    Number number[NUMBERS];
    int numbers, nth, racing, err, race[RACE];             // `race`: the one that was tried first comes first
    Line *line;
    char *in;                            // the head of the answer
    size_t in_n, in_room, begun;         // `begun`: where the line begins that has not ended
    long status;
    char *leads;
    int frame, chunk, stays, first, torn;     // `stays`: the connection can be used again; `first`: a line has come; `torn`: the end was none
    int digits, cr;                      // `cr`: the last byte was a \r, after which a line has to end
    uint64_t left;                       // bytes of the body, or of the chunk
};
static const Taker *taker;
static Wire **all, *done, **done_end = &done;
static int alls, all_room;
static char scratch[256 * 1024];

static void over(Wire *w, int how) {
    w->step = OVER;
    w->how = how;
    w->more = 0;
    w->next = NULL;
    w->told = 1;
    *done_end = w;
    done_end = &w->next;
    for (int i = 0; i < w->racing; i++) shut(w->race[i]);
    w->racing = 0;
    if (!w->line) return;
    if (how == WIRE_FINE && w->stays) keep(w->line); else line_free(w->line, 0);
    w->line = NULL;
}
static void errno_says(Wire *w, int e) { snprintf(w->said, WIRE_SAID, "%s", strerror(e)); }

// Sends or gets some. Returns how many bytes, 0 at the end, -1 when it has to wait and -2 when it is over.
static long tls_result(Wire *w, int r) {
    int e = SSL_get_error(w->line->ssl, r);
    if (e == AGAIN_READ || e == AGAIN_WRITE) { w->want = e == AGAIN_READ ? POLLIN : POLLOUT; return -1; }
    if (e == CLOSED) return 0;
    // The server went without saying so. To whom the length was told that is a body cut short, as it is without TLS; nobody else may take it for the end.
    if (w->torn || (ERR_peek_last_error() & 0x7FFFFF) == 294) { w->torn = 1; return 0; }        // SSL_R_UNEXPECTED_EOF_WHILE_READING
    return -2;
}
static long get(Wire *w, char *to, size_t n) {
    Line *l = w->line;
    if (!l->ssl) {
        for (;;) {
            ssize_t r = recv(l->fd, to, n, 0);
            if (r >= 0) return (long)r;
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) { w->want = POLLIN; return -1; }
            return -2;
        }
    }
    // One record at a time is all that OpenSSL gives.
    size_t got = 0;
    while (got < n) {
        ERR_clear_error();
        int r = SSL_read(l->ssl, to + got, n - got > INT_MAX ? INT_MAX : (int)(n - got));
        if (r <= 0) { long e = tls_result(w, r); return got ? (long)got : e; }
        got += (size_t)r;
    }
    return (long)got;
}
static long send_some(Wire *w) {
    Line *l = w->line;
    if (l->ssl) { ERR_clear_error(); int r = SSL_write(l->ssl, w->out, (int)w->out_n); long e = r > 0 ? r : tls_result(w, r); return e ? e : -2; }
    for (;;) {
        ssize_t r = send(l->fd, w->out, w->out_n, MSG_NOSIGNAL);
        if (r >= 0) return (long)r;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) { w->want = POLLOUT; return -1; }
        return -2;
    }
}

// Tries the next address of the host. Says whether there was one.
static int try_next(Wire *w) {
    while (w->nth < w->numbers) {
        Number *a = &w->number[w->nth++];
        while (lines + w->racing >= most && drop_oldest()) {}
        int fd = -1;
        for (int i = 0; fd < 0 && i < 2; i++) {
#ifdef SOCK_CLOEXEC
            fd = socket(a->a.ss_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
#else
            fd = socket(a->a.ss_family, SOCK_STREAM, 0);
#endif
            if (fd < 0) { w->err = errno; if (errno != EMFILE && errno != ENFILE || !drop_oldest()) break; }
        }
        if (fd < 0) continue;
        int on = 1;
#ifndef SOCK_CLOEXEC
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        fcntl(fd, F_SETFL, O_NONBLOCK);
#endif
#ifdef SO_NOSIGPIPE
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
        setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof on);
        if (connect(fd, (struct sockaddr *)&a->a, a->n) && errno != EINPROGRESS && errno != EINTR) { w->err = errno; close(fd); continue; }
        if (w->racing == RACE) { shut(*w->race); memmove(w->race, w->race + 1, sizeof *w->race * (size_t)--w->racing); }    // the first had the most time
        mine(w->race[w->racing++] = fd);
        w->hedge = now() + HEDGE;
        return 1;
    }
    return 0;
}
// Looks which of the addresses answered. Says 1 when there is a connection, -1 when there will be none.
static int joined(Wire *w) {
    struct pollfd f[RACE];
    for (int i = 0; i < w->racing; i++) f[i] = (struct pollfd){w->race[i], POLLOUT, 0};
    poll(f, (nfds_t)w->racing, 0);
    for (int i = w->racing - 1; i >= 0; i--) {
        if (!f[i].revents) continue;
        int e = 0;
        socklen_t n = sizeof e;
        if (getsockopt(w->race[i], SOL_SOCKET, SO_ERROR, &e, &n)) e = errno;
        int fd = w->race[i];
        memmove(w->race + i, w->race + i + 1, sizeof *w->race * (size_t)(--w->racing - i));
        if (e) { w->err = e; shut(fd); w->hedge = 0; continue; }
        for (int k = 0; k < w->racing; k++) shut(w->race[k]);
        w->racing = 0;
        Line *l = w->line = calloc(1, sizeof *l);
        l->key = strdup(w->key);
        l->fd = fd;
        lines++;
        return 1;
    }
    if (now() >= w->hedge) try_next(w);
    return w->racing ? 0 : -1;
}
static int greet(Wire *w) {
    int how = WIRE_FINE;
    if (!tls_load()) return WIRE_NO_TLS;
    void *ctx = trust(w->ca, &how, w->said), *ssl;
    if (!ctx) return how;
    ERR_clear_error();
    if (!(ssl = SSL_new(ctx))) { why(w->said, ""); return WIRE_TLS; }
    w->line->ssl = ssl;
    char *host = copy(w->to.host, strlen(w->to.host));
    if (host[strlen(host) - 1] == '.') host[strlen(host) - 1] = 0;
    int ok = SSL_set_fd(ssl, w->line->fd);
    // The certificate has to be for this very host. Without that any would do.
    if (w->to.number) ok = ok && X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl), host);
    else {
        SSL_set_hostflags(ssl, 4);                         // X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS
        ok = ok && SSL_set1_host(ssl, host) && SSL_ctrl(ssl, 55, 0, host);    // SSL_set_tlsext_host_name
    }
    free(host);
    if (!ok) { why(w->said, ""); return WIRE_TLS; }
    return WIRE_FINE;
}

static int is(const char *line, size_t n, const char *name, const char **v, size_t *vn) {
    size_t k = strlen(name);
    if (n <= k || line[k] != ':' || strncasecmp(line, name, k)) return 0;
    const char *b = line + k + 1, *e = line + n;
    while (b < e && (*b == ' ' || *b == '\t')) b++;
    while (e > b && ((unsigned char)e[-1] <= ' ')) e--;
    *v = b;
    *vn = (size_t)(e - b);
    return 1;
}
static int has_word(const char *v, size_t n, const char *word) {
    size_t k = strlen(word);
    for (size_t i = 0; i < n;) {
        while (i < n && (v[i] == ',' || v[i] == ' ' || v[i] == '\t')) i++;
        size_t b = i;
        while (i < n && v[i] != ',') i++;
        size_t e = i;
        while (e > b && (v[e - 1] == ' ' || v[e - 1] == '\t')) e--;
        if (e - b == k && !strncasecmp(v + b, word, k)) return 1;
    }
    return 0;
}
// Whether a line of a head is one: a name, a colon, and nothing that would be the end of a line to somebody else.
static int well_formed(const char *b, size_t n) {
    size_t k = 0;
    if (*b != ' ' && *b != '\t') {       // but for the rest of the line before
        while (k < n && (isalnum((unsigned char)b[k]) && (unsigned char)b[k] < 128 || b[k] && strchr("!#$%&'*+-.^_`|~", b[k]))) k++;
        if (!k || k == n || b[k] != ':') return 0;
    }
    size_t e = n - 1;
    if (e && b[e - 1] == '\r') e--;
    for (; k < e; k++) if ((unsigned char)b[k] < ' ' && b[k] != '\t' || b[k] == 127) return 0;
    return 1;
}
// One line of the head of an answer. Returns how it ended, or WIRE_FINE to go on.
static int head_line(Wire *w, const char *b, size_t n, int proxy) {
    const char *v;
    size_t k;
    if (!w->first) {
        // "HTTP/1.1 200 whatever"
        if (n < 12 || strncmp(b, "HTTP/1.", 7) || !isdigit((unsigned char)b[7]) || b[8] != ' ') return WIRE_ODD;
        for (int i = 9; i < 12; i++) if (!isdigit((unsigned char)b[i])) return WIRE_ODD;
        if (n > 12 && isdigit((unsigned char)b[12])) return WIRE_ODD;
        w->first = 1;
        w->status = (b[9] - '0') * 100 + (b[10] - '0') * 10 + b[11] - '0';
        w->stays = b[7] != '0';
        w->frame = REST;
        w->left = 0;
        if (!proxy) taker->head(w->who, b, n);
        return WIRE_FINE;
    }
    if (!well_formed(b, n)) return WIRE_ODD;
    if (is(b, n, "connection", &v, &k)) {
        if (has_word(v, k, "close")) w->stays = 0;
        else if (has_word(v, k, "keep-alive") && w->stays == 0 && w->frame != CHUNKS) w->stays = 2;      // for HTTP/1.0
    } else if (is(b, n, "transfer-encoding", &v, &k)) {
        // Nothing else was asked for, and what is not known cannot be told from the bytes of the file.
        if (k != 7 || strncasecmp(v, "chunked", 7)) { if (strncasecmp(v, "identity", 8) || k != 8) return WIRE_ODD; }
        else { if (w->frame == LENGTH) w->stays = 0; w->frame = CHUNKS; }
    } else if (is(b, n, "content-length", &v, &k)) {
        uint64_t x = 0;
        if (!k) return WIRE_ODD;
        for (size_t i = 0; i < k; i++) { if (!isdigit((unsigned char)v[i]) || x > (UINT64_MAX >> 1) / 10 - 1) return WIRE_ODD; x = x * 10 + (uint64_t)(v[i] - '0'); }
        if (w->frame == CHUNKS) w->stays = 0;              // both are not allowed, and the chunks count
        else { if (w->frame == LENGTH && w->left != x) return WIRE_ODD; w->frame = LENGTH; w->left = x; }
    } else if (!proxy && w->status >= 300 && w->status < 400 && !w->leads && is(b, n, "location", &v, &k) && k) w->leads = join(w->url, v, k);
    if (!proxy) taker->head(w->who, b, n);
    return WIRE_FINE;
}
// Goes through what has come of the head, line by line. Returns 1 when all of it is there, 0 when not and -1 when it is over.
static int head(Wire *w, int proxy) {
    for (;;) {
        char *b = w->in + w->begun, *e = memchr(b, '\n', w->in_n - w->begun);
        if (!e) {
            // What does not begin like an answer will not become one.
            size_t n = w->in_n < 5 ? w->in_n : 5;
            if (!w->first && strncmp(w->in + w->begun, "HTTP/", w->in_n - w->begun < 5 ? w->in_n - w->begun : n) || w->in_n > HEAD_MOST) { over(w, WIRE_ODD); return -1; }
            return 0;
        }
        size_t n = (size_t)(e - b) + 1;
        w->begun += n;
        if (n == 1 || n == 2 && *b == '\r') {
            if (!w->first) { over(w, WIRE_ODD); return -1; }
            w->first = 0;
            if (w->status >= 200) return 1;
            if (w->status == 101) { over(w, WIRE_ODD); return -1; }
            continue;                    // only a word in between
        }
        int how = head_line(w, b, n, proxy);
        if (how) { over(w, how); return -1; }
    }
}
// Takes some bytes of a chunked body. Returns how many it could use, which is less than all when it is through, or -1 when it is over.
static long chunks(Wire *w, const char *b, size_t n) {
    size_t i = 0;
    while (i < n) {
        char c = b[i];
        // Whoever does not write these lines as they have to be may mean something else with the bytes after them as well.
        if (w->cr && c != '\n') { over(w, WIRE_ODD); return -1; }
        w->cr = c == '\r' && w->chunk != DATA;
        switch (w->chunk) {
        case SIZE: {
            int d = digit(c);
            if (d >= 0) {
                if (++w->digits > 15) { over(w, WIRE_ODD); return -1; }
                w->left = w->left * 16 + (uint64_t)d;
                i++;
                break;
            }
            if (!w->digits || !strchr(" \t;\r\n", c) || !c) { over(w, WIRE_ODD); return -1; }
            w->chunk = EXTRA;                // which looks at this byte again
            w->cr = 0;
            break;
        }
        case EXTRA:
            i++;
            if (c == '\n') { w->chunk = w->left ? DATA : TRAILER; w->digits = 0; }
            break;
        case DATA: {
            size_t k = w->left < n - i ? (size_t)w->left : n - i;
            if (!taker->body(w->who, b + i, k)) { over(w, WIRE_STOPPED); return -1; }
            i += k;
            if (!(w->left -= k)) w->chunk = DATA_END;
            break;
        }
        case DATA_END:
            i++;
            if (c == '\n') w->chunk = SIZE;
            else if (c != '\r') { over(w, WIRE_ODD); return -1; }
            break;
        case TRAILER:                    // at the start of a line
            i++;
            if (c == '\n') { w->frame = NONE; return (long)i; }
            if (c != '\r') w->chunk = TRAILER_LINE;
            break;
        case TRAILER_LINE:
            i++;
            if (c == '\n') w->chunk = TRAILER;
        }
    }
    return (long)i;
}
// Bytes that came with the head already.
static int rest_of_head(Wire *w) {
    const char *b = w->in + w->begun;
    size_t n = w->in_n - w->begun;
    if (w->status == 204 || w->status == 304) { w->frame = NONE; w->left = 0; }
    if (w->frame == REST) w->stays = 0;
    w->chunk = SIZE;
    w->digits = w->cr = 0;
    if (w->frame == CHUNKS) {
        w->left = 0;
        long k = chunks(w, b, n);
        if (k < 0) return 0;
        b += k;
        n -= (size_t)k;
    } else if (n && w->frame != NONE) {
        size_t k = w->frame == LENGTH && w->left < n ? (size_t)w->left : n;
        if (k && !taker->body(w->who, b, k)) { over(w, WIRE_STOPPED); return 0; }
        if (w->frame == LENGTH) w->left -= k;
        n -= k;
    }
    if (n) w->stays = 0;                 // nobody asked for that
    return 1;
}
static void body(Wire *w) {
    size_t turn = 0;
    while (w->frame == CHUNKS || w->frame == REST || w->left) {
        if (turn >= TURN_MOST) { w->more = 1; return; }
        size_t n = 0;
        char *to = w->frame == LENGTH ? taker->room(w->who, &n) : NULL;
        int straight = to && n;
        if (!straight) { to = scratch; n = sizeof scratch; }
        if (w->frame == LENGTH && n > w->left) n = (size_t)w->left;
        if (n > TURN_MOST) n = TURN_MOST;
        long r = get(w, to, n);
        if (r == -1) return;
        if (r <= 0) { over(w, r == 0 && w->frame == REST && !w->torn ? WIRE_FINE : r == 0 ? WIRE_SHORT : WIRE_RECEIVE); return; }
        turn += (size_t)r;
        if (w->frame == CHUNKS) {
            long k = chunks(w, to, (size_t)r);
            if (k < 0) return;
            if (k < r) w->stays = 0;
            continue;
        }
        if (w->frame == LENGTH) w->left -= (uint64_t)r;
        if (!(straight ? taker->came(w->who, (size_t)r, w->left > 0) : taker->body(w->who, to, (size_t)r))) { over(w, WIRE_STOPPED); return; }
        // Less than there was room for is all there is for now.
        if (!w->line->ssl && (size_t)r < n && w->left) { w->want = POLLIN; return; }
    }
    over(w, WIRE_FINE);
}
// A connection that was kept can have been closed by the server just before the request: then nobody has seen that, and it goes out again.
static int once_more(Wire *w) {
    if (!w->line || !w->line->used || w->in_n) return 0;
    line_free(w->line, 0);
    w->line = NULL;
    w->fresh = 1;
    w->torn = 0;
    w->step = BEGIN;
    return 1;
}
static void go(Wire *w) {
    w->ready = w->more = 0;
    for (;;) switch (w->step) {
    case BEGIN:
        w->out = w->ask;
        w->out_n = strlen(w->ask);
        if (!w->fresh && (w->line = take(w->key))) { w->step = ASKING; break; }
        w->step = NAMING;
        break;
    case NAMING: {
        const Place *p = w->by.host ? &w->by : &w->to;
        Name *n = name_of(p->host, p->port);
        if (n->asked) return;
        w->numbers = n->n;
        w->nth = 0;
        memcpy(w->number, n->at, sizeof w->number);
        if (!n->n) { over(w, WIRE_HOST); return; }
        w->step = JOINING;
        try_next(w);
        break;
    }
    case JOINING: {
        int r = joined(w);
        if (r == 0) return;
        if (r < 0) {
            const Place *p = w->by.host ? &w->by : &w->to;
            forget_name(p->host, p->port);
            errno_says(w, w->err);
            over(w, WIRE_CONNECT);
            return;
        }
        if (w->tell) { w->out = w->tell; w->out_n = strlen(w->tell); w->step = TELLING; break; }
        w->step = w->to.tls ? GREETING : ASKING;
        break;
    }
    case TELLING:
    case ASKING: {
        long r = send_some(w);
        if (r == -1) return;
        if (r == -2) { if (w->step == ASKING && once_more(w)) break; over(w, WIRE_SEND); return; }
        w->out += r;
        if (w->out_n -= (size_t)r) break;
        w->in_n = w->begun = 0;
        w->first = 0;
        w->step = w->step == ASKING ? HEAD : HEARING;
        w->want = POLLIN;
#ifdef TCP_QUICKACK
        // Some servers send the head by itself, and the body only when they hear that it came. Linux puts that off for 40 ms unless it is told not to, each time.
        setsockopt(w->line->fd, IPPROTO_TCP, TCP_QUICKACK, &(int){1}, sizeof(int));
#endif
        return;
    }
    case HEARING:
    case HEAD: {
        int proxy = w->step == HEARING;
        if (w->in_room - w->in_n < 8192) w->in = realloc(w->in, w->in_room = w->in_room * 2 + 16384);
        long r = get(w, w->in + w->in_n, w->in_room - w->in_n);
        if (r == -1) return;
        if (r <= 0) {
            if (!proxy && once_more(w)) break;
            over(w, proxy ? WIRE_CONNECT : r == 0 && !w->in_n ? WIRE_NOTHING : WIRE_RECEIVE);
            return;
        }
        w->in_n += (size_t)r;
        int h = head(w, proxy);
        if (h < 0) return;
        if (!h) break;
        if (proxy) {
            long said = w->status;
            w->status = 0;               // it is not the server's
            if (said / 100 != 2) {
                snprintf(w->said, WIRE_SAID, "the proxy answers with HTTP status %ld", said);
                over(w, said >= 500 ? WIRE_CONNECT : WIRE_PROXY);      // it may reach the server the next time, but will not think otherwise
                return;
            }
            // The server has nothing to say before we do.
            if (w->in_n > w->begun) { over(w, WIRE_ODD); return; }
            w->out = w->ask;
            w->out_n = strlen(w->ask);
            w->step = GREETING;
            break;
        }
        w->step = BODY;
        if (!rest_of_head(w)) return;
        break;
    }
    case GREETING: {
        if (!w->line->ssl) { int how = greet(w); if (how) { over(w, how); return; } }
        ERR_clear_error();
        int r = SSL_connect(w->line->ssl);
        if (r == 1) { w->step = ASKING; break; }
        long e = tls_result(w, r);
        if (e == -1) return;
        long bad = SSL_get_verify_result(w->line->ssl);
        if (bad) snprintf(w->said, WIRE_SAID, "SSL certificate problem: %s", X509_verify_cert_error_string(bad)); else why(w->said, "");
        over(w, bad ? WIRE_CERTIFICATE : WIRE_TLS);
        return;
    }
    case BODY:
        body(w);
        return;
    default:
        return;
    }
}

static const char *own_load(void) { return NULL; }
static void own_boot(const Taker *t, int kept_, int most_) {
    // A forked child has none of the connections: what it did with them the other side would hear twice. It has closed their files, see `own_forked`.
    taker = t;
    kept = kept_;
    most = most_;
    idle = NULL;
    idles = lines = alls = all_room = rung = leaving = 0;
    all = NULL;
    done = NULL;
    done_end = &done;
    names = answers = NULL;
    trusts = NULL;
    pthread_mutex_init(&busy, NULL);
    pthread_mutex_init(&answers_mu, NULL);
    hang_bell();
    owner = getpid();
}
static void own_forked(void) {
    for (int i = 0; i <= highest; i++) if (ours[i]) shut(i);
    highest = 0;
    bell[0] = bell[1] = -1;
}
static Wire *own_start(const Ask *a) {
    Wire *w = calloc(1, sizeof *w);
    if (alls == all_room) all = realloc(all, sizeof *all * (size_t)(all_room = all_room * 2 + 64));
    all[w->at = alls++] = w;
    w->who = a->who;
    w->said = a->said;
    w->fresh = a->fresh;
    w->until = now() + a->patience / 1e3;
    w->url = strdup(a->url);
    w->ca = strdup(a->ca);
    int how = place(w->url, &w->to);
    if (how) { over(w, how); return w; }
    const char *beside = env("no_proxy", "NO_PROXY"), *by = "";
    if (!named(w->to.host, a->beside) && !named(w->to.host, beside)) by = *a->proxy ? a->proxy : w->to.tls ? env("https_proxy", "HTTPS_PROXY") : env("http_proxy", NULL);
    if (!*by && !*a->proxy && !named(w->to.host, a->beside) && !named(w->to.host, beside)) by = env("all_proxy", "ALL_PROXY");
    char *pass = NULL;                   // what the proxy wants to know
    if (*by) {
        char *u = strstr(by, "://") ? strdup(by) : print("http://%s", by);
        how = place(u, &w->by);
        if (!how && w->by.tls) how = WIRE_SCHEME;
        // Without a port it is the one that libcurl takes, which everybody else has followed.
        if (!how) { const char *h = strstr(u, "://") + 3; size_t n = strcspn(h, "/?#"), k = n; while (k && isdigit((unsigned char)h[k - 1])) k--; if (k == n || !k || h[k - 1] != ':') w->by.port = 1080; }
        free(u);
        if (how) { snprintf(a->said, WIRE_SAID, "%s", how == WIRE_SCHEME ? "only http:// proxies are supported" : "its address cannot be understood"); over(w, WIRE_PROXY); return w; }
        const char *user = *a->proxy_user ? a->proxy_user : w->by.user;
        if (user) { char *b = base64(user); pass = print("Proxy-Authorization: Basic %s\r\n", b); free(b); }
    }
    char *host = authority(&w->to, 0), *full = authority(&w->to, 1), *user = NULL;
    char *path = copy(w->to.path, strcspn(w->to.path, "#"));
    if (!a->as_is && *path == '/') straighten(path);
    if (w->to.user && !strcasestr(a->lines, "authorization:")) { char *b = base64(w->to.user); user = print("Authorization: Basic %s\r\n", b); free(b); }
    int through = w->by.host && w->to.tls;                 // the proxy only leads on, and sees nothing
    char *before = w->by.host && !through ? print("http://%s", host) : strdup("");
    w->ask = print("GET %s%s%s HTTP/1.1\r\nHost: %s\r\n%s%s%s%s%sAccept: */*\r\n%s\r\n", before, *path == '/' ? "" : "/", path, host, through || !pass ? "" : pass, user ? user : "",
        a->range ? "Range: bytes=" : "", a->range ? a->range : "", a->range ? "\r\n" : "", a->lines);
    if (through) w->tell = print("CONNECT %s HTTP/1.1\r\nHost: %s\r\n%s\r\n", full, full, pass ? pass : "");
    char *proxy = w->by.host ? print("%s:%d %s", w->by.host, w->by.port, pass ? pass : "") : strdup("");
    w->key = w->by.host && !through ? print("%s", proxy) : print("%s%s %s%s", w->to.tls ? "https " : "http ", full, w->to.tls ? w->ca : "", proxy);
    free(before); free(proxy); free(host); free(full); free(user); free(path); free(pass);
    w->ready = 1;
    return w;
}
static void own_stop(Wire *w) {
    pthread_mutex_lock(&busy);
    if (w->told) for (Wire **p = &done; *p; p = &(*p)->next) if (*p == w) { if (!(*p = w->next)) done_end = p; break; }
    for (int i = 0; i < w->racing; i++) shut(w->race[i]);
    if (w->line) line_free(w->line, 0);
    pthread_mutex_unlock(&busy);
    all[w->at] = all[--alls];
    all[w->at]->at = w->at;
    place_free(&w->to);
    place_free(&w->by);
    free(w->url); free(w->ca); free(w->key); free(w->ask); free(w->tell); free(w->in); free(w->leads);
    free(w);
}
static long own_status(Wire *w) { return w->status; }
static char *own_leads(Wire *w) { return w->leads ? strdup(w->leads) : NULL; }
static void own_turn(void) {
    pthread_mutex_lock(&answers_mu);
    Name *a = answers;
    answers = NULL;
    pthread_mutex_unlock(&answers_mu);
    int news = a != NULL;
    double t = now();
    for (Name *x; a; a = x) {
        x = a->next;
        for (Name *n = names; n; n = n->next) if (n->asked && n->port == a->port && !strcasecmp(n->host, a->host)) { n->asked = 0; n->n = a->n; n->when = t; memcpy(n->at, a->at, sizeof n->at); }
        name_free(a);
    }
    pthread_mutex_lock(&busy);
    for (int i = 0; i < alls && !leaving; i++) {
        Wire *w = all[i];
        if (w->step == OVER) continue;
        if (w->step < ASKING && w->until <= t) { over(w, WIRE_LATE); continue; }
        if (w->ready || w->more || w->step == NAMING && news || w->step == JOINING && w->nth < w->numbers && w->hedge <= t) go(w);
    }
    pthread_mutex_unlock(&busy);
}
static void *own_ended(int *how) {
    Wire *w = done;
    if (!w) return NULL;
    if (!(done = w->next)) done_end = &done;
    w->told = 0;
    *how = w->how;
    return w->who;
}
static void own_wait(long ms) {
    static struct pollfd *f;
    static int room;
    int n = 1;
    double t = now(), until = t + ms / 1e3;
    if (bell[0] < 0) {
        if (hang_bell()) return;
        if (until > t + .05) until = t + .05;              // nobody can ring, so it has to look by itself
    }
    if (room < alls * RACE + 1) f = realloc(f, sizeof *f * (size_t)(room = alls * RACE * 2 + 64));
    f[0] = (struct pollfd){bell[0], POLLIN, 0};
    for (int i = 0; i < alls; i++) {
        Wire *w = all[i];
        if (w->step == OVER) continue;
        if (w->ready || w->more) until = 0;
        if (w->step < ASKING && w->until < until) until = w->until;
        if (w->step == JOINING) {
            if (w->nth < w->numbers && w->hedge < until) until = w->hedge;
            for (int k = 0; k < w->racing; k++) f[n++] = (struct pollfd){w->race[k], POLLOUT, 0};
        } else if (w->line) f[n++] = (struct pollfd){w->line->fd, (short)w->want, 0};
    }
    long left = until <= t ? 0 : (long)((until - t) * 1e3) + 1;
    if (poll(f, (nfds_t)n, left > INT_MAX ? INT_MAX : (int)left) <= 0) return;
    if (f[0].revents) {
        // In this order: who rings in between has said before what is new, and that is looked at next. The other way round his ring could be taken
        // off here while `rung` stays, and then nobody is heard any more.
        char b[8];
        while (read(bell[0], b, sizeof b) == sizeof b) {}
        __atomic_store_n(&rung, 0, __ATOMIC_SEQ_CST);
    }
    n = 1;
    for (int i = 0; i < alls; i++) {
        Wire *w = all[i];
        if (w->step == OVER) continue;
        if (w->step == JOINING) { for (int k = 0; k < w->racing; k++) if (f[n++].revents) w->ready = 1; }
        else if (w->line && f[n++].revents) w->ready = 1;
    }
}
const Net monodons_own_net = {own_load, 0, own_boot, own_start, own_stop, own_status, own_leads, own_turn, own_ended, own_wait, own_wake, &busy, own_forked};
#endif
