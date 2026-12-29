/* The mix limiter: a mix that fits is untouched, a loud one ends inside full scale undistorted, and the level returns. */
#include "apu_limit.h"
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)

static float s_cut;

/* One second of a sine in both channels, the second at half level; the most and the worst step from sine * gain. */
static int run(float level, float *most, int *over)
{
    static int t;
    float x[2][32], in[2][32];
    int f, i;
    *most = 0; *over = 0;
    for (f = 0; f < 1500; f++) {
        for (i = 0; i < 32; i++, t++) {
            in[0][i] = x[0][i] = level * sinf((float)(t % 4800) * 6.2831853f * 220.0f / 48000.0f);
            in[1][i] = x[1][i] = x[0][i] * 0.5f;
        }
        i = level <= 0.97f && s_cut == 0.0f;
        apu_limit(&x[0][0], 2, 32, &s_cut);
        if (i) CHECK(!memcmp(x, in, sizeof x));
        for (i = 0; i < 32; i++) {
            float a = fabsf(x[0][i]);
            if (a > *most) *most = a;
            if (a >= 1.0f) ++*over;
            CHECK(fabsf(x[1][i] * 2.0f - x[0][i]) < 1e-5f);      /* the balance stays */
        }
    }
    return 0;
}

int main(void)
{
    float most;
    int over;
    CHECK(!run(0.9f, &most, &over) && s_cut == 0.0f && !over);
    CHECK(!run(2.0f, &most, &over));
    CHECK(over < 16 && s_cut > 0.45f && s_cut < 0.55f);        /* at most the first moment */
    CHECK(!run(2.0f, &most, &over) && !over && most > 0.9f);
    CHECK(!run(0.5f, &most, &over) && !run(0.5f, &most, &over) && s_cut < 1e-4f && most > 0.499f);
    puts("ok");
    return 0;
}
