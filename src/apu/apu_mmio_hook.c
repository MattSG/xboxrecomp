/*
 * MCPX APU MMIO Hook - trapped APU register access
 *
 * Decodes the faulting instruction with the shared trapped-MMIO decoders
 * (src/platform/mmio_decode.h on x86-64 under a VEH, mmio_decode_a64.h on
 * POSIX arm64 under SIGBUS/SIGSEGV) and routes reads/writes through the MCPX
 * APU register handlers.
 */

#include "apu.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>

/* Global APU state pointer -- referenced from main.c regardless of which
 * platform's MMIO hook is active, so define it before the #if guard. */
MCPXAPUState *g_apu_state = NULL;

/* The MMIO hook decodes x86-64 instructions from a vectored exception
 * handler's CONTEXT: Win32 VEH, or win32_compat's SIGSEGV dispatch. */
#if defined(_WIN32) || defined(__x86_64__)
#include "platform/xbox_winnt.h"
#include "../platform/mmio_decode.h"

/* APU MMIO base in Xbox VA space */
#define APU_MMIO_BASE  0xFE800000u
#define APU_MMIO_SIZE  0x00080000u  /* 512KB */

/* (g_apu_state is defined above, outside the Win32 guard) */

/* Statistics */
static int g_apu_mmio_read_count = 0;
static int g_apu_mmio_write_count = 0;
static int g_apu_mmio_decode_fail = 0;
/* The value the last access read or wrote, for RECOMP_APU_TRACE: tracing
 * must not perform device reads of its own. */
static uint64_t g_apu_mmio_last;

/* ============================================================
 * Instruction decoding: the shared trapped-MMIO decoder
 * (src/platform/mmio_decode.h, covered by tests/mmio_decode), with the
 * APU register model behind it. It also serves the ALU and TEST-immediate
 * forms DirectSound polls with (test dword [reg+disp], imm32), which a
 * private MOV/TEST/CMP/OR/AND decoder here did not.
 * ============================================================ */

/* The model's registers are 32-bit and its read/write ignore the size, so an
 * 8-byte access (the decoder emits size 8 for REX.W) is two 4-byte accesses
 * here; handing it over whole drops the high dword on a store and returns
 * zero for it on a load. The POSIX arm64 hook below splits the same way. */
static uint64_t apu_mmio_rd(void *dev, uint32_t off, int size)
{
    g_apu_mmio_read_count++;
    if (size == 8) {
        uint64_t lo = mcpx_apu_mmio_read((MCPXAPUState *)dev, off, 4);
        uint64_t hi = mcpx_apu_mmio_read((MCPXAPUState *)dev, off + 4, 4);
        return g_apu_mmio_last = lo | (hi << 32);
    }
    return g_apu_mmio_last = mcpx_apu_mmio_read((MCPXAPUState *)dev, off, (unsigned)size);
}

static void apu_mmio_wr(void *dev, uint32_t off, uint64_t v, int size)
{
    g_apu_mmio_write_count++;
    g_apu_mmio_last = v;
    if (size == 8) {
        mcpx_apu_mmio_write((MCPXAPUState *)dev, off, (uint32_t)v, 4);
        mcpx_apu_mmio_write((MCPXAPUState *)dev, off + 4, (uint32_t)(v >> 32), 4);
        return;
    }
    mcpx_apu_mmio_write((MCPXAPUState *)dev, off, v, (unsigned)size);
}

static bool apu_decode_and_handle(PCONTEXT ctx, uint32_t mmio_offset, int is_write)
{
    const uint8_t *ip = (const uint8_t *)ctx->Rip;

    (void)is_write;
    if (!g_apu_state) return false;
    if (mmio_emulate(ctx, mmio_offset, g_apu_state, apu_mmio_rd, apu_mmio_wr))
        return true;

    /* Unrecognized */
    g_apu_mmio_decode_fail++;
    if (g_apu_mmio_decode_fail <= 20) {
        fprintf(stderr, "[APU] MMIO decode fail at RIP=%p offset=0x%X: %02X %02X %02X %02X %02X %02X\n",
                (void*)ctx->Rip, mmio_offset, ip[0], ip[1], ip[2], ip[3], ip[4], ip[5]);
        fflush(stderr);
    }
    return false;
}

/* What the title actually asks the APU for: the register traffic that
 * precedes a wait says what the title is waiting for. Read once: every
 * access passes here. */
static void apu_mmio_trace(int is_write, uint32_t mmio_offset, bool ok)
{
    static int trace = -1;
    static unsigned n;

    if (trace < 0)
        trace = apu_env_on("RECOMP_APU_TRACE");
    if (trace && n++ < 400)
        fprintf(stderr, "  [APUMMIO] %s 0x%05X = %08X%s\n",
                is_write ? "write" : "read ", mmio_offset,
                (uint32_t)g_apu_mmio_last, ok ? "" : "  (decode failed)");
}

