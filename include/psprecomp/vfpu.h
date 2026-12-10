/* psprecomp — the VFPU.
 *
 * 128 single-precision registers, addressed as 8 matrices of 4x4. A single
 * 7-bit register field can name a scalar, a 2/3/4-element row, a column, or a
 * whole matrix, depending on the instruction's width bits and a transpose bit.
 *
 * ## Register layout
 *
 * The file is indexed `v[matrix*4 + column*32 + row]`. That looks arbitrary
 * and is not: it is the layout that makes a row and a column of the same
 * matrix alias the same storage the way the hardware does. A game that writes
 * a matrix by columns and reads it by rows -- which is exactly what a
 * transpose does -- only works if this matches.
 *
 * ## What is implemented, and what deliberately is not
 *
 * Measured against a real module (WTF's Lumberjack, 1276 VFPU-space words in
 * .text), the distribution is heavily skewed: quad load/store is 48% of it,
 * and vscl/vmul/vadd/vdot another 18%. Those, plus the compare/min/max family,
 * are implemented here and unit-tested.
 *
 * The **prefix** instructions are implemented too, as of the pspautotests
 * work. `vpfxs`/`vpfxt`/`vpfxd` compute nothing themselves -- they set a
 * register that rewrites the *operands of the next instruction*, swizzling
 * lanes, taking absolute values, substituting constants, negating, saturating
 * and masking lanes out of the write. An arithmetic op executed while a prefix
 * is pending computes something different from the same op without one, and
 * nothing in that op's own encoding says so.
 *
 * They were deliberately absent for a long time, and a pending prefix made the
 * next arithmetic op report and skip rather than compute a number that ignored
 * it -- loud beats plausible. That policy was right and it was also the last
 * thing standing between the VFPU and the hardware tests: pspgl's `glRotatef`
 * is two `vmov.p` under a `vpfxs` whose entire content is a lane negation, so
 * skipping them leaves the identity behind.
 *
 * Anything still missing traps the same way; see psp_vfpu_unimplemented.
 */
#ifndef PSPRECOMP_VFPU_H
#define PSPRECOMP_VFPU_H

#include "cpu.h"
#include "mem.h"

#include <stdint.h>
#include <stdio.h>      /* psp_vfpu_dump_cmps reports to a caller's stream */

