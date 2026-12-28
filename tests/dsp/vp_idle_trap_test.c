/* Idle-voice traps take turns (mcpx_apu_vp_frame in the real apu_vp.c).
 *
 * The front end traps on one idle voice per frame and the title's ISR may
 * decline to free it (DirectSound keeps a voice whose buffer is busy, or a
 * stream's non-last voice). Starting from the list head every frame, such a
 * voice took every trap and no idle voice behind it was ever reported, so
 * none was freed and sounds died one by one. Here the head voice is always
 * declined and the ISR frees every other voice it is told about: all of them
 * must be reported, and freed, within a few frames. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../src/apu/apu_vp.c"

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "VP idle trap check line %d: %s\n", __LINE__, #condition); \
    exit(1); } } while (0)

struct McpxApuDebug g_dbg, g_dbg_cache;
int g_dbg_voice_monitor = -1;
uint64_t g_dbg_muted_voices[4];
static uint8_t ram[0x10000];
uint8_t *g_apu_ram_ptr = ram;
uint8_t *mcpx_apu_phys(uint64_t address)
{
    CHECK(address < sizeof(ram)); /* voice structs only */
    return ram + address;
}
/* apu_vp.c's diagnostics, off here. */
const char *mcpx_apu_phys_class(uint64_t address) { (void)address; return "none"; }
int apu_env_on(const char *name) { (void)name; return 0; }
ApuIrqStats apu_irq_stats;

#define VOICES 4
static const uint16_t handles[VOICES] = { 0xF2, 0xF3, 0xF4, 0xF5 };

/* The 2D list holds the voices still listed, in handle order. */
static void link_list(MCPXAPUState *d, const int listed[VOICES])
{
    uint16_t head = 0xFFFF;
    for (int i = VOICES - 1; i >= 0; i--) {
        if (!listed[i]) continue;
        voice_set_mask(d, handles[i], NV_PAVS_VOICE_TAR_PITCH_LINK,
                       NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE, head);
        head = handles[i];
    }
    d->regs[NV_PAPU_TVL2D] = head;
}

/* The title's thread, done with its update a moment into the frame. */
static DWORD WINAPI unlock_soon(void *state)
{
    LARGE_INTEGER now, end, frequency;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&end);
    end.QuadPart += frequency.QuadPart / 20000;     /* 50 us */
    do QueryPerformanceCounter(&now); while (now.QuadPart < end.QuadPart);
    voice_lock((MCPXAPUState *)state, handles[0], false);
    return 0;
}

