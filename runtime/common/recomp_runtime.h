#ifndef TUMBLEBUGS_RECOMP_RUNTIME_H
#define TUMBLEBUGS_RECOMP_RUNTIME_H

#include <math.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* x86 EFLAGS bit masks */
#define RECOMP_FLAG_CF 0x00000001u
#define RECOMP_FLAG_PF 0x00000004u
#define RECOMP_FLAG_ZF 0x00000040u
#define RECOMP_FLAG_SF 0x00000080u
#define RECOMP_FLAG_DF 0x00000400u
#define RECOMP_FLAG_OF 0x00000800u

typedef struct RecompTryFrame {
    struct RecompTryFrame* prev;
    uint32_t funcinfo_va;
    uint32_t entry_esp;
    uint32_t resume_va;
    jmp_buf  jb;
} RecompTryFrame;

typedef struct CpuContext {
    uint8_t* mem;       /* Base pointer of 4 GB PROT_NONE mmap guest arena */
    uint32_t eax;
    uint32_t ecx;
    uint32_t edx;
    uint32_t ebx;
    uint32_t esp;
    uint32_t ebp;
    uint32_t esi;
    uint32_t edi;
    uint32_t eflags;
    uint32_t fs0;       /* Per-thread Win32 SEH chain head (fs:[0]) */
    uint32_t teb_self;  /* Guest VA of fake TIB (fs:[0x18]) */
    double   st[8];     /* x87 FPU stack */
    int32_t  st_top;    /* Current TOP (0..7) */
    uint16_t fpu_cw;    /* Default 0x027F (53-bit, round-to-nearest) */
    uint16_t fpu_sw;    /* C0=0x0100, C1=0x0200, C2=0x0400, C3=0x4000 */
    uint32_t last_error;
    RecompTryFrame* eh_top; /* Host stack of active MSVC try/catch frames */
} CpuContext;

/* Runtime dispatch & trap callbacks */
void recomp_dispatch(CpuContext* ctx, uint32_t va);
void recomp_dispatch_external(CpuContext* ctx, uint32_t va);
void recomp_import_call(CpuContext* ctx, uint32_t iat_va, const char* dll, const char* sym);
void recomp_unimplemented(CpuContext* ctx, uint32_t va, const char* msg);
void recomp_cpuid(CpuContext* ctx);
void recomp_rdtsc(CpuContext* ctx);
void recomp_setjmp_save(CpuContext* ctx, uint32_t env_va, jmp_buf* host_jb, uint32_t ret_va);
void recomp_setjmp_restore(CpuContext* ctx, int val);
void recomp_longjmp(CpuContext* ctx);

static inline void recomp_try_push(CpuContext* ctx, RecompTryFrame* f) {
    f->prev = ctx->eh_top;
    ctx->eh_top = f;
}

static inline void recomp_try_pop(CpuContext* ctx, RecompTryFrame* f) {
    if (ctx->eh_top == f) {
        ctx->eh_top = f->prev;
        return;
    }
    RecompTryFrame* cur = ctx->eh_top;
    while (cur && cur->prev) {
        if (cur->prev == f) {
            cur->prev = f->prev;
            return;
        }
        cur = cur->prev;
    }
}

/* ---------- Guest Memory Accessors ---------- */

static inline uint8_t mem_rd8(const uint8_t* mem, uint32_t addr) { return mem[addr]; }
static inline uint16_t mem_rd16(const uint8_t* mem, uint32_t addr) {
    uint16_t v; memcpy(&v, mem + addr, 2); return v;
}
static inline uint32_t mem_rd32(const uint8_t* mem, uint32_t addr) {
    uint32_t v; memcpy(&v, mem + addr, 4); return v;
}
static inline uint64_t mem_rd64(const uint8_t* mem, uint32_t addr) {
    uint64_t v; memcpy(&v, mem + addr, 8); return v;
}

static inline void mem_wr8(uint8_t* mem, uint32_t addr, uint8_t v) { mem[addr] = v; }
static inline void mem_wr16(uint8_t* mem, uint32_t addr, uint16_t v) { memcpy(mem + addr, &v, 2); }
static inline void mem_wr32(uint8_t* mem, uint32_t addr, uint32_t v) { memcpy(mem + addr, &v, 4); }
static inline void mem_wr64(uint8_t* mem, uint32_t addr, uint64_t v) { memcpy(mem + addr, &v, 8); }

static inline float mem_rd_f32(const uint8_t* mem, uint32_t addr) {
    float v; memcpy(&v, mem + addr, 4); return v;
}
static inline double mem_rd_f64(const uint8_t* mem, uint32_t addr) {
    double v; memcpy(&v, mem + addr, 8); return v;
}
static inline void mem_wr_f32(uint8_t* mem, uint32_t addr, float v) { memcpy(mem + addr, &v, 4); }
static inline void mem_wr_f64(uint8_t* mem, uint32_t addr, double v) { memcpy(mem + addr, &v, 8); }

static inline double mem_rd_f80_to_f64(const uint8_t* mem, uint32_t addr) {
    uint64_t mant = 0;
    uint16_t se = 0;
    memcpy(&mant, mem + addr, 8);
    memcpy(&se, mem + addr + 8, 2);
    int sign = (se >> 15) & 1;
    int exp = se & 0x7FFF;
    double res = 0.0;
    if (exp == 0) {
        res = (mant == 0) ? 0.0 : ldexp((double)mant, -16382 - 63);
    } else if (exp == 0x7FFF) {
        res = ((mant & 0x7FFFFFFFFFFFFFFFULL) == 0) ? INFINITY : NAN;
    } else {
        res = ldexp((double)mant, exp - 16383 - 63);
    }
    return sign ? -res : res;
}

static inline void mem_wr_f64_to_f80(uint8_t* mem, uint32_t addr, double v) {
    uint64_t bits = 0;
    memcpy(&bits, &v, 8);
    uint16_t sign = (uint16_t)((bits >> 63) & 1u);
    uint32_t exp64 = (uint32_t)((bits >> 52) & 0x7FFu);
    uint64_t frac64 = bits & 0x000FFFFFFFFFFFFFULL;
    uint16_t se = 0;
    uint64_t mant = 0;
    if (exp64 == 0) {
        if (frac64 == 0) {
            se = (uint16_t)(sign << 15);
            mant = 0;
        } else {
            int e = -1022;
            double m = frexp(fabs(v), &e);
            se = (uint16_t)((sign << 15) | (uint16_t)(e - 1 + 16383));
            mant = (uint64_t)ldexp(m, 64);
        }
    } else if (exp64 == 0x7FFu) {
        se = (uint16_t)((sign << 15) | 0x7FFFu);
        mant = (frac64 == 0) ? 0x8000000000000000ULL : (0xC000000000000000ULL | (frac64 << 11));
    } else {
        se = (uint16_t)((sign << 15) | (uint16_t)(exp64 - 1023 + 16383));
        mant = 0x8000000000000000ULL | (frac64 << 11);
    }
    memcpy(mem + addr, &mant, 8);
    memcpy(mem + addr + 8, &se, 2);
}

/* ---------- FS Segment (Win32 TIB) ---------- */

static inline uint32_t fs_rd32(const CpuContext* ctx, uint32_t off) {
    if (off == 0) return ctx->fs0;
    if (off == 0x18) return ctx->teb_self;
    return mem_rd32(ctx->mem, ctx->teb_self + off);
}

static inline void fs_wr32(CpuContext* ctx, uint32_t off, uint32_t v) {
    if (off == 0) {
        ctx->fs0 = v;
        if (ctx->teb_self) mem_wr32(ctx->mem, ctx->teb_self, v);
        return;
    }
    if (off == 0x18) {
        ctx->teb_self = v;
        return;
    }
    mem_wr32(ctx->mem, ctx->teb_self + off, v);
}

