/*
 * The kernel bridge.
 *
 * A title does not call the kernel by name. Its indirect calls land on a
 * thunk table that xbox_kernel_bridge_init() has rewritten to synthetic VAs,
 * and kernel_thunk_dispatch turns each of those into a bridge_* function.
 * That is the path the runtime actually executes, and it is easy to leave
 * untested: bridge_* functions are static and read guest CPU state rather
 * than taking arguments, so they cannot be called directly.
 *
 * They are reachable all the same. recomp_lookup_kernel is not static: given
 * a buffer standing in for guest memory it selects the slot and hands back
 * the dispatcher. tests/kernel_directory uses the same seam for the directory
 * ABI; this one covers kernel memory ordinals.
 *
 * Checked here with ordinal 173, MmGetPhysicalAddress. The minimal XBE fixture
 * initializes the real runtime memory map, so the contiguous alias at
 * 0x80001000 resolves to physical 0x1000.
 */
/* kernel.h brings the NT type vocabulary: <windows.h> on Windows, the
 * shim in platform/xbox_winnt.h elsewhere. Nothing below is
 * platform-specific. */
#include "kernel.h"
#include "kernel_guest_io.h"
#include "recomp_icall_feedback.h"
#include "xbox_memory_layout.h"   /* RECOMP_TLS */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SCRATCH_SP 0x30000u
typedef void (*recomp_func_t)(void);
extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;
extern RECOMP_TLS uint32_t g_ebx, g_esi, g_edi;
extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);

/* Provided by the generated title; a regression harness has no title, and a
 * static archive resolves only what gets pulled in. Nothing here calls a
 * guest function. */
static uint8_t *g_guest_mem;
static uint32_t g_complete_entry;
static uint32_t g_dispatch_mode;
static uint32_t g_start_order[8];
static uint32_t g_start_count;
static uint32_t g_nested_preserved;
static uint32_t g_start_action;
static uint32_t g_start_complete_entry;
static uint32_t g_start_packet_entry;
static uint32_t g_start_enqueue_irp;
static uint32_t g_start_enqueue_key_va;
static uint32_t g_start_completed_and_freed;
static uint32_t g_sync_pending_irp;
static uint32_t g_sync_complete_entry;
static HANDLE g_sync_dispatch_entered;
static int g_sync_event_header_expected;
static int g_sync_event_header_ok = 1;
static uint32_t g_sync_event_header_checks;
static uint32_t call_fast_slot(uint8_t *mem, uint32_t entry_va,
                               uint32_t ecx, uint32_t edx);

#define TEST_DISPATCH_VA 0x45080u
#define TEST_STARTIO_VA  0x45084u

static void test_dispatch_callback(void)
{
    uint32_t *sp = (uint32_t *)(g_guest_mem + g_esp);
    uint32_t irp_va = sp[2];
    XBOX_GUEST_IRP *irp = (XBOX_GUEST_IRP *)(g_guest_mem + irp_va);
    recomp_func_t complete;

    if (g_sync_event_header_expected) {
        uint32_t event_va = irp->user_event;
        XBOX_GUEST_DISPATCHER_HEADER *header = event_va ?
            (XBOX_GUEST_DISPATCHER_HEADER *)(g_guest_mem + event_va) : NULL;
        if (!header || header->type != 0 || header->absolute != 0 ||
            header->size != 4 || header->inserted != 0 ||
            header->signal_state != 0 ||
            header->wait_list_head[0] != event_va + 8 ||
            header->wait_list_head[1] != event_va + 8)
            g_sync_event_header_ok = 0;
        ++g_sync_event_header_checks;
    }

    irp->io_status.status = g_dispatch_mode == 1 ? 0x00000103u :
                            g_dispatch_mode == 2 ? 0xC0000001u :
                            g_dispatch_mode == 3 ? 0x80000005u : 0;
    irp->io_status.information = g_dispatch_mode == 2 ? 9 :
                                  g_dispatch_mode == 3 ? 13 : 7;
    /* Mode 2 returns success with an IOSB error; mode 3 returns the warning
     * STATUS_BUFFER_OVERFLOW. Xbox ordinal 84 returns the dispatch status on
     * immediate completion but copies IOSB.Information for either status. */
    g_eax = g_dispatch_mode == 2 ? 0 : irp->io_status.status;
    if (g_dispatch_mode == 1 && g_sync_dispatch_entered) {
        g_sync_pending_irp = irp_va;
        SetEvent(g_sync_dispatch_entered);
    } else if (g_dispatch_mode != 1) {
        uint32_t result = g_eax;
        g_ecx = irp_va;
        g_edx = 0;
        g_esp -= 4; /* kernel thunk dispatch consumes its dummy call return */
        *(uint32_t *)(g_guest_mem + g_esp) = 0;
        complete = recomp_lookup_kernel(*(uint32_t *)(g_guest_mem + g_complete_entry));
        complete();
        g_nested_preserved = g_eax == 0 && g_esp == SCRATCH_SP - 12;
        g_eax = result;
    }
    g_esp += 12; /* stdcall dispatch routine consumed return + two arguments */
}

static DWORD WINAPI complete_pending_sync_irp(LPVOID parameter)
{
    (void)parameter;
    if (WaitForSingleObject(g_sync_dispatch_entered, 2000) != WAIT_OBJECT_0)
        return 1;
    Sleep(10); /* let dispatch return STATUS_PENDING before completion */
    XBOX_GUEST_IRP *irp = (XBOX_GUEST_IRP *)(g_guest_mem + g_sync_pending_irp);
    irp->io_status.status = 0;
    irp->io_status.information = 13;
    (void)call_fast_slot(g_guest_mem, g_sync_complete_entry,
                         g_sync_pending_irp, 0);
    return 0;
}

static void test_start_io_callback(void)
{
    uint32_t *sp = (uint32_t *)(g_guest_mem + g_esp);
    uint32_t device_va = sp[1];
    uint32_t irp_va = sp[2];
    XBOX_GUEST_IRP *irp = (XBOX_GUEST_IRP *)(g_guest_mem + irp_va);
    if (g_start_count < sizeof(g_start_order) / sizeof(g_start_order[0]))
        g_start_order[g_start_count++] = irp->original_file_object;
    if (g_start_action) {
        recomp_func_t complete, start_packet;
        uint32_t saved_esp = g_esp;
        g_ecx = irp_va; g_edx = 0; g_esp -= 4;
        *(uint32_t *)(g_guest_mem + g_esp) = 0;
        complete = recomp_lookup_kernel(*(uint32_t *)(g_guest_mem +
                                      g_start_complete_entry));
        complete();
        g_start_completed_and_freed = xbox_HeapBlockSize(irp_va) == 0;

        g_esp -= 16;
        *(uint32_t *)(g_guest_mem + g_esp) = 0;
        *(uint32_t *)(g_guest_mem + g_esp + 4) = device_va;
        *(uint32_t *)(g_guest_mem + g_esp + 8) = g_start_enqueue_irp;
        *(uint32_t *)(g_guest_mem + g_esp + 12) = g_start_enqueue_key_va;
        start_packet = recomp_lookup_kernel(*(uint32_t *)(g_guest_mem +
                                          g_start_packet_entry));
        start_packet();
        g_esp = saved_esp;
        g_start_action = 0;
    }
    /* Simulate a callback clobbering volatile and callee-saved CPU state. */
    g_eax = 0xE0E0E0E0u; g_ecx = 0xC1C1C1C1u; g_edx = 0xD2D2D2D2u;
    g_ebx = 0xB3B3B3B3u; g_esi = 0x51515151u; g_edi = 0xD1D1D1D1u;
    g_esp += 12;
}

#define TEST_UNWIND_VA 0x45098u
static unsigned unwind_calls;
static uint32_t unwind_frame,unwind_flags;
static void test_unwind_callback(void)
{
    uint32_t *sp=(uint32_t *)(g_guest_mem+g_esp);
    unwind_calls++; unwind_frame=sp[2];
    unwind_flags=*(uint32_t *)(g_guest_mem+sp[1]+4);
    g_esp+=4; /* cdecl return; caller owns the four arguments */
}
#define TEST_THREAD_VA 0x45088u
static DWORD thread_id;
static uint32_t thread_context[2], thread_stack, thread_tib;
static unsigned thread_context_count;
static uint32_t thread_stack_probe;
static int thread_has_bounds;
static void test_thread_callback(void)
{
    thread_id = GetCurrentThreadId();
    thread_context[0] = *(uint32_t *)(g_guest_mem + g_esp + 4);
    thread_context[1] = thread_context_count==2 ? *(uint32_t *)(g_guest_mem + g_esp + 8) : 0;
    thread_stack = g_esp;
    thread_stack_probe=xbox_HeapBlockSize(g_esp-1024*1024);
    thread_has_bounds=xbox_GetStackBounds(g_esp,NULL,NULL);
    thread_tib = g_fs_base;
    g_ebx = 0xBAD;
    g_esp += 4 + 4*thread_context_count; /* translated stdcall return */
}

recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va)
{
    if (xbox_va == TEST_UNWIND_VA) return test_unwind_callback;
    if (xbox_va == TEST_THREAD_VA) return test_thread_callback;
    if (xbox_va == TEST_DISPATCH_VA) return test_dispatch_callback;
    if (xbox_va == TEST_STARTIO_VA) return test_start_io_callback;
    return NULL;
}
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

/* The seam, plus the guest CPU state the dispatcher reads and writes. */
extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);
extern RECOMP_TLS uint32_t g_eax, g_esp;
extern RECOMP_TLS uint32_t g_ecx, g_edx, g_ebx, g_esi, g_edi;
extern ptrdiff_t g_xbox_mem_offset;

static int failures;

static int all_zero(const uint8_t *bytes, size_t size)
{
    for (size_t i = 0; i < size; i++)
        if (bytes[i] != 0) return 0;
    return 1;
}

static int all_value(const uint8_t *bytes, size_t size, uint8_t value)
{
    for (size_t i = 0; i < size; i++)
        if (bytes[i] != value) return 0;
    return 1;
}

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-58s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

/* Guest-side helpers for the checks after ordinal 173. */
#define THUNK_SLOTS 26

/* Calls the bridge in the thunk entry at entry_va with nargs stdcall arguments
 * and returns EAX. The lookup happens here, on every call: recomp_lookup_kernel
 * hands back one shared dispatcher and records the slot as a side effect, so a
 * function looked up earlier would run whichever slot was looked up last. */
static uint32_t call_slot(uint8_t *mem, uint32_t entry_va, uint32_t nargs,
                          const uint32_t *args)
{
    uint32_t *sp = (uint32_t *)(mem + SCRATCH_SP);
    recomp_func_t fn = recomp_lookup_kernel(*(uint32_t *)(mem + entry_va));
    uint32_t i;

    sp[0] = 0xBEEF0001u;                  /* guest return address */
    for (i = 0; i < nargs; i++)
        sp[1 + i] = args[i];
    g_esp = SCRATCH_SP;
    g_eax = 0xDEADBEEFu;
    fn();
    return g_eax;
}

static uint32_t call_fast_slot(uint8_t *mem, uint32_t entry_va,
                               uint32_t ecx, uint32_t edx)
{
    recomp_func_t fn = recomp_lookup_kernel(*(uint32_t *)(mem + entry_va));
    g_ecx = ecx; g_edx = edx; g_esp = SCRATCH_SP - 4; g_eax = 0xDEADBEEFu;
    *(uint32_t *)(mem + g_esp) = 0xBEEF0001u;
    fn();
    return g_eax;
}

