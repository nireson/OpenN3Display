/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Host test for n3_iq_dc.h, built and run by tests/test_iq_dc.py: once as it is (plain C path) and once with
 * -DN3_DC_NEON (NEON path on a plain-C model of the intrinsics, test_neon_emul.h plus the half precision ones below).
 * Both print the same digest, so the two paths give the same bytes. Synthetic signals only; "error" is the distance to
 * the FM bytes of the same carrier without DC, noise or rounding, in int8 codes after a 1.8 MHz moving average.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#if defined(N3_DC_NEON) && !defined(__aarch64__)
#include "test_neon_emul.h"
static float n3e_h(double x);    /* rounds to half precision, below */
typedef float float16_t;         /* always holds a half precision value */
typedef struct { float16_t v[8]; } float16x8_t;
typedef struct { uint8_t v[8]; } uint8x8_t;
typedef struct { uint8_t v[16]; } uint8x16_t;
typedef struct { int8x8_t val[2]; } int8x8x2_t;
typedef struct { int8x8_t val[4]; } int8x8x4_t;
typedef struct { int8x16_t val[4]; } int8x16x4_t;
#define L8(e)  for (int i = 0; i < 8; i++) r.v[i] = (e); return r
#define L16(e) for (int i = 0; i < 16; i++) r.v[i] = (e); return r
/* half precision: one rounding per instruction, also for the fused ones (double holds a + b c exactly) */
static inline float16x8_t vdupq_n_f16(float x) { float16x8_t r; L8(n3e_h(x)); }
static inline float16x8_t vld1q_f16(const float16_t *p) { float16x8_t r; L8(n3e_h(p[i])); }
static inline void vst1q_f16(float16_t *p, float16x8_t a) { for (int i = 0; i < 8; i++) p[i] = a.v[i]; }
static inline float16x8_t vcvtq_f16_s16(int16x8_t a) { float16x8_t r; L8(n3e_h(a.v[i])); }
static inline float16x8_t vaddq_f16(float16x8_t a, float16x8_t b) { float16x8_t r; L8(n3e_h((double)a.v[i] + b.v[i])); }
static inline float16x8_t vsubq_f16(float16x8_t a, float16x8_t b) { float16x8_t r; L8(n3e_h((double)a.v[i] - b.v[i])); }
static inline float16x8_t vmulq_f16(float16x8_t a, float16x8_t b) { float16x8_t r; L8(n3e_h((double)a.v[i] * b.v[i])); }
static inline float16x8_t vdivq_f16(float16x8_t a, float16x8_t b) { float16x8_t r; L8(n3e_h((double)a.v[i] / b.v[i])); }
static inline float16x8_t vfmaq_f16(float16x8_t a, float16x8_t b, float16x8_t c)
{ float16x8_t r; L8(n3e_h((double)a.v[i] + (double)b.v[i] * c.v[i])); }
static inline float16x8_t vfmsq_f16(float16x8_t a, float16x8_t b, float16x8_t c)
{ float16x8_t r; L8(n3e_h((double)a.v[i] - (double)b.v[i] * c.v[i])); }
#define vdupq_laneq_f16(a, n)       vdupq_n_f16((a).v[n])
#define vmulq_laneq_f16(a, b, n)    vmulq_f16((a), vdupq_laneq_f16(b, n))
#define vfmaq_laneq_f16(a, b, c, n) vfmaq_f16((a), (b), vdupq_laneq_f16(c, n))
static inline float16x8_t vabsq_f16(float16x8_t a) { float16x8_t r; L8(fabsf(a.v[i])); }
static inline float16x8_t vmaxq_f16(float16x8_t a, float16x8_t b) { float16x8_t r; L8(a.v[i] > b.v[i] ? a.v[i] : b.v[i]); }
static inline float16x8_t vminq_f16(float16x8_t a, float16x8_t b) { float16x8_t r; L8(a.v[i] < b.v[i] ? a.v[i] : b.v[i]); }
static inline uint16x8_t vcltq_f16(float16x8_t a, float16x8_t b) { uint16x8_t r; L8(a.v[i] < b.v[i] ? 0xffffu : 0u); }
static inline uint16x8_t vcgtq_f16(float16x8_t a, float16x8_t b) { uint16x8_t r; L8(a.v[i] > b.v[i] ? 0xffffu : 0u); }
static inline uint16x8_t vcltzq_f16(float16x8_t a) { uint16x8_t r; L8(a.v[i] < 0.0f ? 0xffffu : 0u); }
static inline float16x8_t vbslq_f16(uint16x8_t m, float16x8_t a, float16x8_t b) { float16x8_t r; L8(m.v[i] ? a.v[i] : b.v[i]); }
static inline int16x8_t vcvtnq_s16_f16(float16x8_t a) { int16x8_t r; L8((int16_t)nearbyintf(a.v[i])); }
static inline float16x8_t n3e_extf(float16x8_t a, float16x8_t b, int n) { float16x8_t r; L8(i + n < 8 ? a.v[i + n] : b.v[i + n - 8]); }
#define vextq_f16(a, b, n) n3e_extf((a), (b), (n))
/* integers */
static inline int8x16_t vld1q_s8(const int8_t *p) { int8x16_t r; L16(p[i]); }
static inline int8x8_t vget_low_s8(int8x16_t a) { int8x8_t r; L8(a.v[i]); }
static inline int8x8_t n3e_high_s8(int8x16_t a) { int8x8_t r; L8(a.v[8 + i]); }
static inline int16x8_t vmovl_high_s8(int8x16_t a) { return vmovl_s8(n3e_high_s8(a)); }
static inline int8x16x4_t vld4q_s8(const int8_t *p)
{ int8x16x4_t r; for (int i = 0; i < 64; i++) r.val[i & 3].v[i >> 2] = p[i]; return r; }
static inline int8x8x4_t vld4_s8(const int8_t *p)
{ int8x8x4_t r; for (int i = 0; i < 32; i++) r.val[i & 3].v[i >> 2] = p[i]; return r; }
static inline int16x8_t vmull_s8(int8x8_t a, int8x8_t b) { int16x8_t r; L8((int16_t)(a.v[i] * b.v[i])); }
static inline int16x8_t vmlal_s8(int16x8_t c, int8x8_t a, int8x8_t b) { int16x8_t r; L8((int16_t)(uint16_t)(c.v[i] + a.v[i] * b.v[i])); }
static inline int16x8_t vmull_high_s8(int8x16_t a, int8x16_t b) { return vmull_s8(n3e_high_s8(a), n3e_high_s8(b)); }
static inline int16x8_t vmlal_high_s8(int16x8_t c, int8x16_t a, int8x16_t b) { return vmlal_s8(c, n3e_high_s8(a), n3e_high_s8(b)); }
static inline int16x8_t vsubl_s8(int8x8_t a, int8x8_t b) { int16x8_t r; L8((int16_t)(a.v[i] - b.v[i])); }
static inline int16x8_t vsubl_high_s8(int8x16_t a, int8x16_t b) { return vsubl_s8(n3e_high_s8(a), n3e_high_s8(b)); }
static inline uint16x8_t vhsubq_u16(uint16x8_t a, uint16x8_t b) { uint16x8_t r; L8((uint16_t)(((int32_t)a.v[i] - (int32_t)b.v[i]) >> 1)); }
static inline int16x8_t vreinterpretq_s16_u16(uint16x8_t a) { int16x8_t r; L8((int16_t)a.v[i]); }
static inline int16x8_t veorq_s16(int16x8_t a, int16x8_t b) { int16x8_t r; L8((int16_t)(a.v[i] ^ b.v[i])); }
static inline int16x8_t vsubq_s16(int16x8_t a, int16x8_t b) { int16x8_t r; L8((int16_t)(a.v[i] - b.v[i])); }
static inline int8x8_t vqmovn_s16(int16x8_t a) { int8x8_t r; L8((int8_t)(a.v[i] > 127 ? 127 : a.v[i] < -128 ? -128 : a.v[i])); }
static inline int8x16_t vcombine_s8(int8x8_t a, int8x8_t b) { int8x16_t r; L16(i < 8 ? a.v[i] : b.v[i - 8]); }
static inline uint8x8_t vmovn_u16(uint16x8_t a) { uint8x8_t r; L8((uint8_t)a.v[i]); }
static inline uint8x16_t vcombine_u8(uint8x8_t a, uint8x8_t b) { uint8x16_t r; L16(i < 8 ? a.v[i] : b.v[i - 8]); }
static inline uint8x16_t vdupq_n_u8(uint8_t s) { uint8x16_t r; L16(s); }
static inline uint8x16_t vorrq_u8(uint8x16_t a, uint8x16_t b) { uint8x16_t r; L16((uint8_t)(a.v[i] | b.v[i])); }
static inline void vst1q_u8(uint8_t *p, uint8x16_t a) { for (int i = 0; i < 16; i++) p[i] = a.v[i]; }
static inline uint8_t vmaxvq_u8(uint8x16_t a) { uint8_t m = 0; for (int i = 0; i < 16; i++) if (a.v[i] > m) m = a.v[i]; return m; }
static inline uint8x16_t vld1q_u8(const uint8_t *p) { uint8x16_t r; L16(p[i]); }
static inline int8x16_t vdupq_n_s8(int8_t s) { int8x16_t r; L16(s); }
#define vdupq_laneq_s8(a, n) vdupq_n_s8((a).v[n])
static inline uint8x16_t vbicq_u8(uint8x16_t a, uint8x16_t b) { uint8x16_t r; L16((uint8_t)(a.v[i] & ~b.v[i])); }
static inline uint8x16_t vmaxq_u8(uint8x16_t a, uint8x16_t b) { uint8x16_t r; L16(a.v[i] > b.v[i] ? a.v[i] : b.v[i]); }
static inline uint8x16_t vsubq_u8(uint8x16_t a, uint8x16_t b) { uint8x16_t r; L16((uint8_t)(a.v[i] - b.v[i])); }
static inline uint8x16_t vceqq_u8(uint8x16_t a, uint8x16_t b) { uint8x16_t r; L16(a.v[i] == b.v[i] ? 0xffu : 0u); }
static inline uint8x16_t n3e_extu(uint8x16_t a, uint8x16_t b, int n) { uint8x16_t r; L16(i + n < 16 ? a.v[i + n] : b.v[i + n - 16]); }
#define vextq_u8(a, b, n) n3e_extu((a), (b), (n))
static inline int8x16_t vbslq_s8(uint8x16_t m, int8x16_t a, int8x16_t b) { int8x16_t r; L16((int8_t)((m.v[i] & (uint8_t)a.v[i]) | (~m.v[i] & (uint8_t)b.v[i]))); }
static inline int8x16_t vqtbl1q_s8(int8x16_t t, uint8x16_t x) { int8x16_t r; L16(x.v[i] < 16u ? t.v[x.v[i]] : 0); }
static inline uint32x4_t vaddq_u32(uint32x4_t a, uint32x4_t b) { uint32x4_t r; for (int i = 0; i < 4; i++) r.v[i] = a.v[i] + b.v[i]; return r; }
static inline int32_t vaddvq_s32(int32x4_t a) { return (int32_t)((uint32_t)a.v[0] + (uint32_t)a.v[1] + (uint32_t)a.v[2] + (uint32_t)a.v[3]); }
static inline uint64_t vaddlvq_u32(uint32x4_t a) { return (uint64_t)a.v[0] + a.v[1] + a.v[2] + a.v[3]; }
static inline uint32_t vaddlvq_u16(uint16x8_t a) { uint32_t s = 0; for (int i = 0; i < 8; i++) s += a.v[i]; return s; }
/* four vectors at once, and moves between the vectors of a set */
typedef struct { float16x8_t val[4]; } float16x8x4_t;
typedef struct { float v[4]; } float32x4_t;
#define L4(e)  for (int i = 0; i < 4; i++) r.v[i] = (e); return r
static inline float16x8x4_t vld4q_f16(const float16_t *p)
{ float16x8x4_t r; for (int i = 0; i < 32; i++) r.val[i & 3].v[i >> 2] = p[i]; return r; }
static inline float16x8x4_t n3e_ld4l(const float16_t *p, float16x8x4_t r, int n) { for (int i = 0; i < 4; i++) r.val[i].v[n] = p[i]; return r; }
static inline void n3e_st4l(float16_t *p, float16x8x4_t a, int n) { for (int i = 0; i < 4; i++) p[i] = a.val[i].v[n]; }
#define vld4q_lane_f16(p, a, n) n3e_ld4l((p), (a), (n))
#define vst4q_lane_f16(p, a, n) n3e_st4l((p), (a), (n))
#define vfmsq_laneq_f16(a, b, c, n) vfmsq_f16((a), (b), vdupq_laneq_f16(c, n))
#define vgetq_lane_f16(a, n)        ((a).v[n])
static inline float16x8_t vabdq_f16(float16x8_t a, float16x8_t b) { float16x8_t r; L8(fabsf(n3e_h((double)a.v[i] - b.v[i]))); }
static inline float vminvq_f16(float16x8_t a) { float m = a.v[0]; for (int i = 1; i < 8; i++) if (a.v[i] < m) m = a.v[i]; return m; }
static inline float16x8_t vreinterpretq_f16_u16(uint16x8_t a)   /* zero and normal values */
{ float16x8_t r; L8(a.v[i] & 0x7fffu ? ldexpf((float)(1024 + (a.v[i] & 1023)), (a.v[i] >> 10 & 31) - 25) * (a.v[i] >> 15 ? -1.0f : 1.0f) : 0.0f); }
static inline uint16x8_t vminq_u16(uint16x8_t a, uint16x8_t b) { uint16x8_t r; L8(a.v[i] < b.v[i] ? a.v[i] : b.v[i]); }
static inline int8x16_t vreinterpretq_s8_s16(int16x8_t a) { int8x16_t r; memcpy(&r, &a, 16); return r; }
static inline int8x16_t vreinterpretq_s8_u16(uint16x8_t a) { int8x16_t r; memcpy(&r, &a, 16); return r; }
static inline uint8x16_t vreinterpretq_u8_u16(uint16x8_t a) { uint8x16_t r; memcpy(&r, &a, 16); return r; }
static inline uint8x16_t vreinterpretq_u8_s8(int8x16_t a) { uint8x16_t r; memcpy(&r, &a, 16); return r; }
static inline int8x16_t vtrn1q_s8(int8x16_t a, int8x16_t b) { int8x16_t r; L16(i & 1 ? b.v[i - 1] : a.v[i]); }
static inline uint8x16_t vtrn1q_u8(uint8x16_t a, uint8x16_t b) { uint8x16_t r; L16(i & 1 ? b.v[i - 1] : a.v[i]); }
static inline uint8x16_t vzip1q_u8(uint8x16_t a, uint8x16_t b) { uint8x16_t r; L16(i & 1 ? b.v[i / 2] : a.v[i / 2]); }
static inline uint8x16_t vzip2q_u8(uint8x16_t a, uint8x16_t b) { uint8x16_t r; L16(i & 1 ? b.v[8 + i / 2] : a.v[8 + i / 2]); }
static inline int8x8_t vuzp1_s8(int8x8_t a, int8x8_t b) { int8x8_t r; L8(i < 4 ? a.v[2 * i] : b.v[2 * i - 8]); }
static inline int8x16_t vnegq_s8(int8x16_t a) { int8x16_t r; L16((int8_t)(uint8_t)-a.v[i]); }
static inline int8x16_t vqnegq_s8(int8x16_t a) { int8x16_t r; L16((int8_t)(a.v[i] == -128 ? 127 : -a.v[i])); }
static inline void vst2q_s8(int8_t *p, int8x16x2_t a) { for (int i = 0; i < 32; i++) p[i] = a.val[i & 1].v[i >> 1]; }
static inline int8x16_t n3e_exts(int8x16_t a, int8x16_t b, int n) { int8x16_t r; L16(i + n < 16 ? a.v[i + n] : b.v[i + n - 16]); }
#define vextq_s8(a, b, n)    n3e_exts((a), (b), (n))
#define vdupq_lane_s8(a, n)  vdupq_n_s8((a).v[n])
static inline int16x8_t vpaddlq_s8(int8x16_t a) { int16x8_t r; L8((int16_t)(a.v[2 * i] + a.v[2 * i + 1])); }
static inline int32x4_t vpaddlq_s16(int16x8_t a) { int32x4_t r; L4(a.v[2 * i] + a.v[2 * i + 1]); }
static inline uint32x4_t vpaddlq_u16(uint16x8_t a) { uint32x4_t r; L4((uint32_t)a.v[2 * i] + a.v[2 * i + 1]); }
static inline int32x4_t vpaddq_s32(int32x4_t a, int32x4_t b)
{ int32x4_t r; L4((int32_t)(i < 2 ? (uint32_t)a.v[2 * i] + (uint32_t)a.v[2 * i + 1] : (uint32_t)b.v[2 * i - 4] + (uint32_t)b.v[2 * i - 3])); }
static inline uint32x4_t vpaddq_u32(uint32x4_t a, uint32x4_t b) { uint32x4_t r; L4(i < 2 ? a.v[2 * i] + a.v[2 * i + 1] : b.v[2 * i - 4] + b.v[2 * i - 3]); }
static inline float32x4_t vcvtq_f32_s32(int32x4_t a) { float32x4_t r; L4((float)a.v[i]); }
static inline float32x4_t vmulq_n_f32(float32x4_t a, float s) { float32x4_t r; L4(a.v[i] * s); }
#define vst1q_lane_f32(p, a, n) ((void)(*(p) = (a).v[n]))
static inline int16_t vaddlvq_s8(int8x16_t a) { int s = 0; for (int i = 0; i < 16; i++) s += a.v[i]; return (int16_t)s; }
#endif

