/* Host test for main/led_mix.c: the colours of an RGBW pixel, made with as
 * much of its white LED as each allows.
 *
 * led_mix.c is a leaf, so it is compiled whole, with colorspace.c. What is
 * checked is the model against itself - that a mix is the colour asked for,
 * by the model's own figures, and uses the white LED as much as it can - and
 * the shape of what it gives over the range a ring is set up for. Whether the
 * figures are a real strip's is for the eye and the calibration
 * (docs/wired-lights.md).
 *
 *   make -C test
 */
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "colorspace.h"
#include "led_mix.h"

static int s_checks;
static int s_failures;

#define EXPECT(cond, ...) do {                     \
        s_checks++;                                \
        if (!(cond)) {                             \
            if (s_failures < 20) {                 \
                printf("\n  ");                    \
                printf(__VA_ARGS__);               \
            }                                      \
            s_failures++;                          \
        }                                          \
    } while (0)

static void xyz_to_xy(const float xyz[3], float *x, float *y)
{
    const float s = xyz[0] + xyz[1] + xyz[2];
    *x = xyz[0] / s;
    *y = xyz[1] / s;
}

/* The light of a mix, and how much of it is the white LED's. */
static float luma(const zbc_led_model_t *m, const float d[4])
{
    float xyz[3];
    zbc_led_xyz(m, d, xyz);
    return xyz[1];
}

static float white_share(const zbc_led_model_t *m, const float d[4])
{
    return d[3] * m->xyz[ZBC_LED_W][1] / luma(m, d);
}

static float smallest_rgb(const float d[4])
{
    return fminf(fminf(d[0], d[1]), d[2]);
}

static void test_white_alone(void)
{
    zbc_led_model_t m;
    for (int wk = 2200; wk <= 6500; wk += 300) {
        zbc_led_model_init(&m, wk, NULL);
        float x, y, d[4];
        zbc_kelvin_to_xy(wk, &x, &y);
        EXPECT(zbc_led_mix(&m, x, y, d), "%d K white: no mix", wk);
        EXPECT(d[3] == 1.0f && d[0] < 1e-4f && d[1] < 1e-4f && d[2] < 1e-4f,
               "a %d K white LED's own colour is %.4f %.4f %.4f + %.4f", wk, d[0], d[1], d[2], d[3]);
    }
}

static void test_range(void)
{
    zbc_led_model_t m;
    zbc_led_model_init(&m, 2700, NULL);
    float last_share = 0.0f;
    for (int k = 1800; k <= 4000; k += 25) {
        float x, y, d[4], xyz[3], gx, gy;
        zbc_kelvin_to_xy(k, &x, &y);
        EXPECT(zbc_led_mix(&m, x, y, d), "%d K: no mix", k);
        for (int c = 0; c < 4; c++) {
            EXPECT(d[c] >= 0.0f && d[c] <= 1.0f, "%d K: drive %d is %f", k, c, d[c]);
        }
        EXPECT(fmaxf(fmaxf(d[0], d[1]), fmaxf(d[2], d[3])) == 1.0f, "%d K: no LED at full", k);
        zbc_led_xyz(&m, d, xyz);
        xyz_to_xy(xyz, &gx, &gy);
        EXPECT(fabsf(gx - x) < 0.002f && fabsf(gy - y) < 0.002f, "%d K is shown as (%.4f, %.4f), not (%.4f, %.4f)",
               k, gx, gy, x, y);
        /* As much white as fits: one of the three is left with nothing. */
        EXPECT(smallest_rgb(d) < 1e-4f, "%d K: the white LED could take more (%.4f %.4f %.4f + %.4f)", k, d[0], d[1],
               d[2], d[3]);
        const float share = white_share(&m, d);
        if (k <= 2700) {
            /* Warmer than the white LED, it gives way to red, a little more at
             * every step. */
            EXPECT(share > last_share, "%d K: the white LED's share fell to %.3f from %.3f", k, share, last_share);
        }
        if (k < 2700) {
            EXPECT(d[0] > 0.0f && d[2] < 1e-4f, "%d K is the white LED and red, not %.3f %.3f %.3f + %.3f", k, d[0],
                   d[1], d[2], d[3]);
        }
        if (k > 2700) {
            EXPECT(d[0] < 1e-4f && d[1] > 0.0f && d[2] > 0.0f, "%d K is the white LED with green and blue, not %.3f "
                   "%.3f %.3f + %.3f", k, d[0], d[1], d[2], d[3]);
        }
        last_share = share;
    }

    /* The shape over the range: the white LED carries most of it from 2700 K
     * up, and gives way to red below. Bright at full, against the white LED
     * alone, as docs/wired-lights.md has it. */
    static const struct { int k; float share_min, share_max, bright_min, bright_max; } SHAPE[] = {
        { 1800, 0.05f, 0.20f, 0.40f, 0.55f },
        { 2400, 0.55f, 0.75f, 1.25f, 1.50f },
        { 2700, 0.999f, 1.0f, 0.999f, 1.001f },
        { 3000, 0.90f, 1.0f, 1.0f, 1.25f },
        { 4000, 0.75f, 0.90f, 1.10f, 1.35f },
    };
    for (size_t i = 0; i < sizeof(SHAPE) / sizeof(SHAPE[0]); i++) {
        float x, y, d[4];
        zbc_kelvin_to_xy(SHAPE[i].k, &x, &y);
        zbc_led_mix(&m, x, y, d);
        const float share  = white_share(&m, d);
        const float bright = luma(&m, d) / m.xyz[ZBC_LED_W][1];
        EXPECT(share >= SHAPE[i].share_min && share <= SHAPE[i].share_max, "%d K: the white LED's share is %.3f",
               SHAPE[i].k, share);
        EXPECT(bright >= SHAPE[i].bright_min && bright <= SHAPE[i].bright_max, "%d K at full is %.3f of the white "
               "LED alone", SHAPE[i].k, bright);
    }
}

