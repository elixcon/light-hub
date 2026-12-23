/* Host test for the effects a strip runs: main/local_lights.c, regions `strip`
 * and `effects`, the frames drawn over a strip's colours at fixed moments.
 *
 * Lifted rather than copied, as test_strip does. What can be checked here is
 * what each effect promises: how fast it goes at a speed, where its colours
 * come from, how bright it gets and how dark, that it moves smoothly, and that
 * the level, dark and no effect at all are what a plain frame is. What it looks
 * like is for a strip on the wall.
 *
 *   make -C test
 */
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "colorspace.h"
#include "gradient.h"
#include "led_mix.h"
#include "light_math.h"
#include "pchip.inc"
#include "cwww.inc"
#include "strip.inc"
#include "effects.inc"

static int  failures;
static long checks;

#define EXPECT(cond, ...) do {                     \
        checks++;                                  \
        if (!(cond)) {                             \
            if (failures < 20) {                   \
                printf("\n  ");                    \
                printf(__VA_ARGS__);               \
            }                                      \
            failures++;                            \
        }                                          \
    } while (0)

#define N 24

static strip_model_t s_rgbw, s_rgb;

/* An RGBW ring of N, wired RGB(W) so the bytes are the LEDs in order. */
static strip_geom_t ring(uint8_t layout)
{
    return (strip_geom_t){ .pixels = N, .order = ZBC_STRIP_RGB, .flags = ZBC_STRIP_F_RGBW | layout };
}

static uint32_t duty_of(int level)
{
    return zbc_level_to_duty((uint32_t)level * 1000u, STRIP_DUTY_ONE);
}

static zbc_gradient_t two(int h1, int h2)
{
    zbc_gradient_t g = { .n = 2 };
    const int      h[2] = { h1, h2 };
    for (int i = 0; i < 2; i++) {
        float x, y;
        zbc_hs_to_xy(h[i], 100, &x, &y);
        g.x[i] = (uint16_t)(x * 65536.0f);
        g.y[i] = (uint16_t)(y * 65536.0f);
    }
    return g;
}

static void frame(const strip_fx_t *fx, const strip_colors_t *c, uint32_t duty, uint32_t t_ms, const strip_geom_t *g,
                  uint8_t *buf)
{
    memset(buf, 0xA5, N * 4 + 1);
    strip_fx_render(fx, NULL, c, STRIP_MIX_ONE, duty, t_ms, g, buf);
    EXPECT(buf[N * strip_bpp(g->flags)] == 0xA5, "an effect wrote past its frame");
}

/* A pixel's light, by the model: how bright, and its chromaticity. */
static float px_luma(const uint8_t *px, float *x, float *y)
{
    const float d[4] = { px[0] / 255.0f, px[1] / 255.0f, px[2] / 255.0f, px[3] / 255.0f };
    float       xyz[3];
    zbc_led_xyz(&s_rgbw.led, d, xyz);
    const float sum = xyz[0] + xyz[1] + xyz[2];
    if (x) {
        *x = sum > 0 ? xyz[0] / sum : 0;
        *y = sum > 0 ? xyz[1] / sum : 0;
    }
    return xyz[1];
}

static int top_of(const uint8_t *px)
{
    int t = 0;
    for (int k = 0; k < 4; k++) {
        t = px[k] > t ? px[k] : t;
    }
    return t;
}

