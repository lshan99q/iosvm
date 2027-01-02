/* SPDX-License-Identifier: MIT */
/* Minimal freestanding runtime stubs for vec.cpp inside the Ring-0 monitor. */
#include <stddef.h>

/* gcc x86 __cpu_model layout: feature words at byte offsets 0x0c (word 3) and 0x10.
 * Report ssse3(bit6), sse4.2(bit8), aes(bit18), pclmul(bit19) so vec.cpp takes its
 * real SIMD fast paths inside the Ring-0 monitor (identical to the host VMX CPU). */
int __cpu_model[8] = {0, 0, 0, (1 << 6) | (1 << 8) | (1 << 18) | (1 << 19), 0, 0, 0, 0};

int __cxa_guard_acquire(long long *g)
{
    volatile unsigned char *b = (volatile unsigned char *)g;
    for (;;) {
        unsigned char cur = __atomic_load_n(b, __ATOMIC_ACQUIRE);
        if (cur == 1) return 0;
        if (cur == 0) {
            unsigned char exp = 0;
            if (__atomic_compare_exchange_n(b, &exp, 2, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                return 1;
        }
        __asm__ volatile("pause");
    }
}
void __cxa_guard_release(long long *g)
{
    __atomic_store_n((volatile unsigned char *)g, (unsigned char)1, __ATOMIC_RELEASE);
}
void __cxa_guard_abort(long long *g)
{
    __atomic_store_n((volatile unsigned char *)g, (unsigned char)0, __ATOMIC_RELEASE);
}

char *getenv(const char *name) { (void)name; return 0; }

void *memcpy(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
    return dst;
}
void *memmove(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    if (d < s) { for (size_t i = 0; i < n; i++) d[i] = s[i]; }
    else { for (size_t i = n; i > 0; i--) d[i - 1] = s[i - 1]; }
    return dst;
}
void *memset(void *dst, int c, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    for (size_t i = 0; i < n; i++) d[i] = (unsigned char)c;
    return dst;
}
int memcmp(const void *a, const void *b, size_t n)
{
    const unsigned char *x = (const unsigned char *)a;
    const unsigned char *y = (const unsigned char *)b;
    for (size_t i = 0; i < n; i++) { if (x[i] != y[i]) return (int)x[i] - (int)y[i]; }
    return 0;
}
int strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}
size_t strlen(const char *s)
{
    size_t n = 0; while (s[n]) n++; return n;
}