/* ---------- Stack Helpers ---------- */

static inline void push32(CpuContext* ctx, uint32_t v) {
    ctx->esp -= 4u;
    mem_wr32(ctx->mem, ctx->esp, v);
}
static inline uint32_t pop32(CpuContext* ctx) {
    uint32_t v = mem_rd32(ctx->mem, ctx->esp);
    ctx->esp += 4u;
    return v;
}
static inline void push16(CpuContext* ctx, uint16_t v) {
    ctx->esp -= 2u;
    mem_wr16(ctx->mem, ctx->esp, v);
}
static inline uint16_t pop16(CpuContext* ctx) {
    uint16_t v = mem_rd16(ctx->mem, ctx->esp);
    ctx->esp += 2u;
    return v;
}

/* ---------- Partial Register Helpers ---------- */

static inline uint8_t  reg_get8l(uint32_t r) { return (uint8_t)(r & 0xFFu); }
static inline uint8_t  reg_get8h(uint32_t r) { return (uint8_t)((r >> 8) & 0xFFu); }
static inline uint16_t reg_get16(uint32_t r) { return (uint16_t)(r & 0xFFFFu); }

static inline void reg_set8l(uint32_t* r, uint8_t v)  { *r = (*r & ~0xFFu) | (uint32_t)v; }
static inline void reg_set8h(uint32_t* r, uint8_t v)  { *r = (*r & ~0xFF00u) | ((uint32_t)v << 8); }
static inline void reg_set16(uint32_t* r, uint16_t v) { *r = (*r & ~0xFFFFu) | (uint32_t)v; }

/* ---------- Flags ---------- */

static inline uint32_t recomp_pf(uint8_t v) {
    return __builtin_parity((unsigned)v) ? 0u : RECOMP_FLAG_PF;
}

static inline void set_szp8(CpuContext* ctx, uint8_t r) {
    ctx->eflags = (ctx->eflags & ~(RECOMP_FLAG_SF | RECOMP_FLAG_ZF | RECOMP_FLAG_PF))
                | ((r & 0x80u) ? RECOMP_FLAG_SF : 0u)
                | (r == 0u ? RECOMP_FLAG_ZF : 0u)
                | recomp_pf(r);
}

static inline void set_szp16(CpuContext* ctx, uint16_t r) {
    ctx->eflags = (ctx->eflags & ~(RECOMP_FLAG_SF | RECOMP_FLAG_ZF | RECOMP_FLAG_PF))
                | ((r & 0x8000u) ? RECOMP_FLAG_SF : 0u)
                | (r == 0u ? RECOMP_FLAG_ZF : 0u)
                | recomp_pf((uint8_t)r);
}

static inline void set_szp32(CpuContext* ctx, uint32_t r) {
    ctx->eflags = (ctx->eflags & ~(RECOMP_FLAG_SF | RECOMP_FLAG_ZF | RECOMP_FLAG_PF))
                | ((r & 0x80000000u) ? RECOMP_FLAG_SF : 0u)
                | (r == 0u ? RECOMP_FLAG_ZF : 0u)
                | recomp_pf((uint8_t)r);
}

static inline void set_cf_of(CpuContext* ctx, bool cf, bool of) {
    ctx->eflags = (ctx->eflags & ~(RECOMP_FLAG_CF | RECOMP_FLAG_OF))
                | (cf ? RECOMP_FLAG_CF : 0u)
                | (of ? RECOMP_FLAG_OF : 0u);
}

static inline bool cc_cf(const CpuContext* c) { return (c->eflags & RECOMP_FLAG_CF) != 0; }
static inline bool cc_pf(const CpuContext* c) { return (c->eflags & RECOMP_FLAG_PF) != 0; }
static inline bool cc_zf(const CpuContext* c) { return (c->eflags & RECOMP_FLAG_ZF) != 0; }
static inline bool cc_sf(const CpuContext* c) { return (c->eflags & RECOMP_FLAG_SF) != 0; }
static inline bool cc_of(const CpuContext* c) { return (c->eflags & RECOMP_FLAG_OF) != 0; }

static inline bool cc_e(const CpuContext* c)   { return cc_zf(c); }
static inline bool cc_ne(const CpuContext* c)  { return !cc_zf(c); }
static inline bool cc_b(const CpuContext* c)   { return cc_cf(c); }
static inline bool cc_ae(const CpuContext* c)  { return !cc_cf(c); }
static inline bool cc_be(const CpuContext* c)  { return cc_cf(c) || cc_zf(c); }
static inline bool cc_a(const CpuContext* c)   { return !cc_cf(c) && !cc_zf(c); }
static inline bool cc_s(const CpuContext* c)   { return cc_sf(c); }
static inline bool cc_ns(const CpuContext* c)  { return !cc_sf(c); }
static inline bool cc_p(const CpuContext* c)   { return cc_pf(c); }
static inline bool cc_np(const CpuContext* c)  { return !cc_pf(c); }
static inline bool cc_o(const CpuContext* c)   { return cc_of(c); }
static inline bool cc_no(const CpuContext* c)  { return !cc_of(c); }
static inline bool cc_l(const CpuContext* c)   { return cc_sf(c) != cc_of(c); }
static inline bool cc_ge(const CpuContext* c)  { return cc_sf(c) == cc_of(c); }
static inline bool cc_le(const CpuContext* c)  { return cc_zf(c) || (cc_sf(c) != cc_of(c)); }
static inline bool cc_g(const CpuContext* c)   { return !cc_zf(c) && (cc_sf(c) == cc_of(c)); }

/* ---------- ALU Operations ---------- */

static inline uint8_t alu_add8(CpuContext* ctx, uint8_t a, uint8_t b) {
    uint32_t sum = (uint32_t)a + (uint32_t)b;
    uint8_t r = (uint8_t)sum;
    set_szp8(ctx, r);
    set_cf_of(ctx, sum > 0xFFu, (((a ^ r) & (b ^ r)) & 0x80u) != 0);
    return r;
}
static inline uint16_t alu_add16(CpuContext* ctx, uint16_t a, uint16_t b) {
    uint32_t sum = (uint32_t)a + (uint32_t)b;
    uint16_t r = (uint16_t)sum;
    set_szp16(ctx, r);
    set_cf_of(ctx, sum > 0xFFFFu, (((a ^ r) & (b ^ r)) & 0x8000u) != 0);
    return r;
}
static inline uint32_t alu_add32(CpuContext* ctx, uint32_t a, uint32_t b) {
    uint64_t sum = (uint64_t)a + (uint64_t)b;
    uint32_t r = (uint32_t)sum;
    set_szp32(ctx, r);
    set_cf_of(ctx, sum > 0xFFFFFFFFULL, (((a ^ r) & (b ^ r)) & 0x80000000u) != 0);
    return r;
}

static inline uint8_t alu_adc8(CpuContext* ctx, uint8_t a, uint8_t b) {
    uint32_t sum = (uint32_t)a + (uint32_t)b + (cc_cf(ctx) ? 1u : 0u);
    uint8_t r = (uint8_t)sum;
    set_szp8(ctx, r);
    set_cf_of(ctx, sum > 0xFFu, (((a ^ r) & (b ^ r)) & 0x80u) != 0);
    return r;
}
static inline uint16_t alu_adc16(CpuContext* ctx, uint16_t a, uint16_t b) {
    uint32_t sum = (uint32_t)a + (uint32_t)b + (cc_cf(ctx) ? 1u : 0u);
    uint16_t r = (uint16_t)sum;
    set_szp16(ctx, r);
    set_cf_of(ctx, sum > 0xFFFFu, (((a ^ r) & (b ^ r)) & 0x8000u) != 0);
    return r;
}
static inline uint32_t alu_adc32(CpuContext* ctx, uint32_t a, uint32_t b) {
    uint64_t sum = (uint64_t)a + (uint64_t)b + (cc_cf(ctx) ? 1ULL : 0ULL);
    uint32_t r = (uint32_t)sum;
    set_szp32(ctx, r);
    set_cf_of(ctx, sum > 0xFFFFFFFFULL, (((a ^ r) & (b ^ r)) & 0x80000000u) != 0);
    return r;
}

