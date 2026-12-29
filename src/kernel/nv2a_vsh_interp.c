/**
 * NV2A vertex program interpreter. See nv2a_vsh_interp.h for why it exists.
 *
 * Encoding. An instruction is four dwords; dword 0 is unused. Fields, as
 * (dword, lowest bit, width):
 *
 *   ILU op        1 25 3      MAC op        1 21 4
 *   const index   1 13 8      input index   1  9 4   (shared by A, B, C)
 *   A negate      1  8 1      A swizzle     1  0 8   (x y z w, 2 bits each,
 *   A temp        2 28 4      A mux         2 26 2    x highest)
 *   B negate      2 25 1      B swizzle     2 17 8
 *   B temp        2 13 4      B mux         2 11 2
 *   C negate      2 10 1      C swizzle     2  2 8
 *   C temp        2 0 2 (high) : 3 30 2 (low)          C mux 3 28 2
 *   MAC temp mask 3 24 4      temp dest     3 20 4
 *   ILU temp mask 3 16 4      out mask      3 12 4
 *   out to o[]    3 11 1      out address   3  3 8   (0: to c[])
 *   out from ILU  3  2 1      a0.x relative 3  1 1   final 3 0 1
 *
 * Masks are x=8 y=4 z=2 w=1. A source mux of 1 reads a temp, 2 an input,
 * 3 a constant. Temp 12 is oPos. When an instruction carries both a MAC and
 * an ILU op, the ILU's temp write goes to R1 whatever the temp field says,
 * and both units read their sources before either writes.
 *
 * Uploaded programs can be disassembled with RECOMP_VSH_DUMP for diagnosis.
 */
#include "nv2a_vsh_interp.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t s_program[NV2A_VSH_SLOTS][4];
static float    s_const[NV2A_VSH_CONSTANTS][4];
static uint32_t s_load_slot, s_load_word, s_start_slot;
static uint32_t s_const_load, s_const_word;
/* Bumped on every change, so a consumer that caches a translation of the
 * program or a copy of the constants knows when to refresh it. */
static uint32_t s_program_version = 1, s_const_version = 1;
static uint32_t s_cxt_write;
static int      s_const_trace = -1;      /* RECOMP_VSH_DUMP: constant traffic */
/* Changes whenever the program memory or the start slot does, so the decoded
 * copy below knows when to decode again. */
static uint32_t s_program_revision;

static int vsh_dump_enabled(void)
{
    if (s_const_trace < 0)
        s_const_trace = getenv("RECOMP_VSH_DUMP") != NULL;
    return s_const_trace;
}

static uint32_t field(const uint32_t *ins, int dw, int lo, int width)
{
    return (ins[dw] >> lo) & ((1u << width) - 1u);
}

/* ---- uploads ------------------------------------------------------------ */

void nv2a_vsh_set_load_slot(uint32_t slot)
{
    s_load_slot = slot;
    s_load_word = 0;
}

void nv2a_vsh_program_word(uint32_t word)
{
    s_program_version++;
    if (s_load_slot < NV2A_VSH_SLOTS) {
        s_program[s_load_slot][s_load_word] = word;
        s_program_revision++;
    }
    if (++s_load_word == 4) {
        s_load_word = 0;
        s_load_slot++;
    }
}

void nv2a_vsh_set_start_slot(uint32_t slot)
{
    if (s_start_slot != slot) {
        s_start_slot = slot;
        s_program_version++;
        s_program_revision++;
    }
}
void nv2a_vsh_set_cxt_write(uint32_t enable) { s_cxt_write = enable; }

void nv2a_vsh_set_constant_load(uint32_t index)
{
    s_const_load = index;
    s_const_word = 0;
    if (vsh_dump_enabled())
        fprintf(stderr, "  [VSH] constant load -> c[%u]\n", index);
}

void nv2a_vsh_constant_word(uint32_t word)
{
    s_const_version++;
    if (s_const_load < NV2A_VSH_CONSTANTS)
        memcpy(&s_const[s_const_load][s_const_word], &word, 4);
    else if (vsh_dump_enabled()) {
        static int warned;
        if (warned++ < 8)
            fprintf(stderr, "  [VSH] constant write DROPPED (c[%u] >= %u)\n",
                    s_const_load, NV2A_VSH_CONSTANTS);
    }
    if (vsh_dump_enabled() && s_const_word == 3 && s_const_load >= 64) {
        static int shown;
        if (shown++ < 96)
            fprintf(stderr, "  [VSH] c[%u] = %.6g %.6g %.6g %.6g\n",
                    s_const_load, s_const[s_const_load][0],
                    s_const[s_const_load][1], s_const[s_const_load][2],
                    s_const[s_const_load][3]);
    }
    if (++s_const_word == 4) {
        s_const_word = 0;
        s_const_load++;
    }
}

/* Uploads as runs. Titles send the same program and constants again for draw
 * after draw: a run that leaves the memory as it was does not count as a
 * change, so the decoded program and a back end's copies stay good. */