static void test_colours(void)
{
    zbc_led_model_t m;
    zbc_led_model_init(&m, 2700, NULL);
    float d[4];

    /* Saturated: nothing of the white. */
    EXPECT(zbc_led_mix(&m, 0.69f, 0.31f, d) && d[0] == 1.0f && d[3] < 1e-4f, "red is %.3f %.3f %.3f + %.3f", d[0],
           d[1], d[2], d[3]);
    EXPECT(zbc_led_mix(&m, 0.17f, 0.70f, d) && d[1] == 1.0f && d[3] < 1e-4f, "green is %.3f %.3f %.3f + %.3f", d[0],
           d[1], d[2], d[3]);
    EXPECT(zbc_led_mix(&m, 0.135f, 0.06f, d) && d[2] == 1.0f && d[3] < 1e-4f, "blue is %.3f %.3f %.3f + %.3f", d[0],
           d[1], d[2], d[3]);
    /* A pale colour is mostly the white LED. */
    float x, y;
    zbc_hs_to_xy(30, 25, &x, &y);
    EXPECT(zbc_led_mix(&m, x, y, d) && d[3] > 0.5f, "a pale orange is %.3f %.3f %.3f + %.3f", d[0], d[1], d[2], d[3]);
    EXPECT(!zbc_led_mix(&m, 0.3f, 0.0f, d) && d[0] == 0.0f && d[3] == 0.0f, "y = 0 is no colour");

    /* Outside the triangle: brought in towards the white LED, on the line
     * between the two, with no negative drive and no white. */
    static const float OUT[][2] = {
        { 0.72f, 0.28f }, { 0.08f, 0.83f }, { 0.16f, 0.02f }, { 0.25f, 0.05f }, { 0.40f, 0.59f }, { 0.60f, 0.40f },
    };
    for (size_t i = 0; i < sizeof(OUT) / sizeof(OUT[0]); i++) {
        float xyz[3], gx, gy;
        const float tx = OUT[i][0], ty = OUT[i][1];
        EXPECT(zbc_led_mix(&m, tx, ty, d), "(%.2f, %.2f): no mix", tx, ty);
        for (int c = 0; c < 4; c++) {
            EXPECT(d[c] >= 0.0f, "(%.2f, %.2f): drive %d is %f", tx, ty, c, d[c]);
        }
        EXPECT(d[3] < 1e-4f, "(%.2f, %.2f): the white LED is lit at %f", tx, ty, d[3]);
        zbc_led_xyz(&m, d, xyz);
        xyz_to_xy(xyz, &gx, &gy);
        /* On the line from the colour to the white: their cross product is 0,
         * and it is between the two. */
        const float cross = (gx - m.wx) * (ty - m.wy) - (gy - m.wy) * (tx - m.wx);
        const float along = ((gx - m.wx) * (tx - m.wx) + (gy - m.wy) * (ty - m.wy)) /
                            ((tx - m.wx) * (tx - m.wx) + (ty - m.wy) * (ty - m.wy));
        EXPECT(fabsf(cross) < 1e-4f && along > 0.0f && along <= 1.0001f,
               "(%.2f, %.2f) is shown as (%.4f, %.4f), off its line to the white (%g, %g)", tx, ty, gx, gy, cross,
               along);
    }
}

