#pragma once
float floorf(float); float ceilf(float); float rintf(float); float sqrtf(float); float fabsf(float); double sqrt(double); double fabs(double);
static inline unsigned rt_fbits_(float f) { union { float f; unsigned i; } u; u.f = f; return u.i & 0x7fffffffu; }
#define isnan(f) (rt_fbits_(f) > 0x7f800000u)
#define isinf(f) (rt_fbits_(f) == 0x7f800000u)