static void test_speeds(void)
{
    strip_fx_t fx;
    static const struct { int effect; uint8_t speed; uint32_t lo, hi; } P[] = {
        { ZBC_EFFECT_RAINBOW, 0, 119000, 121000 },   { ZBC_EFFECT_RAINBOW, 255, 1990, 2010 },
        { ZBC_EFFECT_RAINBOW, 128, 15000, 16000 },   { ZBC_EFFECT_AURORA, 0, 59000, 61000 },
        { ZBC_EFFECT_AURORA, 255, 2990, 3010 },      { ZBC_EFFECT_CANDLE, 0, 990, 1010 },
        { ZBC_EFFECT_CANDLE, 255, 120, 130 },        { ZBC_EFFECT_FIREPLACE, 0, 490, 510 },
        { ZBC_EFFECT_FIREPLACE, 255, 80, 86 },       { ZBC_EFFECT_SPARKLE, 0, 1990, 2010 },
        { ZBC_EFFECT_SPARKLE, 255, 30, 36 },
    };
    for (size_t i = 0; i < sizeof(P) / sizeof(P[0]); i++) {
        strip_fx_setup(&fx, &s_rgbw, P[i].effect, P[i].speed, NULL);
        EXPECT(fx.period_ms >= P[i].lo && fx.period_ms <= P[i].hi, "%s at %d: a cycle of %u ms",
               zbc_effect_name(P[i].effect), P[i].speed, (unsigned)fx.period_ms);
    }
    /* Faster at every step. */
    uint32_t last = UINT32_MAX;
    for (int sp = 0; sp <= 255; sp++) {
        strip_fx_setup(&fx, &s_rgbw, ZBC_EFFECT_RAINBOW, (uint8_t)sp, NULL);
        EXPECT(fx.period_ms <= last, "rainbow at %d is slower than at %d", sp, sp - 1);
        last = fx.period_ms;
    }
    /* A new speed keeps the effect where it was in its cycle. */
    strip_fx_t a, b;
    strip_fx_setup(&a, &s_rgbw, ZBC_EFFECT_RAINBOW, 40, NULL);
    strip_fx_setup(&b, &s_rgbw, ZBC_EFFECT_RAINBOW, 200, NULL);
    const uint32_t t  = 123456;
    const uint32_t t2 = strip_fx_retime(&a, &b, t);
    const double   pa = fmod((double)t / a.period_ms, 1.0), pb = fmod((double)t2 / b.period_ms, 1.0);
    EXPECT(fabs(pa - pb) < 0.001, "a new speed moved the rainbow from %.4f to %.4f of a turn", pa, pb);

    /* However long it has run: from the fastest to the slowest, a day no longer fits 32 bits. */
    strip_fx_setup(&a, &s_rgbw, ZBC_EFFECT_RAINBOW, 255, NULL);
    strip_fx_setup(&b, &s_rgbw, ZBC_EFFECT_RAINBOW, 0, NULL);
    for (uint32_t h = 1; h < 1190; h += 37) {
        const uint32_t ran  = h * 3600000u + 777u;
        const uint32_t then = strip_fx_retime(&a, &b, ran);
        const double   was  = (double)(ran % a.period_ms) / a.period_ms, is = (double)(then % b.period_ms) / b.period_ms;
        EXPECT(fabs(was - is) < 0.001, "after %u hours a new speed moved the rainbow from %.4f to %.4f of a turn",
               (unsigned)h, was, is);
    }
}