#include "n3_iq_dc.h"
#include "n3_iq_demod.h"

#if defined(N3_DC_NEON) && !defined(__aarch64__)
/* written apart from n3_dc_rnd16() on purpose: scale to the half's last place and let the FPU round to nearest even */
static float n3e_h(double x)
{
    if (x == 0.0 || x != x || isinf(x)) return (float)x;
    int e;
    (void)frexp(x, &e);
    if (e < -13) e = -13;
    const double u = ldexp(1.0, e - 11), y = nearbyint(x / u) * u;
    return fabs(y) >= 65520.0 ? (float)copysign(INFINITY, x) : (float)y;
}
#endif

#define N 60000u
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); g_bad++; } } while (0)
static int g_bad;
static int8_t g_iq[2u * N], g_a[N + 1024u], g_b[N + 1024u], g_old[N];
static double g_ref[N];
static uint64_t g_hash = 1469598103934665603ull;
static uint32_t g_rng = 1u;

static uint32_t rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 17; g_rng ^= g_rng << 5; return g_rng; }
static double uni(void) { return (rnd() >> 8) / 16777216.0; }
static double gauss(void) { return sqrt(-2.0 * log(uni() + 1e-9)) * cos(6.283185307 * uni()); }
static void hash(const int8_t *p, uint32_t n) { for (uint32_t i = 0u; i < n; i++) g_hash = (g_hash ^ (uint8_t)p[i]) * 1099511628211ull; }