void nv2a_vsh_program_words(const uint32_t *p, uint32_t n)
{
    uint32_t at = s_load_slot * 4 + s_load_word;

    if (s_load_slot < NV2A_VSH_SLOTS && n <= NV2A_VSH_SLOTS * 4 - at) {
        if (memcmp(&s_program[0][0] + at, p, n * 4)) {
            memcpy(&s_program[0][0] + at, p, n * 4);
            s_program_version++;
            s_program_revision++;
        }
        s_load_slot = (at + n) / 4;
        s_load_word = (at + n) % 4;
        return;
    }
    while (n--) nv2a_vsh_program_word(*p++);
}

void nv2a_vsh_constant_words(const uint32_t *p, uint32_t n)
{
    uint32_t at = s_const_load * 4 + s_const_word;

    if (!vsh_dump_enabled() && s_const_load < NV2A_VSH_CONSTANTS
            && n <= NV2A_VSH_CONSTANTS * 4 - at) {
        if (memcmp(&s_const[0][0] + at, p, n * 4)) {
            memcpy(&s_const[0][0] + at, p, n * 4);
            s_const_version++;
        }
        s_const_load = (at + n) / 4;
        s_const_word = (at + n) % 4;
        return;
    }
    while (n--) nv2a_vsh_constant_word(*p++);
}

/* Everything uploaded, for a caller that runs another frame in between
 * and must hand back the one in progress as it was. */
typedef struct {
    uint32_t program[NV2A_VSH_SLOTS][4];
    float    c[NV2A_VSH_CONSTANTS][4];
    uint32_t load_slot, load_word, start_slot, const_load, const_word, cxt_write;
} VshState;
size_t nv2a_vsh_state_size(void) { return sizeof(VshState); }
void nv2a_vsh_state_save(void *out)
{
    VshState *v = (VshState *)out;
    memcpy(v->program, s_program, sizeof s_program);
    memcpy(v->c, s_const, sizeof s_const);
    v->load_slot = s_load_slot; v->load_word = s_load_word; v->start_slot = s_start_slot;
    v->const_load = s_const_load; v->const_word = s_const_word; v->cxt_write = s_cxt_write;
}
void nv2a_vsh_state_restore(const void *in)
{
    const VshState *v = (const VshState *)in;
    memcpy(s_program, v->program, sizeof s_program);
    memcpy(s_const, v->c, sizeof s_const);
    s_load_slot = v->load_slot; s_load_word = v->load_word; s_start_slot = v->start_slot;
    s_const_load = v->const_load; s_const_word = v->const_word; s_cxt_write = v->cxt_write;
    s_program_revision++;
    s_program_version++;
    s_const_version++;
}

void nv2a_vsh_set_constant(uint32_t index, const float v[4])
{
    s_const_version++;
    if (index < NV2A_VSH_CONSTANTS)
        memcpy(s_const[index], v, sizeof s_const[index]);
}

void nv2a_vsh_set_instruction(uint32_t slot, const uint32_t words[4])
{
    s_program_version++;
    if (slot < NV2A_VSH_SLOTS) {
        memcpy(s_program[slot], words, sizeof s_program[slot]);
        s_program_revision++;
    }
}

/* ---- disassembly (RECOMP_VSH_DUMP) --------------------------------------- */

static const char *const k_mac[16] = {
    "nop", "mov", "mul", "add", "mad", "dp3", "dph", "dp4",
    "dst", "min", "max", "slt", "sge", "arl", "mac14", "mac15"
};
static const char *const k_ilu[8] = {
    "nop", "mov", "rcp", "rcc", "rsq", "exp", "log", "lit"
};

static void dis_src(char *b, size_t n, const uint32_t *ins, int which)
{
    static const char sw[] = "xyzw";
    uint32_t neg, swz, mux, reg;

    if (which == 0) {
        neg = field(ins, 1, 8, 1); swz = field(ins, 1, 0, 8);
        mux = field(ins, 2, 26, 2); reg = field(ins, 2, 28, 4);
    } else if (which == 1) {
        neg = field(ins, 2, 25, 1); swz = field(ins, 2, 17, 8);
        mux = field(ins, 2, 11, 2); reg = field(ins, 2, 13, 4);
    } else {
        neg = field(ins, 2, 10, 1); swz = field(ins, 2, 2, 8);
        mux = field(ins, 3, 28, 2);
        reg = (field(ins, 2, 0, 2) << 2) | field(ins, 3, 30, 2);
    }
    if (mux == 1)
        snprintf(b, n, "%sR%u", neg ? "-" : "", reg);
    else if (mux == 2)
        snprintf(b, n, "%sv%u", neg ? "-" : "", field(ins, 1, 9, 4));
    else
        snprintf(b, n, "%sc[%s%u]", neg ? "-" : "",
                 field(ins, 3, 1, 1) ? "a0.x+" : "", field(ins, 1, 13, 8));
    {
        size_t l = strlen(b);
        if (l + 6 < n)
            snprintf(b + l, n - l, ".%c%c%c%c", sw[(swz >> 6) & 3],
                     sw[(swz >> 4) & 3], sw[(swz >> 2) & 3], sw[swz & 3]);
    }
}