static void test_rainbow(void)
{
    strip_fx_t     fx;
    strip_colors_t white;
    float          x, y;
    uint8_t        buf[N * 4 + 1], later[N * 4 + 1];
    zbc_kelvin_to_xy(2700, &x, &y);
    strip_colors_xy(&s_rgbw, x, y, &white);
    strip_fx_setup(&fx, &s_rgbw, ZBC_EFFECT_RAINBOW, 128, NULL);
    const strip_geom_t g = ring(ZBC_STRIP_F_LOOP);

    /* Round the ring, the whole wheel: the hue of each pixel walks round once. */
    frame(&fx, &white, STRIP_DUTY_ONE, 0, &g, buf);
    float hue_sum = 0, last = -1;
    for (int i = 0; i <= N; i++) {
        const uint8_t *px = &buf[(i % N) * 4];
        float          px_x, px_y;
        px_luma(px, &px_x, &px_y);
        float h, sat;
        zbc_xy_to_hs(px_x, px_y, &h, &sat);
        EXPECT(sat > 60.0f, "rainbow pixel %d is pale (%.0f %%)", i % N, sat);
        if (last >= 0) {
            float d = h - last;
            d += d < -180 ? 360 : d > 180 ? -360 : 0;
            EXPECT(fabsf(d) < 40.0f, "rainbow pixel %d jumps %.0f degrees", i % N, d);
            hue_sum += d;
        }
        last = h;
        EXPECT(top_of(px) == 255, "rainbow pixel %d is not at full", i % N);
    }
    EXPECT(fabsf(fabsf(hue_sum) - 360.0f) < 5.0f, "round the ring the hue turns %.0f degrees, not once", hue_sum);

    /* It turns one ring a period: a quarter period on, a quarter of the way
     * round. */
    frame(&fx, &white, STRIP_DUTY_ONE, fx.period_ms / 4, &g, later);
    int moved = 0;
    for (int i = 0; i < N; i++) {
        moved += memcmp(&later[((i + N / 4) % N) * 4], &buf[i * 4], 4) == 0;
    }
    EXPECT(moved >= N - 2, "a quarter period on, %d of %d pixels moved a quarter round", moved, N);
    frame(&fx, &white, STRIP_DUTY_ONE, fx.period_ms, &g, later);
    EXPECT(memcmp(later, buf, N * 4) == 0, "a period on, the rainbow is not back where it was");

    /* Mirrored: the same both ways from the first pixel. */
    strip_geom_t m = ring(ZBC_STRIP_F_MIRROR);
    m.first        = 5;
    frame(&fx, &white, STRIP_DUTY_ONE, 777, &m, buf);
    for (int k = 1; k < N / 2; k++) {
        EXPECT(memcmp(&buf[((5 + k) % N) * 4], &buf[((5 + N - k) % N) * 4], 4) == 0, "mirrored rainbow: %d along "
               "is not %d back", k, k);
    }
}

/* A pixel's hue, in degrees. */
static float px_hue(const uint8_t *px)
{
    float x, y, h, sat;
    px_luma(px, &x, &y);
    zbc_xy_to_hs(x, y, &h, &sat);
    return h;
}

/* From one hue to another, the shorter way: -180 to 180. */
static float hue_step(float a, float b)
{
    const float d = b - a;
    return d < -180 ? d + 360 : d > 180 ? d - 360 : d;
}

/* Part of the rainbow at a time, for LEDs so close that all of it blends to white. */
static void test_rainbow_part(void)
{
    strip_fx_t     fx;
    strip_colors_t white;
    float          x, y;
    uint8_t        buf[N * 4 + 1], whole[N * 4 + 1];
    zbc_kelvin_to_xy(2700, &x, &y);
    strip_colors_xy(&s_rgbw, x, y, &white);
    strip_fx_setup(&fx, &s_rgbw, ZBC_EFFECT_RAINBOW, 128, NULL);

    static const uint8_t LAYOUTS[] = { 0, ZBC_STRIP_F_LOOP, ZBC_STRIP_F_MIRROR };
    for (size_t l = 0; l < sizeof(LAYOUTS); l++) {
        const bool   round = LAYOUTS[l] != 0;
        strip_geom_t g     = ring(LAYOUTS[l]);
        g.first            = round ? 5 : 0;
        /* A strip from before the setting has 0 there: the whole wheel, as 100 is. */
        frame(&fx, &white, STRIP_DUTY_ONE, 777, &g, whole);
        g.rainbow = 100;
        frame(&fx, &white, STRIP_DUTY_ONE, 777, &g, buf);
        EXPECT(memcmp(buf, whole, N * 4) == 0, "layout %d: 100 %% is not the whole rainbow", LAYOUTS[l]);

        static const uint8_t PARTS[] = { 1, 10, 30, 50, 75 };
        for (size_t p = 0; p < sizeof(PARTS); p++) {
            const float part = 3.6f * PARTS[p];     /* degrees of the wheel */
            g.rainbow        = PARTS[p];
            for (uint32_t t = 0; t < fx.period_ms; t += fx.period_ms / 40) {
                frame(&fx, &white, STRIP_DUTY_ONE, t, &g, buf);
                /* No two neighbours further apart than the part's own steps - nor, round a
                 * ring, the last LED and the first: no seam. */
                const float most = part / (round ? N / 2 : N - 1) + 12.0f;
                float       at = 0, lo = 0, hi = 0;
                for (int i = 1; i < (round ? N + 1 : N); i++) {
                    const float d = hue_step(px_hue(&buf[(i - 1) * 4]), px_hue(&buf[(i % N) * 4]));
                    EXPECT(fabsf(d) < most, "layout %d, %d %%: LED %d is %.0f degrees from the one before", LAYOUTS[l],
                           PARTS[p], i % N, d);
                    at += d;
                    lo = at < lo ? at : lo;
                    hi = at > hi ? at : hi;
                }
                EXPECT(fabsf(hi - lo - part) < 14.0f, "layout %d, %d %%: %.0f degrees of the wheel show, not %.0f",
                       LAYOUTS[l], PARTS[p], hi - lo, part);
            }
            /* Every LED still goes through all of it, once a period. */
            float turned = 0, was = -1;
            for (int s = 0; s <= 60; s++) {
                frame(&fx, &white, STRIP_DUTY_ONE, (uint32_t)((uint64_t)fx.period_ms * s / 60), &g, buf);
                const float h = px_hue(&buf[7 * 4]);
                turned += was < 0 ? 0 : hue_step(was, h);
                was = h;
            }
            EXPECT(fabsf(fabsf(turned) - 360.0f) < 5.0f, "layout %d, %d %%: an LED turns %.0f degrees a period",
                   LAYOUTS[l], PARTS[p], turned);
        }
    }
}