static inline uint8_t alu_sub8(CpuContext* ctx, uint8_t a, uint8_t b) {
    uint8_t r = (uint8_t)(a - b);
    set_szp8(ctx, r);
    set_cf_of(ctx, a < b, (((a ^ b) & (a ^ r)) & 0x80u) != 0);
    return r;
}
static inline uint16_t alu_sub16(CpuContext* ctx, uint16_t a, uint16_t b) {
    uint16_t r = (uint16_t)(a - b);
    set_szp16(ctx, r);
    set_cf_of(ctx, a < b, (((a ^ b) & (a ^ r)) & 0x8000u) != 0);
    return r;
}
static inline uint32_t alu_sub32(CpuContext* ctx, uint32_t a, uint32_t b) {
    uint32_t r = a - b;
    set_szp32(ctx, r);
    set_cf_of(ctx, a < b, (((a ^ b) & (a ^ r)) & 0x80000000u) != 0);
    return r;
}

static inline uint8_t alu_sbb8(CpuContext* ctx, uint8_t a, uint8_t b) {
    uint32_t bin = cc_cf(ctx) ? 1u : 0u;
    uint8_t r = (uint8_t)((uint32_t)a - (uint32_t)b - bin);
    set_szp8(ctx, r);
    set_cf_of(ctx, (uint32_t)a < (uint32_t)b + bin, (((a ^ b) & (a ^ r)) & 0x80u) != 0);
    return r;
}
static inline uint16_t alu_sbb16(CpuContext* ctx, uint16_t a, uint16_t b) {
    uint32_t bin = cc_cf(ctx) ? 1u : 0u;
    uint16_t r = (uint16_t)((uint32_t)a - (uint32_t)b - bin);
    set_szp16(ctx, r);
    set_cf_of(ctx, (uint32_t)a < (uint32_t)b + bin, (((a ^ b) & (a ^ r)) & 0x8000u) != 0);
    return r;
}
static inline uint32_t alu_sbb32(CpuContext* ctx, uint32_t a, uint32_t b) {
    uint64_t bin = cc_cf(ctx) ? 1ULL : 0ULL;
    uint64_t rhs = (uint64_t)b + bin;
    uint32_t r = (uint32_t)((uint64_t)a - rhs);
    set_szp32(ctx, r);
    set_cf_of(ctx, (uint64_t)a < rhs, (((a ^ b) & (a ^ r)) & 0x80000000u) != 0);
    return r;
}

static inline uint8_t alu_inc8(CpuContext* ctx, uint8_t a) {
    uint8_t r = (uint8_t)(a + 1u);
    set_szp8(ctx, r);
    ctx->eflags = (ctx->eflags & ~RECOMP_FLAG_OF) | (a == 0x7Fu ? RECOMP_FLAG_OF : 0u);
    return r;
}
static inline uint16_t alu_inc16(CpuContext* ctx, uint16_t a) {
    uint16_t r = (uint16_t)(a + 1u);
    set_szp16(ctx, r);
    ctx->eflags = (ctx->eflags & ~RECOMP_FLAG_OF) | (a == 0x7FFFu ? RECOMP_FLAG_OF : 0u);
    return r;
}
static inline uint32_t alu_inc32(CpuContext* ctx, uint32_t a) {
    uint32_t r = a + 1u;
    set_szp32(ctx, r);
    ctx->eflags = (ctx->eflags & ~RECOMP_FLAG_OF) | (a == 0x7FFFFFFFu ? RECOMP_FLAG_OF : 0u);
    return r;
}

static inline uint8_t alu_dec8(CpuContext* ctx, uint8_t a) {
    uint8_t r = (uint8_t)(a - 1u);
    set_szp8(ctx, r);
    ctx->eflags = (ctx->eflags & ~RECOMP_FLAG_OF) | (a == 0x80u ? RECOMP_FLAG_OF : 0u);
    return r;
}
static inline uint16_t alu_dec16(CpuContext* ctx, uint16_t a) {
    uint16_t r = (uint16_t)(a - 1u);
    set_szp16(ctx, r);
    ctx->eflags = (ctx->eflags & ~RECOMP_FLAG_OF) | (a == 0x8000u ? RECOMP_FLAG_OF : 0u);
    return r;
}
static inline uint32_t alu_dec32(CpuContext* ctx, uint32_t a) {
    uint32_t r = a - 1u;
    set_szp32(ctx, r);
    ctx->eflags = (ctx->eflags & ~RECOMP_FLAG_OF) | (a == 0x80000000u ? RECOMP_FLAG_OF : 0u);
    return r;
}

static inline uint8_t  alu_neg8(CpuContext* ctx, uint8_t a)   { return alu_sub8(ctx, 0, a); }
static inline uint16_t alu_neg16(CpuContext* ctx, uint16_t a) { return alu_sub16(ctx, 0, a); }
static inline uint32_t alu_neg32(CpuContext* ctx, uint32_t a) { return alu_sub32(ctx, 0, a); }

static inline uint8_t alu_logic8(CpuContext* ctx, uint8_t r) {
    set_szp8(ctx, r); set_cf_of(ctx, false, false); return r;
}
static inline uint16_t alu_logic16(CpuContext* ctx, uint16_t r) {
    set_szp16(ctx, r); set_cf_of(ctx, false, false); return r;
}
static inline uint32_t alu_logic32(CpuContext* ctx, uint32_t r) {
    set_szp32(ctx, r); set_cf_of(ctx, false, false); return r;
}

/* ---------- Shifts & Rotates ---------- */

static inline uint8_t alu_shl8(CpuContext* ctx, uint8_t a, uint8_t cnt) {
    uint32_t c = cnt & 31u; if (!c) return a;
    uint8_t r = (uint8_t)((uint32_t)a << c);
    bool cf = (c <= 8u) ? (((a >> (8u - c)) & 1u) != 0) : false;
    bool of = (c == 1u) ? ((((r >> 7) & 1u) != 0) != cf) : false;
    set_szp8(ctx, r); set_cf_of(ctx, cf, of); return r;
}
static inline uint16_t alu_shl16(CpuContext* ctx, uint16_t a, uint8_t cnt) {
    uint32_t c = cnt & 31u; if (!c) return a;
    uint16_t r = (uint16_t)((uint32_t)a << c);
    bool cf = (c <= 16u) ? (((a >> (16u - c)) & 1u) != 0) : false;
    bool of = (c == 1u) ? ((((r >> 15) & 1u) != 0) != cf) : false;
    set_szp16(ctx, r); set_cf_of(ctx, cf, of); return r;
}
static inline uint32_t alu_shl32(CpuContext* ctx, uint32_t a, uint8_t cnt) {
    uint32_t c = cnt & 31u; if (!c) return a;
    uint32_t r = a << c;
    bool cf = ((a >> (32u - c)) & 1u) != 0;
    bool of = (c == 1u) ? ((((r >> 31) & 1u) != 0) != cf) : false;
    set_szp32(ctx, r); set_cf_of(ctx, cf, of); return r;
}

