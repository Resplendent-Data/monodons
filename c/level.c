// Everything else here is compiled for processors with AVX2 (x86-64-v3). On an older one the first such
// instruction would end the process without a word, so this looks before anything else runs and says what is missing. Python
// is told by python/monodons/_lib.py, which looks before it loads the library.
#if defined(__x86_64__) && defined(__linux__)
#include <stdint.h>
#include <sys/syscall.h>
#define OLD __attribute__((target("arch=x86-64"), noinline))

OLD static void cpuid(uint32_t leaf, uint32_t r[4]) {
    __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(0));
}
OLD static long call3(long n, long a, long b, long c) {
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory");
    return r;
}
OLD static void say(const char *s) {
    long n = 0;
    while (s[n]) n++;
    call3(SYS_write, 2, (long)s, n);
}
__attribute__((constructor(101))) OLD static void look(void) {
    // LZCNT is not asked for: all that have AVX2 have it, and Rosetta runs it but does not say so.
    static const struct { const char *name; uint8_t leaf, reg, bit; } need[] = {
        {"fma ", 1, 2, 12}, {"movbe ", 1, 2, 22}, {"popcnt ", 1, 2, 23}, {"avx ", 1, 2, 28}, {"f16c ", 1, 2, 29},
        {"bmi1 ", 7, 1, 3}, {"avx2 ", 7, 1, 5}, {"bmi2 ", 7, 1, 8}};
    uint32_t most[4], r[3][4] = {{0}};
    cpuid(0, most);
    if (most[0] >= 1) cpuid(1, r[1]);
    if (most[0] >= 7) cpuid(7, r[2]);
    // The system has to keep the wide registers too when it switches threads.
    uint32_t kept = 0, high;
    if (r[1][2] >> 27 & 1) __asm__ volatile("xgetbv" : "=a"(kept), "=d"(high) : "c"(0));
    int bad = 0;
    for (unsigned i = 0; i < sizeof need / sizeof *need; i++) {
        uint32_t *x = r[need[i].leaf == 7 ? 2 : need[i].leaf];
        int wide = need[i].name[0] == 'a' || need[i].name[0] == 'f';
        if ((x[need[i].reg] >> need[i].bit & 1) && (!wide || (kept & 6) == 6)) continue;
        if (!bad) say("Monodons needs a processor with AVX2 (x86-64-v3: Intel since 2013, AMD since 2015). This one lacks: ");
        say(need[i].name);
        bad = 1;
    }
    if (!bad) return;
    say("\n");
    call3(SYS_exit_group, 1, 0, 0);
}
#else
typedef int nothing_to_look_for;
#endif