static void test_aurora(void)
{
    strip_fx_t     fx, own;
    strip_colors_t plain;
    float          x, y;
    uint8_t        buf[N * 4 + 1], next[N * 4 + 1];
    const strip_geom_t g = ring(ZBC_STRIP_F_LOOP);
    zbc_kelvin_to_xy(3000, &x, &y);
    strip_colors_xy(&s_rgbw, x, y, &plain);

    /* With a gradient of two shown, its colours, and only those: red and blue
     * here, never green. Without one, its own, which are mostly green. */
    const zbc_gradient_t rb = two(0, 240);
    strip_fx_setup(&fx, &s_rgbw, ZBC_EFFECT_AURORA, 255, &rb);
    strip_fx_setup(&own, &s_rgbw, ZBC_EFFECT_AURORA, 255, NULL);
    const zbc_gradient_t one = { .n = 1, .x = { rb.x[0] }, .y = { rb.y[0] } };
    strip_fx_t           single;
    strip_fx_setup(&single, &s_rgbw, ZBC_EFFECT_AURORA, 255, &one);
    EXPECT(memcmp(&single.table, &own.table, sizeof(own.table)) == 0, "a plain colour is not an aurora's colours");

    long green_rb = 0, green_own = 0, lit = 0;
    for (uint32_t t = 0; t < 60000; t += 997) {
        frame(&fx, &plain, STRIP_DUTY_ONE, t, &g, buf);
        for (int i = 0; i < N; i++) {
            green_rb += buf[i * 4 + 1];
            lit += top_of(&buf[i * 4]) > 0;
            /* Never darker than a quarter of the level's light. */
            EXPECT(top_of(&buf[i * 4]) >= 60, "aurora pixel %d at %u ms is at %d", i, (unsigned)t, top_of(&buf[i * 4]));
        }
        frame(&own, &plain, STRIP_DUTY_ONE, t, &g, buf);
        for (int i = 0; i < N; i++) {
            green_own += buf[i * 4 + 1];
        }
    }
    EXPECT(green_rb == 0, "an aurora in red and blue showed green (%ld)", green_rb);
    EXPECT(green_own > 50L * lit, "an aurora of its own colours is hardly green (%ld over %ld pixels)", green_own, lit);

    /* Its colours vary along the ring and over time. */
    int differ = 0;
    frame(&own, &plain, STRIP_DUTY_ONE, 5000, &g, buf);
    for (int i = 1; i < N; i++) {
        differ += memcmp(&buf[i * 4], &buf[0], 4) != 0;
    }
    EXPECT(differ > N / 2, "an aurora is one colour round the ring");

    /* Smooth: from one frame to the next, at its fastest, little changes. */
    int worst = 0;
    for (uint32_t t = 0; t < 30000; t += 20) {
        frame(&own, &plain, STRIP_DUTY_ONE, t, &g, buf);
        frame(&own, &plain, STRIP_DUTY_ONE, t + 20, &g, next);
        for (int k = 0; k < N * 4; k++) {
            const int d = abs(buf[k] - next[k]);
            worst = d > worst ? d : worst;
        }
    }
    EXPECT(worst <= 12, "an aurora frame changes a byte by %d from the one before", worst);
}