enum { PIC, GREY, PORCH };
/* FM video-like carrier: sync tips every 976 samples, then a moving picture, or a grey of frequency `grey` */
typedef struct { int kind; double grey, amp, noise, dcx, dcy; uint32_t steps, seed; double amp2; uint32_t amp_at;
                 double image, drift; } sig_t;
/* amp2: amplitude from sample amp_at on, the DC goes with it; image: share; drift: slow DC, share */
static uint32_t g_step_at[64];

static void make(const sig_t *g)
{
    double ph = 0.3, dx = g->dcx, dy = g->dcy;
    uint32_t k = 0u;
    g_rng = g->seed * 7919u + 1u;
    for (uint32_t i = 0u; i < g->steps; i++) g_step_at[i] = (i + 1u) * (N / (g->steps + 1u)) + rnd() % 900u;
    for (uint32_t i = 0u; i < N; i++) {
        const uint32_t h = i % 976u;
        double f = h < 72u ? -0.045 : h < 160u ? 0.0
                 : g->kind == GREY ? g->grey : 0.05 + 0.07 * sin(h * 0.021 + (i / 976u) * 0.3) + 0.03 * sin(h * 1.466);
        if (k < g->steps && i == g_step_at[k]) {
            const double r = (0.15 + 0.4 * uni()) * g->amp, t = 6.283185307 * uni();
            dx += r * cos(t); dy += r * sin(t);
            if (hypot(dx, dy) > 0.6 * g->amp) { dx *= -0.5; dy *= -0.5; }
            k++;
        }
        ph += 6.283185307 * f;
        g_ref[i] = 256.0 * f;
        const double a = g->amp_at && i >= g->amp_at ? g->amp2 : g->amp;
        const double s = a / g->amp, w = g->drift * g->amp * sin(i * 0.0015), im = g->image;
        const double x = floor(a * (cos(ph) + im * cos(ph)) + (dx + w) * s + g->noise * gauss());
        const double y = floor(a * (sin(ph) - im * sin(ph)) + (dy + w) * s + g->noise * gauss());
        g_iq[2u * i] = (int8_t)(x > 127 ? 127 : x < -128 ? -128 : x);
        g_iq[2u * i + 1u] = (int8_t)(y > 127 ? 127 : y < -128 ? -128 : y);
    }
}