/* ============================================================
 * Public API (called from VEH in main.c)
 * ============================================================ */

bool apu_hook_handle_mmio(PCONTEXT ctx, uintptr_t fault_addr,
                          uint32_t fault_xbox_va, int is_write)
{
    uint32_t mmio_offset = fault_xbox_va - APU_MMIO_BASE;
    bool ok;

    g_apu_mmio_last = 0;
    ok = apu_decode_and_handle(ctx, mmio_offset, is_write);
    apu_mmio_trace(is_write, mmio_offset, ok);
    return ok;
}

#endif /* _WIN32 || __x86_64__ */

#if !defined(_WIN32) && defined(__aarch64__)
/* POSIX arm64: the same hook over sigaction + ucontext, with the A64 decoder
 * (src/platform/mmio_decode_a64.h). The host's fault handler reaches it
 * through xbox_PosixMmioFault before it reports a crash. */
#include <signal.h>
#include "../platform/mmio_decode_a64.h"

#define APU_MMIO_BASE  0xFE800000u
#define APU_MMIO_SIZE  0x00080000u

static int g_apu_mmio_decode_fail;

/* The model's registers are 32-bit and its read/write ignore the size, so an
 * 8-byte access (ldr/str x, a d register, each half of a q register) is two
 * 4-byte accesses here, as on Windows. */
static uint64_t apu_mmio_rd(void *dev, uint32_t off, int size)
{
    if (size == 8) {
        uint64_t lo = mcpx_apu_mmio_read((MCPXAPUState *)dev, off, 4);
        uint64_t hi = mcpx_apu_mmio_read((MCPXAPUState *)dev, off + 4, 4);
        return lo | (hi << 32);
    }
    return mcpx_apu_mmio_read((MCPXAPUState *)dev, off, (unsigned)size);
}

static void apu_mmio_wr(void *dev, uint32_t off, uint64_t v, int size)
{
    if (size == 8) {
        mcpx_apu_mmio_write((MCPXAPUState *)dev, off, (uint32_t)v, 4);
        mcpx_apu_mmio_write((MCPXAPUState *)dev, off + 4, (uint32_t)(v >> 32), 4);
        return;
    }
    mcpx_apu_mmio_write((MCPXAPUState *)dev, off, v, (unsigned)size);
}

/* Service one trapped APU access from a SIGBUS/SIGSEGV handler. ucv is the
 * handler's ucontext; is_write is advisory (the decoder reads the opcode).
 * Returns true when the access was emulated and pc advanced. */
bool apu_hook_handle_mmio_posix(void *ucv, uintptr_t fault_addr,
                                uint32_t fault_xbox_va, int is_write)
{
    ucontext_t *uc = (ucontext_t *)ucv;
    uint32_t off = fault_xbox_va - APU_MMIO_BASE;

    (void)fault_addr; (void)is_write;
    if (!g_apu_state || off >= APU_MMIO_SIZE)
        return false;
    if (mmio_emulate_a64(uc, off, g_apu_state, apu_mmio_rd, apu_mmio_wr))
        return true;
    g_apu_mmio_decode_fail++;
    /* stdio in a signal handler is not async-signal-safe. The process is
     * about to die of this fault anyway, and the line is what says why;
     * capped at 20, as on Windows. */
    if (g_apu_mmio_decode_fail <= 20)
        fprintf(stderr, "[APU] MMIO decode fail at PC=%p insn=%08X offset=0x%X\n",
                (void *)(uintptr_t)A64_CTX_PC(uc),
                *(const uint32_t *)(uintptr_t)A64_CTX_PC(uc), off);
    return false;
}
#endif

/* A 32-bit access at a constant APU address, straight to the model: what the
 * hooks above do, without the page fault that reaches them. Generated code
 * calls it (tools/recomp/localize.py). 0 without an emulated APU, whose
 * registers are then plain memory. */
int apu_direct32(uint32_t guest_address, uint32_t *value, int is_write)
{
    uint32_t off = guest_address - APU_MMIO_BASE;

    if (!g_apu_state || off >= APU_MMIO_SIZE) return 0;
    if (is_write) apu_mmio_wr(g_apu_state, off, *value, 4);
    else *value = (uint32_t)apu_mmio_rd(g_apu_state, off, 4);
#if defined(_WIN32) || defined(__x86_64__)
    apu_mmio_trace(is_write, off, true);
#endif
    return 1;
}