static inline uint8_t alu_shr8(CpuContext* ctx, uint8_t a, uint8_t cnt) {
    uint32_t c = cnt & 31u; if (!c) return a;
    uint8_t r = (c < 8u) ? (uint8_t)(a >> c) : 0u;
    bool cf = (c <= 8u) ? (((a >> (c - 1u)) & 1u) != 0) : false;
    bool of = (c == 1u) ? ((a & 0x80u) != 0) : false;
    set_szp8(ctx, r); set_cf_of(ctx, cf, of); return r;
}
static inline uint16_t alu_shr16(CpuContext* ctx, uint16_t a, uint8_t cnt) {
    uint32_t c = cnt & 31u; if (!c) return a;
    uint16_t r = (c < 16u) ? (uint16_t)(a >> c) : 0u;
    bool cf = (c <= 16u) ? (((a >> (c - 1u)) & 1u) != 0) : false;
    bool of = (c == 1u) ? ((a & 0x8000u) != 0) : false;
    set_szp16(ctx, r); set_cf_of(ctx, cf, of); return r;
}
static inline uint32_t alu_shr32(CpuContext* ctx, uint32_t a, uint8_t cnt) {
    uint32_t c = cnt & 31u; if (!c) return a;
    uint32_t r = a >> c;
    bool cf = ((a >> (c - 1u)) & 1u) != 0;
    bool of = (c == 1u) ? ((a & 0x80000000u) != 0) : false;
    set_szp32(ctx, r); set_cf_of(ctx, cf, of); return r;
}

static inline uint8_t alu_sar8(CpuContext* ctx, uint8_t a, uint8_t cnt) {
    uint32_t c = cnt & 31u; if (!c) return a;
    int32_t sa = (int8_t)a;
    uint8_t r = (c < 8u) ? (uint8_t)(sa >> c) : (sa < 0 ? 0xFFu : 0u);
    bool cf = ((sa >> ((c <= 8u) ? (c - 1u) : 7u)) & 1) != 0;
    set_szp8(ctx, r); set_cf_of(ctx, cf, false); return r;
}
static inline uint16_t alu_sar16(CpuContext* ctx, uint16_t a, uint8_t cnt) {
    uint32_t c = cnt & 31u; if (!c) return a;
    int32_t sa = (int16_t)a;
    uint16_t r = (c < 16u) ? (uint16_t)(sa >> c) : (sa < 0 ? 0xFFFFu : 0u);
    bool cf = ((sa >> ((c <= 16u) ? (c - 1u) : 15u)) & 1) != 0;
    set_szp16(ctx, r); set_cf_of(ctx, cf, false); return r;
}
static inline uint32_t alu_sar32(CpuContext* ctx, uint32_t a, uint8_t cnt) {
    uint32_t c = cnt & 31u; if (!c) return a;
    int32_t sa = (int32_t)a;
    uint32_t r = (uint32_t)(sa >> c);
    bool cf = ((sa >> (c - 1u)) & 1) != 0;
    set_szp32(ctx, r); set_cf_of(ctx, cf, false); return r;
}

static inline uint8_t alu_rol8(CpuContext* ctx, uint8_t a, uint8_t cnt) {
    uint32_t c = (cnt & 31u) & 7u; if (!(cnt & 31u)) return a;
    uint8_t r = c ? (uint8_t)((a << c) | (a >> (8u - c))) : a;
    bool cf = (r & 1u) != 0;
    bool of = ((cnt & 31u) == 1u) ? ((((r >> 7) & 1u) != 0) != cf) : cc_of(ctx);
    set_cf_of(ctx, cf, of); return r;
}
static inline uint16_t alu_rol16(CpuContext* ctx, uint16_t a, uint8_t cnt) {
    uint32_t c = (cnt & 31u) & 15u; if (!(cnt & 31u)) return a;
    uint16_t r = c ? (uint16_t)((a << c) | (a >> (16u - c))) : a;
    bool cf = (r & 1u) != 0;
    bool of = ((cnt & 31u) == 1u) ? ((((r >> 15) & 1u) != 0) != cf) : cc_of(ctx);
    set_cf_of(ctx, cf, of); return r;
}
static inline uint32_t alu_rol32(CpuContext* ctx, uint32_t a, uint8_t cnt) {
    uint32_t c = cnt & 31u; if (!c) return a;
    uint32_t r = (a << c) | (a >> (32u - c));
    bool cf = (r & 1u) != 0;
    bool of = (c == 1u) ? ((((r >> 31) & 1u) != 0) != cf) : cc_of(ctx);
    set_cf_of(ctx, cf, of); return r;
}

static inline uint8_t alu_ror8(CpuContext* ctx, uint8_t a, uint8_t cnt) {
    uint32_t c = (cnt & 31u) & 7u; if (!(cnt & 31u)) return a;
    uint8_t r = c ? (uint8_t)((a >> c) | (a << (8u - c))) : a;
    bool cf = (r & 0x80u) != 0;
    bool of = ((cnt & 31u) == 1u) ? ((((r >> 7) ^ (r >> 6)) & 1u) != 0) : cc_of(ctx);
    set_cf_of(ctx, cf, of); return r;
}
static inline uint16_t alu_ror16(CpuContext* ctx, uint16_t a, uint8_t cnt) {
    uint32_t c = (cnt & 31u) & 15u; if (!(cnt & 31u)) return a;
    uint16_t r = c ? (uint16_t)((a >> c) | (a << (16u - c))) : a;
    bool cf = (r & 0x8000u) != 0;
    bool of = ((cnt & 31u) == 1u) ? ((((r >> 15) ^ (r >> 14)) & 1u) != 0) : cc_of(ctx);
    set_cf_of(ctx, cf, of); return r;
}
static inline uint32_t alu_ror32(CpuContext* ctx, uint32_t a, uint8_t cnt) {
    uint32_t c = cnt & 31u; if (!c) return a;
    uint32_t r = (a >> c) | (a << (32u - c));
    bool cf = (r & 0x80000000u) != 0;
    bool of = (c == 1u) ? ((((r >> 31) ^ (r >> 30)) & 1u) != 0) : cc_of(ctx);
    set_cf_of(ctx, cf, of); return r;
}

static inline uint8_t alu_rcl8(CpuContext* ctx, uint8_t a, uint8_t cnt) {
    uint32_t c = (cnt & 31u) % 9u; if (!c) return a;
    uint32_t val9 = (uint32_t)a | (cc_cf(ctx) ? 0x100u : 0u);
    uint32_t rot9 = ((val9 << c) | (val9 >> (9u - c))) & 0x1FFu;
    uint8_t r = (uint8_t)(rot9 & 0xFFu);
    bool cf = (rot9 & 0x100u) != 0;
    bool of = ((cnt & 31u) == 1u) ? ((((r >> 7) & 1u) != 0) != cf) : cc_of(ctx);
    set_cf_of(ctx, cf, of); return r;
}
static inline uint16_t alu_rcl16(CpuContext* ctx, uint16_t a, uint8_t cnt) {
    uint32_t c = (cnt & 31u) % 17u; if (!c) return a;
    uint32_t val17 = (uint32_t)a | (cc_cf(ctx) ? 0x10000u : 0u);
    uint32_t rot17 = ((val17 << c) | (val17 >> (17u - c))) & 0x1FFFFu;
    uint16_t r = (uint16_t)(rot17 & 0xFFFFu);
    bool cf = (rot17 & 0x10000u) != 0;
    bool of = ((cnt & 31u) == 1u) ? ((((r >> 15) & 1u) != 0) != cf) : cc_of(ctx);
    set_cf_of(ctx, cf, of); return r;
}
static inline uint32_t alu_rcl32(CpuContext* ctx, uint32_t a, uint8_t cnt) {
    uint32_t c = cnt & 31u; if (!c) return a;
    uint64_t val33 = (uint64_t)a | (cc_cf(ctx) ? (1ULL << 32) : 0ULL);
    uint64_t rot33 = ((val33 << c) | (val33 >> (33u - c))) & 0x1FFFFFFFFULL;
    uint32_t r = (uint32_t)(rot33 & 0xFFFFFFFFULL);
    bool cf = (rot33 & (1ULL << 32)) != 0;
    bool of = (c == 1u) ? ((((r >> 31) & 1u) != 0) != cf) : cc_of(ctx);
    set_cf_of(ctx, cf, of); return r;
}

