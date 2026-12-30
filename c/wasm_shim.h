// Minimal freestanding C declarations for wasm32-unknown-unknown.
// Blood's wasm32 runtime provides malloc/free/calloc/realloc and string/memory primitives.
#pragma once
#include <stddef.h>
#include <stdint.h>

void *malloc(size_t n);
void *calloc(size_t count, size_t size);
void *realloc(void *p, size_t n);
void free(void *p);
void *memcpy(void *dst, const void *src, size_t n);
void *memmove(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);
int memcmp(const void *a, const void *b, size_t n);
void *memchr(const void *s, int c, size_t n);
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);