#ifdef __cplusplus
extern "C" {
#endif

/* Resolve a 7-bit register field and width into up to four indices into
 * psp_cpu.v[]. Returns the number of lanes. */
int psp_vfpu_regs(uint32_t vreg, int size, int out[4]);

/* Load/store. Quad forms are 16-byte aligned on hardware; the address is
 * masked rather than faulting, which is what the hardware does. */
void psp_lv_s(uint32_t vt, uint32_t addr);
void psp_lv_q(uint32_t vt, uint32_t addr);
void psp_sv_s(uint32_t vt, uint32_t addr);
void psp_sv_q(uint32_t vt, uint32_t addr);

/* Unaligned quad load/store.
 *
 * A quad is 16-byte aligned, so a vector that straddles two of those blocks
 * takes two instructions: `lvl.q` fills the lanes at and below the address,
 * `lvr.q` the lanes at and above, and between them they move an arbitrarily
 * aligned quad. The lanes each one does not touch keep their old contents,
 * which is why both read the destination first. The store pair is the mirror.
 *
 * The address is *not* masked down: which lanes move is exactly what its low
 * bits select. */
void psp_lvl_q(uint32_t vt, uint32_t addr);
void psp_lvr_q(uint32_t vt, uint32_t addr);
void psp_svl_q(uint32_t vt, uint32_t addr);
void psp_svr_q(uint32_t vt, uint32_t addr);

/* Horizontal reductions to a single lane: vfad sums, vavg averages.
 *
 * Both are the same dot product against a constant vector on hardware -- ones
 * for vfad, 1/size for vavg -- which is why a single-lane vavg is zero rather
 * than the value itself: the constant for size 1 is 0, not 1. */
void psp_vfad(uint32_t vd, uint32_t vs, int size);
void psp_vavg(uint32_t vd, uint32_t vs, int size);

/* Pack four 8888 pixels into four 16-bit ones, two per destination lane.
 * `fmt` is 1 for 4444, 2 for 5551, 3 for 5650 -- the low two bits of the
 * instruction's rt field, which is where the hardware keeps it. */
void psp_vcolor(uint32_t vd, uint32_t vs, int fmt, int size);

/* The dot-product unit, over four lanes with the unused ones zero.
 *
 * Not a sum of products. The hardware computes all four products into a fixed
 * point format with two extra bits and round-to-odd, aligns them to the largest
 * exponent by truncation, sums those *exactly* as integers, and rounds once at
 * the end. A plain `a[0]*b[0] + a[1]*b[1] + ...` rounds four times and in a
 * different order, so it differs in the last bits -- and differs completely on
 * infinities, which the hardware resolves before summing rather than letting
 * them propagate through an intermediate.
 *
 * Everything that reduces a pair of vectors to one number goes through this:
 * vdot, vhdp, vdet, vcrsp/vqmul, vfad and vavg are all this unit with a
 * different second operand, which is how the hardware builds them too. */
float psp_vfpu_dot(const float a[4], const float b[4]);

/* ---- the simple cases, written into the game's code (emit.c) ---------------------------
 *
 * The same as psp_lv_q, psp_sv_q, psp_lv_s, psp_sv_s, vmov (psp_vunary) and psp_vdot, but
 * with the register numbers worked out by the C compiler (the instruction's operands are
 * constants), and without the trip through the operand prefixes when none is pending; with
 * one pending they call the functions. tests/test_vfpu.c compares them over every register. */
#ifndef psp_vfpu_inline            /* a build may fix it with -Dpsp_vfpu_inline=1 */
extern int psp_vfpu_inline;      /* 0: they call the functions, for an A/B in one run */
#endif

/* PSPRECOMP_COUNT_VFPU (a build option): one counter per operation the console
 * bench times (bench.c), so a count times the bench's cost is what it costs on
 * the device. Split by who ran it: 0 the game, 1 the GE walking display lists
 * (ge.c's psp_ge_walking). A count build runs with psp_vfpu_inline 0, so every
 * operation reaches vfpu.c and is counted there; the bench times the inline
 * forms, which is the cost each counted operation pays on the device.
 * profile.c reports them, nothing else reads them. */
enum { PSP_VFC_LV_Q, PSP_VFC_SV_Q, PSP_VFC_MTV, PSP_VFC_VMOV, PSP_VFC_VADD,
       PSP_VFC_VMUL, PSP_VFC_VSCL, PSP_VFC_VDOT, PSP_VFC_VCMP, PSP_VFC_VCMP_VAL,
       PSP_VFC_VI2F, PSP_VFC_VI2X, PSP_VFC_VTFM, PSP_VFC_SLOTS = 16 };
#ifdef PSPRECOMP_COUNT_VFPU
extern uint64_t psp_vfpu_counts[2][PSP_VFC_SLOTS];
extern const char *const psp_vfpu_count_names[PSP_VFC_SLOTS + 1];
#endif
void psp_lv_q(uint32_t vt, uint32_t addr);
void psp_sv_q(uint32_t vt, uint32_t addr);
void psp_lv_s(uint32_t vt, uint32_t addr);
void psp_sv_s(uint32_t vt, uint32_t addr);
void psp_vdot(uint32_t vd, uint32_t vs, uint32_t vt, int size);
void psp_vunary(int op, uint32_t vd, uint32_t vs, int size);
void psp_vfpu_note_dot(uint32_t vd, uint32_t vs, uint32_t vt, const float *sv, const float *tv, float result);

/* Lane i of vreg read as a vector of `size` lanes: psp_vfpu_regs's numbers. */
static inline int psp_vreg_at(uint32_t vreg, int size, int i) {
    const int mtx = (int)((vreg >> 2) & 7), col = (int)(vreg & 3);
    const int transpose = size == 1 ? 0 : (int)((vreg >> 5) & 1);
    const int row = size == 1 ? (int)((vreg >> 5) & 3) : size == 3 ? (int)((vreg >> 6) & 1) : (int)((vreg >> 5) & 2);
    const int step = (row + i) & 3;
    return transpose ? mtx * 4 + step * 32 + col : mtx * 4 + col * 32 + step;
}
static inline int psp_vfpu_no_prefix(void) {
    return psp_cpu.vfpu_ctrl[PSP_VFPU_PFXS] == 0xE4u && psp_cpu.vfpu_ctrl[PSP_VFPU_PFXT] == 0xE4u &&
           psp_cpu.vfpu_ctrl[PSP_VFPU_PFXD] == 0u;
}
static inline void psp_lv_q_i(uint32_t vt, uint32_t addr) {
    if (!psp_vfpu_inline) { psp_lv_q(vt, addr); return; }
    addr &= ~15u;
    for (int i = 0; i < 4; i++) psp_cpu.v[psp_vreg_at(vt, 4, i)] = psp_read_f32(addr + (uint32_t)i * 4);
}
static inline void psp_sv_q_i(uint32_t vt, uint32_t addr) {
    if (!psp_vfpu_inline) { psp_sv_q(vt, addr); return; }
    addr &= ~15u;
    for (int i = 0; i < 4; i++) psp_write_f32(addr + (uint32_t)i * 4, psp_cpu.v[psp_vreg_at(vt, 4, i)]);
}
static inline void psp_lv_s_i(uint32_t vt, uint32_t addr) { if (!psp_vfpu_inline) { psp_lv_s(vt, addr); return; } psp_cpu.v[psp_vreg_at(vt, 1, 0)] = psp_read_f32(addr & ~3u); }
static inline void psp_sv_s_i(uint32_t vt, uint32_t addr) { if (!psp_vfpu_inline) { psp_sv_s(vt, addr); return; } psp_write_f32(addr & ~3u, psp_cpu.v[psp_vreg_at(vt, 1, 0)]); }
static inline void psp_vmov_i(uint32_t vd, uint32_t vs, int size) {
    if (!psp_vfpu_inline || !psp_vfpu_no_prefix()) { psp_vunary(0 /* PSP_VU_MOV */, vd, vs, size); return; }
    float t[4];
    for (int i = 0; i < size; i++) t[i] = psp_cpu.v[psp_vreg_at(vs, size, i)];
    for (int i = 0; i < size; i++) psp_cpu.v[psp_vreg_at(vd, size, i)] = t[i];
}
void psp_vadd(uint32_t vd, uint32_t vs, uint32_t vt, int size);
void psp_vsub(uint32_t vd, uint32_t vs, uint32_t vt, int size);
void psp_vmul(uint32_t vd, uint32_t vs, uint32_t vt, int size);
void psp_vscl(uint32_t vd, uint32_t vs, uint32_t vt, int size);
void psp_vcmp(uint32_t cond, uint32_t vs, uint32_t vt, int size);
#ifndef psp_vfpu_cmp_rec                 /* a build may fix it with -Dpsp_vfpu_cmp_rec=0 */
extern int psp_vfpu_cmp_rec;
#endif

/* vfpu.c's vin, vout and sign_of: a denormal operand is a zero; a NaN result is 7F800001
 * with the sign the operation gives it, a denormal result a zero. */
static inline uint32_t psp_vbits(float f) { uint32_t b; __builtin_memcpy(&b, &f, 4); return b; }
static inline float psp_vfloat(uint32_t b) { float f; __builtin_memcpy(&f, &b, 4); return f; }
static inline float psp_vin(float f) {
    if (PSP_FAST_MATH) return f;
    const uint32_t b = psp_vbits(f);
    return (b & 0x7F800000u) ? f : psp_vfloat(b & 0x80000000u);
}
static inline float psp_vout(float r, uint32_t nan_sign) {
    if (PSP_FAST_MATH) return r;
    const uint32_t b = psp_vbits(r), e = b & 0x7F800000u;
    if (e == 0x7F800000u) return (b & 0x007FFFFFu) ? psp_vfloat(0x7F800001u | nan_sign) : r;
    return e ? r : psp_vfloat(b & 0x80000000u);
}
static inline uint32_t psp_vsign(float f) { return psp_vbits(f) & 0x80000000u; }

/* vadd, vsub, vmul (BINOP in vfpu.c) and vscl. Every source is read before any lane is written. */
#define PSP_VBIN_I(name, expr)                                                                   \
    static inline void psp_##name##_i(uint32_t vd, uint32_t vs, uint32_t vt, int size) {         \
        if (!psp_vfpu_inline || !psp_vfpu_no_prefix()) { psp_##name(vd, vs, vt, size); return; } \
        float out[4];                                                                            \
        for (int i = 0; i < size; i++) {                                                         \
            const float a = psp_cpu.v[psp_vreg_at(vs, size, i)], b = psp_cpu.v[psp_vreg_at(vt, size, i)]; \
            out[i] = (expr);                                                                     \
        }                                                                                        \
        for (int i = 0; i < size; i++) psp_cpu.v[psp_vreg_at(vd, size, i)] = out[i];             \
    }
PSP_VBIN_I(vadd, psp_vout(psp_vin(a) + psp_vin(b), 0))
PSP_VBIN_I(vsub, psp_vout(psp_vin(a) - psp_vin(b), 0))
PSP_VBIN_I(vmul, psp_vout(psp_vin(a) * psp_vin(b), psp_vsign(a) ^ psp_vsign(b)))
#undef PSP_VBIN_I
static inline void psp_vscl_i(uint32_t vd, uint32_t vs, uint32_t vt, int size) {
    if (!psp_vfpu_inline || !psp_vfpu_no_prefix()) { psp_vscl(vd, vs, vt, size); return; }
    const float k = psp_cpu.v[psp_vreg_at(vt, 1, 0)];
    float out[4];
    for (int i = 0; i < size; i++) {
        const float a = psp_cpu.v[psp_vreg_at(vs, size, i)];
        out[i] = psp_vout(psp_vin(a) * psp_vin(k), psp_vsign(a) ^ psp_vsign(k));
    }
    for (int i = 0; i < size; i++) psp_cpu.v[psp_vreg_at(vd, size, i)] = out[i];
}
/* vcmp: the condition is a constant, so the compiler keeps one case. */
static inline void psp_vcmp_i(uint32_t cond, uint32_t vs, uint32_t vt, int size) {
    if (!psp_vfpu_inline || !psp_vfpu_no_prefix() || psp_vfpu_cmp_rec) { psp_vcmp(cond, vs, vt, size); return; }
    uint32_t cc = 0;
    int all = 1, any = 0;
    for (int i = 0; i < size; i++) {
        const float a = psp_vin(psp_cpu.v[psp_vreg_at(vs, size, i)]), b = psp_vin(psp_cpu.v[psp_vreg_at(vt, size, i)]);
        const int a_nan = a != a, a_inf = !a_nan && (a > 3.4028235e38f || a < -3.4028235e38f);
        int r;
        switch (cond & 0xF) {
        case 0:  r = 0; break;
        case 1:  r = a == b; break;
        case 2:  r = a < b; break;
        case 3:  r = a <= b; break;
        case 4:  r = 1; break;
        case 5:  r = a != b; break;
        case 6:  r = a >= b; break;
        case 7:  r = a > b; break;
        case 8:  r = a == 0.0f; break;
        case 9:  r = a_nan; break;
        case 10: r = a_inf; break;
        case 11: r = a_nan || a_inf; break;
        case 12: r = a != 0.0f; break;
        case 13: r = !a_nan; break;
        case 14: r = !a_inf; break;
        default: r = !(a_nan || a_inf); break;
        }
        if (r) { cc |= 1u << i; any = 1; } else all = 0;
    }
    if (any) cc |= 1u << 4;
    if (all) cc |= 1u << 5;
    const uint32_t affected = (1u << 4) | (1u << 5) | ((1u << size) - 1u), before = psp_cpu.vfpu_cc;
    psp_cpu.vfpu_ctrl[PSP_VFPU_CC] = before;
    psp_cpu.vfpu_cc = (before & ~affected) | (cc & affected);
}
static inline void psp_vdot_i(uint32_t vd, uint32_t vs, uint32_t vt, int size) {
    if (!psp_vfpu_inline || !psp_vfpu_no_prefix()) { psp_vdot(vd, vs, vt, size); return; }
    float a[4] = { 0.0f, 0.0f, 0.0f, 0.0f }, b[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    for (int i = 0; i < size; i++) { a[i] = psp_cpu.v[psp_vreg_at(vs, size, i)]; b[i] = psp_cpu.v[psp_vreg_at(vt, size, i)]; }
    const float r = psp_vfpu_dot(a, b);
    psp_cpu.v[psp_vreg_at(vd, 1, 0)] = r;
    psp_vfpu_note_dot(vd, vs, vt, a, b, r);
}

/* The VFPU control registers, as mfvc/mtvc address them: 0..2 are the three
 * operand prefixes, 3 is the condition-code register, and the rest are the
 * revision and the random-number state. All of them are per-thread state in
 * psp_cpu (vfpu_ctrl and vfpu_cc), so a prefix written through mtvc is the same
 * prefix the next op consumes, and a thread switch carries them along.
 *
 * `index` is the instruction's field minus 128; out of range reads as zero and
 * writes are dropped. */
uint32_t psp_mfvc(int index);
void     psp_mtvc(int index, uint32_t value);

/* mfvc of the condition codes as the instruction straight after a vcmp: it
 * reads CC as it was before that vcmp. The translators call this instead of
 * psp_mfvc(3) when the word before the mfvc is a vcmp -- statically, so a
 * vcmp in a delay slot followed by an mfvc at the branch target is not
 * covered. See psp_vcmp. */
uint32_t psp_mfvc_cc_after_vcmp(void);

/* The random generator. vrnds seeds rcx0..7 from the bits of vs lane 0;
 * psp_vrnd draws one value per lane of vd, last lane first: `kind` 0 is vrndi (the 32-bit
 * integer), 1 vrndf1 (a float in [1,2)), 2 vrndf2 (a float in [2,4)). The
 * seeding, the output formats and the generator are fitted to every stream
 * and state the probe read back -- see vfpu.c. */
void psp_vrnds(uint32_t vs, int size);
void psp_vrnd(uint32_t vd, int kind, int size);

/* vcmov -- conditional move driven by the VFPU condition codes.
 *
 * `cc_sel` is the 3-bit selector: 0..5 name a single condition bit and move
 * the whole vector, 6 means each lane consults its own bit. `want` is the
 * sense. The destination is also a source: lanes that are not moved keep what
 * they had, so the register has to be read before it is written.
 */
void psp_vcmov(uint32_t vd, uint32_t vs, int cc_sel, int want, int size);

/* vcrsp.t / vqmul.q -- one encoding, two operations chosen by width: the
 * three-element cross product, or the quaternion product. */
void psp_vcrsp(uint32_t vd, uint32_t vs, uint32_t vt, int size);

/* vhdp -- a dot product with the source's last lane forced to 1, which is how
 * a point is transformed by a plane. vcrs -- the pairwise half of a cross
 * product: s swizzled yzx times t swizzled zxy, with no subtraction, so a full
 * cross takes two of them. vdet -- the 2x2 determinant, s0*t1 - s1*t0. */
void psp_vhdp(uint32_t vd, uint32_t vs, uint32_t vt, int size);
void psp_vcrs(uint32_t vd, uint32_t vs, uint32_t vt, int size);
void psp_vdet(uint32_t vd, uint32_t vs, uint32_t vt, int size);

/* Lane-wise comparisons writing 1.0/0.0 (or -1/0/1 for vscmp) rather than
 * condition codes. A NaN on either side gives 0.0 for vsge and vslt; vscmp
 * orders NaN and infinity by magnitude, the way vmin/vmax do.
 *
 * `kind`: 0 vscmp, 1 vsge, 2 vslt. */
void psp_vcmp_val(uint32_t vd, uint32_t vs, uint32_t vt, int kind, int size);

/* vwbn -- rebase lane 0 onto a given exponent, shifting the mantissa to
 * compensate. `exp` is the byte in the instruction's rt field. Lanes above 0
 * pass through. */
void psp_vwbn(uint32_t vd, uint32_t vs, int exp, int size);

/* vsbn -- replace a float's exponent with 127 + (integer in vt lane 0).
 * A zero, an infinity or a NaN keeps whatever it already was. */
void psp_vsbn(uint32_t vd, uint32_t vs, uint32_t vt, int size);

/* VFPU9 (VFPU4 rs=2): ops that combine a vector with a swizzled copy of
 * itself. The hardware builds the second operand by forcing a swizzle or a
 * constant into the T prefix, which is why none of them takes a vt.
 *
 * `kind`: 0 vsrt1, 1 vsrt2, 2 vbfy1, 3 vbfy2, 4 vocp, 8 vsrt3, 9 vsrt4,
 * 10 vsgn -- the instruction's rt field. */
void psp_vfpu9(uint32_t vd, uint32_t vs, int kind, int size);

/* Float/integer conversion with a scale (VFPU4 rs=0x10..0x14).
 *
 * Both carry a 5-bit exponent in the instruction: vf2i multiplies by 2^n
 * before rounding, vi2f divides by it after. That is how the VFPU does fixed
 * point, and ignoring it -- which the vunary versions of these did -- gives
 * the right answer only for n = 0 and a silently wrong one otherwise.
 *
 * `mode` is the rounding: 0 nearest, 1 toward zero, 2 up, 3 down. The result
 * of vf2i is an *integer* in the register, saturated to INT_MIN/INT_MAX, with
 * NaN going to INT_MAX. */
void psp_vf2i(uint32_t vd, uint32_t vs, int mode, int scale, int size);
void psp_vi2f(uint32_t vd, uint32_t vs, int scale, int size);

/* Packed-integer conversions (VFPU4 rs=1).
 *
 * These read and write the register file as *integers*, and they change the
 * width of the vector: a quad of 32-bit values packs into a pair of 16-bit
 * ones, and so on. The output size is a function of the input size and the
 * variant, not of the instruction's own width field, which is why each of
 * these decides for itself how many lanes to write.
 *
 * `kind` is the low two bits of the instruction's rt field:
 *   vx2i: 0 vuc2i, 1 vc2i, 2 vus2i, 3 vs2i   -- unpack narrow ints to 32-bit
 *   vi2x: 0 vi2uc, 1 vi2c, 2 vi2us, 3 vi2s   -- pack 32-bit down to narrow
 */
void psp_vx2i(uint32_t vd, uint32_t vs, int kind, int size);
void psp_vi2x(uint32_t vd, uint32_t vs, int kind, int size);

/* Half-precision conversion, two halves to a lane. */
void psp_vh2f(uint32_t vd, uint32_t vs, int size);
void psp_vf2h(uint32_t vd, uint32_t vs, int size);

/* Element-wise arithmetic across `size` lanes. */
void psp_vadd(uint32_t vd, uint32_t vs, uint32_t vt, int size);
void psp_vsub(uint32_t vd, uint32_t vs, uint32_t vt, int size);
void psp_vmul(uint32_t vd, uint32_t vs, uint32_t vt, int size);
void psp_vdiv(uint32_t vd, uint32_t vs, uint32_t vt, int size);
void psp_vmin(uint32_t vd, uint32_t vs, uint32_t vt, int size);
void psp_vmax(uint32_t vd, uint32_t vs, uint32_t vt, int size);

/* Reductions. vdot writes one lane; vscl scales a vector by a scalar. */
void psp_vdot(uint32_t vd, uint32_t vs, uint32_t vt, int size);
void psp_vscl(uint32_t vd, uint32_t vs, uint32_t vt, int size);

/* Comparison, writing the VFPU condition codes. */
void psp_vcmp(uint32_t cond, uint32_t vs, uint32_t vt, int size);

/* A ring of the last few comparisons: condition, operands, resulting codes.
 *
 * PSPRECOMP_VDUMP reads the register file at an address, which only the
 * interpreter can do -- it hangs off the interpreter's step loop, so it cannot
 * see a recompiled run at all. That is the wrong half of the codebase for a
 * bug that only appears after several minutes of real gameplay.
 *
 * A comparison is also the wrong thing to read *after the fact*: by the time
 * anything notices, the registers have been moved, multiplied and stored, and
 * the condition codes overwritten by the next compare. What settles whether a
 * compare was right is the pair of numbers that went in and the bits that came
 * out, recorded together at the moment.
 *
 * Recording is off unless enabled -- psp_vcmp is hot enough that an
 * unconditional ring write would be paid for on every frame of every run. */
void psp_vfpu_cmp_record(int enable);
void psp_vfpu_dump_cmps(FILE *out);
/* Dot products go in the same ring: a clip test reading NaN does not say
 * whether the dot product produced it or merely carried it. */
void psp_vfpu_note_dot(uint32_t vd, uint32_t vs, uint32_t vt,
                       const float *sv, const float *tv, float result);

/* Unary element-wise ops (VFPU4). One entry point rather than eighteen, since
 * they differ only in the scalar function applied per lane. */
enum {
    PSP_VU_MOV = 0, PSP_VU_ABS, PSP_VU_NEG, PSP_VU_ZERO, PSP_VU_ONE,
    PSP_VU_RCP, PSP_VU_RSQ, PSP_VU_SQRT, PSP_VU_SIN, PSP_VU_COS,
    PSP_VU_EXP2, PSP_VU_LOG2, PSP_VU_SAT0, PSP_VU_SAT1,
    PSP_VU_NRCP, PSP_VU_NSIN, PSP_VU_REXP2, PSP_VU_ASIN
    /* F2IZ and I2F used to live here and ignored the instruction's scale
     * exponent. They are psp_vf2i/psp_vi2f now; see above. */
};
void psp_vunary(int op, uint32_t vd, uint32_t vs, int size);

/* Matrix ops that need no multiply: identity, zero, one, and copy. `size` is
 * the matrix order (2, 3 or 4). */
void psp_vmidt(uint32_t vd, int size);
void psp_vidt(uint32_t vd, int size);
void psp_vimm(uint32_t vd, float value);
void psp_vcst(uint32_t vd, uint32_t which, int size);
void psp_vmzero(uint32_t vd, int size);
void psp_vmone(uint32_t vd, int size);
void psp_vmmov(uint32_t vd, uint32_t vs, int size);

/* vrot -- one row of a rotation matrix.
 *
 * Takes a single angle in rs[0] and spreads its sine and cosine across the
 * destination according to a 5-bit control field: bits 0-1 pick the lane that
 * receives the cosine, bits 2-3 the lane that receives the sine, bit 4 negates
 * the sine. Lanes named by neither get zero -- except when the two selectors
 * are equal, where every lane but that one gets the sine. */
void psp_vrot(uint32_t vd, uint32_t vs, uint32_t imm, int size);

/* Matrix multiply, transform and scale. Operand orientation is checked against
 * real-hardware output (pspautotests cpu/vfpu/matrix); see vfpu.c.
 *
 * `size` is the matrix order. vtfm's `homogeneous` selects the vhtfm form,
 * which has no opcode of its own -- see vfpu.c for how to tell them apart. */
void psp_vmscl(uint32_t vd, uint32_t vs, uint32_t vt, int size);
void psp_vtfm(uint32_t vd, uint32_t vs, uint32_t vt, int size, int homogeneous);
void psp_vmmul(uint32_t vd, uint32_t vs, uint32_t vt, int size);

/* Integer/vector moves: mfv and mtv.
 *
 * The value crosses as a *bit pattern*, not a number -- these are how a game
 * gets a float into the vector file without a round trip through memory, and
 * how it reads one back out. No conversion, and no prefix: the prefix
 * registers rewrite the operands of arithmetic, and a move is not arithmetic.
 *
 * `vd` is the single-register form of the 7-bit field, so it addresses one
 * lane. The control-register variants (mfvc/mtvc, bit 7 of the field set) are
 * a different instruction and are not these. */
uint32_t psp_mfv(uint32_t vd);
void     psp_mtv(uint32_t vd, uint32_t bits);

/* Prefix state. Set by vpfxs/vpfxt/vpfxd and consumed by the next VFPU
 * instruction -- every one of them, whether it uses the prefix or not, since a
 * prefix left set would apply to whatever came after instead.
 *
 * `psp_vfpu_prefix_pending` reports whether any prefix differs from its
 * identity. Nothing in the implementation needs it now; it is kept because it
 * is the cheap way to ask, from outside, whether the next op will be rewritten.
 *
 * `psp_vfpu_reset` puts the current thread's control registers back to their
 * reset values (psp_cpu_reset_vfpu_ctrl) and clears the trap count; it leaves
 * the register file alone. */
void psp_vfpu_set_prefix(int which, uint32_t value);
int  psp_vfpu_prefix_pending(void);
void psp_vfpu_reset(void);

/* Reports an instruction the VFPU cannot yet execute, by address and name. */
void psp_vfpu_unimplemented(uint32_t addr, const char *what);
uint64_t psp_vfpu_trap_count(void);

/* ---- prefixes worked out by the recompiler, and more ops written in ---------------------
 *
 * A prefix is a constant in the word before the op it rewrites. When emit.c sees vpfxs, vpfxt
 * or vpfxd straight before one of the ops below, in the same block, it writes the op with the
 * prefixes as constants (S, T, D; `m` says which of the three the code gave: bit 0 S, 1 T, 2 D)
 * and no psp_vfpu_set_prefix: the compiler then keeps only the lanes' own work. They read and
 * write exactly as vfpu.c's read_src and write_dst. With a prefix already pending (set by code
 * the recompiler could not see, e.g. a branch between), or psp_vfpu_inline off, they set the
 * given prefixes and call the function. tests/test_vfpu.c compares both ways. */
static inline void psp_vsrc_p(uint32_t vreg, int size, uint32_t pfx, float out[4]) {
    float in[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    for (int i = 0; i < size; i++) in[i] = psp_cpu.v[psp_vreg_at(vreg, size, i)];
    if (pfx == 0xE4u) { for (int i = 0; i < size; i++) out[i] = in[i]; return; }
    static const float K[8] = { 0.0f, 1.0f, 2.0f, 0.5f, 3.0f, 1.0f / 3.0f, 0.25f, 1.0f / 6.0f };
    for (int i = 0; i < size; i++) {
        const unsigned sel = (pfx >> (i * 2)) & 3, ab = (pfx >> (8 + i)) & 1, con = (pfx >> (12 + i)) & 1, neg = (pfx >> (16 + i)) & 1;
        float v;
        if (con) v = K[sel + (ab << 2)];
        else { uint32_t b = psp_vbits(in[sel]); if (ab) b &= 0x7FFFFFFFu; v = psp_vfloat(b); }
        if (neg) v = psp_vfloat(psp_vbits(v) ^ 0x80000000u);
        out[i] = v;
    }
}
static inline void psp_vdst_p(uint32_t vreg, int size, uint32_t pfx, const float in[4]) {
    for (int i = 0; i < size; i++) {
        if ((pfx >> (8 + i)) & 1) continue;                     /* lane masked out */
        float v = in[i];
        switch ((pfx >> (i * 2)) & 3) {
        case 1: v = v <= 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); break;
        case 3: v = v < -1.0f ? -1.0f : (v > 1.0f ? 1.0f : v); break;
        default: break;
        }
        psp_cpu.v[psp_vreg_at(vreg, size, i)] = v;
    }
}
/* 1 when the written-in form may run; otherwise the prefixes the code gave are set for the function. */
static inline int psp_vpfx_go(uint32_t S, uint32_t T, uint32_t D, unsigned m) {
    if (psp_vfpu_inline && psp_vfpu_no_prefix()) return 1;
    if (m & 1) psp_vfpu_set_prefix(0, S);
    if (m & 2) psp_vfpu_set_prefix(1, T);
    if (m & 4) psp_vfpu_set_prefix(2, D);
    return 0;
}
/* The sign-magnitude order of vmin, vmax and vscmp (vfpu.c's vkey). */
static inline int32_t psp_vkey(float f) {
    const uint32_t b = psp_vbits(f);
    if (!(b & 0x7F800000u)) return 0;
    const int32_t k = (int32_t)(b & 0x7FFFFFFFu);
    return (b >> 31) ? -k : k;
}
#define PSP_VBIN_P(name, expr)                                                                             \
    static inline void psp_##name##_p(uint32_t vd, uint32_t vs, uint32_t vt, int size,                     \
                                      uint32_t S, uint32_t T, uint32_t D, unsigned m) {                    \
        if (!psp_vpfx_go(S, T, D, m)) { psp_##name(vd, vs, vt, size); return; }                          \
        float sv[4], tv[4], out[4];                                                                        \
        psp_vsrc_p(vs, size, S, sv); psp_vsrc_p(vt, size, T, tv);                                          \
        for (int i = 0; i < size; i++) { const float a = sv[i], b = tv[i]; out[i] = (expr); }            \
        psp_vdst_p(vd, size, D, out);                                                                      \
    }
PSP_VBIN_P(vadd, psp_vout(psp_vin(a) + psp_vin(b), 0))
PSP_VBIN_P(vsub, psp_vout(psp_vin(a) - psp_vin(b), 0))
PSP_VBIN_P(vmul, psp_vout(psp_vin(a) * psp_vin(b), psp_vsign(a) ^ psp_vsign(b)))
#undef PSP_VBIN_P
static inline void psp_vscl_p(uint32_t vd, uint32_t vs, uint32_t vt, int size, uint32_t S, uint32_t T, uint32_t D, unsigned m) {
    if (!psp_vpfx_go(S, T, D, m)) { psp_vscl(vd, vs, vt, size); return; }
    float sv[4], tv[4], out[4];
    psp_vsrc_p(vs, size, S, sv); psp_vsrc_p(vt, 1, T, tv);
    for (int i = 0; i < size; i++) out[i] = psp_vout(psp_vin(sv[i]) * psp_vin(tv[0]), psp_vsign(sv[i]) ^ psp_vsign(tv[0]));
    psp_vdst_p(vd, size, D, out);
}
static inline void psp_vmov_p(uint32_t vd, uint32_t vs, int size, uint32_t S, uint32_t T, uint32_t D, unsigned m) {
    if (!psp_vpfx_go(S, T, D, m)) { psp_vunary(0 /* PSP_VU_MOV */, vd, vs, size); return; }
    float sv[4];
    psp_vsrc_p(vs, size, S, sv);
    psp_vdst_p(vd, size, D, sv);
}
/* vscmp (kind 0), vsge (1), vslt (2): psp_vcmp_val. */
static inline void psp_vcmp_val_p(uint32_t vd, uint32_t vs, uint32_t vt, int kind, int size,
                                  uint32_t S, uint32_t T, uint32_t D, unsigned m) {
    if (!psp_vpfx_go(S, T, D, m)) { psp_vcmp_val(vd, vs, vt, kind, size); return; }
    float sv[4], tv[4], d[4];
    psp_vsrc_p(vs, size, S, sv); psp_vsrc_p(vt, size, T, tv);
    for (int i = 0; i < size; i++) {
        if (kind == 0) {
            const int32_t ks = psp_vkey(sv[i]), kt = psp_vkey(tv[i]);
            d[i] = (float)((ks > kt) - (ks < kt));
        } else {
            const float a = psp_vin(sv[i]), b = psp_vin(tv[i]);
            d[i] = (a != a) || (b != b) ? 0.0f : kind == 1 ? (a >= b ? 1.0f : 0.0f) : (a < b ? 1.0f : 0.0f);
        }
    }
    psp_vdst_p(vd, size, D, d);
}
static inline void psp_vcmp_val_i(uint32_t vd, uint32_t vs, uint32_t vt, int kind, int size) {
    psp_vcmp_val_p(vd, vs, vt, kind, size, 0xE4u, 0xE4u, 0u, 0u);
}
/* The dot-product unit: the exact one (vfpu.c), or under PSP_FAST_MATH the host's sum. */
static inline float psp_vdot4(const float a[4], const float b[4]) {
#if PSP_FAST_MATH
    return (a[0] * b[0] + a[1] * b[1]) + (a[2] * b[2] + a[3] * b[3]);
#else
    return psp_vfpu_dot(a, b);
#endif
}
static inline void psp_vdot_p(uint32_t vd, uint32_t vs, uint32_t vt, int size, uint32_t S, uint32_t T, uint32_t D, unsigned m) {
    if (!psp_vpfx_go(S, T, D, m)) { psp_vdot(vd, vs, vt, size); return; }
    float a[4] = { 0.0f, 0.0f, 0.0f, 0.0f }, b[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    psp_vsrc_p(vs, size, S, a); psp_vsrc_p(vt, size, T, b);
    float out[4] = { psp_vdot4(a, b), 0.0f, 0.0f, 0.0f };
    psp_vdst_p(vd, 1, D, out);
    psp_vfpu_note_dot(vd, vs, vt, a, b, out[0]);
}
/* mtv: no prefix involved. */
static inline void psp_mtv_i(uint32_t vd, uint32_t bits) {
    if (!psp_vfpu_inline) { psp_mtv(vd, bits); return; }
    psp_cpu.v[psp_vreg_at(vd, 1, 0)] = psp_vfloat(bits);
}
/* vi2f: integers in the register, divided by 2^scale. */
static inline void psp_vi2f_i(uint32_t vd, uint32_t vs, int scale, int size) {
    if (!psp_vfpu_inline || !psp_vfpu_no_prefix()) { psp_vi2f(vd, vs, scale, size); return; }
    const float mult = 1.0f / (float)(1u << (scale & 0x1F));
    float out[4];
    for (int i = 0; i < size; i++) out[i] = (float)(int32_t)psp_vbits(psp_cpu.v[psp_vreg_at(vs, size, i)]) * mult;
    for (int i = 0; i < size; i++) psp_cpu.v[psp_vreg_at(vd, size, i)] = out[i];
}
/* vi2x: 32-bit integers packed down to bytes or halves (psp_vi2x; `kind` is a constant). */
static inline void psp_vi2x_i(uint32_t vd, uint32_t vs, int kind, int size) {
    if (!psp_vfpu_inline || !psp_vfpu_no_prefix()) { psp_vi2x(vd, vs, kind, size); return; }
    uint32_t s[4] = { 0, 0, 0, 0 }, d[4] = { 0, 0, 0, 0 };
    for (int i = 0; i < size; i++) s[i] = psp_vbits(psp_cpu.v[psp_vreg_at(vs, size, i)]);
    int oz = 1;
    if (kind == 0) {
        for (int i = 0; i < 4; i++) { int32_t v = (int32_t)s[i]; if (v < 0) v = 0; d[0] |= ((uint32_t)(v >> 23) & 0xFFu) << (i * 8); }
    } else if (kind == 1) {
        for (int i = 0; i < 4; i++) d[0] |= (s[i] >> 24) << (i * 8);
    } else {
        const int elems = (size + 1) / 2;
        for (int i = 0; i < elems; i++) {
            if (kind == 2) {
                int32_t lo = (int32_t)s[i * 2], hi = (int32_t)s[i * 2 + 1];
                if (lo < 0) lo = 0;
                if (hi < 0) hi = 0;
                d[i] = ((uint32_t)(lo >> 15) & 0xFFFFu) | ((uint32_t)(hi >> 15) << 16);
            } else {
                d[i] = (s[i * 2] >> 16) | ((s[i * 2 + 1] >> 16) << 16);
            }
        }
        oz = size >= 3 ? 2 : 1;
    }
    for (int i = 0; i < oz; i++) psp_cpu.v[psp_vreg_at(vd, oz, i)] = psp_vfloat(d[i]);
}
/* vtfm2/3/4 and vhtfm: each lane one pass through the dot unit (vfpu.c's psp_vtfm). Element
 * [c][r] of the matrix operand as vfpu.c's matrix_cols numbers it. */
static inline int psp_vmat_at(uint32_t v, int size, int c, int r) {
    const int mtx = (int)((v >> 2) & 7), col = (int)(v & 3), tr = (int)((v >> 5) & 1);
    const int row = size == 3 ? (int)((v >> 6) & 1) : (int)((v >> 5) & 2);
    const int cc = (col + c) & 3, rr = (row + r) & 3;
    return tr ? mtx * 4 + rr * 32 + cc : mtx * 4 + cc * 32 + rr;
}
static inline void psp_vtfm_i(uint32_t vd, uint32_t vs, uint32_t vt, int size, int homogeneous) {
    if (!psp_vfpu_inline || !psp_vfpu_no_prefix()) { psp_vtfm(vd, vs, vt, size, homogeneous); return; }
    float in[4], out[4];
    for (int i = 0; i < size; i++) in[i] = psp_cpu.v[psp_vreg_at(vt, size, i)];
    const int n = homogeneous ? size - 1 : size;
    for (int r = 0; r < size; r++) {
        float a[4] = { 0.0f, 0.0f, 0.0f, 0.0f }, b[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        /* vfpu.c reads the matrix as m[col][row] and uses m[r][c]: column r, row c. */
        for (int c = 0; c < n; c++) { a[c] = psp_cpu.v[psp_vmat_at(vs, size, r, c)]; b[c] = in[c]; }
        if (homogeneous) { a[n] = psp_cpu.v[psp_vmat_at(vs, size, r, size - 1)]; b[n] = 1.0f; }
        out[r] = psp_vdot4(a, b);
    }
    for (int r = 0; r < size; r++) psp_cpu.v[psp_vreg_at(vd, size, r)] = out[r];
}

#ifdef __cplusplus
}
#endif

#endif /* PSPRECOMP_VFPU_H */