static void dump_program(uint32_t start)
{
    uint32_t s;
    fprintf(stderr, "  [VSH] program at slot %u:\n", start);
    for (s = start; s < NV2A_VSH_SLOTS; s++) {
        const uint32_t *ins = s_program[s];
        char a[40], bb[40], c[40];
        dis_src(a, sizeof a, ins, 0);
        dis_src(bb, sizeof bb, ins, 1);
        dis_src(c, sizeof c, ins, 2);
        fprintf(stderr, "  [VSH] %3u %-4s %-4s A=%s B=%s C=%s  R%u mac%X ilu%X"
                " out%s%u m%X%s%s\n", s,
                k_mac[field(ins, 1, 21, 4)], k_ilu[field(ins, 1, 25, 3)],
                a, bb, c, field(ins, 3, 20, 4), field(ins, 3, 24, 4),
                field(ins, 3, 16, 4), field(ins, 3, 11, 1) ? "o" : "c",
                field(ins, 3, 3, 8), field(ins, 3, 12, 4),
                field(ins, 3, 2, 1) ? " ilu" : " mac",
                field(ins, 3, 0, 1) ? " FINAL" : "");
        if (field(ins, 3, 0, 1))
            break;
    }
    fflush(stderr);
}

const float *nv2a_vsh_constant(uint32_t index)
{
    return s_const[index < NV2A_VSH_CONSTANTS ? index : 0];
}

const uint32_t (*nv2a_vsh_program(uint32_t *start, uint32_t *version))[4]
{
    *start = s_start_slot;
    *version = s_program_version;
    return (const uint32_t (*)[4])s_program;
}

const float (*nv2a_vsh_constants(uint32_t *version))[4]
{
    *version = s_const_version;
    return (const float (*)[4])s_const;
}

void nv2a_vsh_constant_component(uint32_t index, uint32_t comp, uint32_t word)
{
    s_const_version++;
    if (index < NV2A_VSH_CONSTANTS && comp < 4)
        memcpy(&s_const[index][comp], &word, 4);
}

/* ---- execution ----------------------------------------------------------- */

typedef struct { float v[4]; } vec4;

/* The row a source reads. Past the end it is the last one: a title that looks a turn up in a table filling c[] to
 * its end (74 steps from c[118]) gets there when ARL's bias rounds the last step up. Taken from c[0], whatever that
 * held, one corner of a puff of smoke flew off across the screen for a frame. */
static int const_row(int ci)
{
    return ci < 0 ? 0 : ci < NV2A_VSH_CONSTANTS ? ci : NV2A_VSH_CONSTANTS - 1;
}

static vec4 read_src(const uint32_t *ins, int which,
                     const float in[NV2A_VSH_INPUTS][4],
                     const vec4 *temp, const vec4 *opos, int a0)
{
    uint32_t neg, swz, mux, reg;
    const float *s;
    vec4 r;

    if (which == 0) {
        neg = field(ins, 1, 8, 1); swz = field(ins, 1, 0, 8);
        mux = field(ins, 2, 26, 2); reg = field(ins, 2, 28, 4);
    } else if (which == 1) {
        neg = field(ins, 2, 25, 1); swz = field(ins, 2, 17, 8);
        mux = field(ins, 2, 11, 2); reg = field(ins, 2, 13, 4);
    } else {
        neg = field(ins, 2, 10, 1); swz = field(ins, 2, 2, 8);
        mux = field(ins, 3, 28, 2);
        reg = (field(ins, 2, 0, 2) << 2) | field(ins, 3, 30, 2);
    }

    if (mux == 1)
        s = (reg == 12) ? opos->v : (reg < 12 ? temp[reg].v : temp[0].v);
    else if (mux == 2)
        s = in[field(ins, 1, 9, 4)];
    else {
        int ci = (int)field(ins, 1, 13, 8);
        if (field(ins, 3, 1, 1))
            ci += a0;
        s = s_const[const_row(ci)];
    }
    r.v[0] = s[(swz >> 6) & 3];
    r.v[1] = s[(swz >> 4) & 3];
    r.v[2] = s[(swz >> 2) & 3];
    r.v[3] = s[swz & 3];
    if (neg) {
        r.v[0] = -r.v[0]; r.v[1] = -r.v[1];
        r.v[2] = -r.v[2]; r.v[3] = -r.v[3];
    }
    return r;
}

static void write_masked(float *dst, const vec4 *src, uint32_t mask)
{
    if (mask & 8) dst[0] = src->v[0];
    if (mask & 4) dst[1] = src->v[1];
    if (mask & 2) dst[2] = src->v[2];
    if (mask & 1) dst[3] = src->v[3];
}

static vec4 splat(float f)
{
    vec4 r;
    r.v[0] = r.v[1] = r.v[2] = r.v[3] = f;
    return r;
}