static void test_flicker(void)
{
    strip_fx_t     candle, fire;
    strip_colors_t warm;
    float          x, y;
    uint8_t        buf[N * 4 + 1], plain[N * 4 + 1];
    const strip_geom_t g = ring(ZBC_STRIP_F_LOOP);
    zbc_kelvin_to_xy(2200, &x, &y);
    strip_colors_xy(&s_rgbw, x, y, &warm);
    strip_render(NULL, &warm, STRIP_MIX_ONE, STRIP_DUTY_ONE, &g, plain);
    const float full = px_luma(plain, NULL, NULL);
    float       wx, wy;
    px_luma(plain, &wx, &wy);

    strip_fx_setup(&candle, &s_rgbw, ZBC_EFFECT_CANDLE, 128, NULL);
    strip_fx_setup(&fire, &s_rgbw, ZBC_EFFECT_FIREPLACE, 128, NULL);
    float cmin = 2, cmax = 0, fmin = 2, fmax = 0;
    /* How red a fire's pixel is against how bright: dimmer is redder. */
    double sum_l = 0, sum_r = 0, sum_lr = 0;
    long   n = 0;
    for (uint32_t t = 0; t < 20000; t += 37) {
        frame(&candle, &warm, STRIP_DUTY_ONE, t, &g, buf);
        for (int i = 0; i < N; i++) {
            float       px_x, px_y;
            const float l = px_luma(&buf[i * 4], &px_x, &px_y) / full;
            cmin = l < cmin ? l : cmin;
            cmax = l > cmax ? l : cmax;
            EXPECT(fabsf(px_x - wx) < 0.01f && fabsf(px_y - wy) < 0.01f, "a candle pixel moved from the colour to "
                   "(%.3f, %.3f)", px_x, px_y);
        }
        frame(&fire, &warm, STRIP_DUTY_ONE, t, &g, buf);
        for (int i = 0; i < N; i++) {
            const uint8_t *px = &buf[i * 4];
            float          px_x, px_y;
            const float    l  = px_luma(px, &px_x, &px_y);
            EXPECT(px_x > wx + 0.004f, "a fire pixel at %.3f is no warmer than the light's %.3f", px_x, wx);
            fmin = l / full < fmin ? l / full : fmin;
            fmax = l / full > fmax ? l / full : fmax;
            const double r = (double)px[0] / (px[0] + px[1] + px[3] + 1);
            sum_l += l;
            sum_r += r;
            sum_lr += (double)l * r;
            n++;
        }
    }
    /* The brightness is the strongest LED's: a fire's embers have none of the
     * white LED, so their light is less than the level's even at full. */
    EXPECT(cmin >= 0.68f && cmax <= 1.01f && cmax - cmin > 0.12f, "a candle runs %.2f to %.2f of the light", cmin,
           cmax);
    EXPECT(fmin < cmin && fmax <= 1.01f && fmax - fmin > 0.3f, "a fire runs %.2f to %.2f of the light", fmin, fmax);
    const double cov = sum_lr / n - (sum_l / n) * (sum_r / n);
    EXPECT(cov < 0, "a fire does not redden as it dims (%g)", cov);
}