static void test_gains(void)
{
    zbc_led_model_t m, r;
    zbc_led_model_init(&m, 2700, NULL);
    zbc_led_model_init(&r, 2700, (const uint8_t[3]){ 120, 0, 100 });
    float a[4], b[4], x, y;

    /* Purple on the edge of the triangle: red at half and blue at full, by the
     * model's own figures, which the mix gives back. */
    float xyz[3];
    zbc_led_xyz(&m, (const float[4]){ 0.5f, 0.0f, 1.0f, 0.0f }, xyz);
    xyz_to_xy(xyz, &x, &y);
    zbc_led_mix(&m, x, y, a);
    zbc_led_mix(&r, x, y, b);
    EXPECT(fabsf(a[0] - 0.5f) < 1e-4f && a[1] < 1e-4f && a[2] == 1.0f && a[3] < 1e-4f,
           "purple is %.4f %.4f %.4f + %.4f", a[0], a[1], a[2], a[3]);
    EXPECT(fabsf(b[0] / b[2] - 1.2f * a[0] / a[2]) < 1e-4f, "red at 120 %% drives red %.4f times as hard, not 1.2",
           (b[0] / b[2]) / (a[0] / a[2]));

    /* A gain leaves the white LED's share of a white alone: it changes what is
     * added to it. */
    zbc_kelvin_to_xy(4000, &x, &y);
    zbc_led_mix(&m, x, y, a);
    zbc_led_model_t g;
    zbc_led_model_init(&g, 2700, (const uint8_t[3]){ 100, 150, 100 });
    zbc_led_mix(&g, x, y, b);
    EXPECT(fabsf(b[1] / b[3] - 1.5f * a[1] / a[3]) < 1e-4f && fabsf(b[2] / b[3] - a[2] / a[3]) < 1e-4f,
           "green at 150 %%: green to white %.4f, was %.4f", b[1] / b[3], a[1] / a[3]);

    /* Out of range is taken to the nearest end of it, and 0 as 100. */
    zbc_led_model_t lo, def;
    zbc_led_model_init(&lo, 2700, (const uint8_t[3]){ 1, 0, 0 });
    zbc_led_model_init(&def, 2700, (const uint8_t[3]){ 0, 0, 0 });
    EXPECT(fabsf(lo.xyz[0][1] - m.xyz[0][1] * 4.0f) < 0.01f, "a gain of 1 %% is taken as %d", ZBC_LED_GAIN_MIN);
    EXPECT(def.xyz[0][1] == m.xyz[0][1] && def.w_rgb[0] == m.w_rgb[0], "a gain of 0 is 100 %%");
}

static void test_compare(void)
{
    static const uint8_t GAINS[][3] = { { 0, 0, 0 }, { 120, 80, 100 }, { 60, 200, 255 }, { 255, 255, 255 } };
    for (size_t i = 0; i < sizeof(GAINS) / sizeof(GAINS[0]); i++) {
        for (int wk = 2200; wk <= 6500; wk += 1050) {
            zbc_led_model_t m;
            zbc_led_model_init(&m, wk, GAINS[i]);
            float w[4], c[4], a[3], b[3];
            zbc_led_compare(&m, w, c);
            zbc_led_xyz(&m, w, a);
            zbc_led_xyz(&m, c, b);
            for (int k = 0; k < 3; k++) {
                EXPECT(fabsf(a[k] - b[k]) <= 1e-4f * fabsf(a[k]) + 1e-3f, "%d K, gains %d %d %d: the halves differ "
                       "in %c (%.2f, %.2f)", wk, GAINS[i][0], GAINS[i][1], GAINS[i][2], "XYZ"[k], a[k], b[k]);
            }
            const float top = fmaxf(fmaxf(c[0], c[1]), fmaxf(c[2], w[3]));
            EXPECT(top == 1.0f && w[0] == 0.0f && w[1] == 0.0f && w[2] == 0.0f && c[3] == 0.0f,
                   "%d K, gains %d %d %d: the halves are %.3f and %.3f %.3f %.3f", wk, GAINS[i][0], GAINS[i][1],
                   GAINS[i][2], w[3], c[0], c[1], c[2]);
        }
    }
}

int main(void)
{
    test_white_alone();
    test_range();
    test_colours();
    test_gains();
    test_compare();
    if (s_failures) {
        printf("\n%d of %d checks failed\n", s_failures, s_checks);
        return 1;
    }
    printf("all %d checks passed\n", s_checks);
    return 0;
}