static vec4 run_mac(uint32_t op, vec4 a, vec4 b, vec4 c, int *a0)
{
    vec4 r = a;
    int i;

    switch (op) {
    case 1: break;                                            /* mov */
    case 2: for (i = 0; i < 4; i++) r.v[i] = a.v[i] * b.v[i]; break;
    case 3: for (i = 0; i < 4; i++) r.v[i] = a.v[i] + c.v[i]; break;
    case 4: for (i = 0; i < 4; i++) r.v[i] = a.v[i] * b.v[i] + c.v[i]; break;
    case 5: r = splat(a.v[0]*b.v[0] + a.v[1]*b.v[1] + a.v[2]*b.v[2]); break;
    case 6: r = splat(a.v[0]*b.v[0] + a.v[1]*b.v[1] + a.v[2]*b.v[2]
                      + b.v[3]); break;                        /* dph */
    case 7: r = splat(a.v[0]*b.v[0] + a.v[1]*b.v[1] + a.v[2]*b.v[2]
                      + a.v[3]*b.v[3]); break;
    case 8: r.v[0] = 1.0f; r.v[1] = a.v[1] * b.v[1];            /* dst */
            r.v[2] = a.v[2]; r.v[3] = b.v[3]; break;
    case 9: for (i = 0; i < 4; i++) r.v[i] = a.v[i] < b.v[i] ? a.v[i] : b.v[i]; break;
    case 10: for (i = 0; i < 4; i++) r.v[i] = a.v[i] >= b.v[i] ? a.v[i] : b.v[i]; break;
    case 11: for (i = 0; i < 4; i++) r.v[i] = a.v[i] < b.v[i] ? 1.0f : 0.0f; break;
    case 12: for (i = 0; i < 4; i++) r.v[i] = a.v[i] >= b.v[i] ? 1.0f : 0.0f; break;
    case 13: *a0 = (int)floorf(a.v[0] + 0.001f); break;         /* arl */
    default: break;
    }
    return r;
}

float nv2a_vsh_rcc(float x)
{
    float f = 1.0f / x;

    if (fabsf(f) < 5.42101e-20f) f = f < 0 ? -5.42101e-20f : 5.42101e-20f;
    if (fabsf(f) > 1.884467e19f) f = f < 0 ? -1.884467e19f : 1.884467e19f;
    return f;
}

static vec4 run_ilu(uint32_t op, vec4 c)
{
    float x = c.v[0];
    vec4 r = c;

    switch (op) {
    case 1: break;                                            /* mov */
    case 2: r = splat(x == 0.0f ? INFINITY : 1.0f / x); break;  /* rcp */
    case 3: r = splat(nv2a_vsh_rcc(x)); break;                /* rcc */
    case 4: r = splat(1.0f / sqrtf(fabsf(x))); break;           /* rsq */
    case 5: {                                                  /* exp */
        float fl = floorf(x);
        r.v[0] = exp2f(fl); r.v[1] = x - fl; r.v[2] = exp2f(x); r.v[3] = 1.0f;
        break;
    }
    case 6: {                                                  /* log */
        float ax = fabsf(x);
        if (ax == 0.0f) {
            r.v[0] = r.v[2] = -INFINITY; r.v[1] = 1.0f;
        } else {
            float e = floorf(log2f(ax));
            r.v[0] = e; r.v[1] = ax / exp2f(e); r.v[2] = log2f(ax);
        }
        r.v[3] = 1.0f;
        break;
    }
    case 7: {                                                  /* lit */
        float nl = c.v[0] > 0.0f ? c.v[0] : 0.0f;
        float nh = c.v[1] > 0.0f ? c.v[1] : 0.0f;
        float p = c.v[3] < -127.9961f ? -127.9961f
                : (c.v[3] > 127.9961f ? 127.9961f : c.v[3]);
        r.v[0] = 1.0f; r.v[1] = nl;
        r.v[2] = c.v[0] > 0.0f ? powf(nh, p) : 0.0f; r.v[3] = 1.0f;
        break;
    }
    default: break;
    }
    return r;
}

void nv2a_vsh_debug_dump(void)
{
    uint32_t c;
    dump_program(s_start_slot);
    for (c = 0; c < NV2A_VSH_CONSTANTS; ++c)
        fprintf(stderr, "[VSH_CONST] c%u %g %g %g %g\n", c,
                s_const[c][0], s_const[c][1], s_const[c][2], s_const[c][3]);
}
static void vsh_finish(Nv2aVshOutput *out, const vec4 *opos,
                       float outregs[13][4])
{
    memcpy(out->pos, opos->v, sizeof out->pos);
    /* The NV2A clamps the colour outputs to 0..1 before they are
     * interpolated, as the fixed-function path already does here.
     * Lighting programs push them well above 1 (SSX 3's riders), and
     * unclamped every lit model came out washed out. */
    for (int k = 0; k < 4; k++) {
        float c0 = outregs[3][k], c1 = outregs[4][k];
        out->d0[k] = c0 > 1.0f ? 1.0f : (c0 >= 0.0f ? c0 : 0.0f);
        out->d1[k] = c1 > 1.0f ? 1.0f : (c1 >= 0.0f ? c1 : 0.0f);
    }
    memcpy(out->fog, outregs[5], sizeof out->fog);
    memcpy(out->tex[0], outregs[9], sizeof out->tex[0]);
    memcpy(out->tex[1], outregs[10], sizeof out->tex[1]);
    memcpy(out->tex[2], outregs[11], sizeof out->tex[2]);
    memcpy(out->tex[3], outregs[12], sizeof out->tex[3]);
}

static void vsh_init_regs(vec4 temp[12], vec4 *opos, float outregs[13][4])
{
    memset(temp, 0, 12 * sizeof *temp);
    memset(opos, 0, sizeof *opos);
    opos->v[3] = 1.0f;      /* a program may write x and y alone, then divide by w */
    memset(outregs, 0, 13 * sizeof *outregs);
    outregs[3][3] = outregs[4][3] = 1.0f;      /* colours default opaque */
    /* Unwritten texture coordinates are (0,0,0,1), as xemu initialises them:
     * a projective stage divides by q, and q = 0 would put every texel of an
     * unwritten stage at infinity. */
    outregs[9][3] = outregs[10][3] = outregs[11][3] = outregs[12][3] = 1.0f;
}