static void test_sparkle(void)
{
    strip_fx_t     fx;
    strip_colors_t blue;
    uint8_t        buf[N * 4 + 1];
    const strip_geom_t g = ring(ZBC_STRIP_F_LOOP);
    strip_colors_xy(&s_rgbw, 0.135f, 0.06f, &blue);      /* the blue LED's own */
    strip_fx_setup(&fx, &s_rgbw, ZBC_EFFECT_SPARKLE, 128, NULL);

    /* Flashes are of the white LED, over blue, and as many as the speed says. */
    long flashes = 0;
    int  most    = 0;
    int  was[N]  = { 0 };
    const uint32_t span = 60000;
    for (uint32_t t = 0; t < span; t += 10) {
        frame(&fx, &blue, STRIP_DUTY_ONE, t, &g, buf);
        int now = 0;
        for (int i = 0; i < N; i++) {
            const int w = buf[i * 4 + 3];
            now += w > 0;
            if (w > 0 && was[i] == 0) {
                flashes++;
            }
            /* A flash only fades: none brightens once it has begun. */
            EXPECT(!(was[i] > 0 && w > was[i]), "pixel %d brightened from %d to %d", i, was[i], w);
            was[i] = w;
        }
        most = now > most ? now : most;
    }
    const double want = (double)span / fx.period_ms;
    EXPECT(flashes > want * 0.6 && flashes < want * 1.4, "%ld flashes in a minute, not about %.0f", flashes, want);
    EXPECT(most <= 8, "%d pixels flashed at once", most);
    /* Between flashes, the colour, dimmed. */
    frame(&fx, &blue, STRIP_DUTY_ONE, 0, &g, buf);
    for (int i = 0; i < N; i++) {
        if (buf[i * 4 + 3] == 0) {
            EXPECT(buf[i * 4 + 2] >= 110 && buf[i * 4 + 2] <= 120 && buf[i * 4] == 0, "a dark pixel is %d %d %d",
                   buf[i * 4], buf[i * 4 + 1], buf[i * 4 + 2]);
        }
    }
    /* An RGB strip's sparkle is its three LEDs together. */
    strip_fx_t rgb;
    strip_fx_setup(&rgb, &s_rgb, ZBC_EFFECT_SPARKLE, 255, NULL);
    EXPECT(rgb.white[0] == STRIP_ONE && rgb.white[1] == STRIP_ONE && rgb.white[2] == STRIP_ONE && rgb.white[3] == 0,
           "an RGB strip's sparkle is not its white");
}

