/* xbox_Nv2aWbcFlush: the flush word is set, the call waits for the executor
 * to clear it, and the register block and flush value are reported. Windows
 * only, like the threads it uses. */
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <assert.h>
#include "nv2a_wbc_flush.h"
#include "../../src/nv2a/nv2a_regs.h"

static unsigned char ram[0x300000];
static ptrdiff_t g_mem_offset;
ptrdiff_t xbox_GetMemoryOffset(void) { return g_mem_offset; }
#define GUEST32(a) (*(volatile uint32_t *)(ram + (a)))

/* Device object at 0x2000 holds its register block pointer at +0x17C8. */
#define DEVICE 0x2000u
#define REGS 0x10000u
#define FLUSH (REGS + 0x00100000u + NV_PFB_WBC)

static volatile LONG acknowledged;

static DWORD WINAPI acknowledge(void *unused)
{
    ULONGLONG start = GetTickCount64();
    (void)unused;
    while (!(GUEST32(FLUSH) & NV_PFB_WBC_FLUSH) && GetTickCount64() - start < 500) Sleep(0);
    if (GUEST32(FLUSH) & NV_PFB_WBC_FLUSH) {
        Sleep(20);
        GUEST32(FLUSH) &= ~NV_PFB_WBC_FLUSH;
        InterlockedExchange(&acknowledged, 1);
    }
    return 0;
}

int main(void)
{
    uint32_t object = 0, value = 0;
    HANDLE thread;
    g_mem_offset = (ptrdiff_t)ram;
    GUEST32(DEVICE) = 0x4000;
    GUEST32(0x4000 + 0x17C8) = REGS;
    GUEST32(FLUSH) = 0x1234;
    acknowledged = 0;
    thread = CreateThread(NULL, 0, acknowledge, NULL, 0, NULL);
    assert(thread);
    xbox_Nv2aWbcFlush(DEVICE, &object, &value);
    assert(WaitForSingleObject(thread, 1000) == WAIT_OBJECT_0);
    CloseHandle(thread);
    /* The call returned only after the executor cleared the bit. */
    assert(acknowledged == 1);
    assert(!(GUEST32(FLUSH) & NV_PFB_WBC_FLUSH));
    assert(object == REGS);
    assert(value == ((0x1234u | NV_PFB_WBC_FLUSH)));
    /* Bounded: no wait while GET is close behind; a wait when it is too far behind. The ring seen here is
     * 0x10000 to 0x21004: over a wrap the lag is what is left to its end and from its start. */
    GUEST32(0x4000 + 0x17C0) = 0x6000;
    {
        static const struct { uint32_t cur, get; int waits; } at[] = {
            {0x80020000u, 0x20000u, 0}, {0x80021000u, 0x20000u, 0}, {0x80021004u, 0x20000u, 1},
            {0x80010000u, 0x20000u, 1},
            {0x80010000u, 0x20800u, 0}, {0x80010400u, 0x20404u, 0}, {0x80010404u, 0x20404u, 1}};
        unsigned i;
        for (i = 0; i < sizeof at / sizeof *at; i++) {
            GUEST32(0x4000) = at[i].cur; GUEST32(0x6044) = at[i].get;
            GUEST32(FLUSH) = 0x1234; acknowledged = 0; object = value = 0;
            thread = at[i].waits ? CreateThread(NULL, 0, acknowledge, NULL, 0, NULL) : NULL;
            xbox_Nv2aWbcFlushBounded(DEVICE, 0x1000u, &object, &value);
            if (thread) { assert(WaitForSingleObject(thread, 1000) == WAIT_OBJECT_0); CloseHandle(thread); }
            assert(acknowledged == at[i].waits && GUEST32(FLUSH) == 0x1234);
            assert(object == REGS && value == (0x1234u | NV_PFB_WBC_FLUSH));
        }
    }
    printf("PASS: flush bit set, call waits for acknowledgement, object and value reported\n");
    return 0;
}