/* ---- the same execution from decoded instructions ------------------------ *
 *
 * vsh_run_fields below pulls every field of every instruction out of the
 * packed words with field() -- about thirty shifts and masks an instruction --
 * and does it again for every vertex, although the program only changes when
 * the title uploads one. Here the program is decoded once per revision, from
 * the start slot to its FINAL instruction, into plain structs, and each vertex
 * runs from those with the same read, write and output rules and the same
 * run_mac/run_ilu arithmetic, so the results are identical.
 *
 * RECOMP_VSH_DECODED=0 runs the field() loop instead. RECOMP_VSH_CHECK=1 runs
 * both on every vertex and reports any output that differs. RECOMP_VSH_DUMP
 * uses the field() loop, which owns the disassembly. */
/* What decoding settles ahead of time, beyond the fields themselves:
 *  - which sources the instruction's ops read (MOV reads A; ADD reads A and
 *    C; the ILU reads C; ...). The field() loop reads all three for every
 *    instruction; reads have no side effects, so skipping the unused ones
 *    changes nothing.
 *  - a constant read without a0 is a fixed row of c[]; its pointer is kept.
 *  - the swizzle .xyzw is a plain copy.
 * Temps and oPos share one array here, oPos at index 12, so a temp source or
 * destination is one index (the field() loop maps 13..15 to R0 on reads and
 * drops them on writes; so does this). */
enum { DEC_TEMP = 1, DEC_INPUT = 2, DEC_CONST = 3 };

typedef struct {
    const float *cptr;        /* DEC_CONST without a0: the row */
    uint8_t mux, idx, neg, rel, ident;
    uint8_t sw[4];
    uint8_t c;
} DecSrc;

typedef struct {
    uint8_t mac, ilu, mac_mask, ilu_mask, mac_dst, ilu_dst, omask, oaddr;
    uint8_t to_o, from_ilu, final, reads;     /* reads: bit k = source k */
    DecSrc  src[3];
} DecIns;

#define DEC_NO_DST 0xFF

static DecIns   s_dec[NV2A_VSH_SLOTS];
static uint32_t s_dec_count;                /* decoded instructions */
static uint32_t s_dec_rev;
static int      s_dec_valid;
/* The part of a program that oPos depends on, and the inputs that part reads. Titles go round a few dozen programs,
 * a new one for most draws, so those parts are kept: found by the program's words, all compared. */
#define POS_KEPT 64
typedef struct {
    uint32_t start, count, words[NV2A_VSH_SLOTS][4];
    uint32_t n, inputs;
    int      final;
    DecIns   ins[NV2A_VSH_SLOTS];
} PosPart;
static PosPart  s_pos_kept[POS_KEPT];
static PosPart *s_pos;                      /* the current program's */
static uint32_t s_pos_rev;

static void dec_src(const uint32_t *ins, int which, DecSrc *d)
{
    uint32_t swz, reg;

    if (which == 0) {
        d->neg = (uint8_t)field(ins, 1, 8, 1); swz = field(ins, 1, 0, 8);
        d->mux = (uint8_t)field(ins, 2, 26, 2); reg = field(ins, 2, 28, 4);
    } else if (which == 1) {
        d->neg = (uint8_t)field(ins, 2, 25, 1); swz = field(ins, 2, 17, 8);
        d->mux = (uint8_t)field(ins, 2, 11, 2); reg = field(ins, 2, 13, 4);
    } else {
        d->neg = (uint8_t)field(ins, 2, 10, 1); swz = field(ins, 2, 2, 8);
        d->mux = (uint8_t)field(ins, 3, 28, 2);
        reg = (field(ins, 2, 0, 2) << 2) | field(ins, 3, 30, 2);
    }
    d->sw[0] = (uint8_t)((swz >> 6) & 3);
    d->sw[1] = (uint8_t)((swz >> 4) & 3);
    d->sw[2] = (uint8_t)((swz >> 2) & 3);
    d->sw[3] = (uint8_t)(swz & 3);
    d->ident = swz == 0x1B;
    d->c = (uint8_t)field(ins, 1, 13, 8);
    d->rel = (uint8_t)field(ins, 3, 1, 1);
    d->cptr = NULL;
    if (d->mux == DEC_TEMP) {
        d->idx = (uint8_t)(reg <= 12 ? reg : 0);  /* 12 is oPos; 13..15 read R0 */
    } else if (d->mux == DEC_INPUT) {
        d->idx = (uint8_t)field(ins, 1, 9, 4);
    } else {
        d->mux = DEC_CONST;                       /* mux 0 reads c[] too */
        d->idx = 0;
        if (!d->rel)
            d->cptr = s_const[const_row((int)d->c)];
    }
}

/* The sources run_mac and run_ilu read for an op pair. */
static uint8_t dec_reads(uint32_t mac, uint32_t ilu)
{
    uint8_t r = 0;

    if (mac)
        r |= 1;                                   /* every MAC op reads A */
    if (mac == 2 || (mac >= 4 && mac <= 12))
        r |= 2;                                   /* MUL, MAD, DP*, DST, MIN.. SGE */
    if (mac == 3 || mac == 4 || ilu)
        r |= 4;                                   /* ADD, MAD, every ILU op */
    return r;
}