static inline uint8_t alu_rcr8(CpuContext* ctx, uint8_t a, uint8_t cnt) {
    uint32_t c = (cnt & 31u) % 9u; if (!c) return a;
    uint32_t val9 = (uint32_t)a | (cc_cf(ctx) ? 0x100u : 0u);
    uint32_t rot9 = ((val9 >> c) | (val9 << (9u - c))) & 0x1FFu;
    uint8_t r = (uint8_t)(rot9 & 0xFFu);
    bool cf = (rot9 & 0x100u) != 0;
    bool of = ((cnt & 31u) == 1u) ? ((((r >> 7) ^ (r >> 6)) & 1u) != 0) : cc_of(ctx);
    set_cf_of(ctx, cf, of); return r;
}
static inline uint16_t alu_rcr16(CpuContext* ctx, uint16_t a, uint8_t cnt) {
    uint32_t c = (cnt & 31u) % 17u; if (!c) return a;
    uint32_t val17 = (uint32_t)a | (cc_cf(ctx) ? 0x10000u : 0u);
    uint32_t rot17 = ((val17 >> c) | (val17 << (17u - c))) & 0x1FFFFu;
    uint16_t r = (uint16_t)(rot17 & 0xFFFFu);
    bool cf = (rot17 & 0x10000u) != 0;
    bool of = ((cnt & 31u) == 1u) ? ((((r >> 15) ^ (r >> 14)) & 1u) != 0) : cc_of(ctx);
    set_cf_of(ctx, cf, of); return r;
}
static inline uint32_t alu_rcr32(CpuContext* ctx, uint32_t a, uint8_t cnt) {
    uint32_t c = cnt & 31u; if (!c) return a;
    uint64_t val33 = (uint64_t)a | (cc_cf(ctx) ? (1ULL << 32) : 0ULL);
    uint64_t rot33 = ((val33 >> c) | (val33 << (33u - c))) & 0x1FFFFFFFFULL;
    uint32_t r = (uint32_t)(rot33 & 0xFFFFFFFFULL);
    bool cf = (rot33 & (1ULL << 32)) != 0;
    bool of = (c == 1u) ? ((((r >> 31) ^ (r >> 30)) & 1u) != 0) : cc_of(ctx);
    set_cf_of(ctx, cf, of); return r;
}

static inline uint16_t alu_shld16(CpuContext* ctx, uint16_t dst, uint16_t src, uint8_t cnt) {
    uint32_t c = cnt & 31u; if (!c) return dst;
    uint32_t wide = ((uint32_t)dst << 16) | (uint32_t)src;
    uint16_t r = (uint16_t)((wide << c) >> 16);
    bool cf = ((wide >> (32u - c)) & 1u) != 0;
    set_szp16(ctx, r); set_cf_of(ctx, cf, (((r ^ dst) & 0x8000u) != 0)); return r;
}
static inline uint32_t alu_shld32(CpuContext* ctx, uint32_t dst, uint32_t src, uint8_t cnt) {
    uint32_t c = cnt & 31u; if (!c) return dst;
    uint32_t r = (dst << c) | (src >> (32u - c));
    bool cf = ((dst >> (32u - c)) & 1u) != 0;
    set_szp32(ctx, r); set_cf_of(ctx, cf, (((r ^ dst) & 0x80000000u) != 0)); return r;
}
static inline uint16_t alu_shrd16(CpuContext* ctx, uint16_t dst, uint16_t src, uint8_t cnt) {
    uint32_t c = cnt & 31u; if (!c) return dst;
    uint32_t wide = ((uint32_t)src << 16) | (uint32_t)dst;
    uint16_t r = (uint16_t)(wide >> c);
    bool cf = ((wide >> (c - 1u)) & 1u) != 0;
    set_szp16(ctx, r); set_cf_of(ctx, cf, (((r ^ dst) & 0x8000u) != 0)); return r;
}
static inline uint32_t alu_shrd32(CpuContext* ctx, uint32_t dst, uint32_t src, uint8_t cnt) {
    uint32_t c = cnt & 31u; if (!c) return dst;
    uint32_t r = (dst >> c) | (src << (32u - c));
    bool cf = ((dst >> (c - 1u)) & 1u) != 0;
    set_szp32(ctx, r); set_cf_of(ctx, cf, (((r ^ dst) & 0x80000000u) != 0)); return r;
}

/* ---------- Bit Test & Scan ---------- */

static inline uint32_t alu_bt32(CpuContext* ctx, uint32_t a, uint32_t bit) {
    bool cf = ((a >> (bit & 31u)) & 1u) != 0;
    ctx->eflags = (ctx->eflags & ~RECOMP_FLAG_CF) | (cf ? RECOMP_FLAG_CF : 0u);
    return a;
}
static inline uint32_t alu_bts32(CpuContext* ctx, uint32_t a, uint32_t bit) {
    alu_bt32(ctx, a, bit); return a | (1u << (bit & 31u));
}
static inline uint32_t alu_btr32(CpuContext* ctx, uint32_t a, uint32_t bit) {
    alu_bt32(ctx, a, bit); return a & ~(1u << (bit & 31u));
}
static inline uint32_t alu_btc32(CpuContext* ctx, uint32_t a, uint32_t bit) {
    alu_bt32(ctx, a, bit); return a ^ (1u << (bit & 31u));
}
static inline uint16_t alu_bt16(CpuContext* ctx, uint16_t a, uint16_t bit) {
    bool cf = ((a >> (bit & 15u)) & 1u) != 0;
    ctx->eflags = (ctx->eflags & ~RECOMP_FLAG_CF) | (cf ? RECOMP_FLAG_CF : 0u);
    return a;
}
static inline uint16_t alu_bts16(CpuContext* ctx, uint16_t a, uint16_t bit) {
    alu_bt16(ctx, a, bit); return (uint16_t)(a | (1u << (bit & 15u)));
}
static inline uint16_t alu_btr16(CpuContext* ctx, uint16_t a, uint16_t bit) {
    alu_bt16(ctx, a, bit); return (uint16_t)(a & ~(1u << (bit & 15u)));
}
static inline uint16_t alu_btc16(CpuContext* ctx, uint16_t a, uint16_t bit) {
    alu_bt16(ctx, a, bit); return (uint16_t)(a ^ (1u << (bit & 15u)));
}

