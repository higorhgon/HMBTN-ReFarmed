/*
 * GTE (COP2 Geometry Transformation Engine) - exact fixed-point reimplementation.
 *
 * Written from the psx-spx "Geometry Transformation Engine (GTE)" documentation:
 * register layout and read/write quirks, command formulas, saturation/FLAG rules
 * and the UNR (unsigned Newton-Raphson) perspective divider.
 *
 * Arithmetic model
 *   - MAC1..3 use a 44-bit signed accumulator. After every single addition the sum
 *     is range-checked (FLAG.30-25) and wrapped to 44 bits. The sf shift is applied
 *     when the accumulator is stored into the 32-bit MAC register.
 *   - MAC0 sums are computed wide; FLAG.16/15 report results outside the signed
 *     32-bit range and the MAC0 register keeps the low 32 bits. The limiters fed
 *     from the MAC0 path (SX2/SY2, IR0, OTZ) see the wide value.
 *   - Limiters (IR0..3, SZ3/OTZ, SX2/SY2, color FIFO) clamp and raise their FLAG bit.
 *   - FLAG is cleared at the start of each command; FLAG.31 is the OR of bits 30-23
 *     and 18-13.
 *
 * Relies on two's complement conversions and arithmetic right shift of negative
 * values (true for every supported compiler).
 */
#include "gte.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>

/* ------------------------------------------------------------------------- */
/* State                                                                      */
/* ------------------------------------------------------------------------- */

typedef struct {
    int16_t m[3][3];                 /* [row][column] */
} GteMatrix;

typedef struct {
    /* Control registers (cop2r32-63) */
    GteMatrix rt;                    /* rotation matrix              (cnt0-4)   */
    GteMatrix llm;                   /* light source matrix          (cnt8-12)  */
    GteMatrix lcm;                   /* light color matrix           (cnt16-20) */
    int32_t   tr[3];                 /* translation vector           (cnt5-7)   */
    int32_t   bk[3];                 /* background color             (cnt13-15) */
    int32_t   fc[3];                 /* far color                    (cnt21-23) */
    int32_t   ofx, ofy;              /* screen offset, 16.16         (cnt24-25) */
    int32_t   dqb;                   /* depth cueing offset          (cnt28)    */
    uint32_t  flag;                  /* FLAG, bit 31 kept up to date (cnt31)    */
    uint16_t  h;                     /* projection distance, unsigned (cnt26)   */
    int16_t   dqa;                   /* depth cueing coefficient     (cnt27)    */
    int16_t   zsf3, zsf4;            /* average Z scale factors      (cnt29-30) */

    /* Data registers (cop2r0-31) */
    int32_t   mac[4];                /* MAC0..MAC3                   (r24-27)   */
    uint32_t  res1;                  /* prohibited, plain storage    (r23)      */
    uint32_t  lzcs;                  /* leading bit count source     (r30)      */
    int16_t   v[3][3];               /* V0..V2 as (x, y, z)          (r0-5)     */
    int16_t   ir[4];                 /* IR0..IR3                     (r8-11)    */
    int16_t   sxy[3][2];             /* SXY0 (oldest)..SXY2, (x, y)  (r12-14)   */
    uint16_t  sz[4];                 /* SZ0 (oldest)..SZ3            (r16-19)   */
    uint16_t  otz;                   /* average Z                    (r7)       */
    uint8_t   rgbc[4];               /* R, G, B, CODE                (r6)       */
    uint8_t   rgb[3][4];             /* RGB0 (oldest)..RGB2          (r20-22)   */
} GteState;

static GteState g;

/* ------------------------------------------------------------------------- */
/* FLAG bits                                                                  */
/* ------------------------------------------------------------------------- */

#define FLAG_MAC_POS(i)  (1u << (31 - (i)))   /* i=1..3 -> bits 30..28 */
#define FLAG_MAC_NEG(i)  (1u << (28 - (i)))   /* i=1..3 -> bits 27..25 */
#define FLAG_IR(i)       (1u << (25 - (i)))   /* i=1..3 -> bits 24..22 */
#define FLAG_COLOR(i)    (1u << (22 - (i)))   /* i=1..3 (R,G,B) -> bits 21..19 */
#define FLAG_SZ_OTZ      (1u << 18)
#define FLAG_DIVIDE      (1u << 17)
#define FLAG_MAC0_POS    (1u << 16)
#define FLAG_MAC0_NEG    (1u << 15)
#define FLAG_SX          (1u << 14)
#define FLAG_SY          (1u << 13)
#define FLAG_IR0         (1u << 12)
#define FLAG_WRITABLE    0x7FFFF000u          /* bits 30..12 */
#define FLAG_ERROR_SRC   0x7F87E000u          /* bits 30..23 and 18..13 */
#define FLAG_ERROR       0x80000000u

static void flag_update_error(void)
{
    g.flag &= FLAG_WRITABLE;
    if (g.flag & FLAG_ERROR_SRC)
        g.flag |= FLAG_ERROR;
}

/* ------------------------------------------------------------------------- */
/* Accumulators and limiters                                                  */
/* ------------------------------------------------------------------------- */

#define MAC44_MAX  INT64_C(0x7FFFFFFFFFF)
#define MAC44_MIN  (-INT64_C(0x80000000000))

/* Range-check one MAC1..3 partial sum (i = 1..3) and wrap it to 44 bits. */
static int64_t mac44(int i, int64_t v)
{
    if (v > MAC44_MAX)
        g.flag |= FLAG_MAC_POS(i);
    else if (v < MAC44_MIN)
        g.flag |= FLAG_MAC_NEG(i);
    return (int64_t)((uint64_t)v << 20) >> 20;
}

/* Range-check a MAC0 sum against the signed 32-bit range (value is not wrapped). */
static int64_t mac0_check(int64_t v)
{
    if (v > INT64_C(0x7FFFFFFF))
        g.flag |= FLAG_MAC0_POS;
    else if (v < -INT64_C(0x80000000))
        g.flag |= FLAG_MAC0_NEG;
    return v;
}

/* IR1..3 limiter (i = 1..3): -8000h..7FFFh, or 0..7FFFh when lm is set. */
static int16_t sat_ir(int i, int32_t v, int lm)
{
    const int32_t lo = lm ? 0 : -0x8000;
    if (v < lo) {
        g.flag |= FLAG_IR(i);
        return (int16_t)lo;
    }
    if (v > 0x7FFF) {
        g.flag |= FLAG_IR(i);
        return 0x7FFF;
    }
    return (int16_t)v;
}

/* IR0 limiter: 0..1000h. */
static int16_t sat_ir0(int64_t v)
{
    if (v < 0) {
        g.flag |= FLAG_IR0;
        return 0;
    }
    if (v > 0x1000) {
        g.flag |= FLAG_IR0;
        return 0x1000;
    }
    return (int16_t)v;
}

/* SZ3 / OTZ limiter: 0..FFFFh. */
static uint16_t sat_z(int64_t v)
{
    if (v < 0) {
        g.flag |= FLAG_SZ_OTZ;
        return 0;
    }
    if (v > 0xFFFF) {
        g.flag |= FLAG_SZ_OTZ;
        return 0xFFFF;
    }
    return (uint16_t)v;
}

/* SX2 / SY2 limiter: -400h..3FFh. */
static int16_t sat_screen(int64_t v, uint32_t flag_bit)
{
    if (v < -0x400) {
        g.flag |= flag_bit;
        return -0x400;
    }
    if (v > 0x3FF) {
        g.flag |= flag_bit;
        return 0x3FF;
    }
    return (int16_t)v;
}

/* Color FIFO limiter (i = 1..3 for R, G, B): 0..FFh. */
static uint8_t sat_color(int i, int32_t v)
{
    if (v < 0) {
        g.flag |= FLAG_COLOR(i);
        return 0;
    }
    if (v > 0xFF) {
        g.flag |= FLAG_COLOR(i);
        return 0xFF;
    }
    return (uint8_t)v;
}

/* [IR1,IR2,IR3] = [MAC1,MAC2,MAC3] with the lm-selected range. */
static void mac_to_ir(int lm)
{
    for (int i = 1; i <= 3; i++)
        g.ir[i] = sat_ir(i, g.mac[i], lm);
}

/* Color FIFO = [MAC1/16, MAC2/16, MAC3/16, CODE] (older entries move down). */
static void push_color(void)
{
    memcpy(g.rgb[0], g.rgb[1], sizeof g.rgb[0]);
    memcpy(g.rgb[1], g.rgb[2], sizeof g.rgb[1]);
    for (int i = 1; i <= 3; i++)
        g.rgb[2][i - 1] = sat_color(i, g.mac[i] >> 4);
    g.rgb[2][3] = g.rgbc[3];
}

static void push_sz(uint16_t z)
{
    g.sz[0] = g.sz[1];
    g.sz[1] = g.sz[2];
    g.sz[2] = g.sz[3];
    g.sz[3] = z;
}

/* PGXP: the unrounded screen position (and view depth) of each SXY FIFO entry, for the
 * upscaled display only. Not part of the GTE state; ok = 0 when unknown. */
static struct { float x, y, w; int ok; } pg[3];