static n3_iqdc_t g_st;
static int sane(const n3_iqdc_t *s)
{
    return fabsf(s->cx) <= 128.0f && fabsf(s->cy) <= 128.0f && s->v >= N3_DC_VMIN && s->v < 1e9f && s->rm >= 0.0f && s->rm < 1e6f
        && s->j.xx + s->j.yy < 1e13f && fabsf(s->aix) < 0.1f && fabsf(s->aiy) < 0.1f
        && isfinite((float)s->pi) && isfinite((float)s->pq) && isfinite(s->vo) && isfinite(s->evar);
}

/* split: 0 whole, else random pushes of up to `split` samples. Checks the promised counts on the way. */
static uint32_t run(const int8_t *iq, uint32_t n, uint32_t split, int8_t *out)
{
    static int8_t t[N + 1024u];
    uint32_t in = 0u, got = 0u;
    n3_iqdc_reset(&g_st);
    while (in < n) {
        uint32_t k = split ? rnd() % split + 1u : n;
        if (k > n - in) k = n - in;
        memset(t + k + N3_DC_HOLD_MAX, 0x5a, 16u);
        const uint32_t g = n3_iqdc_push(&g_st, iq + 2u * in, k, t);
        in += k;
        CHECK(g <= k + N3_DC_HOLD_MAX && t[k + N3_DC_HOLD_MAX] == 0x5a);
        memcpy(out + got, t, g);
        got += g;
        CHECK(n3_iqdc_pending(&g_st) == in - got && in - got < N3_DC_HOLD_MAX);
        if (g_bad > 20) exit(1);
    }
    got += n3_iqdc_flush(&g_st, out + got);
    CHECK(got == n && n3_iqdc_pending(&g_st) == 0u && n3_iqdc_flush(&g_st, out + got) == 0u);
    CHECK(sane(&g_st));
    return got;
}

/* rms error over [a, b), 8-sample means, output k belongs to input k - 4 */
static double err(const int8_t *fm, uint32_t a, uint32_t b)
{
    double s = 0.0;
    uint32_t c = 0u;
    for (uint32_t i = a < 16u ? 16u : a; i + 16u < b; i += 2u) {
        double e = 0.0;
        for (uint32_t k = 0u; k < 8u; k++) e += (double)fm[i + k + 4u] - g_ref[i + k];
        s += e * e / 64.0; c++;
    }
    return sqrt(s / c);
}
static double worst(const int8_t *fm, uint32_t a, uint32_t b)   /* worst line */
{
    double w = 0.0;
    for (uint32_t i = a; i + 976u <= b; i += 976u) { const double e = err(fm, i, i + 976u); if (e > w) w = e; }
    return w;
}
static void old_path(void)
{
    static n3_iq_demod_t d;
    n3_iq_demod_init(&d);
    n3_iq_demod_block(&d, g_iq, g_old, N);
}

