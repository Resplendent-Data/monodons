#ifndef __wasm__
// Room for deep recursion. Parsing, binding and working out a nested expression all go down one level at a time, and nobody
// knows how much is left of the caller's stack. So statements run on a stack of their own, on the same thread, and Blood's
// workers get larger ones. Only the pages that are touched take memory.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#define OWN __attribute__((visibility("hidden")))

enum { GUARD = 1 << 16, KEPT = 1 << 20, MARK = 4096 };
static const size_t ROOM = (size_t)512 << 20, WORKER = (size_t)256 << 20;

// The runtime gives its workers 8 MB. The linker looks here first.
OWN int pthread_attr_setstacksize(pthread_attr_t *a, size_t n) {
    static int (*sys)(pthread_attr_t *, size_t);
    if (!sys) sys = (int (*)(pthread_attr_t *, size_t))dlsym(RTLD_NEXT, "pthread_attr_setstacksize");
    return sys(a, n < WORKER ? WORKER : n);
}

static _Thread_local char *mine;   // this thread's stack, kept until the thread ends
static _Thread_local int on;
static pthread_key_t key;
static pthread_once_t once = PTHREAD_ONCE_INIT;
static void gone(void *p) { munmap(p, ROOM); }
static void make_key(void) { pthread_key_create(&key, gone); }
static char *stack(void) {
    if (mine) return mine;
    pthread_once(&once, make_key);
    int how = MAP_PRIVATE | MAP_ANON | MAP_NORESERVE;
    char *p = mmap(NULL, ROOM, PROT_READ | PROT_WRITE, how, -1, 0);
    if (p == MAP_FAILED) return NULL;
    mprotect(p, GUARD, PROT_NONE);
#ifdef MADV_NOHUGEPAGE
    madvise(p, ROOM, MADV_NOHUGEPAGE);
#endif
    pthread_setspecific(key, p);
    return mine = p;
}

typedef struct { uint32_t what; uint64_t conn, n; const uint8_t *a, *b; size_t an, bn; int32_t ret; } Call;
extern int32_t monodons_on_deep(uint32_t what, uint64_t conn, const uint8_t *a, size_t an, const uint8_t *b, size_t bn, uint64_t n);
// Only the library's own runtime has this; the command line program is linked without it.
#ifdef __linux__
__attribute__((weak))
#endif
extern const char *blood_last_trap_msg(void);
void monodons_say(const uint8_t *p, size_t n);
static void go(Call *c) {
    c->ret = monodons_on_deep(c->what, c->conn, c->a, c->an, c->b, c->bn, c->n);
    if (c->ret) return;
    // A fault, which the call around this one knows nothing of.
    const char *why = blood_last_trap_msg ? blood_last_trap_msg() : 0;
    if (why) monodons_say((const uint8_t *)why, strlen(why));
}

// Calls `monodons_on_deep` with the same arguments on this thread's large stack.
int32_t monodons_deep_call(uint32_t what, uint64_t conn, const uint8_t *a, size_t an, const uint8_t *b, size_t bn, uint64_t n) {
    Call c = {what, conn, n, a, b, an, bn, 0};
    char *p = on ? NULL : stack();
    if (!p) { go(&c); return c.ret; }
    on = 1;
    void *top = p + ROOM;
#if defined(__aarch64__)
    register void *x0 __asm__("x0") = &c;
    register void *x1 __asm__("x1") = top;
    register void *x2 __asm__("x2") = (void *)go;
    __asm__ volatile("mov x19, sp\n\tmov sp, x1\n\tblr x2\n\tmov sp, x19"
        : "+r"(x0), "+r"(x1), "+r"(x2) :: "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x19", "x30", "memory", "cc",
          "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8", "v9", "v10", "v11", "v12", "v13", "v14", "v15", "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23", "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31");
#elif defined(__x86_64__)
    register void *rdi __asm__("rdi") = &c;
    register void *rsi __asm__("rsi") = top;
    register void *rax __asm__("rax") = (void *)go;
    __asm__ volatile("movq %%rsp, %%rbx\n\tmovq %%rsi, %%rsp\n\tcallq *%%rax\n\tmovq %%rbx, %%rsp"
        : "+r"(rdi), "+r"(rsi), "+r"(rax) :: "rbx", "rcx", "rdx", "r8", "r9", "r10", "r11", "memory", "cc",
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
#else
    go(&c);
#endif
    on = 0;
    return c.ret;
}
// Gives back what a deep statement touched, once it is over. Few get as far as the bytes looked at here, which are 0 until then.
// Asking the system which pages are in use costs more, and it goes on naming those it was given back but did not need yet.
void monodons_deep_ease(void) {
    if (!mine || on) return;
    size_t most = ROOM - KEPT;
    uint64_t *mark = (uint64_t *)(void *)(mine + most), any = 0;
    for (size_t i = 0; i < MARK / sizeof *mark; i++) any |= mark[i];
    if (!any) return;
    memset(mark, 0, MARK);
#ifdef __APPLE__
    madvise(mine + GUARD, most - GUARD, MADV_FREE);
#else
    madvise(mine + GUARD, most - GUARD, MADV_DONTNEED);
#endif
}
#endif
