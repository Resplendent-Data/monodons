// How `web.c` gets one answer from one address. There are two ways: one of our own (`wire.c`), which needs OpenSSL for TLS and nothing else, and
// the libcurl that is a part of macOS (`apple.c`), where OpenSSL is not. All but `wake` is for one thread, the one that `web.c` has for this.
#ifndef MONODONS_WIRE_H
#define MONODONS_WIRE_H
#include <pthread.h>
#include <stddef.h>

enum { WIRE_SAID = 256 };
// How it ended.
enum {
    WIRE_FINE, WIRE_ADDRESS, WIRE_SCHEME, WIRE_HOST, WIRE_CONNECT, WIRE_LATE, WIRE_NOTHING, WIRE_SHORT, WIRE_SEND, WIRE_RECEIVE,
    WIRE_STOPPED,                        // whoever takes the answer wants no more of it
    WIRE_ODD,                            // this is no HTTP
    WIRE_TLS, WIRE_CERTIFICATE, WIRE_AUTHORITIES, WIRE_NO_TLS, WIRE_PROXY
};
typedef struct Wire Wire;
// Texts are only looked at until `start` returns, but for `said`.
typedef struct Ask {
    const char *url, *range;             // what to get; which bytes, or NULL for all
    const char *lines;                   // further lines of the request, each with \r\n
    const char *ca;                      // a file with the certificates to trust, or "" for those of the system
    const char *proxy, *proxy_user;      // "" for what the environment says
    const char *beside;                  // which hosts are asked without that, beside those that the environment names
    int as_is;                           // the path goes out with its . and .. segments
    int fresh;                           // over a new connection
    int patience;                        // how many ms connecting may take
    void *who;                           // for the calls below
    char *said;                          // WIRE_SAID bytes for what else is to be said of an error; never a part of the address
} Ask;
// What is done with the answer. Each may be called often, and says 0 to end it.
typedef struct Taker {
    void (*head)(void *who, const char *line, size_t n);
    int (*body)(void *who, const char *b, size_t n);
    // Where the next bytes of the body go, if they may go there without a stop in between, and how many of them; then how many came.
    char *(*room)(void *who, size_t *n);
    int (*came)(void *who, size_t n, int more);
} Taker;
typedef struct Net {
    const char *(*load)(void);           // NULL, or what is missing
    int files;                           // the first number of an open file that it cannot wait for, or 0
    void (*boot)(const Taker *t, int kept, int most);   // in a new process: how many connections are kept for later, and how many there may be
    Wire *(*start)(const Ask *a);
    void (*stop)(Wire *w);               // forgets it, whether it has ended or not
    long (*status)(Wire *w);
    char *(*leads)(Wire *w);             // where the server sends us instead, to be freed, or NULL
    void (*turn)(void);                  // does what can be done without waiting
    void *(*ended)(int *how);            // the next one that has ended, which has to be stopped then, or NULL
    void (*wait)(long ms);
    void (*wake)(void);                  // ends that; from any thread
    pthread_mutex_t *busy;               // held while a fork would leave something half done, or NULL
    void (*forked)(void);                // what a child does at once, or NULL
} Net;
extern const Net monodons_own_net, monodons_apple_net;
#endif
