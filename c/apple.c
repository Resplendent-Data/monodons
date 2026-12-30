// The libcurl that is a part of macOS, behind `wire.h`. It brings its own TLS and the certificates of the keychain, which macOS lets others use only
// through interfaces that are much slower.
#ifdef __APPLE__
#include "wire.h"
#include <curl/curl.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>

#undef curl_easy_setopt
#undef curl_easy_getinfo
#undef curl_multi_setopt
#define CURL_CALLS(X) \
    X(global_init) X(easy_init) X(easy_setopt) X(easy_getinfo) X(easy_cleanup) X(slist_append) X(slist_free_all) X(multi_init) X(multi_setopt) \
    X(multi_add_handle) X(multi_remove_handle) X(multi_perform) X(multi_info_read) X(multi_poll) X(multi_wakeup)
#define X(f) static __typeof__(curl_##f) *lib_##f;
CURL_CALLS(X)
#undef X
static const char *apple_load(void) {
    static const char *const at[] = {"/usr/lib/libcurl.4.dylib", "libcurl.4.dylib"};
    void *lib = NULL;
    for (size_t i = 0; !lib && i < sizeof at / sizeof *at; i++) lib = dlopen(at[i], RTLD_NOW | RTLD_LOCAL);
    if (!lib) return "libcurl is not installed";
#define X(f) if (!(*(void **)&lib_##f = dlsym(lib, "curl_" #f))) return "the libcurl of this system is too old";
    CURL_CALLS(X)
#undef X
    return NULL;
}

struct Wire { CURL *h; struct curl_slist *lines; void *who; char *said, all[CURL_ERROR_SIZE]; };
static CURLM *multi;
static const Taker *taker;
static size_t on_head(char *b, size_t z, size_t n, void *w) { taker->head(((Wire *)w)->who, b, n * z); return n * z; }
static size_t on_body(char *b, size_t z, size_t n, void *w) { return taker->body(((Wire *)w)->who, b, n * z) ? n * z : 0; }