static void test_all(void)
{
    strip_colors_t c;
    const zbc_gradient_t g2 = two(30, 200);
    strip_colors_gradient(&s_rgbw, &g2, true, &c);
    uint8_t      buf[N * 4 + 1], dim[N * 4 + 1], plain[N * 4 + 1];
    const int    effects[] = { ZBC_EFFECT_RAINBOW, ZBC_EFFECT_AURORA, ZBC_EFFECT_CANDLE, ZBC_EFFECT_FIREPLACE,
                               ZBC_EFFECT_SPARKLE };
    const strip_geom_t g = ring(ZBC_STRIP_F_LOOP);
    for (size_t e = 0; e < sizeof(effects) / sizeof(effects[0]); e++) {
        strip_fx_t fx;
        strip_fx_setup(&fx, &s_rgbw, effects[e], 128, &g2);
        EXPECT((ZBC_EFFECTS_STRIP & ZBC_EFFECT_BIT(effects[e])) != 0, "%s is not a strip's",
               zbc_effect_name(effects[e]));
        for (uint32_t t = 0; t < 10000; t += 333) {
            /* Dark is dark. */
            frame(&fx, &c, 0, t, &g, buf);
            for (int k = 0; k < N * 4; k++) {
                EXPECT(buf[k] == 0, "%s off: byte %d is %d", zbc_effect_name(effects[e]), k, buf[k]);
            }
            /* Dimmer at a lower level, pixel by pixel, and lit at the lowest. */
            frame(&fx, &c, STRIP_DUTY_ONE, t, &g, buf);
            frame(&fx, &c, duty_of(127), t, &g, dim);
            for (int i = 0; i < N; i++) {
                EXPECT(top_of(&dim[i * 4]) <= top_of(&buf[i * 4]) / 3 + 1, "%s at level 127: pixel %d is %d of %d",
                       zbc_effect_name(effects[e]), i, top_of(&dim[i * 4]), top_of(&buf[i * 4]));
            }
            frame(&fx, &c, duty_of(1), t, &g, dim);
            for (int i = 0; i < N; i++) {
                EXPECT(top_of(&dim[i * 4]) >= 1, "%s at level 1: pixel %d is dark", zbc_effect_name(effects[e]), i);
            }
        }
    }
    /* No effect is the plain frame. */
    strip_fx_t none;
    strip_fx_setup(&none, &s_rgbw, ZBC_EFFECT_NONE, 128, NULL);
    for (int level = 1; level <= 254; level += 23) {
        frame(&none, &c, duty_of(level), 4321, &g, buf);
        strip_render(NULL, &c, STRIP_MIX_ONE, duty_of(level), &g, plain);
        EXPECT(memcmp(buf, plain, N * 4) == 0, "no effect at level %d is not the plain frame", level);
    }
    /* The blend in from what was shown. */
    uint8_t a[8] = { 0, 255, 100, 7, 0, 0, 0, 0 }, b[8] = { 255, 0, 100, 9, 0, 0, 0, 0 }, m[8];
    memcpy(m, b, 8);
    strip_bytes_blend(a, m, 8, 0);
    EXPECT(memcmp(m, a, 8) == 0, "a blend not begun is the frame before");
    memcpy(m, b, 8);
    strip_bytes_blend(a, m, 8, STRIP_MIX_ONE);
    EXPECT(memcmp(m, b, 8) == 0, "a blend over is the new frame");
    memcpy(m, b, 8);
    strip_bytes_blend(a, m, 8, 500);
    EXPECT(m[0] == 128 && m[1] == 128 && m[2] == 100 && m[3] == 8, "halfway is %d %d %d %d", m[0], m[1], m[2], m[3]);
}

static void test_noise(void)
{
    /* Value noise: in range, smooth, the same for the same input, and round a
     * ring of `wrap` cells with no seam. */
    uint32_t lo = 65535, hi = 0;
    for (uint32_t x = 0; x < 3u * 65536u; x += 997) {
        const uint32_t v = fx_noise(42, x, 3, 123456);
        lo = v < lo ? v : lo;
        hi = v > hi ? v : hi;
        EXPECT(v == fx_noise(42, x, 3, 123456), "noise is not the same twice");
        const uint32_t w = fx_noise(42, x + 997, 3, 123456);
        EXPECT((v > w ? v - w : w - v) < 4000, "noise jumps %u in a step", (unsigned)(v > w ? v - w : w - v));
    }
    EXPECT(hi < 65536 && hi - lo > 20000, "noise spans %u to %u", (unsigned)lo, (unsigned)hi);
    EXPECT(fx_noise(42, 0, 3, 777) == fx_noise(42, 3u * 65536u, 3, 777), "noise round a ring has a seam");
    EXPECT(fx_smooth(0) == 0 && fx_smooth(65536) == 65536 && fx_smooth(32768) == 32768, "the smooth step");
}

int main(void)
{
    strip_model_init(&s_rgbw, true, 2700, NULL);
    strip_model_init(&s_rgb, false, 2700, NULL);
    test_noise();
    test_speeds();
    test_rainbow();
    test_rainbow_part();
    test_aurora();
    test_flicker();
    test_sparkle();
    test_all();
    if (failures) {
        printf("\n%d of %ld checks failed\n", failures, checks);
        return 1;
    }
    printf("%ld checks passed\n", checks);
    return 0;
}