static inline void alu_bt_mem32(CpuContext* ctx, uint32_t ea, int32_t bit) {
    uint32_t word_ea = ea + (uint32_t)((bit >> 5) * 4);
    uint32_t v = mem_rd32(ctx->mem, word_ea);
    alu_bt32(ctx, v, (uint32_t)(bit & 31));
}
static inline void alu_bts_mem32(CpuContext* ctx, uint32_t ea, int32_t bit) {
    uint32_t word_ea = ea + (uint32_t)((bit >> 5) * 4);
    mem_wr32(ctx->mem, word_ea, alu_bts32(ctx, mem_rd32(ctx->mem, word_ea), (uint32_t)(bit & 31)));
}
static inline void alu_btr_mem32(CpuContext* ctx, uint32_t ea, int32_t bit) {
    uint32_t word_ea = ea + (uint32_t)((bit >> 5) * 4);
    mem_wr32(ctx->mem, word_ea, alu_btr32(ctx, mem_rd32(ctx->mem, word_ea), (uint32_t)(bit & 31)));
}
static inline void alu_btc_mem32(CpuContext* ctx, uint32_t ea, int32_t bit) {
    uint32_t word_ea = ea + (uint32_t)((bit >> 5) * 4);
    mem_wr32(ctx->mem, word_ea, alu_btc32(ctx, mem_rd32(ctx->mem, word_ea), (uint32_t)(bit & 31)));
}
static inline void alu_bt_mem16(CpuContext* ctx, uint32_t ea, int32_t bit) { alu_bt_mem32(ctx, ea, bit); }
static inline void alu_bts_mem16(CpuContext* ctx, uint32_t ea, int32_t bit) { alu_bts_mem32(ctx, ea, bit); }
static inline void alu_btr_mem16(CpuContext* ctx, uint32_t ea, int32_t bit) { alu_btr_mem32(ctx, ea, bit); }
static inline void alu_btc_mem16(CpuContext* ctx, uint32_t ea, int32_t bit) { alu_btc_mem32(ctx, ea, bit); }

static inline bool alu_bsf32(CpuContext* ctx, uint32_t v, uint32_t* out) {
    if (v == 0) { ctx->eflags |= RECOMP_FLAG_ZF; return false; }
    ctx->eflags &= ~RECOMP_FLAG_ZF; *out = (uint32_t)__builtin_ctz(v); return true;
}
static inline bool alu_bsr32(CpuContext* ctx, uint32_t v, uint32_t* out) {
    if (v == 0) { ctx->eflags |= RECOMP_FLAG_ZF; return false; }
    ctx->eflags &= ~RECOMP_FLAG_ZF; *out = (uint32_t)(31 - __builtin_clz(v)); return true;
}
static inline bool alu_bsf16(CpuContext* ctx, uint16_t v, uint32_t* out) { return alu_bsf32(ctx, (uint32_t)v, out); }
static inline bool alu_bsr16(CpuContext* ctx, uint16_t v, uint32_t* out) { return alu_bsr32(ctx, (uint32_t)v, out); }

/* ---------- Multiply / Divide ---------- */

static inline void alu_mul8(CpuContext* ctx, uint8_t op) {
    uint16_t p = (uint16_t)reg_get8l(ctx->eax) * (uint16_t)op;
    reg_set16(&ctx->eax, p); bool ov = (p >> 8) != 0; set_cf_of(ctx, ov, ov);
}
static inline void alu_mul16(CpuContext* ctx, uint16_t op) {
    uint32_t p = (uint32_t)reg_get16(ctx->eax) * (uint32_t)op;
    reg_set16(&ctx->eax, (uint16_t)p); reg_set16(&ctx->edx, (uint16_t)(p >> 16));
    bool ov = (p >> 16) != 0; set_cf_of(ctx, ov, ov);
}
static inline void alu_mul32(CpuContext* ctx, uint32_t op) {
    uint64_t p = (uint64_t)ctx->eax * (uint64_t)op;
    ctx->eax = (uint32_t)p; ctx->edx = (uint32_t)(p >> 32);
    bool ov = ctx->edx != 0; set_cf_of(ctx, ov, ov);
}

static inline void alu_imul8_1(CpuContext* ctx, uint8_t op) {
    int16_t p = (int16_t)(int8_t)reg_get8l(ctx->eax) * (int16_t)(int8_t)op;
    reg_set16(&ctx->eax, (uint16_t)p);
    bool ov = (p != (int16_t)(int8_t)(p & 0xFF)); set_cf_of(ctx, ov, ov);
}
static inline void alu_imul16_1(CpuContext* ctx, uint16_t op) {
    int32_t p = (int32_t)(int16_t)reg_get16(ctx->eax) * (int32_t)(int16_t)op;
    reg_set16(&ctx->eax, (uint16_t)p); reg_set16(&ctx->edx, (uint16_t)((uint32_t)p >> 16));
    bool ov = (p != (int32_t)(int16_t)(p & 0xFFFF)); set_cf_of(ctx, ov, ov);
}
static inline void alu_imul32_1(CpuContext* ctx, uint32_t op) {
    int64_t p = (int64_t)(int32_t)ctx->eax * (int64_t)(int32_t)op;
    ctx->eax = (uint32_t)p; ctx->edx = (uint32_t)((uint64_t)p >> 32);
    bool ov = (p != (int64_t)(int32_t)ctx->eax); set_cf_of(ctx, ov, ov);
}
static inline uint16_t alu_imul16(CpuContext* ctx, uint16_t a, uint16_t b) {
    int32_t p = (int32_t)(int16_t)a * (int32_t)(int16_t)b;
    uint16_t r = (uint16_t)p;
    bool ov = (p != (int32_t)(int16_t)r); set_cf_of(ctx, ov, ov); return r;
}
static inline uint32_t alu_imul32(CpuContext* ctx, uint32_t a, uint32_t b) {
    int64_t p = (int64_t)(int32_t)a * (int64_t)(int32_t)b;
    uint32_t r = (uint32_t)p;
    bool ov = (p != (int64_t)(int32_t)r); set_cf_of(ctx, ov, ov); return r;
}

static inline void alu_div8(CpuContext* ctx, uint8_t op) {
    uint16_t num = reg_get16(ctx->eax);
    reg_set8l(&ctx->eax, (uint8_t)(num / op)); reg_set8h(&ctx->eax, (uint8_t)(num % op));
}
static inline void alu_div16(CpuContext* ctx, uint16_t op) {
    uint32_t num = ((uint32_t)reg_get16(ctx->edx) << 16) | reg_get16(ctx->eax);
    reg_set16(&ctx->eax, (uint16_t)(num / op)); reg_set16(&ctx->edx, (uint16_t)(num % op));
}
static inline void alu_div32(CpuContext* ctx, uint32_t op) {
    uint64_t num = ((uint64_t)ctx->edx << 32) | ctx->eax;
    ctx->eax = (uint32_t)(num / op); ctx->edx = (uint32_t)(num % op);
}
static inline void alu_idiv8(CpuContext* ctx, uint8_t op) {
    int16_t num = (int16_t)reg_get16(ctx->eax); int8_t d = (int8_t)op;
    reg_set8l(&ctx->eax, (uint8_t)(int8_t)(num / d)); reg_set8h(&ctx->eax, (uint8_t)(int8_t)(num % d));
}
static inline void alu_idiv16(CpuContext* ctx, uint16_t op) {
    int32_t num = (int32_t)(((uint32_t)reg_get16(ctx->edx) << 16) | reg_get16(ctx->eax)); int16_t d = (int16_t)op;
    reg_set16(&ctx->eax, (uint16_t)(int16_t)(num / d)); reg_set16(&ctx->edx, (uint16_t)(int16_t)(num % d));
}
static inline void alu_idiv32(CpuContext* ctx, uint32_t op) {
    int64_t num = (int64_t)(((uint64_t)ctx->edx << 32) | ctx->eax); int32_t d = (int32_t)op;
    ctx->eax = (uint32_t)(int32_t)(num / d); ctx->edx = (uint32_t)(int32_t)(num % d);
}

/* ---------- String Operations ---------- */

