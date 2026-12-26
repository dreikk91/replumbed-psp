#pragma once
#include <stdarg.h>
#include <stddef.h>
extern "C" int vsnprintf(char *to, size_t size, const char *format, va_list args);
extern "C" int vsprintf(char *to, const char *format, va_list args);
extern "C" int snprintf(char *to, size_t size, const char *format, ...);
extern "C" int sscanf(const char *text, const char *format, ...);
