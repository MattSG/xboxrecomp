/* A limiter for the voices' mix.
 *
 * The mix goes to 24 (or 16) bits, and what is past full scale is cut off there: with a few loud engines around the
 * listener the sum came to twice full scale, one sample in six was cut, and the mix crackled. All channels are turned
 * down together just before, by as much as the loudest needs, at once; the level comes back over a fifth of a second.
 * A mix that fits passes untouched, bit for bit. RECOMP_APU_LIMIT=0 leaves the cutting. */
#ifndef APU_LIMIT_H
#define APU_LIMIT_H
#include <math.h>
#include <stdlib.h>

#define APU_LIMIT_PEAK    0.97f
#define APU_LIMIT_ATTACK  8           /* samples to get down in: a step would click */
#define APU_LIMIT_RELEASE 0.0033f     /* of the way back, each 32-sample frame */

/* samples of each channel, one channel after the other. *cut: how far down it is, 0 at first. */
static inline void apu_limit(float *x, int channels, int samples, float *cut)
{
    static int on = -1;
    float peak = 0.0f, from = 1.0f - *cut, to;
    int c, i, len;

    if (on < 0) { const char *e = getenv("RECOMP_APU_LIMIT"); on = !(e && e[0] == '0'); }
    if (!on) return;
    for (c = 0; c < channels; c++)
        for (i = 0; i < samples; i++) {
            float a = fabsf(x[c * samples + i]);
            if (a > peak) peak = a;
        }
    to = *cut < 1e-4f ? 1.0f : from + *cut * APU_LIMIT_RELEASE;
    if (peak * to > APU_LIMIT_PEAK) to = APU_LIMIT_PEAK / peak;
    if (peak <= APU_LIMIT_PEAK && from == 1.0f) return;
    len = to < from ? APU_LIMIT_ATTACK : samples;
    for (i = 0; i < samples; i++) {
        float g = i + 1 < len ? from + (to - from) * (float)(i + 1) / (float)len : to;
        for (c = 0; c < channels; c++) x[c * samples + i] *= g;
    }
    *cut = 1.0f - to;
}
#endif