static inline int32_t str_step(const CpuContext* ctx, int32_t sz) {
    return (ctx->eflags & RECOMP_FLAG_DF) ? -sz : sz;
}
static inline void op_movsb(CpuContext* ctx) {
    mem_wr8(ctx->mem, ctx->edi, mem_rd8(ctx->mem, ctx->esi));
    int32_t d = str_step(ctx, 1); ctx->esi += (uint32_t)d; ctx->edi += (uint32_t)d;
}
static inline void op_movsw(CpuContext* ctx) {
    mem_wr16(ctx->mem, ctx->edi, mem_rd16(ctx->mem, ctx->esi));
    int32_t d = str_step(ctx, 2); ctx->esi += (uint32_t)d; ctx->edi += (uint32_t)d;
}
static inline void op_movsd_str(CpuContext* ctx) {
    mem_wr32(ctx->mem, ctx->edi, mem_rd32(ctx->mem, ctx->esi));
    int32_t d = str_step(ctx, 4); ctx->esi += (uint32_t)d; ctx->edi += (uint32_t)d;
}
static inline void op_rep_movsb(CpuContext* ctx) {
    uint32_t n = ctx->ecx; if (!n) return;
    if (!(ctx->eflags & RECOMP_FLAG_DF)) {
        memmove(ctx->mem + ctx->edi, ctx->mem + ctx->esi, n);
        ctx->esi += n; ctx->edi += n; ctx->ecx = 0; return;
    }
    while (ctx->ecx--) op_movsb(ctx);
    ctx->ecx = 0;
}
static inline void op_rep_movsw(CpuContext* ctx) {
    uint32_t n = ctx->ecx; if (!n) return;
    if (!(ctx->eflags & RECOMP_FLAG_DF)) {
        memmove(ctx->mem + ctx->edi, ctx->mem + ctx->esi, (size_t)n * 2u);
        ctx->esi += n * 2u; ctx->edi += n * 2u; ctx->ecx = 0; return;
    }
    while (ctx->ecx--) op_movsw(ctx);
    ctx->ecx = 0;
}
static inline void op_rep_movsd(CpuContext* ctx) {
    uint32_t n = ctx->ecx; if (!n) return;
    if (!(ctx->eflags & RECOMP_FLAG_DF)) {
        memmove(ctx->mem + ctx->edi, ctx->mem + ctx->esi, (size_t)n * 4u);
        ctx->esi += n * 4u; ctx->edi += n * 4u; ctx->ecx = 0; return;
    }
    while (ctx->ecx--) op_movsd_str(ctx);
    ctx->ecx = 0;
}
static inline void op_stosb(CpuContext* ctx) {
    mem_wr8(ctx->mem, ctx->edi, reg_get8l(ctx->eax));
    ctx->edi += (uint32_t)str_step(ctx, 1);
}
static inline void op_stosw(CpuContext* ctx) {
    mem_wr16(ctx->mem, ctx->edi, reg_get16(ctx->eax));
    ctx->edi += (uint32_t)str_step(ctx, 2);
}
static inline void op_stosd(CpuContext* ctx) {
    mem_wr32(ctx->mem, ctx->edi, ctx->eax);
    ctx->edi += (uint32_t)str_step(ctx, 4);
}
static inline void op_rep_stosb(CpuContext* ctx) {
    uint32_t n = ctx->ecx; if (!n) return;
    if (!(ctx->eflags & RECOMP_FLAG_DF)) {
        memset(ctx->mem + ctx->edi, reg_get8l(ctx->eax), n);
        ctx->edi += n; ctx->ecx = 0; return;
    }
    while (ctx->ecx--) op_stosb(ctx);
    ctx->ecx = 0;
}
static inline void op_rep_stosw(CpuContext* ctx) {
    while (ctx->ecx) { op_stosw(ctx); ctx->ecx--; }
}
static inline void op_rep_stosd(CpuContext* ctx) {
    while (ctx->ecx) { op_stosd(ctx); ctx->ecx--; }
}
static inline void op_lodsb(CpuContext* ctx) {
    reg_set8l(&ctx->eax, mem_rd8(ctx->mem, ctx->esi));
    ctx->esi += (uint32_t)str_step(ctx, 1);
}
static inline void op_lodsw(CpuContext* ctx) {
    reg_set16(&ctx->eax, mem_rd16(ctx->mem, ctx->esi));
    ctx->esi += (uint32_t)str_step(ctx, 2);
}
static inline void op_lodsd(CpuContext* ctx) {
    ctx->eax = mem_rd32(ctx->mem, ctx->esi);
    ctx->esi += (uint32_t)str_step(ctx, 4);
}
static inline void op_scasb(CpuContext* ctx) {
    uint8_t b = mem_rd8(ctx->mem, ctx->edi);
    ctx->edi += (uint32_t)str_step(ctx, 1);
    (void)alu_sub8(ctx, reg_get8l(ctx->eax), b);
}
static inline void op_scasd(CpuContext* ctx) {
    uint32_t b = mem_rd32(ctx->mem, ctx->edi);
    ctx->edi += (uint32_t)str_step(ctx, 4);
    (void)alu_sub32(ctx, ctx->eax, b);
}
static inline void op_cmpsb(CpuContext* ctx) {
    uint8_t a = mem_rd8(ctx->mem, ctx->esi);
    uint8_t b = mem_rd8(ctx->mem, ctx->edi);
    int32_t d = str_step(ctx, 1); ctx->esi += (uint32_t)d; ctx->edi += (uint32_t)d;
    (void)alu_sub8(ctx, a, b);
}
static inline void op_cmpsw(CpuContext* ctx) {
    uint16_t a = mem_rd16(ctx->mem, ctx->esi);
    uint16_t b = mem_rd16(ctx->mem, ctx->edi);
    int32_t d = str_step(ctx, 2); ctx->esi += (uint32_t)d; ctx->edi += (uint32_t)d;
    (void)alu_sub16(ctx, a, b);
}
static inline void op_cmpsd(CpuContext* ctx) {
    uint32_t a = mem_rd32(ctx->mem, ctx->esi);
    uint32_t b = mem_rd32(ctx->mem, ctx->edi);
    int32_t d = str_step(ctx, 4); ctx->esi += (uint32_t)d; ctx->edi += (uint32_t)d;
    (void)alu_sub32(ctx, a, b);
}
static inline void op_repne_scasb(CpuContext* ctx) {
    uint8_t al = reg_get8l(ctx->eax);
    int32_t d = str_step(ctx, 1);
    while (ctx->ecx) {
        uint8_t b = mem_rd8(ctx->mem, ctx->edi);
        ctx->edi += (uint32_t)d; ctx->ecx--;
        (void)alu_sub8(ctx, al, b);
        if (cc_zf(ctx)) break;
    }
}
static inline void op_repne_scasd(CpuContext* ctx) {
    int32_t d = str_step(ctx, 4);
    while (ctx->ecx) {
        uint32_t b = mem_rd32(ctx->mem, ctx->edi);
        ctx->edi += (uint32_t)d; ctx->ecx--;
        (void)alu_sub32(ctx, ctx->eax, b);
        if (cc_zf(ctx)) break;
    }
}
static inline void op_repe_cmpsb(CpuContext* ctx) {
    int32_t d = str_step(ctx, 1);
    while (ctx->ecx) {
        uint8_t a = mem_rd8(ctx->mem, ctx->esi);
        uint8_t b = mem_rd8(ctx->mem, ctx->edi);
        ctx->esi += (uint32_t)d; ctx->edi += (uint32_t)d; ctx->ecx--;
        (void)alu_sub8(ctx, a, b);
        if (!cc_zf(ctx)) break;
    }
}
static inline void op_repe_cmpsw(CpuContext* ctx) {
    int32_t d = str_step(ctx, 2);
    while (ctx->ecx) {
        uint16_t a = mem_rd16(ctx->mem, ctx->esi);
        uint16_t b = mem_rd16(ctx->mem, ctx->edi);
        ctx->esi += (uint32_t)d; ctx->edi += (uint32_t)d; ctx->ecx--;
        (void)alu_sub16(ctx, a, b);
        if (!cc_zf(ctx)) break;
    }
}
static inline void op_repe_cmpsd(CpuContext* ctx) {
    int32_t d = str_step(ctx, 4);
    while (ctx->ecx) {
        uint32_t a = mem_rd32(ctx->mem, ctx->esi);
        uint32_t b = mem_rd32(ctx->mem, ctx->edi);
        ctx->esi += (uint32_t)d; ctx->edi += (uint32_t)d; ctx->ecx--;
        (void)alu_sub32(ctx, a, b);
        if (!cc_zf(ctx)) break;
    }
}

