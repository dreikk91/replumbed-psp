#pragma once
#include <stddef.h>
extern "C" void *malloc(size_t size);
extern "C" void *calloc(size_t count, size_t size);
extern "C" void free(void *block);
extern "C" int atoi(const char *text);
extern "C" unsigned long strtoul(const char *text, char **end, int base);