static void test_steps_and_static_dc(void)
{
    const double amps[3] = { 70.0, 30.0, 12.0 };
    for (int a = 0; a < 3; a++) {
        const double A = amps[a];
        make(&(sig_t){ PIC, 0, A, 0.02 * A, 0, 0, 0, 5, 0, 0, 0, 0 });
        run(g_iq, N, 0u, g_a); hash(g_a, N);
        const double clean = err(g_a, 0u, N);
        old_path();
        const double was = err(g_old, 0u, N);
        CHECK(clean < was + 0.05);
        make(&(sig_t){ PIC, 0, A, 0.02 * A, 0.3 * A, -0.2 * A, 0, 5, 0, 0, 0, 0 });
        run(g_iq, N, 0u, g_a); hash(g_a, N); old_path();
        const double st = err(g_a, 1000u, N), sto = err(g_old, 1000u, N);
        make(&(sig_t){ PIC, 0, A, 0.02 * A, 0.1 * A, 0, 24, 5, 0, 0, 0, 0 });
        const uint32_t s0 = g_st.steps;
        run(g_iq, N, 0u, g_a); hash(g_a, N); old_path();
        const double sp = err(g_a, 0u, N), spo = err(g_old, 0u, N);
        printf("amp %.0f: error clean %.2f (old %.2f) static DC %.2f (%.2f) steps %.2f (%.2f), worst line %.2f, %u steps taken\n",
               A, clean, was, st, sto, sp, spo, worst(g_a, 976u, N), g_st.steps - s0);
        CHECK(st < clean * 1.1 + 0.05 && st < 0.4 * sto);
        CHECK(sp < clean * 1.1 + 0.05 && sp < 0.4 * spo && worst(g_a, 976u, N) < clean + 0.15);
        CHECK(g_st.steps - s0 >= 15u && g_st.steps - s0 <= 60u);
    }
}

/* A carrier that stands still says nothing about the DC: the centre must stay, and be found again at the next sync. */
static void test_flat_grey(void)
{
    const double gr[4] = { 0.0, 0.002, 0.05, 0.12 };
    for (int i = 0; i < 4; i++) for (uint32_t steps = 0u; steps <= 20u; steps += 20u) {
        make(&(sig_t){ GREY, gr[i], 60.0, 0.6, 14.0, 9.0, steps, 11u + (uint32_t)i, 0, 0, 0, 0 });
        run(g_iq, N, 0u, g_a); hash(g_a, N); old_path();
        const double e = err(g_a, 976u, N), w = worst(g_a, 976u, N), o = err(g_old, 976u, N);
        printf("grey %.3f, %u steps: error %.2f, worst line %.2f (old %.2f)\n", gr[i], steps, e, w, o);
        CHECK(e < (steps ? 0.45 : 0.3) && w < (steps ? 1.8 : 0.35));
        CHECK(e < o);
    }
}

/* A still carrier with DC steps: one block across the step is all there is to see, over many steps. */
static void test_grey_steps(void)
{
    double e = 0.0, w = 0.0;
    for (uint32_t s = 0u; s < 12u; s++) {
        make(&(sig_t){ GREY, 0.0, 60.0, 0.6, 14.0, 9.0, 30, 101u + s, 0, 0, 0, 0 });
        run(g_iq, N, 0u, g_a); hash(g_a, N);
        e += err(g_a, 976u, N) / 12.0; w += worst(g_a, 976u, N) / 12.0;
    }
    printf("still carrier, 30 steps: error %.3f, worst line %.2f\n", e, w);
    CHECK(e < 0.45 && w < 2.0);
}

/* Two DC steps 100 to 150 samples apart to opposite sides, as when the radio's DC steps just after the hook changed its
 * DC words: the second one needs its own place, not the one found for the first. Counted: pairs where 80 samples in a
 * row are off by more than 6 codes. */
static void test_step_pairs(void)
{
    double sum = 0.0;
    uint32_t bad = 0u, pairs = 0u;
    for (uint32_t s = 0u; s < 12u; s++) {
        make(&(sig_t){ PIC, 0, 28.0, 0.8, 0, 0, 0, 131u + s, 0, 0, 0, 0 });
        uint32_t at[39];
        for (uint32_t k = 0u; k < 39u; k++) {
            const double t = 6.283185307 * uni();
            const int x = (int)rint(14.0 * cos(t)), y = (int)rint(14.0 * sin(t));
            const uint32_t gap = 100u + rnd() % 51u;
            at[k] = 1472u * k + 500u + rnd() % 600u;
            for (uint32_t i = at[k]; i < at[k] + 800u; i++) {
                const int d = i < at[k] + gap ? 1 : -1;
                g_iq[2u * i] = (int8_t)(g_iq[2u * i] + d * x); g_iq[2u * i + 1u] = (int8_t)(g_iq[2u * i + 1u] + d * y);
            }
        }
        run(g_iq, N, 0u, g_a); hash(g_a, N);
        for (uint32_t k = 0u; k < 39u; k++, pairs++) {
            double e = 0.0;
            for (uint32_t a = at[k] - 64u; a < at[k] + 320u; a += 16u) { const double z = err(g_a, a, a + 80u); if (z > e) e = z; }
            sum += e; bad += e > 6.0;
        }
    }
    printf("step pairs: worst 80 samples %.2f on average, %u of %u above 6\n", sum / pairs, bad, pairs);
    CHECK(bad < 85u && sum / pairs < 4.6);
}