/* A guest ANSI_STRING at at, its text at buf. */
static void put_ansi(uint8_t *mem, uint32_t at, uint32_t buf, const char *s)
{
    uint16_t len = (uint16_t)strlen(s);
    *(uint16_t *)(mem + at) = len;
    *(uint16_t *)(mem + at + 2) = (uint16_t)(len + 1);
    *(uint32_t *)(mem + at + 4) = buf;
    memcpy(mem + buf, s, len + 1);
}

/* A guest OBJECT_ATTRIBUTES at oa naming s. Layout: Root, ObjectName, Attributes. */
static void put_oa(uint8_t *mem, uint32_t oa, uint32_t name, uint32_t buf, const char *s)
{
    put_ansi(mem, name, buf, s);
    *(uint32_t *)(mem + oa) = 0;
    *(uint32_t *)(mem + oa + 4) = name;
    *(uint32_t *)(mem + oa + 8) = 0x40;
}

/* NtQuerySymbolicLinkObject on handle; the target lands in out on success. */
static uint32_t query_link(uint8_t *mem, uint32_t query, uint32_t handle,
                           char *out, size_t out_size)
{
    uint32_t a[3], status;

    *(uint16_t *)(mem + 0x40400) = 0;      /* ANSI_STRING: Length */
    *(uint16_t *)(mem + 0x40402) = 128;    /* MaximumLength */
    *(uint32_t *)(mem + 0x40404) = 0x40420;
    a[0] = handle; a[1] = 0x40400; a[2] = 0x40410;
    status = call_slot(mem, query, 3, a);
    out[0] = '\0';
    if (status == 0)
        snprintf(out, out_size, "%s", (char *)(mem + 0x40420));
    return status;
}

