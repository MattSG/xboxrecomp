/**
 * Xbox Memory Layout Implementation
 *
 * Maps the XBE data sections to their expected virtual addresses on Windows.
 * This is critical for the recompiled code which references globals by
 * absolute address (e.g., mov eax, [0x004D532C]).
 *
 * Implementation:
 * 1. VirtualAlloc a contiguous region at XBOX_BASE_ADDRESS
 * 2. Copy .rdata and initialized .data from the XBE
 * 3. Zero-fill the BSS region
 * 4. Set memory protection (read-only for .rdata)
 */

#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   /* glibc declares dladdr/Dl_info (RECOMP_WATCH) only under it */
#endif
#include "xbox_memory_layout.h"
#include "kernel.h"
#include "guest_vmem.h"
#include "nv2a_notify_wait.h"
#include "kernel_missing.h"
#include "nv2a_flip_hold.h"
#include "apu/apu_wav.h"
#include "recomp_icall_feedback.h"
#include "platform/host_time.h"   /* xbox_HostNowNs */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int nv2a_d3d_prof_enabled(void);
void nv2a_d3d_prof_add(int slot, long long ticks, unsigned verts);
#include <setjmp.h>
#if !defined(_WIN32)
#include <unistd.h>   /* _exit */
#endif
#if defined(__linux__)
#include <sys/uio.h>  /* process_vm_readv: xbox_GuestRead */
#endif

/* XBE header field offsets (per xboxdevwiki.net/Xbe) */
#define XBE_MAGIC_OFFSET        0x0000
#define XBE_BASE_ADDR_OFFSET    0x0104
#define XBE_HEADER_SIZE_OFFSET  0x0108
#define XBE_SECTION_COUNT_OFFSET 0x011C
#define XBE_SECTION_HEADERS_OFFSET 0x0120
#define XBE_TLS_ADDR_OFFSET     0x012C
#define XBE_STACK_COMMIT_OFFSET 0x0130

/* XBE section header layout (56 bytes each) */
#define SECTHDR_FLAGS       0x00
#define SECTHDR_VA          0x04
#define SECTHDR_VSIZE       0x08
#define SECTHDR_RAW_OFFSET  0x0C
#define SECTHDR_RAW_SIZE    0x10
#define SECTHDR_NAME_ADDR   0x14
#define SECTHDR_SIZE        56

static void *g_memory_base = NULL;
static size_t g_memory_size = 0;
uint32_t g_xbox_stack_base, g_xbox_stack_size;
static uint32_t s_main_stack_base, s_main_stack_size;
static uint32_t s_thread_stack_minimum, g_thread_stack_default;

BOOL xbox_ConfigureThreadStack(uint32_t minimum_bytes)
{
    if (g_memory_base || (minimum_bytes & 4095u)) return FALSE;
    s_thread_stack_minimum=minimum_bytes;
    return TRUE;
}
uint32_t g_xbox_kernel_data_base;
static uint32_t s_kernel_data_base;

BOOL xbox_ConfigureKernelData(uint32_t base)
{
    if (g_memory_base || (base & 4095u) ||
        (base && base < XBOX_BASE_ADDRESS) ||
        (uint64_t)base + XBOX_KERNEL_DATA_SIZE > UINT32_MAX)
        return FALSE;
    s_kernel_data_base = g_xbox_kernel_data_base = base;
    return TRUE;
}
static void xbox_allocators_reset(void);
static void xbox_allocator_cache_sync(void);
static uint32_t heap_runtime_floor(void);

BOOL xbox_ConfigureMainStack(uint32_t base, uint32_t size)
{
    if (g_memory_base || (base & 4095u) || (size & 4095u) ||
        (base && (!size || base < XBOX_BASE_ADDRESS)) ||
        (uint64_t)base + size > UINT32_MAX)
        return FALSE;
    s_main_stack_base = base;
    s_main_stack_size = size;
    return TRUE;
}

static ptrdiff_t g_memory_offset = 0;  /* actual_base - XBOX_BASE_ADDRESS */
/* One lock for heap, contiguous and reservation ownership metadata. */
static CRITICAL_SECTION g_allocator_lock;
static int g_allocator_lock_initialized;

/* Actual mapped RAM for this run; see the header. Default retail 64 MB. */
size_t g_xbox_total_ram = XBOX_TOTAL_RAM;
size_t g_xbox_map_size = 0;   /* 0 = same as RAM */

void xbox_SetTotalRam(size_t bytes)
{
    g_xbox_total_ram = bytes;
}


void xbox_SetMapSize(size_t bytes)
{
    g_xbox_map_size = bytes;
}

/* File mapping handle for the Xbox memory region.
 * Using CreateFileMapping + MapViewOfFileEx lets the base, the contiguous
 * window and the tiled aperture be views of the same pages, so a write through
 * 0xF0000000 reads back through the normal address. */
static HANDLE g_mapping_handle = NULL;

/* Slots above the mapped range reserved without a placeholder span (see
 * xbox_MemoryLayoutInit). Released at shutdown. */
static void *g_gap_reserved[XBOX_NUM_MIRRORS] = {0};

/* The base view and the slots above it occupy one contiguous span. Reserving
 * that span up front keeps those addresses ours: on a host that chose the base
 * for us they run through whatever the loader already owns, and a guest access
 * there would read host memory instead of faulting. */
static void *g_span_base = NULL;
static size_t g_span_size = 0;
#ifndef _WIN32
static uint64_t g_span_reservation_id = 0;
#endif
static void *g_tiled_view = NULL;
#ifdef _WIN32
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER 0x00004000
#endif
#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif
#ifndef MEM_COALESCE_PLACEHOLDERS
#define MEM_COALESCE_PLACEHOLDERS 0x00000001
#endif
#ifndef MEM_RESERVE
#define MEM_RESERVE 0x00002000
#endif
#ifndef MEM_COMMIT
#define MEM_COMMIT 0x00001000
#endif
#ifndef PAGE_NOACCESS
#define PAGE_NOACCESS 0x01
#endif
typedef PVOID (WINAPI *XBOX_VirtualAlloc2)(HANDLE, PVOID, SIZE_T,
                                          ULONG, ULONG, PVOID, ULONG);
typedef PVOID (WINAPI *XBOX_MapViewOfFile3)(HANDLE, HANDLE, PVOID,
                                            ULONG64, SIZE_T, ULONG, ULONG,
                                            PVOID, ULONG);
typedef BOOL (WINAPI *XBOX_UnmapViewOfFile2)(HANDLE, PVOID, ULONG);
static XBOX_VirtualAlloc2 s_virtual_alloc2;
static XBOX_MapViewOfFile3 s_map_view_of_file3;
static XBOX_UnmapViewOfFile2 s_unmap_view_of_file2;
static int g_placeholder_span = 0;

static int xbox_split_placeholder(void *address, size_t size)
{
    return VirtualFree(address, size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
}

static void *xbox_map_placeholder(HANDLE mapping, uintptr_t address,
                                 ULONG64 offset, size_t size)
{
    MEMORY_BASIC_INFORMATION mbi;
    SIZE_T queried = VirtualQuery((void *)address, &mbi, sizeof(mbi));
    int is_whole_placeholder = queried && mbi.AllocationBase == (void *)address &&
                               mbi.RegionSize == size && mbi.Type == MEM_PRIVATE;
    if (!is_whole_placeholder && !xbox_split_placeholder((void *)address, size)) {
        MEMORY_BASIC_INFORMATION mbi;
        SIZE_T queried = VirtualQuery((void *)address, &mbi, sizeof(mbi));
        fprintf(stderr, "  Placeholder split failed at %p size %zu (error %lu)\n",
                (void *)address, size, GetLastError());
        if (queried)
            fprintf(stderr, "    region base=%p allocation=%p size=%zu state=0x%lx type=0x%lx\n",
                mbi.BaseAddress, mbi.AllocationBase, (size_t)mbi.RegionSize,
                mbi.State, mbi.Type);
        return NULL;
    }
    void *view = s_map_view_of_file3(mapping, GetCurrentProcess(), (void *)address,
                               offset, size, MEM_REPLACE_PLACEHOLDER,
                               PAGE_READWRITE, NULL, 0);
    if (!view)
        fprintf(stderr, "  Placeholder view failed at %p size %zu offset %llu (error %lu)\n",
                (void *)address, size, (unsigned long long)offset, GetLastError());
    return view;
}
#endif

/* Contiguous / physical memory window (see MemoryLayoutInit).
 * XBOX_CONTIG_BASE / XBOX_CONTIG_SIZE come from kernel.h - the bridges need
 * the same numbers for MmClaimGpuInstanceMemory. */
static void *g_contig_memory = NULL;
static int g_contig_is_view = 0;
static int g_kernel_memory_owned = 0;

/* NV2A GPU register aperture (see MemoryLayoutInit). Backed as plain RAM so
 * that D3D8 code linked into the title can poke it without faulting. */
#define XBOX_NV2A_BASE 0xFD000000u
#define XBOX_NV2A_SIZE (16u * 1024u * 1024u)
static void *g_nv2a_memory = NULL;
static HANDLE g_nv2a_mapping = NULL;

/* MCPX southbridge register span: APU 0xFE800000 through NIC 0xFEF00000. */
#define XBOX_MCPX_BASE 0xFE800000u
#define XBOX_MCPX_SIZE (8u * 1024u * 1024u)
static void *g_mcpx_memory = NULL;
static HANDLE g_mcpx_mapping = NULL;

/* Flash ROM. The console's 256 KB flash is mirrored through the top of the
 * address space, and the MCPX span above stops one page short of it -- so a
 * title that touches it faulted on an address that is perfectly ordinary on
 * hardware.
 *
 * The Xbox Dashboard does, from two directions at once: its XIP workers hash
 * 64 KB from 0xFF000000 (it verifies archives against digests), and its render
 * path writes to 0xFF000040. Both are hard faults today, and they kill the
 * process a few dozen lines after its first frame clears.
 *
 * Plain memory, like the other two apertures, and mapped for the same stated
 * reason: a read of zero is survivable, a fault is not. Zeros are not the
 * console's BIOS, so a digest taken over this will not match one taken over
 * real flash -- that is a separate question from whether the access should
 * fault, and this is the half that has an obviously right answer. */
#define XBOX_FLASH_BASE 0xFF000000u
#define XBOX_FLASH_SIZE (1u * 1024u * 1024u)
static void *g_flash_memory = NULL;
static HANDLE g_flash_mapping = NULL;

#define XBOX_IOMAP_START 0xE8000000u
#define XBOX_IOMAP_END   0xF0000000u
#define XBOX_IOMAP_MAX   128
static SRWLOCK g_iomap_lock = SRWLOCK_INIT;
static int g_iomap_available;
static struct {
    void *view, *address;
    uint32_t physical, canonical, view_bytes, bytes, protect;
    uint16_t *page_protect;
} g_iomaps[XBOX_IOMAP_MAX];
/* The contiguous window's backing section. It is a file mapping rather than
 * plain committed memory for one reason: the tiled aperture has to be a
 * second view of the very same bytes, and only a mapping can be mapped
 * twice. See the tiled aperture below for why that matters.
 */
static HANDLE g_contig_mapping = NULL;
/* Contiguous offsets are not the whole range below a bump pointer: alignment
 * gaps and ordinary RAM can sit below that high-water mark. Publish exact
 * allocations so bus masters resolve only memory the runtime handed out. */
#define XBOX_CONTIG_MAX_ALLOCS (XBOX_CONTIG_SIZE / 4096u)
/* Exact coverage persists for the process lifetime: free/reuse only split
 * or coalesce covered spans. Table entries themselves can move under the
 * allocator lock; DMA caches may retain copied bounds, never entry pointers. */
static struct { uint32_t offset, size; volatile LONG in_use; } g_contig_allocs[XBOX_CONTIG_MAX_ALLOCS];
static volatile LONG g_contig_alloc_count;
/* How much of the tiled aperture can exist.
 *
 * Two ceilings, both below the mapped RAM size once that is large:
 *
 *   - it starts at 0xF0000000 in a 32-bit guest address space, so it can
 *     never reach past 0x100000000; and
 *   - the NV2A register aperture sits at 0xFD000000, which is where the
 *     window really ends on hardware.
 *
 * Asking for the full RAM size overlapped both and MapViewOfFileEx failed
 * with ERROR_INVALID_ADDRESS -- a warning at startup and then a fault on the
 * title's first surface write, with nothing connecting the two. */
/* How much guest address space is mapped.
 *
 * For anything that dereferences an address it read out of guest memory --
 * a descriptor pointer a device model follows, say. Those are attacker-ish
 * input in the only sense that matters here: the title can leave one
 * uninitialised, and 0xCCCCCCCC dereferenced is a crash in the runtime
 * rather than a fault the title would have taken. */
int xbox_GuestRead(uint32_t va, void *out, size_t size)
{
#ifdef _WIN32
    SIZE_T copied = 0;
    uintptr_t host;
    if (va < 0x10000u || size > UINT32_MAX || va > UINT32_MAX - size)
        return 0;
    host = (uintptr_t)va + (uintptr_t)xbox_GetMemoryOffset();
    if (host > UINTPTR_MAX - size)
        return 0;
    return ReadProcessMemory(GetCurrentProcess(), (const void *)host, out, size, &copied)
           && copied == size;
#else
    uintptr_t host;
    if (va < 0x10000u || size > UINT32_MAX || va > UINT32_MAX - size)
        return 0;
    host = (uintptr_t)va + (uintptr_t)xbox_GetMemoryOffset();
#if defined(__linux__)
    {
        /* The kernel copies and reports an unmapped or protected page as an
         * error, as ReadProcessMemory does: no fault reaches the MMIO handler. */
        struct iovec local = { out, size }, remote = { (void *)host, size };
        return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)size;
    }
#else
    if (!xbox_GuestMapped(va, (uint32_t)size))
        return 0;
    memcpy(out, (const void *)host, size);
    return 1;
#endif
#endif
}

int xbox_GuestRangeInWindow(uint32_t va, uint32_t bytes)
{
    return va >= 0x10000u && va < XBOX_DEVKIT_RAM && bytes <= XBOX_DEVKIT_RAM - va;
}

/* Per-frame hooks ask about the same committed region many times a frame, and each VirtualQuery is a
 * system call that walks the whole region (on POSIX, a parse of /proc/self/maps). The last few regions
 * a thread found committed (hooks ask about the stack, the heap and the image by turns) are remembered
 * for a quarter of a second; a region that is not committed (MMIO windows, guard pages) is never
 * remembered. The guest's RAM is one allocation that lives for the whole run, and a query followed by
 * a read was never atomic anyway. */
enum { MAPPED_CACHE_MS = 250, MAPPED_CACHED = 4 };
static RECOMP_TLS struct { uintptr_t lo, hi; ULONGLONG stamp; } s_mapped[MAPPED_CACHED];
static RECOMP_TLS unsigned s_mapped_next;

static int mapped_cached(uintptr_t host, uint32_t bytes, ULONGLONG now)
{
    for (unsigned i = 0; i < MAPPED_CACHED; ++i)
        if (host >= s_mapped[i].lo && host < s_mapped[i].hi && bytes <= s_mapped[i].hi - host &&
            now - s_mapped[i].stamp < MAPPED_CACHE_MS)
            return 1;
    return 0;
}

static void mapped_remember(uintptr_t lo, uintptr_t hi, ULONGLONG now)
{
    unsigned i = 0;
    while (i < MAPPED_CACHED && s_mapped[i].lo != lo) ++i;      /* a stale entry of its own first */
    if (i == MAPPED_CACHED) i = s_mapped_next++ % MAPPED_CACHED;
    s_mapped[i].lo = lo;
    s_mapped[i].hi = hi;
    s_mapped[i].stamp = now;
}