static void test_level_steps(void)
{
    const double lv[4][2] = { { 15.0, 60.0 }, { 60.0, 15.0 }, { 30.0, 60.0 }, { 60.0, 30.0 } };
    for (int i = 0; i < 4; i++) {
        make(&(sig_t){ PIC, 0, lv[i][0], 0.3, 0.25 * lv[i][0], 0.2 * lv[i][0], 0, 21u + (uint32_t)i, lv[i][1], 30011u, 0, 0 });
        run(g_iq, N, 0u, g_a); hash(g_a, N);
        const double at = err(g_a, 30011u - 100u, 30011u + 1200u), after = err(g_a, 30011u + 1200u, N);
        printf("level %.0f -> %.0f: error at the step %.2f, after it %.2f, radius %.1f\n", lv[i][0], lv[i][1], at, after, sqrt(g_st.rm));
        CHECK(at < 0.25 && after < 0.25);
        CHECK(sqrt(g_st.rm) > 0.8 * lv[i][1] && sqrt(g_st.rm) < 1.25 * lv[i][1]);
    }
}

/* The click hold as in n3_iq_demod.h: where the carrier is gone for a moment the output stays at the last good value,
 * and after a drop of 21 dB the level of the hold goes down with 1 ms like the old one's. */
static void test_click_hold(void)
{
    make(&(sig_t){ GREY, 0.05, 50.0, 0.4, 0, 0, 0, 71, 0, 0, 0, 0 });
    uint32_t held = 0u, holes = 0u;
    for (uint32_t p = 5000u; p + 100u < N; p += 976u * 3u, holes++)
        for (uint32_t i = 0u; i < 30u; i++) { g_iq[2u * (p + i)] = (int8_t)(rnd() % 4u) - 2; g_iq[2u * (p + i) + 1u] = (int8_t)(rnd() % 4u) - 2; }
    run(g_iq, N, 0u, g_a); hash(g_a, N);
    /* output k is centred on sample k - 4 and the filter reaches 4 to each side */
    for (uint32_t p = 5000u; p + 100u < N; p += 976u * 3u) for (uint32_t i = 10u; i < 30u; i++) held += g_a[p + i] == g_a[p + 9u];
    double e = 0.0, o = 0.0;
    for (uint32_t s = 0u; s < 6u; s++) {
        make(&(sig_t){ PIC, 0, 50.0, 1.6, 0, 0, 0, 71u + s, 4.5, 30011u, 0, 0 });
        run(g_iq, N, 0u, g_a); hash(g_a, N); old_path();
        e += err(g_a, 30200u, 40000u) / 6.0; o += err(g_old, 30200u, 40000u) / 6.0;
    }
    printf("hold: %u of %u samples, 21 dB drop: error %.2f (old %.2f)\n", held, 20u * holes, e, o);
    CHECK(held == 20u * holes);
    CHECK(e < 1.1 * o);
}

/* I/Q imbalance and a DC that wanders without steps */
static void test_image_and_drift(void)
{
    double e[2] = { 0, 0 }, o[2] = { 0, 0 };
    for (uint32_t s = 0u; s < 3u; s++) for (int k = 0; k < 2; k++) {
        make(&(sig_t){ PIC, 0, 60.0, 0.6, 0, 0, 0, 81u + s, 0, 0, k ? 0.0 : 0.04, k ? 0.1 : 0.0 });
        run(g_iq, N, 0u, g_a); hash(g_a, N); old_path();
        e[k] += err(g_a, 30000u, N) / 3.0; o[k] += err(g_old, 30000u, N) / 3.0;
    }
    printf("image 4 %%: error %.2f (old %.2f), wandering DC: %.2f (old %.2f)\n", e[0], o[0], e[1], o[1]);
    CHECK(e[0] < 0.18 && e[1] < 0.2);
}

static void test_silence_then_signal(void)
{
    make(&(sig_t){ PIC, 0, 50.0, 1.0, 12.0, -10.0, 0, 31, 0, 0, 0, 0 });
    for (uint32_t i = 0u; i < 20000u; i++) { g_iq[2u * i] = (int8_t)(rnd() % 3u) - 1; g_iq[2u * i + 1u] = (int8_t)(rnd() % 3u) - 1; }
    run(g_iq, N, 0u, g_a); hash(g_a, N);
    printf("noise then signal: error %.2f from 500 samples on\n", err(g_a, 20500u, N));
    CHECK(err(g_a, 20500u, N) < 0.9);
    memset(g_iq, 0, 40000u);
    run(g_iq, N, 0u, g_a); hash(g_a, N);
    CHECK(err(g_a, 20500u, N) < 0.9);
    for (uint32_t i = 100u; i < 19000u; i++) if (g_a[i] != 0) { CHECK(!"zeros in, zeros out"); break; }
}

/* Where the look-ahead does not fit well the step search starts often, in half of all blocks on goggles without a
 * transmitter. The full fit is the costly part and finds nothing there, so nearly all searches end at the raw test. */
static void test_few_full_fits_without_steps(void)
{
    g_rng = 77u;
    for (uint32_t i = 0u; i < N; i++) { g_iq[2u * i] = (int8_t)rint(60.0 + gauss()); g_iq[2u * i + 1u] = (int8_t)rint(12.0 + gauss()); }
    const uint32_t f0 = g_st.fits, s0 = g_st.steps;
    run(g_iq, N, 0u, g_a); hash(g_a, N);
    printf("still carrier with noise: %u full fits, %u steps in %u blocks\n", g_st.fits - f0, g_st.steps - s0, N / N3_DC_B);
    CHECK(g_st.steps == s0);
#if !defined(N3_DC_CHI0_OFF)
    CHECK(g_st.fits - f0 < N / N3_DC_B / 5u);
#endif
}

/* a segment boundary (marker run): the DC may be elsewhere afterwards */
static void test_restart(void)
{
    make(&(sig_t){ PIC, 0, 50.0, 1.0, 10.0, 5.0, 0, 41, 0, 0, 0, 0 });
    for (uint32_t i = 30000u; i < N; i++) { const int x = g_iq[2u * i] - 22; g_iq[2u * i] = (int8_t)(x < -128 ? -128 : x); }
    n3_iqdc_reset(&g_st);
    uint32_t got = n3_iqdc_push(&g_st, g_iq, 30000u, g_a);
    got += n3_iqdc_flush(&g_st, g_a + got);
    CHECK(got == 30000u);
    n3_iqdc_restart(&g_st);
    got += n3_iqdc_push(&g_st, g_iq + 60000u, N - 30000u, g_a + got);
    got += n3_iqdc_flush(&g_st, g_a + got);
    CHECK(got == N); hash(g_a, N);
    printf("restart: error before %.2f, after %.2f\n", err(g_a, 500u, 29990u), err(g_a, 30020u, N));
    CHECK(err(g_a, 30020u, N) < 1.1 * err(g_a, 500u, 29990u) + 0.1);
}