static volatile LONG native_calls;
static PVOID native_context;
static DWORD native_id;
static volatile LONG native_system_calls;
static PXBOX_START_ROUTINE native_system_start;
static PVOID native_system_context;
static HANDLE native_ready;
static int native_terminate;
static VOID __stdcall native_start(PVOID context)
{
    native_context=context; native_id=GetCurrentThreadId();
    InterlockedIncrement(&native_calls);
    if (native_ready) SetEvent(native_ready);
    if (native_terminate) xbox_PsTerminateSystemThread((NTSTATUS)0xC0000123u);
}
static VOID __stdcall native_system(PXBOX_START_ROUTINE start,PVOID context)
{
    native_system_start=start; native_system_context=context;
    InterlockedIncrement(&native_system_calls);
    start(context);
}
static DWORD WINAPI try_guest_lock(LPVOID lock)
{
    return xbox_RtlTryEnterCriticalSection((PRTL_CRITICAL_SECTION)lock);
}
static unsigned override_calls;
static void test_bridge_override(void)
{
    uint32_t *sp=(uint32_t *)(g_guest_mem+g_esp);
    override_calls++;
    *(uint32_t *)(g_guest_mem+sp[2])=sp[0]^sp[1];
    g_eax=0x1234;
}
static void test_bridge_override_replacement(void)
{
    test_bridge_override(); g_eax=0x5678;
}
static void test_fast_bridge_override(void) { g_eax=g_ecx^g_edx; }
int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "volume-buffer-boundary")) {
        union { XBOX_FILE_FS_SIZE_INFORMATION info; unsigned char bytes[64]; } buffer;
        XBOX_IO_STATUS_BLOCK ios;
        for (ULONG n = 0; n < sizeof(buffer.info); n++) {
            memset(&buffer, 0xa5, sizeof(buffer));
            ios.Status = STATUS_SUCCESS; ios.Information = 99;
            NTSTATUS result = xbox_NtQueryVolumeInformationFile(NULL, &ios,
                &buffer, n, XboxFileFsSizeInformation);
            check(result == (NTSTATUS)0xC0000004 && ios.Status == result && !ios.Information,
                  "short volume buffer reports length mismatch", NULL);
            for (unsigned i = 0; i < sizeof(buffer); i++)
                if (buffer.bytes[i] != 0xa5) { check(0, "short volume buffer is unchanged", NULL); break; }
        }
        memset(&buffer, 0xa5, sizeof(buffer));
        check(xbox_NtQueryVolumeInformationFile(NULL, &ios, &buffer,
              sizeof(buffer.info), XboxFileFsSizeInformation) == STATUS_SUCCESS &&
              ios.Information == sizeof(buffer.info), "exact volume buffer succeeds", NULL);
        for (unsigned i = sizeof(buffer.info); i < sizeof(buffer); i++)
            if (buffer.bytes[i] != 0xa5) { check(0, "exact volume buffer preserves canary", NULL); break; }
        return failures ? 1 : 0;
    }

    if (argc > 1 && !strcmp(argv[1], "irp-packet-boundary")) {
        extern int xbox_IoInitializeIrpGuest(uint32_t, PVOID, USHORT, CCHAR);
        unsigned char packet[512], original[512];
        memset(packet, 0xa5, sizeof(packet));
        memcpy(original, packet, sizeof(packet));
        check(!xbox_IoInitializeIrpGuest(UINT32_MAX - 255u, packet, 512, 1),
              "full packet crossing guest address end is rejected", NULL);
        check(!memcmp(packet, original, sizeof(packet)),
              "rejected packet remains unchanged", NULL);
        check(xbox_IoInitializeIrpGuest(UINT32_MAX - 511u, packet, 512, 1),
              "packet ending at guest address end is accepted", NULL);
        return failures ? 1 : 0;
    }

    /* This fixture owns fixed raw scratch addresses below the export page. */
    if (!xbox_ConfigureKernelData(0x00740000u)) return 90;

    if (argc == 2 && !strcmp(argv[1],"firmware-default")) {
        xbox_HalReturnToFirmware(37);
        fprintf(stderr,"FIRMWARE_RETURNED\n");
        return 99;
    }
    if (argc==2 && !strncmp(argv[1],"native-thread-",14)) {
        const char *mode=argv[1]; int context=37;
        HANDLE thread=(HANDLE)(uintptr_t)0xDEAD; ULONG id=123;
        NTSTATUS status;
        if (!strcmp(mode,"native-thread-invalid")) {
            status=xbox_PsCreateSystemThreadEx(&thread,0,0,0,&id,NULL,&context,FALSE,FALSE,NULL);
            check(status==STATUS_INVALID_PARAMETER && !thread && !id,"invalid native start clears outputs",NULL);
            check(xbox_PsCreateSystemThread(NULL,&id,native_start,&context,FALSE)==STATUS_INVALID_PARAMETER,
                  "NULL native output handle is rejected",NULL);
            return failures?1:0;
        }
        if (!strcmp(mode,"native-thread-unsupported")) {
            for (unsigned i=0;i<3;i++) {
                thread=(HANDLE)(uintptr_t)0xDEAD; id=123;
                status=xbox_PsCreateSystemThreadEx(&thread,i==0?1:0,0,i==1?1:0,&id,native_start,&context,FALSE,i==2,NULL);
                check(status==STATUS_NOT_SUPPORTED && !thread && !id,"unsupported native setup fails without stale outputs",NULL);
            }
            check(!native_calls,"unsupported setup never runs native callback",NULL);
            return failures?1:0;
        }
        int suspended=!strcmp(mode,"native-thread-suspended"),custom=!strcmp(mode,"native-thread-system");
        native_terminate=!strcmp(mode,"native-thread-terminate");
        native_ready=CreateEventA(NULL,TRUE,FALSE,NULL);
        if (!strcmp(mode,"native-thread-simple"))
            status=xbox_PsCreateSystemThread(&thread,&id,native_start,&context,FALSE);
        else
            status=xbox_PsCreateSystemThreadEx(&thread,0,0,0,&id,native_start,&context,suspended,FALSE,custom?native_system:NULL);
        check(status==0 && thread!=NULL,"native callback thread is created",NULL);
        check(xbox_resolve_ordinal(254)==(ULONG_PTR)xbox_PsCreateSystemThread &&
              xbox_resolve_ordinal(255)==(ULONG_PTR)xbox_PsCreateSystemThreadEx,
              "both native thread exports resolve",NULL);
        if (status==0 && thread) {
            if (suspended) {
                check(WaitForSingleObject(native_ready,50)==WAIT_TIMEOUT,"suspended native callback has not executed",NULL);
                check(ResumeThread(thread)!=UINT32_MAX,"native callback resumes",NULL);
            }
            check(WaitForSingleObject(thread,5000)==WAIT_OBJECT_0,"native thread completes",NULL);
            DWORD exit_code=0;
            check(GetExitCodeThread(thread,&exit_code) && exit_code==(native_terminate?0xC0000123u:0),
                  "native completion/termination status is observable",NULL);
            check(native_calls==1 && native_context==&context && native_id==id && id!=GetCurrentThreadId(),
                  "native start receives context and matching independent thread ID",NULL);
            check(custom ? native_system_calls==1 && native_system_start==native_start && native_system_context==&context : !native_system_calls,
                  "optional system routine receives the start callback and context",NULL);
            CloseHandle(thread);
        }
        CloseHandle(native_ready); native_ready=NULL;
        return failures?1:0;
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    uint32_t unconfigured_base = 1, unconfigured_count = 1;
    xbox_kernel_get_thunk_address(&unconfigured_base, &unconfigured_count);
    check(!unconfigured_base && !unconfigured_count,
          "unconfigured bridge has no title fallback", NULL);
    xbox_kernel_bridge_init(); /* Must not touch unmapped guest memory. */
    xbox_kernel_init();
    unsigned no_imports = 1;
    for (unsigned i = 0; i < XBOX_KERNEL_THUNK_TABLE_SIZE; ++i)
        no_imports &= xbox_kernel_thunk_table[i] == 0;
    check(no_imports, "no imports without an XBE", NULL);
    xbox_kernel_shutdown();


    const uint32_t THUNK_VA = 0x10000, STACK_VA = 0x20000;
    uint32_t device_for_io = 0;

    uint8_t *xbe = (uint8_t *)calloc(1, 0x1000);
    uint32_t xbe_word;
    if (xbe) {
        memcpy(xbe, "XBEH", 4);
        xbe_word = 0x00010000u; memcpy(xbe + 0x104, &xbe_word, 4); /* base */
        xbe_word = 0x1000u; memcpy(xbe + 0x108, &xbe_word, 4); /* header size */
        xbe_word = 0; memcpy(xbe + 0x11c, &xbe_word, 4); /* no sections */
        xbe_word = 0x00010120u; memcpy(xbe + 0x120, &xbe_word, 4); /* section table */
        xbe_word = 0x00010180u; memcpy(xbe + 0x118, &xbe_word, 4); /* certificate */
        xbe_word = 0;
        memcpy(xbe + 0x158, &xbe_word, 4); /* no image imports */
    }
    if (xbe) {
        xbe_word=1; memcpy(xbe+0x11c,&xbe_word,4);
        xbe_word=0x10200; memcpy(xbe+0x120,&xbe_word,4);
        xbe_word=4; memcpy(xbe+0x200,&xbe_word,4); /* executable */
        xbe_word=0x910000; memcpy(xbe+0x204,&xbe_word,4);
        xbe_word=16; memcpy(xbe+0x208,&xbe_word,4);
        BOOL loaded = xbox_MemoryLayoutInit(xbe, 0x1000);
        check(loaded, "synthetic high-code image loads", NULL);
        if (!loaded) { free(xbe); return 1; }
        check(g_xbox_code_lo==0x910000 && g_xbox_code_hi==0x910010,
              "code bounds come from the image",NULL);
#ifdef RECOMP_ICALL_FEEDBACK
        check(g_icall_fb_base==0x910000 && g_icall_fb_size==16,
              "loader configures feedback beyond the old 8 MiB window",NULL);
        RECOMP_ICALL_OBSERVE(0x91000F,RECOMP_ICALL_SEEN_UNRESOLVED);
        check(g_icall_seen[15]==RECOMP_ICALL_SEEN_UNRESOLVED,"high code target recorded",NULL);
#endif
        {
            int slots[XBOX_WORKER_STACK_COUNT];
            uint8_t *loaded = xbox_GetMemoryBase();
            memset(loaded+0x910000,0xA5,16);
            for (int i=0;i<XBOX_WORKER_STACK_COUNT;i++) {
                slots[i]=xbox_worker_stack_alloc();
                check(slots[i]>=0,"callback stack lease available",NULL);
                if (slots[i]>=0) {
                    uint32_t top=XBOX_WORKER_STACK_TOP(slots[i]);
                    uint32_t bottom=top+16-XBOX_WORKER_STACK_SIZE;
                    check(top>=g_xbox_image_hi && bottom>=g_xbox_image_hi,
                          "callback stacks follow loaded image",NULL);
                    memset(loaded+bottom,0x5A,XBOX_WORKER_STACK_SIZE);
                }
            }
            check(all_value(loaded+0x910000,16,0xA5),
                  "callback stack writes preserve image bytes",NULL);
            check(xbox_worker_stack_alloc()<0,"callback pool exhausts",NULL);
            for (int i=0;i<XBOX_WORKER_STACK_COUNT;i++) xbox_worker_stack_free(slots[i]);
        }
        xbox_MemoryLayoutShutdown();
        check(xbox_worker_stack_alloc()<0,"shutdown disables callback leases",NULL);
        xbe_word=0x1100000; memcpy(xbe+0x204,&xbe_word,4);
        loaded = xbox_MemoryLayoutInit(xbe, 0x1000);
        check(loaded, "image above conventional heap loads", NULL);
        if (!loaded) { free(xbe); return 1; }
        uint32_t heap=xbox_HeapAlloc(4096,4096);
        check(heap>=XBOX_WORKER_STACK_END,"heap excludes relocated callback pool",NULL);
        xbox_MemoryLayoutShutdown();
        xbe_word=0x3FFFFF0; memcpy(xbe+0x204,&xbe_word,4);
        check(!xbox_MemoryLayoutInit(xbe,0x1000),"image leaving no main-stack room is rejected",NULL);
        check(!xbox_GetMemoryBase(),"stack placement failure releases mappings",NULL);
        xbe_word=0x3FFEFF0; memcpy(xbe+0x204,&xbe_word,4);
        check(xbox_MemoryLayoutInit(xbe,0x1000),"image leaving exactly one main-stack page loads",NULL);
        check(xbox_worker_stack_alloc()<0,"insufficient room disables callback pool",NULL);
        check(!xbox_HeapAlloc(4096,4096),"heap cannot cover high image",NULL);
        xbox_MemoryLayoutShutdown();
        xbe_word=0; memcpy(xbe+0x11c,&xbe_word,4);
        xbe_word=0x10120; memcpy(xbe+0x120,&xbe_word,4);
    }
    if (xbe && argc == 2 && !strncmp(argv[1],"thread-",7)) {
        /* A valid empty TLS directory still provides per-thread XAPI slot 0. */
        xbe_word = 0x10300;
        memcpy(xbe+0x12c,&xbe_word,4);
    }
    check(xbe != NULL && xbox_MemoryLayoutInit(xbe, 0x1000),
          "minimal XBE fixture initializes guest memory and heap", NULL);
    check(!g_xbox_code_lo && !g_xbox_code_hi,"new image clears absent code bounds",NULL);
    check(XBOX_WORKER_STACK_BASE==XBOX_STACK_BASE+XBOX_STACK_SIZE,
          "new image replaces callback pool placement",NULL);
#ifdef RECOMP_ICALL_FEEDBACK
    check(!g_icall_fb_size && !g_icall_seen,"new image clears feedback window",NULL);
#endif
    free(xbe);
    uint8_t *mem = (uint8_t *)xbox_GetMemoryBase();
    g_guest_mem = mem;
    check(mem != NULL, "mapped guest memory available", NULL);
    if (!mem) {
        printf("\n%d failure(s); the rest needs guest memory.\n", failures);
        return 1;
    }

    if (argc==2 && !strcmp(argv[1],"bridge-override")) {
        static unsigned short map[512]; map[511]=246; map[246]=173;
        xbox_kernel_set_ordinal_remap(map,512);
        uint32_t args[3]={37,0x13579BDF,0x42000};
        check(xbox_kernel_set_bridge_override(246,test_bridge_override)==0,"register canonical function override",NULL);
        for (unsigned round=0;round<3;round++) {
            if (round==1) check(xbox_kernel_set_bridge_override(246,test_bridge_override_replacement)==0,"replace override",NULL);
            if (round==2) check(xbox_kernel_set_bridge_override(246,NULL)==0,"clear override",NULL);
            check(xbox_kernel_set_bridge_override(0,test_bridge_override)==-1 &&
                  xbox_kernel_set_bridge_override(16,test_bridge_override)==-1 &&
                  xbox_kernel_set_bridge_override(XBOX_KERNEL_THUNK_TABLE_SIZE,test_bridge_override)==-1 &&
                  xbox_kernel_set_bridge_override(UINT32_MAX,test_bridge_override)==-1,
                  "invalid/data ordinals reject without replacing valid policy",NULL);
            *(uint32_t *)(mem+THUNK_VA)=0x80000000u|511;
            xbox_kernel_set_thunk_address(THUNK_VA,1); xbox_kernel_init(); xbox_kernel_bridge_init();
            uint32_t result=call_slot(mem,THUNK_VA,3,args);
            check(g_esp==SCRATCH_SP+16,"override uses original argument cleanup exactly once",NULL);
            check(result==(round==0?0x1234u:round==1?0x5678u:(uint32_t)STATUS_NOT_SUPPORTED),"canonical remap selects replacement or restored default",NULL);
            check(*(uint32_t *)(mem+args[2])==(round<2?(args[0]^args[1]):0),"callback receives original guest arguments",NULL);
            check(xbox_resolve_ordinal(246)==(ULONG_PTR)xbox_ObReferenceObjectByHandle,"guest override leaves native lookup unchanged",NULL);
            xbox_kernel_shutdown();
        }
        check(override_calls==2,"only installed callbacks execute",NULL);
        check(xbox_kernel_set_bridge_override(160,test_fast_bridge_override)==0,"register fastcall bridge override",NULL);
        *(uint32_t *)(mem+THUNK_VA)=0x80000000u|160;
        xbox_kernel_set_thunk_address(THUNK_VA,1); xbox_kernel_init(); xbox_kernel_bridge_init();
        check(call_fast_slot(mem,THUNK_VA,0x11223344,0x55667788)==0x444444CC &&
              g_esp==SCRATCH_SP,"fastcall override receives register args with no stack cleanup",NULL);
        xbox_kernel_set_bridge_override(160,NULL); xbox_kernel_shutdown();
        xbox_kernel_set_ordinal_remap(NULL,0); xbox_MemoryLayoutShutdown(); return failures?1:0;
    }

    if (argc==2 && !strcmp(argv[1],"object-reference-default")) {
        *(uint32_t *)(mem+THUNK_VA)=0x80000000u|246;
        xbox_kernel_set_thunk_address(THUNK_VA,1); xbox_kernel_init(); xbox_kernel_bridge_init();
        uint32_t args[3]={37,XBOX_KERNEL_DATA_BASE+KDATA_THREAD_OBJ_TYPE,0x42000};
        *(uint32_t *)(mem+args[2])=0xDEADBEEF;
        uint32_t status=call_slot(mem,THUNK_VA,3,args);
        check(status==STATUS_NOT_SUPPORTED && !*(uint32_t *)(mem+args[2]),
              "shared default never fabricates an exited thread object",NULL);
        check(g_esp==SCRATCH_SP+16,"object reference keeps guest stdcall cleanup",NULL);
        args[0]=0;
        check(call_slot(mem,THUNK_VA,3,args)==(uint32_t)STATUS_INVALID_HANDLE && !*(uint32_t *)(mem+args[2]),
              "invalid reference handle clears output",NULL);
        args[0]=37; args[1]=0;
        check(call_slot(mem,THUNK_VA,3,args)==(uint32_t)STATUS_NOT_SUPPORTED && !*(uint32_t *)(mem+args[2]),
              "untyped references do not fabricate object pointers",NULL);
        args[2]=(uint32_t)xbox_GetMappedSize()-2;
        check(call_slot(mem,THUNK_VA,3,args)==(uint32_t)STATUS_INVALID_PARAMETER,
              "truncated reference output is rejected before host write",NULL);

        xbox_kernel_shutdown(); xbox_MemoryLayoutShutdown(); return failures?1:0;
    }

    if (argc==2 && !strncmp(argv[1],"unwind-",7)) {
        const char *mode=argv[1];
        uint32_t top=XBOX_STACK_TOP,owned=0,other=0,low=0,end=0,record=0,kernel_high=0;
        int lease=-1;
        int cross_target=!strcmp(mode,"unwind-cross-target"),cross_chain=!strcmp(mode,"unwind-cross-chain");
        int last=!strcmp(mode,"unwind-last-frame"),truncated=!strcmp(mode,"unwind-truncated");
        int low_space=!strcmp(mode,"unwind-low-space"),unowned=!strcmp(mode,"unwind-unowned");
        int cycle=!strcmp(mode,"unwind-cycle"),unknown=!strcmp(mode,"unwind-unknown");
        int truncated_args=!strcmp(mode,"unwind-truncated-arguments"),unreachable=!strcmp(mode,"unwind-unreachable-target");
        int provided=!strcmp(mode,"unwind-record") || !strcmp(mode,"unwind-record-low");
        int exit_walk=!strcmp(mode,"unwind-exit") || last;
        *(uint32_t *)(mem+THUNK_VA)=0x80000000u|169;
        *(uint32_t *)(mem+THUNK_VA+4)=0x80000000u|170;
        *(uint32_t *)(mem+THUNK_VA+8)=0x80000000u|312;
        xbox_kernel_set_thunk_address(THUNK_VA,3); xbox_kernel_init(); xbox_kernel_bridge_init();
        if (!strcmp(mode,"unwind-kernel")) {
            uint32_t create_args[2]={32768,0};
            kernel_high=call_slot(mem,THUNK_VA,2,create_args); top=kernel_high-16;
        }
        if (!strcmp(mode,"unwind-worker")) top=owned=xbox_AllocThreadStackSized(32768);
        if (!strcmp(mode,"unwind-callback")) { lease=xbox_worker_stack_alloc(); top=XBOX_WORKER_STACK_TOP(lease); }
        check(xbox_GetStackBounds(top,&low,&end),"selected unwind stack has owned bounds",NULL);
        uint32_t sp=end-0x200,first=end-0x100,target=exit_walk?0:end-0xE0;
        if (low_space || !strcmp(mode,"unwind-record-low")) sp=low+32;
        if (unowned) sp=SCRATCH_SP;
        if (truncated_args) sp=end-12;
        if (last) first=end-8;
        if (truncated) first=end-4;
        if (cross_target || cross_chain) other=xbox_AllocThreadStackSized(32768);
        if (cross_target) target=other+16-0x100;
        if (!truncated) {
            *(uint32_t *)(mem+first)=exit_walk?UINT32_MAX:target;
            *(uint32_t *)(mem+first+4)=unknown?0xDEAD0000u:TEST_UNWIND_VA;
        }
        if (cross_chain) *(uint32_t *)(mem+first)=other+16-0x100;
        if (cycle) *(uint32_t *)(mem+first)=first;
        if (target && !cross_target) {
            *(uint32_t *)(mem+target)=UINT32_MAX; *(uint32_t *)(mem+target+4)=TEST_UNWIND_VA;
        }
        if (!strcmp(mode,"unwind-exit") || unreachable) {
            uint32_t second=end-0x80;
            *(uint32_t *)(mem+first)=second;
            *(uint32_t *)(mem+second)=UINT32_MAX;
            *(uint32_t *)(mem+second+4)=TEST_UNWIND_VA;
        }
        if (provided) {
            record=xbox_HeapAlloc(0x50,4); memset(mem+record,0,0x50);
            *(uint32_t *)(mem+record)=0x11223344; *(uint32_t *)(mem+record+4)=0x100;
        }
        uint32_t canary=low_space?low-32:unowned?sp-32:0;
        if (canary) *(uint32_t *)(mem+canary)=0x13579BDFu;
        *(uint32_t *)(mem+g_fs_base)=first;
        uint32_t *args=(uint32_t *)(mem+sp);
        args[0]=0; args[1]=target; args[2]=0;
        if (!truncated_args) { args[3]=record; args[4]=0; }
        g_esp=sp; recomp_lookup_kernel(*(uint32_t *)(mem+THUNK_VA+8))();
        unsigned expected=(cross_target||truncated||truncated_args||low_space||unowned||unknown)?0:(!strcmp(mode,"unwind-exit")||unreachable)?2:1;
        uint32_t head=(cross_target||truncated||truncated_args||low_space||unowned||cycle||unknown)?first:
                      cross_chain?other+16-0x100:(exit_walk||unreachable)?UINT32_MAX:target;
        check(unwind_calls==expected,"only validated same-stack handlers execute",NULL);
        if (expected) check(unwind_flags==(provided?0x102u:exit_walk?6u:2u),"handler sees preserved unwind flags",NULL);
        check(*(uint32_t *)(mem+g_fs_base)==head,"SEH head reflects traversed frames without a fabricated target",NULL);
        check(g_esp==sp+20,"unwind preserves caller stdcall stack",NULL);
        if (canary) check(*(uint32_t *)(mem+canary)==0x13579BDFu,"rejected scratch never writes outside calling stack",NULL);
        if (record) { check(*(uint32_t *)(mem+record)==0x11223344,"provided exception record is preserved",NULL); xbox_HeapFree(record); }
        if (kernel_high) {
            uint32_t delete_args[2]={kernel_high,low};
            call_slot(mem,THUNK_VA+4,2,delete_args);
            check(!xbox_GetStackBounds(top,NULL,NULL),"MmDelete retires its registered stack",NULL);
        }
        if (owned) xbox_FreeThreadStack(owned);
        if (other) xbox_FreeThreadStack(other);
        if (lease>=0) xbox_worker_stack_free(lease);
        xbox_kernel_shutdown(); xbox_MemoryLayoutShutdown(); return failures?1:0;
    }

    if (argc == 2 && !strncmp(argv[1],"thread-",7)) {
        int inline_mode = strstr(argv[1],"inline") != NULL;
        int no_stack=strstr(argv[1],"no-stack") != NULL;
        int bad_stack=strstr(argv[1],"bad-stack") != NULL;
        int large_stack=strstr(argv[1],"large-stack") != NULL;
        int default_system=strstr(argv[1],"default-system") != NULL;
        int missing_entry=strstr(argv[1],"missing-entry") != NULL;
        int unknown_entry=strstr(argv[1],"unknown-entry") != NULL;
        uint32_t ordinal = strstr(argv[1],"255") ? 255 : 254;
        uint32_t args[10] = {0};
        DWORD caller_id = GetCurrentThreadId();
        uint32_t caller_tib = g_fs_base;
        if (inline_mode) xbox_SetThreadMode(XBOX_THREAD_MODE_INLINE);
        *(uint32_t *)(mem + THUNK_VA) = 0x80000000u | ordinal;
        *(uint32_t *)(mem + THUNK_VA + 4) = 0x80000000u | 187;
        xbox_kernel_set_thunk_address(THUNK_VA,2);
        xbox_kernel_init();
        xbox_kernel_bridge_init();
        args[0] = 0x42000;
        thread_context_count=ordinal==255 && !default_system ? 2 : 1;
        args[ordinal == 255 ? 5 : 3] = 0x12345678;
        if (ordinal==255) {
            args[6] = 0x87654321;
            if (large_stack) args[2]=2*1024*1024+1;
            if (bad_stack) args[2]=UINT32_MAX;
        }
        args[ordinal == 255 ? 9 : 2] = TEST_THREAD_VA;
        if (default_system) { args[5]=TEST_THREAD_VA; args[6]=0x12345678; args[9]=0; }
        if (missing_entry || unknown_entry) {
            if (ordinal==255) { args[5]=unknown_entry?0xDEAD1000u:0; args[9]=0; }
            else args[2]=unknown_entry?0xDEAD1000u:0;
        }
        *(uint32_t *)(mem+SCRATCH_SP+24)=0xDEAD1000u;
        *(uint32_t *)(mem+SCRATCH_SP+28)=0; /* poison old seven-argument decoding */
        if (no_stack) {
            while (xbox_HeapAlloc(1024*1024,4096)) {}
            while (xbox_HeapAlloc(4096,4)) {}
            while (xbox_HeapAlloc(4,4)) {}
        }
        g_ebx = 0x555;
        uint32_t status = call_slot(mem,THUNK_VA,ordinal == 255 ? 10 : 5,args);
        check(g_esp==SCRATCH_SP+4+(ordinal==255?40:20),
              "thread-create uses exact stdcall cleanup after translated return",NULL);
        if (missing_entry || unknown_entry) {
            check(status==(uint32_t)(missing_entry?STATUS_INVALID_PARAMETER:STATUS_NOT_SUPPORTED),"unavailable guest entry reports failure",NULL);
            check(!*(uint32_t *)(mem+0x42000) && !thread_id && !xbox_thread_debug_handle(),"unavailable guest entry neither executes nor returns a fake handle",NULL);
            xbox_kernel_shutdown(); xbox_MemoryLayoutShutdown(); return failures?1:0;
        }
        if (no_stack || bad_stack) {
            check(status==0xC0000017u,"stack failure reports STATUS_NO_MEMORY",NULL);
            check(!*(uint32_t *)(mem+0x42000),"failed creation clears handle output",NULL);
            check(!thread_id && !xbox_thread_debug_handle(),"failed creation never executes inline or spawns",NULL);
            xbox_kernel_shutdown(); xbox_MemoryLayoutShutdown(); return failures?1:0;
        }
        HANDLE worker = (HANDLE)xbox_thread_debug_handle();
        if (!inline_mode && worker)
            check(WaitForSingleObject(worker,5000) == WAIT_OBJECT_0,"spawned guest thread finishes",NULL);
        check(status == 0,"thread-create returns success",NULL);
        check(inline_mode ? !thread_has_bounds : thread_has_bounds,"real spawned callback can query its stack ownership",NULL);
        if (large_stack) check(thread_stack_probe>1024*1024,"Ex honors its requested multi-megabyte guest stack",NULL);
        check(inline_mode ? thread_id == caller_id : thread_id && thread_id != caller_id,
              "first thread follows explicit inline or default spawned mode",NULL);
        check(thread_context[0] == 0x12345678 && thread_context[1] == (thread_context_count==2?0x87654321u:0u),
              "thread APIs deliver their one/two start-context contracts",NULL);
        check(inline_mode ? g_ebx == 0xBAD : g_ebx == 0x555,
              "spawned thread owns registers; inline mode inherits them",NULL);
        check(inline_mode ? thread_tib == caller_tib : thread_tib && thread_tib != caller_tib,
              "spawned thread owns its TIB",NULL);
        check(inline_mode ? thread_stack >= SCRATCH_SP-0x100 && thread_stack <= SCRATCH_SP+0x100 :
                            thread_stack < SCRATCH_SP-0x100 || thread_stack > SCRATCH_SP+0x100,
              "spawned thread owns its stack",NULL);
        if (worker) {
            args[0] = *(uint32_t *)(mem+0x42000);
            check(call_slot(mem,THUNK_VA+4,1,args) == 0,"thread handle closes",NULL);
        }
        xbox_kernel_shutdown();
        xbox_MemoryLayoutShutdown();
        return failures ? 1 : 0;
    }

    /* Imports, in the form an XBE stores them: 0x80000000 | ordinal. Slot 0 is
     * ordinal 173; the rest are the symbolic link, handle and event calls
     * checked at the end. */
    static const uint32_t ordinals[THUNK_SLOTS] = {
        173, 67, 203, 215, 187, 225, 61, 62, 59, 65, 72, 73,
        60, 83, 81, 82, 86, 87, 74, 108, 84, 85, 159,
        189, 243, 233
    };
    for (uint32_t i = 0; i < THUNK_SLOTS; i++)
        *(uint32_t *)(mem + THUNK_VA + 4 * i) = 0x80000000u | ordinals[i];
    xbox_kernel_set_thunk_address(THUNK_VA, THUNK_SLOTS);
    xbox_kernel_init();
    check(xbox_kernel_thunk_table[0] == xbox_resolve_ordinal(173) &&
          xbox_kernel_thunk_table[1] == xbox_resolve_ordinal(67) &&
          xbox_kernel_thunk_table[THUNK_SLOTS] == 0,
          "host imports follow synthetic XBE order and count", NULL);
    xbox_kernel_bridge_init();

    /* bridge_init rewrites each entry in place to a synthetic VA. */
    recomp_func_t fn = recomp_lookup_kernel(*(uint32_t *)(mem + THUNK_VA));
    check(fn != NULL, "ordinal 173 resolves to a bridge entry point",
          "the thunk entry was not rewritten to a synthetic VA");

    if (fn) {
        /* stdcall: the guest pushed a return address, then the argument. */
        uint32_t *sp = (uint32_t *)(mem + STACK_VA);
        sp[0] = 0xBEEF0001u;          /* guest return address */
        sp[1] = 0x80001000u;          /* initialized contiguous alias */
        g_esp = STACK_VA;
        g_eax = 0xDEADBEEFu;
        fn();

        char detail[128];
        snprintf(detail, sizeof detail,
                 "bridge returned 0x%08X, expected physical 0x00001000", g_eax);
        check(g_eax == 0x1000u,
              "ordinal 173 resolves the initialized contiguous alias", detail);

        /* And the argument must come off the guest stack. A wrong
         * stdcall_args_for_ordinal entry corrupts the caller's frame away
         * from the call, with nothing naming the ordinal. */
        snprintf(detail, sizeof detail, "esp is 0x%08X, expected 0x%08X",
                 g_esp, STACK_VA + 8);
        check(g_esp == STACK_VA + 8,
              "ordinal 173 pops its stdcall argument", detail);
    }

    /* IoAllocateIrp returns a guest VA to a fixed-width Xbox IRP followed by
     * 0x18-byte stack locations; IoFreeIrp releases that same guest block. */
    {
        uint32_t alloc = THUNK_VA + 8 * 4, free_irp = THUNK_VA + 10 * 4;
        uint32_t a[1] = { 3 }, irp_va = call_slot(mem, alloc, 1, a);
        XBOX_GUEST_IRP *irp = (XBOX_GUEST_IRP *)(mem + irp_va);
        check(irp_va != 0 && irp->type == XBOX_IO_TYPE_IRP &&
              irp->size == XBOX_IRP_SIZE + 3 * XBOX_IO_STACK_LOCATION_SIZE &&
              irp->stack_count == 3 && irp->current_location == 4 &&
              irp->current_stack_location == irp_va + irp->size &&
              g_esp == SCRATCH_SP + 8,
              "IoAllocateIrp creates initialized Xbox IRP and pops one arg", NULL);
        check(all_zero(mem + irp_va + XBOX_IRP_SIZE,
                       3 * XBOX_IO_STACK_LOCATION_SIZE),
              "IoAllocateIrp zeroes each guest stack slot", NULL);
        a[0] = 0;
        check(call_slot(mem, alloc, 1, a) == 0 && g_esp == SCRATCH_SP + 8,
              "IoAllocateIrp rejects zero stack count with one-arg cleanup", NULL);
        a[0] = irp_va;
        check(call_slot(mem, free_irp, 1, a) == 0 && g_esp == SCRATCH_SP + 8 &&
              xbox_HeapBlockSize(irp_va) == 0,
              "IoFreeIrp dispatches with one-arg cleanup", NULL);
        a[0] = 127;
        irp_va = call_slot(mem, alloc, 1, a);
        irp = (XBOX_GUEST_IRP *)(mem + irp_va);
        check(irp_va != 0 && irp->stack_count == 127 &&
              irp->size == XBOX_IRP_SIZE + 127 * XBOX_IO_STACK_LOCATION_SIZE &&
              irp->current_stack_location == irp_va + irp->size,
              "IoAllocateIrp accepts maximum positive CCHAR stack count", NULL);
        a[0] = irp_va;
        (void)call_slot(mem, free_irp, 1, a);
        a[0] = 0x80;
        check(call_slot(mem, alloc, 1, a) == 0 && g_esp == SCRATCH_SP + 8,
              "IoAllocateIrp rejects negative CCHAR stack count", NULL);
    }

    /* Initializing a caller-provided packet must populate guest addresses,
     * fit its stack array, and leave the canary beyond PacketSize untouched. */
    {
        const uint32_t init = THUNK_VA + 11 * 4, packet_va = 0x42000;
        const uint16_t packet_size = XBOX_IRP_SIZE + 3 * XBOX_IO_STACK_LOCATION_SIZE;
        const uint32_t canary = 0xC0FFEE11u;
        uint32_t a[3] = { packet_va, packet_size, 3 };
        memset(mem + packet_va, 0xCC, packet_size);
        *(uint32_t *)(mem + packet_va + packet_size) = canary;
        check(call_slot(mem, init, 3, a) == 0 && g_esp == SCRATCH_SP + 16,
              "IoInitializeIrp dispatches and pops three args", NULL);
        XBOX_GUEST_IRP *irp = (XBOX_GUEST_IRP *)(mem + packet_va);
        check(irp->type == XBOX_IO_TYPE_IRP && irp->size == packet_size &&
              irp->stack_count == 3 && irp->current_location == 4 &&
              irp->current_stack_location == packet_va + packet_size,
              "IoInitializeIrp writes Xbox header and end-of-stack guest VA", NULL);
        check(all_zero(mem + packet_va + XBOX_IRP_SIZE,
                       3 * XBOX_IO_STACK_LOCATION_SIZE),
              "IoInitializeIrp clears each guest stack slot", NULL);
        check(*(uint32_t *)(mem + packet_va + packet_size) == canary,
              "IoInitializeIrp preserves stack-boundary canary", NULL);
        a[2] = 0xFFFFFFFFu;
        memset(mem + packet_va, 0xCC, packet_size);
        check(call_slot(mem, init, 3, a) == 0 &&
              all_value(mem + packet_va, packet_size, 0xCC),
              "IoInitializeIrp rejects negative stack count without writing", NULL);
        a[2] = 3;
        a[1] = (uint32_t)(packet_size - 1);
        memset(mem + packet_va, 0xCC, packet_size);
        check(call_slot(mem, init, 3, a) == 0 &&
              all_value(mem + packet_va, packet_size, 0xCC),
              "IoInitializeIrp refuses undersized packet without writing", NULL);
    }

    /* Device extension begins after the complete Xbox DEVICE_OBJECT, which
     * includes DeviceQueue, DeviceLock and StartIoKey. */
    {
        const uint32_t create = THUNK_VA + 9 * 4, out_va = 0x44020;
        uint32_t a[6] = { 0x44000, 12, 0, 7, 0, out_va };
        uint32_t status = call_slot(mem, create, 6, a);
        uint32_t device_va = *(uint32_t *)(mem + out_va);
        device_for_io = device_va;
        XBOX_GUEST_DEVICE_OBJECT *device = (XBOX_GUEST_DEVICE_OBJECT *)(mem + device_va);
        check(status == 0 && g_esp == SCRATCH_SP + 28 && device_va != 0,
              "IoCreateDevice allocates through ordinal 65 with six args", NULL);
        check(device->type == XBOX_IO_TYPE_DEVICE && device->size == 0x48 + 12 &&
              device->reference_count == 0 &&
              device->device_extension == device_va + XBOX_DEVICE_OBJECT_SIZE &&
              device->device_type == 7 && device->stack_size == 1 &&
              device->mounted_or_self_device == 0 &&
              device->flags == XBOX_DEVICE_FLAG_INITIALIZING &&
              all_zero(mem + device->device_extension, 12),
              "IoCreateDevice uses complete guest device layout and extension offset", NULL);
        check(device->device_queue.type == XBOX_DEVICE_QUEUE_OBJECT &&
              device->device_queue.size == 0x0c &&
              device->device_queue.device_list_head[0] == device_va + 0x2c &&
              device->device_queue.device_list_head[1] == device_va + 0x2c,
              "IoCreateDevice initializes embedded Xbox queue", NULL);
        check(device->device_lock.type == XBOX_EVENT_SYNCHRONIZATION_OBJECT &&
              device->device_lock.size == 4 && device->device_lock.signal_state == 1 &&
              device->device_lock.wait_list_head[0] == device_va + 0x3c &&
              device->device_lock.wait_list_head[1] == device_va + 0x3c,
              "IoCreateDevice initializes physical device lock event", NULL);
        /* Malformed non-NULL names must fail before allocation or exposing a
         * device. Failures after validating DeviceObject zero that output. */
        a[2] = 0x7FFFFFF0u;
        *(uint32_t *)(mem + out_va) = 0xA11CE55Au;
        status = call_slot(mem, create, 6, a);
        check(status == 0xC0000005u && *(uint32_t *)(mem + out_va) == 0 &&
              g_esp == SCRATCH_SP + 28,
              "IoCreateDevice rejects unmapped ANSI_STRING descriptor", NULL);
        a[2] = 0x44040;
        *(uint16_t *)(mem + 0x44040) = 3;
        *(uint16_t *)(mem + 0x44042) = 2;
        *(uint32_t *)(mem + 0x44044) = 0;
        *(uint32_t *)(mem + out_va) = 0xA11CE55Au;
        status = call_slot(mem, create, 6, a);
        check(status == 0xC000000Du && *(uint32_t *)(mem + out_va) == 0 &&
              g_esp == SCRATCH_SP + 28,
              "IoCreateDevice rejects Length greater than MaximumLength", NULL);
        *(uint16_t *)(mem + 0x44040) = 1;
        *(uint16_t *)(mem + 0x44042) = 1;
        *(uint32_t *)(mem + out_va) = 0xA11CE55Au;
        status = call_slot(mem, create, 6, a);
        check(status == 0xC000000Du && *(uint32_t *)(mem + out_va) == 0 &&
              g_esp == SCRATCH_SP + 28,
              "IoCreateDevice rejects nonempty ANSI_STRING with NULL Buffer", NULL);
        *(uint32_t *)(mem + 0x44044) = 0x7FFFFFF0u;
        *(uint32_t *)(mem + out_va) = 0xA11CE55Au;
        status = call_slot(mem, create, 6, a);
        check(status == 0xC0000005u && *(uint32_t *)(mem + out_va) == 0 &&
              g_esp == SCRATCH_SP + 28,
              "IoCreateDevice rejects unmapped ANSI_STRING Buffer", NULL);
        a[2] = 0;
        a[1] = UINT32_MAX - XBOX_DEVICE_OBJECT_SIZE;
        *(uint32_t *)(mem + out_va) = 0xA11CE55Au;
        status = call_slot(mem, create, 6, a);
        check(status == 0xC000000Du && *(uint32_t *)(mem + out_va) == 0 &&
              g_esp == SCRATCH_SP + 28,
              "IoCreateDevice rejects overflowing extension size before allocation", NULL);
        a[1] = 12; a[5] = UINT32_MAX;
        status = call_slot(mem, create, 6, a);
        check(status == 0xC000000Du && g_esp == SCRATCH_SP + 28,
              "IoCreateDevice rejects out-of-range guest output pointer", NULL);
    }

    /* Check raw fixed-width guest packet offsets independently of the C
     * struct field accesses. This verifies the implemented ABI and dispatch,
     * not backing-device transfers or full hardware conformance. */
    {
        const uint32_t build_ioctl = THUNK_VA + 6 * 4;
        const uint32_t build_fsd = THUNK_VA + 7 * 4;
        const uint32_t ios_va = 0x40800, event_va = 0x40900;
        const uint32_t buffer_va = 0x40A00, offset_va = 0x40B00;
        uint32_t a[9] = { 0 }, irp_va;
        XBOX_GUEST_IRP *irp;
        XBOX_GUEST_IO_STACK_LOCATION *slot;
        uint32_t init_event[3] = { event_va, 1, 0 };
        uint32_t init_event_thunk = THUNK_VA + 19 * 4;

        check(device_for_io != 0, "I/O builders have a real guest device", NULL);
        call_slot(mem, init_event_thunk, 3, init_event);
        XBOX_GUEST_DISPATCHER_HEADER *initialized_event =
            (XBOX_GUEST_DISPATCHER_HEADER *)(mem + event_va);
        check(initialized_event->type == 1 && initialized_event->absolute == 0 &&
              initialized_event->size == 4 && initialized_event->inserted == 0 &&
              initialized_event->signal_state == 0 &&
              initialized_event->wait_list_head[0] == event_va + 8 &&
              initialized_event->wait_list_head[1] == event_va + 8,
              "KeInitializeEvent writes Xbox dispatcher-header bytes", NULL);
        uint32_t boundary_event[3] = { 0x03FFFFF8u, 1, 0 };
        memset(mem + boundary_event[0], 0xCC, 8);
        call_slot(mem, init_event_thunk, 3, boundary_event);
        check(all_value(mem + boundary_event[0], 8, 0xCC),
              "KeInitializeEvent validates full 16-byte guest header before write", NULL);
        *(uint32_t *)(mem + offset_va) = 0x11223344u;
        *(uint32_t *)(mem + offset_va + 4) = 0x55667788u;
        a[0] = 0x222000u; a[1] = device_for_io;
        a[2] = buffer_va; a[3] = 4; a[4] = buffer_va + 0x10; a[5] = 8;
        a[6] = 0; a[7] = event_va; a[8] = ios_va;
        irp_va = call_slot(mem, build_ioctl, 9, a);
        irp = (XBOX_GUEST_IRP *)(mem + irp_va);
        slot = (XBOX_GUEST_IO_STACK_LOCATION *)(mem + irp->current_stack_location -
                                                 XBOX_IO_STACK_LOCATION_SIZE);
        check(irp_va && g_esp == SCRATCH_SP + 40 &&
              irp->type == XBOX_IO_TYPE_IRP && irp->user_iosb == ios_va &&
              irp->user_event == event_va && irp->user_buffer == buffer_va + 0x10,
              "IoBuildDeviceIoControlRequest creates synchronous guest IRP", NULL);
        check(slot->major_function == XBOX_MAJOR_DEVICE_CONTROL &&
              slot->parameters[0] == 8 && slot->parameters[1] == 4 &&
              slot->parameters[2] == buffer_va &&
              slot->parameters[3] == 0x222000u,
              "DeviceIoControl stack parameters use verified Xbox offsets", NULL);
        uint32_t slot_va = irp->current_stack_location - XBOX_IO_STACK_LOCATION_SIZE;
        check(*(uint32_t *)(mem + slot_va + 4) == 8 &&
              *(uint32_t *)(mem + slot_va + 8) == 4 &&
              *(uint32_t *)(mem + slot_va + 12) == buffer_va &&
              *(uint32_t *)(mem + slot_va + 16) == 0x222000u,
              "DeviceIoControl raw stack bytes match observed Xbox driver offsets", NULL);

        memset(a, 0, sizeof a);
        a[0] = XBOX_MAJOR_READ; a[1] = device_for_io; a[2] = buffer_va;
        a[3] = 16; a[4] = offset_va; a[5] = event_va; a[6] = ios_va;
        irp_va = call_slot(mem, build_fsd, 7, a);
        irp = (XBOX_GUEST_IRP *)(mem + irp_va);
        slot = (XBOX_GUEST_IO_STACK_LOCATION *)(mem + irp->current_stack_location -
                                                 XBOX_IO_STACK_LOCATION_SIZE);
        check(irp_va && g_esp == SCRATCH_SP + 32 &&
              (irp->flags & (XBOX_IRP_FLAG_SYNCHRONOUS_API |
                             XBOX_IRP_FLAG_READ_OPERATION)) ==
                (XBOX_IRP_FLAG_SYNCHRONOUS_API | XBOX_IRP_FLAG_READ_OPERATION),
              "IoBuildSynchronousFsdRequest builds read IRP", NULL);
        check(slot->major_function == XBOX_MAJOR_READ &&
              slot->parameters[0] == 16 &&
              slot->parameters[1] == buffer_va &&
              slot->parameters[2] == 0x11223344u &&
              slot->parameters[3] == 0x55667788u,
              "Read stack Length and LARGE_INTEGER offsets match Xbox layout", NULL);
        slot_va = irp->current_stack_location - XBOX_IO_STACK_LOCATION_SIZE;
        check(*(uint32_t *)(mem + slot_va + 4) == 16 &&
              *(uint32_t *)(mem + slot_va + 8) == buffer_va &&
              *(uint32_t *)(mem + slot_va + 12) == 0x11223344u &&
              *(uint32_t *)(mem + slot_va + 16) == 0x55667788u,
              "Read raw stack bytes match observed Xbox driver offsets", NULL);
    }

    /* Async builder IRPs are caller-owned, and packet queue insertion keeps
     * keyed FIFO ordering while invoking StartIo outside the queue lock. */
    {
        const uint32_t build_async = THUNK_VA + 12 * 4;
        const uint32_t start_packet = THUNK_VA + 13 * 4;
        const uint32_t start_next = THUNK_VA + 14 * 4;
        const uint32_t start_next_by_key = THUNK_VA + 15 * 4;
        const uint32_t alloc = THUNK_VA + 8 * 4;
        const uint32_t free_irp = THUNK_VA + 10 * 4;
        const uint32_t driver_va = 0x45040;
        const uint32_t key_va = 0x40C00;
        uint32_t a6[6] = { XBOX_MAJOR_WRITE, 0, 0x40A00, 12, 0x40B00, 0x40800 };
        uint32_t irp_va, free_arg[1];
        uint32_t alloc_arg[1] = { 1 }, pkt[3];
        XBOX_GUEST_IRP *async_irp;
        XBOX_GUEST_DEVICE_OBJECT *device =
            (XBOX_GUEST_DEVICE_OBJECT *)(mem + device_for_io);
        XBOX_GUEST_DRIVER_OBJECT *driver =
            (XBOX_GUEST_DRIVER_OBJECT *)(mem + driver_va);

        a6[1] = device_for_io;
        irp_va = call_slot(mem, build_async, 6, a6);
        async_irp = (XBOX_GUEST_IRP *)(mem + irp_va);
        XBOX_GUEST_IO_STACK_LOCATION *async_slot =
            (XBOX_GUEST_IO_STACK_LOCATION *)(mem + async_irp->current_stack_location -
                                              XBOX_IO_STACK_LOCATION_SIZE);
        check(irp_va && g_esp == SCRATCH_SP + 28 &&
              !(async_irp->flags & XBOX_IRP_FLAG_SYNCHRONOUS_API) &&
              async_slot->major_function == XBOX_MAJOR_WRITE &&
              async_slot->parameters[0] == 12 &&
              async_slot->parameters[1] == 0x40A00,
              "IoBuildAsynchronousFsdRequest builds caller-owned write packet", NULL);
        free_arg[0] = irp_va;
        (void)call_slot(mem, free_irp, 1, free_arg);

        memset(driver, 0, sizeof(*driver));
        driver->driver_start_io = TEST_STARTIO_VA;
        device->driver_object = driver_va;
        uint32_t queue_irps[3];
        for (uint32_t i = 0; i < 3; ++i) {
            queue_irps[i] = call_slot(mem, alloc, 1, alloc_arg);
            ((XBOX_GUEST_IRP *)(mem + queue_irps[i]))->original_file_object =
                (i + 1) * 100;
        }
        g_start_count = 0;
        *(uint32_t *)(mem + key_va) = 30;
        pkt[0] = device_for_io; pkt[1] = queue_irps[0]; pkt[2] = key_va;
        call_slot(mem, start_packet, 3, pkt);
        *(uint32_t *)(mem + key_va) = 10;
        pkt[1] = queue_irps[1]; call_slot(mem, start_packet, 3, pkt);
        *(uint32_t *)(mem + key_va) = 20;
        pkt[1] = queue_irps[2]; call_slot(mem, start_packet, 3, pkt);
        check(g_start_count == 1 && g_start_order[0] == 100 &&
              device->current_irp == queue_irps[0] && device->device_queue.busy == 1 &&
              g_esp == SCRATCH_SP + 16,
              "IoStartPacket starts active IRP and queues two keyed packets", NULL);
        /* Duplicate insertion of an already queued IRP must be a no-op. */
        call_slot(mem, start_packet, 3, pkt);
        uint32_t by_key[2] = { device_for_io, 15 };
        call_slot(mem, start_next_by_key, 2, by_key);
        check(g_start_count == 2 && g_start_order[1] == 300 &&
              device->current_irp == queue_irps[2] &&
              !((XBOX_GUEST_IRP *)(mem + queue_irps[2]))->tail_overlay.device_queue_entry.device_queue_inserted &&
              g_esp == SCRATCH_SP + 12,
              "IoStartNextPacketByKey selects first queued key at or above request", NULL);
        uint32_t by_device[1] = { device_for_io };
        call_slot(mem, start_next, 1, by_device);
        check(g_start_count == 3 && g_start_order[2] == 200 &&
              device->current_irp == queue_irps[1] && g_esp == SCRATCH_SP + 8,
              "IoStartNextPacket dequeues next keyed IRP with one-arg cleanup", NULL);
        call_slot(mem, start_next, 1, by_device);
        check(!device->current_irp && !device->device_queue.busy &&
              *(uint32_t *)(mem + device_for_io + 0x2c) == device_for_io + 0x2c &&
              g_esp == SCRATCH_SP + 8,
              "IoStartNextPacket empties queue and clears busy state", NULL);
        {
            uint32_t head_va = device_for_io + 0x2c;
            uint32_t entry_va = queue_irps[0] + offsetof(XBOX_GUEST_IRP, tail_overlay);
            uint32_t saved_head[2] = { *(uint32_t *)(mem + head_va),
                                        *(uint32_t *)(mem + head_va + 4) };
            *(uint32_t *)(mem + head_va) = 0xFFFFFFF0u;
            *(uint32_t *)(mem + head_va + 4) = head_va;
            call_slot(mem, start_next, 1, by_device);
            check(*(uint32_t *)(mem + head_va) == 0xFFFFFFF0u &&
                  *(uint32_t *)(mem + head_va + 4) == head_va &&
                  !device->current_irp && !device->device_queue.busy,
                  "IoStartNextPacket rejects unmapped queue link without mutation", NULL);

            *(uint32_t *)(mem + head_va) = entry_va;
            *(uint32_t *)(mem + head_va + 4) = entry_va;
            *(uint32_t *)(mem + entry_va) = entry_va;
            *(uint32_t *)(mem + entry_va + 4) = head_va;
            *(uint8_t *)(mem + entry_va + 12) = 1;
            call_slot(mem, start_next, 1, by_device);
            check(*(uint32_t *)(mem + head_va) == entry_va &&
                  *(uint32_t *)(mem + head_va + 4) == entry_va &&
                  *(uint32_t *)(mem + entry_va) == entry_va &&
                  *(uint32_t *)(mem + entry_va + 4) == head_va &&
                  *(uint8_t *)(mem + entry_va + 12) == 1 &&
                  !device->current_irp && !device->device_queue.busy,
                  "IoStartNextPacket rejects cyclic queue without mutation", NULL);

            *(uint32_t *)(mem + head_va) = saved_head[0];
            *(uint32_t *)(mem + head_va + 4) = saved_head[1];
            *(uint32_t *)(mem + entry_va) = entry_va;
            *(uint32_t *)(mem + entry_va + 4) = entry_va;
            *(uint8_t *)(mem + entry_va + 12) = 0;
        }
        for (uint32_t i = 0; i < 3; ++i) {
            free_arg[0] = queue_irps[i];
            (void)call_slot(mem, free_irp, 1, free_arg);
        }
    }

    /* Synchronous convenience exports use the same guest builders and driver
     * dispatch path, then wait on a shadowed guest notification event when
     * the driver returns STATUS_PENDING. The wait itself has no runtime
     * timeout; the CTest process has a finite guard against a broken test. */
    {
        const uint32_t sync_ioctl = THUNK_VA + 20 * 4;
        const uint32_t sync_fsd = THUNK_VA + 21 * 4;
        const uint32_t driver_va = 0x45040;
        uint32_t ioctl_args[8] = { 0x222000u, device_for_io, 0x40A00, 4,
            0x40A10, 8, 0x40C20, 0 };
        uint32_t fsd_args[5] = { XBOX_MAJOR_READ, device_for_io, 0x40A00,
                                 4, 0x40B00 };
        XBOX_GUEST_DRIVER_OBJECT *driver =
            (XBOX_GUEST_DRIVER_OBJECT *)(mem + driver_va);
        driver->major_function[XBOX_MAJOR_DEVICE_CONTROL] = TEST_DISPATCH_VA;
        driver->major_function[XBOX_MAJOR_READ] = TEST_DISPATCH_VA;
        g_complete_entry = THUNK_VA + 17 * 4;
        *(uint32_t *)(mem + 0x40C20) = 0xA55AA55Au;
        *(uint32_t *)(mem + 0x40C24) = 0xC0FFEE11u;
        g_dispatch_mode = 0;
        g_sync_event_header_expected = 1;
        uint32_t temp_probe = xbox_HeapAlloc(24, 4);
        xbox_HeapFree(temp_probe);
        uint32_t status = call_slot(mem, sync_ioctl, 8, ioctl_args);
        check(status == 0 && *(uint32_t *)(mem + 0x40C20) == 7 &&
              *(uint32_t *)(mem + 0x40C24) == 0xC0FFEE11u &&
              g_esp == SCRATCH_SP + 36 && xbox_HeapBlockSize(temp_probe) == 0,
              "IoSynchronousDeviceIoControlRequest dispatches and returns IOSB length", NULL);
        check(g_sync_event_header_checks == 1 && g_sync_event_header_ok,
              "synchronous builder callback observes valid guest KEVENT header", NULL);

        temp_probe = xbox_HeapAlloc(24, 4);
        xbox_HeapFree(temp_probe);
        g_sync_dispatch_entered = CreateEventA(NULL, FALSE, FALSE, NULL);
        g_sync_complete_entry = THUNK_VA + 17 * 4;
        g_sync_event_header_expected = 1;
        HANDLE worker = CreateThread(NULL, 0, complete_pending_sync_irp,
                                     NULL, 0, NULL);
        g_dispatch_mode = 1;
        status = call_slot(mem, sync_fsd, 5, fsd_args);
        DWORD worker_status = worker ? WaitForSingleObject(worker, 2000) : WAIT_FAILED;
        char pending_detail[160];
        snprintf(pending_detail, sizeof pending_detail,
                 "status=%08x worker=%08x esp=%08x irp=%08x size=%u",
                 status, worker_status, g_esp, g_sync_pending_irp,
                 xbox_HeapBlockSize(g_sync_pending_irp));
        check(status == 0 && worker_status == WAIT_OBJECT_0 &&
              g_esp == SCRATCH_SP + 24 &&
              xbox_HeapBlockSize(g_sync_pending_irp) == 0 &&
              xbox_HeapBlockSize(temp_probe) == 0,
              "IoSynchronousFsdRequest waits for later completion and frees IRP",
              pending_detail);
        check(g_sync_event_header_checks == 2 && g_sync_event_header_ok,
              "pending builder callback observes valid guest KEVENT header", NULL);
        if (worker) CloseHandle(worker);
        if (g_sync_dispatch_entered) CloseHandle(g_sync_dispatch_entered);
        g_sync_dispatch_entered = NULL;
        g_sync_event_header_expected = 0;

        /* A signaled waiter immediately builds another bridge-owned IRP before
         * joining the worker. Completion must retire its prior owner before
         * signaling, or its tail can take and free this recycled owner. */
        {
            const uint32_t build_sync_fsd = THUNK_VA + 7 * 4;
            const uint32_t free_irp = THUNK_VA + 10 * 4;
            uint32_t owner_args[7] = { XBOX_MAJOR_READ, device_for_io,
                0x40A00, 4, 0x40B00, 0, 0 };
            int reuse_ok = 1;
            for (uint32_t i = 0; i < 32; ++i) {
                g_sync_dispatch_entered = CreateEventA(NULL, FALSE, FALSE, NULL);
                g_sync_pending_irp = 0;
                HANDLE racing_worker = g_sync_dispatch_entered
                    ? CreateThread(NULL, 0, complete_pending_sync_irp,
                                   NULL, 0, NULL) : NULL;
                uint32_t raced_irp = 0;
                DWORD racing_status = WAIT_FAILED;
                if (racing_worker) {
                    g_dispatch_mode = 1;
                    status = call_slot(mem, sync_fsd, 5, fsd_args);
                    raced_irp = call_slot(mem, build_sync_fsd, 7, owner_args);
                    racing_status = WaitForSingleObject(racing_worker, 2000);
                }
                if (!racing_worker || status != 0 || !raced_irp ||
                    racing_status != WAIT_OBJECT_0 ||
                    xbox_HeapBlockSize(raced_irp) == 0) {
                    reuse_ok = 0;
                }
                if (raced_irp && xbox_HeapBlockSize(raced_irp)) {
                    uint32_t free_args[1] = { raced_irp };
                    (void)call_slot(mem, free_irp, 1, free_args);
                }
                if (racing_worker) CloseHandle(racing_worker);
                if (g_sync_dispatch_entered) CloseHandle(g_sync_dispatch_entered);
                g_sync_dispatch_entered = NULL;
            }
            g_dispatch_mode = 0;
            check(reuse_ok,
                  "pending completion cannot free a newly registered IRP owner",
                  "32 completion/waiter handoffs with immediate IRP reuse");
        }

        g_dispatch_mode = 2;
        status = call_slot(mem, sync_ioctl, 8, ioctl_args);
        check(status == 0 &&
              *(uint32_t *)(mem + 0x40C20) == 9 &&
              *(uint32_t *)(mem + 0x40C24) == 0xC0FFEE11u,
              "synchronous control request returns immediate dispatch status and copies error Information", NULL);

        *(uint32_t *)(mem + 0x40C20) = 0xA55AA55Au;
        g_dispatch_mode = 3;
        status = call_slot(mem, sync_ioctl, 8, ioctl_args);
        check(status == 0x80000005u &&
              *(uint32_t *)(mem + 0x40C20) == 13,
              "synchronous control request copies Information for STATUS_BUFFER_OVERFLOW", NULL);

        ioctl_args[6] = UINT32_MAX;
        g_dispatch_mode = 0;
        check(call_slot(mem, sync_ioctl, 8, ioctl_args) == 0xC0000005u &&
              g_esp == SCRATCH_SP + 36,
              "synchronous control request validates returned-length span", NULL);
    }

    /* Synchronous builder ownership metadata must grow with live requests,
     * unregister on explicit IoFreeIrp, and allow the heap VA to be reused. */
    {
        enum { LIVE_SYNC_IRPS = 260 };
        const uint32_t build_fsd = THUNK_VA + 7 * 4;
        const uint32_t free_irp = THUNK_VA + 10 * 4;
        uint32_t irps[LIVE_SYNC_IRPS];
        uint32_t args[7] = { XBOX_MAJOR_READ, device_for_io, 0x40A00, 4,
                             0x40B00, 0, 0 };
        uint32_t free_arg[1];
        int all_built = 1, all_freed = 1;
        for (uint32_t i = 0; i < LIVE_SYNC_IRPS; ++i) {
            irps[i] = call_slot(mem, build_fsd, 7, args);
            if (!irps[i]) all_built = 0;
        }
        for (uint32_t i = 0; i < LIVE_SYNC_IRPS; ++i) {
            free_arg[0] = irps[i];
            if (!irps[i] || call_slot(mem, free_irp, 1, free_arg) != 0 ||
                xbox_HeapBlockSize(irps[i]) != 0)
                all_freed = 0;
        }
        check(all_built && all_freed,
              "synchronous IRP ownership handles 260 live allocations and frees", NULL);

        uint32_t first = call_slot(mem, build_fsd, 7, args);
        free_arg[0] = first;
        (void)call_slot(mem, free_irp, 1, free_arg);
        uint32_t reused = call_slot(mem, build_fsd, 7, args);
        check(first && reused == first && xbox_HeapBlockSize(reused) != 0,
              "IoFreeIrp unregisters ownership before guest VA reuse", NULL);
        free_arg[0] = reused;
        (void)call_slot(mem, free_irp, 1, free_arg);
    }

    /* Real driver order can complete/free the active synchronous IRP, queue a
     * new packet while DeviceObject still names that just-completed IRP, then
     * call IoStartNextPacket. The queue path must not dereference the stale
     * CurrentIrp during this documented transition window. */
    {
        const uint32_t build_fsd = THUNK_VA + 7 * 4;
        const uint32_t alloc = THUNK_VA + 8 * 4;
        const uint32_t start_packet = THUNK_VA + 13 * 4;
        const uint32_t start_next = THUNK_VA + 14 * 4;
        const uint32_t free_irp = THUNK_VA + 10 * 4;
        uint32_t sync_args[7] = { XBOX_MAJOR_READ, device_for_io, 0x40A00,
                                  4, 0x40B00, 0, 0 };
        uint32_t alloc_args[1] = { 1 }, packet_args[3];
        uint32_t next_irp = call_slot(mem, alloc, 1, alloc_args);
        uint32_t active_irp = call_slot(mem, build_fsd, 7, sync_args);
        uint32_t empty_queue[1] = { device_for_io };
        XBOX_GUEST_DEVICE_OBJECT *device =
            (XBOX_GUEST_DEVICE_OBJECT *)(mem + device_for_io);
        ((XBOX_GUEST_IRP *)(mem + next_irp))->original_file_object = 902;
        ((XBOX_GUEST_IRP *)(mem + active_irp))->original_file_object = 901;
        g_start_count = 0;
        g_start_action = 1;
        g_start_complete_entry = THUNK_VA + 17 * 4;
        g_start_packet_entry = start_packet;
        g_start_enqueue_irp = next_irp;
        g_start_enqueue_key_va = 0;
        g_start_completed_and_freed = 0;
        packet_args[0] = device_for_io;
        packet_args[1] = active_irp;
        packet_args[2] = 0;
        call_slot(mem, start_packet, 3, packet_args);
        check(g_start_completed_and_freed && g_start_count == 1 &&
              device->current_irp == active_irp && device->device_queue.busy == 1 &&
              ((XBOX_GUEST_IRP *)(mem + next_irp))->tail_overlay.device_queue_entry.device_queue_inserted,
              "StartPacket queues behind just-completed active IRP", NULL);
        call_slot(mem, start_next, 1, empty_queue);
        check(g_start_count == 2 && g_start_order[1] == 902 &&
              device->current_irp == next_irp && device->device_queue.busy == 1 &&
              !((XBOX_GUEST_IRP *)(mem + next_irp))->tail_overlay.device_queue_entry.device_queue_inserted,
              "StartNextPacket starts queued request after completion transition", NULL);
        call_slot(mem, start_next, 1, empty_queue);
        uint32_t free_args[1] = { next_irp };
        (void)call_slot(mem, free_irp, 1, free_args);
    }

    /* IofCallDriver enters the driver table through a guest x86 stdcall frame;
     * completion writes the caller's guest IOSB and signals its guest event. */
    {
        const uint32_t build_fsd = THUNK_VA + 7 * 4;
        const uint32_t call_driver = THUNK_VA + 16 * 4;
        const uint32_t complete = THUNK_VA + 17 * 4;
        const uint32_t alloc = THUNK_VA + 8 * 4;
        const uint32_t driver_va = 0x45040, event_va = 0x40900;
        const uint32_t ios_va = 0x40800, buffer_va = 0x40A00;
        uint32_t a[7] = { XBOX_MAJOR_READ, 0, buffer_va, 4, 0, event_va, ios_va };
        uint32_t irp_va, invalid_dispatch_va;
        XBOX_GUEST_DRIVER_OBJECT *driver = (XBOX_GUEST_DRIVER_OBJECT *)(mem + driver_va);
        XBOX_GUEST_IRP *irp;

        memset(driver, 0, sizeof(*driver));
        driver->major_function[XBOX_MAJOR_READ] = TEST_DISPATCH_VA;
        ((XBOX_GUEST_DEVICE_OBJECT *)(mem + device_for_io))->driver_object = driver_va;
        a[1] = device_for_io;
        g_complete_entry = complete;
        *(uint32_t *)(mem + ios_va) = 0xFFFFFFFFu;
        *(uint32_t *)(mem + ios_va + 4) = 0xFFFFFFFFu;
        *(uint32_t *)(mem + event_va + 4) = 0;
        g_dispatch_mode = 0;
        irp_va = call_slot(mem, build_fsd, 7, a);
        g_ebx = 0xBEBEBEBEu; g_esi = 0x51515151u; g_edi = 0xD1D1D1D1u;
        uint32_t dispatch_status = call_fast_slot(mem, call_driver, device_for_io, irp_va);
        char dispatch_detail[160];
        snprintf(dispatch_detail, sizeof dispatch_detail,
                 "status=%08x esp=%08x ebx=%08x esi=%08x edi=%08x nested=%u",
                 dispatch_status, g_esp, g_ebx, g_esi, g_edi, g_nested_preserved);
        check(dispatch_status == 0 &&
              g_esp == SCRATCH_SP && g_ebx == 0xBEBEBEBEu &&
              g_esi == 0x51515151u && g_edi == 0xD1D1D1D1u,
              "IofCallDriver dispatches guest callback and restores caller state", dispatch_detail);
        check(*(uint32_t *)(mem + ios_va) == 0 &&
              *(uint32_t *)(mem + ios_va + 4) == 7 &&
              *(int32_t *)(mem + event_va + 4) == 1 && g_nested_preserved,
              "nested IofCompleteRequest writes IOSB and signals event", NULL);
        uint32_t wait_args[5] = { event_va, 0, 0, 0, 0 };
        check(call_slot(mem, THUNK_VA + 22 * 4, 5, wait_args) == 0 &&
              *(int32_t *)(mem + event_va + 4) == 0,
              "KeWaitForSingleObject consumes completed synchronization event", NULL);

        *(uint32_t *)(mem + ios_va) = 0xFFFFFFFFu;
        *(uint32_t *)(mem + ios_va + 4) = 0xFFFFFFFFu;
        *(int32_t *)(mem + event_va + 4) = 0;
        g_dispatch_mode = 1;
        irp_va = call_slot(mem, build_fsd, 7, a);
        check(call_fast_slot(mem, call_driver, device_for_io, irp_va) == 0x103u &&
              *(uint32_t *)(mem + ios_va) == 0xFFFFFFFFu &&
              *(uint32_t *)(mem + ios_va + 4) == 0xFFFFFFFFu &&
              *(int32_t *)(mem + event_va + 4) == 0,
              "pending dispatch retains IRP without premature completion", NULL);
        irp = (XBOX_GUEST_IRP *)(mem + irp_va);
        irp->io_status.status = 0;
        irp->io_status.information = 11;
        check(call_fast_slot(mem, complete, irp_va, 0) == 0 &&
              *(uint32_t *)(mem + ios_va) == 0 &&
              *(uint32_t *)(mem + ios_va + 4) == 11 &&
              *(int32_t *)(mem + event_va + 4) == 1,
              "later completion publishes retained pending IRP result", NULL);
        check(call_slot(mem, THUNK_VA + 22 * 4, 5, wait_args) == 0 &&
              *(int32_t *)(mem + event_va + 4) == 0,
              "KeWaitForSingleObject consumes pending completion event", NULL);
        check(xbox_HeapBlockSize(irp_va) == 0,
              "synchronous builder IRP is released after completion", NULL);

        /* A major-function entry may point directly to an imported kernel
         * thunk such as IoInvalidDeviceRequest, not only generated code. */
        invalid_dispatch_va = *(uint32_t *)(mem + THUNK_VA + 18 * 4);
        driver->major_function[XBOX_MAJOR_READ] = invalid_dispatch_va;
        uint32_t stack_args[1] = { 1 };
        irp_va = call_slot(mem, alloc, 1, stack_args);
        irp = (XBOX_GUEST_IRP *)(mem + irp_va);
        irp->user_iosb = ios_va;
        irp->user_event = event_va;
        ((XBOX_GUEST_IO_STACK_LOCATION *)(mem + irp->current_stack_location -
          XBOX_IO_STACK_LOCATION_SIZE))->major_function = XBOX_MAJOR_READ;
        *(int32_t *)(mem + event_va + 4) = 0;
        *(uint32_t *)(mem + ios_va + 4) = 0xFFFFFFFFu;
        check(call_fast_slot(mem, call_driver, device_for_io, irp_va) == 0xC0000010u &&
              irp->io_status.status == 0xC0000010u && irp->io_status.information == 0 &&
              *(uint32_t *)(mem + ios_va) == 0xC0000010u &&
              *(uint32_t *)(mem + ios_va + 4) == 0 &&
              *(int32_t *)(mem + event_va + 4) == 1,
              "IoInvalidDeviceRequest thunk rejects and completes guest IRP", NULL);
        uint32_t free_args[1] = { irp_va };
        free_args[0] = irp_va;
        (void)call_slot(mem, THUNK_VA + 10 * 4, 1, free_args);
    }

    /* Symbolic links. A name the title registered opens to that target, an
     * unknown name is not found and writes no handle, and a link handle
     * reports the target it was opened for, not a fixed one. */
    {
        const uint32_t create = THUNK_VA + 4;
        const uint32_t open = THUNK_VA + 8;
        const uint32_t query = THUNK_VA + 12;
        const uint32_t close = THUNK_VA + 16;
        const uint32_t set_ev = THUNK_VA + 20;
        uint32_t a[3], status, handle, handle_d;
        char detail[192], target[128];

        put_ansi(mem, 0x40000, 0x40100, "\\??\\Q:");
        put_ansi(mem, 0x40008, 0x40120, "\\Device\\Harddisk0\\Partition1\\");
        a[0] = 0x40000; a[1] = 0x40008;
        status = call_slot(mem, create, 2, a);
        check(status == 0 && g_esp == SCRATCH_SP + 12,
              "IoCreateSymbolicLink registers \\??\\Q:", "registration failed");

        put_oa(mem, 0x40010, 0x40200, 0x40220, "\\??\\Nope:");
        *(uint32_t *)(mem + 0x40300) = 0xFFFFFFFFu;
        a[0] = 0x40300; a[1] = 0x40010;
        status = call_slot(mem, open, 2, a);
        snprintf(detail, sizeof detail, "returned 0x%08X, expected 0xC0000034", status);
        check(status == 0xC0000034u,
              "NtOpenSymbolicLinkObject: unknown name is not found", detail);
        check(*(uint32_t *)(mem + 0x40300) == 0xFFFFFFFFu,
              "  unknown name writes no handle", NULL);

        put_oa(mem, 0x40030, 0x40240, 0x40260, "\\??\\Q:");
        *(uint32_t *)(mem + 0x40300) = 0;
        a[0] = 0x40300; a[1] = 0x40030;
        status = call_slot(mem, open, 2, a);
        handle = *(uint32_t *)(mem + 0x40300);
        snprintf(detail, sizeof detail, "returned 0x%08X, handle 0x%08X", status, handle);
        check(status == 0 && handle != 0,
              "NtOpenSymbolicLinkObject: registered name opens", detail);

        status = query_link(mem, query, handle, target, sizeof target);
        snprintf(detail, sizeof detail, "returned 0x%08X, target \"%s\"", status, target);
        check(status == 0 && strcmp(target, "\\Device\\Harddisk0\\Partition1\\") == 0,
              "NtQuerySymbolicLinkObject: handle reports its own target", detail);

        put_oa(mem, 0x40050, 0x40280, 0x402A0, "\\??\\D:");
        *(uint32_t *)(mem + 0x40300) = 0;
        a[0] = 0x40300; a[1] = 0x40050;
        status = call_slot(mem, open, 2, a);
        handle_d = *(uint32_t *)(mem + 0x40300);
        status = query_link(mem, query, handle_d, target, sizeof target);
        snprintf(detail, sizeof detail, "returned 0x%08X, target \"%s\"", status, target);
        check(status == 0 && strcmp(target, "\\Device\\CdRom0") == 0,
              "built-in D: reports \\Device\\CdRom0", detail);

        a[0] = handle;
        status = call_slot(mem, close, 1, a);
        check(status == 0, "NtClose releases a link handle", NULL);
        status = query_link(mem, query, handle, target, sizeof target);
        snprintf(detail, sizeof detail, "returned 0x%08X, expected 0xC0000008", status);
        check(status == 0xC0000008u, "a closed link handle is invalid", detail);

        /* Untagged values. The bridge issues only tokens, sentinels and pseudo
         * handles. A host event made here is a real handle, and reaching
         * SetEvent untagged would signal it: that must be refused. */
        {
            HANDLE ev = CreateEventA(NULL, TRUE, FALSE, NULL);
            check(ev != NULL, "host event for the untagged-handle check", NULL);
            if (ev) {
                a[0] = (uint32_t)(uintptr_t)ev; a[1] = 0x40700;
                status = call_slot(mem, set_ev, 2, a);
                snprintf(detail, sizeof detail, "returned 0x%08X, event signalled",
                         status);
                check(status != 0 && WaitForSingleObject(ev, 0) != WAIT_OBJECT_0,
                      "untagged host handle is refused, not signalled", detail);
                CloseHandle(ev);
            }
            a[0] = 0x1234; a[1] = 0x40700;
            status = call_slot(mem, set_ev, 2, a);
            snprintf(detail, sizeof detail, "returned 0x%08X", status);
            check(status != 0, "untagged small value is refused", detail);
        }

        /* Initializing a lock frees it, also when this thread still holds it. */
        {
            PRTL_CRITICAL_SECTION lock = (PRTL_CRITICAL_SECTION)(mem + 0x40900);
            DWORD taken = 9;
            HANDLE t;
            xbox_RtlInitializeCriticalSection(lock);
            xbox_RtlEnterCriticalSection(lock);
            xbox_RtlEnterCriticalSection(lock);
            xbox_RtlInitializeCriticalSection(lock);
            t = CreateThread(NULL, 0, try_guest_lock, lock, 0, NULL);
            check(t && WaitForSingleObject(t, 5000) == WAIT_OBJECT_0 &&
                  GetExitCodeThread(t, &taken) && taken == TRUE,
                  "a lock initialized again is free", NULL);
            if (t) CloseHandle(t);
        }

        /* A named event: opening it by name must reach the same object. A
         * title's worker thread opens its stop event this way, and a handle to
         * anything else leaves the thread that joins it waiting forever. */
        {
            const uint32_t create = THUNK_VA + 4 * 23, open = THUNK_VA + 4 * 24;
            const uint32_t oa = 0x40800, h1 = 0x40840, h2 = 0x40844, h3 = 0x40848;
            uint32_t oa_open[4] = { oa, 0, 0, h2 }, make[4] = { h1, oa, 0, 0 };
            put_oa(mem, oa, 0x40810, 0x40820, "network.event");
            *(uint32_t *)(mem + h2) = 0x1234;
            check(call_slot(mem, open, 4, oa_open) == 0xC0000034u &&
                  *(uint32_t *)(mem + h2) == 0, "an unknown name does not open", NULL);
            check(call_slot(mem, create, 4, make) == 0, "a named event is created", NULL);
            put_ansi(mem, 0x40810, 0x40820, "Network.Event");
            check(call_slot(mem, open, 4, oa_open) == 0 &&
                  *(uint32_t *)(mem + h2) != *(uint32_t *)(mem + h1),
                  "a named event opens with its own handle", NULL);
            make[0] = h3;
            check(call_slot(mem, create, 4, make) == 0xC0000035u,
                  "creating a taken name collides", NULL);
            *(uint32_t *)(mem + oa + 8) = 0x80;
            check(call_slot(mem, create, 4, make) == 0x40000000u,
                  "OBJ_OPENIF opens the existing event", NULL);
            a[0] = *(uint32_t *)(mem + h1);
            check(call_slot(mem, close, 1, a) == 0, "the creator's handle closes", NULL);
            a[0] = *(uint32_t *)(mem + h2); a[1] = 0x40700;
            check(call_slot(mem, set_ev, 2, a) == 0, "the opened event is set", NULL);
            a[0] = *(uint32_t *)(mem + h3); a[1] = 0; a[2] = 0x40700;
            *(uint32_t *)(mem + 0x40700) = *(uint32_t *)(mem + 0x40704) = 0;
            check(call_slot(mem, THUNK_VA + 4 * 25, 3, a) == 0,
                  "and signals through the other handle", NULL);
            check(call_slot(mem, close, 1, a) == 0, "third handle closes", NULL);
            a[0] = *(uint32_t *)(mem + h2);
            check(call_slot(mem, close, 1, a) == 0, "last handle closes", NULL);
            check(call_slot(mem, open, 4, oa_open) == 0xC0000034u,
                  "the name goes with its last handle", NULL);
        }
    }

    xbox_kernel_shutdown();
    xbox_MemoryLayoutShutdown();
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
