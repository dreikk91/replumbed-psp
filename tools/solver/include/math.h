#pragma once
static inline float sqrtf(float x) { return __builtin_elementwise_sqrt(x); }
extern "C" float sinf(float x);
extern "C" float cosf(float x);
extern "C" float atan2f(float y, float x);
extern "C" float ceilf(float x);