/* any split gives the same bytes; short streams of every length give every byte */
static void test_splits(void)
{
    make(&(sig_t){ PIC, 0, 40.0, 2.0, 9.0, 4.0, 20, 51, 0, 0, 0, 0 });
    run(g_iq, N, 0u, g_a); hash(g_a, N);
    const uint32_t sp[6] = { 1u, 3u, 40u, 700u, 4096u, 20000u };
    for (int i = 0; i < 6; i++) { run(g_iq, N, sp[i], g_b); CHECK(!memcmp(g_a, g_b, N)); }
    for (uint32_t n = 1u; n < 900u; n++) {
        const int8_t *p = g_iq + 2u * (rnd() % (N - n));
        run(p, n, 0u, g_a); run(p, n, 50u, g_b);
        CHECK(!memcmp(g_a, g_b, n)); hash(g_a, n);
        if (g_bad) return;
    }
}

/* A stream that ends within 60 samples of a DC step: the search for the step must not see what earlier pushes left in the
 * buffer behind the end. Two detectors with different leftovers there. */
static void test_end_behind_a_step(void)
{
    static n3_iqdc_t other;
    static int8_t t[2u * 700u];
    uint32_t differ = 0u;
    make(&(sig_t){ PIC, 0, 50.0, 1.0, 5.0, -4.0, 0, 91, 0, 0, 0, 0 });
    for (uint32_t k = 0u; k < 6000u; k++) {
        const uint32_t n = 100u + rnd() % 600u, from = rnd() % (N - n), at = n - 1u - rnd() % 60u;
        const double a = 6.283185307 * uni(), r = 10.0 + 15.0 * uni();
        const int dx = (int)(r * cos(a)), dy = (int)(r * sin(a));
        for (uint32_t i = 0u; i < n; i++) {
            t[2u * i] = (int8_t)(g_iq[2u * (from + i)] + (i >= at ? dx : 0));
            t[2u * i + 1u] = (int8_t)(g_iq[2u * (from + i) + 1u] + (i >= at ? dy : 0));
        }
        n3_iqdc_reset(&g_st); n3_iqdc_reset(&other);
        memset(g_st.xi, 0, sizeof g_st.xi); memset(g_st.xq, 0, sizeof g_st.xq);
        for (uint32_t i = 0u; i < N3_DC_CAP; i++) { other.xi[i] = (int8_t)rnd(); other.xq[i] = (int8_t)rnd(); }
        uint32_t x = n3_iqdc_push(&g_st, t, n, g_a), y = n3_iqdc_push(&other, t, n, g_b);
        x += n3_iqdc_flush(&g_st, g_a + x); y += n3_iqdc_flush(&other, g_b + y);
        CHECK(x == n && y == n);
        differ += memcmp(g_a, g_b, n) != 0;
        hash(g_a, n);
    }
    printf("end behind a step: %u of 6000 depend on old buffer content\n", differ);
    CHECK(differ == 0u);
}

/* nothing in the input breaks the state, and a good signal afterwards is decoded as well as ever */
static void test_any_input(void)
{
    static int8_t good[2u * N], junk[2u * N];
    make(&(sig_t){ PIC, 0, 50.0, 1.0, 10.0, 5.0, 0, 61, 0, 0, 0, 0 });
    memcpy(good, g_iq, sizeof good);
    for (int k = 0; k < 12; k++) {
        for (uint32_t i = 0u; i < 2u * N; i++) {
            const uint32_t r = rnd(), s = i / 2u;
            int v = 0;
            switch (k) {
            case 0: v = (int)(r & 255u) - 128; break;                       /* noise over the whole range */
            case 1: v = (r & 256u) ? 127 : -128; break;
            case 2: v = 127; break;
            case 3: v = -128; break;
            case 4: v = 0; break;
            case 5: v = (s & 1u) ? 127 : -128; break;                       /* half a turn a sample */
            case 6: v = ((s / 64u) & 1u) ? 127 : -128; break;               /* jumps on block edges */
            case 7: v = ((s / 37u) & 1u) ? 127 : -128; break;
            case 8: v = (int)(r % 3u) - 1; break;
            case 9: v = (i & 1u) ? 0 : (int)(s % 255u) - 127; break;        /* a straight line, no circle */
            case 10: v = (int)((r >> 4) % (1u + (s >> 9))) - (int)(s >> 10); break;
            default: v = (s % 900u) < 450u ? good[i] : ((r & 1u) ? 127 : -128); break;
            }
            junk[i] = (int8_t)v;
        }
        run(junk, N, 5000u, g_a); hash(g_a, N);
        if (k == 2 || k == 3 || k == 4) for (uint32_t i = 0u; i < N; i++) if (g_a[i] != 0) { CHECK(!"standing carrier"); break; }
        /* the same state goes on with a good signal */
        uint32_t got = n3_iqdc_push(&g_st, good, N, g_a);
        got += n3_iqdc_flush(&g_st, g_a + got);
        CHECK(got == N && sane(&g_st)); hash(g_a, N);
        memcpy(g_iq, good, sizeof good);
        const double e = err(g_a, 6000u, N);
        CHECK(e < 0.6);
        if (e >= 0.6) printf("junk %d then signal: error %.2f\n", k, e);
    }
    /* values the arithmetic cannot produce, put in by hand */
    const float bad[3] = { NAN, INFINITY, -INFINITY };
    for (int f = 0; f < 7; f++) for (int b = 0; b < 3; b++) {
        n3_iqdc_reset(&g_st);
        uint32_t got = n3_iqdc_push(&g_st, good, 5000u, g_a);
        float *p[7] = { &g_st.cx, &g_st.v, &g_st.vo, &g_st.rm, &g_st.j.xx, &g_st.u[3], &g_st.env };
        *p[f] = bad[b];
        got += n3_iqdc_push(&g_st, good + 10000u, N - 5000u, g_a + got);
        got += n3_iqdc_flush(&g_st, g_a + got);
        CHECK(got == N && sane(&g_st) && err(g_a, 20000u, N) < 0.6);
        if (g_bad) { printf("field %d value %d error %.2f\n", f, b, err(g_a, 20000u, N)); return; }
    }
}