static void apple_boot(const Taker *t, int kept, int most) {
    taker = t;
    lib_global_init(CURL_GLOBAL_DEFAULT);
    multi = lib_multi_init();
    (*lib_multi_setopt)(multi, CURLMOPT_MAXCONNECTS, (long)kept);
    // Those that are kept for later make way for new ones: with few files there is no room for both.
    (*lib_multi_setopt)(multi, CURLMOPT_MAX_TOTAL_CONNECTIONS, (long)most);
}
static Wire *apple_start(const Ask *a) {
    Wire *w = calloc(1, sizeof *w);
    CURL *h = w->h = lib_easy_init();
    w->who = a->who;
    w->said = a->said;
    if (a->as_is) (*lib_easy_setopt)(h, CURLOPT_PATH_AS_IS, 1L);
    (*lib_easy_setopt)(h, CURLOPT_URL, a->url);
    if (a->range) (*lib_easy_setopt)(h, CURLOPT_RANGE, a->range);
    (*lib_easy_setopt)(h, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    (*lib_easy_setopt)(h, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_1_1);
    (*lib_easy_setopt)(h, CURLOPT_NOSIGNAL, 1L);
    (*lib_easy_setopt)(h, CURLOPT_TCP_KEEPALIVE, 1L);
    if (a->fresh) (*lib_easy_setopt)(h, CURLOPT_FRESH_CONNECT, 1L);
    (*lib_easy_setopt)(h, CURLOPT_CONNECTTIMEOUT_MS, (long)a->patience);
    (*lib_easy_setopt)(h, CURLOPT_BUFFERSIZE, 262144L);
    (*lib_easy_setopt)(h, CURLOPT_ERRORBUFFER, w->all);
    // Certificates are read again after a while, since the file may have got new ones; libcurl would go by the old ones for a day.
    (*lib_easy_setopt)(h, CURLOPT_CA_CACHE_TIMEOUT, 300L);
    if (*a->ca) (*lib_easy_setopt)(h, CURLOPT_CAINFO, a->ca);
    if (*a->proxy) {
        (*lib_easy_setopt)(h, CURLOPT_PROXY, a->proxy);
        if (*a->proxy_user) (*lib_easy_setopt)(h, CURLOPT_PROXYUSERPWD, a->proxy_user);
    }
    if (*a->beside) {
        const char *no = getenv("no_proxy") ? getenv("no_proxy") : getenv("NO_PROXY");
        size_t n = (no ? strlen(no) : 0) + strlen(a->beside) + 2;
        char *line = malloc(n);
        snprintf(line, n, "%s%s%s", no ? no : "", no && *no ? "," : "", a->beside);
        // A star only counts alone.
        (*lib_easy_setopt)(h, CURLOPT_NOPROXY, no && !strcmp(no, "*") ? no : line);
        free(line);
    }
    (*lib_easy_setopt)(h, CURLOPT_HEADERFUNCTION, on_head);
    (*lib_easy_setopt)(h, CURLOPT_HEADERDATA, w);
    (*lib_easy_setopt)(h, CURLOPT_WRITEFUNCTION, on_body);
    (*lib_easy_setopt)(h, CURLOPT_WRITEDATA, w);
    (*lib_easy_setopt)(h, CURLOPT_PRIVATE, w);
    for (const char *l = a->lines, *e; (e = strstr(l, "\r\n")); l = e + 2) {
        char *one = strndup(l, (size_t)(e - l));
        w->lines = lib_slist_append(w->lines, one);
        free(one);
    }
    if (w->lines) (*lib_easy_setopt)(h, CURLOPT_HTTPHEADER, w->lines);
    lib_multi_add_handle(multi, h);
    return w;
}
static void apple_stop(Wire *w) {
    lib_multi_remove_handle(multi, w->h);
    lib_easy_cleanup(w->h);
    lib_slist_free_all(w->lines);
    free(w);
}
static long apple_status(Wire *w) { long code = 0; (*lib_easy_getinfo)(w->h, CURLINFO_RESPONSE_CODE, &code); return code; }
static char *apple_leads(Wire *w) { char *to = NULL; (*lib_easy_getinfo)(w->h, CURLINFO_REDIRECT_URL, &to); return to ? strdup(to) : NULL; }
static void apple_turn(void) { int still; lib_multi_perform(multi, &still); }
static int meaning(CURLcode rc) {
    switch (rc) {
    case CURLE_OK: return WIRE_FINE;
    case CURLE_URL_MALFORMAT: return WIRE_ADDRESS;
    case CURLE_UNSUPPORTED_PROTOCOL: return WIRE_SCHEME;
    case CURLE_COULDNT_RESOLVE_HOST: case CURLE_COULDNT_RESOLVE_PROXY: return WIRE_HOST;
    case CURLE_COULDNT_CONNECT: return WIRE_CONNECT;
    case CURLE_OPERATION_TIMEDOUT: return WIRE_LATE;
    case CURLE_GOT_NOTHING: return WIRE_NOTHING;
    case CURLE_PARTIAL_FILE: return WIRE_SHORT;
    case CURLE_SEND_ERROR: return WIRE_SEND;
    case CURLE_RECV_ERROR: return WIRE_RECEIVE;
    case CURLE_WRITE_ERROR: return WIRE_STOPPED;
    case CURLE_SSL_CONNECT_ERROR: return WIRE_TLS;
    case CURLE_PEER_FAILED_VERIFICATION: return WIRE_CERTIFICATE;
    case CURLE_SSL_CACERT_BADFILE: return WIRE_AUTHORITIES;
    default: return WIRE_ODD;
    }
}
static void *apple_ended(int *how) {
    CURLMsg *m;
    for (int left; (m = lib_multi_info_read(multi, &left));) {
        if (m->msg != CURLMSG_DONE) continue;
        Wire *w;
        *how = meaning(m->data.result);
        (*lib_easy_getinfo)(m->easy_handle, CURLINFO_PRIVATE, &w);
        // What is wrong with a certificate only this longer text says, which for other errors may name addresses.
        if (*how == WIRE_TLS || *how == WIRE_CERTIFICATE || *how == WIRE_AUTHORITIES) snprintf(w->said, WIRE_SAID, "%s", w->all);
        return w->who;
    }
    return NULL;
}
static void apple_wait(long ms) { lib_multi_poll(multi, NULL, 0, (int)ms, NULL); }
static void apple_wake(void) { lib_multi_wakeup(multi); }
// It waits with select(), which knows no file from 1024 on.
const Net monodons_apple_net = {apple_load, FD_SETSIZE, apple_boot, apple_start, apple_stop, apple_status, apple_leads, apple_turn, apple_ended, apple_wait, apple_wake, NULL, NULL};
#endif