/* Widescreen: screen X of the perspective transforms is scaled by ws_num/ws_den about OFX, so a
 * wider view fits the picture (the frontend shows it stretched). Settings, not GTE state. */
static int32_t ws_num = 1, ws_den = 1;
static uint32_t rtp_count;          /* vertices projected so far */
static int precise_cull;            /* NCLIP takes its sign from the PGXP positions (setting) */

void gte_set_precise_cull(int on)
{
    precise_cull = on;
}

void gte_set_widescreen(int num, int den)
{
    ws_num = num > 0 && den > 0 ? num : 1;
    ws_den = num > 0 && den > 0 ? den : 1;
}

uint32_t gte_projections(void)
{
    return rtp_count;
}

/* A horizontal distance v of the 4:3 view, widened like the view (rounded up). */
int32_t gte_widescreen_widen(int32_t v)
{
    return (int32_t)(((int64_t)v * ws_den + ws_num - 1) / ws_num);
}

/* An angle a (4096 = full turn) a little off the view axis or its opposite, made wider so that
 * its tangent grows by ws_den/ws_num: a side plane of the game's view frustum, opened up to the
 * widescreen view. */
int32_t gte_widescreen_angle(int32_t a)
{
    const double pi = 3.14159265358979323846;
    int32_t base, d, w;
    if (ws_num == ws_den)
        return a;
    base = (int32_t)lrint(a / 2048.0) * 2048;
    d = a - base;
    w = (int32_t)lrint(atan(tan(abs(d) * pi / 2048.0) * ws_den / ws_num) * 2048.0 / pi);
    return base + (d < 0 ? -w : w);
}

static void push_sxy(int16_t x, int16_t y)
{
    memcpy(g.sxy[0], g.sxy[1], sizeof g.sxy[0]);
    memcpy(g.sxy[1], g.sxy[2], sizeof g.sxy[1]);
    g.sxy[2][0] = x;
    g.sxy[2][1] = y;
    pg[0] = pg[1];
    pg[1] = pg[2];
    pg[2].ok = 0;
}

/* Size of a 2D sprite standing at screen point (sx, sy) on a horizontal plane (world Y = const),
 * relative to the same sprite at the projection centre on that plane: the depth where the centre
 * ray meets the plane over the depth of the point. The plane normal in view space is row 1 of
 * RT^-1 (column 2 x column 0), so scaling in the matrix doesn't matter. Display only. */
float gte_ground_scale(float sx, float sy)
{
    const int16_t (*m)[3] = g.rt.m;
    const double nx = (double)m[1][2] * m[2][0] - (double)m[2][2] * m[1][0];
    const double ny = (double)m[2][2] * m[0][0] - (double)m[0][2] * m[2][0];
    const double nz = (double)m[0][2] * m[1][0] - (double)m[1][2] * m[0][0];
    if (!g.h || fabs(nz) < 1e-3 * (fabs(nx) + fabs(ny) + fabs(nz)))
        return 1.0f;                    /* looking along the plane */
    const double dx = (sx - g.ofx / 65536.0) * ws_den / ws_num;    /* undo the widescreen squeeze */
    const double s = 1.0 + (nx * dx + ny * (sy - g.ofy / 65536.0)) / (nz * g.h);
    return s < 0.5 ? 0.5f : s > 2.0 ? 2.0f : (float)s;
}