/* Sync tips at the edge of the radio's channel filter: the porch is 2.33 MHz above the tip, the filter (here a windowed
 * sinc, noise included) takes 15 dB off a tip at -5.26 MHz, 3 dB at -4.85 and nothing off the picture. A line counts when
 * the mean over the tip is within a quarter of the true depth, 38.8 codes. Edge: where the output falls into the tip through
 * half of it; where the tips are not lost in noise its spread must stay
 * small, also when only some of them look weak. */
static void test_tips_at_the_channel_edge(void)
{
    enum { T = 24, SKIP = 30 };                                    /* the detector knows weak tips after 17 lines */
    static double si[N + 2 * T], sq[N + 2 * T];
    static const struct { double tip, amp; } c[5] = { { -5.26, 16.0 }, { -5.26, 45.0 }, { -5.12, 45.0 }, { -4.95, 45.0 }, { -4.26, 45.0 } };
    double h[2 * T + 1], sum = 0.0;
    for (int k = -T; k <= T; k++) {
        const double w = 0.42 + 0.5 * cos(3.14159265 * k / (T + 1)) + 0.08 * cos(6.2831853 * k / (T + 1));
        h[k + T] = w * (k ? sin(6.2831853 * k * 5.0 / 15.36) / (3.14159265 * k) : 2.0 * 5.0 / 15.36);
        sum += h[k + T];
    }
    for (int j = 0; j < 5; j++) {
        uint32_t lines = 0u, good = 0u, edges = 0u, moved = 0u;
        double depth = 0.0, pic = 0.0, e1 = 0.0, e2 = 0.0;
        for (uint32_t s = 0u; s < 4u; s++) {
            double ph = 0.3;
            g_rng = 7919u * (s + 17u);
            for (uint32_t i = 0u; i < N + 2u * T; i++) {
                const uint32_t n = i - T, x = n % 976u;            /* wraps in front of the first line: not looked at */
                const double f = (c[j].tip + (x < 72u ? 0.0 : x < 160u || x >= 952u ? 2.33 : 3.26)) / 15.36
                               + (x < 160u || x >= 952u ? 0.0 : 0.09 * sin(x * 0.021 + (n / 976u) * 0.3) + 0.03 * sin(x * 1.466));
                ph += 6.283185307 * f;
                si[i] = c[j].amp * cos(ph) + gauss(); sq[i] = c[j].amp * sin(ph) + gauss();
                if (i >= T && n < N) g_ref[n] = 256.0 * f;
            }
            for (uint32_t i = 0u; i < N; i++) {
                double a = 0.0, b = 0.0;
                for (uint32_t k = 0u; k <= 2u * T; k++) { a += h[k] * si[i + k]; b += h[k] * sq[i + k]; }
                a = floor(a / sum); b = floor(b / sum);
                g_iq[2u * i] = (int8_t)(a > 127 ? 127 : a < -128 ? -128 : a);
                g_iq[2u * i + 1u] = (int8_t)(b > 127 ? 127 : b < -128 ? -128 : b);
            }
            run(g_iq, N, 0u, g_b);
            g_st.lift_on = 1u;
            run(g_iq, N, 0u, g_a); hash(g_a, N);
            for (uint32_t i = 0u; i < N; i++) moved += g_a[i] != g_b[i];
            run(g_iq, N, 700u, g_b);
            g_st.lift_on = 0u;
            CHECK(!memcmp(g_a, g_b, N));
            for (uint32_t l = SKIP * 976u; l + 976u < N; l += 976u, lines++) {
                double tip = 0.0, por = 0.0;
                for (uint32_t i = 0u; i < 40u; i++) { tip += g_a[l + 20u + i] / 40.0; por += g_a[l + 100u + i] / 40.0; }
                good += fabs(por - tip - 38.83) < 9.7;
                depth += por - tip;
                pic += err(g_a, l + 176u, l + 940u);
                for (uint32_t i = l - 6u; i < l + 16u; i++) {
                    const double half = por - 19.4, u = g_a[i], v = g_a[i + 1u];
                    if (u >= half && v < half) { const double at = (double)i - l + (u - half) / (u - v); e1 += at; e2 += at * at; edges++; break; }
                }
            }
        }
        const double sd = edges ? sqrt(e2 / edges - (e1 / edges) * (e1 / edges)) : 99.0;
        printf("tip at %.2f MHz, amp %.0f: %u of %u lines, depth %.1f, edge spread %.2f of %u, picture error %.3f\n",
               c[j].tip, c[j].amp, good, lines, depth / lines, sd, edges, pic / lines);
        CHECK(good * 100u >= lines * (c[j].amp > 20.0 ? 99u : 90u));
        CHECK(j < 3 ? moved > 0u : moved == 0u);               /* weak tips only; and off by default */
        CHECK(pic / lines < (c[j].amp > 20.0 ? 0.35 : 0.8));
        CHECK(j < 2 || (edges == lines && sd < 0.15));
    }
}

int main(void)
{
    n3_iqdc_init(&g_st);
    test_steps_and_static_dc();
    test_flat_grey();
    test_grey_steps();
    test_step_pairs();
    test_level_steps();
    test_click_hold();
    test_image_and_drift();
    test_silence_then_signal();
    test_few_full_fits_without_steps();
    test_restart();
    test_splits();
    test_end_behind_a_step();
    test_any_input();
    test_tips_at_the_channel_edge();
    printf("digest %016llx\n", (unsigned long long)g_hash);
    printf(g_bad ? "FAILED\n" : "all ok\n");
    return g_bad ? 1 : 0;
}