static void check_mix_case(MCPXAPUState *d, float bins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME],
                           const char *mode)
{
    uint16_t v = handles[0], dest = handles[1];
    bool monitor = !strcmp(mode, "route") || !strcmp(mode, "internal") || !strcmp(mode, "limit");
    int listed[VOICES] = {1, 0, 0, 0};
    if (!strcmp(mode, "internal")) listed[1] = 1;
    link_list(d, listed);
    voice_set_mask(d, v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_MULTIPASS, 1);
    voice_set_mask(d, v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_MULTIPASS_BIN, 31);
    voice_set_mask(d, v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_CLEAR_MIX, 1);
    voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE,
                   strcmp(mode, "inactive") && strcmp(mode, "locked-idle"));
    voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_EACUR,
                   NV_PAVS_VOICE_PAR_STATE_EFCUR_SUSTAIN);
    voice_set_mask(d, v, NV_PAVS_VOICE_CFG_ENVA, NV_PAVS_VOICE_CFG_ENVA_EA_SUSTAINLEVEL, 255);
    voice_set_mask(d, v, NV_PAVS_VOICE_TAR_VOLA, UINT32_MAX, UINT32_MAX);
    voice_set_mask(d, v, NV_PAVS_VOICE_TAR_VOLB, UINT32_MAX, UINT32_MAX);
    voice_set_mask(d, v, NV_PAVS_VOICE_TAR_VOLC, UINT32_MAX, UINT32_MAX);
    voice_set_mask(d, v, NV_PAVS_VOICE_TAR_VOLA, NV_PAVS_VOICE_TAR_VOLA_VOLUME0, 0);
    if (!strcmp(mode, "paused"))
        voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_PAUSED, 1);
    if (!strncmp(mode, "locked", 6)) voice_lock(d, v, true);
    if (!strcmp(mode, "internal")) {
        voice_set_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V0BIN, 12);
        voice_set_mask(d, dest, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_MULTIPASS, 1);
        voice_set_mask(d, dest, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_MULTIPASS_BIN, 12);
    }
    if (!strcmp(mode, "limit")) {
        voice_set_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V1BIN, 1);
        voice_set_mask(d, v, NV_PAVS_VOICE_TAR_VOLA, NV_PAVS_VOICE_TAR_VOLA_VOLUME1, 0);
        d->vp.submix_headroom[1] = 1;
    }
    if (!strcmp(mode, "route")) d->vp.submix_headroom[0] = 1;
    if (monitor) d->monitor.point = MCPX_APU_DEBUG_MON_VP;
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
        bins[31][i] = !strcmp(mode, "limit") ? 1.5f : 0.5f;
    if (!strcmp(mode, "brief-lock")) {
        /* A short update costs the voice nothing: it is mixed in the same frame. */
        HANDLE thread;
        voice_lock(d, v, true);
        thread = CreateThread(NULL, 0, unlock_soon, d, CREATE_SUSPENDED, NULL);
        CHECK(thread);
        SetThreadPriority(thread, THREAD_PRIORITY_TIME_CRITICAL);
        ResumeThread(thread);
        mcpx_apu_vp_frame(d, bins);
        CHECK(WaitForSingleObject(thread, 1000) == WAIT_OBJECT_0);
        CloseHandle(thread);
        CHECK(bins[0][0] != 0.0f);
        return;
    }
    mcpx_apu_vp_frame(d, bins);
    int left = d->monitor.frame_buf[0][0], right = d->monitor.frame_buf[0][1];
    if (!strcmp(mode, "route")) {
        CHECK(abs(left - 8192) <= 1 && right == 0);
    } else if (!strcmp(mode, "internal")) {
        CHECK(left == 0 && right == 0);
    } else if (!strcmp(mode, "limit")) {
        CHECK(left > 30000 && left < 32767 && abs(left - 2 * right) <= 2);
    } else {
        CHECK(bins[31][0] == 0.0f && bins[0][0] == 0.0f);
        if (!strncmp(mode, "locked", 6))
            CHECK(d->vp.idle_trap_last != v &&
                  (d->regs[NV_PAPU_FECTL] & NV_PAPU_FECTL_FEMETHMODE) !=
                  NV_PAPU_FECTL_FEMETHMODE_TRAPPED);
    }
}

int main(int argc, char **argv)
{
    static MCPXAPUState d;
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    int listed[VOICES] = { 1, 1, 1, 1 }, reported[VOICES] = { 0 };

    mcpx_apu_vp_init(&d);
    d.regs[NV_PAPU_VPVADDR] = 0x1000;
    d.regs[NV_PAPU_FETFORCE1] = NV_PAPU_FETFORCE1_SE2FE_IDLE_VOICE;
    d.regs[NV_PAPU_TVL3D] = 0xFFFF;
    d.regs[NV_PAPU_TVLMP] = 0xFFFF;
    if (argc > 1) {
        check_mix_case(&d, mixbins, argv[1]);
        mcpx_apu_vp_finalize(&d);
        return 0;
    }
    link_list(&d, listed);   /* all idle: PAR_STATE is 0 in zeroed RAM */

    for (int frame = 0; frame < 2 * VOICES; frame++) {
        mcpx_apu_vp_frame(&d, mixbins);
        if ((d.regs[NV_PAPU_FECTL] & NV_PAPU_FECTL_FEMETHMODE)
                != NV_PAPU_FECTL_FEMETHMODE_TRAPPED)
            break;   /* nothing idle left to report */
        uint32_t voice = d.regs[NV_PAPU_FEDECPARAM];
        int i = 0;
        while (i < VOICES && handles[i] != voice) i++;
        CHECK(i < VOICES && listed[i]);
        reported[i]++;
        if (i != 0) {   /* the ISR frees it; the head voice it always declines */
            listed[i] = 0;
            link_list(&d, listed);
        }
        d.regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;   /* the ISR resumes */
    }
    for (int i = 1; i < VOICES; i++) {
        if (!reported[i])
            fprintf(stderr, "voice 0x%X behind the declined head was never reported\n",
                    handles[i]);
        CHECK(reported[i] == 1 && !listed[i]);
    }
    CHECK(reported[0] >= 1);   /* the declined voice still gets its turns */
    printf("VP idle traps: a declined head voice no longer hides the %d behind it\n",
           VOICES - 1);
    mcpx_apu_vp_finalize(&d);
    return 0;
}