int xbox_GuestMapped(uint32_t va, uint32_t bytes)
{
    uintptr_t host;
    if (!xbox_GuestRangeInWindow(va, bytes))
        return 0;
    host = (uintptr_t)va + (uintptr_t)xbox_GetMemoryOffset();
#ifdef _WIN32
    {
        MEMORY_BASIC_INFORMATION info;
        ULONGLONG now = GetTickCount64();
        if (mapped_cached(host, bytes, now)) return 1;
        if (!VirtualQuery((void *)host, &info, sizeof info) || info.State != MEM_COMMIT ||
            (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
            return 0;
        mapped_remember((uintptr_t)info.BaseAddress, (uintptr_t)info.BaseAddress + info.RegionSize, now);
        return host + bytes <= (uintptr_t)info.BaseAddress + info.RegionSize;
    }
#else
    {
        FILE *maps;
        char line[256], access[5];
        unsigned long long lo, hi;
        int mapped = 0;
        ULONGLONG now = GetTickCount64();
        if (mapped_cached(host, bytes, now)) return 1;
        if (!(maps = fopen("/proc/self/maps", "r")))
            return 0;
        while (!mapped && fgets(line, sizeof line, maps))
            if (sscanf(line, "%llx-%llx %4s", &lo, &hi, access) == 3 &&
                access[0] == 'r' && access[1] == 'w' &&
                host >= lo && host + bytes <= hi) {
                mapped = 1;
                mapped_remember((uintptr_t)lo, (uintptr_t)hi, now);
            }
        fclose(maps);
        return mapped;
    }
#endif
}

size_t xbox_GetMappedSize(void)
{
    return g_memory_size;
}

int xbox_IsContiguousMemoryAvailable(void)
{
    int available;
    available = g_iomap_available && g_memory_base && g_contig_memory;    /* no lock: see xbox_PhysicalAddressResolve */
    return available;
}

static uint32_t xbox_ram_physical_base_unlocked(void)
{
    uint64_t base;
    if (!g_iomap_available || !g_memory_base || !g_memory_size) return 0;
    base = ((uint64_t)g_memory_size + XBOX_CONTIG_SIZE - 1u) &
           ~((uint64_t)XBOX_CONTIG_SIZE - 1u);
    /* Keep the synthetic RAM range disjoint from guest VAs and all current
     * device apertures. A too-large layout remains usable through guest VAs;
     * it simply has no 32-bit runtime physical namespace. */
    if (!base || base + g_memory_size > XBOX_NV2A_BASE ||
        base + g_memory_size > UINT32_MAX)
        return 0;
    return (uint32_t)base;
}

uint32_t xbox_GetRamPhysicalBase(void)
{
    uint32_t base;
    AcquireSRWLockShared(&g_iomap_lock);
    base = xbox_ram_physical_base_unlocked();
    ReleaseSRWLockShared(&g_iomap_lock);
    return base;
}

int xbox_PhysicalAddressResolve(uint32_t physical, uint32_t bytes,
                                uint32_t *guest_va)
{
    uint64_t end = (uint64_t)physical + bytes;
    uint32_t ram_base;
    if (!bytes || end > 0x100000000ULL) return 0;
    /* No lock: the layout is set before the title runs and stays until it ends, and the
     * renderer asks this several times a draw. */
    ram_base = xbox_ram_physical_base_unlocked();
    if (ram_base && physical >= ram_base &&
        end <= (uint64_t)ram_base + g_memory_size) {
        if (guest_va) *guest_va = physical - ram_base;
        return 1;
    }
    /* MapPhysicalMemory exposes the complete backed contiguous section. Its
     * unallocated pages still resolve to that section; callers that model
     * allocation ownership can retain their narrower policy separately. */
    if (physical < XBOX_CONTIG_SIZE && end <= XBOX_CONTIG_SIZE &&
        xbox_IsContiguousMemoryAvailable()) {
        if (guest_va) *guest_va = XBOX_CONTIG_BASE + physical;
        return 2;
    }
    return 0;
}

static size_t xbox_TiledApertureSize(void)
{
    uint64_t end = XBOX_NV2A_BASE < 0x100000000ULL
                 ? XBOX_NV2A_BASE : 0x100000000ULL;
    size_t max = (size_t)(end - XBOX_TILED_BASE);
    return g_memory_size < max ? g_memory_size : max;
}

static HANDLE g_nv2a_ack_thread = NULL;
static volatile LONG g_nv2a_ack_stop = 0;
static XBOX_NV2A_WAKE g_nv2a_wake;

/*
 * NV2A busy-bit acknowledgement.
 *
 * D3D8 talks to the GPU through set-a-bit / wait-for-hardware-to-clear-it
 * handshakes. Against plain RAM the bit is set and nothing ever clears it, so
 * the title spins forever. Halo hangs in the push-buffer kick at 0x001EF930:
 *
 *     mov  [eax+0x100410], edx     ; set 0x10000
 *   L: test [eax+0x100410], 0x10000
 *     jne  L                       ; wait for the GPU
 *
 * Clearing those bits from a thread is not a hack around the handshake, it is
 * the handshake: on hardware the GPU clears them asynchronously, which is
 * exactly what this does. Work that would have been submitted is being done by
 * the D3D11 layer instead, so acknowledging immediately is honest.
 *
 * Only registers listed here are touched. Blanket-zeroing the aperture would
 * also wipe registers holding real state.
 *
 * ponytail: table-driven, extend as more handshakes turn up. A spin on a bit
 * that is not listed still hangs -- run the title and the watchdog sample will
 * name the register.
 */
static const struct { uint32_t offset; uint32_t busy_mask; } NV2A_ACK[] = {
    { 0x100410, 0x00010000u },  /* PFB flush kick, Halo 0x001EF930 */

    /* Interrupt status registers. These are write-1-to-clear on hardware, so
     * an ISR "clearing" one writes the pending bit back -- against plain RAM
     * that sets it instead, the interrupt stays pending forever, and the
     * service routine re-enters until the stack is gone. Halo dies exactly
     * that way: CMiniport::ServiceGrInterrupt writes 0x1000 to PGRAPH_INTR to
     * acknowledge, reads it back still pending, and recurses into a native
     * stack overflow.
     *
     * Holding them at zero is correct rather than convenient: nothing here
     * ever raises a GPU interrupt, so "none pending" is the truth. */
    { 0x000100, 0xFFFFFFFFu },  /* PMC_INTR_0    */
    { 0x001100, 0xFFFFFFFFu },  /* PBUS_INTR_0   */
    { 0x002100, 0xFFFFFFFFu },  /* PFIFO_INTR_0  */
    { 0x400100, 0xFFFFFFFFu },  /* PGRAPH_INTR   */
    { 0x600100, 0xFFFFFFFFu },  /* PCRTC_INTR_0  */
};

/*
 * Bits that must always read as SET. The mirror image of the table above:
 * where an interrupt-pending bit is false because nothing raises interrupts,
 * a queue-empty bit is true because nothing is queued.
 *
 * Halo's CMiniport::TilingUpdateIdle spins until the PFIFO caches report
 * empty (0x001F5CD1). Zeroed RAM says "not empty" forever, so tile setup
 * during CDevice::InitializeFrameBuffers never completes.
 *
 * Note 0x003220 is deliberately absent -- that one exits on the bit being
 * CLEAR, which zeroed memory already gives.
 */
static const struct { uint32_t offset; uint32_t idle_mask; } NV2A_IDLE[] = {
    { 0x002400, 0x00000010u },  /* PFIFO_RUNOUT_STATUS  LOW_MARK (empty) */
    { 0x003214, 0x00000010u },  /* PFIFO_CACHE1_STATUS  LOW_MARK (empty) */
};

/*
 * PFIFO channel DMA pointers. Software writes DMA_PUT and spins until the GPU
 * advances DMA_GET to match -- "you have consumed everything I submitted".
 * Halo's wait is at 0x001F3948:
 *
 *   L: call BusyLoop
 *      ecx = [[dev+0x2304] + 0x44]   ; DMA_GET
 *      edx = [dev]                   ; DMA_PUT
 *      test (edx ^ ecx), 0xfffffff
 *      jne L
 *
 * [dev+0x2304] is 0xFD800000, so the channel's USER area sits at aperture
 * offset 0x800000 and the two pointers are at +0x40 / +0x44. Copying PUT to
 * GET is the acknowledgement; the commands are not executed from the push
 * buffer here -- the D3D11 layer draws -- so reporting them consumed is the
 * truthful answer.
 *
 * This was written once, removed, and restored. It was removed because
 * [dev+0x2304] read as 0x0080F7FF, i.e. no register to acknowledge -- but that
 * garbage was a downstream symptom of ordinal 47 having no stdcall arg size,
 * which walked esp 8 bytes off and made D3D initialise the DMA channel with
 * `this` = 1. With that fixed the pointer is correct and so is this.
 */
#define NV2A_USER_DMA_PUT 0x800040u
#define NV2A_USER_DMA_GET 0x800044u

/*
 * The same channel's pointers on the PFIFO side of the aperture.
 *
 * The USER area above is the window software writes through; PFIFO holds the
 * engine's own copy, and D3D reads it back on the path where the USER pointer
 * is not usable. The title's channel context switch saves and restores all
 * four of these as one block (DDS9 0x002FE2xx), which is what identifies them:
 *
 *   0x3240 CACHE1_DMA_PUT          0x3248 CACHE1_REF
 *   0x3244 CACHE1_DMA_GET          0x324C CACHE1_DMA_SUBROUTINE
 *
 * DMA_SUBROUTINE matters because it is not a flag: bits 31:1 are the offset
 * the engine returns to when a pushbuffer subroutine ends, and bit 0 says
 * whether one is running. DDS9's free-space calculation (sub_002F6CC0) reads
 * the USER GET first and falls back to this register's return offset when
 * that lands outside the ring -- i.e. "the GPU is off in a subroutine, so ask
 * where it will come back to". Zeroed RAM answers 0 to both, which is below
 * the ring base, and the free-space subtraction then goes negative and is
 * clamped to zero. The reserve wants 0x2000 bytes, gets 0, and spins.
 *
 * Titles using xbox_Nv2aDmaPublish keep these pointers synchronized with the
 * USER channel. PUT is published before USER PUT; GET advances only after the
 * corresponding words have executed and prior readbacks have completed.
 */
#define NV2A_PFIFO_DMA_PUT        0x003240u
#define NV2A_PFIFO_DMA_GET        0x003244u
#define NV2A_PFIFO_REF            0x003248u
#define NV2A_PFIFO_DMA_SUBROUTINE 0x00324Cu
#define NV2A_PGRAPH_STATUS        0x400700u

/* Serialize only the register stores. Neither GPU calls nor waits run while
 * holding this lock, so publication cannot clear a newer submission's busy
 * state or overwrite a concurrently completed GET with an older value. */
static SRWLOCK g_nv2a_dma_lock = SRWLOCK_INIT;
static volatile LONG g_nv2a_dma_sync;

void xbox_Nv2aDmaPublish(uint32_t put_va, uint32_t value)
{
    volatile uint32_t *regs = (volatile uint32_t *)g_nv2a_memory;
    if (!regs || put_va != XBOX_NV2A_BASE + NV2A_USER_DMA_PUT) {
        /* Software channels keep exactly the original guest store, including
         * its normal fault behavior if the supplied address is invalid. */
        *(volatile uint32_t *)((uintptr_t)put_va + g_memory_offset) = value;
        return;
    }
    AcquireSRWLockExclusive(&g_nv2a_dma_lock);
    if (!g_nv2a_dma_sync) {
        *(volatile uint32_t *)((char *)regs + NV2A_PFIFO_DMA_GET) =
            *(volatile uint32_t *)((char *)regs + NV2A_USER_DMA_GET);
        InterlockedExchange(&g_nv2a_dma_sync, 1);
    }
    *(volatile uint32_t *)((char *)regs + NV2A_PFIFO_DMA_PUT) = value;
    *(volatile uint32_t *)((char *)regs + NV2A_PGRAPH_STATUS) =
        value != *(volatile uint32_t *)((char *)regs + NV2A_PFIFO_DMA_GET);
    /* This is the publication observed by the executor. The cache pointers
     * and busy state must already describe it when the guest checks them. */
    *(volatile uint32_t *)((char *)regs + NV2A_USER_DMA_PUT) = value;
    ReleaseSRWLockExclusive(&g_nv2a_dma_lock);
}

/*
 * Free-running counters in the MCPX aperture.
 *
 * Some hardware registers are clocks, not flags: software reads them and waits
 * until the value passes a target. Against zeroed RAM the value never moves and
 * the wait is forever. DirectSound's CMcpxCore::SetupVoiceProcessor spins on
 * the APU sample counter at 0xFE820010 exactly this way, which is where Halo
 * stopped once input initialisation started working.
 *
 * Ticking it is the honest model: on hardware this counter advances on its own
 * whether or not anything is listening.
 *
 * ponytail: the rate is "as fast as this thread loops", not 48 kHz. Nothing
 * paces audio off it yet. Derive it from a real clock if timing starts to
 * matter.
 */
/*
 * AC'97 bus-master reset, modelled by trapping the write rather than by
 * clearing the bit afterwards.
 *
 * Each of the three DMA channels -- PCM In, PCM Out, Mic In -- has a one-byte
 * control register at NABM + 0x0B, and bit 1 is RR, "Reset Registers".
 * Software sets it and waits for the controller to clear it. DDS9 does that
 * inside DirectSoundCreate, and the wait is worth quoting because it is not a
 * poll:
 *
 *     mov  cl, [eax+0xFEC0010B]
 *     and  cl, 2
 *   L: test cl, cl
 *     jne  L
 *
 * MSVC hoisted the load out of the loop -- the pointer was not volatile -- so
 * the title reads the register exactly ONCE, a few instructions after writing
 * it, and spins forever on whatever that single read returned. On hardware
 * the reset has long completed by then.
 *
 * That rules out the NV2A_ACK approach. A thread that clears the bit
 * afterwards is racing a window a few instructions wide and gets only one
 * attempt; measured, it loses, and the title sits on a stale cl = 2 while the
 * register itself reads 0. The bit has to be clear at the moment of the read,
 * which means the write must never deposit it.
 *
 * So the page is PAGE_READONLY: reads run at full speed and see plain memory,
 * writes fault. The fault handler makes the page writable, single-steps the
 * faulting instruction, then masks RR out of the three control bytes and
 * re-protects. No instruction decoding, which matters because the write forms
 * a compiler emits here are not worth enumerating -- and being wrong about
 * one would corrupt a register rather than fail visibly.
 *
 * Only RR. Bit 0 is RPBM, run/pause bus master, which software owns.
 */
#define AC97_NABM_OFFSET  0x400000u   /* 0xFEC00000 within the MCPX aperture */
#define AC97_TRAP_BYTES   0x1000u
#define AC97_RR           0x02u

static void *g_ac97_page = NULL;      /* host address of the trapped page */
static void *g_ac97_veh  = NULL;
static RECOMP_TLS int s_ac97_stepping = 0;
static RECOMP_TLS void *s_ac97_step_page;

static void ac97_clear_reset_bits(void *page)
{
    /* Every bus-master channel, not the three a PC AC'97 has.
     *
     * The generic controller has PCM In, PCM Out and Mic In at NABM +0x00,
     * +0x10 and +0x20; the MCPX has more, and DDS9 walks a table of channel
     * offsets rather than naming them. It reset the channel at +0x00 first
     * and then one at +0x60 -- which a three-entry list did not cover, so it
     * spun on the second exactly as it had on the first. Sweeping the whole
     * NABM block is both simpler and right: +0x0B is the control byte of
     * whatever channel lives there, and RR is the same bit in all of them. */
    uint32_t off;

    for (off = 0x10B; off < 0x180; off += 0x10) {
        volatile uint8_t *r = (volatile uint8_t *)((char *)page + off);
        if (*r & AC97_RR)
            *r = (uint8_t)(*r & ~AC97_RR);
    }
}

static LONG CALLBACK ac97_write_veh(PEXCEPTION_POINTERS ep)
{
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    DWORD old;

    if (!g_ac97_page)
        return EXCEPTION_CONTINUE_SEARCH;

    /* Second half: the faulting write has now executed. Apply what the
     * controller would have done and close the page again. Thread-local,
     * because another thread must not mistake its own single-step for this
     * one -- and re-protecting from the wrong thread would strand this one
     * mid-step. */
    if (code == EXCEPTION_SINGLE_STEP && s_ac97_stepping) {
        s_ac97_stepping = 0;
        ac97_clear_reset_bits(s_ac97_step_page);
        VirtualProtect(s_ac97_step_page, AC97_TRAP_BYTES, PAGE_READONLY, &old);
        s_ac97_step_page = NULL;
        ep->ContextRecord->EFlags &= ~0x100u;   /* clear TF */
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    if (code == EXCEPTION_ACCESS_VIOLATION
            && ep->ExceptionRecord->ExceptionInformation[0] == 1) {
        uintptr_t fault = ep->ExceptionRecord->ExceptionInformation[1];
        uint32_t physical;
        int alias = fault >= (uintptr_t)g_memory_offset &&
                    fault - (uintptr_t)g_memory_offset <= UINT32_MAX
            ? xbox_IoMappingResolve((uint32_t)(fault - (uintptr_t)g_memory_offset), 1, &physical) : 0;
        uintptr_t canonical = alias == 1 ? (uintptr_t)physical + g_memory_offset : fault;
        if (alias < 0) return EXCEPTION_CONTINUE_SEARCH;

        if (canonical >= (uintptr_t)g_ac97_page
                && canonical < (uintptr_t)g_ac97_page + AC97_TRAP_BYTES) {
            void *page = (void *)(fault & ~(uintptr_t)(AC97_TRAP_BYTES - 1));
            if (!VirtualProtect(page, AC97_TRAP_BYTES,
                                PAGE_READWRITE, &old))
                return EXCEPTION_CONTINUE_SEARCH;
            s_ac97_step_page = page;
            s_ac97_stepping = 1;
            ep->ContextRecord->EFlags |= 0x100u;   /* TF: step the write */
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

/* Arm the trap. Called once the MCPX aperture exists, and only alongside the
 * rest of RECOMP_AC97_READY: a title that never gets as far as resetting a
 * channel has nothing to gain from it, and the page fault costs something. */
static void ac97_arm_write_trap(void)
{
    DWORD old;

    if (!g_mcpx_memory || g_ac97_page)
        return;
    g_ac97_page = (char *)g_mcpx_memory + AC97_NABM_OFFSET;
    /* First, so it runs before the game target's own crash reporter, which
     * would otherwise print the write as an access violation. */
    g_ac97_veh = AddVectoredExceptionHandler(1, ac97_write_veh);
    if (!g_ac97_veh
            || !VirtualProtect(g_ac97_page, AC97_TRAP_BYTES,
                               PAGE_READONLY, &old)) {
        if (g_ac97_veh) {
            RemoveVectoredExceptionHandler(g_ac97_veh);
            g_ac97_veh = NULL;
        }
        g_ac97_page = NULL;
        fprintf(stderr, "  AC97: could not arm the bus-master write trap;"
                        " a channel reset will spin\n");
        return;
    }
    fprintf(stderr, "  AC97: bus-master writes trapped at 0x%08X"
                    " (channel reset completes on write)\n",
            XBOX_MCPX_BASE + AC97_NABM_OFFSET);
}

static int fence_readable(uint32_t va, uint32_t bytes);  /* defined below */

/* Hold a guest global at a value. A bring-up probe.
 *
 * There is exactly one reason this exists: to answer "is the title waiting on
 * this?" in one run, before spending a day making the thing that would set it
 * honestly. It is not a fix and must not be mistaken for one -- whatever it
 * holds, nothing in the guest is producing, so the state it fakes is
 * inconsistent with everything downstream of it by construction.
 *
 * RECOMP_POKE=0x30F234:1,0x30F238:1
 */
#define XBOX_MAX_POKE 8
static struct { uint32_t va, value; } g_poke[XBOX_MAX_POKE];
static int g_poke_count;

static void poke_init(void)
{
    const char *spec = getenv("RECOMP_POKE");
    char buf[192], *q, *end;

    if (!spec || !*spec)
        return;
    strncpy(buf, spec, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    for (q = buf; *q && g_poke_count < XBOX_MAX_POKE; ) {
        unsigned long va = strtoul(q, &end, 0);
        unsigned long val = 0;
        if (end == q)
            break;
        if (*end == ':')
            val = strtoul(end + 1, &end, 0);
        g_poke[g_poke_count].va    = (uint32_t)va;
        g_poke[g_poke_count].value = (uint32_t)val;
        g_poke_count++;
        q = (*end == ',') ? end + 1 : end;
    }
    if (g_poke_count)
        fprintf(stderr, "  POKE: holding %d guest global(s) -- bring-up probe,"
                        " not a fix\n", g_poke_count);
}

static void poke_tick(void)
{
    int i;

    for (i = 0; i < g_poke_count; i++) {
        if (!fence_readable(g_poke[i].va, 4))
            continue;
        {
            volatile uint32_t *w = (volatile uint32_t *)
                ((uintptr_t)g_poke[i].va + g_memory_offset);
            if (*w != g_poke[i].value)
                *w = g_poke[i].value;
        }
    }
}

static const uint32_t MCPX_COUNTERS[] = {
    0x020010,   /* APU GP sample counter, DirectSound SetupVoiceProcessor */
};

static void *g_mcpx_regs = NULL;
/* Set when the APU's registers are unmapped so they can be routed to the
 * emulated APU. Once that happens they are no longer plain memory, and the
 * counter ticking below must leave them alone -- writing through the pointer
 * faults, and the emulated APU owns those registers anyway. */
static int g_apu_mmio_trapped = 0;

/*
 * GPU completion fences the title waits on in guest memory rather than in the
 * aperture. The port supplies its device pointer/field layout and semaphore
 * selector; the executor supplies the actual release target/value. Publication
 * waits for consumption and prior GPU readbacks.
 */
#define XBOX_MAX_FENCE_MIRRORS 4

typedef struct XBOX_COMMAND_FENCE {
    struct XBOX_COMMAND_FENCE *next;
    uint32_t target, value;
    int native_heap;
} XBOX_COMMAND_FENCE;

static struct {
    uint32_t device_ptr_va;
    uint32_t put_off;
    uint32_t get_ptr_off;
    int command_mode, command_pending;
    uint32_t command_dma, command_offset, command_value, command_fence_va;
    XBOX_COMMAND_FENCE *command_head, *command_tail;
    int capture_layout_valid;
    XBOX_NV2A_CAPTURE_LAYOUT capture_layout;
} g_fence_mirrors[XBOX_MAX_FENCE_MIRRORS];
static int g_fence_mirror_count = 0;

int xbox_Nv2aMirrorFence(uint32_t device_ptr_va,
                         uint32_t put_off, uint32_t get_ptr_off)
{
    if (g_fence_mirror_count >= XBOX_MAX_FENCE_MIRRORS)
        return -1;
    g_fence_mirrors[g_fence_mirror_count].device_ptr_va = device_ptr_va;
    g_fence_mirrors[g_fence_mirror_count].put_off = put_off;
    g_fence_mirrors[g_fence_mirror_count].get_ptr_off = get_ptr_off;
    g_fence_mirror_count++;
    fprintf(stderr, "  NV2A fence mirror: device at 0x%08X,"
            " PUT +0x%X -> *(GET +0x%X)\n",
            device_ptr_va, put_off, get_ptr_off);
    return 0;
}

int xbox_Nv2aCommandFence(uint32_t device_ptr_va,
                          uint32_t dma_context, uint32_t semaphore_offset)
{
    for (int i = 0; i < g_fence_mirror_count; i++) {
        if (g_fence_mirrors[i].device_ptr_va != device_ptr_va) continue;
        if (g_fence_mirrors[i].command_pending) return -1;
        g_fence_mirrors[i].command_dma = dma_context;
        g_fence_mirrors[i].command_offset = semaphore_offset;
        g_fence_mirrors[i].command_pending = 0;
        /* Configure before entering guest code. From this point the next
         * submitted counter is never an indication of completed GPU work. */
        g_fence_mirrors[i].command_mode = 1;
        return 0;
    }
    return -1;
}
int xbox_Nv2aCaptureLayout(uint32_t device_ptr_va,
                           const XBOX_NV2A_CAPTURE_LAYOUT *layout)
{
    for (int i = 0; i < g_fence_mirror_count; i++) {
        if (g_fence_mirrors[i].device_ptr_va != device_ptr_va) continue;
        if (layout) g_fence_mirrors[i].capture_layout = *layout;
        g_fence_mirrors[i].capture_layout_valid = layout != NULL;
        return 0;
    }
    return -1;
}

/* A guest address is usable only once the window is mapped and it lands
 * inside it; the chain is followed fresh every poll because the title may not
 * have built it yet. */
static int fence_readable(uint32_t va, uint32_t bytes)
{
    /* Page zero is unmapped, so the bound is the first mapped page rather than
     * just "not null": the device pointer is zero until the title creates the
     * device, and this thread polls from before that. Rejecting only 0 let
     * dev + get_ptr_off through as 0x34 and faulted on the very first tick. */
    if (g_memory_base == NULL || va < XBOX_FS_BASE)
        return 0;
    /* The contiguous window is mapped separately and sits far above the main
     * range, so a size check against g_memory_size rejects it. The fence a
     * title waits on is exactly the kind of block that lives there --
     * MmAllocateContiguousMemory is where a GPU-written semaphore comes
     * from -- so a chain ending in that window has to be followed, not
     * discarded. */
    if (va >= XBOX_CONTIG_BASE
            && (uint64_t)va + bytes <= (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE)
        return g_contig_memory != NULL;
    return (size_t)va + bytes <= g_memory_size;
}

/* The fence paths skip what they cannot read, which is the safe answer, but a
 * skipped fence is one the title waits on forever. Note each (mirror, site)
 * once, with the address, so that stall has a line in the log. */
enum {
    FENCE_SKIP_RELEASE_DEVICE, FENCE_SKIP_RELEASE_DEV, FENCE_SKIP_RELEASE_GET,
    FENCE_SKIP_RELEASE_TARGET, FENCE_SKIP_PUBLISH_FENCE, FENCE_SKIP_PUBLISH_TARGET,
    FENCE_SKIP_TICK_CHAIN
};
static uint32_t s_fence_skip_noted[XBOX_MAX_FENCE_MIRRORS];

static void fence_skip_note(int mirror, int site, const char *what, uint32_t va)
{
    if (s_fence_skip_noted[mirror] & (1u << site))
        return;
    s_fence_skip_noted[mirror] |= 1u << site;
    fprintf(stderr, "  [NV2A] fence mirror %d: %s at 0x%08X is not readable; "
                    "fence not published (logged once per site)\n",
            mirror, what, va);
}

/* Caller-registered guest counters advance only on executed, non-replay flips. */
#define XBOX_MAX_FRAME_COUNTERS 4

/* A counter can belong to the title after all. A title may register the
 * miniport's own vblank count, which D3D's vblank DPC bumps itself once
 * vblanks reach the title (RECOMP_VBLANK); bumped here per flip as well, it
 * ran at the vblank rate plus the flip rate, and video and loads timed on it
 * played too fast. So under the flip hold each bump first checks whether
 * something else moved the counter since the last one; one that keeps moving
 * on its own is the title's and is left alone for as long as it keeps moving
 * (nv2a_flip_hold.h). The first bump only seeds. */
static struct {
    uint32_t device_ptr_va;
    uint32_t counter_off;
    XboxFrameCounterBump bump;
} g_frame_counters[XBOX_MAX_FRAME_COUNTERS];
static int   g_frame_counter_count = 0;
static uint32_t g_frame_counters_owned;

extern int nv2a_pb_exec_flip_pacing(void);

/* Registered counters the title is moving itself right now. */
uint32_t xbox_Nv2aFrameCountersOwned(void) { return g_frame_counters_owned; }

static void frame_counter_bump(int i)
{
    uint32_t dev;
    volatile uint32_t *p;
    int r;

    if (!fence_readable(g_frame_counters[i].device_ptr_va, 4))
        return;
    dev = *(volatile uint32_t *)((uintptr_t)g_frame_counters[i].device_ptr_va
                                 + g_memory_offset);
    if (!fence_readable(dev + g_frame_counters[i].counter_off, 4))
        return;
    p = (volatile uint32_t *)((uintptr_t)(dev + g_frame_counters[i].counter_off)
                              + g_memory_offset);
    r = xbox_FrameCounterBump(&g_frame_counters[i].bump, p,
                              nv2a_pb_exec_flip_pacing(), GetTickCount());
    if (r == XBOX_FRAME_COUNTER_HANDED_OVER) {
        g_frame_counters_owned++;
        fprintf(stderr, "  Frame counter: device at 0x%08X, count +0x%X keeps"
                " moving on its own (0x%08X): the title counts it, the"
                " toolkit stops\n", g_frame_counters[i].device_ptr_va,
                g_frame_counters[i].counter_off, *p);
    } else if (r == XBOX_FRAME_COUNTER_HANDED_BACK) {
        g_frame_counters_owned--;
        fprintf(stderr, "  Frame counter: device at 0x%08X, count +0x%X has"
                " stopped moving on its own: the toolkit bumps it again\n",
                g_frame_counters[i].device_ptr_va,
                g_frame_counters[i].counter_off);
    }
}

int xbox_Nv2aFrameCounter(uint32_t device_ptr_va, uint32_t counter_off)
{
    if (g_frame_counter_count >= XBOX_MAX_FRAME_COUNTERS)
        return -1;
    g_frame_counters[g_frame_counter_count].device_ptr_va = device_ptr_va;
    g_frame_counters[g_frame_counter_count].counter_off   = counter_off;
    g_frame_counter_count++;
    fprintf(stderr, "  Frame counter: device at 0x%08X, count +0x%X on executed flip\n",
            device_ptr_va, counter_off);
    return 0;
}

void xbox_Nv2aFrameCounterFlip(void)
{
    int i;

    for (i = 0; i < g_frame_counter_count; i++)
        frame_counter_bump(i);
}

/* Guest VA of the title's GPU fence word, found through the first registered
 * mirror, or 0 when none is registered or the chain does not resolve into the
 * contiguous window (where a GPU-visible word has to be). Read-only: the
 * pushbuffer executor uses it to keep the NV2A's fence latch consistent with
 * what the mirror writes. */
uint32_t xbox_Nv2aFenceWordVa(void)
{
    for (int i = 0; i < g_fence_mirror_count; i++) {
        uint32_t dev, get_ptr;

        if (!fence_readable(g_fence_mirrors[i].device_ptr_va, 4))
            continue;
        dev = *(volatile uint32_t *)((uintptr_t)g_fence_mirrors[i].device_ptr_va
                                     + g_memory_offset);
        if (!fence_readable(dev + g_fence_mirrors[i].get_ptr_off, 4))
            continue;
        get_ptr = *(volatile uint32_t *)((uintptr_t)(dev + g_fence_mirrors[i].get_ptr_off)
                                         + g_memory_offset);
        if (get_ptr >= XBOX_CONTIG_BASE && get_ptr - XBOX_CONTIG_BASE <= XBOX_CONTIG_SIZE - 4u
                && !(get_ptr & 3u) && fence_readable(get_ptr, 4))
            return get_ptr;
    }
    return 0;
}

/* The title increments its next-fence counter before publishing DMA_PUT.
 * Only an executed semaphore release gives a command-mode mirror a value.
 * Retain the target at execution too: delayed completion must not follow a
 * subsequently replaced device/get pointer and write an unrelated object. */
static void command_fences_publish(void);

void xbox_Nv2aSemaphoreRelease(uint32_t dma_context,
                                uint32_t semaphore_offset, uint32_t value)
{
    for (int i = 0; i < g_fence_mirror_count; i++) {
        uint32_t dev, target;
        if (!g_fence_mirrors[i].command_mode ||
            g_fence_mirrors[i].command_dma != dma_context ||
            g_fence_mirrors[i].command_offset != semaphore_offset) continue;
        if (!fence_readable(g_fence_mirrors[i].device_ptr_va, 4)) {
            fence_skip_note(i, FENCE_SKIP_RELEASE_DEVICE, "device pointer",
                            g_fence_mirrors[i].device_ptr_va);
            continue;
        }
        dev = *(volatile uint32_t *)((uintptr_t)g_fence_mirrors[i].device_ptr_va
                                     + g_memory_offset);
        if (!fence_readable(dev, 1)) {
            fence_skip_note(i, FENCE_SKIP_RELEASE_DEV, "device struct", dev);
            continue;
        }
        if (!fence_readable(dev + g_fence_mirrors[i].get_ptr_off, 4)) {
            fence_skip_note(i, FENCE_SKIP_RELEASE_GET, "GET pointer slot",
                            dev + g_fence_mirrors[i].get_ptr_off);
            continue;
        }
        target = *(volatile uint32_t *)((uintptr_t)(dev + g_fence_mirrors[i].get_ptr_off)
                                        + g_memory_offset);
        if (!fence_readable(target, 4)) {
            fence_skip_note(i, FENCE_SKIP_RELEASE_TARGET, "fence target", target);
            continue;
        }
        /* Consecutive releases to one address can retain the last value in
         * execution order, including uint32 wrap. A target change must retain
         * both writes; a fixed target needs no allocation at all. */
        if (g_fence_mirrors[i].command_pending) {
            XBOX_COMMAND_FENCE *tail = g_fence_mirrors[i].command_tail;
            uint32_t last_target = tail ? tail->target :
                g_fence_mirrors[i].command_fence_va;
            if (last_target == target) {
                if (tail) tail->value = value;
                else g_fence_mirrors[i].command_value = value;
                continue;
            }
            XBOX_COMMAND_FENCE *next = malloc(sizeof *next);
            int native_heap = 0;
            /* Allocation failure must neither drop a target nor publish a
             * partial pass's fences against an older GET. Use the native heap
             * if the CRT allocation fails; exhausted heaps retain the queue
             * while yielding/retrying rather than inventing completion. */
            while (!next) {
                next = HeapAlloc(GetProcessHeap(), 0, sizeof *next);
                if (next) { native_heap = 1; break; }
                SwitchToThread();
                next = malloc(sizeof *next);
            }
            next->native_heap = native_heap;
            next->target = target; next->value = value; next->next = NULL;
            if (tail) tail->next = next;
            else g_fence_mirrors[i].command_head = next;
            g_fence_mirrors[i].command_tail = next;
            continue;
        }
        g_fence_mirrors[i].command_value = value;
        g_fence_mirrors[i].command_fence_va = target;
        g_fence_mirrors[i].command_pending = 1;
    }
}

static int command_fences_pending(void)
{
    for (int i = 0; i < g_fence_mirror_count; i++)
        if (g_fence_mirrors[i].command_pending) return 1;
    return 0;
}

/* Caller has completed the preceding readbacks and published a consumed GET.
 * Partial-pass releases stay queued so guest free-space checks never combine
 * a newer fence completion with an old-lap GET. */
static void command_fences_publish(void)
{
    int changed = 0;
    for (int i = 0; i < g_fence_mirror_count; i++) {
        volatile uint32_t *fence;
        XBOX_COMMAND_FENCE *next;
        int valid = 1;
        if (!g_fence_mirrors[i].command_pending) continue;
        if (!fence_readable(g_fence_mirrors[i].command_fence_va, 4)) {
            fence_skip_note(i, FENCE_SKIP_PUBLISH_FENCE, "fence",
                            g_fence_mirrors[i].command_fence_va);
            continue;
        }
        for (next = g_fence_mirrors[i].command_head; next; next = next->next)
            if (!fence_readable(next->target, 4)) {
                fence_skip_note(i, FENCE_SKIP_PUBLISH_TARGET, "queued fence target",
                                next->target);
                valid = 0;
                break;
            }
        if (!valid) continue;
        fence = (volatile uint32_t *)((uintptr_t)g_fence_mirrors[i].command_fence_va
                                       + g_memory_offset);
        if (*fence != g_fence_mirrors[i].command_value) {
            *fence = g_fence_mirrors[i].command_value;
            changed = 1;
        }
        next = g_fence_mirrors[i].command_head;
        while (next) {
            XBOX_COMMAND_FENCE *done = next;
            fence = (volatile uint32_t *)((uintptr_t)next->target + g_memory_offset);
            if (*fence != next->value) { *fence = next->value; changed = 1; }
            next = next->next;
            if (done->native_heap) HeapFree(GetProcessHeap(), 0, done);
            else free(done);
        }
        g_fence_mirrors[i].command_head = g_fence_mirrors[i].command_tail = NULL;
        g_fence_mirrors[i].command_pending = 0;
    }
    if (changed) xbox_nv2a_wake_publish(&g_nv2a_wake);
}

/*
 * The GPU-notify event the title's D3D blocks on when the push buffer is far
 * ahead of the GPU: it patches a NOP in the submitted stream to raise the
 * notify interrupt, and the interrupt handler sets the event once the GPU
 * reaches it. Nothing here raises that interrupt, so a wait on the event is
 * satisfied instead once the executor has consumed everything submitted
 * (GET == PUT) -- the NOP is in that range, so this can wait longer than the
 * hardware would, never shorter. Without it, D3D's write-back-cache flush
 * spin had to stand in as the barrier, serialising the title with the
 * executor at every kick-off.
 */
static uint32_t g_notify_device_ptr, g_notify_event_off, g_notify_param;
static volatile LONG g_notify_count;
/* Executor-owned sequence. An executed NOP becomes guest-visible only with
 * its consumed GET checkpoint, never while unread words still use that GET. */
static uint32_t s_notify_executed;

int xbox_Nv2aNotifyEvent(uint32_t device_ptr_va, uint32_t event_off, uint32_t nop_param)
{
    g_notify_device_ptr = device_ptr_va;
    g_notify_event_off = event_off;
    g_notify_param = nop_param;
    return 0;
}

/* Record NO_OPERATION(param); completion publishes its interrupt after GET. */
void xbox_Nv2aNop(uint32_t param)
{
    if (param && param == g_notify_param) ++s_notify_executed;
}

int xbox_Nv2aNotifyWait(uint32_t object_va)
{
    volatile uint32_t *put, *get;
    uint32_t dev;
    LONG notified = g_notify_count;
    /* the pointer is in the title image, mapped for as long as it runs */
    if (!g_notify_device_ptr || !g_nv2a_memory || !g_memory_base)
        return 0;
    dev = *(volatile uint32_t *)((uintptr_t)g_notify_device_ptr + g_memory_offset);
    if (object_va != dev + g_notify_event_off)
        return 0;
    put = (volatile uint32_t *)((char *)g_nv2a_memory + NV2A_USER_DMA_PUT);
    get = (volatile uint32_t *)((char *)g_nv2a_memory + NV2A_USER_DMA_GET);
    /* The completed NOP sequence is published after its consumed GET;
     * GET reaching PUT also covers a slot passed before it was patched. */
    xbox_nv2a_notify_wait(&g_nv2a_wake, get, put,
                         &g_notify_count, notified, &g_nv2a_ack_stop);
    return 1;
}

void xbox_Nv2aFenceWait(uint32_t fence_va, uint32_t submitted,
                         uint32_t allowed_distance)
{
    volatile uint32_t *completed;
    /* Invalid/unmapped addresses retain the original guest read's behavior.
     * This helper changes host waiting only; the generated loop always makes
     * its original final read and branch after this returns. */
    if (!g_nv2a_ack_thread || !fence_readable(fence_va, 4)) return;
    completed = (volatile uint32_t *)((uintptr_t)fence_va + g_memory_offset);
    xbox_nv2a_fence_wait(&g_nv2a_wake, completed, submitted, allowed_distance,
                         &g_nv2a_ack_stop);
}

static int nv2a_dma_pending(volatile uint32_t *regs)
{
    return *(volatile uint32_t *)((char *)regs + NV2A_PFIFO_DMA_PUT) !=
           *(volatile uint32_t *)((char *)regs + NV2A_PFIFO_DMA_GET) ||
           *(volatile uint32_t *)((char *)regs + NV2A_PGRAPH_STATUS) != 0;
}

void xbox_Nv2aDmaWait(uint32_t pfifo_base_va)
{
    volatile uint32_t *regs = (volatile uint32_t *)g_nv2a_memory;
    unsigned spins = 0;
    if (!regs || !g_nv2a_dma_sync || !g_nv2a_ack_thread ||
        pfifo_base_va != XBOX_NV2A_BASE) return;
    while (nv2a_dma_pending(regs) &&
           !InterlockedCompareExchange(&g_nv2a_ack_stop, 0, 0)) {
#ifdef _WIN32
        if (++spins & 63) { YieldProcessor(); continue; }
#else
        (void)spins;
#endif
        LONG observed = xbox_nv2a_wake_snapshot(&g_nv2a_wake);
        /* Generation precedes the final predicate check, so completion in
         * the check-to-wait interval cannot be missed. Raw guest writes are
         * noticed by the existing bounded one-millisecond wait fallback. */
        if (!nv2a_dma_pending(regs) ||
            InterlockedCompareExchange(&g_nv2a_ack_stop, 0, 0)) break;
        xbox_nv2a_wake_wait(&g_nv2a_wake, observed);
    }
}

static int s_nv2a_trace = 0;
/* The per-kick DMA_PUT line, only on an explicit RECOMP_NV2A_TRACE. The
 * executor sets s_nv2a_trace too, and a line plus an fflush per kick is
 * hundreds of stderr writes a second on the thread the title waits on. */
static int s_nv2a_trace_kicks = 0;
static int s_nv2a_report = 0;  /* periodic survey/executor report */

/* The display framebuffer, as reported by AvSetDisplayMode. Checksummed once a
 * second so a run can answer the only question that matters before building a
 * presenter: is the guest putting pixels anywhere at all, and do they change
 * from frame to frame. */
static uint32_t s_fb_va, s_fb_pitch;

void xbox_SetDisplayFramebuffer(uint32_t fb_va, uint32_t pitch)
{
    s_fb_va = fb_va;
    s_fb_pitch = pitch;
}

/* Where the title last said its framebuffer is, for anything that wants to read
 * guest pixels directly. There was only a setter, so every such reader carried
 * its own hardcoded address instead -- and a title that moves its framebuffer
 * (which is most of them, once it owns one) left that constant pointing at
 * uninitialised memory. A dump taken there is not empty, it is noise, which
 * reads as "the title drew garbage" rather than "you read the wrong page".
 *
 * This is the resolved address, not the physical one AvSetDisplayMode states:
 * the caller resolves before storing, because a physical framebuffer address
 * read directly lands in the loaded image. Getting that wrong is the same bug
 * twice over -- once in the probe below, once in a caller of this. */
uint32_t xbox_GetDisplayFramebuffer(uint32_t *pitch)
{
    if (pitch)
        *pitch = s_fb_pitch;
    return s_fb_va;
}

static void framebuffer_probe_tick(void)
{
    static DWORD last_ms;
    static uint32_t last_sum;
    DWORD now;
    uint32_t sum = 0, nonzero = 0, i, n, mode_pitch, height;
    uint64_t bytes;
    const uint32_t *p;

    if (!s_nv2a_trace || !s_fb_va || !s_fb_pitch)
        return;
    now = GetTickCount();
    if (last_ms && (now - last_ms) < 1000)
        return;
    last_ms = now;
    if (!xbox_GetDisplayMode(&mode_pitch, NULL, NULL, &height) ||
        mode_pitch != s_fb_pitch)
        return;
    bytes = (uint64_t)s_fb_pitch * height;
    if (bytes > UINT32_MAX || !fence_readable(s_fb_va, (uint32_t)bytes))
        return;
    p = (const uint32_t *)((uintptr_t)s_fb_va + g_memory_offset);
    n = (uint32_t)(bytes / 4);
    for (i = 0; i < n; i++) {
        sum = sum * 33u + p[i];
        if (p[i]) nonzero++;
    }
    fprintf(stderr, "  [FB] 0x%08X sum=%08X nonzero=%u/%u %s\n",
            s_fb_va, sum, nonzero, n,
            sum != last_sum ? "CHANGED" : "same");
    last_sum = sum;
    fflush(stderr);
}

static volatile int s_get_held;
static uint32_t s_get_held_value;
static uint32_t s_get_held_notify;
static int s_scan_incomplete;

static int capture_word(uint32_t base, uint32_t offset, uint32_t *out)
{
    uint64_t wide = (uint64_t)base + offset;
    uint32_t va;
    if (wide > UINT32_MAX) return 0;
    va = (uint32_t)wide;
    if (g_nv2a_memory && va >= XBOX_NV2A_BASE &&
        (uint64_t)va + 4 <= (uint64_t)XBOX_NV2A_BASE + XBOX_NV2A_SIZE) {
        *out = *(volatile uint32_t *)((char *)g_nv2a_memory + (va - XBOX_NV2A_BASE));
        return 1;
    }
    if (!fence_readable(va, 4)) return 0;
    *out = *(volatile uint32_t *)((uintptr_t)va + g_memory_offset);
    return 1;
}

void xbox_Nv2aCaptureSnapshot(XBOX_NV2A_CAPTURE_STATE *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->version = 2; out->bytes = (uint32_t)sizeof *out;
    out->mmio_valid = capture_word(XBOX_NV2A_BASE, NV2A_USER_DMA_PUT, &out->user_put);
    capture_word(XBOX_NV2A_BASE, NV2A_USER_DMA_GET, &out->user_get);
    capture_word(XBOX_NV2A_BASE, NV2A_PFIFO_DMA_PUT, &out->pfifo_put);
    capture_word(XBOX_NV2A_BASE, NV2A_PFIFO_DMA_GET, &out->pfifo_get);
    capture_word(XBOX_NV2A_BASE, NV2A_PFIFO_DMA_SUBROUTINE, &out->pfifo_subroutine);
    out->get_held = s_get_held; out->get_held_value = s_get_held_value;
    out->scan_incomplete = s_scan_incomplete;
    out->notify_count = (uint32_t)g_notify_count;
    out->notify_param = g_notify_param;
    out->notify_device_ptr = g_notify_device_ptr;
    out->notify_event_offset = g_notify_event_off;
    /* counter_mirrors remains zero in the version-1 capture layout. */
    out->frame_counters = (uint32_t)g_frame_counter_count;
    out->mirror_count = (uint32_t)g_fence_mirror_count;
    for (int i = 0; i < g_fence_mirror_count; i++) {
        XBOX_NV2A_CAPTURE_MIRROR *m = &out->mirrors[i];
        XBOX_COMMAND_FENCE *next;
        m->device_ptr_va = g_fence_mirrors[i].device_ptr_va;
        m->put_offset = g_fence_mirrors[i].put_off;
        m->get_ptr_offset = g_fence_mirrors[i].get_ptr_off;
        m->command_mode = g_fence_mirrors[i].command_mode;
        m->command_dma = g_fence_mirrors[i].command_dma;
        m->command_offset = g_fence_mirrors[i].command_offset;
        m->command_pending = g_fence_mirrors[i].command_pending;
        m->command_value = g_fence_mirrors[i].command_value;
        m->command_fence_va = g_fence_mirrors[i].command_fence_va;
        m->command_queue_count = m->command_pending;
        for (next = g_fence_mirrors[i].command_head; next; next = next->next)
            ++m->command_queue_count;
        if (!capture_word(m->device_ptr_va, 0, &m->device_va) ||
            !fence_readable(m->device_va, 1)) continue;
        m->device_valid = 1;
        if (fence_readable(m->device_va, sizeof m->device)) {
            memcpy(m->device, (const void *)((uintptr_t)m->device_va + g_memory_offset),
                   sizeof m->device);
            m->device_bytes = sizeof m->device;
        }
        capture_word(m->device_va, m->put_offset, &m->put_value);
        if (capture_word(m->device_va, m->get_ptr_offset, &m->fence_va))
            m->fence_valid = capture_word(m->fence_va, 0, &m->fence_value);
        if (g_fence_mirrors[i].capture_layout_valid) {
            const XBOX_NV2A_CAPTURE_LAYOUT *layout = &g_fence_mirrors[i].capture_layout;
            if (capture_word(m->device_va, layout->channel_ptr_offset, &m->channel_va)) {
                m->channel_valid = capture_word(m->channel_va, layout->channel_put_offset,
                                                &m->channel_put);
                m->channel_valid &= capture_word(m->channel_va, layout->channel_get_offset,
                                                 &m->channel_get);
            }
            if (capture_word(m->device_va, layout->pfifo_ptr_offset, &m->pfifo_va))
                m->pfifo_valid = capture_word(m->pfifo_va, NV2A_PFIFO_DMA_SUBROUTINE,
                                              &m->pfifo_subroutine);
            m->ring_valid = capture_word(m->device_va, layout->ring_first_offset, &m->ring_first);
            m->ring_valid &= capture_word(m->device_va, layout->ring_last_offset, &m->ring_last);
        }
    }
}

static void nv2a_publish_consumed(volatile uint32_t *regs, uint32_t get,
                                  uint32_t notify_sequence)
{
    AcquireSRWLockExclusive(&g_nv2a_dma_lock);
    *(volatile uint32_t *)((char *)regs + NV2A_USER_DMA_GET) = get;
    if (g_nv2a_dma_sync) {
        *(volatile uint32_t *)((char *)regs + NV2A_PFIFO_DMA_GET) = get;
        *(volatile uint32_t *)((char *)regs + NV2A_PGRAPH_STATUS) =
            get != *(volatile uint32_t *)((char *)regs + NV2A_PFIFO_DMA_PUT);
    }
    ReleaseSRWLockExclusive(&g_nv2a_dma_lock);
    if (!s_scan_incomplete) command_fences_publish();
    /* A later PUT need not be consumed for this actual NOP to complete, but
     * this checkpoint's GET must be visible before the notify waiter returns. */
    if ((uint32_t)g_notify_count != notify_sequence)
        InterlockedExchange(&g_notify_count, (LONG)notify_sequence);
    xbox_nv2a_wake_publish(&g_nv2a_wake);
}

static void nv2a_publish_readback_complete(volatile uint32_t *regs)
{
    extern int nv2a_d3d_writeback_busy(void);
    if (!(s_get_held || (!s_scan_incomplete && command_fences_pending())) ||
        nv2a_d3d_writeback_busy())
        return;
    if (s_get_held) {
        s_get_held = 0;
        nv2a_publish_consumed(regs, s_get_held_value, s_get_held_notify);
    }
    if (!s_scan_incomplete) command_fences_publish();
}

/* Locate gaps between readback polls without changing the ACK schedule.
 * No clocks on the normal path; trace output is limited to slow phases.
 * The submission phase allows normal 60 Hz flip pacing before reporting. */
static int64_t nv2a_ack_hitch_checkpoint(int64_t frequency, int64_t begin,
                                        const char *phase, unsigned limit_ms)
{
    LARGE_INTEGER now;
    if (!frequency) return 0;
    QueryPerformanceCounter(&now);
    if (begin && now.QuadPart - begin > frequency * limit_ms / 1000) {
        double ms = 1000.0 / (double)frequency;
        fprintf(stderr, "[HITCH] phase=%s qpc_ms=%.3f start_qpc_ms=%.3f "
                        "duration_ms=%.3f thread=%lu\n", phase,
                now.QuadPart * ms, begin * ms, (now.QuadPart - begin) * ms,
                (unsigned long)GetCurrentThreadId());
        /* Diagnostic I/O is not part of the following phase. */
        QueryPerformanceCounter(&now);
    }
    return now.QuadPart;
}

/* The PFB flush kick (NV2A_ACK above), which D3D's KickOff waits on. */
#define NV2A_ACK_PFB_FLUSH          0x100410u
/* The vblank's two status bits, which the vblank-ack thread owns. */
#define NV2A_ACK_PMC_INTR_0         0x000100u
#define NV2A_ACK_PMC_INTR_PCRTC     (1u << 24)
#define NV2A_ACK_PCRTC_INTR_0       0x600100u
#define NV2A_ACK_PCRTC_INTR_VBLANK  (1u << 0)
/* The software-method trap's bits (below), which its acknowledgement owns. */
#define NV2A_ACK_PGRAPH_INTR        0x400100u
#define NV2A_ACK_PMC_INTR_PGRAPH    (1u << 12)
static volatile LONG g_pgraph_trap_on = -1;   /* -1 until the first raise */

/* Clear the request bits "hardware" would clear on its own.
 *
 * Also called by the DMA walk between commands (nv2a_pb_scan.c). Under
 * RECOMP_PB_EXEC one pass can take a whole rendered frame; with the bits
 * cleared only here, every XDK D3D kickoff -- which sets 0x100410 bit 16 and
 * spins until it clears -- waited that long. Clearing them from inside the
 * walk answers the kickoff within a few hundred commands. */
static void nv2a_ack_busy_bits(int flip_held)
{
    volatile uint32_t *regs = (volatile uint32_t *)g_nv2a_memory;
    int held = -1;  /* xbox_VblankAckHeld(), asked for at most once */

    if (!regs)
        return;
    for (size_t i = 0; i < sizeof(NV2A_ACK) / sizeof(NV2A_ACK[0]); i++) {
        volatile uint32_t *r =
            (volatile uint32_t *)((char *)regs + NV2A_ACK[i].offset);
        uint32_t mask = NV2A_ACK[i].busy_mask, vbl = 0, v;
        if (flip_held && NV2A_ACK[i].offset == NV2A_ACK_PFB_FLUSH)
            continue;
        /* Once the vblank is delivered its two bits belong to the
         * vblank-ack thread (kernel_bridge.c), which clears them on the
         * DPC's ack. Cleared here too, a pass that landed between the
         * vblank and the DPC's read of PMC_INTR_0 took the vblank away
         * from the DPC: no ack, no count, and the title's present at
         * vblank slipped a frame.
         *
         * Asked only when a vblank bit is up, and once per call: this runs
         * every 256 push-buffer words and on every kickoff, and the
         * question reads the performance counter. Asked for each of the
         * six registers on every call it was 11% of the executor thread
         * in a JSRF level. */
        if (NV2A_ACK[i].offset == NV2A_ACK_PMC_INTR_0)
            vbl = NV2A_ACK_PMC_INTR_PCRTC;
        else if (NV2A_ACK[i].offset == NV2A_ACK_PCRTC_INTR_0)
            vbl = NV2A_ACK_PCRTC_INTR_VBLANK;
        v = *r;
        if (!(v & mask))
            continue;
        /* A vblank bit not up when read is left alone: if it came up since,
         * it is a new vblank, and the next call asks about it. */
        if (!(v & vbl))
            mask &= ~vbl;
        else {
            if (held < 0)
                held = xbox_VblankAckHeld();
            if (held)
                mask &= ~vbl;
        }
        /* With software-method traps on, PGRAPH_INTR is write-1-to-clear
         * and only a trap sets it: its bits are the title's to acknowledge.
         * (A write here would fault on its read-only page, too.) */
        if (g_pgraph_trap_on > 0) {
            if (NV2A_ACK[i].offset == NV2A_ACK_PGRAPH_INTR)
                continue;
            if (NV2A_ACK[i].offset == NV2A_ACK_PMC_INTR_0)
                mask &= ~NV2A_ACK_PMC_INTR_PGRAPH;
        }
        /* Interlocked: the vblank-ack thread and the guest change other
         * bits of the same word meanwhile. */
        if (v & mask)
            InterlockedAnd((volatile LONG *)r, (LONG)~mask);
    }
}

void xbox_Nv2aAckBusyBits(void)
{
    nv2a_ack_busy_bits(0);
}

/* One word of the NV2A register file (offset from the register base), or NULL
 * before it is mapped. The pushbuffer executor writes what the GPU would when
 * it executes a command: PGRAPH state a title reads back, and DMA_GET. */
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset)
{
    if (!g_nv2a_memory || offset + 4 > XBOX_NV2A_SIZE)
        return NULL;
    return (volatile uint32_t *)((char *)g_nv2a_memory + offset);
}

/* Software-method traps (RECOMP_PGRAPH_TRAP=1).
 *
 * D3D marks some pushbuffer points with a NO_OPERATION carrying a value. The
 * GPU stops there, latches the method and value into PGRAPH_TRAPPED_ADDR and
 * TRAPPED_DATA_LOW, and raises the graphics interrupt; D3D's handler reads
 * them back and acknowledges by writing PGRAPH_INTR's bits back, which clears
 * them. XDK 3925 flips this way: the handler queues the flip and the vblank
 * DPC shows it and counts it, and Present waits on that count.
 *
 * PGRAPH_INTR is write-1-to-clear, and the aperture is plain memory, where
 * the handler's write-back leaves the bits set: its DPC re-reads them and runs
 * the same trap again. So with traps on, the PGRAPH page is read-only and a
 * write to it single-steps, like the AC'97 page; a write to PGRAPH_INTR clears
 * the bits it wrote. When none are left, PMC_INTR_0's PGRAPH bit drops and
 * the waiting GPU thread goes on. Reads run at full speed. */
#define PGRAPH_PAGE            0x400000u
#define PGRAPH_INTR_OFF        0x100u
#define PGRAPH_NSOURCE_OFF     0x108u
#define PGRAPH_INTR_EN_OFF     0x140u
#define PGRAPH_FIFO_OFF        0x720u
#define PGRAPH_TRAPPED_ADDR    0x704u
#define PGRAPH_TRAPPED_DATA    0x708u
#define PGRAPH_INTR_NOTIFY     (1u << 0)
#define PGRAPH_INTR_ERROR      (1u << 20)
#define PGRAPH_NSOURCE_NOTIFY  (1u << 0)
#define PMC_INTR_PGRAPH        (1u << 12)

#if defined(_WIN32)
static char *g_pgraph_page;
static CRITICAL_SECTION g_pgraph_cs;          /* the page's open window */
static HANDLE g_pgraph_acked;
static RECOMP_TLS int s_pg_stepping;
static RECOMP_TLS uint32_t s_pg_intr_before;
static RECOMP_TLS int s_pg_intr_write;
static volatile LONG g_pgraph_fifo_gate;      /* the FIFO was open at the raise */

#define PG_REG(off) (*(volatile uint32_t *)(g_pgraph_page + (off)))

/* The trap is over once PGRAPH_INTR is empty and the title has let the FIFO
 * into PGRAPH again. Its handler closes NV_PGRAPH_FIFO for the whole
 * service and reads what the pushbuffer left in the registers after the
 * acknowledgement: a walker resumed at the acknowledgement overwrites them
 * with the next frame's. Read under the page's lock: while a write steps,
 * PGRAPH_INTR holds the value written, not what it leaves. */
static int pgraph_trap_over(void)
{
    int over;

    EnterCriticalSection(&g_pgraph_cs);
    over = !PG_REG(PGRAPH_INTR_OFF)
           && (!g_pgraph_fifo_gate || (PG_REG(PGRAPH_FIFO_OFF) & 1));
    LeaveCriticalSection(&g_pgraph_cs);
    return over;
}

/* PGRAPH_INTR has just changed to v: PMC_INTR_0 follows. */
static void pgraph_intr_settled(uint32_t v)
{
    volatile LONG *pmc = (volatile LONG *)((char *)g_nv2a_memory + NV2A_ACK_PMC_INTR_0);

    if (!v)
        InterlockedAnd(pmc, (LONG)~PMC_INTR_PGRAPH);
}

static LONG CALLBACK pgraph_write_veh(PEXCEPTION_POINTERS ep)
{
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    DWORD old;

    if (code == EXCEPTION_SINGLE_STEP && s_pg_stepping) {
        s_pg_stepping = 0;
        if (s_pg_intr_write) {
            /* What the write left is what it wrote: those bits clear. */
            uint32_t v = s_pg_intr_before & ~PG_REG(PGRAPH_INTR_OFF);
            PG_REG(PGRAPH_INTR_OFF) = v;
            pgraph_intr_settled(v);
        }
        if (pgraph_trap_over())
            SetEvent(g_pgraph_acked);
        VirtualProtect(g_pgraph_page, 0x1000, PAGE_READONLY, &old);
        LeaveCriticalSection(&g_pgraph_cs);
        ep->ContextRecord->EFlags &= ~0x100u;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == EXCEPTION_ACCESS_VIOLATION
            && ep->ExceptionRecord->ExceptionInformation[0] == 1) {
        uintptr_t fault = ep->ExceptionRecord->ExceptionInformation[1];
        uintptr_t base = (uintptr_t)g_pgraph_page;

        if (fault < base || fault >= base + 0x1000)
            return EXCEPTION_CONTINUE_SEARCH;
        /* Held until the step: one write at a time, and none beside the
         * GPU thread's raise. */
        EnterCriticalSection(&g_pgraph_cs);
        if (!VirtualProtect(g_pgraph_page, 0x1000, PAGE_READWRITE, &old)) {
            LeaveCriticalSection(&g_pgraph_cs);
            return EXCEPTION_CONTINUE_SEARCH;
        }
        s_pg_intr_write = fault + 4 > base + PGRAPH_INTR_OFF
                          && fault < base + PGRAPH_INTR_OFF + 4;
        s_pg_intr_before = PG_REG(PGRAPH_INTR_OFF);
        s_pg_stepping = 1;
        ep->ContextRecord->EFlags |= 0x100u;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static void pgraph_trap_init(void)
{
    const char *e = getenv("RECOMP_PGRAPH_TRAP");
    DWORD old;
    LONG on = 0;

    if (e && *e == '1' && g_nv2a_memory) {
        g_pgraph_page = (char *)g_nv2a_memory + PGRAPH_PAGE;
        InitializeCriticalSection(&g_pgraph_cs);
        g_pgraph_acked = CreateEventW(NULL, FALSE, FALSE, NULL);
        /* First, before the title's crash reporter, as for AC'97. */
        if (g_pgraph_acked && AddVectoredExceptionHandler(1, pgraph_write_veh)
                && VirtualProtect(g_pgraph_page, 0x1000, PAGE_READONLY, &old))
            on = 1;
        fprintf(stderr, "  [GPU] software-method traps %s\n",
                on ? "on (PGRAPH_INTR write-1-to-clear)" : "could not be armed");
        fflush(stderr);
    }
    InterlockedExchange(&g_pgraph_trap_on, on);
}

int xbox_Nv2aPgraphTrapOn(void)
{
    if (g_pgraph_trap_on < 0)
        pgraph_trap_init();
    return g_pgraph_trap_on > 0;
}

int xbox_Nv2aPgraphRaise(uint32_t trapped_addr, uint32_t data)
{
    static int said;
    uint32_t en, bit;
    DWORD old;

    if (!xbox_Nv2aPgraphTrapOn())
        return 0;
    en = PG_REG(PGRAPH_INTR_EN_OFF);
    bit = (en & PGRAPH_INTR_NOTIFY) ? PGRAPH_INTR_NOTIFY
        : (en & PGRAPH_INTR_ERROR) ? PGRAPH_INTR_ERROR : 0;
    if (said < 3) {
        said++;
        fprintf(stderr, "  [GPU] trap %08X data %08X: PGRAPH_INTR_EN %08X%s\n",
                trapped_addr, data, en, bit ? "" : ", not raised");
        fflush(stderr);
    }
    if (!bit)
        return 0;
    EnterCriticalSection(&g_pgraph_cs);
    VirtualProtect(g_pgraph_page, 0x1000, PAGE_READWRITE, &old);
    PG_REG(PGRAPH_TRAPPED_ADDR) = trapped_addr;
    PG_REG(PGRAPH_TRAPPED_DATA) = data;
    PG_REG(PGRAPH_NSOURCE_OFF) = PGRAPH_NSOURCE_NOTIFY;
    InterlockedExchange(&g_pgraph_fifo_gate, PG_REG(PGRAPH_FIFO_OFF) & 1);
    PG_REG(PGRAPH_INTR_OFF) |= bit;
    ResetEvent(g_pgraph_acked);
    VirtualProtect(g_pgraph_page, 0x1000, PAGE_READONLY, &old);
    LeaveCriticalSection(&g_pgraph_cs);
    InterlockedOr((volatile LONG *)((char *)g_nv2a_memory + NV2A_ACK_PMC_INTR_0),
                  (LONG)PMC_INTR_PGRAPH);
    return 1;
}

int xbox_Nv2aPgraphWaitAck(uint32_t timeout_ms)
{
    static volatile LONG giveups;
    uint32_t waited;
    DWORD old;
    static int spin = -1;

    if (spin < 0) {
        const char *e = getenv("RECOMP_TRAP_SPIN");
        spin = !(e && !strcmp(e, "0"));
    }
    /* The title's handler can KickOff before it acknowledges, spinning on
     * the PFB flush that only this thread clears: answered once per 2 ms
     * wait, every trap cost milliseconds. So poll, and answer the flush as
     * it appears. RECOMP_TRAP_SPIN=0: the 2 ms waits. */
    if (spin) {
        volatile LONG *flush = (volatile LONG *)((char *)g_nv2a_memory + NV2A_ACK_PFB_FLUSH);
        uint64_t start = xbox_HostNowNs(), raised = 0, now;

        for (;;) {
            if (pgraph_trap_over()
                    || WaitForSingleObject(g_pgraph_acked, 0) == WAIT_OBJECT_0)
                return 1;
            if (*flush & (LONG)NV2A_ACK[0].busy_mask)
                InterlockedAnd(flush, ~(LONG)NV2A_ACK[0].busy_mask);
            now = xbox_HostNowNs();
            if (now - start >= (uint64_t)timeout_ms * 1000000u)
                break;
            /* Asked again every 2 ms, as below. */
            if (!raised || now - raised >= 2000000u) {
                nv2a_ack_busy_bits(0);
                xbox_Nv2aRaiseGpuIrq();
                raised = now;
            }
            YieldProcessor();
        }
    }

    /* Asked again every 2 ms: a raise that found the ISR masked stays
     * latched for the DPC, which may have finished its pass just before. */
    for (waited = spin ? timeout_ms : 0; waited < timeout_ms; waited += 2) {
        if (pgraph_trap_over())
            return 1;
        /* This is the walker's thread, which answers D3D's kickoffs
         * between commands; a title kicking off meanwhile waits on it. */
        nv2a_ack_busy_bits(0);
        xbox_Nv2aRaiseGpuIrq();
        if (WaitForSingleObject(g_pgraph_acked, 2) == WAIT_OBJECT_0)
            return 1;
    }
    EnterCriticalSection(&g_pgraph_cs);
    VirtualProtect(g_pgraph_page, 0x1000, PAGE_READWRITE, &old);
    PG_REG(PGRAPH_INTR_OFF) = 0;
    VirtualProtect(g_pgraph_page, 0x1000, PAGE_READONLY, &old);
    LeaveCriticalSection(&g_pgraph_cs);
    pgraph_intr_settled(0);
    if (InterlockedIncrement(&giveups) <= 3) {
        fprintf(stderr, "  [GPU] trap not serviced in %u ms; cleared\n",
                timeout_ms);
        fflush(stderr);
    }
    return 0;
}
#else
int xbox_Nv2aPgraphTrapOn(void) { g_pgraph_trap_on = 0; return 0; }
int xbox_Nv2aPgraphRaise(uint32_t trapped_addr, uint32_t data)
{
    (void)trapped_addr; (void)data;
    return 0;
}
int xbox_Nv2aPgraphWaitAck(uint32_t timeout_ms) { (void)timeout_ms; return 1; }
#endif

static DWORD WINAPI nv2a_ack_thread(LPVOID param)
{
    extern int nv2a_d3d_writeback_busy(void);
    volatile uint32_t *regs = (volatile uint32_t *)param;
    LARGE_INTEGER trace_frequency = { 0 };
    const char *trace_env = getenv("RECOMP_HITCH_TRACE");
    /* RECOMP_GPU_POLL_MS=1 trades latency for an idle core: many copies on one machine. */
    const char *poll_env = getenv("RECOMP_GPU_POLL_MS");
    const DWORD poll_ms = poll_env ? (DWORD)atoi(poll_env) : 0;
    if (trace_env && *trace_env && *trace_env != '0')
        if (!QueryPerformanceFrequency(&trace_frequency) || trace_frequency.QuadPart <= 0)
            trace_frequency.QuadPart = 0;
    while (!InterlockedCompareExchange(&g_nv2a_ack_stop, 0, 0)) {
        int64_t trace_begin = nv2a_ack_hitch_checkpoint(trace_frequency.QuadPart,
                                                       0, NULL, 0);
        /* A flip held for its vblank (nv2a_flip_hold.h, RECOMP_FLIP_PACING):
         * this pass walks nothing, leaves DMA_GET where it is and
         * acknowledges no PFB flush, which is how the title feels the
         * console's FLIP_STALL. The release depends only on the vblank count
         * and the clock. */
        extern int nv2a_pb_exec_flip_poll(void);
        int flip_held = nv2a_pb_exec_flip_poll();
        nv2a_ack_busy_bits(flip_held);
        for (size_t i = 0; i < sizeof(NV2A_IDLE) / sizeof(NV2A_IDLE[0]); i++) {
            volatile uint32_t *r =
                (volatile uint32_t *)((char *)regs + NV2A_IDLE[i].offset);
            if ((*r & NV2A_IDLE[i].idle_mask) != NV2A_IDLE[i].idle_mask) {
                *r |= NV2A_IDLE[i].idle_mask;
            }
        }
        /* DMA_GET used to be set to DMA_PUT here, at the top of the tick,
         * before the scan below had executed anything.
         *
         * GET is what tells the title how far the GPU has consumed, and D3D
         * waits on it before reusing the ring. Reporting "all consumed"
         * while the commands were still unread gave the title permission to
         * overwrite them, and it took it: the executor then read whatever
         * part of the segment had survived, so each pass drew a different
         * subset of the frame. It looks like unstable geometry and is a
         * lost-command race.
         *
         * The advance now happens after the scan, further down, which is
         * also the only ordering that gives the title real back-pressure. */
        trace_begin = nv2a_ack_hitch_checkpoint(trace_frequency.QuadPart,
                                               trace_begin, "ack_status", 8);
        /* What was executed behind a flip becomes visible -- DMA_GET and any
         * fence release -- once the flip's surfaces are in guest memory. */
        nv2a_publish_readback_complete(regs);
        trace_begin = nv2a_ack_hitch_checkpoint(trace_frequency.QuadPart,
                                               trace_begin, "ack_readback_publish", 8);

        poke_tick();
        framebuffer_probe_tick();
        trace_begin = nv2a_ack_hitch_checkpoint(trace_frequency.QuadPart,
                                               trace_begin, "ack_tick_helpers", 8);

        /* Which framebuffer the display would be scanning out.
         *
         * PCRTC_START holds the address the CRTC reads pixels from, so
         * whatever the title last set there is the frame it believes is on
         * screen. Nothing here scans out, so this is the one place that says
         * whether the guest is producing an image at all -- and where it is.
         * Gated, because it is a bring-up question, not a runtime one. */
        /* Not gated on the trace flag: nv2a_pb_scan is what drives the
         * executor, and it already returns unless RECOMP_PB_SCAN or
         * RECOMP_PB_EXEC asked for it. Gating the call as well meant
         * RECOMP_PB_EXEC on its own did nothing at all, and the executor
         * only ran when someone happened to also be tracing. */
        {
            /* Is the title submitting GPU work at all? PUT is where the
             * title's pushbuffer writer has got to; if it never moves, nothing
             * is being drawn and the missing piece is upstream of the GPU. */
            static DWORD  last_put_ms;
            static uint32_t last_put;
            static uint32_t get_written = 0xFFFFFFFFu;  /* GET as we last left it */
            DWORD now_ms = GetTickCount();
            uint32_t put = *(volatile uint32_t *)((char *)regs + NV2A_USER_DMA_PUT);
            if (!flip_held
                    && (put != last_put || (now_ms - last_put_ms) > 2000)) {
                int consumed = 1;
                /* Survey the segment the title just submitted, once. */
                {
                    extern void nv2a_pb_resync(uint32_t);
                    extern int  nv2a_pb_dma_walk(void);
                    extern void nv2a_pb_scan(uint32_t);
                    extern int  nv2a_pb_scan_segment(uint32_t, uint32_t);
                    extern void nv2a_pb_scan_report(void);
                    static DWORD last_report;

                    /* DMA_PUT holds a PHYSICAL address -- Xbox D3D writes
                     * `VA & 0x0FFFFFFF` and reads the GPU's position back as
                     * `GET | 0x80000000`. nv2a_pb_scan reads guest VAs, so
                     * handing it the raw register value pointed it at low
                     * memory: for the Xbox Dashboard, whose pushbuffer is at
                     * 0x80001000, PUT reads 0x1000 and the survey walked the
                     * fake TIB. It reported a plausible-looking inventory of
                     * nothing, which is worse than reporting none -- the
                     * conclusion drawn was "the title submits no methods"
                     * while it was submitting them the whole time.
                     *
                     * The contiguous window IS the physical-address view, so
                     * OR-ing its base is the documented round trip, not a
                     * guess. */
                    /* The pushbuffer is a ring, so PUT coming back below
                     * where it was is a wrap, not a rewind. Scanning only
                     * forward segments dropped everything written across
                     * the seam -- one whole submission each time round.
                     *
                     * The ring's bounds are not published anywhere this
                     * code can read, so they are learned: the lowest and
                     * highest PUT seen bracket it. That is approximate on
                     * the first lap and exact afterwards, and scanning a
                     * little short of the true end costs the same commands
                     * that were being lost anyway. */
                if (nv2a_pb_dma_walk()) {
                    /* RECOMP_PB_WALK=dma: GET is ours to advance; if it is
                     * not what we last wrote, the title reset the ring. The
                     * first time, it is where D3D started the ring: walking
                     * from there rather than from the first PUT keeps the
                     * one-time device state sent before it. */
                    uint32_t get_now = *(volatile uint32_t *)
                                       ((char *)regs + NV2A_USER_DMA_GET);
                    if (get_written == 0xFFFFFFFFu || get_now != get_written)
                        nv2a_pb_resync(get_now);
                    if (put != last_put)
                        nv2a_pb_scan(put);
                } else
                /* The segment walk, the default. Follow the actual ring jump
                 * through to PUT: observed PUT extrema are submission points,
                 * not ring boundaries. */
                if (last_put && put != last_put) {
                    LARGE_INTEGER t0, t1;
                    QueryPerformanceCounter(&t0);
                    consumed = nv2a_pb_scan_segment(XBOX_CONTIG_BASE | (last_put & 0x0FFFFFFFu),
                                 XBOX_CONTIG_BASE | (put & 0x0FFFFFFFu));
                    QueryPerformanceCounter(&t1);
                    if (nv2a_d3d_prof_enabled())
                        nv2a_d3d_prof_add(7, t1.QuadPart - t0.QuadPart, 0);
                    if (put < last_put && getenv("RECOMP_PB_WRAP_TRACE"))
                        fprintf(stderr, " [NV2A] pushbuffer wrapped (0x%08X -> 0x%08X)\n",
                                last_put, put);
                }
                    /* Periodic, because what the title submits at init is not
                     * what it submits once it is drawing a menu, and the
                     * question the survey answers is about the latter. */
                    /* RECOMP_PB_REPORT_MS shortens it: the report is also
                     * when RECOMP_FB_DUMP writes a frame, and stepping a
                     * scripted pad through a menu needs a picture per
                     * press rather than one every ten seconds. */
                    static long report_ms = -1;
                    if (report_ms < 0) {
                        const char *e = getenv("RECOMP_PB_REPORT_MS");
                        report_ms = e ? atol(e) : 10000;
                        if (report_ms < 100) report_ms = 100;
                    }
                    if (s_nv2a_report && now_ms - last_report > (uint64_t)report_ms) {
                        last_report = now_ms;
                        nv2a_pb_scan_report();
                    }
                }
                /* Consumed, now that it has actually been executed -- and,
                 * behind a flip, read back (see above). */
                /* A bounded parser pass can yield before PUT. Keep both the
                 * submission origin and its fence snapshot until its saved
                 * cursor reaches PUT; unread commands must not be recycled. */
                s_scan_incomplete = !consumed;
                if (!consumed) {
                    /* Retry next tick, allowing clocks/presentation to run. */
                } else if (nv2a_d3d_writeback_busy()) {
                    s_get_held = 1;
                    s_get_held_value = put;
                    s_get_held_notify = s_notify_executed;
                } else {
                    s_get_held = 0;        /* a held, older GET must not follow */
                    nv2a_publish_consumed(regs, put, s_notify_executed);
                    get_written = put;
                }
                if (consumed) { last_put = put; last_put_ms = now_ms; }
                /* GET as well as PUT. A title that stops submitting has either
                 * finished or is spinning on the GPU catching up, and only GET
                 * tells those apart -- D3D waits for GET to reach PUT before it
                 * reuses the buffer, so GET stuck behind PUT is the shape of a
                 * pushbuffer-full hang. Also show the same pair as the Xbox
                 * Dashboard reads them: its D3D holds a register-block pointer
                 * in its device struct rather than assuming 0xFD800000, and
                 * mirroring the wrong block leaves it spinning on a GET that
                 * never moves. */
                if (s_nv2a_trace_kicks) {
                    uint32_t g = *(volatile uint32_t *)
                                 ((char *)regs + NV2A_USER_DMA_GET);
                    fprintf(stderr, "  [NV2A] DMA_PUT = 0x%08X  DMA_GET = "
                            "0x%08X%s\n", put, g,
                            g == put ? "" : "  (GPU behind)");
                    fflush(stderr);
                }
            }
        }
        if (s_nv2a_trace) {
            static uint32_t last_start = 0xFFFFFFFFu;
            uint32_t start = *(volatile uint32_t *)((char *)regs + 0x600800);
            if (start != last_start) {
                last_start = start;
                fprintf(stderr, "  [NV2A] PCRTC_START = 0x%08X\n", start);
                fflush(stderr);
            }
        }

        if (g_mcpx_regs && !g_apu_mmio_trapped) {
            for (size_t i = 0; i < sizeof(MCPX_COUNTERS) / sizeof(MCPX_COUNTERS[0]); i++) {
                volatile uint32_t *c =
                    (volatile uint32_t *)((char *)g_mcpx_regs + MCPX_COUNTERS[i]);
                *c += 1;
            }
        }

        /* Advance KeTickCount. It was written once at init and left frozen,
         * which silently breaks every timeout that polls it: Halo's DHCP setup
         * waits on a tick deadline that never arrives and spins forever bringing
         * up XNet. A live clock is also just the truth -- KeTickCount ticks on
         * hardware whether or not anyone is asleep. GetTickCount() shares the
         * millisecond unit, so the rate matches. */
        *(volatile uint32_t *)((uintptr_t)(XBOX_KERNEL_DATA_BASE + KDATA_TICK_COUNT)
                               + g_memory_offset) = GetTickCount();
        trace_begin = nv2a_ack_hitch_checkpoint(trace_frequency.QuadPart,
                                               trace_begin, "ack_submission", 33);

        {
            /* Loading screens and movies are shown without flips. */
            extern void nv2a_d3d_tick(void);
            nv2a_d3d_tick();
        }
        trace_begin = nv2a_ack_hitch_checkpoint(trace_frequency.QuadPart,
                                               trace_begin, "ack_renderer_tick", 8);
        Sleep(poll_ms);  /* 0: yield; the waiter is spinning on another core */
        nv2a_ack_hitch_checkpoint(trace_frequency.QuadPart,
                                  trace_begin, "ack_yield", 8);
    }
    return 0;
}

static void xbox_Nv2aAckStart(void)
{

    poke_init();
    g_nv2a_dma_sync = 0;
    xbox_nv2a_wake_init(&g_nv2a_wake);
    g_nv2a_ack_stop = 0;
    g_nv2a_ack_thread = CreateThread(NULL, 0, nv2a_ack_thread,
                                     g_nv2a_memory, 0, NULL);
    if (g_nv2a_ack_thread) {
        fprintf(stderr, "  NV2A busy-bit ack: %zu register(s) acknowledged\n",
                sizeof(NV2A_ACK) / sizeof(NV2A_ACK[0]));
    }
}

/* Runtime-owned kernel probe page; may share the contiguous mapping. */
static void *g_kernel_memory = NULL;

void *xbox_GetKernelMemoryBase(void)
{
    return g_kernel_memory;
}

/* Global offset accessible by recompiled code (via recomp_types.h) */
ptrdiff_t g_xbox_mem_offset = 0;

/* Image and executable section bounds come from the loaded XBE. Indirect
 * dispatch uses these bounds rather than an assumed code-size ceiling.
 * Zero bounds allow dispatch before image initialization. */
uint32_t g_xbox_image_lo = 0;
uint32_t g_xbox_image_hi = 0;
uint32_t g_xbox_code_lo = 0;
uint32_t g_xbox_code_hi = 0;

/* Global registers for recompiled code (via recomp_types.h) */
/* Each guest thread's TIB. The first thread uses the one the loader built;
 * a spawned thread gets its own from xbox_AllocThreadTib(). */
RECOMP_TLS uint32_t g_fs_base = XBOX_TIB_MAIN;

/* The shape of the TLS block the loader built, so a new thread can be
 * given one just like it: where the initialised image data starts, how
 * big the block is, and how big the per-thread structure slot 0 points
 * at is. Zero total means the image had no TLS directory. */
static uint32_t g_tls_template_va, g_tls_total, g_tls_thread_size = 64;

RECOMP_TLS uint32_t g_eax = 0, g_ecx = 0, g_edx = 0, g_esp = 0;
RECOMP_TLS uint32_t g_ebx = 0, g_esi = 0, g_edi = 0;

#ifdef RECOMP_ABI_CHECK
/* Report a lifted function that returned without restoring ebx/esi/edi.
 *
 * Those are callee-saved on x86, and the recompiler keeps them in globals, so
 * a function whose epilogue was never lifted corrupts its caller rather than
 * itself -- an error with no crash and no message, just less work silently
 * done. Ranked by hit count so the routine breaking a hot loop stands out from
 * the one-offs; -DRECOMP_ABI_CHECK only, since it costs three compares on
 * every indirect call.
 */
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;

void recomp_abi_violation_log(uint32_t va, uint32_t ebx0, uint32_t esi0,
                              uint32_t edi0, uint32_t esp0)
{
    enum { SLOTS = 32 };
    static uint32_t seen[SLOTS];
    static uint64_t hits[SLOTS];
    static int count;
    int i;

    for (i = 0; i < count; i++)
        if (seen[i] == va)
            break;
    if (i == count) {
        if (count == SLOTS)
            return;
        seen[count] = va;
        hits[count] = 0;
        count++;
        fprintf(stderr, "[ABI] sub_%08X:%s%s%s%s\n"
                        "      ebx %08X->%08X esi %08X->%08X"
                        " edi %08X->%08X esp %08X->%08X\n",
                va,
                g_ebx != ebx0 ? " ebx" : "",
                g_esi != esi0 ? " esi" : "",
                g_edi != edi0 ? " edi" : "",
                g_esp < esp0 + 4 ? " esp(epilogue never ran)" : "",
                ebx0, g_ebx, esi0, g_esi, edi0, g_edi, esp0, g_esp);
        /* esp coming back too HIGH means some callee popped arguments that
         * were never pushed -- a convention mismatch the one-sided invariant
         * above cannot see. The most recent indirect targets are the usual
         * suspects, so name them. */
        {
            int t;
            fprintf(stderr, "      esp delta %+d, recent icall targets:",
                    (int)(g_esp - esp0));
            for (t = 4; t >= 1; t--)
                fprintf(stderr, " %08X",
                        g_icall_trace[(g_icall_trace_idx - t) & 15]);
            fputc('\n', stderr);
        }
        fflush(stderr);
    }
    hits[i]++;
}
#endif

/* SEH frame pointer bridge (see recomp_types.h for explanation) */
RECOMP_TLS uint32_t g_seh_ebp = 0;
/* Nonzero asks the next entry into a function with resume entries to jump to
 * that address (see Lifter.resume_entries). The function clears it on entry. */
RECOMP_TLS uint32_t g_recomp_resume = 0;
RECOMP_TLS double g_fp_stack[8];
RECOMP_TLS int g_fp_top = 0;

/* Set once at startup. The generated code reads it at the ret of every
 * --force-return function, so it has to be cheap and it has to default to
 * off: a build carrying forced functions behaves normally until the
 * variable is set. */
int g_force_return = 0;
/* x87 control and status. The reset default masks every exception and
 * rounds to nearest, which is what the CRT expects before _control87. */
RECOMP_TLS uint16_t g_fp_control_word = 0x037Fu;
RECOMP_TLS uint32_t g_mxcsr = 0x1F80u;
RECOMP_TLS int g_fp_cmp = 0;
RECOMP_TLS uint16_t g_fp_cc = 0x4000;

/* Defined below, with the other guest registers. */
extern RECOMP_TLS uint32_t g_ebp;
extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_ebx, g_esi, g_edi;

/* ---- non-local jumps ---------------------------------------------------
 *
 * The native half of the guest's setjmp/longjmp. See recomp_types.h for why a
 * guest-only longjmp is not enough; in short, the recompiled frames are C
 * frames and something has to unwind them.
 *
 * Keyed by guest buffer address, per thread. Buffers nest, so jumping to an
 * outer one discards every inner entry -- those frames are gone.
 */
#define RECOMP_JMPBUF_SLOTS 32

typedef struct {
    uint32_t buf_va;
    jmp_buf  native;
} recomp_jmp_slot;

static RECOMP_TLS recomp_jmp_slot s_jmp[RECOMP_JMPBUF_SLOTS];
static RECOMP_TLS int             s_jmp_used;

jmp_buf *recomp_setjmp_slot(uint32_t buf_va)
{
    int i;

    for (i = 0; i < s_jmp_used; i++)
        if (s_jmp[i].buf_va == buf_va)
            return &s_jmp[i].native;      /* the same buffer, re-armed */
    if (s_jmp_used >= RECOMP_JMPBUF_SLOTS)
        s_jmp_used = RECOMP_JMPBUF_SLOTS - 1;   /* keep the deepest */
    s_jmp[s_jmp_used].buf_va = buf_va;
    return &s_jmp[s_jmp_used++].native;
}

int recomp_guest_longjmp(uint32_t buf_va, uint32_t value)
{
    const uint8_t *mem = (const uint8_t *)g_memory_offset;
    int i;

    for (i = s_jmp_used - 1; i >= 0; i--) {
        if (s_jmp[i].buf_va != buf_va)
            continue;

        /* The callee-saved registers and the stack, exactly as the CRT's
         * longjmp restores them: esp is the setjmp-time esp plus the return
         * address that setjmp's own ret would have popped. */
        g_ebx = *(const uint32_t *)(mem + buf_va + 0x04);
        g_edi = *(const uint32_t *)(mem + buf_va + 0x08);
        g_esi = *(const uint32_t *)(mem + buf_va + 0x0C);
        g_esp = *(const uint32_t *)(mem + buf_va + 0x10) + 4;

        /* ebp is a C local in every translated function, and a local modified
         * after setjmp is indeterminate once longjmp lands. Hand the resumed
         * frame its saved value back through the globals it already reads. */
        g_seh_ebp = *(const uint32_t *)(mem + buf_va + 0x00);
        g_ebp     = g_seh_ebp;

        s_jmp_used = i + 1;   /* the inner buffers died with their frames */
        longjmp(s_jmp[i].native, value ? (int)value : 1);
    }
    return 0;
}

/* Watchdog: dump the guest call stack if the title stops making progress.
 *
 * A hang gives nothing to work from -- no crash, no last log line, no native
 * stack that means anything, because the guest frames live in guest memory and
 * the native one only shows whichever translated function is spinning. Sampling
 * the guest stack from a second thread is the one view that says where the
 * title actually is. Same GS format the crash handler uses, so tools/
 * stackwalk.py reads either.
 *
 * Off unless RECOMP_WATCHDOG_SECS is set, so it costs a getenv in normal runs.
 */
/* Defined below, after the watchdog. */
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;
extern volatile uint64_t g_icall_count;

static uint32_t *s_watchdog_esp;
/* The other guest registers are thread-local too, so the watchdog has to be
 * handed the guest thread's copies rather than reading its own -- which are
 * always zero, and read as "every register is null" at exactly the moment the
 * registers are the thing being asked about. */
static uint32_t *s_watchdog_regs[6];
static unsigned  s_watchdog_secs;

/* Can RECOMP_PEEK dereference this guest address?
 *
 * It used to accept only the first 64 MB, which reads as "RAM" but is not the
 * question -- every window this file maps is mapped at va + g_memory_offset,
 * so the register apertures are just as dereferenceable as RAM is. Rejecting
 * them silently printed nothing for an address that was perfectly readable,
 * and a hang spinning on a GPU register is exactly the case where the value
 * that matters lives at 0xFD......  Peeking one is how the busy-wait in
 * DDS9's pushbuffer reserve was pinned to a DMA pointer rather than a flag.
 *
 * Every window is checked against its own pointer, because they are mapped
 * independently and any of them can be absent for this run. The 4 is the
 * width of the read below: an address one or two bytes short of the end is
 * inside the window and still faults. */
static int peek_readable(uint32_t va)
{
    struct { const void *mapped; uint32_t base; uint64_t size; } win[] = {
        { g_memory_base,   XBOX_BASE_ADDRESS, (uint64_t)g_memory_size },
        { g_contig_memory, XBOX_CONTIG_BASE,  XBOX_CONTIG_SIZE },
        { g_nv2a_memory,   XBOX_NV2A_BASE,    XBOX_NV2A_SIZE },
        { g_mcpx_memory,   XBOX_MCPX_BASE,    XBOX_MCPX_SIZE },
        { g_flash_memory,  XBOX_FLASH_BASE,   XBOX_FLASH_SIZE },
    };
    size_t i;

    for (i = 0; i < sizeof(win) / sizeof(win[0]); i++) {
        if (!win[i].mapped || !win[i].size)
            continue;
        if (va >= win[i].base
                && (uint64_t)va + 4 <= (uint64_t)win[i].base + win[i].size)
            return 1;
    }
    return 0;
}

/* ---- RECOMP_WATCH: name the guest code that changes a guest dword -------
 *
 * A peek says a value changed between two samples. It does not say who
 * changed it, and for a value produced deep inside a middleware layer that
 * is the only question that matters -- reading the lifted C outwards from
 * the write is guesswork, and reading it inwards from the caller is worse.
 *
 * Same mechanism as the AC'97 trap above: make the page read-only, catch the
 * write, single-step it, then report. What it adds is the guest call chain,
 * scanned off the guest stack the way the watchdog does, which turns "the
 * mask became 4" into a list of addresses to go and read.
 *
 * Off unless RECOMP_WATCH is set. Costs a page fault per write to that page,
 * so it is a bring-up tool and says so.
 */
static uint32_t g_watch_va;
static void    *g_watch_page;
static uint32_t g_watch_last;
static void    *g_watch_veh;
static RECOMP_TLS int s_watch_stepping;

/* A plausible guest code address: inside the image's executable sections,
 * as recorded from the section headers at load. */
static int watch_is_code(uint32_t va)
{
    return va >= g_xbox_code_lo && va < g_xbox_code_hi;
}

static void watch_report(void)
{
    const uint8_t *mem = (const uint8_t *)g_memory_offset;
    uint32_t now = *(const uint32_t *)(mem + g_watch_va);
    uint32_t esp = g_esp, i, shown = 0;

    if (now == g_watch_last)
        return;
    fprintf(stderr, "[WATCH] [%08X] %08X -> %08X  (esp=%08X)\n",
            g_watch_va, g_watch_last, now, esp);
    g_watch_last = now;

    /* Return addresses the recompiled code pushed, innermost first. Values
     * that merely look like code get printed too -- the chain is a lead, not
     * a proof, and saying so is cheaper than a stack walk that cannot be
     * done without frame information the lift does not keep. */
    for (i = 0; esp && i < 256u && shown < 12u; i++) {
        uint32_t slot = esp + i * 4u;
        uint32_t v;
        if (!peek_readable(slot))
            break;
        v = *(const uint32_t *)(mem + slot);
        if (watch_is_code(v)) {
            fprintf(stderr, "         [esp+%-4u] %08X\n", i * 4u, v);
            shown++;
        }
    }

    /* RECOMP_WATCH_RAW also prints the frame unfiltered. The filtered chain
     * answers "who wrote this"; the raw frame answers "to what object", which
     * is the next question every time -- saved registers and pointer
     * arguments live there and look nothing like code. */
    if (getenv("RECOMP_WATCH_RAW")) {
        for (i = 0; esp && i < 24u; i++) {
            uint32_t slot = esp + i * 4u;
            if (!peek_readable(slot))
                break;
            fprintf(stderr, "         raw[esp+%-4u] %08X\n", i * 4u,
                    *(const uint32_t *)(mem + slot));
        }
    }
    fflush(stderr);
}

static LONG CALLBACK watch_veh(PEXCEPTION_POINTERS ep)
{
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    DWORD old;

    if (!g_watch_page)
        return EXCEPTION_CONTINUE_SEARCH;

    if (code == EXCEPTION_SINGLE_STEP && s_watch_stepping) {
        s_watch_stepping = 0;
        watch_report();
        VirtualProtect(g_watch_page, 4096, PAGE_READONLY, &old);
        ep->ContextRecord->EFlags &= ~0x100u;
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    if (code == EXCEPTION_ACCESS_VIOLATION
            && ep->ExceptionRecord->ExceptionInformation[0] == 1) {
        uintptr_t fault = ep->ExceptionRecord->ExceptionInformation[1];

        if (fault >= (uintptr_t)g_watch_page
                && fault < (uintptr_t)g_watch_page + 4096) {
            if (!VirtualProtect(g_watch_page, 4096, PAGE_READWRITE, &old))
                return EXCEPTION_CONTINUE_SEARCH;
            s_watch_stepping = 1;
            ep->ContextRecord->EFlags |= 0x100u;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

/* The target, which may be reached through pointers that do not exist yet.
 *
 * "[[0x006DF414]]+0x14" is two dereferences and an offset: the interesting
 * field of a heap object whose address changes run to run, but which is
 * always reachable from a static one. Without this the only way to watch such
 * a field is to learn its address from one run and hope the allocator repeats
 * it, which it does not. */
static unsigned g_watch_derefs;
static uint32_t g_watch_root;
static uint32_t g_watch_off;

static int watch_resolve(uint32_t *out)
{
    const uint8_t *mem = (const uint8_t *)g_memory_offset;
    uint32_t a = g_watch_root;
    unsigned k;

    for (k = 0; k < g_watch_derefs; k++) {
        if (!peek_readable(a))
            return 0;
        a = *(const uint32_t *)(mem + a);
        if (!a)
            return 0;
    }
    a += g_watch_off;
    if (!peek_readable(a))
        return 0;
    *out = a;
    return 1;
}

static int watch_arm(uint32_t va);

/* Poll until the chain resolves, then arm. Twenty milliseconds, because the
 * object appears once during bring-up and never again -- this thread exists
 * for a few seconds and then does nothing for the rest of the run. */
static DWORD WINAPI watch_resolver(LPVOID unused)
{
    unsigned tries;

    (void)unused;
    for (tries = 0; tries < 15000u && !g_watch_page; tries++) {
        uint32_t va;
        if (watch_resolve(&va) && watch_arm(va))
            return 0;
        Sleep(20);
    }
    if (!g_watch_page)
        fprintf(stderr, "  WATCH: %u-deep chain from 0x%08X never resolved\n",
                g_watch_derefs, g_watch_root);
    return 0;
}

void xbox_WatchInit(void)
{
    const char *spec = getenv("RECOMP_WATCH");
    const char *q;
    char *endp;

    if (!spec || !*spec || g_memory_base == NULL || g_watch_page)
        return;

    for (q = spec; *q == '['; q++)
        g_watch_derefs++;
    g_watch_root = (uint32_t)strtoul(q, &endp, 0);
    while (*endp == ']')
        endp++;
    if (*endp == '+')
        g_watch_off = (uint32_t)strtoul(endp + 1, NULL, 0);

    if (g_watch_derefs) {
        fprintf(stderr, "  WATCH: resolving %u-deep chain from 0x%08X "
                        "+0x%X\n", g_watch_derefs, g_watch_root, g_watch_off);
        CloseHandle(CreateThread(NULL, 0, watch_resolver, NULL, 0, NULL));
        return;
    }
    watch_arm(g_watch_root + g_watch_off);
}

static int watch_arm(uint32_t va)
{
    DWORD old;

    g_watch_va = va;
    if (!peek_readable(g_watch_va)) {
        fprintf(stderr, "  WATCH: 0x%08X is not in a mapped window; "
                        "not armed\n", g_watch_va);
        return 0;
    }
    g_watch_last = *(const uint32_t *)((const uint8_t *)g_memory_offset
                                       + g_watch_va);
    /* The page holding the guest dword, in host terms. */
    g_watch_page = (void *)(((uintptr_t)((const uint8_t *)g_memory_offset
                                         + g_watch_va)) & ~(uintptr_t)4095);
    g_watch_veh = AddVectoredExceptionHandler(1, watch_veh);
    if (!g_watch_veh
            || !VirtualProtect(g_watch_page, 4096, PAGE_READONLY, &old)) {
        if (g_watch_veh) {
            RemoveVectoredExceptionHandler(g_watch_veh);
            g_watch_veh = NULL;
        }
        g_watch_page = NULL;
        fprintf(stderr, "  WATCH: cannot trap 0x%08X; not armed\n",
                g_watch_va);
        return 0;
    }
    fprintf(stderr, "  WATCH: writes to the page of 0x%08X are trapped "
                    "(current %08X)\n", g_watch_va, g_watch_last);
    fflush(stderr);
    return 1;
}

/* Print the RECOMP_PEEK globals. Shared, because the two moments worth
 * sampling are a hang and an early exit, and only the first had it: a title
 * whose main() returns during init never reaches the watchdog, so the one
 * question that mattered -- which of its init calls failed -- was the one the
 * tooling could not answer. Silent unless RECOMP_PEEK is set. */
void xbox_PeekSample(const char *label)
{
    const uint8_t *mem = (const uint8_t *)g_memory_offset;
    const char *spec = getenv("RECOMP_PEEK");
    char buf[256], *q, *end;

    if (!spec || !*spec || g_memory_base == NULL)
        return;
    strncpy(buf, spec, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    fprintf(stderr, "  %s:", label ? label : "peek");
    for (q = buf; *q; ) {
        /* "[[0x006DF414]]+0x14" follows two pointers and adds an offset.
         * The fields worth watching during bring-up are usually inside heap
         * objects whose addresses change run to run but which are always
         * reachable from a static one, and a peek that cannot follow a
         * pointer cannot see them at all. */
        unsigned derefs = 0, k;
        unsigned long va;
        uint32_t a;
        int ok = 1;

        while (*q == '[') { derefs++; q++; }
        va = strtoul(q, &end, 0);
        if (end == q)
            break;
        while (*end == ']')
            end++;
        a = (uint32_t)va;
        for (k = 0; k < derefs && ok; k++) {
            if (!peek_readable(a) || !(a = *(const uint32_t *)(mem + a)))
                ok = 0;
        }
        if (*end == '+')
            a += (uint32_t)strtoul(end + 1, &end, 0);
        if (ok && peek_readable(a))
            fprintf(stderr, " [%08X]=%08X", a, *(const uint32_t *)(mem + a));
        else
            fprintf(stderr, " [%08X]=??", a);
        q = (*end == ',') ? end + 1 : end;
    }
    fprintf(stderr, "\n");
    fflush(stderr);
}

static DWORD WINAPI xbox_watchdog_thread(LPVOID unused)
{
    const uint8_t *mem;
    uint32_t esp, i;

    (void)unused;
    Sleep(s_watchdog_secs * 1000u);

    mem = (const uint8_t *)g_memory_offset;
    esp = s_watchdog_esp ? *s_watchdog_esp : 0;
    fprintf(stderr, "[WATCHDOG] no exit after %us; guest esp=0x%08X\n"
            "  regs: eax=%08X ecx=%08X edx=%08X ebx=%08X esi=%08X edi=%08X\n",
            s_watchdog_secs, esp,
            s_watchdog_regs[0] ? *s_watchdog_regs[0] : 0,
            s_watchdog_regs[1] ? *s_watchdog_regs[1] : 0,
            s_watchdog_regs[2] ? *s_watchdog_regs[2] : 0,
            s_watchdog_regs[3] ? *s_watchdog_regs[3] : 0,
            s_watchdog_regs[4] ? *s_watchdog_regs[4] : 0,
            s_watchdog_regs[5] ? *s_watchdog_regs[5] : 0);
    /* The recent indirect-call targets name whatever is spinning: a stuck loop
     * inside a function reached through a pointer leaves no clue on the stack
     * beyond the return address of the call that entered it. */
    {
        uint32_t k;
        /* The running indirect-call total separates a hang from mere
         * slowness. Kernel calls cannot: a pure CPU loop makes none, so
         * "same count at 20s and 60s" proves nothing about it. */
        fprintf(stderr, "  icalls so far: %llu\n",
                (unsigned long long)g_icall_count);
        fprintf(stderr, "  recent ICALL targets:");
        for (k = 0; k < 16; k++)
            fprintf(stderr, " %08X",
                    g_icall_trace[(g_icall_trace_idx + k) & 15]);
        fprintf(stderr, "\n");
    }
    /* Guest globals worth seeing at the moment of the hang.
     *
     * RECOMP_PEEK is otherwise only sampled by the pushbuffer reporter, which
     * a title that hangs before rendering never reaches -- and a spin that
     * makes no kernel calls is invisible to RECOMP_KERNEL_WATCH too. A pure
     * CPU loop polling a global is exactly the case neither of those covers.
     */
    xbox_PeekSample("peek");
    /* The pushbuffer pointers, unconditionally.
     *
     * "Extend the table as more handshakes turn up -- run the title and the
     * watchdog sample will name the register" is only true if the sample
     * actually shows them. It did not: a title spinning on a DMA pointer made
     * no kernel calls and no indirect calls, so every other line the watchdog
     * prints was identical between two samples taken 40 seconds apart, and the
     * register that was stuck did not appear at all.
     *
     * Both sides of the channel, because which one the title consults is a
     * property of its D3D and not of the hardware: Halo waits on the USER
     * pair, DDS9 reads USER first and falls back to PFIFO's DMA_SUBROUTINE.
     * Printing only the pair that some other title used is how this stayed
     * invisible. */
    if (g_nv2a_memory) {
        const char *r = (const char *)g_nv2a_memory;
#define WD_NV2A(off) (*(const volatile uint32_t *)(r + (off)))
        fprintf(stderr, "  NV2A USER  PUT=%08X GET=%08X\n"
                        "  NV2A PFIFO PUT=%08X GET=%08X REF=%08X SUBR=%08X\n",
                WD_NV2A(NV2A_USER_DMA_PUT), WD_NV2A(NV2A_USER_DMA_GET),
                WD_NV2A(NV2A_PFIFO_DMA_PUT), WD_NV2A(NV2A_PFIFO_DMA_GET),
                WD_NV2A(NV2A_PFIFO_REF), WD_NV2A(NV2A_PFIFO_DMA_SUBROUTINE));
#undef WD_NV2A
    }

    for (i = 0; i < 400 && esp; i++) {
        uint32_t a = esp + i * 4;
        /* XAPI workers allocate their stacks from guest virtual memory;
         * they need not occupy the host entry thread's fixed stack range. */
        if (!peek_readable(a)) break;
        fprintf(stderr, "    GS %08X %08X\n", a,
                *(const uint32_t *)(mem + a));
    }
    fflush(stderr);
    /* Counts only, without the report's lock: the thread being reported
     * on may be wedged anywhere, inside that lock included. */
    {
        uint32_t hi, lo;
        xbox_missing_counts(&hi, &lo, NULL);
        if (hi + lo)
            fprintf(stderr, "  [FILE] missing at watchdog: %u high, %u low\n",
                    (unsigned)hi, (unsigned)lo);
        fflush(stderr);
    }
    /* _exit skips atexit: finalise a RECOMP_AUDIO_WAV dump here, or up to
     * its last second is past the header. Bounded, in case the frame
     * thread is wedged inside a write. */
    apu_wav_close_nowait(500);
    _exit(3);
    return 0;
}

void xbox_WatchdogStart(void)
{
    const char *secs = getenv("RECOMP_WATCHDOG_SECS");
    HANDLE h;

    if (!secs || !*secs)
        return;
    s_watchdog_secs = (unsigned)atoi(secs);
    if (!s_watchdog_secs)
        return;

    /* Taken on the guest thread: g_esp is thread-local, so the watchdog has to
     * be handed the address of the one that matters rather than reading its
     * own, which is always zero. */
    s_watchdog_esp = &g_esp;
    s_watchdog_regs[0] = &g_eax; s_watchdog_regs[1] = &g_ecx;
    s_watchdog_regs[2] = &g_edx; s_watchdog_regs[3] = &g_ebx;
    s_watchdog_regs[4] = &g_esi; s_watchdog_regs[5] = &g_edi;
    h = CreateThread(NULL, 0, xbox_watchdog_thread, NULL, 0, NULL);
    if (h)
        CloseHandle(h);
}

/* SSE. 128 bits of architectural state, per-thread like the rest. */
RECOMP_TLS RecompMmx g_mm0, g_mm1, g_mm2, g_mm3;
RECOMP_TLS RecompMmx g_mm4, g_mm5, g_mm6, g_mm7;
RECOMP_TLS RecompXmm g_xmm0, g_xmm1, g_xmm2, g_xmm3;
RECOMP_TLS RecompXmm g_xmm4, g_xmm5, g_xmm6, g_xmm7;
/* Last frame established by `mov ebp, esp`. Read by frameless functions
 * that address their caller's frame through ebp. */
RECOMP_TLS uint32_t g_ebp = 0;

/* EFLAGS.DF. Zero means the string instructions walk forwards, which is the
 * ABI's resting state and what almost every one of them does -- so this is
 * almost always 0 and costs a predictable branch. The exceptions are the ones
 * that matter: MSVC's strrchr/wcsrchr scan backwards from the terminator with
 * `std; repne scasb`, and memmove goes backwards when its regions overlap the
 * wrong way. Thread-local, because `std` and the `cld` that undoes it can land
 * in different lifted bodies of the same guest routine. */
RECOMP_TLS int g_df = 0;
/* EFLAGS: the image pushfd and popfd use (see recomp_types.h). Bit 1 is
 * always set and IF is on, as in any guest thread the kernel schedules. */
RECOMP_TLS uint32_t g_eflags = 0x00000202u;

/* ICALL trace ring buffer */
volatile uint32_t g_icall_trace[16] = {0};
volatile uint32_t g_icall_trace_idx = 0;
volatile uint64_t g_icall_count = 0;

int xbox_IoMappingQuery(const void *address, uint32_t *physical,
                        uint32_t *protect, uint32_t *remaining)
{
    uintptr_t p = (uintptr_t)address;
    int found = 0;
    AcquireSRWLockShared(&g_iomap_lock);
    for (int i = 0; i < XBOX_IOMAP_MAX; i++) {
        uintptr_t base = (uintptr_t)g_iomaps[i].view;
        if (base && p >= base && p - base < g_iomaps[i].view_bytes) {
            uint32_t offset = (uint32_t)(p - base);
            if (physical) *physical = g_iomaps[i].physical + offset;
            if (protect) *protect = g_iomaps[i].page_protect
                ? g_iomaps[i].page_protect[offset / 4096] : g_iomaps[i].protect;
            if (remaining) *remaining = g_iomaps[i].view_bytes - offset;
            found = 1;
            break;
        }
    }
    ReleaseSRWLockShared(&g_iomap_lock);
    return found;
}

int xbox_IoMappingResolve(uint32_t va, int access, uint32_t *physical)
{
    uint32_t protect = 0;
    int found = 0;
    uintptr_t address = (uintptr_t)va + g_memory_offset;
    AcquireSRWLockShared(&g_iomap_lock);
    for (int i = 0; i < XBOX_IOMAP_MAX; i++) {
        uintptr_t base = (uintptr_t)g_iomaps[i].view;
        if (base && address >= base && address - base < g_iomaps[i].view_bytes) {
            uint32_t offset = (uint32_t)(address - base);
            if (physical) *physical = g_iomaps[i].canonical + offset;
            protect = g_iomaps[i].page_protect
                ? g_iomaps[i].page_protect[offset / 4096] : g_iomaps[i].protect;
            found = 1;
            break;
        }
    }
    ReleaseSRWLockShared(&g_iomap_lock);
    if (!found) return 0;
    if ((protect & 0xff) == PAGE_NOACCESS || access == 8 ||
        (access == 1 && (protect & 0xff) != PAGE_READWRITE))
        return -1;
    return 1;
}

static int xbox_iomap_valid_protect(uint32_t protect)
{
    DWORD base = protect & 0xff;
    return !(protect & ~0x6ffu) && (protect & 0x600u) != 0x600u &&
        (base == PAGE_NOACCESS || base == PAGE_READONLY || base == PAGE_READWRITE);
}

static DWORD xbox_iomap_page_protect(uint32_t canonical, uint32_t protect)
{
    DWORD result = protect & 0xff;
    if (canonical < XBOX_NV2A_BASE) return result; /* Physical RAM. */
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION info;
    if (!VirtualQuery((void *)((uintptr_t)canonical + g_memory_offset), &info, sizeof info))
        return 0;
    if ((info.Protect & 0xff) == PAGE_NOACCESS) result = PAGE_NOACCESS;
    else if ((info.Protect & 0xff) == PAGE_READONLY && result == PAGE_READWRITE)
        result = PAGE_READONLY;
#else
    if (canonical == XBOX_NV2A_BASE + 0x8000 ||
        (g_apu_mmio_trapped && canonical >= XBOX_MCPX_BASE && canonical < XBOX_MCPX_BASE + 0x80000))
        result = PAGE_NOACCESS;
#endif
    return result;
}

int xbox_IoMappingSetProtect(void *address, uint32_t bytes, uint32_t protect)
{
    uintptr_t p = (uintptr_t)address;
    int result = 0;
    DWORD old;
    AcquireSRWLockExclusive(&g_iomap_lock);
    for (int i = 0; i < XBOX_IOMAP_MAX; i++) {
        uintptr_t base = (uintptr_t)g_iomaps[i].view;
        uint32_t first, last, count;
        if (!base || p < base || p - base >= g_iomaps[i].view_bytes) continue;
        result = -1;
        if (!bytes || (uint64_t)(p - base) + bytes > g_iomaps[i].view_bytes ||
            !xbox_iomap_valid_protect(protect)) break;
        count = g_iomaps[i].view_bytes / 4096;
        if (!g_iomaps[i].page_protect) {
            g_iomaps[i].page_protect = malloc(count * sizeof(uint16_t));
            if (!g_iomaps[i].page_protect) break;
            for (uint32_t j = 0; j < count; j++)
                g_iomaps[i].page_protect[j] = (uint16_t)g_iomaps[i].protect;
        }
        first = (uint32_t)(p - base) / 4096;
        last = (uint32_t)(((uint64_t)(p - base) + bytes + 4095) / 4096);
        result = 1;
        for (uint32_t j = first; j < last; j++) {
            DWORD host = xbox_iomap_page_protect(g_iomaps[i].canonical + j * 4096, protect);
            if (!host || !VirtualProtect((char *)g_iomaps[i].view + j * 4096, 4096, host, &old)) {
                result = -1;
                break;
            }
            g_iomaps[i].page_protect[j] = (uint16_t)protect;
        }
        break;
    }
    ReleaseSRWLockExclusive(&g_iomap_lock);
    return result;
}

void *xbox_MapPhysicalMemory(uint32_t physical, uint32_t bytes, uint32_t protect)
{
    HANDLE mapping = NULL;
    uint32_t backing_offset = 0, canonical = 0, limit = 0;
    uint32_t offset, prefix, view_bytes, ram_base;
    uint64_t end = (uint64_t)physical + bytes;
    DWORD host_protect = protect & 0xff, old;
    int slot, device = 0;
    void *view = NULL, *answer = NULL;
    /* Cache-policy flags do not alter the host section's memory semantics.
     * Reject executable/COW/guard mappings rather than inventing support. */
    if (!bytes || end > 0x100000000ULL || !xbox_iomap_valid_protect(protect))
        return NULL;
    AcquireSRWLockExclusive(&g_iomap_lock);
    if (!g_iomap_available || !g_memory_base) goto done;
    if (physical < XBOX_CONTIG_SIZE && end <= XBOX_CONTIG_SIZE && g_contig_is_view) {
        mapping = g_contig_mapping; limit = XBOX_CONTIG_SIZE;
        backing_offset = physical; canonical = XBOX_CONTIG_BASE + physical;
    } else if ((ram_base = xbox_ram_physical_base_unlocked()) && physical >= ram_base &&
               end <= (uint64_t)ram_base + g_memory_size) {
        mapping = g_mapping_handle; limit = (uint32_t)g_memory_size;
        backing_offset = physical - ram_base; canonical = backing_offset;
    } else if (physical >= XBOX_NV2A_BASE && end <= (uint64_t)XBOX_NV2A_BASE + XBOX_NV2A_SIZE) {
        mapping = g_nv2a_mapping; limit = XBOX_NV2A_SIZE;
        backing_offset = physical - XBOX_NV2A_BASE; canonical = physical; device = 1;
    } else if (physical >= XBOX_MCPX_BASE && end <= (uint64_t)XBOX_MCPX_BASE + XBOX_MCPX_SIZE) {
        mapping = g_mcpx_mapping; limit = XBOX_MCPX_SIZE;
        backing_offset = physical - XBOX_MCPX_BASE; canonical = physical; device = 1;
    } else if (physical >= XBOX_FLASH_BASE && end <= (uint64_t)XBOX_FLASH_BASE + XBOX_FLASH_SIZE) {
        mapping = g_flash_mapping; limit = XBOX_FLASH_SIZE;
        backing_offset = physical - XBOX_FLASH_BASE; canonical = physical; device = 1;
    }
    if (!mapping) goto done;
    offset = backing_offset & ~0xffffu;
    prefix = backing_offset - offset;
    view_bytes = (uint32_t)(((uint64_t)prefix + bytes + 4095) & ~4095ULL);
    if ((uint64_t)offset + view_bytes > limit) goto done;
    for (slot = 0; slot < XBOX_IOMAP_MAX && g_iomaps[slot].view; slot++) {}
    if (slot == XBOX_IOMAP_MAX) goto done;
    /* Existing fixed-address map helpers refuse occupied ranges. No reservation
     * is released here: a competing view or a host allocation stays intact. */
    for (uint64_t va = XBOX_IOMAP_START; va + view_bytes <= XBOX_IOMAP_END; va += 0x10000) {
        view = MapViewOfFileEx(mapping, FILE_MAP_ALL_ACCESS, 0, offset, view_bytes,
                              (void *)((uintptr_t)va + g_memory_offset));
        if (view) break;
    }
    if (!view) goto done;
    if (!VirtualProtect(view, view_bytes, host_protect, &old)) goto failed;
    if (device) {
        /* Preserve hardware traps as well as the caller's own protection.
         * Device handlers resolve the alias back to its canonical register. */
        for (uint32_t p = 0; p < view_bytes; p += 4096) {
            uint32_t page_canonical = canonical - prefix + p;
            DWORD page_protect = xbox_iomap_page_protect(page_canonical, protect);
            if (!page_protect) goto failed;
            if (page_protect != host_protect &&
                !VirtualProtect((char *)view + p, 4096, page_protect, &old)) goto failed;
        }
    }
    answer = (char *)view + prefix;
    g_iomaps[slot].view = view;
    g_iomaps[slot].address = answer;
    g_iomaps[slot].physical = physical - prefix;
    g_iomaps[slot].canonical = canonical - prefix;
    g_iomaps[slot].view_bytes = view_bytes;
    g_iomaps[slot].bytes = bytes;
    g_iomaps[slot].protect = protect;
    goto done;
failed:
    UnmapViewOfFile(view);
done:
    ReleaseSRWLockExclusive(&g_iomap_lock);
    return answer;
}

int xbox_UnmapPhysicalMemory(void *address, uint32_t bytes)
{
    int result = 0;
    AcquireSRWLockExclusive(&g_iomap_lock);
    for (int i = 0; i < XBOX_IOMAP_MAX; i++) {
        if (g_iomaps[i].view && g_iomaps[i].address == address && g_iomaps[i].bytes == bytes) {
            result = UnmapViewOfFile(g_iomaps[i].view) != 0;
            if (result) {
                free(g_iomaps[i].page_protect);
                memset(&g_iomaps[i], 0, sizeof g_iomaps[i]);
            }
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_iomap_lock);
    return result;
}

static void *xbox_map_device_section(HANDLE *mapping, uint32_t base, uint32_t bytes)
{
    void *view;
    *mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, bytes, NULL);
    if (!*mapping) return NULL;
#ifndef _WIN32
    if (g_span_base && !w32_release_reserved_region(
            (void *)((uintptr_t)base + g_memory_offset), bytes)) {
        CloseHandle(*mapping);
        *mapping = NULL;
        return NULL;
    }
#endif
    view = MapViewOfFileEx(*mapping, FILE_MAP_ALL_ACCESS, 0, 0, bytes,
                           (void *)((uintptr_t)base + g_memory_offset));
    if (!view) { CloseHandle(*mapping); *mapping = NULL; }
    return view;
}

/* Validate a complete terminated run before publishing any import metadata. */
static int xbox_read_kernel_thunks(uint32_t va, uint32_t *count)
{
    if (va < XBOX_BASE_ADDRESS || (va & 3u)) return 0;
    for (uint32_t n = 0; n <= XBOX_KERNEL_THUNK_TABLE_SIZE; ++n) {
        uint64_t address = (uint64_t)va + (uint64_t)n * 4;
        uint32_t entry, ordinal;
        if (address + 4 > g_memory_size || address + 4 > UINT32_MAX) return 0;
        memcpy(&entry, (const void *)((uintptr_t)address + g_memory_offset), 4);
        if (!entry) { *count = n; return 1; }
        ordinal = entry & 0x7fffffffu;
        if (n == XBOX_KERNEL_THUNK_TABLE_SIZE || !(entry & 0x80000000u) ||
            !ordinal) return 0;
    }
    return 0;
}

BOOL xbox_MemoryLayoutInit(const void *xbe_data, size_t xbe_size)
{
    if (!g_allocator_lock_initialized) {
        InitializeCriticalSection(&g_allocator_lock);
        g_allocator_lock_initialized = 1;
    }
    g_force_return = getenv("RECOMP_FORCE_RETURN") != NULL;
    DWORD old_protect;
    const uint8_t *xbe = (const uint8_t *)xbe_data;
    uint32_t loaded_header_end;
    if (!g_memory_base) {
        g_xbox_kernel_data_base=0;
        g_thread_stack_default=0;
    }
    if (!xbe || xbe_size < XBE_TLS_ADDR_OFFSET + 4u || memcmp(xbe, "XBEH", 4)) {
        fprintf(stderr, "xbox_MemoryLayoutInit: invalid XBE header\n");
        return FALSE;
    }


    if (g_memory_base) {
        fprintf(stderr, "xbox_MemoryLayoutInit: already initialized\n");
        return FALSE;
    }
    xbox_kernel_set_thunk_address(0, 0);

    /*
     * Calculate the full range we need to map.
     * From XBOX_MAP_START (0x0) to the end of the furthest section.
     * This includes low memory (KPCR at 0x0-0xFF) which game code reads
     * from, the XBE sections, and the simulated stack.
     */
    /* Map the full Xbox address space (covers all sections + stack + heap).
     * Size is runtime-configurable: retail 64 MB, devkit debug builds 128 MB. */
    /* The mapped range, which is not necessarily RAM. Anything a title
     * allocates above it is unmapped and faults, so growing it is what lets
     * the title use that space at all. */
    g_memory_size = g_xbox_map_size ? g_xbox_map_size : g_xbox_total_ram;

    /*
     * Create a file mapping backed by the page file.
     *
     * Using file mapping instead of VirtualAlloc lets the contiguous window
     * and the tiled aperture be views of the same physical pages via
     * MapViewOfFileEx. Nothing above the mapped range is a view: see the
     * slot reservation below.
     */
    g_mapping_handle = CreateFileMappingA(
        INVALID_HANDLE_VALUE,   /* page file backed */
        NULL,                   /* default security */
        PAGE_READWRITE,         /* read-write access */
        0,                      /* high DWORD of size */
        (DWORD)g_memory_size,   /* low DWORD of size (64 MB) */
        NULL                    /* unnamed mapping */
    );
    if (!g_mapping_handle) {
        fprintf(stderr, "xbox_MemoryLayoutInit: CreateFileMapping failed (error %lu)\n",
                (unsigned long)GetLastError());
        return FALSE;
    }

    /*
     * Map guest RAM at an OS-chosen host address first. Placing the base at
     * 0x10000 can succeed while later above-RAM slots collide with unrelated
     * Windows mappings (for example, guest 0x78000000); guest accesses already
     * go through g_memory_offset, so there is no benefit to pinning the host
     * view to the guest address.
     */
    {
        static const uintptr_t try_bases[] = {
            0,                      /* let Windows choose a host range */
            XBOX_BASE_ADDRESS,      /* 0x00010000 - original Xbox address */
            0x00800000,             /* 8 MB - above typical PEB/TEB region */
            0x01000000,             /* 16 MB */
            0x02000000,             /* 32 MB */
            0x10000000,             /* 256 MB */
        };

        /* Iterate the whole array, sentinel included. The old condition
         * (try_bases[i] != 0 || i == 0) stopped *at* the zero rather than
         * using it, so the "let the OS choose" fallback never ran: the loop
         * tried the fixed addresses and gave up. Invisible on Windows, where
         * one of the low bases succeeds -- fatal on arm64 macOS, where all of
         * them sit inside the 4 GB __PAGEZERO segment and none can. */
        /* Reserve base + above-RAM slots as one range, and map the base at its head.
         * VirtualFree releases just the slice about to be used, so each view
         * replaces our own reservation rather than racing for free space.
         *
         * POSIX only. Win32 VirtualFree cannot release part of a reservation:
         * MEM_RELEASE with a nonzero size is ERROR_INVALID_PARAMETER, so both
         * frees below fail, the base view never maps, and the whole span stays
         * reserved. At a 64 MB map that is 1.8 GB the OS tends to place at
         * 0x80000000 -- exactly the host range the contiguous window (guest
         * 0x80000000) needs, which then fails with error 487 and the first
         * touch of the kernel page faults. Larger map sizes push the span
         * above 4 GB, which is why Half-Life 2 (768 MB) never saw it. Doing
         * this on Windows needs placeholder reservations (VirtualAlloc2). */
#ifdef _WIN32
        {
            HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
            s_virtual_alloc2 = (XBOX_VirtualAlloc2)GetProcAddress(kernel32, "VirtualAlloc2");
            s_map_view_of_file3 = (XBOX_MapViewOfFile3)GetProcAddress(kernel32, "MapViewOfFile3");
            s_unmap_view_of_file2 = (XBOX_UnmapViewOfFile2)GetProcAddress(kernel32, "UnmapViewOfFile2");
            if (!s_virtual_alloc2 || !s_map_view_of_file3 || !s_unmap_view_of_file2) {
                HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll");
                if (!s_virtual_alloc2) s_virtual_alloc2 = (XBOX_VirtualAlloc2)GetProcAddress(kernelbase, "VirtualAlloc2");
                if (!s_map_view_of_file3) s_map_view_of_file3 = (XBOX_MapViewOfFile3)GetProcAddress(kernelbase, "MapViewOfFile3");
                if (!s_unmap_view_of_file2) s_unmap_view_of_file2 = (XBOX_UnmapViewOfFile2)GetProcAddress(kernelbase, "UnmapViewOfFile2");
            }
            size_t ram_span = g_memory_size * (size_t)(1 + XBOX_NUM_MIRRORS);
            size_t contig_end = (size_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE;
            fprintf(stderr, "  RAM placeholders: APIs=%d/%d/%d map=%zu slots=%d contig-align=%d\n",
                s_virtual_alloc2 != NULL, s_map_view_of_file3 != NULL,
                s_unmap_view_of_file2 != NULL, g_memory_size, XBOX_NUM_MIRRORS,
                (int)(XBOX_CONTIG_BASE % g_memory_size == 0));
            if (s_virtual_alloc2 && s_map_view_of_file3 && s_unmap_view_of_file2 &&
                ram_span <= XBOX_TILED_BASE && XBOX_CONTIG_BASE % g_memory_size == 0) {
                g_span_size = ram_span > contig_end ? ram_span : contig_end;
                g_span_base = s_virtual_alloc2(GetCurrentProcess(), NULL,
                    g_span_size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                    PAGE_NOACCESS, NULL, 0);
                if (!g_span_base)
                    fprintf(stderr, "  RAM placeholder reservation failed (error %lu, size %zu MB)\n",
                        GetLastError(), g_span_size / (1024 * 1024));
                if (g_span_base) {
                    g_placeholder_span = 1;
                    g_memory_base = xbox_map_placeholder(g_mapping_handle,
                        (uintptr_t)g_span_base, 0, g_memory_size);
                    if (!g_memory_base) {
                        fprintf(stderr, "  RAM base view replacement failed (error %lu)\n", GetLastError());
                        VirtualFree(g_span_base, g_span_size, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
                        g_span_base = NULL; g_span_size = 0; g_placeholder_span = 0;
                    }
                }
            }
        }
#else
        /* At least the whole 32-bit guest space: the apertures at the top
         * (tiled 0xF0000000, NV2A, MCPX, flash) have to stay ours between
         * mappings, and across a shutdown and re-init. */
        g_span_size = g_memory_size * (size_t)(1 + XBOX_NUM_MIRRORS);
        if (g_span_size < ((size_t)1 << 32))
            g_span_size = (size_t)1 << 32;
        g_span_base = VirtualAlloc(NULL, g_span_size, MEM_RESERVE, PAGE_NOACCESS);
        if (g_span_base) {
            g_span_reservation_id = w32_reservation_id(g_span_base);
            if (g_span_reservation_id &&
                w32_release_reserved_region(g_span_base, g_memory_size)) {
                g_memory_base = MapViewOfFileEx(g_mapping_handle,
                                                FILE_MAP_ALL_ACCESS, 0, 0,
                                                g_memory_size, g_span_base);
            } else {
                fprintf(stderr, "  RAM base reservation carve failed\n");
            }
            if (!g_memory_base) {
                w32_release_reservation(g_span_reservation_id);
                g_span_base = NULL;
                g_span_size = 0;
                g_span_reservation_id = 0;
            }
        }
#endif

        const size_t n_bases = sizeof(try_bases) / sizeof(try_bases[0]);
        for (size_t i = 0; !g_memory_base && i < n_bases; i++) {
            LPVOID hint = try_bases[i] ? (LPVOID)try_bases[i] : NULL;
            g_memory_base = MapViewOfFileEx(
                g_mapping_handle,
                FILE_MAP_ALL_ACCESS,
                0, 0,           /* offset into mapping */
                g_memory_size,  /* size */
                hint            /* desired base address */
            );
            if (g_memory_base) {
                if (try_bases[i] != 0 && (uintptr_t)g_memory_base != try_bases[i]) {
                    /* OS gave us a different address, retry */
                    UnmapViewOfFile(g_memory_base);
                    g_memory_base = NULL;
                    continue;
                }
                break;
            }
        }
    }

    if (!g_memory_base) {
        fprintf(stderr, "xbox_MemoryLayoutInit: failed to map base view (%zu KB)\n",
                g_memory_size / 1024);
        CloseHandle(g_mapping_handle);
        g_mapping_handle = NULL;
        return FALSE;
    }

    g_memory_offset = (uintptr_t)g_memory_base - XBOX_MAP_START;

    /* Guest page zero: no access.
     *
     * Nothing legitimate lives there -- every XBE's image base is 0x00010000
     * and the TIB now sits at XBOX_FS_BASE -- so any access is a null pointer
     * the title dereferenced. Left readable it did quiet damage: a null check
     * of the form `cmp byte [ecx], 0` read whatever happened to be at 0 and
     * decided the pointer was fine, and a store through a null pointer landed
     * on real memory and surfaced as corruption somewhere unrelated. Faulting
     * here turns both into one access violation at the instruction that made
     * the mistake, which the crash handler can name.
     *
     * Opt-in through RECOMP_TRAP_NULL, because it converts a class of bug the
     * title currently survives into a hard stop: a guest that dereferences null
     * and ignores the result keeps running while page zero reads as zero, and
     * stops dead once it faults. That is the right default for hunting one of
     * these and the wrong one for making progress past the rest, so it is a
     * switch rather than a policy.
     *
     * Note this is separate from moving the TIB off page zero, which is not
     * optional: with the TIB gone, address 0 reads as plain zero, so a null
     * check written as a load through the pointer now gets the answer it
     * expects whether or not the page is trapped.
     *
     * Best-effort: failing to protect it costs only the diagnostic. */
    if (XBOX_MAP_START == 0 && getenv("RECOMP_TRAP_NULL")) {
        DWORD old_protect;
        /* Protection is applied at host page granularity, and the host page
         * is not always the guest's 4 KB -- Apple Silicon uses 16 KB, so this
         * 0x1000 request actually covers guest 0..0x3FFF. That is why
         * XBOX_TIB_MAIN sits at 0x4000: the widest page any supported host
         * uses fits below the TIB, so the rounding costs nothing and the
         * guard installs everywhere.
         *
         * The check below is what remains of an earlier bug rather than dead
         * code. With the TIB at 0x1000 the rounding reached it, init wrote the
         * TIB moments later, and every run that asked for the guard died at
         * startup -- so the guard disabled itself on all of Apple Silicon and
         * the diagnostic silently did nothing. It stays as a floor for a host
         * with pages wider than the TIB offset, where skipping really is
         * better than breaking the run. */
#if defined(_WIN32)
        SYSTEM_INFO si;
        long host_page;
        GetSystemInfo(&si);
        host_page = (long)si.dwPageSize;
#else
        long host_page = sysconf(_SC_PAGESIZE);
#endif
        if (host_page > 0 && (uint32_t)host_page > XBOX_TIB_MAIN) {
            fprintf(stderr, "  RECOMP_TRAP_NULL: not available -- the host page "
                    "is %ld bytes, so trapping guest page zero would also trap "
                    "the TIB at 0x%08X\n", host_page, XBOX_TIB_MAIN);
        } else {
            if (VirtualProtect(g_memory_base, 0x1000, PAGE_NOACCESS, &old_protect)) {
                fprintf(stderr, "  guest page 0 is PAGE_NOACCESS"
                                " (null dereferences fault)\n");
            }
        }
    }

    if (g_memory_offset == 0) {
        fprintf(stderr, "xbox_MemoryLayoutInit: mapped %zu KB at 0x%08X (original Xbox address)\n",
                g_memory_size / 1024, XBOX_MAP_START);
    } else {
        fprintf(stderr, "xbox_MemoryLayoutInit: mapped %zu KB at 0x%p (offset %+td from Xbox base)\n",
                g_memory_size / 1024, g_memory_base, g_memory_offset);
    }

    /*
     * Helper macro: convert Xbox VA to actual mapped address.
     * When g_memory_offset == 0 (ideal case), this is identity.
     */
    #define XBOX_VA(va) ((void *)((uintptr_t)(va) + g_memory_offset))

    /*
     * Copy XBE header to base address.
     * The Xbox kernel maps the XBE image header at 0x00010000.
     * Game code reads kernel thunk table, certificate data, and
     * section info from this region.
     */
    {
        /* XBE header size is at file offset 0x0108 (SizeOfImageHeader) */
        DWORD header_size = 0;
        if (xbe_size >= 0x10C) {
            header_size = *(const DWORD *)(xbe + 0x0108);
        }
        if (header_size == 0 || header_size > 0x10000)
            header_size = 0x1000;  /* fallback: 4KB */
        if (header_size > xbe_size)
            header_size = (DWORD)xbe_size;
        memcpy(XBOX_VA(XBOX_BASE_ADDRESS), xbe, header_size);
        loaded_header_end = XBOX_BASE_ADDRESS + header_size;
        fprintf(stderr, "  XBE header: %u bytes at %p (Xbox VA 0x%08X)\n",
                header_size, XBOX_VA(XBOX_BASE_ADDRESS), XBOX_BASE_ADDRESS);
        /* The utility drive's cluster size lives in the init flags; the
         * file layer reports it for the cache partitions. */
        if (xbe_size >= 0x128)
            xbox_file_set_init_flags(*(const DWORD *)(xbe + 0x0124));
    }

    /*
     * Dynamically load ALL XBE sections by parsing the section headers.
     *
     * This replaces the old approach of hardcoding section addresses for
     * a specific game. By reading the section table from the
     * XBE header, any game's sections are loaded automatically.
     *
     * Every section is copied to its original Xbox VA:
     * - .text: needed because memory walkers may scan code pages
     * - .rdata: constants, vtables, kernel thunk table
     * - .data: global variables (initialized portion from XBE, BSS zeroed)
     * - XDK library sections (D3D, DSOUND, WMADEC, XPP, etc.)
     * - DOLBY, BINK, XTIMAGE, etc.
     */
    {
        DWORD base_addr = *(const DWORD *)(xbe + XBE_BASE_ADDR_OFFSET);
        DWORD num_sections = *(const DWORD *)(xbe + XBE_SECTION_COUNT_OFFSET);
        DWORD sect_headers_va = *(const DWORD *)(xbe + XBE_SECTION_HEADERS_OFFSET);
        DWORD sect_headers_off = sect_headers_va - base_addr;
        int sections_loaded = 0;
        /* The certificate's title name (UTF-16, 40 chars at +0x0C), for
         * the framebuffer window's title bar. */
        DWORD cert_off = *(const DWORD *)(xbe + 0x118) - base_addr;
        if ((uint64_t)cert_off + 0x0C + 80 <= xbe_size) {
            extern void xbox_FramebufferWindowSetTitle(const uint16_t *, int);
            xbox_FramebufferWindowSetTitle(
                (const uint16_t *)(xbe + cert_off + 0x0C), 40);
        }
        size_t total_bytes = 0;

        if (sect_headers_va < base_addr ||
            (uint64_t)sect_headers_off + (uint64_t)num_sections * SECTHDR_SIZE > xbe_size ||
            (uint64_t)sect_headers_off + (uint64_t)num_sections * SECTHDR_SIZE > UINT32_MAX) {
            fprintf(stderr, "  XBE: invalid section table range\n");
            xbox_MemoryLayoutShutdown();
            return FALSE;
        }

        fprintf(stderr, "  XBE sections: %u (headers at file offset 0x%08X)\n",
                num_sections, sect_headers_off);

        g_xbox_image_lo = g_xbox_image_hi = 0;
        g_xbox_code_lo = g_xbox_code_hi = 0;
        for (DWORD si = 0; si < num_sections; si++) {
            const uint8_t *sh = xbe + sect_headers_off + si * SECTHDR_SIZE;
            DWORD sec_va       = *(const DWORD *)(sh + SECTHDR_VA);
            DWORD sec_vsize    = *(const DWORD *)(sh + SECTHDR_VSIZE);
            DWORD sec_raw_off  = *(const DWORD *)(sh + SECTHDR_RAW_OFFSET);
            DWORD sec_raw_size = *(const DWORD *)(sh + SECTHDR_RAW_SIZE);
            DWORD sec_name_va  = *(const DWORD *)(sh + SECTHDR_NAME_ADDR);

            /* Read section name from XBE header */
            char sec_name[32] = "?";
            DWORD name_off = sec_name_va - base_addr;
            if (sec_name_va >= base_addr && name_off < xbe_size) {
                size_t bytes = xbe_size - name_off;
                if (bytes >= sizeof sec_name) bytes = sizeof sec_name - 1;
                memcpy(sec_name, xbe + name_off, bytes);
                sec_name[bytes] = 0;
            }

            /* Section addresses are guest VAs in this run's backed range.
             * Widen before adding so a wrapped end cannot pass validation. */
            if (sec_va < XBOX_BASE_ADDRESS ||
                (uint64_t)sec_va + sec_vsize > g_memory_size ||
                (uint64_t)sec_va + sec_vsize > UINT32_MAX) {
                fprintf(stderr, "  XBE: invalid section range %08X + %08X\n",
                        (unsigned)sec_va, (unsigned)sec_vsize);
                xbox_MemoryLayoutShutdown();
                return FALSE;
            }

            /* Determine copy size (raw_size may exceed vsize due to alignment) */
            DWORD copy_size = (sec_raw_size < sec_vsize) ? sec_raw_size : sec_vsize;

            if (copy_size && (uint64_t)sec_raw_off + copy_size > xbe_size) {
                fprintf(stderr, "  XBE: invalid section data %08X + %08X\n",
                        (unsigned)sec_raw_off, (unsigned)copy_size);
                xbox_MemoryLayoutShutdown();
                return FALSE;
            }
            if (s_kernel_data_base && sec_vsize &&
                (uint64_t)s_kernel_data_base < (uint64_t)sec_va + sec_vsize &&
                (uint64_t)s_kernel_data_base + XBOX_KERNEL_DATA_SIZE > sec_va) {
                fprintf(stderr, "  Kernel data: selected page overlaps an image section\n");
                xbox_MemoryLayoutShutdown();
                return FALSE;
            }
            memset(XBOX_VA(sec_va), 0, sec_vsize);
            if (copy_size) memcpy(XBOX_VA(sec_va), xbe + sec_raw_off, copy_size);

            /* Every loaded section, executable or not. Anything that writes
             * guest memory from outside the title -- the pushbuffer executor
             * clearing a surface, say -- needs to know where the title itself
             * lives, because scribbling on it is not a rendering artefact, it
             * is the title's code and globals gone. */
            if (!g_xbox_image_lo || sec_va < g_xbox_image_lo)
                g_xbox_image_lo = sec_va;
            if (sec_va + sec_vsize > g_xbox_image_hi)
                g_xbox_image_hi = sec_va + sec_vsize;

            /* Executable sections define the range indirect calls may target.
             * XBE section flag 0x04 is EXECUTABLE. */
            if (*(const DWORD *)(sh + SECTHDR_FLAGS) & 0x00000004u) {
                if (!g_xbox_code_lo || sec_va < g_xbox_code_lo)
                    g_xbox_code_lo = sec_va;
                if (sec_va + sec_vsize > g_xbox_code_hi)
                    g_xbox_code_hi = sec_va + sec_vsize;
            }

            sections_loaded++;
            total_bytes += copy_size;

            fprintf(stderr, "  [%2u] %-12s VA=0x%08X vsize=%-8u raw=0x%08X rsize=%-8u%s\n",
                    si, sec_name, sec_va, sec_vsize, sec_raw_off, sec_raw_size,
                    sec_raw_size == 0 ? " (zero-filled)" :
                    (sec_raw_size < sec_vsize) ? " (zero-filled tail)" : "");
        }

        if (!RECOMP_ICALL_FEEDBACK_CONFIGURE(g_xbox_code_lo, g_xbox_code_hi - g_xbox_code_lo)) {
            (void)RECOMP_ICALL_FEEDBACK_CONFIGURE(0, 0);
            fprintf(stderr, "  ICALL feedback: executable window allocation failed\n");
        }
        fprintf(stderr, "  Loaded %d/%u sections (%zu bytes total)\n",
                sections_loaded, num_sections, total_bytes);

    }

    /* Reserve kernel exports outside copied image bytes before stack,
     * callback-pool or heap ownership is established. */
    {
        uint64_t floor = g_xbox_image_hi > loaded_header_end ? g_xbox_image_hi : loaded_header_end;
        uint64_t base = s_kernel_data_base ? s_kernel_data_base :
                        (floor + 4095u) & ~UINT64_C(4095);
        uint64_t end = base + XBOX_KERNEL_DATA_SIZE;
        if (base < loaded_header_end || end > g_memory_size || end > UINT32_MAX) {
            fprintf(stderr, "  Kernel data: invalid range or image overlap\n");
            xbox_MemoryLayoutShutdown();
            return FALSE;
        }
        g_xbox_kernel_data_base = (uint32_t)base;
        memset((uint8_t *)g_memory_base + base, 0, XBOX_KERNEL_DATA_SIZE);
    }

    /* Establish permanent stack ownership before TLS/heap allocation. */
    {
        uint64_t floor = g_xbox_image_hi;
        uint64_t bytes = s_main_stack_size, base, end;
        if (floor < XBOX_KERNEL_DATA_BASE + XBOX_KERNEL_DATA_SIZE)
            floor = XBOX_KERNEL_DATA_BASE + XBOX_KERNEL_DATA_SIZE;
        floor = (floor + 4095u) & ~UINT64_C(4095);
        uint64_t image_stack=0, worker_bytes;
        if (xbe_size>=XBE_STACK_COMMIT_OFFSET+4)
            image_stack=*(const uint32_t *)(xbe+XBE_STACK_COMMIT_OFFSET);
        if (!image_stack) image_stack=4096;
        image_stack=(image_stack+4095u)&~UINT64_C(4095);
        if (!bytes) bytes=image_stack;
        worker_bytes=image_stack>s_thread_stack_minimum ? image_stack : s_thread_stack_minimum;
        if (worker_bytes>g_memory_size || worker_bytes>UINT32_MAX) {
            fprintf(stderr,"  Worker stack: default cannot fit backed memory\n");
            xbox_MemoryLayoutShutdown(); return FALSE;
        }
        g_thread_stack_default=(uint32_t)worker_bytes;
        base = s_main_stack_base ? s_main_stack_base : floor;
        end = base + bytes;
        if (base < floor || end > g_memory_size || end > UINT32_MAX) {
            fprintf(stderr, "  Stack: invalid range or overlap with image/kernel data\n");
            xbox_MemoryLayoutShutdown();
            return FALSE;
        }
        g_xbox_stack_base = (uint32_t)base;
        g_xbox_stack_size = (uint32_t)bytes;
        /* Optional callback leases must never share the downward-growing
         * main stack. Disable the pool if its whole span cannot be backed. */
        base = end;
        end += (uint64_t)XBOX_WORKER_STACK_SIZE * XBOX_WORKER_STACK_COUNT;
        xbox_worker_stack_reset(end <= g_memory_size && end <= UINT32_MAX ? (uint32_t)base : 0);
        xbox_allocators_reset();
    }

    /* Only the header-selected, validated import run is registered. Ports
     * may later select a different exact span through the same public API. */
    if (xbe_size >= 0x015C) {
        uint32_t raw = *(const uint32_t *)(xbe + 0x0158);
        const uint32_t retail_key = 0x5B6D40B6u, debug_key = 0xEFB1F152u;
        if (raw && raw != retail_key && raw != debug_key) {
            uint32_t va = raw ^ retail_key, count = 0;
            if (!xbox_read_kernel_thunks(va, &count)) {
                va = raw ^ debug_key;
                if (!xbox_read_kernel_thunks(va, &count)) {
                    fprintf(stderr, "  XBE: invalid or unterminated kernel thunk table\n");
                    xbox_MemoryLayoutShutdown();
                    return FALSE;
                }
            }
            if (count) xbox_kernel_set_thunk_address(va, count);
            fprintf(stderr, "  Kernel thunks: %u entries at Xbox VA 0x%08X\n", count, va);
        }
    }

    /* Sections remain writable. Page-granular protection must account for
     * overlapping section extents before read-only permissions can be applied. */
    (void)old_protect;

    #undef XBOX_VA

    /* Set the global offset for recompiled code MEM macros */
    g_xbox_mem_offset = g_memory_offset;

    /*
     * Initialize the Xbox stack for recompiled code.
     * The stack area lives at XBOX_STACK_BASE in Xbox address space.
     * g_esp is the global stack pointer shared by all translated functions.
     */
    g_esp = XBOX_STACK_TOP;
    fprintf(stderr, "  Stack: %u KB at Xbox VA 0x%08X (ESP = 0x%08X)\n",
            XBOX_STACK_SIZE / 1024, XBOX_STACK_BASE, g_esp);

    /* Initialize guest KPCR/TIB storage at XBOX_FS_BASE. Thread-local guest
     * segment state selects this region; image TLS is handled below. Shared
     * stand-ins remain separate from application-owned context pointers. */
    {
        #define XBOX_VA(va) ((void *)((uintptr_t)(va) + g_memory_offset))
        #define MEM32_INIT(va, val) (*(uint32_t *)XBOX_VA(va) = (uint32_t)(val))

        /* FS addresses the full KPCR, including inline DPC execution state. */
        memset(XBOX_VA(XBOX_FS_BASE), 0, XBOX_KPCR_SIZE);
        MEM32_INIT(XBOX_FS_BASE + 0x1C, XBOX_FS_BASE);    /* KPCR self pointer */
        MEM32_INIT(XBOX_FS_BASE + 0x00, 0xFFFFFFFF);       /* SEH: end of chain */
        MEM32_INIT(XBOX_FS_BASE + 0x04, XBOX_STACK_TOP);   /* Stack base (high address) */
        MEM32_INIT(XBOX_FS_BASE + 0x08, XBOX_STACK_BASE);  /* Stack limit (low address) */
        MEM32_INIT(XBOX_FS_BASE + 0x18, XBOX_FS_BASE);     /* Self pointer */

        /* Prcb references the same inline state used by DPC/IRQL handling. */
        MEM32_INIT(XBOX_FS_BASE + 0x20, XBOX_FS_BASE + XBOX_KPCR_PRCB_OFFSET);

        /* The main TLS block and its slot-zero thread data share one owned
         * allocation. Workers clone the template into their own allocation. */
        g_tls_template_va = 0;
        g_tls_total = 0;
        {
            DWORD tls_dir_va = *(const DWORD *)(xbe + XBE_TLS_ADDR_OFFSET);
            if (tls_dir_va) {
                const uint32_t *tls;
                uint32_t data_start, data_end, zero_fill, init_size, total, block;
                uint64_t wide;
                if (tls_dir_va < XBOX_BASE_ADDRESS || (tls_dir_va & 3u) ||
                    (uint64_t)tls_dir_va + 24u > g_memory_size) {
                    fprintf(stderr, "  TLS: invalid directory range\n");
                    xbox_MemoryLayoutShutdown();
                    return FALSE;
                }
                tls = (const uint32_t *)XBOX_VA(tls_dir_va);
                data_start = tls[0]; data_end = tls[1]; zero_fill = tls[4];
                init_size = data_end >= data_start ? data_end - data_start : 0;
                wide = (((uint64_t)init_size + zero_fill + 15u) & ~UINT64_C(15)) + 4u;
                if (data_end < data_start ||
                    (init_size && (data_start < XBOX_BASE_ADDRESS || data_end > g_memory_size)) ||
                    wide + g_tls_thread_size > UINT32_MAX) {
                    fprintf(stderr, "  TLS: invalid template range or size\n");
                    xbox_MemoryLayoutShutdown();
                    return FALSE;
                }
                total = (uint32_t)wide;
                block = xbox_HeapAlloc(total + g_tls_thread_size, 16);
                if (!block) {
                    fprintf(stderr, "  TLS: allocation failed\n");
                    xbox_MemoryLayoutShutdown();
                    return FALSE;
                }
                if (init_size) memcpy(XBOX_VA(block), XBOX_VA(data_start), init_size);
                MEM32_INIT(block, block + total);
                MEM32_INIT(XBOX_FS_BASE + 0x04, block + total);
                g_tls_template_va = block;
                g_tls_total = total;
                fprintf(stderr, "  TLS: %u-byte block at 0x%08X, fs:[4] = 0x%08X\n",
                        total, block, block + total);
            }
        }

        fprintf(stderr, "  TIB: initialized at VA 0x%X\n", XBOX_FS_BASE);

        #undef MEM32_INIT
        #undef XBOX_VA
    }

    /* The contiguous window has independent backing rather than aliasing the
     * loaded low image. Allocation ownership and physical-address resolution
     * govern which storage device accesses use. Reserve it before the kernel
     * probe page, which may use part of this view. */
    {
        uintptr_t contig_native = XBOX_CONTIG_BASE + g_memory_offset;
        BOOL contig_slot_ready = TRUE;
#ifndef _WIN32
        if (g_span_base &&
            !w32_release_reserved_region((void *)contig_native, XBOX_CONTIG_SIZE)) {
            fprintf(stderr, "  contiguous reservation carve failed\n");
            contig_slot_ready = FALSE;
        }
#endif
        g_contig_mapping = CreateFileMappingW(
            INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
            0, (DWORD)XBOX_CONTIG_SIZE, NULL);
#ifdef _WIN32
        if (g_placeholder_span) {
            g_contig_memory = xbox_map_placeholder(g_contig_mapping,
                contig_native, 0, XBOX_CONTIG_SIZE);
            g_contig_is_view = g_contig_memory != NULL;
        } else
#endif
        {
        g_contig_memory = g_contig_mapping && contig_slot_ready
            ? MapViewOfFileEx(g_contig_mapping, FILE_MAP_ALL_ACCESS,
                              0, 0, XBOX_CONTIG_SIZE, (LPVOID)contig_native)
            : NULL;
        g_contig_is_view = g_contig_memory != NULL;
        if (!g_contig_memory)
            g_contig_memory = VirtualAlloc(
                (LPVOID)contig_native,
                XBOX_CONTIG_SIZE,
                MEM_RESERVE | MEM_COMMIT,
                PAGE_READWRITE
            );
        }
        if (g_contig_memory) {
            fprintf(stderr, "  Contiguous host view: %p (RAM base %p)\n",
                    g_contig_memory, g_memory_base);
            fprintf(stderr, "  Contiguous window: %u MB at Xbox VA 0x%08X\n",
                    XBOX_CONTIG_SIZE / (1024 * 1024), XBOX_CONTIG_BASE);
        } else {
            fprintf(stderr, "  WARNING: contiguous window at 0x%08X failed "
                    "(error %lu); pinned physical allocations will fault\n",
                    XBOX_CONTIG_BASE, (unsigned long)GetLastError());
        }
    }

    /* Back direct guest NV2A register accesses. The PVIDEO page is routed
     * through MMIO below; plain backing alone supplies no register semantics. */
    {
        g_nv2a_memory = xbox_map_device_section(&g_nv2a_mapping,
                                                XBOX_NV2A_BASE, XBOX_NV2A_SIZE);
        /* Rendering does not need the periodic survey. Its texture inventory
         * and optional RAM scans/captures run on the GPU acknowledgement
         * thread, delaying DMA_GET and fences until the report is finished.
         * Keep both reports and per-submission logs opt-in; RECOMP_PB_EXEC is
         * on for normal play and must not enable either kind of logging. */
        s_nv2a_trace_kicks = getenv("RECOMP_NV2A_TRACE") != NULL;
        s_nv2a_trace = getenv("RECOMP_NV2A_TRACE") != NULL
                    || getenv("RECOMP_PB_SCAN") != NULL;
        s_nv2a_report = s_nv2a_trace
                    || getenv("RECOMP_PB_REPORT_MS") != NULL
                    || getenv("RECOMP_FB_DUMP") != NULL
                    || getenv("RECOMP_PEEK") != NULL
                    || getenv("RECOMP_PEEK_CHAIN") != NULL
                    || getenv("RECOMP_FIND_NAN") != NULL
                    || getenv("RECOMP_FIND_QUAD") != NULL
                    || getenv("RECOMP_TEX_STATE") != NULL
                    || getenv("RECOMP_PB_UNHANDLED_ALL") != NULL;
        if (g_nv2a_memory) {
            DWORD old_protect;
            if (VirtualProtect((char *)g_nv2a_memory + 0x8000, 0x1000,
                               PAGE_NOACCESS, &old_protect)) {
                fprintf(stderr, "  NV2A PVIDEO registers routed through MMIO\n");
            } else {
                fprintf(stderr, "  WARNING: PVIDEO MMIO trap failed "
                                "(error %lu)\n", (unsigned long)GetLastError());
            }
            fprintf(stderr, "  NV2A register aperture: %u MB at Xbox VA "
                    "0x%08X (zeroed, no register semantics)\n",
                    XBOX_NV2A_SIZE / (1024 * 1024), XBOX_NV2A_BASE);
        } else {
            fprintf(stderr, "  WARNING: NV2A aperture at 0x%08X failed "
                    "(error %lu); D3D register access will fault\n",
                    XBOX_NV2A_BASE, (unsigned long)GetLastError());
        }
    }

    /* Back the APU, AC97, USB and NIC address span. The trap paths below
     * route implemented MMIO; backing alone does not emulate these devices. */
    {
        g_mcpx_memory = xbox_map_device_section(&g_mcpx_mapping,
                                                XBOX_MCPX_BASE, XBOX_MCPX_SIZE);
        g_mcpx_regs = g_mcpx_memory;
        if (g_mcpx_memory) {
            /* Optional codec-ready state for direct guest AC97 polling. This
             * status bit does not establish DSP command completion or complete
             * audio emulation. */
            #define MCPX_AC97_CODEC_STATUS 0x00400130u   /* 0xFEC00130 */
            #define MCPX_AC97_CODEC_READY  0x00000100u
            /* Port-selected compatibility opt-in. Codec readiness alone does not
             * implement audio commands; the APU and AC97 trap paths below must
             * be enabled with it. */
            if (getenv("RECOMP_AC97_READY")) {
                /* The APU's registers have to fault so they can be routed to
                 * the emulated APU, which is the half that answers the DSP
                 * handshake. Backed as plain memory the guest's writes go
                 * nowhere the APU can see, so it initialises and then waits
                 * forever. Only the APU's own 512K is unmapped: AC'97 above it
                 * stays plain memory, which is what the codec-ready bit needs.
                 *
                 * Enabled by the same variable, because neither half is any
                 * use without the other. */
                /* Route GP/EP uploads and reset writes to the DSP interpreter. */
                enum { APU_TRAP_BYTES = 0x00080000 };
                DWORD old_protect;
                if (VirtualProtect((char *)g_mcpx_memory, APU_TRAP_BYTES,
                                   PAGE_NOACCESS, &old_protect))
                    g_apu_mmio_trapped = 1;
                if (g_apu_mmio_trapped)
                    fprintf(stderr, "  APU: 0x%08X..0x%08X trapped for MMIO"
                                    " (including GP/EP DSP memory)\n",
                            XBOX_MCPX_BASE, XBOX_MCPX_BASE + APU_TRAP_BYTES);
                *(volatile uint32_t *)((char *)g_mcpx_memory
                                       + MCPX_AC97_CODEC_STATUS)
                    |= MCPX_AC97_CODEC_READY;
                /* Before the trap is armed: this write would otherwise be
                 * the first thing to fault. */
                ac97_arm_write_trap();
                fprintf(stderr, "  AC97: codec reported ready at 0x%08X"
                                " (DirectSound will initialise)\n",
                        XBOX_MCPX_BASE + MCPX_AC97_CODEC_STATUS);
            }
            fprintf(stderr, "  MCPX device aperture: %u MB at Xbox VA "
                    "0x%08X (APU/AC97/USB/NIC, zeroed)\n",
                    XBOX_MCPX_SIZE / (1024 * 1024), XBOX_MCPX_BASE);
        } else {
            fprintf(stderr, "  WARNING: MCPX aperture at 0x%08X failed "
                    "(error %lu); USB/audio register access will fault\n",
                    XBOX_MCPX_BASE, (unsigned long)GetLastError());
        }
    }

    /* Flash ROM aperture -- see XBOX_FLASH_BASE for why. */
    {
        g_flash_memory = xbox_map_device_section(&g_flash_mapping,
                                                XBOX_FLASH_BASE, XBOX_FLASH_SIZE);
        if (g_flash_memory) {
            fprintf(stderr, "  Flash ROM aperture: %u MB at Xbox VA "
                    "0x%08X (zeroed, not a real BIOS image)\n",
                    XBOX_FLASH_SIZE / (1024 * 1024), XBOX_FLASH_BASE);
        } else {
            fprintf(stderr, "  WARNING: flash aperture at 0x%08X failed "
                    "(error %lu); a title reading flash will fault\n",
                    XBOX_FLASH_BASE, (unsigned long)GetLastError());
        }
    }

    /* Map a zeroed kernel probe page. A port may populate compatibility data
     * through xbox_GetKernelMemoryBase before guest execution. */
    {
        #define XBOX_KERNEL_BASE 0x80010000u
        #define KERNEL_PAGE_SIZE 4096
        uintptr_t kernel_native = XBOX_KERNEL_BASE + g_memory_offset;
        /* Already committed if the contiguous window above succeeded -
         * 0x80010000 sits inside it - so just use that storage. */
        g_kernel_memory = g_contig_memory
            ? (void *)kernel_native
            : VirtualAlloc((LPVOID)kernel_native, KERNEL_PAGE_SIZE,
                           MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!g_contig_memory && g_kernel_memory)
            g_kernel_memory_owned = 1;
        if (g_kernel_memory) {
            memset(g_kernel_memory, 0, KERNEL_PAGE_SIZE);
            fprintf(stderr, "  Kernel: probe page at Xbox VA 0x%08X (native %p)\n",
                    XBOX_KERNEL_BASE, g_kernel_memory);
        } else {
            fprintf(stderr, "  WARNING: could not map Xbox kernel VA 0x%08X\n",
                    XBOX_KERNEL_BASE);
        }
        #undef XBOX_KERNEL_BASE
        #undef KERNEL_PAGE_SIZE
    }

    /* Initialize the dynamic heap. */
    fprintf(stderr, "  Heap: %u MB at Xbox VA 0x%08X-0x%08X\n",
            (unsigned)((XBOX_HEAP_TOP - XBOX_HEAP_BASE) / (1024 * 1024)),
            XBOX_HEAP_BASE, XBOX_HEAP_TOP);

    /* Reserve map-sized slots above the mapped range without RAM aliases.
     * Guest virtual addresses must not wrap into unrelated low RAM. Physical
     * address resolution is separate. A placeholder span already owns these
     * slots; otherwise reserve each slot while excluding device apertures. */
    {
        int slots_ok = 0;
        uint64_t tiled_lo = XBOX_TILED_BASE;
        uint64_t tiled_hi = tiled_lo + xbox_TiledApertureSize();

        for (int m = 0; m < XBOX_NUM_MIRRORS; m++) {
            uint64_t guest_lo = (uint64_t)(m + 1) * g_memory_size;
            uint64_t guest_hi = guest_lo + g_memory_size;
            uint64_t map_lo = guest_lo, map_hi = guest_hi;
            void *slot;

            if (guest_lo < tiled_hi && tiled_lo < guest_hi) {
                fprintf(stderr, "  Slot %d: left unreserved, overlaps the tiled"
                                " aperture at 0x%08X\n",
                        m + 1, (unsigned)XBOX_TILED_BASE);
                continue;
            }
            if (g_span_base) {
                slots_ok++;
                continue;
            }
            if (map_lo < (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE &&
                XBOX_CONTIG_BASE < map_hi) {
                if (map_lo < XBOX_CONTIG_BASE) map_hi = XBOX_CONTIG_BASE;
                else map_lo = (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE;
            }
            if (map_lo >= map_hi) {
                slots_ok++;
                continue;
            }
            slot = VirtualAlloc((LPVOID)((uintptr_t)g_memory_base + (uintptr_t)map_lo),
                                (SIZE_T)(map_hi - map_lo), MEM_RESERVE, PAGE_NOACCESS);
            if (slot) {
                g_gap_reserved[m] = slot;
                slots_ok++;
            } else {
                fprintf(stderr, "  Slot %d: not reserved (error %lu); a stray access"
                                " there would read host memory\n",
                        m + 1, (unsigned long)GetLastError());
            }
        }
        fprintf(stderr, "  Above-RAM slots: %d/%d reserved, none mapped\n",
                slots_ok, XBOX_NUM_MIRRORS);
    }

    /* Guest address space above the slots, for titles that ask for a specific
     * high address. RECOMP_EXT_VMA; a no-op without it. Straight after the
     * slots, while a fixed host address is still likely to be free. */
#ifndef _WIN32
    if (g_span_base && getenv("RECOMP_EXT_VMA")) {
        uint64_t top = (uint64_t)g_memory_size * (1u + XBOX_NUM_MIRRORS);
        if (top < GUEST_VMEM_TOP &&
            !w32_release_reserved_region((void *)((uintptr_t)g_memory_base + top),
                                         GUEST_VMEM_TOP - top))
            fprintf(stderr, "  EXT_VMA carve is outside an owned reserved span\n");
    }
#endif
    guest_vmem_init(g_memory_offset, g_memory_size,
                    (uint64_t)g_memory_size * (1u + XBOX_NUM_MIRRORS),
#ifdef _WIN32
                    g_placeholder_span);
#else
                    0);
#endif

    /*
     * Tiled / write-combined aperture at 0xF0000000.
     *
     * The NV2A exposes physical RAM a second time here and titles render
     * through it. Wreckless's first surface write goes to guest 0xF1954000 --
     * the tiled alias of physical 0x01954000, already inside our RAM -- and
     * faulted because nothing was mapped there.
     *
     * A view of the same section rather than fresh storage: the title writes a
     * surface through the tiled address and reads it back through the normal
     * one, so the two have to be the same bytes. That is the whole reason the
     * RAM lives in a file mapping.
     */
    {
        uintptr_t tiled_native = XBOX_TILED_BASE + g_memory_offset;
        size_t tiled_size = xbox_TiledApertureSize();
        /* A view of the CONTIGUOUS window, not of RAM.
         *
         * On hardware all three -- physical P, 0x80000000+P and 0xF0000000+P
         * -- are one and the same memory. Here they cannot be: the XBE image
         * is loaded at its own VA in the RAM mapping, so aliasing the
         * contiguous window onto RAM would drop a title's pinned physical
         * pools on top of its own code (Halo pins 3.4 MB at 0x61000, which is
         * inside its image). The contiguous window therefore has separate
         * storage, and the question becomes which of the two the tiled
         * aperture should be a view of.
         *
         * It is the contiguous one. A tiled address is a GPU surface address
         * by construction, and GPU surfaces come from
         * MmAllocateContiguousMemory -- so the pairing that has to hold is
         * tiled to contiguous. Against RAM instead, Half-Life 2's loader wrote
         * every decoded video frame through 0xF1C63000 while D3D sampled the
         * texture at 0x81C63000, and the sampler read zeros: 1.8 billion black
         * pixels rasterised, perfectly, from an empty texture.
         */
        if (tiled_size > XBOX_CONTIG_SIZE)
            tiled_size = XBOX_CONTIG_SIZE;
        BOOL tiled_slot_ready = TRUE;
#ifndef _WIN32
        if (g_span_base)
            tiled_slot_ready = w32_release_reserved_region((void *)tiled_native, tiled_size);
#endif
        g_tiled_view = g_contig_mapping && tiled_slot_ready
            ? MapViewOfFileEx(
                g_contig_mapping,
                FILE_MAP_ALL_ACCESS,
                0, 0,
                tiled_size,
                (LPVOID)tiled_native)
            : NULL;
        if (g_tiled_view) {
            /* Prove the alias rather than assert it. Everything the title
             * renders goes through this window and is read back through the
             * physical address, so if the two are not the same bytes the GPU
             * sees empty buffers and the screen stays black -- with nothing
             * anywhere to say why. One write and one read turns that into a
             * startup line. */
            {
                volatile uint32_t *via_tiled =
                    (volatile uint32_t *)((uintptr_t)(XBOX_TILED_BASE + 0x1000)
                                          + g_memory_offset);
                volatile uint32_t *via_contig =
                    (volatile uint32_t *)((uintptr_t)(XBOX_CONTIG_BASE + 0x1000)
                                          + g_memory_offset);
                uint32_t saved = *via_contig;

                *via_tiled = 0xA5C30F17u;
                if (*via_contig != 0xA5C30F17u)
                    fprintf(stderr, "  WARNING: tiled aperture does NOT alias"
                            " the contiguous window (wrote A5C30F17, read"
                            " %08X) -- the GPU will sample empty textures\n",
                            *via_contig);
                else
                    fprintf(stderr, "  Tiled aperture alias verified"
                            " (tiled 0x%08X == contiguous 0x%08X)\n",
                            XBOX_TILED_BASE, XBOX_CONTIG_BASE);
                *via_contig = saved;
            }
            fprintf(stderr, "  Tiled aperture: %u MB at Xbox VA 0x%08X"
                    " (aliases the contiguous window)\n",
                    (unsigned)(g_memory_size / (1024 * 1024)),
                    XBOX_TILED_BASE);
        } else {
            fprintf(stderr, "  WARNING: tiled aperture at 0x%08X failed"
                    " (error %lu); rendering writes will fault\n",
                    XBOX_TILED_BASE, (unsigned long)GetLastError());
        }
    }

    xbox_WatchInit();
#ifndef _WIN32
    /* Dynamic aliases use free slots and refuse foreign mappings. Exclude
     * their arena from the otherwise reserved 32-bit guest address space. */
    if (g_span_base && !w32_release_reserved_region(
            (void *)((uintptr_t)XBOX_IOMAP_START + g_memory_offset),
            XBOX_IOMAP_END - XBOX_IOMAP_START)) {
        xbox_MemoryLayoutShutdown();
        return FALSE;
    }
#endif
    AcquireSRWLockExclusive(&g_iomap_lock);
    g_iomap_available = 1;
    ReleaseSRWLockExclusive(&g_iomap_lock);
    /* Finish reserving guest VA before the executor can allocate host graphics
     * resources. Otherwise those allocations can occupy the released upper
     * range between its carve-out and guest_vmem_init's fixed reservation. */
    if (g_nv2a_memory) xbox_Nv2aAckStart();
    fprintf(stderr, "xbox_MemoryLayoutInit: complete\n");
    return TRUE;
}

void xbox_MemoryLayoutShutdown(void)
{
    /* Stop new aliases and remove every owned view before waiting on workers
     * or closing their backing sections. */
    AcquireSRWLockExclusive(&g_iomap_lock);
    g_iomap_available = 0;
    for (int i = 0; i < XBOX_IOMAP_MAX; i++) {
        if (g_iomaps[i].view) UnmapViewOfFile(g_iomaps[i].view);
        free(g_iomaps[i].page_protect);
        memset(&g_iomaps[i], 0, sizeof g_iomaps[i]);
    }
    ReleaseSRWLockExclusive(&g_iomap_lock);

    /* The acknowledgement thread runs the pushbuffer executor and the
     * renderer, and reads guest memory throughout: stop it before releasing
     * anything. A frame on a slow device (a software Vulkan driver) can take
     * longer than a second, and releasing the memory under a thread still
     * inside one crashed the process on its way out. If it does not stop at
     * all, leave the memory mapped -- a leak at exit, not a fault. */
    if (g_nv2a_ack_thread) {
        DWORD waited;
        InterlockedExchange(&g_nv2a_ack_stop, 1);
        xbox_nv2a_wake_publish(&g_nv2a_wake);
        waited = WaitForSingleObject(g_nv2a_ack_thread, 30000);
        CloseHandle(g_nv2a_ack_thread);
        g_nv2a_ack_thread = NULL;
        if (waited != WAIT_OBJECT_0) {
            fprintf(stderr, "xbox_MemoryLayoutShutdown: the NV2A thread did not stop;"
                            " guest memory stays mapped\n");
            return;
        }
    }
    xbox_worker_stack_reset(0);
    if (g_kernel_memory && g_kernel_memory_owned) {
        VirtualFree(g_kernel_memory, 0, MEM_RELEASE);
    }
    g_kernel_memory = NULL;
    g_kernel_memory_owned = 0;
    if (g_ac97_veh) { RemoveVectoredExceptionHandler(g_ac97_veh); g_ac97_veh = NULL; }
    g_ac97_page = NULL;
    g_apu_mmio_trapped = 0;
    g_mcpx_regs = NULL;
    if (g_nv2a_memory) {
        UnmapViewOfFile(g_nv2a_memory);
        g_nv2a_memory = NULL;
    }
    if (g_nv2a_mapping) { CloseHandle(g_nv2a_mapping); g_nv2a_mapping = NULL; }
    /* Give back the slot reservations taken without a placeholder span. */
    for (int m = 0; m < XBOX_NUM_MIRRORS; m++) {
        if (g_gap_reserved[m]) {
            VirtualFree(g_gap_reserved[m], 0, MEM_RELEASE);
            g_gap_reserved[m] = NULL;
        }
    }
    /* Unmap base view */
    if (g_memory_base) {
#ifdef _WIN32
        if (g_placeholder_span)
            s_unmap_view_of_file2(GetCurrentProcess(), g_memory_base, MEM_PRESERVE_PLACEHOLDER);
        else
#endif
            UnmapViewOfFile(g_memory_base);
        g_memory_base = NULL;
        g_memory_size = 0;
    }
    /* The apertures. Left mapped, a second init cannot place them: the first
     * run still owns 0x80000000, 0xFD000000, 0xFE800000, 0xFF000000 and the
     * tiled alias, and every one of those comes back as "failed" while init
     * still returns TRUE because they are best-effort. The result is a layout
     * that looks initialised and has no device apertures at all. */
    if (g_tiled_view) {
        UnmapViewOfFile(g_tiled_view);
        g_tiled_view = NULL;
    }
    if (g_contig_memory) {
#ifdef _WIN32
        if (g_contig_is_view && g_placeholder_span)
            s_unmap_view_of_file2(GetCurrentProcess(), g_contig_memory, MEM_PRESERVE_PLACEHOLDER);
        else
#endif
        if (g_contig_is_view)
            UnmapViewOfFile(g_contig_memory);
        else
            VirtualFree(g_contig_memory, 0, MEM_RELEASE);
        g_contig_memory = NULL;
    }
    if (g_contig_mapping) { CloseHandle(g_contig_mapping); g_contig_mapping = NULL; }
    if (g_mcpx_memory) {
        UnmapViewOfFile(g_mcpx_memory);
        g_mcpx_memory = NULL;
    }
    if (g_mcpx_mapping) { CloseHandle(g_mcpx_mapping); g_mcpx_mapping = NULL; }
    if (g_flash_memory) {
        UnmapViewOfFile(g_flash_memory);
        g_flash_memory = NULL;
    }
    if (g_flash_mapping) { CloseHandle(g_flash_mapping); g_flash_mapping = NULL; }

    /* Close file mapping handle */
    if (g_mapping_handle) {
        CloseHandle(g_mapping_handle);
        g_mapping_handle = NULL;
    }

    guest_vmem_shutdown();

    /* Whatever is left of the base+slots reservation. The views carved out
     * of it are already unmapped above; this releases the range itself. */
    if (g_span_base) {
#ifdef _WIN32
        if (g_placeholder_span) {
            if (!VirtualFree(g_span_base, g_span_size, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS))
                fprintf(stderr, "  Placeholder coalesce failed (error %lu)\n", GetLastError());
            if (!VirtualFree(g_span_base, 0, MEM_RELEASE))
                fprintf(stderr, "  Placeholder release failed (error %lu)\n", GetLastError());
        } else {
            VirtualFree(g_span_base, 0, MEM_RELEASE);
        }
#else
        if (!w32_release_reservation(g_span_reservation_id))
            fprintf(stderr, "  POSIX reservation fragment cleanup failed\n");
#endif
        g_span_base = NULL;
        g_span_size = 0;
#ifndef _WIN32
        g_span_reservation_id = 0;
#endif
#ifdef _WIN32
        g_placeholder_span = 0;
#endif
    }
    xbox_worker_stack_reset(0);
    g_xbox_stack_base = g_xbox_stack_size = 0;
    g_xbox_kernel_data_base = 0;
    g_thread_stack_default=0;
    g_esp = 0;
    xbox_allocators_reset();
    xbox_kernel_set_thunk_address(0, 0);
    fprintf(stderr, "xbox_MemoryLayoutShutdown: released\n");
}

/* Bump allocator for pure address-space reservations, above RAM.
 *
 * A MEM_RESERVE costs no memory on real hardware -- it takes address space out
 * of a 4 GB range, not pages out of the 64 MB the console has -- so titles
 * reserve far more than exists and commit a fraction. Satisfying that out of
 * the RAM heap does not work: Half-Life 2 asks for 128 MB and then 200 MB, and
 * clamping those to what the heap can back left it sub-allocating across a
 * range it believed it owned, walking past the top of RAM and aliasing low
 * memory.
 *
 * So reservations come from the mapped space *above* RAM instead. Those pages
 * are already backed and distinct, and a commit inside one is a no-op because
 * it is real memory already. The ordinary heap can also grow above RAM when
 * the mapping is extended, so both allocators must exclude exact ownership
 * spans from the other; a high-water mark includes unissued alignment gaps.
 *
 * Returns 0 when the mapping is no larger than RAM -- the default for titles
 * that never call xbox_SetMapSize -- which leaves the old behaviour untouched.
 *
 * ponytail: a bump allocator with no free. A reservation is address space, the
 * range is large, and a title that reserves and releases repeatedly would need
 * a real allocator; none has yet.
 */
static uint32_t g_reserve_next;
#define XBOX_RESERVE_MAX_ALLOCS 65536
/* Reservations remain owned after the bridge's release/decommit no-ops.
 * Sorted append-only spans also keep DMA from treating skipped heap blocks
 * or alignment padding as above-RAM reservations. */
static struct { uint32_t addr, size; } g_reserve_allocs[XBOX_RESERVE_MAX_ALLOCS];
static int g_reserve_alloc_count;
static RECOMP_TLS uint32_t t_reserve_begin, t_reserve_end;

BOOL xbox_IsXboxAddress(uintptr_t address)
{
    return (address >= XBOX_BASE_ADDRESS &&
            address < XBOX_BASE_ADDRESS + g_memory_size);
}

void *xbox_GetMemoryBase(void)
{
    return g_memory_base;
}

ptrdiff_t xbox_GetMemoryOffset(void)
{
    return g_memory_offset;
}

/* ── Dynamic heap allocator ────────────────────────────────
 *
 * Simple bump allocator for MmAllocateContiguousMemory and similar.
 * Returns Xbox VAs within the mapped region so MEM32() works correctly.
 * No free support (bump-only for now).
 */
static uint32_t g_heap_next;

static int g_heap_alloc_count = 0;

/* Block table backing xbox_HeapFree. A bump pointer alone never reclaims,
 * which is fine for a title that allocates once and fatal for a debug build
 * that churns. Flat array rather than an intrusive list: allocations come back
 * in bump order, so index order is address order and coalescing is a
 * neighbour check. */
#define XBOX_HEAP_MAX_BLOCKS 65536
static struct { uint32_t addr; uint32_t size; uint8_t free; }
    g_heap_blocks[XBOX_HEAP_MAX_BLOCKS];
static int g_heap_block_count = 0;

/* Spawned threads receive separate heap-backed guest stacks. Recompiled
 * code accesses them through guest MEM macros, like the main stack. */
uint32_t xbox_HeapAlloc(uint32_t size, uint32_t alignment);

struct owned_guest_stack {
    uint32_t base,end;
    int worker;
    struct owned_guest_stack *next;
};
static struct owned_guest_stack *g_guest_stacks;

/* A TIB and TLS block for a newly spawned guest thread.
 *
 * A TIB is per-thread on the console and was per-process here: one address,
 * 0x1000, for everyone. Two things live in it that must not be shared. fs:[0]
 * is the SEH chain head, so two threads unwinding at once walk each other's
 * frames. fs:[4] points at the image's TLS block, whose slot 0 is the CRT's
 * per-thread data -- errno, the locale, and the bookkeeping _lock() uses to
 * decide who owns which lock.
 *
 * Half-Life 2 deadlocked on the last of those: two threads inside _lock(),
 * each holding the CRT lock the other was waiting for, because "which thread
 * am I" was a single shared answer.
 *
 * The new block is a copy of the template the loader built, so a thread starts
 * with the image's initialised thread-local data rather than zeros, and its
 * own per-thread structure behind slot 0.
 */
uint32_t xbox_AllocThreadTib(void)
{
    /* XBOX_VA is scoped to the loader; the same arithmetic, spelled here. */
    #define TIB_VA(va) ((void *)((uintptr_t)(va) + g_memory_offset))
    const uint32_t tib_size = XBOX_KPCR_SIZE;
    const uint32_t context_size = 0x200;
    uint32_t tib, block, thread_data, context, total;

    if (!g_tls_total)
        return 0;                    /* image has no TLS; nothing to copy */

    total = g_tls_total;
    tib = xbox_HeapAlloc(tib_size + total + g_tls_thread_size + context_size, 16);
    if (!tib)
        return 0;
    block       = tib + tib_size;
    thread_data = block + total;
    context = thread_data + g_tls_thread_size;

    /* Xbox FS addresses a full KPCR, not just an NT_TIB. In particular,
     * DpcRoutineActive is at +0x58; a 0x40-byte prefix put it inside the TLS
     * image below. Copy the prefix, then rebase its self/Prcb pointers to the
     * new KPCR. A new thread must not inherit the creator's active DPC,
     * raised IRQL or pointer to another KPCR's processor state. */
    memset(TIB_VA(tib), 0, tib_size);
    memcpy(TIB_VA(tib), TIB_VA(XBOX_TIB_MAIN), XBOX_KPCR_IRQL_OFFSET);
    memcpy(TIB_VA(block), TIB_VA(g_tls_template_va), total);
    memset(TIB_VA(thread_data), 0, g_tls_thread_size);
    /* XAPI's native thread bootstrap follows fs:[0x28]+0x28 to the TLS
     * block and initializes it. Sharing the loader's context lets workers
     * redirect or overwrite one another's TLS and stack frames. */
    memset(TIB_VA(context), 0, context_size);
    *(uint32_t *)TIB_VA(context + 0x28) = block;

    *(uint32_t *)TIB_VA(tib + 0x00) = 0xFFFFFFFFu;   /* own SEH chain    */
    *(uint32_t *)TIB_VA(block)      = thread_data;   /* slot 0           */
    *(uint32_t *)TIB_VA(tib + 0x04) = block + total; /* fs:[4], see above*/
    *(uint32_t *)TIB_VA(tib + 0x18) = tib;
    *(uint32_t *)TIB_VA(tib + 0x1C) = tib;             /* KPCR self       */
    *(uint32_t *)TIB_VA(tib + 0x20) = tib + XBOX_KPCR_PRCB_OFFSET;
    *(uint32_t *)TIB_VA(tib + 0x28) = context;
    if (getenv("RECOMP_THREAD_TLS_TRACE"))
        fprintf(stderr, "[THREAD_TLS] tib=%08X fs4=%08X context=%08X block=%08X slot0=%08X\n",
                tib, block+total, context, block, thread_data);

    return tib;
    #undef TIB_VA
}

static uint32_t xbox_alloc_guest_stack(uint32_t bytes,uint32_t alignment,int worker)
{
    struct owned_guest_stack *stack;
    uint32_t base,end;
    if (!g_memory_base || !bytes || bytes>g_memory_size) return 0;
    stack=malloc(sizeof(*stack));
    if (!stack) return 0;
    base=xbox_HeapAlloc(bytes,alignment);
    if (!base) { free(stack); return 0; }
    if ((uint64_t)base+bytes>UINT32_MAX) { xbox_HeapFree(base); free(stack); return 0; }
    end=base+bytes;
    stack->base=base; stack->end=end; stack->worker=worker;
    EnterCriticalSection(&g_allocator_lock);
    stack->next=g_guest_stacks; g_guest_stacks=stack;
    LeaveCriticalSection(&g_allocator_lock);
    return end;
}

uint32_t xbox_AllocThreadStackSized(uint32_t requested_bytes)
{
    uint64_t bytes=requested_bytes ? requested_bytes : g_thread_stack_default;
    uint32_t end;
    if (!g_thread_stack_default) return 0;
    if (bytes<s_thread_stack_minimum) bytes=s_thread_stack_minimum;
    bytes=(bytes+4095u)&~UINT64_C(4095);
    if (!bytes || bytes>UINT32_MAX) return 0;
    end=xbox_alloc_guest_stack((uint32_t)bytes,4096,1);
    return end ? end-16 : 0;
}

uint32_t xbox_AllocThreadStack(void)
{
    return xbox_AllocThreadStackSized(0);
}

static void xbox_free_guest_stack(uint32_t high,uint32_t low,int worker)
{
    struct owned_guest_stack **link,*stack=NULL;
    if (!high || !g_allocator_lock_initialized) return;
    EnterCriticalSection(&g_allocator_lock);
    for (link=&g_guest_stacks;*link;link=&(*link)->next) {
        if ((*link)->end==high && (*link)->worker==worker && (!low || (*link)->base==low)) {
            stack=*link; *link=stack->next; break;
        }
    }
    LeaveCriticalSection(&g_allocator_lock);
    if (stack) { xbox_HeapFree(stack->base); free(stack); }
}

void xbox_FreeThreadStack(uint32_t stack_top)
{
    if (stack_top && stack_top<=UINT32_MAX-16) xbox_free_guest_stack(stack_top+16,0,1);
}

/* Preserve the bridge's exact-size, high-address convention. Guard pages and
 * debugger placement are not emulated by this owned guest allocation. */
uint32_t xbox_AllocKernelStack(uint32_t bytes)
{
    return xbox_alloc_guest_stack(bytes,16,0);
}
void xbox_FreeKernelStack(uint32_t high,uint32_t low)
{
    if (low && high>low) xbox_free_guest_stack(high,low,0);
}

/* Callback ownership lives with the lease allocator, not a second bitset. */
BOOL xbox_worker_stack_bounds(uint32_t address, uint32_t *low, uint32_t *high);
BOOL xbox_GetStackBounds(uint32_t address, uint32_t *low_out, uint32_t *high_out)
{
    uint32_t low=0,high=0;
    if (low_out) *low_out=0;
    if (high_out) *high_out=0;
    if (g_xbox_stack_size && address>=g_xbox_stack_base &&
        (uint64_t)address<(uint64_t)g_xbox_stack_base+g_xbox_stack_size) {
        low=g_xbox_stack_base; high=low+g_xbox_stack_size;
    } else if (!xbox_worker_stack_bounds(address,&low,&high) && g_allocator_lock_initialized) {
        EnterCriticalSection(&g_allocator_lock);
        for (struct owned_guest_stack *stack=g_guest_stacks;stack;stack=stack->next) {
            if (address>=stack->base && address<stack->end) {
                low=stack->base; high=stack->end; break;
            }
        }
        LeaveCriticalSection(&g_allocator_lock);
    }
    if (!high) return FALSE;
    if (low_out) *low_out=low;
    if (high_out) *high_out=high;
    return TRUE;
}

/* Bump allocator over the contiguous window mapped at XBOX_CONTIG_BASE.
 *
 * MmAllocateContiguousMemory hands back physical memory, and on Xbox physical
 * page P is visible at 0x80000000 + P. Drivers rely on that being an exact
 * round trip: Xbox D3D writes its pushbuffer position to the NV2A as
 * `VA & 0x0FFFFFFF` and reads the GPU's position back as `GET | 0x80000000`,
 * then compares the two. That holds for any address in this window and for
 * nothing in the general heap, whose position depends on what the title
 * reserved first -- Half-Life 2 reserves 128 MB and then 200 MB before D3D
 * allocates its pushbuffer, which put the buffer at 0x15782000 and left the
 * engine comparing 0x857844C0 against it forever.
 *
 * Grows up from the base; XBOX_GPU_INSTANCE_DEFAULT is carved off the top by
 * the GPU-instance bridge, so the two do not meet until the window is full.
 * Freed blocks are reused in place. Unissued alignment and heap-skip gaps
 * remain available if the bump reaches the top of the window. */
/* Keep physical page zero outside allocator-issued spans. */
static uint32_t g_contig_next = XBOX_CONTIG_BASE + 0x1000u;

/* The table is sorted by offset and covers every span ever handed out, in
 * use or free; xbox_ContiguousRangeAllocated binary-searches it. Callers hold
 * g_allocator_lock. */
static void contig_insert(LONG at, uint32_t offset, uint32_t size, LONG in_use)
{
    memmove(&g_contig_allocs[at + 1], &g_contig_allocs[at],
            (size_t)(g_contig_alloc_count - at) * sizeof g_contig_allocs[0]);
    g_contig_allocs[at].offset = offset;
    g_contig_allocs[at].size = size;
    g_contig_allocs[at].in_use = in_use;
    InterlockedIncrement(&g_contig_alloc_count);
}

static void contig_remove(LONG at)
{
    memmove(&g_contig_allocs[at], &g_contig_allocs[at + 1],
            (size_t)(g_contig_alloc_count - at - 1) * sizeof g_contig_allocs[0]);
    InterlockedDecrement(&g_contig_alloc_count);
}

/* Find page-aligned space outside actual heap blocks, including freed blocks
 * that HeapAlloc may reuse. The heap's high-water mark also covers contiguous
 * allocations it skipped; treating that entire interval as heap ownership
 * made a scene reload unable to reuse its own freed graphics pages.
 * Both tables stay sorted and callers hold g_allocator_lock. */
static int contig_heap_gap(uint32_t lo, uint64_t hi, uint32_t size,
                           uint32_t alignment, uint32_t *start)
{
    uint64_t candidate = ((uint64_t)lo + alignment - 1) &
                         ~((uint64_t)alignment - 1);
    for (int i = 0; i < g_heap_block_count; ++i) {
        uint64_t begin = g_heap_blocks[i].addr;
        uint64_t end = begin + g_heap_blocks[i].size;
        if (end <= candidate) continue;
        if (candidate + size <= begin) break;
        candidate = (end + alignment - 1) & ~((uint64_t)alignment - 1);
    }
    if (candidate + size > hi) return 0;
    *start = (uint32_t)candidate;
    return 1;
}

uint32_t xbox_ReserveAlloc(uint32_t size, uint32_t align)
{
    uint32_t base, next;
    uint64_t limit = g_memory_size;
    if (g_memory_size <= g_xbox_total_ram || !size || g_xbox_total_ram > UINT32_MAX)
        return 0;
    if (!align) align = 4096;
    if (align & (align - 1)) return 0;
    /* Both the returned base and the next bump are 32-bit guest addresses. */
    if (limit > UINT32_MAX) limit = UINT32_MAX;
    EnterCriticalSection(&g_allocator_lock);
    next = g_reserve_next ? g_reserve_next : (uint32_t)g_xbox_total_ram;
    if (next < heap_runtime_floor()) next = heap_runtime_floor();
    if (g_reserve_alloc_count >= XBOX_RESERVE_MAX_ALLOCS ||
        !contig_heap_gap(next, limit, size, align, &base)) {
        LeaveCriticalSection(&g_allocator_lock);
        return 0;
    }
    g_reserve_allocs[g_reserve_alloc_count].addr = base;
    g_reserve_allocs[g_reserve_alloc_count].size = size;
    ++g_reserve_alloc_count;
    g_reserve_next = base + size;
    LeaveCriticalSection(&g_allocator_lock);
    return base;
}

int xbox_ReserveRangeAllocated(uint32_t va)
{
    int lo = 0, hi, result = 0;
    if ((size_t)va < g_xbox_total_ram) return 0;
    xbox_allocator_cache_sync();
    /* Only positive coverage is cached: these spans never change backing or
     * lose ownership. A miss can become allocated on the next call. */
    if (va >= t_reserve_begin && va < t_reserve_end) return 1;
    if (!g_allocator_lock_initialized) return 0;
    EnterCriticalSection(&g_allocator_lock);
    hi = g_reserve_alloc_count;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (g_reserve_allocs[mid].addr <= va) lo = mid + 1;
        else hi = mid;
    }
    if (lo) {
        uint32_t begin = g_reserve_allocs[lo - 1].addr;
        uint32_t end = begin + g_reserve_allocs[lo - 1].size;
        result = va >= begin && va < end;
        if (result) { t_reserve_begin = begin; t_reserve_end = end; }
    }
    LeaveCriticalSection(&g_allocator_lock);
    return result;
}

/* The image and callback pool are permanent low-address ownership. */
static uint32_t heap_runtime_floor(void)
{
    uint32_t floor = g_xbox_image_hi > XBOX_HEAP_BASE ? g_xbox_image_hi : XBOX_HEAP_BASE;
    if (g_xbox_worker_stack_base && XBOX_WORKER_STACK_END > floor)
        floor = XBOX_WORKER_STACK_END;
    return floor;
}

/* Find the next ordinary heap address outside the sorted union of permanent
 * contiguous and reservation ownership. A skip can land in the other table,
 * so walk them together, not as two independent passes. Caller holds lock. */
static uint64_t heap_unowned_start(uint32_t lo, uint32_t size, uint32_t alignment)
{
    uint32_t floor = heap_runtime_floor();
    if (lo < floor) lo = floor;
    uint64_t candidate = ((uint64_t)lo + alignment - 1) &
                         ~((uint64_t)alignment - 1);
    LONG contig = 0;
    int reserve = 0;
    while (contig < g_contig_alloc_count || reserve < g_reserve_alloc_count) {
        uint64_t begin, end;
        if (reserve == g_reserve_alloc_count ||
            (contig < g_contig_alloc_count &&
             g_contig_allocs[contig].offset <= g_reserve_allocs[reserve].addr)) {
            begin = g_contig_allocs[contig].offset;
            end = begin + g_contig_allocs[contig++].size;
        } else {
            begin = g_reserve_allocs[reserve].addr;
            end = begin + g_reserve_allocs[reserve++].size;
        }
        if (end <= candidate) continue;
        if (candidate + size <= begin) break;
        candidate = (end + alignment - 1) & ~((uint64_t)alignment - 1);
    }
    return candidate;
}

uint32_t xbox_ContiguousAllocRange(uint32_t size, uint32_t alignment,
                                    uint32_t low, uint32_t high)
{
    uint32_t result, start;
    uint32_t limit = XBOX_CONTIG_SIZE - XBOX_GPU_INSTANCE_DEFAULT;
    uint32_t floor = low < 0x1000u ? 0x1000u : low;
    if (low > high) return 0;
    if ((uint64_t)high + 1 < limit) limit = high + 1;
    if (floor >= limit) return 0;
    LONG insertion;

    /* The kernel allocates physical pages, not byte-sized fragments. XDK
     * DirectSound keeps its silent samples in the remainder of a small
     * allocation's page.
     * Publishing only the requested bytes made the APU resolve that tail
     * through ordinary RAM instead of the contiguous window. */
    if (!size || size > UINT32_MAX - 0xFFFu)
        return 0;
    size = (size + 0xFFFu) & ~0xFFFu;

    if (alignment < 4096) alignment = 4096;
    if (alignment & (alignment - 1)) return 0;
    EnterCriticalSection(&g_allocator_lock);
    /* Reuse the lowest fitting free extent, splitting around the aligned
     * requested interval. Free coalesces adjacent spans. */
    for (LONG i = 0; i < g_contig_alloc_count; ++i) {
        uint32_t offset = g_contig_allocs[i].offset;
        uint32_t span = g_contig_allocs[i].size;
        uint32_t head, tail;
        if (g_contig_allocs[i].in_use || span < size) continue;
        uint32_t begin = offset > floor ? offset : floor;
        uint32_t end = offset + span < limit ? offset + span : limit;
        if (!contig_heap_gap(begin, end, size, alignment, &start))
            continue;
        head = start - offset;
        tail = offset + span - (start + size);
        if (g_contig_alloc_count + (head ? 1 : 0) + (tail ? 1 : 0) > XBOX_CONTIG_MAX_ALLOCS)
            break;
        if (head) {
            g_contig_allocs[i].size = head;             /* stays free */
            contig_insert(++i, start, size, 1);
        } else {
            g_contig_allocs[i].size = size;
            InterlockedExchange(&g_contig_allocs[i].in_use, 1);
        }
        if (tail)
            contig_insert(i + 1, start + size, tail, 0);
        result = XBOX_CONTIG_BASE + start;
        {
            /* Freed pages keep any protection the title gave them
             * (MmSetAddressProtect): writable again before the zeroing. */
            DWORD old;
            VirtualProtect((void *)((uintptr_t)result + g_memory_offset), size,
                           PAGE_READWRITE, &old);
        }
        memset((void *)((uintptr_t)result + g_memory_offset), 0, size);
        if (getenv("RECOMP_CONTIG_TRACE"))
            fprintf(stderr, "[CONTIG_REUSE] address=%08X size=%u extent=%u\n",
                    result, size, span);
        LeaveCriticalSection(&g_allocator_lock);
        return result;
    }
    /* Low RAM and the contiguous window have separate host backing but share
     * physical address numbers. Never claim pages already used by the heap:
     * bus masters would otherwise switch a live heap buffer to unrelated
     * contiguous storage, breaking audio DMA reads.
     * Keep freed heap addresses reserved too, since HeapAlloc reuses them. */
    insertion = g_contig_alloc_count;
    uint32_t next = g_contig_next - XBOX_CONTIG_BASE;
    if (next < floor) next = floor;
    if (!contig_heap_gap(next, limit, size, alignment, &start)) {
        uint32_t lo = floor;
        /* Recover unissued holes without claiming alignment gaps for DMA.
         * Issued spans (even freed ones) keep their permanent backing and are
         * handled by the reuse pass above. */
        for (insertion = 0; insertion <= g_contig_alloc_count; ++insertion) {
            uint32_t hi = insertion < g_contig_alloc_count
                ? g_contig_allocs[insertion].offset : limit;
            if (hi > limit) hi = limit;
            if (contig_heap_gap(lo, hi, size, alignment, &start)) break;
            if (insertion < g_contig_alloc_count) {
                uint32_t end = g_contig_allocs[insertion].offset + g_contig_allocs[insertion].size;
                if (end > lo) lo = end;
            }
        }
    }
    if (insertion > g_contig_alloc_count) {
        fprintf(stderr, "  [CONTIG] arena exhausted (%u requested, %u of %u used; aligned=%08X heap_next=%08X alignment=%u esp=%08X)\n",
                size, g_contig_next - XBOX_CONTIG_BASE,
                (unsigned)XBOX_CONTIG_SIZE, g_contig_next, g_heap_next, alignment, g_esp);
        fflush(stderr);
        LeaveCriticalSection(&g_allocator_lock);
        return 0;
    }
    if (g_contig_alloc_count >= XBOX_CONTIG_MAX_ALLOCS) {
        fprintf(stderr, "  [CONTIG] allocation table full\n");
        LeaveCriticalSection(&g_allocator_lock);
        return 0;
    }

    result = XBOX_CONTIG_BASE + start;
    if (result + size > g_contig_next) g_contig_next = result + size;
    memset((void *)((uintptr_t)result + g_memory_offset), 0, size);
    contig_insert(insertion, start, size, 1);
    if (getenv("RECOMP_CONTIG_TRACE"))
        fprintf(stderr, "[CONTIG_NEW] address=%08X size=%u esp=%08X ret=%08X\n", result, size,
                g_esp, *(const uint32_t *)((uintptr_t)g_esp + g_memory_offset));
    LeaveCriticalSection(&g_allocator_lock);
    return result;
}

uint32_t xbox_ContiguousAlloc(uint32_t size, uint32_t alignment)
{
    return xbox_ContiguousAllocRange(size, alignment, 0, UINT32_MAX);
}

/* How much of the window has been handed out.
 *
 * Lets a caller holding a physical address decide whether it names contiguous
 * memory this runtime allocated. The pushbuffer executor needs exactly that:
 * a surface offset is physical, and only the window makes it addressable. */
/* Returns 0 when the address is not a block this arena handed out, so the
 * caller can try the general heap. */
int xbox_ContiguousFree(uint32_t xbox_va)
{
    /* Titles pass either the physical address or its cached/uncached alias. */
    uint32_t offset = xbox_va & 0x1FFFFFFFu;
    int found = 0;
    if (!xbox_va || offset >= XBOX_CONTIG_SIZE) return 0;
    EnterCriticalSection(&g_allocator_lock);
    for (LONG i = 0; i < g_contig_alloc_count; ++i) {
        if (g_contig_allocs[i].offset == offset && g_contig_allocs[i].in_use) {
            found = 1;
            InterlockedExchange(&g_contig_allocs[i].in_use, 0);
            if (getenv("RECOMP_CONTIG_TRACE"))
                fprintf(stderr, "[CONTIG_FREE] address=%08X span=%u\n",
                    xbox_va, g_contig_allocs[i].size);
            /* Coalesce with free neighbours that touch it. */
            if (i + 1 < g_contig_alloc_count && !g_contig_allocs[i + 1].in_use &&
                g_contig_allocs[i].offset + g_contig_allocs[i].size ==
                    g_contig_allocs[i + 1].offset) {
                g_contig_allocs[i].size += g_contig_allocs[i + 1].size;
                contig_remove(i + 1);
            }
            if (i > 0 && !g_contig_allocs[i - 1].in_use &&
                g_contig_allocs[i - 1].offset + g_contig_allocs[i - 1].size ==
                    g_contig_allocs[i].offset) {
                g_contig_allocs[i - 1].size += g_contig_allocs[i].size;
                contig_remove(i);
            }
            break;
        }
    }
    LeaveCriticalSection(&g_allocator_lock);
    return found;
}

/* Size of the in-use block that starts at addr (MmQueryAllocationSize,
 * XPhysicalSize), 0 if this arena did not hand it out. */
uint32_t xbox_ContiguousBlockSize(uint32_t xbox_va)
{
    uint32_t offset = xbox_va & 0x1FFFFFFFu, r = 0;
    if (!xbox_va || offset >= XBOX_CONTIG_SIZE) return 0;
    EnterCriticalSection(&g_allocator_lock);
    for (LONG i = 0; i < g_contig_alloc_count; ++i)
        if (g_contig_allocs[i].offset == offset && g_contig_allocs[i].in_use) {
            r = g_contig_allocs[i].size;
            break;
        }
    LeaveCriticalSection(&g_allocator_lock);
    return r;
}

/* NT release/decommit remains opt-in. Ordinary heap blocks are always split
 * on reuse, independently of this switch. */
int xbox_HeapReclaimEnabled(void)
{
    static int enabled = -1;
    if (enabled < 0) enabled = getenv("RECOMP_HEAP_RECLAIM") != NULL;
    return enabled;
}

/* Only positive coverage is permanent. Alignment gaps and ordinary RAM are
 * not contiguous allocations, and a miss can become positive on the next
 * allocation. Keep this small hint local to each DMA thread. The allocation
 * table resets only while execution is quiesced. A generation invalidates
 * hints lazily on every host thread when it next accesses a new layout. */
#define XBOX_CONTIG_RANGE_CACHE_SIZE 32
typedef struct { uint32_t begin, end; } XBOX_CONTIG_RANGE;
static RECOMP_TLS XBOX_CONTIG_RANGE t_contig_ranges[XBOX_CONTIG_RANGE_CACHE_SIZE];
static RECOMP_TLS unsigned t_contig_range_last;

static int contig_range_lookup(uint32_t physical_offset, uint64_t end,
                                uint32_t *range_begin, uint32_t *range_end)
{
    LONG lo = 0, hi, i;
    uint64_t covered;
    int result = 0;

    if (!g_allocator_lock_initialized)   /* no layout yet: nothing allocated */
        return 0;
    /* The table is split and coalesced in place; read it under the lock. */
    EnterCriticalSection(&g_allocator_lock);
    hi = g_contig_alloc_count;
    while (lo < hi) {
        LONG mid = lo + (hi - lo) / 2;
        if (g_contig_allocs[mid].offset <= physical_offset)
            lo = mid + 1;
        else
            hi = mid;
    }
    /* Freed spans count. Freeing does not move a page; it still holds
     * what the title last wrote there, and the span is only ever reused in
     * place. A title can draw a loading screen from a back buffer that D3D has
     * just released: with freed spans excluded the GPU read that physical
     * address from low RAM instead -- the title's own image -- and showed
     * the code bytes as colour static. A range may run on through adjacent
     * spans. */
    if (lo) {
        i = lo - 1;
        covered = (uint64_t)g_contig_allocs[i].offset + g_contig_allocs[i].size;
        while (covered < end && i + 1 < g_contig_alloc_count &&
               g_contig_allocs[i + 1].offset == covered) {
            ++i;
            covered += g_contig_allocs[i].size;
        }
        result = physical_offset >= g_contig_allocs[lo - 1].offset && end <= covered;
        if (result) {
            *range_begin = g_contig_allocs[lo - 1].offset;
            *range_end = (uint32_t)covered;
        }
    }
    LeaveCriticalSection(&g_allocator_lock);
    return result;
}

int xbox_ContiguousRangeAllocated(uint32_t physical_offset, uint32_t size)
{
    uint64_t end = (uint64_t)physical_offset + (size ? size : 1u);
    XBOX_CONTIG_RANGE *range;
    unsigned slot;
    uint32_t begin, covered;
    /* Physical offsets are not guest aliases. Validate before consulting a
     * hint, with a wide end so uint32 wrapping cannot turn a miss into a hit. */
    if (physical_offset >= XBOX_CONTIG_SIZE || end > XBOX_CONTIG_SIZE)
        return 0;
    xbox_allocator_cache_sync();
    range = &t_contig_ranges[t_contig_range_last];
    if (physical_offset >= range->begin && end <= range->end)
        return 1;
    slot = ((physical_offset >> 12) ^ (physical_offset >> 17)) &
           (XBOX_CONTIG_RANGE_CACHE_SIZE - 1);
    range = &t_contig_ranges[slot];
    if (physical_offset >= range->begin && end <= range->end) {
        t_contig_range_last = slot;
        return 1;
    }
    if (!contig_range_lookup(physical_offset, end, &begin, &covered))
        return 0;
    /* Copy only the exact continuous span proved while holding the lock.
     * Free, reuse, and table memmoves cannot revoke that positive coverage. */
    range->begin = begin;
    range->end = covered;
    t_contig_range_last = slot;
    return 1;
}


/* RECOMP_HEAP_WATCH=<hex address>: report heap blocks handed out over it. */
static void heap_watch(const char *how, uint32_t addr, uint32_t size)
{
    static long watch = -2;
    if (watch == -2) {
        const char *e = getenv("RECOMP_HEAP_WATCH");
        watch = e ? (long)strtoul(e, NULL, 16) : -1;
    }
    if (watch >= 0 && (uint32_t)watch >= addr && (uint32_t)watch < addr + size)
        fprintf(stderr, "[HEAP_WATCH] %s %08X..%08X esp=%08X ret=%08X\n", how, addr,
                addr + size, g_esp, *(const uint32_t *)((uintptr_t)g_esp + g_memory_offset));
}

/* Keep the heap ownership table sorted, including alignment fragments.
 * Caller holds g_allocator_lock and has checked the required table slots. */
static void heap_insert(int at, uint32_t addr, uint32_t size, int is_free)
{
    memmove(&g_heap_blocks[at + 1], &g_heap_blocks[at],
            (size_t)(g_heap_block_count - at) * sizeof g_heap_blocks[0]);
    g_heap_blocks[at].addr = addr;
    g_heap_blocks[at].size = size;
    g_heap_blocks[at].free = is_free;
    ++g_heap_block_count;
}

uint32_t xbox_HeapAlloc(uint32_t size, uint32_t alignment)
{
    uint32_t result;
    uint64_t candidate;

    if (alignment < 4) alignment = 4;
    if (alignment & (alignment - 1)) return 0;
    EnterCriticalSection(&g_allocator_lock);
    if (g_heap_next < heap_runtime_floor()) g_heap_next = heap_runtime_floor();
    if (size >= 16u * 1024u * 1024u) {
        static unsigned large_reports;
        if (large_reports++ < 24) {
            fprintf(stderr, "[HEAP_LARGE] size=%08X alignment=%u esp=%08X heap_next=%08X", size, alignment, g_esp, g_heap_next);
            if ((uint64_t)g_esp + 128u <= g_memory_size) {
                const uint32_t *stack = (const uint32_t *)((uintptr_t)g_esp + g_memory_offset);
                for (unsigned i = 0; i < 32; ++i)
                    if (stack[i] >= g_xbox_code_lo && stack[i] < g_xbox_code_hi)
                        fprintf(stderr, " sp+%u=%08X", i*4u, stack[i]);
            }
            fprintf(stderr, "\n");
#ifdef _WIN32
            if (large_reports == 1 && getenv("RECOMP_HEAP_LARGE_BREAK")) DebugBreak();
#endif
        }
    }

    /* Enforce minimum allocation size.
     * The Xbox D3D8 code sometimes computes resource sizes from GPU
     * capabilities that return 0 (since we don't have real NV2A hardware),
     * resulting in zero-size allocations. With a bump allocator, these all
     * return the same address, causing overlapping structures. Enforce a
     * minimum of 16 bytes so each allocation gets its own memory. */
    if (size < 16) size = 16;

    /* Reuse a freed block first. Without this the heap only ever grows: Halo's
     * debug build allocates and releases heavily through init, exhausted all
     * 48 MB in 4,726 allocations, and its second D3D CreateDevice then failed
     * with E_OUTOFMEMORY -- which the title reports by clearing
     * global_d3d_device, so the rasterizer asserts and startup stops. */
    for (int i = 0; i < g_heap_block_count; i++) {
        uint32_t addr, span, head, tail;
        int extra;
        if (!g_heap_blocks[i].free || g_heap_blocks[i].size < size) {
            continue;
        }
        addr = g_heap_blocks[i].addr;
        span = g_heap_blocks[i].size;
        uint32_t floor = heap_runtime_floor();
        candidate = ((uint64_t)(addr > floor ? addr : floor) + alignment - 1u) &
                    ~((uint64_t)alignment - 1u);
        if (candidate + size > (uint64_t)addr + span) {
            continue;
        }
        result = (uint32_t)candidate;
        head = result - addr;
        tail = span - head - size;
        extra = (head != 0) + (tail != 0);
        if (g_heap_block_count + extra > XBOX_HEAP_MAX_BLOCKS) {
            /* A full metadata table must not reject a usable aligned block.
             * If only one slot remains, retain the head and absorb the tail;
             * with no head, consuming the whole span requires no new slot. */
            if (head && g_heap_block_count == XBOX_HEAP_MAX_BLOCKS)
                continue;
            tail = 0;
        }
        /* A small persistent allocation must not pin an entire freed model
         * buffer. Preserve both unused ends, including an unaligned prefix,
         * so later requests can reuse and eventually coalesce them. */
        if (head) {
            g_heap_blocks[i].size = head;
            heap_insert(++i, result, span - head - tail, 0);
        } else {
            g_heap_blocks[i].size = span - tail;
            g_heap_blocks[i].free = 0;
        }
        if (tail) {
            g_heap_blocks[i].size = size;
            heap_insert(i + 1, result + size, tail, 1);
        }
        memset((void *)((uintptr_t)result + g_memory_offset), 0, size);
        heap_watch("reuse", result, size);
        LeaveCriticalSection(&g_allocator_lock);
        return result;
    }

    /* Reciprocal ownership rule: a new heap block must not use physical
     * pages already owned by the independently backed contiguous window.
     * Freed spans stay owned: bus masters still resolve them to the window
     * (see xbox_ContiguousRangeAllocated). Above-RAM guest reservations must
     * also stay intact when the ordinary heap grows into the extended map. */
    candidate = heap_unowned_start(g_heap_next, size, alignment);
    if (candidate + size > XBOX_HEAP_TOP || candidate + size > UINT32_MAX) {
        fprintf(stderr, "xbox_HeapAlloc: out of memory (requested %u, used %u/%u)\n",
                size, g_heap_next - XBOX_HEAP_BASE,
                (unsigned)(XBOX_HEAP_TOP - XBOX_HEAP_BASE));
        /* Who ate the heap? Group live blocks by size -- an exhausted heap is
         * nearly always one request size repeated, and the count names it. */
        {
            static int dumped = 0;
            static struct { uint32_t size; int n; } hist[256];
            if (!dumped) {
                int used = 0;
                dumped = 1;
                for (int i = 0; i < g_heap_block_count; i++) {
                    int j = 0;
                    if (g_heap_blocks[i].free || !g_heap_blocks[i].size) continue;
                    while (j < used && hist[j].size != g_heap_blocks[i].size) j++;
                    if (j == used) {
                        if (used == 256) continue;   /* ponytail: 256 distinct sizes is plenty */
                        hist[used].size = g_heap_blocks[i].size;
                        hist[used++].n = 0;
                    }
                    hist[j].n++;
                }
                for (int j = 0; j < used; j++) {
                    if ((uint64_t)hist[j].n * hist[j].size < 1024 * 1024) continue;
                    fprintf(stderr, "  [HEAP] %d live blocks of %u bytes (%u KB)\n",
                            hist[j].n, hist[j].size,
                            (unsigned)((uint64_t)hist[j].n * hist[j].size / 1024));
                }
                fflush(stderr);
            }
        }
        LeaveCriticalSection(&g_allocator_lock);
        return 0;
    }
    result = (uint32_t)candidate;

    /* Exact physical ownership depends on recording every heap block. */
    if (g_heap_block_count >= XBOX_HEAP_MAX_BLOCKS) {
        fprintf(stderr, "xbox_HeapAlloc: allocation table full\n");
        LeaveCriticalSection(&g_allocator_lock);
        return 0;
    }
    g_heap_next = result + size;

    /* Zero-fill the allocated block (Xbox memory is always zeroed) */
    memset((void *)((uintptr_t)result + g_memory_offset), 0, size);

    if (g_heap_block_count < XBOX_HEAP_MAX_BLOCKS) {
        g_heap_blocks[g_heap_block_count].addr = result;
        g_heap_blocks[g_heap_block_count].size = size;
        g_heap_blocks[g_heap_block_count].free = 0;
        g_heap_block_count++;
    }

    g_heap_alloc_count++;
    heap_watch("new", result, size);
    /* Rate-limited: a debug title makes thousands of these and the log is a
     * diagnostic, not a transaction record. */
    if (g_heap_alloc_count <= 32 || (g_heap_alloc_count % 512) == 0) {
        fprintf(stderr, "  [HEAP] #%d: size=%u align=%u → 0x%08X..0x%08X (used %u/%u)\n",
                g_heap_alloc_count, size, alignment, result, result + size,
                g_heap_next - XBOX_HEAP_BASE,
                (unsigned)(XBOX_HEAP_TOP - XBOX_HEAP_BASE));
        fflush(stderr);
    }

    LeaveCriticalSection(&g_allocator_lock);
    return result;
}

/* How big is the block at this guest address?
 *
 * MmQueryAllocationSize and ExQueryPoolBlockSize both ask this, and both used
 * to answer 0 -- ExQueryPoolBlockSize by returning a literal, and
 * MmQueryAllocationSize by having no bridge at all. The host cannot answer it:
 * VirtualQuery on the translated address reports the size of the whole 64 MB
 * guest mapping, which is a worse answer than none. The block table already
 * has the real one, and it is the same table xbox_HeapFree matches against.
 *
 * Interior addresses count: a title that asks about a pointer it has walked
 * forward is asking about the block that contains it. Returns 0 for an address
 * this heap never handed out, which is what "not one of mine" has to look like.
 */
uint32_t xbox_HeapBlockSize(uint32_t xbox_va)
{
    int i;

    if (!xbox_va)
        return 0;
    EnterCriticalSection(&g_allocator_lock);
    for (i = 0; i < g_heap_block_count; i++) {
        if (g_heap_blocks[i].free)
            continue;
        if (xbox_va >= g_heap_blocks[i].addr &&
            xbox_va <  g_heap_blocks[i].addr + g_heap_blocks[i].size) {
            uint32_t remaining = g_heap_blocks[i].size -
                                 (xbox_va - g_heap_blocks[i].addr);
            LeaveCriticalSection(&g_allocator_lock);
            return remaining;
        }
    }
    LeaveCriticalSection(&g_allocator_lock);
    return 0;
}

void xbox_HeapFree(uint32_t xbox_va)
{
    static int frees = 0, matched = 0;

    if (!xbox_va) {
        return;
    }
    EnterCriticalSection(&g_allocator_lock);
    frees++;
    if (frees <= 8) {
        fprintf(stderr, "  [HEAP] free #%d va=0x%08X blocks=%d\n",
                frees, xbox_va, g_heap_block_count);
        fflush(stderr);
    }
    for (int i = 0; i < g_heap_block_count; i++) {
        if (g_heap_blocks[i].addr != xbox_va || g_heap_blocks[i].free) {
            continue;
        }
        g_heap_blocks[i].free = 1;
        if (++matched % 512 == 0) {
            fprintf(stderr, "  [HEAP] frees=%d matched=%d blocks=%d\n",
                    frees, matched, g_heap_block_count);
            fflush(stderr);
        }

        /* Coalesce with neighbours. Blocks are recorded in bump order, so
         * index order is address order and adjacency is a simple end==start
         * test. Keeps large contiguous requests satisfiable after a lot of
         * small churn. */
        if (i + 1 < g_heap_block_count && g_heap_blocks[i + 1].free &&
            g_heap_blocks[i].addr + g_heap_blocks[i].size == g_heap_blocks[i + 1].addr) {
            g_heap_blocks[i].size += g_heap_blocks[i + 1].size;
            memmove(&g_heap_blocks[i + 1], &g_heap_blocks[i + 2],
                    (g_heap_block_count - i - 2) * sizeof g_heap_blocks[0]);
            g_heap_block_count--;
        }
        if (i > 0 && g_heap_blocks[i - 1].free &&
            g_heap_blocks[i - 1].addr + g_heap_blocks[i - 1].size == g_heap_blocks[i].addr) {
            g_heap_blocks[i - 1].size += g_heap_blocks[i].size;
            memmove(&g_heap_blocks[i], &g_heap_blocks[i + 1],
                    (g_heap_block_count - i - 1) * sizeof g_heap_blocks[0]);
            g_heap_block_count--;
        }
        LeaveCriticalSection(&g_allocator_lock);
        return;
    }
    LeaveCriticalSection(&g_allocator_lock);
}

HANDLE xbox_GetMappingHandle(void)
{
    return g_mapping_handle;
}

/* Startup/quiesced teardown only; no guest execution may retain old storage. */
static uint64_t s_allocator_generation;
static RECOMP_TLS uint64_t t_allocator_generation;
static void xbox_allocators_reset(void)
{
    g_heap_next = XBOX_HEAP_BASE;
    g_heap_block_count = g_heap_alloc_count = 0;
    /* Reset is startup/quiesced, after guest users have stopped. */
    while (g_guest_stacks) {
        struct owned_guest_stack *stack=g_guest_stacks;
        g_guest_stacks=stack->next; free(stack);
    }
    g_reserve_next = 0;
    g_reserve_alloc_count = 0;
    g_contig_next = XBOX_CONTIG_BASE + 0x1000u;
    g_contig_alloc_count = 0;
    ++s_allocator_generation;
}

static void xbox_allocator_cache_sync(void)
{
    if (t_allocator_generation == s_allocator_generation) return;
    memset(t_contig_ranges, 0, sizeof t_contig_ranges);
    t_contig_range_last = 0;
    t_reserve_begin = t_reserve_end = 0;
    t_allocator_generation = s_allocator_generation;
}