/* Programs run straight through, so one walk back from the end finds what oPos needs: the last writers of what is
 * still wanted, a component at a time. The rest (lighting, fog, texture coordinates) is left out, and so is the
 * half of a paired instruction that nothing wants. */
static void dec_position(PosPart *part)
{
    uint8_t want[13] = {0}, need[NV2A_VSH_SLOTS];     /* need: 1 the MAC, 2 the ILU */
    int want_a0 = 0, i, k, c;

    want[12] = 15;
    part->inputs = 0;
    for (i = (int)s_dec_count - 1; i >= 0; i--) {
        const DecIns *d = &s_dec[i];
        uint8_t mac = d->mac_dst != DEC_NO_DST ? d->mac_mask : 0, ilu = d->ilu_dst != DEC_NO_DST ? d->ilu_mask : 0;
        uint8_t o = d->to_o && d->oaddr == 0 ? d->omask : 0, reads;

        need[i] = 0;
        if (mac && (want[d->mac_dst] & mac)) need[i] |= 1;
        if (ilu && (want[d->ilu_dst] & ilu)) need[i] |= 2;
        if (o & want[12]) need[i] |= d->from_ilu ? 2 : 1;
        if (d->mac == 13 && want_a0) need[i] |= 1;
        if (!need[i]) continue;
        if (need[i] & 1) {
            if (mac) want[d->mac_dst] &= (uint8_t)~mac;
            if (d->mac == 13) want_a0 = 0;
        }
        if ((need[i] & 2) && ilu) want[d->ilu_dst] &= (uint8_t)~ilu;
        if (need[i] & (d->from_ilu ? 2 : 1)) want[12] &= (uint8_t)~o;
        reads = dec_reads(need[i] & 1 ? d->mac : 0, need[i] & 2 ? d->ilu : 0);
        for (k = 0; k < 3; k++) {
            const DecSrc *s = &d->src[k];
            if (!(reads >> k & 1)) continue;
            if (s->mux == DEC_TEMP) for (c = 0; c < 4; c++) want[s->idx] |= (uint8_t)(8 >> s->sw[c]);
            else if (s->mux == DEC_INPUT) part->inputs |= 1u << s->idx;
            else if (s->rel) want_a0 = 1;
        }
    }
    part->n = 0;
    for (i = 0; i < (int)s_dec_count; i++) {
        DecIns *p;
        if (!need[i]) continue;
        p = &part->ins[part->n++];
        *p = s_dec[i];
        if (!(need[i] & 1)) p->mac = p->mac_mask = 0;
        if (!(need[i] & 2)) p->ilu = p->ilu_mask = 0;
        if (!p->to_o || p->oaddr || !(need[i] & (p->from_ilu ? 2 : 1))) p->omask = 0;
        p->reads = dec_reads(p->mac, p->ilu);
    }
}

static void dec_program(void)
{
    uint32_t s, n = 0;

    for (s = s_start_slot; s < NV2A_VSH_SLOTS; s++) {
        const uint32_t *ins = s_program[s];
        DecIns *d = &s_dec[n++];
        uint32_t tdst = field(ins, 3, 20, 4), it;
        int k;

        d->mac = (uint8_t)field(ins, 1, 21, 4);
        d->ilu = (uint8_t)field(ins, 1, 25, 3);
        d->mac_mask = (uint8_t)field(ins, 3, 24, 4);
        d->ilu_mask = (uint8_t)field(ins, 3, 16, 4);
        /* Paired with any MAC op, the ILU writes R1; see vsh_run_fields. */
        it = d->mac ? 1u : tdst;
        d->mac_dst = (uint8_t)(tdst <= 12 ? tdst : DEC_NO_DST);
        d->ilu_dst = (uint8_t)(it <= 12 ? it : DEC_NO_DST);
        if (!d->mac || d->mac == 13 || (d->ilu && tdst == 1))              /* ARL writes only a0 */
            d->mac_mask = 0;
        if (!d->ilu)
            d->ilu_mask = 0;
        d->omask = (uint8_t)field(ins, 3, 12, 4);
        d->oaddr = (uint8_t)field(ins, 3, 3, 8);
        d->to_o = (uint8_t)field(ins, 3, 11, 1);
        d->from_ilu = (uint8_t)field(ins, 3, 2, 1);
        if (!(d->from_ilu ? d->ilu : d->mac)) d->omask = 0;
        d->final = (uint8_t)field(ins, 3, 0, 1);
        d->reads = dec_reads(d->mac, d->ilu);
        for (k = 0; k < 3; k++)
            dec_src(ins, k, &d->src[k]);
        if (d->final)
            break;
    }
    s_dec_count = n;
    s_dec_rev = s_program_revision;
    s_dec_valid = 1;
}