/* ---------- x87 FPU Helpers ---------- */

static inline double* fpu_st(CpuContext* ctx, int i) {
    return &ctx->st[(ctx->st_top + i) & 7];
}
static inline void fpu_push(CpuContext* ctx, double v) {
    ctx->st_top = (ctx->st_top - 1) & 7;
    ctx->st[ctx->st_top] = v;
}
static inline double fpu_pop(CpuContext* ctx) {
    double v = ctx->st[ctx->st_top];
    ctx->st_top = (ctx->st_top + 1) & 7;
    return v;
}

static inline void fpu_cmp(CpuContext* ctx, double a, double b) {
    uint16_t cc = 0;
    if (isnan(a) || isnan(b)) cc = 0x4500u;
    else if (a < b)           cc = 0x0100u;
    else if (a == b)          cc = 0x4000u;
    else                      cc = 0x0000u;
    ctx->fpu_sw = (uint16_t)((ctx->fpu_sw & ~0x4500u) | cc);
}

static inline void fpu_cmpi(CpuContext* ctx, double a, double b) {
    ctx->eflags &= ~(RECOMP_FLAG_ZF | RECOMP_FLAG_PF | RECOMP_FLAG_CF | RECOMP_FLAG_OF | RECOMP_FLAG_SF);
    if (isnan(a) || isnan(b)) {
        ctx->eflags |= (RECOMP_FLAG_ZF | RECOMP_FLAG_PF | RECOMP_FLAG_CF);
    } else if (a < b) {
        ctx->eflags |= RECOMP_FLAG_CF;
    } else if (a == b) {
        ctx->eflags |= RECOMP_FLAG_ZF;
    }
}

static inline void fpu_fxam(CpuContext* ctx) {
    double v = *fpu_st(ctx, 0);
    uint16_t cc = signbit(v) ? 0x0200u : 0u; /* C1 = sign */
    int cls = fpclassify(v);
    if (cls == FP_NAN)            cc |= 0x0100u;           /* C0=1, C2=0, C3=0 */
    else if (cls == FP_INFINITE)  cc |= 0x0500u;           /* C0=1, C2=1, C3=0 */
    else if (cls == FP_ZERO)      cc |= 0x4000u;           /* C0=0, C2=0, C3=1 */
    else if (cls == FP_SUBNORMAL) cc |= 0x4400u;           /* C0=0, C2=1, C3=1 */
    else                          cc |= 0x0400u;           /* Normal: C0=0, C2=1, C3=0 */
    ctx->fpu_sw = (uint16_t)((ctx->fpu_sw & ~0x4700u) | cc);
}

static inline void fpu_prem(CpuContext* ctx, bool ieee) {
    double a = *fpu_st(ctx, 0);
    double b = *fpu_st(ctx, 1);
    double q_f = ieee ? nearbyint(a / b) : trunc(a / b);
    double rem = ieee ? remainder(a, b) : fmod(a, b);
    *fpu_st(ctx, 0) = rem;
    int64_t q = (int64_t)q_f;
    uint16_t c = 0;
    if (q & 1) c |= 0x0200u;
    if (q & 2) c |= 0x4000u;
    if (q & 4) c |= 0x0100u;
    ctx->fpu_sw = (uint16_t)((ctx->fpu_sw & ~0x4700u) | c);
}

static inline uint16_t fpu_fnstsw(const CpuContext* ctx) {
    return (uint16_t)((ctx->fpu_sw & ~0x3800u) | (((uint16_t)ctx->st_top & 7u) << 11));
}

static inline void fpu_fnstenv(CpuContext* ctx, uint32_t ea) {
    memset(ctx->mem + ea, 0, 28);
    mem_wr32(ctx->mem, ea + 0, ctx->fpu_cw);
    mem_wr32(ctx->mem, ea + 4, fpu_fnstsw(ctx));
    mem_wr32(ctx->mem, ea + 8, 0xFFFFu);
}

static inline void fpu_fldenv(CpuContext* ctx, uint32_t ea) {
    ctx->fpu_cw = (uint16_t)mem_rd32(ctx->mem, ea + 0);
    uint16_t sw = (uint16_t)mem_rd32(ctx->mem, ea + 4);
    ctx->fpu_sw = sw;
    ctx->st_top = (int32_t)((sw >> 11) & 7u);
}

static inline double fpu_round_cw(const CpuContext* ctx, double v) {
    uint16_t rc = (uint16_t)((ctx->fpu_cw >> 10) & 3u);
    switch (rc) {
        case 0: return nearbyint(v);
        case 1: return floor(v);
        case 2: return ceil(v);
        default: return trunc(v);
    }
}

static inline int32_t fpu_to_i32(const CpuContext* ctx, double v) {
    double r = fpu_round_cw(ctx, v);
    if (isnan(r) || r < -2147483648.0 || r >= 2147483648.0) return (int32_t)0x80000000u;
    return (int32_t)r;
}
static inline int64_t fpu_to_i64(const CpuContext* ctx, double v) {
    double r = fpu_round_cw(ctx, v);
    if (isnan(r) || r < -9223372036854775808.0 || r >= 9223372036854775808.0) return (int64_t)0x8000000000000000ULL;
    return (int64_t)r;
}
static inline int16_t fpu_to_i16(const CpuContext* ctx, double v) {
    double r = fpu_round_cw(ctx, v);
    if (isnan(r) || r < -32768.0 || r >= 32768.0) return (int16_t)0x8000u;
    return (int16_t)r;
}

static inline void fpu_fsave(CpuContext* ctx, uint32_t ea) {
    memset(ctx->mem + ea, 0, 108);
    mem_wr32(ctx->mem, ea + 0, ctx->fpu_cw);
    mem_wr32(ctx->mem, ea + 4, fpu_fnstsw(ctx));
    mem_wr32(ctx->mem, ea + 8, 0xFFFFu);
    for (int i = 0; i < 8; ++i) {
        mem_wr_f64_to_f80(ctx->mem, ea + 28u + (uint32_t)(i * 10), *fpu_st(ctx, i));
    }
    ctx->st_top = 0;
    ctx->fpu_cw = 0x037Fu;
    ctx->fpu_sw = 0;
}

static inline void fpu_frstor(CpuContext* ctx, uint32_t ea) {
    ctx->fpu_cw = (uint16_t)mem_rd32(ctx->mem, ea + 0);
    uint16_t sw = (uint16_t)mem_rd32(ctx->mem, ea + 4);
    ctx->fpu_sw = sw;
    ctx->st_top = (int32_t)((sw >> 11) & 7u);
    for (int i = 0; i < 8; ++i) {
        *fpu_st(ctx, i) = mem_rd_f80_to_f64(ctx->mem, ea + 28u + (uint32_t)(i * 10));
    }
}

#ifdef __cplusplus
}
#endif

#endif /* TUMBLEBUGS_RECOMP_RUNTIME_H */
