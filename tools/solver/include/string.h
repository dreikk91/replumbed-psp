#pragma once
#include <stddef.h>
extern "C" void *memcpy(void *to, const void *from, size_t size);
extern "C" void *memmove(void *to, const void *from, size_t size);
extern "C" void *memset(void *to, int value, size_t size);
extern "C" int memcmp(const void *a, const void *b, size_t size);
extern "C" size_t strlen(const char *text);
extern "C" int strcmp(const char *a, const char *b);
extern "C" int strncmp(const char *a, const char *b, size_t size);
extern "C" char *strchr(const char *text, int c);
extern "C" char *strncpy(char *to, const char *from, size_t size);