static const PosPart *pos_part(void)
{
    uint32_t h = s_start_slot * 0x9E3779B1u, s, n = 0;

    if (s_pos && s_pos_rev == s_program_revision) return s_pos;
    for (s = s_start_slot; s < NV2A_VSH_SLOTS; s++) {
        const uint32_t *w = s_program[s];
        n++;
        h = (h ^ w[1] ^ (w[2] << 7 | w[2] >> 25) ^ (w[3] << 15 | w[3] >> 17)) * 0x01000193u;
        if (w[3] & 1u) break;
    }
    s_pos = &s_pos_kept[(h ^ h >> 16) % POS_KEPT];
    s_pos_rev = s_program_revision;
    if (s_pos->count != n || s_pos->start != s_start_slot || memcmp(s_pos->words, s_program[s_start_slot], n * 16)) {
        if (!s_dec_valid || s_dec_rev != s_program_revision)
            dec_program();
        s_pos->start = s_start_slot;
        s_pos->count = n;
        memcpy(s_pos->words, s_program[s_start_slot], n * 16);
        s_pos->final = s_dec[s_dec_count - 1].final;
        dec_position(s_pos);
    }
    return s_pos;
}

static vec4 dec_read(const DecSrc *d, const float in[NV2A_VSH_INPUTS][4],
                     const vec4 *regs, int a0)
{
    const float *s;
    vec4 r;

    if (d->mux == DEC_TEMP)
        s = regs[d->idx].v;
    else if (d->mux == DEC_INPUT)
        s = in[d->idx];
    else if (d->cptr)
        s = d->cptr;
    else {
        int ci = (int)d->c + a0;
        s = s_const[const_row(ci)];
    }
    if (d->ident) {
        memcpy(r.v, s, sizeof r.v);
    } else {
        r.v[0] = s[d->sw[0]];
        r.v[1] = s[d->sw[1]];
        r.v[2] = s[d->sw[2]];
        r.v[3] = s[d->sw[3]];
    }
    if (d->neg) {
        r.v[0] = -r.v[0]; r.v[1] = -r.v[1];
        r.v[2] = -r.v[2]; r.v[3] = -r.v[3];
    }
    return r;
}

static void dec_run(const DecIns *d, uint32_t n, const float in[NV2A_VSH_INPUTS][4], vec4 regs[13],
                    float outregs[13][4])
{
    int a0 = 0;

    for (; n; n--, d++) {
        vec4 a = {{0, 0, 0, 0}}, b = a, c = a;
        vec4 mres = {{0, 0, 0, 0}}, ires = {{0, 0, 0, 0}};

        if (d->reads & 1) a = dec_read(&d->src[0], in, regs, a0);
        if (d->reads & 2) b = dec_read(&d->src[1], in, regs, a0);
        if (d->reads & 4) c = dec_read(&d->src[2], in, regs, a0);
        if (d->mac)
            mres = run_mac(d->mac, a, b, c, &a0);
        if (d->ilu)
            ires = run_ilu(d->ilu, c);
        if (d->mac_mask && d->mac_dst != DEC_NO_DST)
            write_masked(regs[d->mac_dst].v, &mres, d->mac_mask);
        if (d->ilu_mask && d->ilu_dst != DEC_NO_DST)
            write_masked(regs[d->ilu_dst].v, &ires, d->ilu_mask);
        if (d->omask) {
            const vec4 *src = d->from_ilu ? &ires : &mres;
            if (!d->to_o) {                               /* to c[] */
                if (s_cxt_write && d->oaddr < NV2A_VSH_CONSTANTS) {
                    write_masked(s_const[d->oaddr], src, d->omask);
                    s_const_version++;
                }
            } else if (d->oaddr == 0) {
                write_masked(regs[12].v, src, d->omask);
            } else if (d->oaddr < 13) {
                write_masked(outregs[d->oaddr], src, d->omask);
            }
        }
    }
}

static int vsh_run_decoded(const float in[NV2A_VSH_INPUTS][4], Nv2aVshOutput *out)
{
    vec4 regs[13];                                /* R0..R11, then oPos */
    float outregs[13][4];

    if (!s_dec_valid || s_dec_rev != s_program_revision)
        dec_program();
    vsh_init_regs(regs, &regs[12], outregs);
    dec_run(s_dec, s_dec_count, in, regs, outregs);
    if (!s_dec_count || !s_dec[s_dec_count - 1].final) return 0;
    vsh_finish(out, &regs[12], outregs);
    return 1;
}

static int vsh_run_fields(const float in[NV2A_VSH_INPUTS][4], Nv2aVshOutput *out);

static int vsh_mode(void)            /* 0 fields, 1 decoded, 2 both, compared */
{
    static int mode = -1;

    if (mode < 0) {
        const char *d = getenv("RECOMP_VSH_DECODED");
        const char *c = getenv("RECOMP_VSH_CHECK");
        mode = (d && d[0] == '0') ? 0 : 1;
        if (c && c[0] == '1')
            mode = 2;
        if (getenv("RECOMP_VSH_DUMP"))
            mode = 0;
    }
    return mode;
}

/* A program that writes c[] has to run whole. */
static int vsh_whole(void) { return vsh_mode() != 1 || s_cxt_write || s_start_slot >= NV2A_VSH_SLOTS; }

uint32_t nv2a_vsh_position_inputs(void)
{
    return vsh_whole() ? (1u << NV2A_VSH_INPUTS) - 1u : pos_part()->inputs;
}

int nv2a_vsh_run_position(const float in[NV2A_VSH_INPUTS][4], float pos[4])
{
    Nv2aVshOutput o;
    if (!vsh_whole()) {
        const PosPart *p = pos_part();
        vec4 regs[13];
        float outregs[13][4];
        vsh_init_regs(regs, &regs[12], outregs);
        dec_run(p->ins, p->n, in, regs, outregs);
        memcpy(pos, regs[12].v, sizeof regs[12].v);
        return p->final;
    }
    if (!nv2a_vsh_run(in, &o)) return 0;
    memcpy(pos, o.pos, sizeof o.pos);
    return 1;
}