int gte_sxy_precise(int reg, float *x, float *y, float *w)
{
    int i = reg == 15 ? 2 : reg - 12;
    if (i < 0 || i > 2 || !pg[i].ok)
        return 0;
    *x = pg[i].x;
    *y = pg[i].y;
    *w = pg[i].w;
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Matrix * vector                                                            */
/* ------------------------------------------------------------------------- */

/* acc + M[r]*V for one row, checking/wrapping after each of the three additions. */
static int64_t mat_row(int i, int64_t acc, const int16_t row[3], const int16_t vec[3])
{
    acc = mac44(i, acc + (int32_t)row[0] * vec[0]);
    acc = mac44(i, acc + (int32_t)row[1] * vec[1]);
    acc = mac44(i, acc + (int32_t)row[2] * vec[2]);
    return acc;
}

/* mat_row for an acc that three products (each within +-2^30) cannot take out of the 44-bit range:
 * no flag and no wrap can happen then, so the sum is taken at once. Same result as mat_row. */
#define MAC44_SAFE (MAC44_MAX - (INT64_C(1) << 32))
static inline int64_t mat_row_fast(int i, int64_t acc, const int16_t row[3], const int16_t vec[3])
{
    if (acc >= -MAC44_SAFE && acc <= MAC44_SAFE)
        return acc + ((int64_t)((int32_t)row[0] * vec[0]) + (int32_t)row[1] * vec[1] + (int32_t)row[2] * vec[2]);
    return mat_row(i, acc, row, vec);
}

/* [IR] = [MAC] = (T*1000h + M*V) SAR shift; t == NULL means no translation. */
static void mat_vec(const GteMatrix *m, const int16_t vec[3], const int32_t *t, int shift, int lm)
{
    for (int r = 0; r < 3; r++) {
        int64_t acc = t ? (int64_t)t[r] * 0x1000 : 0;
        acc = mat_row(r + 1, acc, m->m[r], vec);
        g.mac[r + 1] = (int32_t)(acc >> shift);
    }
    mac_to_ir(lm);
}

/*
 * MVMVA with cv=2 (far color): the hardware drops the first two terms.
 * MAC = (M12*V2 + M13*V3) SAR shift, but FC*1000h + M11*V1 is still evaluated far
 * enough to raise its MAC overflow flag and its IR saturation flag (as if lm=0).
 */
static void mat_vec_far_color_bug(const GteMatrix *m, const int16_t vec[3], int shift, int lm)
{
    for (int r = 0; r < 3; r++) {
        const int i = r + 1;
        int64_t lost = mac44(i, (int64_t)g.fc[r] * 0x1000 + (int32_t)m->m[r][0] * vec[0]);
        (void)sat_ir(i, (int32_t)(lost >> shift), 0);

        int64_t acc = mac44(i, (int32_t)m->m[r][1] * vec[1]);
        acc = mac44(i, acc + (int32_t)m->m[r][2] * vec[2]);
        g.mac[i] = (int32_t)(acc >> shift);
    }
    mac_to_ir(lm);
}

/* ------------------------------------------------------------------------- */
/* UNR perspective division                                                   */
/* ------------------------------------------------------------------------- */

/* unr_table[i] = max(0, (40000h/(i+100h)+1)/2 - 101h), i = 000h..100h */
#define UNR_RAW(i)   ((0x40000 / ((i) + 0x100) + 1) / 2 - 0x101)
#define UNR(i)       ((uint8_t)(UNR_RAW(i) > 0 ? UNR_RAW(i) : 0))
#define UNR_ROW(b)   UNR((b) + 0x0), UNR((b) + 0x1), UNR((b) + 0x2), UNR((b) + 0x3), \
                     UNR((b) + 0x4), UNR((b) + 0x5), UNR((b) + 0x6), UNR((b) + 0x7), \
                     UNR((b) + 0x8), UNR((b) + 0x9), UNR((b) + 0xA), UNR((b) + 0xB), \
                     UNR((b) + 0xC), UNR((b) + 0xD), UNR((b) + 0xE), UNR((b) + 0xF)

static const uint8_t unr_table[0x101] = {
    UNR_ROW(0x00), UNR_ROW(0x10), UNR_ROW(0x20), UNR_ROW(0x30),
    UNR_ROW(0x40), UNR_ROW(0x50), UNR_ROW(0x60), UNR_ROW(0x70),
    UNR_ROW(0x80), UNR_ROW(0x90), UNR_ROW(0xA0), UNR_ROW(0xB0),
    UNR_ROW(0xC0), UNR_ROW(0xD0), UNR_ROW(0xE0), UNR_ROW(0xF0),
    UNR(0x100)
};

static int count_leading_zeros16(uint16_t x)
{
#if defined(__GNUC__)
    return x ? __builtin_clz(x) - 16 : 16;
#else
    int n = 0;
    while (n < 16 && !(x & 0x8000u)) {
        x = (uint16_t)(x << 1);
        n++;
    }
    return n;
#endif
}

/* (H*20000h/SZ3+1)/2 as computed by the hardware, 0..1FFFFh. */
static uint32_t unr_divide(uint16_t h, uint16_t sz3)
{
    if ((uint32_t)h >= (uint32_t)sz3 * 2) {
        g.flag |= FLAG_DIVIDE;
        return 0x1FFFF;
    }
    /* here sz3 >= 1 */
    const int z = count_leading_zeros16(sz3);
    const uint32_t n = (uint32_t)h << z;                       /* < 20000h            */
    uint32_t d = (uint32_t)sz3 << z;                           /* 8000h..FFFFh        */
    const uint32_t u = unr_table[(d - 0x7FC0) >> 7] + 0x101;  /* 101h..200h          */
    d = (0x2000080 - d * u) >> 8;                              /* 10000h..0FF01h      */
    d = (0x0000080 + d * u) >> 8;                              /* 20000h..10000h      */
    const uint64_t q = ((uint64_t)n * d + 0x8000) >> 16;
    return q > 0x1FFFF ? 0x1FFFF : (uint32_t)q;
}

/* ------------------------------------------------------------------------- */
/* Coordinate commands                                                        */
/* ------------------------------------------------------------------------- */

/* (double)v for |v| < 2^53, from two 32-bit conversions the FPU has instructions for (the 64-bit
 * one is a library routine on ARM11); both parts and their sum are exact, so it is the same value. */
static inline double i64_to_d(int64_t v)
{
    /* PERF9: in int32's range (the usual accumulator) one conversion gives the same exact value */
    if (v == (int64_t)(int32_t)v)
        return (double)(int32_t)v;
    return (double)(int32_t)(v >> 32) * 4294967296.0 + (double)(uint32_t)v;
}

/* PERF16: the projections already made. A projection depends only on the vector, sf, lm and the
 * registers it reads -- RT, TR, H, OFX, OFY -- and the widescreen setting; what it leaves
 * (MAC1..3, IR1..3, the SZ3 and SXY2 it pushes, SXY2's PGXP position, the FLAG bits it sets, the
 * quotient) is kept per vector and given back when the same vector is projected again with the
 * same registers: the game projects each corner a model's polygons share once per polygon. rc_ctx
 * holds those registers as the commands found them; when they change, rc_gen moves on and the
 * entries made before no longer match. The depth cueing (MAC0/IR0, from DQA, DQB and the
 * quotient) is worked out each time. Same state, bit for bit, as without it.
 * PERF19: the entry's first 32 bytes (a cache line) are what most polygons need: the culled ones
 * read nothing else. */
typedef struct {
    int16_t  m[9];
    uint16_t h;
    int32_t  tr[3], ofx, ofy, wn, wd;
} RtpCtx;
typedef struct __attribute__((aligned(32))) {
    uint32_t k0, k1, gen;            /* x | y << 16; z | sf << 16 | lm << 17; rc_gen */
    int16_t  sx, sy;
    uint32_t flag;                   /* ... | 1: the PGXP position is known (FLAG's bits are 12 up) */
    float    px, py;
    uint16_t sz;
    int16_t  ir3;
    float    pw;
    uint32_t q;
    int32_t  mac[3];
    int16_t  ir1, ir2;
} RtpEntry;
#define RC_BITS 10
static RtpEntry rc_tab[1u << RC_BITS];
static RtpCtx rc_ctx;
static uint32_t rc_gen;              /* 0: no entry matches */
static uint32_t rc_genh;             /* its part of the hash */
static uint32_t rc_hits;
static int rc_on = 1;
/* the same registers as the projection's doubles take them (worked out when they change) */
static double rd_ofx, rd_ofy, rd_h, rd_wn, rd_wd;
static double rd_iwd, rd_hwd, rd_ws; /* 1 / ws_den, half of it, ws_num / ws_den */
#define RC_SLOT(k0, k1) ((((k0) * 0x9E3779B1u) ^ ((k1) * 0x85EBCA77u) ^ rc_genh) >> (32 - RC_BITS))

/* The projection (one RTPS step without the depth cueing) of vector vec into *e, all but its keys;
 * nothing of the GTE's state is written. */
static inline __attribute__((always_inline)) void rtp_make(RtpEntry *e, int vx, int vy, int vz, int shift, int lm)
{
    const uint32_t f0 = g.flag;      /* (mat_row and the limiters set g.flag: put back below) */
    const int16_t vec[3] = { (int16_t)vx, (int16_t)vy, (int16_t)vz };
    int64_t acc[3];
    int32_t mac[3];
    g.flag = 0;
    for (int r = 0; r < 3; r++) {
        acc[r] = mat_row_fast(r + 1, (int64_t)g.tr[r] * 0x1000, g.rt.m[r], vec);
        e->mac[r] = mac[r] = (int32_t)(acc[r] >> shift);
    }

    /* IR1/IR2 saturate normally. IR3 is stored per lm, but FLAG.22 is decided
     * from the unshifted MAC3 SAR 12 against -8000h..7FFFh (as if lm=0). */
    const int16_t ir1 = sat_ir(1, mac[0], lm), ir2 = sat_ir(2, mac[1], lm);
    e->ir1 = ir1;
    e->ir2 = ir2;
    {
        const int64_t z12 = acc[2] >> 12;
        const int32_t lo = lm ? 0 : -0x8000;
        const int32_t m3 = mac[2];
        if (z12 < -0x8000 || z12 > 0x7FFF)
            g.flag |= FLAG_IR(3);
        e->ir3 = (int16_t)(m3 < lo ? lo : (m3 > 0x7FFF ? 0x7FFF : m3));
    }

    /* SZ3 = MAC3 SAR ((1-sf)*12), taken from the full accumulator. */
    const uint16_t sz = sat_z(acc[2] >> 12);
    e->sz = sz;

    const uint32_t uq = unr_divide(g.h, sz);
    const int64_t q = uq;
    e->q = uq;
    int64_t ix = (int64_t)ir1 * q;
    if (ws_num != ws_den) {
        /* |ix * ws_num| < 2^53 and ws_den < 2^16: the double quotient is off by less than 1/ws_den
         * from the true one, so truncating it gives the integer division's result (and no 64-bit
         * division routine, which an ARM11 has no instruction for) */
        if (ws_den < 0x10000 && ws_num < 0x10000) {
            /* PERF19: times 1 / ws_den instead of the division (29 cycles on the ARM11): within
             * int32 it is off by less than 2^-20, and the true quotient's fraction is a multiple of
             * 1 / ws_den, so half of one more (away from 0) truncates to the same integer */
            const double n = (double)ir1 * (int32_t)q * rd_wn, a = n * rd_iwd;
            if (a > -2147483600.0 && a < 2147483600.0)
                ix = (int32_t)(n < 0.0 ? a - rd_hwd : a + rd_hwd);
            else {
                /* PERF7: double to int64 is a library routine on the ARM11; in int32's range the
                 * FPU's own conversion truncates alike */
                const double t = n / rd_wd;
                ix = (t > -2147483648.0 && t < 2147483648.0) ? (int64_t)(int32_t)t : (int64_t)t;
            }
        }
        else
            ix = ix * ws_num / ws_den;
    }
    const int64_t sx = mac0_check((int64_t)g.ofx + ix);
    const int64_t sy = mac0_check((int64_t)g.ofy + (int64_t)ir2 * q);
    const int16_t xs = sat_screen(sx >> 16, FLAG_SX), ys = sat_screen(sy >> 16, FLAG_SY);
    e->sx = xs;
    e->sy = ys;

    /* PGXP: the same projection in floating point, kept when it agrees with the result */
    uint32_t ok = 0;
    {
        const double z = i64_to_d(acc[2]) / 4096.0;
        if (z > 0.0 && rd_h < 2.0 * z) {
            const double inv_s = shift ? 1.0 / 4096.0 : 1.0;   /* = / (1 << shift), exactly */
            const double nx = i64_to_d(acc[0]) * inv_s * rd_h, ny = i64_to_d(acc[1]) * inv_s * rd_h;
            /* PERF19: one division instead of three. Near the screen (the only positions kept) the
             * products below are within 2^-33 of the divisions' (|OFX| <= 2^15, a few roundings of
             * 2^-53 each); when everything that close rounds to the same float, that float is the
             * divisions' too. The rest (one in tens of thousands, or a position not clearly within
             * 2 pixels) is worked out with the divisions. */
            const double iz = 1.0 / z, eps = 1.0 / 8589934592.0;
            const double ax = rd_ofx + nx * iz * rd_ws, ay = rd_ofy + ny * iz;
            const float fx = (float)(ax - eps), fy = (float)(ay - eps);
            if (fabs(ax - xs) < 1.999 && fabs(ay - ys) < 1.999 &&
                fx == (float)(ax + eps) && fy == (float)(ay + eps)) {
                e->px = fx;
                e->py = fy;
                e->pw = (float)z;
                ok = 1;
            } else {
                const double px = rd_ofx + nx / z * rd_wn / rd_wd;
                const double py = rd_ofy + ny / z;
                if (fabs(px - xs) < 2.0 && fabs(py - ys) < 2.0) {
                    e->px = (float)px;
                    e->py = (float)py;
                    e->pw = (float)z;
                    ok = 1;
                }
            }
        }
    }
    e->flag = g.flag | ok;
    g.flag = f0;
}

void gte_set_projection_cache(int on)
{
    rc_on = on;
}

/* at each RTPS / RTPT: the registers a projection reads, as they are now */
static void rc_check(void)
{
    /* PERF18: the registers compared one by one where they are (the same equality the copy and
     * memcmp of the whole context tested, without building it and the library call) */
    const int16_t *m = &g.rt.m[0][0];
    if (rc_gen && g.tr[0] == rc_ctx.tr[0] && g.tr[1] == rc_ctx.tr[1] && g.tr[2] == rc_ctx.tr[2] &&
        m[0] == rc_ctx.m[0] && m[1] == rc_ctx.m[1] && m[2] == rc_ctx.m[2] && m[3] == rc_ctx.m[3] &&
        m[4] == rc_ctx.m[4] && m[5] == rc_ctx.m[5] && m[6] == rc_ctx.m[6] && m[7] == rc_ctx.m[7] &&
        m[8] == rc_ctx.m[8] && g.h == rc_ctx.h && g.ofx == rc_ctx.ofx && g.ofy == rc_ctx.ofy &&
        ws_num == rc_ctx.wn && ws_den == rc_ctx.wd)
        return;
    RtpCtx c;
    memcpy(c.m, g.rt.m, sizeof c.m);
    c.h = g.h;
    memcpy(c.tr, g.tr, sizeof c.tr);
    c.ofx = g.ofx;
    c.ofy = g.ofy;
    c.wn = ws_num;
    c.wd = ws_den;
    rc_ctx = c;
    rd_ofx = g.ofx / 65536.0;
    rd_ofy = g.ofy / 65536.0;
    rd_h = g.h;
    rd_wn = ws_num;
    rd_wd = ws_den;
    rd_iwd = 1.0 / rd_wd;
    rd_hwd = 0.5 / rd_wd;
    rd_ws = rd_wn / rd_wd;
    if (++rc_gen == 0) {             /* (wrapped: the old entries go) */
        memset(rc_tab, 0, sizeof rc_tab);
        rc_gen = 1;
    }
    rc_genh = rc_gen * 0xC2B2AE3Du;
}

uint32_t gte_projection_hits(void)
{
    return rc_hits;
}

/* One RTPS step on vector vec; depth cueing (MAC0/IR0) only when depth_cue is set. */
static void rtp_vertex(const int16_t vec[3], int shift, int lm, int depth_cue)
{
    const uint32_t k0 = (uint32_t)(uint16_t)vec[0] | (uint32_t)(uint16_t)vec[1] << 16;
    const uint32_t k1 = (uint32_t)(uint16_t)vec[2] | (uint32_t)(shift != 0) << 16 | (uint32_t)(lm != 0) << 17;
    RtpEntry *e = &rc_tab[RC_SLOT(k0, k1)];
    if (rc_on && e->gen == rc_gen && e->k0 == k0 && e->k1 == k1)
        rc_hits++;
    else {
        rtp_make(e, vec[0], vec[1], vec[2], shift, lm);
        e->k0 = k0;
        e->k1 = k1;
        e->gen = rc_gen;
    }
    g.mac[1] = e->mac[0];
    g.mac[2] = e->mac[1];
    g.mac[3] = e->mac[2];
    g.ir[1] = e->ir1;
    g.ir[2] = e->ir2;
    g.ir[3] = e->ir3;
    push_sz(e->sz);
    push_sxy(e->sx, e->sy);
    if (e->flag & 1u) {
        pg[2].x = e->px;
        pg[2].y = e->py;
        pg[2].w = e->pw;
        pg[2].ok = 1;
    }
    g.flag |= e->flag & ~1u;
    rtp_count++;

    if (depth_cue) {
        const int64_t dq = mac0_check((int64_t)g.dqb + (int64_t)g.dqa * e->q);
        g.mac[0] = (int32_t)dq;
        g.ir[0] = sat_ir0(dq >> 12);
    }
}

static void cmd_rtps(int shift, int lm)
{
    rc_check();
    rtp_vertex(g.v[0], shift, lm, 1);
}

static void cmd_rtpt(int shift, int lm)
{
    rc_check();
    rtp_vertex(g.v[0], shift, lm, 0);
    rtp_vertex(g.v[1], shift, lm, 0);
    rtp_vertex(g.v[2], shift, lm, 1);   /* MAC0/IR0 come from the last vertex only */
}

static void cmd_nclip(void)
{
    const int64_t sx0 = g.sxy[0][0], sy0 = g.sxy[0][1];
    const int64_t sx1 = g.sxy[1][0], sy1 = g.sxy[1][1];
    const int64_t sx2 = g.sxy[2][0], sy2 = g.sxy[2][1];
    const int64_t v = sx0 * sy1 + sx1 * sy2 + sx2 * sy0 - sx0 * sy2 - sx1 * sy0 - sx2 * sy1;
    g.mac[0] = (int32_t)mac0_check(v);
    /* Precise culling: the game drops faces whose whole-pixel area is 0 or reversed. Thin faces
     * seen nearly edge-on (table legs, lamp bases) lose a side and leave a hole once the corners
     * are precise; take the sign from the precise corners when it differs (MAC0 = -1, 0 or 1). */
    if (precise_cull && pg[0].ok && pg[1].ok && pg[2].ok) {
        const double a = (double)pg[0].x * pg[1].y + (double)pg[1].x * pg[2].y + (double)pg[2].x * pg[0].y
                       - (double)pg[0].x * pg[2].y - (double)pg[1].x * pg[0].y - (double)pg[2].x * pg[1].y;
        if ((a > 0.0) != (v > 0) || (a < 0.0) != (v < 0))
            g.mac[0] = a > 0.0 ? 1 : a < 0.0 ? -1 : 0;
    }
}

static void avsz(int16_t zsf, int64_t sum)
{
    const int64_t v = mac0_check((int64_t)zsf * sum);
    g.mac[0] = (int32_t)v;
    g.otz = sat_z(v >> 12);
}

static void cmd_avsz3(void)
{
    avsz(g.zsf3, (int64_t)g.sz[1] + g.sz[2] + g.sz[3]);
}

static void cmd_avsz4(void)
{
    avsz(g.zsf4, (int64_t)g.sz[0] + g.sz[1] + g.sz[2] + g.sz[3]);
}

/* ------------------------------------------------------------------------- */
/* General purpose commands                                                   */
/* ------------------------------------------------------------------------- */

static void cmd_mvmva(uint32_t op, int shift, int lm)
{
    const int mx = (op >> 17) & 3;
    const int vx = (op >> 15) & 3;
    const int cv = (op >> 13) & 3;

    GteMatrix garbage;
    const GteMatrix *m;
    switch (mx) {
    case 0:  m = &g.rt;  break;
    case 1:  m = &g.llm; break;
    case 2:  m = &g.lcm; break;
    default: {
        /* Reserved: -R*10h, +R*10h, IR0 / RT13 x3 / RT22 x3 */
        const int16_t r16 = (int16_t)(g.rgbc[0] << 4);
        garbage.m[0][0] = (int16_t)-r16;
        garbage.m[0][1] = r16;
        garbage.m[0][2] = g.ir[0];
        garbage.m[1][0] = garbage.m[1][1] = garbage.m[1][2] = g.rt.m[0][2];
        garbage.m[2][0] = garbage.m[2][1] = garbage.m[2][2] = g.rt.m[1][1];
        m = &garbage;
        break;
    }
    }

    int16_t vec[3];
    if (vx < 3)
        memcpy(vec, g.v[vx], sizeof vec);
    else
        memcpy(vec, &g.ir[1], sizeof vec);

    switch (cv) {
    case 0:  mat_vec(m, vec, g.tr, shift, lm); break;
    case 1:  mat_vec(m, vec, g.bk, shift, lm); break;
    case 2:  mat_vec_far_color_bug(m, vec, shift, lm); break;
    default: mat_vec(m, vec, NULL, shift, lm); break;
    }
}

static void cmd_sqr(int shift, int lm)
{
    for (int i = 1; i <= 3; i++)
        g.mac[i] = (int32_t)(mac44(i, (int64_t)g.ir[i] * g.ir[i]) >> shift);
    mac_to_ir(lm);
}

/* Cross product of IR with D = (RT11, RT22, RT33). */
static void cmd_op(int shift, int lm)
{
    const int64_t d1 = g.rt.m[0][0], d2 = g.rt.m[1][1], d3 = g.rt.m[2][2];
    const int64_t ir1 = g.ir[1], ir2 = g.ir[2], ir3 = g.ir[3];
    g.mac[1] = (int32_t)(mac44(1, ir3 * d2 - ir2 * d3) >> shift);
    g.mac[2] = (int32_t)(mac44(2, ir1 * d3 - ir3 * d1) >> shift);
    g.mac[3] = (int32_t)(mac44(3, ir2 * d1 - ir1 * d2) >> shift);
    mac_to_ir(lm);
}

/* ------------------------------------------------------------------------- */
/* Color commands                                                             */
/* ------------------------------------------------------------------------- */

/* [MAC] = base SAR shift, [IR] = [MAC] (lm), color FIFO push. */
static void color_finish(const int64_t base[3], int shift, int lm)
{
    for (int i = 1; i <= 3; i++)
        g.mac[i] = (int32_t)(mac44(i, base[i - 1]) >> shift);
    mac_to_ir(lm);
    push_color();
}

/*
 * [MAC] = base + (FC - base) * IR0, then SAR shift, [IR] = [MAC] (lm), color push.
 * The intermediate (FC*1000h - base) SAR shift is saturated as if lm=0.
 */
static void color_depth_cue(const int64_t base[3], int shift, int lm)
{
    for (int i = 1; i <= 3; i++) {
        const int64_t diff = mac44(i, (int64_t)g.fc[i - 1] * 0x1000 - base[i - 1]);
        g.mac[i] = (int32_t)(diff >> shift);
        const int16_t t = sat_ir(i, g.mac[i], 0);
        const int64_t acc = mac44(i, base[i - 1] + (int64_t)g.ir[0] * t);
        g.mac[i] = (int32_t)(acc >> shift);
    }
    mac_to_ir(lm);
    push_color();
}

/* base = [R*IR1, G*IR2, B*IR3] SHL 4 using RGBC and the current IR. */
static void base_rgb_times_ir(int64_t base[3])
{
    for (int i = 0; i < 3; i++)
        base[i] = ((int64_t)g.rgbc[i] << 4) * g.ir[i + 1];
}

/* [IR] = [MAC] = (BK*1000h + LCM*IR) SAR shift */
static void light_color_matrix(int shift, int lm)
{
    int16_t vec[3];
    memcpy(vec, &g.ir[1], sizeof vec);
    mat_vec(&g.lcm, vec, g.bk, shift, lm);
}

/* [IR] = [MAC] = (LLM*Vn) SAR shift, then the light color matrix step. */
static void normal_to_light(int n, int shift, int lm)
{
    mat_vec(&g.llm, g.v[n], NULL, shift, lm);
    light_color_matrix(shift, lm);
}

static void nc_single(int n, int shift, int lm)          /* NCS / NCT */
{
    normal_to_light(n, shift, lm);
    push_color();
}

static void ncc_single(int n, int shift, int lm)         /* NCCS / NCCT */
{
    int64_t base[3];
    normal_to_light(n, shift, lm);
    base_rgb_times_ir(base);
    color_finish(base, shift, lm);
}

static void ncd_single(int n, int shift, int lm)         /* NCDS / NCDT */
{
    int64_t base[3];
    normal_to_light(n, shift, lm);
    base_rgb_times_ir(base);
    color_depth_cue(base, shift, lm);
}

static void cmd_ncs(int shift, int lm)  { nc_single(0, shift, lm); }
static void cmd_nccs(int shift, int lm) { ncc_single(0, shift, lm); }
static void cmd_ncds(int shift, int lm) { ncd_single(0, shift, lm); }

static void cmd_nct(int shift, int lm)
{
    for (int n = 0; n < 3; n++)
        nc_single(n, shift, lm);
}

static void cmd_ncct(int shift, int lm)
{
    for (int n = 0; n < 3; n++)
        ncc_single(n, shift, lm);
}

static void cmd_ncdt(int shift, int lm)
{
    for (int n = 0; n < 3; n++)
        ncd_single(n, shift, lm);
}

static void cmd_cc(int shift, int lm)
{
    int64_t base[3];
    light_color_matrix(shift, lm);
    base_rgb_times_ir(base);
    color_finish(base, shift, lm);
}

static void cmd_cdp(int shift, int lm)
{
    int64_t base[3];
    light_color_matrix(shift, lm);
    base_rgb_times_ir(base);
    color_depth_cue(base, shift, lm);
}

static void cmd_dcpl(int shift, int lm)
{
    int64_t base[3];
    base_rgb_times_ir(base);
    color_depth_cue(base, shift, lm);
}

static void cmd_dpcs(int shift, int lm)
{
    int64_t base[3];
    for (int i = 0; i < 3; i++)
        base[i] = (int64_t)g.rgbc[i] << 16;
    color_depth_cue(base, shift, lm);
}

/* Three DPCS steps reading R,G,B from the bottom of the color FIFO (RGB0). */
static void cmd_dpct(int shift, int lm)
{
    for (int n = 0; n < 3; n++) {
        int64_t base[3];
        for (int i = 0; i < 3; i++)
            base[i] = (int64_t)g.rgb[0][i] << 16;
        color_depth_cue(base, shift, lm);
    }
}

static void cmd_intpl(int shift, int lm)
{
    int64_t base[3];
    for (int i = 0; i < 3; i++)
        base[i] = (int64_t)g.ir[i + 1] * 0x1000;
    color_depth_cue(base, shift, lm);
}

static void cmd_gpf(int shift, int lm)
{
    int64_t base[3];
    for (int i = 0; i < 3; i++)
        base[i] = (int64_t)g.ir[0] * g.ir[i + 1];
    color_finish(base, shift, lm);
}

static void cmd_gpl(int shift, int lm)
{
    int64_t base[3];
    for (int i = 0; i < 3; i++)
        base[i] = (int64_t)((uint64_t)(int64_t)g.mac[i + 1] << shift) + (int64_t)g.ir[0] * g.ir[i + 1];
    color_finish(base, shift, lm);
}

/* ------------------------------------------------------------------------- */
/* Public API: commands                                                       */
/* ------------------------------------------------------------------------- */

void gte_command(uint32_t op)
{
    const int shift = (op & (1u << 19)) ? 12 : 0;   /* sf */
    const int lm = (op >> 10) & 1;

    g.flag = 0;

    switch (op & 0x3F) {
    case 0x01: cmd_rtps(shift, lm);      break;
    case 0x06: cmd_nclip();              break;
    case 0x0C: cmd_op(shift, lm);        break;
    case 0x10: cmd_dpcs(shift, lm);      break;
    case 0x11: cmd_intpl(shift, lm);     break;
    case 0x12: cmd_mvmva(op, shift, lm); break;
    case 0x13: cmd_ncds(shift, lm);      break;
    case 0x14: cmd_cdp(shift, lm);       break;
    case 0x16: cmd_ncdt(shift, lm);      break;
    case 0x1B: cmd_nccs(shift, lm);      break;
    case 0x1C: cmd_cc(shift, lm);        break;
    case 0x1E: cmd_ncs(shift, lm);       break;
    case 0x20: cmd_nct(shift, lm);       break;
    case 0x28: cmd_sqr(shift, lm);       break;
    case 0x29: cmd_dcpl(shift, lm);      break;
    case 0x2A: cmd_dpct(shift, lm);      break;
    case 0x2D: cmd_avsz3();              break;
    case 0x2E: cmd_avsz4();              break;
    case 0x30: cmd_rtpt(shift, lm);      break;
    case 0x3D: cmd_gpf(shift, lm);       break;
    case 0x3E: cmd_gpl(shift, lm);       break;
    case 0x3F: cmd_ncct(shift, lm);      break;
    default:                             break;   /* undocumented: FLAG cleared only */
    }

    flag_update_error();
}

/* ------------------------------------------------------------------------- */
/* Public API: registers                                                      */
/* ------------------------------------------------------------------------- */

static uint32_t pack16(int16_t lo, int16_t hi)
{
    return (uint32_t)(uint16_t)lo | ((uint32_t)(uint16_t)hi << 16);
}

static uint32_t sext16(int16_t v)
{
    return (uint32_t)(int32_t)v;
}

static int16_t lo16(uint32_t v)
{
    return (int16_t)(uint16_t)v;
}

static int16_t hi16(uint32_t v)
{
    return (int16_t)(uint16_t)(v >> 16);
}

static uint32_t pack_bytes(const uint8_t b[4])
{
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static void unpack_bytes(uint8_t b[4], uint32_t v)
{
    b[0] = (uint8_t)v;
    b[1] = (uint8_t)(v >> 8);
    b[2] = (uint8_t)(v >> 16);
    b[3] = (uint8_t)(v >> 24);
}

/* Matrix registers: k=0..3 hold elements 2k (lsbs) and 2k+1 (msbs) in row-major
 * order, k=4 holds element 8 alone (read back sign-extended). */
static uint32_t matrix_read(const GteMatrix *m, int k)
{
    const int e = 2 * k;
    if (k == 4)
        return sext16(m->m[2][2]);
    return pack16(m->m[e / 3][e % 3], m->m[(e + 1) / 3][(e + 1) % 3]);
}

static void matrix_write(GteMatrix *m, int k, uint32_t v)
{
    const int e = 2 * k;
    if (k == 4) {
        m->m[2][2] = lo16(v);
        return;
    }
    m->m[e / 3][e % 3] = lo16(v);
    m->m[(e + 1) / 3][(e + 1) % 3] = hi16(v);
}

/* ORGB (and IRGB reads): IR1..3 / 80h saturated to 0..1Fh, no flags. */
static uint32_t read_orgb(void)
{
    uint32_t r = 0;
    for (int i = 0; i < 3; i++) {
        int32_t c = g.ir[i + 1] >> 7;
        if (c < 0)
            c = 0;
        else if (c > 0x1F)
            c = 0x1F;
        r |= (uint32_t)c << (5 * i);
    }
    return r;
}

/* LZCR: leading zeroes of LZCS if positive, leading ones if negative (1..32). */
static uint32_t read_lzcr(void)
{
    uint32_t x = g.lzcs;
    uint32_t n = 0;
    if (x & 0x80000000u)
        x = ~x;
    while (n < 32 && !(x & 0x80000000u)) {
        x <<= 1;
        n++;
    }
    return n;
}

uint32_t gte_read_data(int reg)
{
    reg &= 31;
    switch (reg) {
    case 0: case 2: case 4:
        return pack16(g.v[reg >> 1][0], g.v[reg >> 1][1]);
    case 1: case 3: case 5:
        return sext16(g.v[reg >> 1][2]);
    case 6:
        return pack_bytes(g.rgbc);
    case 7:
        return g.otz;
    case 8: case 9: case 10: case 11:
        return sext16(g.ir[reg - 8]);
    case 12: case 13: case 14:
        return pack16(g.sxy[reg - 12][0], g.sxy[reg - 12][1]);
    case 15:                                    /* SXYP mirrors SXY2 */
        return pack16(g.sxy[2][0], g.sxy[2][1]);
    case 16: case 17: case 18: case 19:
        return g.sz[reg - 16];
    case 20: case 21: case 22:
        return pack_bytes(g.rgb[reg - 20]);
    case 23:
        return g.res1;
    case 24: case 25: case 26: case 27:
        return (uint32_t)g.mac[reg - 24];
    case 28: case 29:                           /* IRGB reads like ORGB */
        return read_orgb();
    case 30:
        return g.lzcs;
    default:                                    /* 31: LZCR */
        return read_lzcr();
    }
}

void gte_write_data(int reg, uint32_t v)
{
    reg &= 31;
    switch (reg) {
    case 0: case 2: case 4:
        g.v[reg >> 1][0] = lo16(v);
        g.v[reg >> 1][1] = hi16(v);
        break;
    case 1: case 3: case 5:
        g.v[reg >> 1][2] = lo16(v);
        break;
    case 6:
        unpack_bytes(g.rgbc, v);
        break;
    case 7:
        g.otz = (uint16_t)v;
        break;
    case 8: case 9: case 10: case 11:
        g.ir[reg - 8] = lo16(v);
        break;
    case 12: case 13: case 14:
        g.sxy[reg - 12][0] = lo16(v);
        g.sxy[reg - 12][1] = hi16(v);
        pg[reg - 12].ok = 0;
        break;
    case 15:                                    /* SXYP: move-on-write */
        push_sxy(lo16(v), hi16(v));
        break;
    case 16: case 17: case 18: case 19:
        g.sz[reg - 16] = (uint16_t)v;
        break;
    case 20: case 21: case 22:
        unpack_bytes(g.rgb[reg - 20], v);
        break;
    case 23:
        g.res1 = v;
        break;
    case 24: case 25: case 26: case 27:
        g.mac[reg - 24] = (int32_t)v;
        break;
    case 28:                                    /* IRGB: 5:5:5 -> IR1..3 * 80h */
        g.ir[1] = (int16_t)((v & 0x1F) << 7);
        g.ir[2] = (int16_t)(((v >> 5) & 0x1F) << 7);
        g.ir[3] = (int16_t)(((v >> 10) & 0x1F) << 7);
        break;
    case 30:
        g.lzcs = v;
        break;
    default:                                    /* 29 ORGB, 31 LZCR: read-only */
        break;
    }
}

uint32_t gte_read_ctrl(int reg)
{
    reg &= 31;
    switch (reg) {
    case 0: case 1: case 2: case 3: case 4:
        return matrix_read(&g.rt, reg);
    case 5: case 6: case 7:
        return (uint32_t)g.tr[reg - 5];
    case 8: case 9: case 10: case 11: case 12:
        return matrix_read(&g.llm, reg - 8);
    case 13: case 14: case 15:
        return (uint32_t)g.bk[reg - 13];
    case 16: case 17: case 18: case 19: case 20:
        return matrix_read(&g.lcm, reg - 16);
    case 21: case 22: case 23:
        return (uint32_t)g.fc[reg - 21];
    case 24:
        return (uint32_t)g.ofx;
    case 25:
        return (uint32_t)g.ofy;
    case 26:                                    /* hardware bug: H reads sign-extended */
        return sext16((int16_t)g.h);
    case 27:
        return sext16(g.dqa);
    case 28:
        return (uint32_t)g.dqb;
    case 29:
        return sext16(g.zsf3);
    case 30:
        return sext16(g.zsf4);
    default:                                    /* 31: FLAG */
        return g.flag;
    }
}

void gte_write_ctrl(int reg, uint32_t v)
{
    reg &= 31;
    switch (reg) {
    case 0: case 1: case 2: case 3: case 4:
        matrix_write(&g.rt, reg, v);
        break;
    case 5: case 6: case 7:
        g.tr[reg - 5] = (int32_t)v;
        break;
    case 8: case 9: case 10: case 11: case 12:
        matrix_write(&g.llm, reg - 8, v);
        break;
    case 13: case 14: case 15:
        g.bk[reg - 13] = (int32_t)v;
        break;
    case 16: case 17: case 18: case 19: case 20:
        matrix_write(&g.lcm, reg - 16, v);
        break;
    case 21: case 22: case 23:
        g.fc[reg - 21] = (int32_t)v;
        break;
    case 24:
        g.ofx = (int32_t)v;
        break;
    case 25:
        g.ofy = (int32_t)v;
        break;
    case 26:
        g.h = (uint16_t)v;
        break;
    case 27:
        g.dqa = lo16(v);
        break;
    case 28:
        g.dqb = (int32_t)v;
        break;
    case 29:
        g.zsf3 = lo16(v);
        break;
    case 30:
        g.zsf4 = lo16(v);
        break;
    default:                                    /* 31: FLAG, bits 30..12 writable */
        g.flag = v;
        flag_update_error();
        break;
    }
}

/* ------------------------------------------------------------------------- */
/* Public API: reset / save states                                            */
/* ------------------------------------------------------------------------- */

void gte_reset(void)
{
    memset(&g, 0, sizeof g);
    memset(pg, 0, sizeof pg);
}

size_t gte_state_size(void)
{
    return sizeof g;
}

void gte_save_state(void *dst)
{
    memcpy(dst, &g, sizeof g);
}

void gte_load_state(const void *src)
{
    memcpy(&g, src, sizeof g);
    memset(pg, 0, sizeof pg);
}

#ifndef MACHINE_ADD
#define MACHINE_ADD
typedef void (*MachineAdd)(const char *name, void *p, size_t n);
#endif
void gte_machine(MachineAdd add) {
    add("gte", &g, sizeof g);
    add("gte_pgxp", pg, sizeof pg);
    add("gte_rtp", &rtp_count, sizeof rtp_count);
}

#if defined(__3DS__) || defined(HM_MODEL_TEST)
/* ------------------------------------------------------------------------- */
/* PERF19: the game's model loop                                              */
/* ------------------------------------------------------------------------- */
/*
 * 8001C37C draws one object of a model: eight loops in a row, one a kind of polygon (21 31 25 35
 * 29 39 2D 3D), each with the same steps -- RTPT, NCLIP, the packet's words, the screen test
 * (8001D21C / 8001D2D8), the fourth corner's RTPS, AVSZ, the ordering table. It was a fifth of
 * core 0's time. model_run does the polygons of one kind from the top of its loop
 * (tools/recomp.py LABEL_HOOKS) natively, as many as fit before the next event, and leaves what
 * the recompiled loop would leave: the registers that live across the loop's top (s0 the next
 * packet, s2 the next polygon, s6 how many are left), the cycles (each block's own rounding), RAM
 * word for word, the PGXP words, and the GTE's whole state. The loop itself then goes on from
 * there: it does the polygon an event may fall in (so events and interrupts come at the same
 * cycle, with the same state, as ever), and the end of the kind.
 * Anything out of the ordinary (pointers outside RAM, the second view, tracing, the projection
 * cache off) is left to it as well.
 */
#include "psx_recomp.h"

typedef struct { uint32_t value; float x, y, w; int16_t cx, cy; float z; } MlPw;   /* gpu.c's PgxpWord */
const void *gpu_pgxp_base(void);
extern int g_gpu_route;

typedef struct {
    uint8_t code, tag, prim, pkt;        /* GP0 code, packet length, bytes of the polygon / packet */
    uint8_t vi;                          /* the first corner's index (2 bytes each) */
    uint8_t xy[4];                       /* the corners' places in the packet (xy[3] 0: a triangle) */
    uint8_t a[2][2], b[2], d[2], e[4][2];/* words copied (packet, polygon) after RTPT, NCLIP, RTPS, AVSZ */
    uint8_t code_at;                     /* when the code byte is written: 0 AVSZ, 1 NCLIP, 2 RTPS */
    uint8_t ca, cb, cd, cf;              /* cycles: to the RTPT's test, NCLIP's, the RTPS's, after AVSZ */
    uint8_t mid;                         /* the 35 kind's own split of the last blocks */
} MlKind;
static const MlKind ml_kind[8] = {
    { 0x20, 0x04, 16, 20,  8, { 8, 12, 16,  0 }, { {4,4},   {0,0}   }, {0,0},   {0,0},   { {0,0} },                          1,  96, 22,  0, 11, 0 },
    { 0x30, 0x06, 24, 28, 16, { 8, 16, 24,  0 }, { {4,4},   {12,8}  }, {20,12}, {0,0},   { {0,0} },                          0, 103, 25,  0, 15, 0 },
    { 0x24, 0x07, 28, 32, 20, { 8, 16, 24,  0 }, { {12,4},  {20,8}  }, {28,12}, {0,0},   { {4,16} },                         0, 103, 25,  0, 20, 0 },
    { 0x34, 0x09, 36, 40, 28, { 8, 20, 32,  0 }, { {4,16},  {16,20} }, {28,24}, {0,0},   { {12,4}, {24,8}, {36,12} },        0, 103, 25,  0, 24, 1 },
    { 0x28, 0x05, 16, 24,  8, { 8, 12, 16, 20 }, { {4,4},   {0,0}   }, {0,0},   {0,0},   { {0,0} },                          2,  96, 18, 54, 12, 0 },
    { 0x38, 0x08, 28, 36, 20, { 8, 16, 24, 32 }, { {4,4},   {12,8}  }, {20,12}, {28,16}, { {0,0} },                          0, 103, 25, 57, 16, 0 },
    { 0x2C, 0x09, 32, 40, 24, { 8, 16, 24, 32 }, { {4,20},  {12,4}  }, {28,12}, {36,16}, { {20,8} },                         0, 103, 25, 57, 21, 0 },
    { 0x3C, 0x0C, 44, 52, 36, { 8, 20, 32, 44 }, { {4,20},  {16,24} }, {28,28}, {40,32}, { {12,4}, {24,8}, {36,12}, {48,16} }, 0, 103, 25, 57, 42, 0 },
};

static inline uint32_t ml_r32(const uint8_t *p) { return *(const uint32_t *)(const void *)p; }
static inline void ml_w32(uint8_t *p, uint32_t v) { *(uint32_t *)(void *)p = v; }

/* the depth cueing's FLAG bits, and MAC0 / IR0 */
static uint32_t ml_cue(uint32_t q, int32_t *mac0, int16_t *ir0)
{
    const int64_t dq = (int64_t)g.dqb + (int64_t)g.dqa * q, i = dq >> 12;
    uint32_t f = dq > INT64_C(0x7FFFFFFF) ? FLAG_MAC0_POS : dq < -INT64_C(0x80000000) ? FLAG_MAC0_NEG : 0;
    if (i < 0 || i > 0x1000)
        f |= FLAG_IR0;
    *mac0 = (int32_t)dq;
    *ir0 = (int16_t)(i < 0 ? 0 : i > 0x1000 ? 0x1000 : i);
    return f;
}

static inline uint32_t ml_flag(uint32_t f)
{
    f &= FLAG_WRITABLE;
    return f & FLAG_ERROR_SRC ? f | FLAG_ERROR : f;
}

static __attribute__((noinline)) void ml_miss(RtpEntry *e, uint32_t k0, uint32_t k1)
{
    rtp_make(e, (int16_t)k0, (int16_t)(k0 >> 16), (int16_t)k1, 12, 0);
    e->k0 = k0;
    e->k1 = k1;
    e->gen = rc_gen;
}

/* NCLIP's MAC0 (cmd_nclip) */
static __attribute__((noinline)) int32_t ml_nclip_precise(const RtpEntry *p0, const RtpEntry *p1, const RtpEntry *p2, int32_t v)
{
    const double a = (double)p0->px * p1->py + (double)p1->px * p2->py + (double)p2->px * p0->py
                   - (double)p0->px * p2->py - (double)p1->px * p0->py - (double)p2->px * p1->py;
    if ((a > 0.0) != (v > 0) || (a < 0.0) != (v < 0))
        return a > 0.0 ? 1 : a < 0.0 ? -1 : 0;
    return v;
}
static inline int32_t ml_abs(int32_t v) { return v < 0 ? -v : v; }
static inline __attribute__((always_inline)) int32_t ml_nclip(const RtpEntry *p0, const RtpEntry *p1, const RtpEntry *p2)
{
    const int32_t x0 = p0->sx - p2->sx, y0 = p0->sy - p2->sy, x1 = p1->sx - p2->sx, y1 = p1->sy - p2->sy;
    const int32_t v = x0 * y1 - x1 * y0;
    /* a precise corner is less than 2 from its whole-pixel one, so each difference moves by less
     * than 4 and the area by less than 4 (|x0| + |y1| + |x1| + |y0|) + 32: past that, the precise
     * area has the same sign and needs no working out */
    if (precise_cull && ml_abs(v) <= 4 * (ml_abs(x0) + ml_abs(y0) + ml_abs(x1) + ml_abs(y1)) + 40 &&
        (p0->flag & p1->flag & p2->flag & 1u))
        return ml_nclip_precise(p0, p1, p2, v);
    return v;
}

static inline __attribute__((always_inline)) void ml_pgxp(uint8_t *k, MlPw *pw, int at, const RtpEntry *e)
{
    const uint32_t v = (uint32_t)(uint16_t)e->sx | (uint32_t)(uint16_t)e->sy << 16;
    ml_w32(k + at, v);
    if (pw) {
        MlPw *t = &pw[at >> 2];
        const int ok = (int)(e->flag & 1u);
        t->value = v;
        t->x = ok ? e->px : 0.0f;
        t->y = ok ? e->py : 0.0f;
        t->w = ok ? e->pw : 0.0f;
    }
}

static inline __attribute__((always_inline)) void ml_run(CPU *c, const int kind)
{
    const MlKind *const K = &ml_kind[kind];
    const int quad = K->xy[3] != 0;
    const uint32_t s0 = c->r[16], s2 = c->r[18], s5 = c->r[21], s7 = c->r[23], gp = c->r[28], sp = c->r[29];
    uint32_t n = c->r[22];
    int64_t room;

    if (!rc_on || g_gpu_route || g_trace_calls)
        return;
    room = (int64_t)(c->next_event - c->cycles) - (int64_t)CYC(420) - 1;    /* (a polygon costs 386 at most) */
    if (room <= 0)
        return;
    if (room > 0x7FFFFFFF)
        room = 0x7FFFFFFF;
    if ((s0 | s2 | s5 | s7 | gp | sp) & 3u || (int32_t)n <= 0 || n > 0x8000u)
        return;
    if (!RAM_HIT(s0) || !RAM_HIT(s2) || !RAM_HIT(s5) || !RAM_HIT(s5 + 0x80000u) || !RAM_HIT(s7) ||
        !RAM_HIT(gp + 628u) ||
        /* (the stack: the renderer 8001C0D4 moves it to the scratchpad) */
        !(RAM_HIT(sp + 16u) || ((sp + 16u) & 0x7FFFFC00u) == 0x1F800000u))
        return;
    if ((s0 & 0x1FFFFFu) + n * K->pkt > 0x200000u || (s2 & 0x1FFFFFu) + n * K->prim > 0x200000u ||
        (s7 & 0x1FFFFFu) + 0x10040u > 0x200000u)
        return;

    rc_check();
    const uint32_t gen = rc_gen, genh = rc_genh;
    const int32_t budget = (int32_t)room;
    const uint32_t want = (uint32_t)(K->code | 1u) << 24 | 0x010000u;
    /* the blocks' cycles, each rounded as the recompiled code rounds it */
    const uint32_t c1 = CYC(1), c2 = CYC(2), c5 = CYC(5), c6 = CYC(6), c7 = CYC(7), c8 = CYC(8), c9 = CYC(9);
    const uint32_t ca = c2 + c9 + CYC(K->ca), cb = CYC(K->cb), cp = CYC(20), cd = CYC(K->cd), ce = CYC(23), cf = CYC(K->cf);
    const uint32_t cend = c2 + (K->mid ? CYC(17) : c8) + CYC(25), cbit = K->mid ? c9 : c8;
    const int cue_safe = (int64_t)(g.dqb < 0 ? -(int64_t)g.dqb : g.dqb) + (int64_t)(g.dqa < 0 ? -g.dqa : g.dqa) * 0x1FFFF
                         <= INT64_C(0x7FFFFFFF);
    const uint8_t *prim = g_ram + (s2 & 0x1FFFFFu);
    uint8_t *k = g_ram + (s0 & 0x1FFFFFu);
    uint8_t *const ot = g_ram + (s7 & 0x1FFFFFu);
    MlPw *pw = g_pgxp ? (MlPw *)gpu_pgxp_base() + ((s0 & 0x1FFFFFu) >> 2) : NULL;
    const int32_t zsf = quad ? g.zsf4 : g.zsf3;
    uint32_t used = 0, drawn = 0, count = 0, hits = 0, called = 0;
    const uint32_t n0 = n;
    RtpEntry keep[4];
    const RtpEntry *e[4] = { NULL, NULL, NULL, NULL };
    /* for the GTE's state at the end */
    uint32_t junk = 0, vx[4] = { 0 }, vz[4] = { 0 }, last_mac0 = 0, otz = 0;
    uint16_t sz_before = g.sz[3];
    uint32_t zflag = 0;
    int stage = 0;                          /* the last command: 1 RTPT, 2 NCLIP, 3 RTPS, 4 AVSZ */

    for (;; prim += K->prim) {
        if (n == 0)
            break;
        const uint32_t hdr = ml_r32(prim);
        if ((hdr & 0xFDFF0000u) != want || (int32_t)used >= budget)
            break;
        __builtin_prefetch(prim + 64);
        n--;
        used += ca;
        if (stage)
            sz_before = e[stage >= 3 && quad ? 3 : 2]->sz;

/* corner i: its vector, its projection (kept aside if a later corner takes its place in the table) */
#define ML_CORNER(i) do { \
            const uint32_t va_ = (s5 + ((uint32_t)*(const uint16_t *)(const void *)(prim + K->vi + 2 * (i)) << 3)) & 0x1FFFFCu; \
            const uint32_t k0_ = ml_r32(g_ram + va_), z_ = ml_r32(g_ram + ((va_ + 4) & 0x1FFFFCu)) & 0xFFFFu, k1_ = z_ | 1u << 16; \
            RtpEntry *t_ = &rc_tab[((k0_ * 0x9E3779B1u) ^ (k1_ * 0x85EBCA77u) ^ genh) >> (32 - RC_BITS)]; \
            vx[i] = k0_; \
            vz[i] = z_; \
            if (LIKELY(t_->k0 == k0_ && t_->gen == gen && t_->k1 == k1_)) \
                hits++; \
            else { \
                for (int j_ = 0; j_ < (i); j_++) \
                    if (e[j_] == t_) { \
                        keep[j_] = *t_; \
                        e[j_] = &keep[j_]; \
                    } \
                ml_miss(t_, k0_, k1_); \
            } \
            e[i] = t_; \
            count++; \
        } while (0)

        ML_CORNER(0);
        ML_CORNER(1);
        ML_CORNER(2);
        stage = 1;
        ml_w32(k + K->a[0][0], ml_r32(prim + K->a[0][1]));
        if (K->a[1][0])
            ml_w32(k + K->a[1][0], ml_r32(prim + K->a[1][1]));
        {
            uint32_t f = e[0]->flag | e[1]->flag | e[2]->flag;
            if (UNLIKELY((f & FLAG_ERROR_SRC) || !cue_safe)) {
                int32_t m0;
                int16_t i0;
                f = ml_flag(f | ml_cue(e[2]->q, &m0, &i0));
                if (f & FLAG_ERROR) {
                    junk = f;
                    continue;
                }
            }
        }

        const int32_t area = ml_nclip(e[0], e[1], e[2]);
        stage = 2;
        last_mac0 = junk = (uint32_t)area;
        used += cb;
        if (K->b[0])
            ml_w32(k + K->b[0], ml_r32(prim + K->b[1]));
        const uint8_t code = (uint8_t)(((hdr >> 24) & 2u) | K->code);
        if (K->code_at == 1)
            k[7] = code;
        if (area <= 0)
            continue;

        ml_pgxp(k, pw, K->xy[0], e[0]);
        ml_pgxp(k, pw, K->xy[1], e[1]);
        ml_pgxp(k, pw, K->xy[2], e[2]);
        const uint32_t x0 = (uint32_t)(e[0]->sx + 19), x1 = (uint32_t)(e[1]->sx + 19), x2 = (uint32_t)(e[2]->sx + 19);
        uint32_t zsum;
        if (!quad) {                        /* 8001D21C */
            used += cp;
            called = 0x8001D21Cu;
            if (x0 + 1u < 419u)
                used += c8 + c1;
            else if (x1 + 1u < 419u)
                used += c8 + c8;
            else if (x2 + 1u < 419u)
                used += c8 + c8 + c8;
            else {
                used += c8 + c8 + c8 + c2 + c2;
                continue;
            }
            if (x0 < 339u)
                used += c5 + c2 + c2;
            else if (x1 < 339u)
                used += c5 + c6 + c2 + c2;
            else {
                used += c5 + c6 + c5 + c2;
                if (x2 >= 339u)
                    continue;
            }
            zsum = (uint32_t)e[0]->sz + e[1]->sz + e[2]->sz;
        } else {
            ML_CORNER(3);
            stage = 3;
            used += cd;
            if (K->d[0])
                ml_w32(k + K->d[0], ml_r32(prim + K->d[1]));
            if (K->code_at == 2)
                k[7] = code;
            {
                uint32_t f = e[3]->flag;
                int32_t m0;
                int16_t i0;
                if (UNLIKELY((f & FLAG_ERROR_SRC) || !cue_safe)) {
                    f = ml_flag(f | ml_cue(e[3]->q, &m0, &i0));
                    if (f & FLAG_ERROR) {
                        junk = f;
                        continue;
                    }
                }
            }
            ml_pgxp(k, pw, K->xy[3], e[3]);
            const uint32_t x3 = (uint32_t)(e[3]->sx + 19);
            used += ce;                     /* 8001D2D8 */
            called = 0x8001D2D8u;
            if (x0 < 339u)
                used += c7 + c2 + c2;
            else if (x1 < 339u)
                used += c7 + c6 + c2 + c2;
            else if (x2 < 339u)
                used += c7 + c6 + c6 + c2 + c2;
            else {
                used += c7 + c6 + c6 + c5 + c2;
                if (x3 >= 339u) {
                    int32_t m0;             /* (the word still holds the RTPS's FLAG) */
                    int16_t i0;
                    junk = ml_flag(e[3]->flag | ml_cue(e[3]->q, &m0, &i0));
                    continue;
                }
            }
            zsum = (uint32_t)e[0]->sz + e[1]->sz + e[2]->sz + e[3]->sz;
        }

        const int64_t m = (int64_t)zsf * (int32_t)zsum, z = m >> 12;     /* AVSZ3 / AVSZ4 */
        stage = 4;
        last_mac0 = (uint32_t)m;
        zflag = m > INT64_C(0x7FFFFFFF) ? FLAG_MAC0_POS : m < -INT64_C(0x80000000) ? FLAG_MAC0_NEG : 0;
        if (z < 0 || z > 0xFFFF)
            zflag |= FLAG_SZ_OTZ;
        otz = z < 0 ? 0 : z > 0xFFFF ? 0xFFFF : (uint32_t)z;
        used += cf;
        for (int i = 0; i < 4; i++)
            if (K->e[i][0])
                ml_w32(k + K->e[i][0], ml_r32(prim + K->e[i][1]));
        if (K->code_at == 0)
            k[7] = code;
        uint32_t d = otz;
        if (!(hdr & 0x8000u)) {
            d += 35u;
            used += c9;
        }
        if (hdr & 0x4000u) {
            d += 1u;
            used += cbit;
        }
        junk = d;
        used += cend;
        uint8_t *const o = ot + (d & ~3u);
        const uint32_t next = ml_r32(o);
        ml_w32(k, (next & 0xFFFFFFu) | (uint32_t)K->tag << 24);
        ml_w32(o, (s0 + drawn * K->pkt) & 0xFFFFFFu);
        drawn++;
        k += K->pkt;
        if (pw)
            pw += K->pkt >> 2;
#undef ML_CORNER
    }
    if (n == n0)
        return;

    c->r[16] = s0 + drawn * K->pkt;
    c->r[18] = s2 + (n0 - n) * K->prim;
    c->r[22] = n;
    c->cycles += used;
    if (called)
        c->cur_func = called;
    MEM_W32(sp + 16u, junk);
    if (drawn)
        MEM_W16(gp + 628u, MEM_R16(gp + 628u) + drawn);
    rtp_count += count;
    rc_hits += hits;

    /* the GTE as the last polygon's commands leave it */
    const int top = quad && stage >= 3 ? 3 : 2;       /* the last corner projected */
    for (int i = 0; i < 3; i++) {
        const int j = i == 0 && top == 3 ? 3 : i;
        g.v[i][0] = (int16_t)vx[j];
        g.v[i][1] = (int16_t)(vx[j] >> 16);
        g.v[i][2] = (int16_t)vz[j];
        const RtpEntry *t = e[top - 2 + i];
        g.sxy[i][0] = t->sx;
        g.sxy[i][1] = t->sy;
        pg[i].ok = (int)(t->flag & 1u);
        pg[i].x = t->px;
        pg[i].y = t->py;
        pg[i].w = t->pw;
        g.sz[i + 1] = t->sz;
        g.mac[i + 1] = e[top]->mac[i];
    }
    g.sz[0] = top == 3 ? e[0]->sz : sz_before;
    g.ir[1] = e[top]->ir1;
    g.ir[2] = e[top]->ir2;
    g.ir[3] = e[top]->ir3;
    int32_t m0;
    int16_t i0;
    const uint32_t cf0 = ml_cue(e[top]->q, &m0, &i0);
    g.ir[0] = i0;
    if (drawn)
        g.otz = (uint16_t)otz;
    if (stage == 1) {
        g.mac[0] = m0;
        g.flag = ml_flag(e[0]->flag | e[1]->flag | e[2]->flag | cf0);
    } else if (stage == 3) {
        g.mac[0] = m0;
        g.flag = ml_flag(e[3]->flag | cf0);
    } else {
        g.mac[0] = (int32_t)last_mac0;
        g.flag = stage == 2 ? 0 : ml_flag(zflag);
    }
}

#define ML_FN(i) static __attribute__((noinline)) void ml_run##i(CPU *c) { ml_run(c, i); }
ML_FN(0) ML_FN(1) ML_FN(2) ML_FN(3) ML_FN(4) ML_FN(5) ML_FN(6) ML_FN(7)
void model_run(CPU *c, int kind)
{
    static void (*const fn[8])(CPU *) = { ml_run0, ml_run1, ml_run2, ml_run3, ml_run4, ml_run5, ml_run6, ml_run7 };
    fn[kind](c);
}
#endif