int nv2a_vsh_run(const float in[NV2A_VSH_INPUTS][4], Nv2aVshOutput *out)
{
    int mode = vsh_mode();

    if (mode == 1)
        return vsh_run_decoded(in, out);
    if (mode == 2 && !s_cxt_write) {
        /* A program that writes c[] would write it twice; those run once. */
        static unsigned long long checked;
        static unsigned told;
        Nv2aVshOutput ref = {0};
        int r1 = vsh_run_fields(in, &ref);
        int r2 = vsh_run_decoded(in, out);

        if (r1 != r2 || (r1 && memcmp(&ref, out, sizeof ref) != 0)) {
            if (told++ < 16)
                fprintf(stderr, "[VSH-CHECK] decoded run differs (fields %d,"
                        " decoded %d): pos %g %g %g %g vs %g %g %g %g\n",
                        r1, r2, ref.pos[0], ref.pos[1], ref.pos[2], ref.pos[3],
                        out->pos[0], out->pos[1], out->pos[2], out->pos[3]);
            *out = ref;
            return r1;
        }
        ++checked;
        if ((checked & (checked - 1)) == 0 && checked >= 1024)
            fprintf(stderr, "[VSH-CHECK] %llu runs identical\n", checked);
        return r2;
    }
    return vsh_run_fields(in, out);
}

static int vsh_run_fields(const float in[NV2A_VSH_INPUTS][4], Nv2aVshOutput *out)
{
    static int dump = -1;
    static uint32_t dumped[16];
    static int ndumped;
    vec4 temp[12], opos;
    float outregs[13][4];
    int a0 = 0;
    uint32_t s;

    if (dump < 0)
        dump = getenv("RECOMP_VSH_DUMP") != NULL;
    if (dump && ndumped < 16) {
        /* By content: titles reload different programs into the same slot. */
        uint32_t h = 2166136261u, t;
        int i, seen = 0;
        for (t = s_start_slot; t < NV2A_VSH_SLOTS; t++) {
            for (i = 0; i < 4; i++)
                h = (h ^ s_program[t][i]) * 16777619u;
            if (field(s_program[t], 3, 0, 1))
                break;
        }
        for (i = 0; i < ndumped; i++)
            if (dumped[i] == h) seen = 1;
        if (!seen) {
            dumped[ndumped++] = h;
            dump_program(s_start_slot);
        }
    }

    vsh_init_regs(temp, &opos, outregs);

    for (s = s_start_slot; s < NV2A_VSH_SLOTS; s++) {
        const uint32_t *ins = s_program[s];
        uint32_t mac = field(ins, 1, 21, 4), ilu = field(ins, 1, 25, 3);
        uint32_t mac_mask = field(ins, 3, 24, 4), ilu_mask = field(ins, 3, 16, 4);
        uint32_t tdst = field(ins, 3, 20, 4);
        uint32_t omask = field(ins, 3, 12, 4), oaddr = field(ins, 3, 3, 8);
        vec4 a = read_src(ins, 0, in, temp, &opos, a0);
        vec4 b = read_src(ins, 1, in, temp, &opos, a0);
        vec4 c = read_src(ins, 2, in, temp, &opos, a0);
        vec4 mres = {{0, 0, 0, 0}}, ires = {{0, 0, 0, 0}};

        if (mac)
            mres = run_mac(mac, a, b, c, &a0);
        if (ilu)
            ires = run_ilu(ilu, c);

        /* Paired with an ILU op the MAC cannot write R1 -- the ILU owns
         * it (xemu vsh-prog.c decode_opcode). */
        if (mac && mac != 13 && mac_mask && !(ilu && tdst == 1)) {
            float *d = tdst == 12 ? opos.v : (tdst < 12 ? temp[tdst].v : NULL);
            if (d) write_masked(d, &mres, mac_mask);
        }
        if (ilu && ilu_mask) {
            /* With any MAC op, the ILU temp destination is R1, even if
             * the MAC half has no temp destination. */
            uint32_t it = mac ? 1u : tdst;
            float *d = it == 12 ? opos.v : (it < 12 ? temp[it].v : NULL);
            if (d) write_masked(d, &ires, ilu_mask);
        }
        /* An output comes only from a unit that ran: a NOP half writes
         * nothing, not zeros (xemu decode_token). */
        if (omask && (field(ins, 3, 2, 1) ? ilu : mac)) {
            const vec4 *src = field(ins, 3, 2, 1) ? &ires : &mres;
            if (!field(ins, 3, 11, 1)) {                  /* to c[] */
                if (s_cxt_write && oaddr < NV2A_VSH_CONSTANTS) {
                    write_masked(s_const[oaddr], src, omask);
                    s_const_version++;
                }
            } else if (oaddr == 0) {
                write_masked(opos.v, src, omask);
            } else if (oaddr < 13) {
                write_masked(outregs[oaddr], src, omask);
            }
        }
        if (field(ins, 3, 0, 1)) {
            vsh_finish(out, &opos, outregs);
            return 1;
        }
    }
    return 0;
}
