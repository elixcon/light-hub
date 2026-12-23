#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/mcpwm_prelude.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_rom_gpio.h"
#include "esp_timer.h"
#include "hal/ledc_periph.h"
#include "hal/mcpwm_ll.h"
#include "soc/soc_caps.h"

#include "buttons.h"
#include "colorspace.h"
#include "led_mix.h"
#include "led_strip_out.h"
#include "light_db.h"
#include "local_lights.h"
#include "settings.h"
#include "state_rev.h"

static const char *TAG = "local_lights";

/* light_math.h plans against these numbers without knowing the chip; this is
 * where the chip is known. */
_Static_assert(ZBC_PWM_LEDC_CHANNELS <= SOC_LEDC_CHANNEL_NUM, "more LEDC channels planned than the chip has");
_Static_assert(ZBC_PWM_LEDC_TIMERS <= LEDC_TIMER_MAX, "more LEDC timers planned than the chip has");
_Static_assert(ZBC_PWM_RES_MAX <= SOC_LEDC_TIMER_BIT_WIDTH, "PWM resolution beyond the timer width");
_Static_assert(ZBC_PWM_MCPWM_UNITS <= MCPWM_LL_GET(TIMERS_PER_GROUP) &&
                   ZBC_PWM_MCPWM_UNITS <= MCPWM_LL_GET(OPERATORS_PER_GROUP),
               "more MCPWM units planned than the chip has");
_Static_assert(MCPWM_LL_GET(GENERATORS_PER_OPERATOR) == 2 && MCPWM_LL_GET(COMPARATORS_PER_OPERATOR) >= 2,
               "an MCPWM unit is planned as two outputs with a comparator each");

#define LEDC_MODE        LEDC_LOW_SPEED_MODE
#define TICK_MS          10                     /* 100 Hz while something is fading */
#define FADE_LATE_US     (2 * TICK_MS * 1000)   /* a tick this far behind skipped one */
#define FADE_OFF_DS      8                      /* what OffWithEffect 0x00/0x00 does */
#define SAVE_AFTER_US    (10 * 1000000LL)       /* a slider drag is one flash write */

/* >>> host-test region: cwww <<< */
uint8_t zbc_pwm_resolution(uint32_t hz)
{
    if (hz == 0) {
        return 0;
    }
    const uint32_t ratio = ZBC_PWM_CLK_HZ / hz;
    uint8_t        res   = 0;
    while (res < ZBC_PWM_RES_MAX && (1u << (res + 1)) <= ratio) {
        res++;
    }
    return res;
}

_Static_assert(ZBC_PWM_MCPWM_CLK_HZ == 2 * ZBC_PWM_CLK_HZ, "an MCPWM tick is no longer half an LEDC count");

uint32_t zbc_mcpwm_peak(uint32_t hz, uint32_t *divider)
{
    uint32_t div = 0, peak = 0;
    if (hz != 0) {
        /* LEDC's period at hz, to the tick. LEDC counts 2^bits of its clock
         * divided in 256ths, a divider the driver rounds (ledc_calculate_divisor).
         * Up and down, at twice that clock, the same time is peak * divider: the
         * smallest divider that splits it into a count that fits. bits is 12 or
         * more, so 2^(bits - 8) divides it, and some power of two up to that
         * always fits. */
        const uint32_t bits   = zbc_pwm_resolution(hz);
        const uint64_t step   = (uint64_t)hz << bits;
        const uint64_t div256 = (((uint64_t)ZBC_PWM_CLK_HZ << 8) + step / 2) / step;
        const uint64_t ticks  = (div256 << bits) >> 8;
        do {
            div++;
        } while ((ticks % div != 0 || ticks / div > ZBC_PWM_MCPWM_PEAK_MAX) && div < 256);
        peak = (uint32_t)(ticks / div);
    }
    if (divider) {
        *divider = div;
    }
    return peak;
}

zbc_mcpwm_out_t zbc_mcpwm_out(uint32_t d, uint32_t peak, bool at_peak)
{
    /* High for 2d ticks of the 2 * peak in a period: d either side of the zero,
     * or of the peak. Dark and full are forced, with the compare value of a
     * count from them: the output resumes from that when the force lets go. */
    const uint32_t lit = d < 1 ? 1 : d > peak - 1 ? peak - 1 : d;
    const int8_t   force = d == 0 ? 0 : d >= peak ? 1 : -1;
    return (zbc_mcpwm_out_t){ .force = force, .cmp = at_peak ? peak - lit : lit };
}

/* The light a level gives, 0-1. CIE 1931: level is lightness L* (0-100), and
 * the light output it takes is the inverse of the L* curve. A linear duty would
 * spend the whole bottom third of the range looking nearly full. */
static double level_light(int64_t level_milli)
{
    if (level_milli <= 0) {
        return 0.0;
    }
    const double l = (double)level_milli / 2540.0;
    if (l <= 8.0) {
        return l / 903.2963;
    }
    const double t = (l + 16.0) / 116.0;
    return t * t * t;   /* pow(t, 3.0) pulled the whole of libm's pow into both images for a cube */
}

uint32_t zbc_level_to_duty(uint32_t level_milli, uint32_t max)
{
    if (level_milli == 0) {
        return 0;
    }
    if (level_milli >= 254000u) {
        return max;
    }
    const double y = level_light(level_milli);
    uint32_t     d = (uint32_t)(y * (double)max + 0.5);
    if (d == 0) {
        d = 1;                    /* lit is lit, however dim */
    }
    return d > max ? max : d;
}

void zbc_cwww_mix(uint32_t duty, uint32_t mireds, uint32_t cold_m, uint32_t warm_m,
                  uint8_t mix, uint32_t *dc, uint32_t *dw)
{
    /* How cold, as the fraction num/den: 1 at the cold white's own temperature,
     * 0 at the warm white's. Integer, so the ends are exact. */
    uint64_t num = 1, den = 2;
    if (warm_m > cold_m) {
        const uint32_t m = mireds < cold_m ? cold_m : (mireds > warm_m ? warm_m : mireds);
        num = warm_m - m;
        den = warm_m - cold_m;
    }
    if (mix == ZBC_MIX_FULL) {
        const uint64_t c = (2 * (uint64_t)duty * num + den / 2) / den;
        const uint64_t w = (2 * (uint64_t)duty * (den - num) + den / 2) / den;
        *dc = (uint32_t)(c > duty ? duty : c);
        *dw = (uint32_t)(w > duty ? duty : w);
    } else {
        *dc = (uint32_t)(((uint64_t)duty * num + den / 2) / den);
        *dw = duty - *dc;         /* exactly the brightness, not a rounding either way */
    }
}

void zbc_mix3(uint32_t duty, uint32_t mireds, uint32_t cold_m, uint32_t neutral_m, uint32_t warm_m,
              uint8_t mix, uint32_t out[3])
{
    const uint8_t  how = mix == ZBC_MIX_FULL ? ZBC_MIX_FULL : ZBC_MIX_CONSTANT;
    const uint32_t m   = mireds < cold_m ? cold_m : (mireds > warm_m ? warm_m : mireds);
    /* Between the two LEDs either side, as a two-channel light between its own:
     * at the neutral LED's own temperature both sides give it alone, so the
     * light does not jump as the colour temperature crosses it. */
    if (m <= neutral_m) {
        zbc_cwww_mix(duty, m, cold_m, neutral_m, how, &out[ZBC_CH_COLD], &out[ZBC_CH_NEUTRAL]);
        out[ZBC_CH_WARM] = 0;
    } else {
        zbc_cwww_mix(duty, m, neutral_m, warm_m, how, &out[ZBC_CH_NEUTRAL], &out[ZBC_CH_WARM]);
        out[ZBC_CH_COLD] = 0;
    }
}

bool zbc_mix_curve_valid(const zbc_mix_curve_t *c)
{
    if (c->n == 0) {
        return true;
    }
    if (c->n < 2 || c->n > ZBC_MIX_MAX_POINTS || c->x[0] != 1 || c->x[c->n - 1] != 100) {
        return false;
    }
    for (int i = 0; i < c->n; i++) {
        if (c->y[i] > 100 || (i > 0 && c->x[i] <= c->x[i - 1])) {
            return false;
        }
    }
    return true;
}

float zbc_mix_position(uint32_t mireds, uint32_t cold_m, uint32_t warm_m)
{
    if (warm_m <= cold_m) {
        return 50.5f;
    }
    const uint32_t m = mireds < cold_m ? cold_m : (mireds > warm_m ? warm_m : mireds);
    return 1.0f + 99.0f * (float)(warm_m - m) / (float)(warm_m - cold_m);
}

void zbc_mix_custom(uint32_t duty, uint32_t mireds, uint32_t cold_m, uint32_t warm_m,
                    const zbc_mix_curve_t curves[], int nch, uint32_t out[])
{
    const float at = zbc_mix_position(mireds, cold_m, warm_m);
    for (int i = 0; i < nch; i++) {
        const zbc_mix_curve_t *c = &curves[i];
        if (c->n < 2) {
            out[i] = 0;               /* no curve: this channel is not part of the mix */
            continue;
        }
        float ys[ZBC_MIX_MAX_POINTS];
        for (int k = 0; k < c->n; k++) {
            ys[k] = (float)c->y[k];
        }
        float pct = zbc_pchip(c->x, ys, c->n, at);
        pct       = pct < 0.0f ? 0.0f : (pct > 100.0f ? 100.0f : pct);
        const uint32_t d = (uint32_t)((float)duty * pct / 100.0f + 0.5f);
        out[i] = d > duty ? duty : d;
    }
}

/* A pulse of d counts centred on c2/2 (twice the centre, so a centre between two
 * counts is exact), on the circle of one period. */
static zbc_pwm_out_t place_pulse(uint32_t d, uint32_t c2, uint32_t max)
{
    if (d == 0) {
        return (zbc_pwm_out_t){ .hpoint = 0, .duty = 0, .invert = false };
    }
    if (d >= max) {
        /* Flat, in the form the pulses just below it take: a change of form costs
         * one wrong period (apply_pwm_locked), and must not come at full. Dark
         * needs no such care - a one-count pulse always fits. */
        const zbc_pwm_out_t below = place_pulse(max - 1, c2, max);
        return below.invert ? (zbc_pwm_out_t){ .hpoint = below.hpoint, .duty = 0, .invert = true }
                            : (zbc_pwm_out_t){ .hpoint = 0, .duty = max, .invert = false };
    }
    const uint32_t start = (uint32_t)((((uint64_t)c2 + 4 * (uint64_t)max - d) / 2) % max);
    if (start + d <= max) {
        return (zbc_pwm_out_t){ .hpoint = start, .duty = d, .invert = false };
    }
    /* It would run past the end of the period. A high interval that wraps is the
     * inverse of the low interval between its two halves, and that one does not
     * wrap - so the channel is inverted and given the gap instead. LEDC is never
     * asked for hpoint + duty > max. */
    return (zbc_pwm_out_t){ .hpoint = start + d - max, .duty = max - d, .invert = true };
}

/* a / b rounded towards minus infinity, b > 0. */
static int64_t floor_div(int64_t a, int64_t b)
{
    return a >= 0 ? a / b : -((-a + b - 1) / b);
}

void zbc_pwm_place_n(const uint32_t d_in[], int n, uint32_t max, uint32_t shift, zbc_pwm_out_t out[])
{
    uint32_t d[ZBC_PWM_MAX_LIGHT_CH];
    int64_t  total = 0;
    int      lit   = 0;
    n     = n > ZBC_PWM_MAX_LIGHT_CH ? ZBC_PWM_MAX_LIGHT_CH : n;
    shift = shift % max;
    for (int i = 0; i < n; i++) {
        d[i] = d_in[i] > max ? max : d_in[i];
        total += d[i];
        lit += d[i] > 0;
    }

    /* The lit pulses one after another from `shift`, each a lit-th of the dark
     * time after the last, which may be negative when they cannot all fit. Two
     * lit pulses therefore have their centres exactly half a period apart, and
     * at shift 0 a pair whose duties fit never wraps - every constant mix. The
     * centre is worked out doubled and times `lit`, so it stays an integer. */
    const int64_t dark   = (int64_t)max - total;
    int64_t       before = 0;
    int           k      = 0;
    for (int i = 0; i < n; i++) {
        if (d[i] == 0) {
            out[i] = place_pulse(0, 0, max);
            continue;
        }
        const int64_t scaled = 2 * (int64_t)lit * ((int64_t)shift + before) + 2 * (int64_t)k * dark +
                               (int64_t)lit * d[i];
        int64_t c2 = floor_div(scaled, lit) % (2 * (int64_t)max);
        if (c2 < 0) {
            c2 += 2 * (int64_t)max;
        }
        out[i] = place_pulse(d[i], (uint32_t)c2, max);
        before += d[i];
        k++;
    }
}

void zbc_pwm_place(uint32_t dc, uint32_t dw, uint32_t max, uint32_t shift,
                   zbc_pwm_out_t *cold, zbc_pwm_out_t *warm)
{
    const uint32_t d[2] = { dc, dw };
    zbc_pwm_out_t  o[2];
    zbc_pwm_place_n(d, 2, max, shift, o);
    *cold = o[0];
    *warm = o[1];
}

uint16_t zbc_mcpwm_unit_deg(const zbc_pwm_slot_t *s, int c)
{
    const unsigned centre = s->phase_deg + (c == 1 ? 180u : 0u);
    /* Half a period back from a pulse centred on the peak is half a period on. */
    return (uint16_t)((centre + ((s->peak >> c) & 1u ? 180u : 0u)) % 360u);
}

static int light_nch(uint8_t chans)
{
    return chans < 1 ? 1 : (chans > ZBC_PWM_MAX_LIGHT_CH ? ZBC_PWM_MAX_LIGHT_CH : chans);
}

/* Whether the j-th of the k PWM lights is on MCPWM in the split `mc`. The
 * last light is the lowest bit, so counting the splits up moves the later
 * lights first. */
static bool on_mcpwm(uint32_t mc, int k, int j)
{
    return (mc >> (k - 1 - j)) & 1u;
}

/* LEDC: the lights of idx[] that `mc` leaves it, planned as zbc_pwm_plan did
 * before there was MCPWM. False when they do not fit. */
static bool plan_ledc(const uint16_t hz[], const uint8_t chans[], const int idx[], int k, uint32_t mc,
                      zbc_pwm_slot_t out[], uint16_t timer_hz[ZBC_PWM_LEDC_TIMERS])
{
    for (int t = 0; t < ZBC_PWM_LEDC_TIMERS; t++) {
        timer_hz[t] = 0;
    }
    int channels = 0;
    for (int j = 0; j < k; j++) {
        if (on_mcpwm(mc, k, j)) {
            continue;
        }
        const int i     = idx[j];
        int       timer = -1;
        for (int t = 0; t < ZBC_PWM_LEDC_TIMERS && timer < 0; t++) {
            if (timer_hz[t] == hz[i]) {
                timer = t;
            }
        }
        for (int t = 0; t < ZBC_PWM_LEDC_TIMERS && timer < 0; t++) {
            if (timer_hz[t] == 0) {
                timer = t;
            }
        }
        const int nch = light_nch(chans[i]);
        if (timer < 0 || channels + nch > ZBC_PWM_LEDC_CHANNELS) {
            return false;
        }
        timer_hz[timer] = hz[i];
        out[i] = (zbc_pwm_slot_t){ .timer = (int8_t)timer, .ch = { -1, -1, -1 } };
        for (int c = 0; c < nch; c++) {
            out[i].ch[c] = (int8_t)(channels + c);
        }
        channels += nch;
    }

    /* The lights on one timer share its period, so their pulses are spread over
     * it. Only dimmable lights: evenly, 0/180, 0/120/240. With a tunable white
     * light, whose two pulses are half a period apart, the period is cut into
     * an even number of places, one per pulse (a spare one when the count is
     * odd); tunable white lights take the pairs half a period apart in order -
     * two at 0 and 90 degrees, three at 0, 60 and 120 - and dimmable lights the
     * places left, a pair's two halves first. A three-channel light counts as a
     * pair: in a constant mix two of its channels are lit, half a period apart.
     * Light by light, in table order, so the first one is always at 0. */
    for (int t = 0; t < ZBC_PWM_LEDC_TIMERS; t++) {
        unsigned pairs_used = 0, singles = 0;
        for (int j = 0; j < k; j++) {
            const zbc_pwm_slot_t *s = &out[idx[j]];
            if (!on_mcpwm(mc, k, j) && s->timer == t) {
                pairs_used += s->ch[1] >= 0;
                singles    += s->ch[1] < 0;
            }
        }
        if (pairs_used == 0) {
            unsigned m = 0;
            for (int j = 0; j < k; j++) {
                if (!on_mcpwm(mc, k, j) && out[idx[j]].timer == t) {
                    out[idx[j]].phase_deg = (uint16_t)(360u * m++ / singles);
                }
            }
            continue;
        }
        const unsigned places = (2 * pairs_used + singles + 1) / 2 * 2;
        const unsigned half   = places / 2;
        unsigned       pair = 0, left = 0;
        for (int j = 0; j < k; j++) {
            zbc_pwm_slot_t *s = &out[idx[j]];
            if (on_mcpwm(mc, k, j) || s->timer != t) {
                continue;
            }
            unsigned place;
            if (s->ch[1] >= 0) {
                place = pair++;
            } else {
                /* The places no pair took: pairs_used, its partner, the next... */
                place = pairs_used + left / 2 + (left % 2 ? half : 0);
                left++;
            }
            s->phase_deg = (uint16_t)(360u * place / places);
        }
    }
    return true;
}

/* A unit at `hz` with its second output free, not `skip`; -1 when there is
 * none. A unit always fills its first output first. */
static int mc_unit_half(const uint16_t unit_hz[], const int8_t owner[][2], uint16_t hz, int skip)
{
    for (int u = 0; u < ZBC_PWM_MCPWM_UNITS; u++) {
        if (u != skip && unit_hz[u] == hz && owner[u][1] < 0) {
            return u;
        }
    }
    return -1;
}

/* A unit no light uses yet, not `skip`; -1 when there is none. */
static int mc_unit_free(const uint16_t unit_hz[], int skip)
{
    for (int u = 0; u < ZBC_PWM_MCPWM_UNITS; u++) {
        if (u != skip && unit_hz[u] == 0) {
            return u;
        }
    }
    return -1;
}

/* MCPWM: the lights of idx[] that `mc` gives it, in table order. A tunable
 * white light takes a unit, its first channel centred on the unit's zero and
 * its second on the peak. A dimmable light takes the second output of a unit
 * at its frequency, or a unit. A three-channel light takes a unit and one more
 * output at its frequency, centred where its first channel is, so that unit is
 * locked to the same phase. Units locked together count as one, and those at
 * one frequency are spread over half the period - two at 0 and 90 degrees,
 * three at 0, 60 and 120 - as LEDC spreads tunable white lights. False when the
 * lights do not fit. */
static bool plan_mcpwm(const uint16_t hz[], const uint8_t chans[], const int idx[], int k, uint32_t mc,
                       zbc_pwm_slot_t out[], uint16_t unit_hz[ZBC_PWM_MCPWM_UNITS])
{
    enum { UNITS = ZBC_PWM_MCPWM_UNITS };
    int8_t  owner[UNITS][2];          /* the light (as j) on each output, -1 when free */
    int8_t  role[UNITS][2];           /* which of its channels */
    uint8_t lock[UNITS];              /* the lowest unit it is locked to */
    for (int u = 0; u < UNITS; u++) {
        unit_hz[u]  = 0;
        owner[u][0] = owner[u][1] = -1;
        role[u][0]  = role[u][1] = 0;
        lock[u]     = (uint8_t)u;
    }

    for (int j = 0; j < k; j++) {
        if (!on_mcpwm(mc, k, j)) {
            continue;
        }
        const int i   = idx[j];
        const int nch = light_nch(chans[i]);
        int       u, v = -1;
        if (nch == 1) {
            u = mc_unit_half(unit_hz, owner, hz[i], -1);
            u = u >= 0 ? u : mc_unit_free(unit_hz, -1);
        } else {
            u = mc_unit_free(unit_hz, -1);
            if (u >= 0 && nch == 3) {
                v = mc_unit_half(unit_hz, owner, hz[i], u);
                v = v >= 0 ? v : mc_unit_free(unit_hz, u);
                if (v < 0) {
                    return false;
                }
            }
        }
        if (u < 0) {
            return false;
        }
        out[i] = (zbc_pwm_slot_t){ .timer = (int8_t)(ZBC_PWM_LEDC_TIMERS + u), .ch = { -1, -1, -1 } };
        unit_hz[u] = hz[i];
        for (int c = 0; c < nch && c < 2; c++) {
            const int o = nch == 1 && owner[u][0] >= 0 ? 1 : c;
            owner[u][o] = (int8_t)j;
            role[u][o]  = (int8_t)c;
            out[i].ch[c] = (int8_t)(ZBC_PWM_LEDC_CHANNELS + 2 * u + o);
        }
        if (v >= 0) {
            const int o = owner[v][0] >= 0 ? 1 : 0;
            unit_hz[v]   = hz[i];
            owner[v][o]  = (int8_t)j;
            role[v][o]   = 2;
            out[i].ch[2] = (int8_t)(ZBC_PWM_LEDC_CHANNELS + 2 * v + o);
            const uint8_t from = lock[u] > lock[v] ? lock[u] : lock[v];
            const uint8_t to   = lock[u] > lock[v] ? lock[v] : lock[u];
            for (int w = 0; w < UNITS; w++) {
                lock[w] = lock[w] == from ? to : lock[w];
            }
        }
    }

    /* Where each output's pulse is centred. A tunable white light's second
     * channel on the peak, its first and third on the zero; then a dimmable
     * light opposite the other output of its unit, or on the zero alone. */
    bool at_peak[UNITS][2], known[UNITS][2];
    for (int u = 0; u < UNITS; u++) {
        for (int o = 0; o < 2; o++) {
            const int j = owner[u][o];
            known[u][o]   = j >= 0 && light_nch(chans[idx[j]]) > 1;
            at_peak[u][o] = known[u][o] && role[u][o] == 1;
        }
    }
    for (int u = 0; u < UNITS; u++) {
        for (int o = 0; o < 2; o++) {
            if (owner[u][o] >= 0 && !known[u][o]) {
                at_peak[u][o] = known[u][1 - o] && !at_peak[u][1 - o];
                known[u][o]   = true;
            }
        }
    }

    uint16_t deg[UNITS] = { 0 };
    for (int u = 0; u < UNITS; u++) {
        unsigned count = 0, rank = 0;
        for (int w = 0; w < UNITS; w++) {
            if (unit_hz[u] && unit_hz[w] == unit_hz[u] && lock[w] == w) {
                count++;
                rank += w < lock[u];
            }
        }
        deg[u] = count ? (uint16_t)(180u * rank / count) : 0;
    }
    for (int u = 0; u < UNITS; u++) {
        for (int o = 0; o < 2; o++) {
            if (owner[u][o] < 0) {
                continue;
            }
            zbc_pwm_slot_t *s = &out[idx[owner[u][o]]];
            s->peak |= (uint8_t)(at_peak[u][o] << role[u][o]);
            if (role[u][o] == 0) {
                s->phase_deg = (uint16_t)((deg[u] + (at_peak[u][o] ? 180 : 0)) % 360);
            }
        }
    }
    return true;
}

const char *zbc_pwm_plan(const uint16_t hz[], const uint8_t chans[], size_t n, zbc_pwm_slot_t out[],
                         uint16_t timer_hz[ZBC_PWM_TIMERS])
{
    for (int t = 0; t < ZBC_PWM_TIMERS; t++) {
        timer_hz[t] = 0;
    }
    int idx[ZBC_PWM_CHANNELS];      /* the lights that take PWM; each takes a channel at least */
    int k = 0, channels = 0;
    for (size_t i = 0; i < n; i++) {
        out[i] = (zbc_pwm_slot_t){ .timer = -1, .ch = { -1, -1, -1 } };
        if (hz[i] == 0) {
            continue;
        }
        if (hz[i] < ZBC_PWM_HZ_MIN || hz[i] > ZBC_PWM_HZ_MAX) {
            return "the PWM frequency must be 100-19531 Hz";
        }
        channels += light_nch(chans[i]);
        if (channels > ZBC_PWM_CHANNELS) {
            return "no PWM channel left - the chip has 12: a three-channel light takes 3, a tunable white "
                   "light 2, a dimmable one 1";
        }
        idx[k++] = (int)i;
    }

    /* Every split of the lights between the two, LEDC taking the earlier lights
     * as long as any split lets it: at most 4096, and most cut short by the
     * channel count. */
    for (uint32_t mc = 0; mc < (1u << k); mc++) {
        int on_ledc = 0, on_mc = 0;
        for (int j = 0; j < k; j++) {
            if (on_mcpwm(mc, k, j)) {
                on_mc += light_nch(chans[idx[j]]);
            } else {
                on_ledc += light_nch(chans[idx[j]]);
            }
        }
        if (on_ledc <= ZBC_PWM_LEDC_CHANNELS && on_mc <= 2 * ZBC_PWM_MCPWM_UNITS &&
            plan_ledc(hz, chans, idx, k, mc, out, timer_hz) &&
            plan_mcpwm(hz, chans, idx, k, mc, out, timer_hz + ZBC_PWM_LEDC_TIMERS)) {
            return NULL;
        }
    }

    int freqs = 0;
    for (int j = 0; j < k; j++) {
        bool seen = false;
        for (int m = 0; m < j && !seen; m++) {
            seen = hz[idx[m]] == hz[idx[j]];
        }
        freqs += !seen;
        out[idx[j]] = (zbc_pwm_slot_t){ .timer = -1, .ch = { -1, -1, -1 } };
    }
    for (int t = 0; t < ZBC_PWM_TIMERS; t++) {
        timer_hz[t] = 0;
    }
    return freqs > ZBC_PWM_TIMERS
               ? "no PWM timer left - the chip runs at most 7 different PWM frequencies"
               : "no PWM channel left at these frequencies - six of the 12 come in pairs that run at one "
                 "frequency, so lights that share one fit more";
}
/* >>> end host-test region: cwww <<< */

/* >>> host-test region: ramp <<< */
/* A value moving from `from` to `to` between t0 and t1. t1 <= now means it has
 * arrived. Level is in thousandths so a slow fade has no visible steps.
 *
 * Most ramps run at one speed. A slider, a held button and Adaptive Lighting
 * are chains of ramps, each starting where the last one is, and a chain of eased
 * ramps pulses - a held button's sweep would stall once a second. A switch-on
 * or switch-off is one ramp that starts and ends at rest, and that one eases:
 * smootherstep, the curve ESPHome's light transitions use. The level eases in
 * light output rather than in level (RAMP_EASED_LIGHT), as ESPHome's do, so the
 * fade leaves black and returns to it a PWM count at a time; a ramp even in
 * level crosses the bottom of the range in a few large steps, the first of them
 * from dark straight to a visible glow. A colour that travels with such a fade
 * eases in mireds on the same clock (RAMP_EASED).
 *
 * A light with response curves glides instead (RAMP_GLIDE), which is ESPHome's
 * transition exactly: the brightness asked of it moves on smootherstep, and the
 * level and colour are whatever the light's own curves give at each point on the
 * way - lighting.c samples them, since curves are policy and this file knows
 * none. A light that is dark below some brightness stays dark until the glide
 * passes it and then crosses the bottom of its range in a few ticks, in the
 * middle of the fade where it moves fastest; eased on its own from black it
 * would spend the first and last 150 ms of every fade at its dimmest duties,
 * which LED spots with drivers of their own show as a cold tint and a flicker. */
typedef enum {
    RAMP_LINEAR,
    RAMP_EASED,           /* smootherstep in the value itself */
    RAMP_EASED_LIGHT,     /* a level, smootherstep in the light it gives */
    RAMP_GLIDE,           /* through glide[], evenly spaced in smootherstep time */
} ramp_shape_t;

#define RAMP_GLIDE_POINTS 16

typedef struct {
    int64_t  from, to;
    int64_t  t0, t1;
    uint8_t  shape;       /* ramp_shape_t */
    uint8_t  n;           /* RAMP_GLIDE: points in glide[] */
    uint16_t mul;         /* RAMP_GLIDE: glide[] times this is the value */
    double   y_from, y_to;  /* RAMP_EASED_LIGHT: the light at either end, worked out once */
    /* RAMP_GLIDE: the value at each step; glide[0] is replaced by `from`, which
     * is where the light really is when the glide starts. 16 bits, so eight
     * lights' two ramps cost half a kilobyte rather than one. */
    uint16_t glide[RAMP_GLIDE_POINTS];
} ramp_t;

static double smootherstep(double s)
{
    return s * s * s * (s * (s * 6.0 - 15.0) + 10.0);
}

/* The level that gives a light output, 0-1: level_light backwards. */
static int64_t light_level(double y)
{
    if (y <= 0.0) {
        return 0;
    }
    const double l = y <= 8.0 / 903.2963 ? y * 903.2963 : 116.0 * cbrt(y) - 16.0;
    return llround(l * 2540.0);
}

static int64_t ramp_now(const ramp_t *r, int64_t now)
{
    if (now >= r->t1 || r->t1 <= r->t0) {
        return r->to;
    }
    if (now <= r->t0) {
        return r->from;
    }
    if (r->shape == RAMP_LINEAR) {
        return r->from + (r->to - r->from) * (now - r->t0) / (r->t1 - r->t0);
    }
    const double e = smootherstep((double)(now - r->t0) / (double)(r->t1 - r->t0));
    if (r->shape == RAMP_EASED) {
        return r->from + llround((double)(r->to - r->from) * e);
    }
    if (r->shape == RAMP_GLIDE) {
        const double q    = e * (r->n - 1);
        int          i    = (int)q;
        i                 = i > r->n - 2 ? r->n - 2 : i;
        const int64_t a   = i == 0 ? r->from : (int64_t)r->glide[i] * r->mul;
        const int64_t b   = (int64_t)r->glide[i + 1] * r->mul;
        return a + llround((double)(b - a) * (q - i));
    }
    return light_level(r->y_from + (r->y_to - r->y_from) * e);
}

static bool ramp_active(const ramp_t *r, int64_t now)
{
    return r->t1 > now;
}

static void ramp_start(ramp_t *r, int64_t from, int64_t to, uint16_t ds, int64_t now, ramp_shape_t shape)
{
    r->from  = from;
    r->to    = to;
    r->t0    = now;
    r->t1    = now + (int64_t)ds * 100000LL;
    r->shape = (uint8_t)shape;
    /* No FPU on the C6: pow() is software, and the fade task runs every tick. */
    r->y_from = shape == RAMP_EASED_LIGHT ? level_light(from) : 0.0;
    r->y_to   = shape == RAMP_EASED_LIGHT ? level_light(to) : 0.0;
}

/* A glide from where the value is now through pts[1..n-1] (pts[0] stands for
 * `from`, so a light already lit carries on from where it is), each times `mul`.
 * Fewer than two points, or more than RAMP_GLIDE_POINTS, is a plain ramp to the
 * last one. */
static void ramp_glide(ramp_t *r, int64_t from, const uint16_t *pts, int n, uint16_t mul, uint16_t ds,
                       int64_t now)
{
    if (n < 2 || n > RAMP_GLIDE_POINTS) {
        ramp_start(r, from, n > 0 ? (int64_t)pts[n - 1] * mul : from, ds, now, RAMP_EASED);
        return;
    }
    ramp_start(r, from, (int64_t)pts[n - 1] * mul, ds, now, RAMP_GLIDE);
    r->n   = (uint8_t)n;
    r->mul = mul;
    memcpy(r->glide, pts, (size_t)n * sizeof(pts[0]));
}

static void ramp_settle(ramp_t *r, int64_t v)
{
    *r = (ramp_t){ .from = v, .to = v, .t0 = 0, .t1 = 0, .shape = RAMP_LINEAR };
}

/* A linear ramp's two ends brought into a range, without stopping it. */
static void ramp_clamp(ramp_t *r, int64_t lo, int64_t hi)
{
    r->from = r->from < lo ? lo : r->from > hi ? hi : r->from;
    r->to   = r->to < lo ? lo : r->to > hi ? hi : r->to;
}
/* >>> end host-test region: ramp <<< */

/* ------------------------------------------------------------ LED strips
 *
 * A strip of addressable LEDs has no PWM channel here: each pixel is sent its
 * own bytes, and what they are is worked out below. A strip shows a gradient
 * (gradient.h) - one colour is a gradient of one - at the brightness its level
 * gives, and moving from one gradient to another is a cross-fade.
 *
 * A colour is CIE xy and takes floating point to become the light of the
 * LEDs (led_mix.h for an RGBW strip, colorspace.h's sRGB for an RGB one); a
 * frame is up to 300 pixels, fifty times a second during an effect, on a chip
 * with no FPU. So a gradient is worked out once, when it is set, at
 * STRIP_ANCHORS points along the strip, and a frame is integer arithmetic
 * between them. Sixty steps, the least multiple of one to five, because every
 * colour of a gradient of up to five then sits exactly on a point - a stop is
 * shown as it was picked, not as its neighbours blend to it - along a strip,
 * where the colours go from the first to the last, and round a ring, where the
 * last blends back into the first. Between two points a pixel is a straight
 * line in the LEDs' light, brought back to "its strongest LED at full", which
 * is what a colour is here: without that, a pixel where the strongest LED
 * changes from one to another between two points had both a few percent under
 * full, and one halfway through a cross-fade from red to blue half of each.
 *
 * Host-tested against a simulated strip (test_strip), since none is wired up. */

/* >>> host-test region: strip <<< */
#define STRIP_STEPS    60
#define STRIP_ANCHORS  (STRIP_STEPS + 1)
#define STRIP_POS_END  ((uint32_t)STRIP_STEPS * 256u)  /* the far end, in 256ths of a step */
#define STRIP_ONE      32767              /* an LED at full, in an anchor */
#define STRIP_MIX_ONE  1000               /* a cross-fade that has arrived */
#define STRIP_DUTY_ONE 65535u             /* full brightness */

/* The light of the red, green, blue and white LEDs at each point along the
 * strip, the largest of the four STRIP_ONE: colour without brightness. White
 * is 0 on a strip without a white LED. */
typedef struct {
    uint16_t d[STRIP_ANCHORS][4];
} strip_colors_t;

/* How a colour is made of the strip's LEDs. */
typedef struct {
    bool            rgbw;
    zbc_led_model_t led;              /* an RGBW strip's LEDs (led_mix.h) */
} strip_model_t;

/* Where the strip's pixels are. */
typedef struct {
    uint16_t pixels;
    uint16_t first;                   /* a ring's first colour sits at this pixel */
    uint8_t  order;                   /* zbc_strip_order_t */
    uint8_t  flags;                   /* ZBC_STRIP_F_* */
    uint8_t  rainbow;                 /* percent of the wheel a rainbow shows at once; 0: all of it */
} strip_geom_t;

static void strip_model_init(strip_model_t *m, bool rgbw, int white_k, const uint8_t gain[3])
{
    m->rgbw = rgbw;
    zbc_led_model_init(&m->led, white_k, gain);
}

static void strip_anchor(const strip_model_t *m, float x, float y, uint16_t out[4])
{
    float v[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    if (m->rgbw) {
        zbc_led_mix(&m->led, x, y, v);
    } else {
        zbc_xy_to_rgb(x, y, v);
    }
    for (int k = 0; k < 4; k++) {
        const float s = v[k] * (float)STRIP_ONE + 0.5f;
        out[k] = s <= 0.0f ? 0 : (s >= (float)STRIP_ONE ? STRIP_ONE : (uint16_t)s);
    }
}

/* One colour from end to end. */
static void strip_colors_xy(const strip_model_t *m, float x, float y, strip_colors_t *out)
{
    strip_anchor(m, x, y, out->d[0]);
    for (int a = 1; a < STRIP_ANCHORS; a++) {
        memcpy(out->d[a], out->d[0], sizeof(out->d[0]));
    }
}

/* Along a strip, and out from the first colour on both sides of a mirrored
 * ring, the colours go from the first to the last; round a ring, the last
 * blends back into the first (`loop`). */
static void strip_colors_gradient(const strip_model_t *m, const zbc_gradient_t *g, bool loop, strip_colors_t *out)
{
    if (zbc_gradient_valid(g) && g->n == 1) {
        strip_colors_xy(m, (float)g->x[0] / 65536.0f, (float)g->y[0] / 65536.0f, out);
        return;
    }
    for (int a = 0; a < STRIP_ANCHORS; a++) {
        float       x, y;
        const float pos = (float)a / (float)STRIP_STEPS;
        if (loop && a == STRIP_STEPS) {
            memcpy(out->d[a], out->d[0], sizeof(out->d[0]));   /* round to where it began */
            continue;
        }
        if (loop) {
            zbc_gradient_loop_at(g, pos, &x, &y);
        } else {
            zbc_gradient_at(g, pos, &x, &y);
        }
        strip_anchor(m, x, y, out->d[a]);
    }
}

static uint32_t strip_lerp(uint32_t a, uint32_t b, uint32_t t, uint32_t one)
{
    return (a * (one - t) + b * t + one / 2) / one;
}

/* Where a cross-fade from `a` to `b` has got to at `mix` of STRIP_MIX_ONE: what
 * the strip shows then, as colours of its own, for the next cross-fade to start
 * from. A frame blends the same way, so the strip does not jump. */
static void strip_colors_blend(const strip_colors_t *a, const strip_colors_t *b, uint32_t mix, strip_colors_t *out)
{
    for (int i = 0; i < STRIP_ANCHORS; i++) {
        for (int k = 0; k < 4; k++) {
            out->d[i][k] = (uint16_t)strip_lerp(a->d[i][k], b->d[i][k], mix, STRIP_MIX_ONE);
        }
    }
}

/* Bytes a pixel, and a frame. */
static size_t strip_bpp(uint8_t flags)
{
    return (flags & ZBC_STRIP_F_RGBW) ? 4 : 3;
}

static size_t strip_bytes(uint16_t pixels, uint8_t flags)
{
    return (size_t)pixels * strip_bpp(flags);
}

/* Where red, green and blue go among a pixel's first three bytes. */
static void strip_order(uint8_t order, uint8_t at[3])
{
    static const uint8_t ORDER[ZBC_STRIP_ORDER_COUNT][3] = {
        [ZBC_STRIP_GRB] = { 1, 0, 2 }, [ZBC_STRIP_RGB] = { 0, 1, 2 }, [ZBC_STRIP_BRG] = { 1, 2, 0 },
        [ZBC_STRIP_RBG] = { 0, 2, 1 }, [ZBC_STRIP_GBR] = { 2, 0, 1 }, [ZBC_STRIP_BGR] = { 2, 1, 0 },
    };
    memcpy(at, ORDER[order < ZBC_STRIP_ORDER_COUNT ? order : 0], 3);
}

/* Where pixel i sits on the colours, in 256ths of a step: 0 is the first
 * colour and STRIP_POS_END the far end - the last colour along a strip or out
 * from the first on a mirrored ring, and the first again round a loop.
 * Reversed goes the other way: from the far end of a strip, and round a ring
 * the other way from its first pixel. */
static uint32_t strip_pos(const strip_geom_t *g, uint32_t i)
{
    const uint32_t n = g->pixels;
    if (n == 0) {
        return 0;
    }
    if (g->flags & (ZBC_STRIP_F_LOOP | ZBC_STRIP_F_MIRROR)) {
        uint32_t rel = (i + n - g->first % n) % n;    /* pixels on from the first colour */
        if ((g->flags & ZBC_STRIP_F_REVERSED) && rel) {
            rel = n - rel;
        }
        if (g->flags & ZBC_STRIP_F_MIRROR) {
            /* The shorter way round: halfway is the far end. */
            const uint32_t d = rel <= n - rel ? rel : n - rel;
            return d * 2u * STRIP_POS_END / n;
        }
        return rel * STRIP_POS_END / n;
    }
    const uint32_t p = (g->flags & ZBC_STRIP_F_REVERSED) ? n - 1 - i : i;
    return n > 1 ? p * STRIP_POS_END / (n - 1u) : STRIP_POS_END / 2;
}

/* The light of the four LEDs at `pos`, `mix` of STRIP_MIX_ONE of the way
 * across from `from` to `to`. */
static void strip_light_at(const strip_colors_t *from, const strip_colors_t *to, uint32_t mix, uint32_t pos,
                           uint32_t c[4])
{
    uint32_t a = pos >> 8, f = pos & 0xFF;
    if (a >= STRIP_STEPS) {
        a = STRIP_STEPS - 1;
        f = 256;
    }
    const bool arrived = from == to || mix >= STRIP_MIX_ONE;
    for (int k = 0; k < 4; k++) {
        const uint32_t ct = strip_lerp(to->d[a][k], to->d[a + 1][k], f, 256);
        if (arrived) {
            c[k] = ct;
        } else {
            const uint32_t cf = strip_lerp(from->d[a][k], from->d[a + 1][k], f, 256);
            c[k] = strip_lerp(cf, ct, mix, STRIP_MIX_ONE);
        }
    }
}

/* A pixel's bytes: the light of its four LEDs `c` (each at most STRIP_ONE),
 * the strongest brought to full and the others in proportion, then the
 * brightness, `duty` of STRIP_DUTY_ONE: STRIP_ONE at a duty of STRIP_DUTY_ONE
 * is 255. Lit, no pixel is dark: the dimmest levels round every LED of a pixel
 * to nothing, and its strongest then gets one count, as a PWM light's duty
 * does. */
static void strip_put(const uint32_t c[4], uint32_t duty, bool lit, const uint8_t at[3], bool rgbw, uint8_t *px)
{
    uint32_t top = 0;
    int      strongest = 0;
    for (int k = 0; k < 4; k++) {
        if (c[k] > top) {
            top       = c[k];
            strongest = k;
        }
    }
    uint32_t v[4];
    for (int k = 0; k < 4; k++) {
        const uint32_t full = top ? (c[k] * (uint32_t)STRIP_ONE + top / 2) / top : 0;
        v[k] = (uint32_t)(((uint64_t)full * duty * 255u + (uint64_t)STRIP_ONE * STRIP_DUTY_ONE / 2) /
                          ((uint64_t)STRIP_ONE * STRIP_DUTY_ONE));
    }
    if (lit && top && !v[0] && !v[1] && !v[2] && !v[3]) {
        v[strongest] = 1;
    }
    px[at[0]] = (uint8_t)v[0];
    px[at[1]] = (uint8_t)v[1];
    px[at[2]] = (uint8_t)v[2];
    if (rgbw) {
        px[3] = (uint8_t)v[3];
    }
}

/* One frame: every pixel's bytes for a cross-fade `mix` of STRIP_MIX_ONE of the
 * way from `from` to `to` (`from` may be NULL once it has arrived), at `duty`
 * of STRIP_DUTY_ONE - the light the level gives, zbc_level_to_duty's. Dark is
 * all zeros. */
static void strip_render(const strip_colors_t *from, const strip_colors_t *to, uint32_t mix, uint32_t duty,
                         const strip_geom_t *g, uint8_t *buf)
{
    const bool   rgbw = (g->flags & ZBC_STRIP_F_RGBW) != 0;
    const size_t bpp  = strip_bpp(g->flags);
    if (duty == 0) {
        memset(buf, 0, (size_t)g->pixels * bpp);
        return;
    }
    uint8_t at[3];
    strip_order(g->order, at);
    for (uint32_t i = 0; i < g->pixels; i++) {
        uint32_t c[4];
        strip_light_at(from ? from : to, to, mix, strip_pos(g, i), c);
        strip_put(c, duty, true, at, rgbw, &buf[i * bpp]);
    }
}

/* Calibrating an RGBW strip (led_mix.h): the two halves at full, as bytes -
 * the white LED alone, and the model's match of it from the other three. */
static void strip_compare_bytes(const zbc_led_model_t *m, uint8_t w_half[4], uint8_t rgb_half[4])
{
    float w[4], c[4];
    zbc_led_compare(m, w, c);
    for (int k = 0; k < 4; k++) {
        w_half[k]   = (uint8_t)(w[k] * 255.0f + 0.5f);
        rgb_half[k] = (uint8_t)(c[k] * 255.0f + 0.5f);
    }
}

/* The first half of the strip in the one, the rest in the other, whatever it
 * was showing. */
static void strip_render_compare(const uint8_t w_half[4], const uint8_t rgb_half[4], const strip_geom_t *g,
                                 uint8_t *buf)
{
    const size_t bpp = strip_bpp(g->flags);
    uint8_t      at[3];
    strip_order(g->order, at);
    for (uint32_t i = 0; i < g->pixels; i++) {
        const uint8_t *v  = i < (g->pixels + 1u) / 2u ? w_half : rgb_half;
        uint8_t       *px = &buf[i * bpp];
        px[at[0]] = v[0];
        px[at[1]] = v[1];
        px[at[2]] = v[2];
        if (bpp == 4) {
            px[3] = v[3];
        }
    }
}
/* >>> end host-test region: strip <<< */

/* ------------------------------------------------------------ effects
 *
 * What a strip runs on its own once told to (gradient.h): a rainbow turning,
 * an aurora's drifting curtains, a candle, a fire, sparkles. Each is drawn
 * over the strip's own colours and level, which go on as they were - a colour
 * sent while one runs becomes its colour, and the level dims it - so an effect
 * is one more step between the colours and the pixels, nothing the light's
 * state knows about.
 *
 * Integer arithmetic a frame, as a plain frame is: what takes floating point,
 * a rainbow's colours through the strip's LEDs or an aurora's, is worked out
 * once when the effect or its colours change. Nothing is kept from one frame to
 * the next either: what looks random is a hash of the pixel and the moment, the
 * same every time it is asked, which is what makes the frames testable
 * (test_effects) and costs no memory a pixel.
 *
 * Speed is Philips' byte, 0 the slowest and 255 the fastest, spread over each
 * effect's range on a log scale: every step the same factor faster. */

/* >>> host-test region: effects <<< */
#define FX_FRAME_US         20000     /* fifty frames a second */
#define FX_SPARKLE_WINDOW   800       /* ms: a pixel flashes at most once in each */
#define FX_SPARKLE_FLASH    400       /* ms: and a flash takes this to fade */
#define FX_AURORA_CELLS     3         /* the aurora's colours, round the strip */
#define FX_AURORA_SHADES    5         /* and its bright and dim stretches */

typedef struct {
    uint8_t        effect;            /* zbc_effect_t; ZBC_EFFECT_NONE: none */
    uint8_t        speed;
    /* One cycle of the effect, in ms: a rainbow's turn, the time an aurora
     * takes to drift one stretch, a flicker of a candle or a fire, and between
     * two sparkles anywhere on the strip. */
    uint32_t       period_ms;
    strip_colors_t table;             /* a rainbow's colour wheel; an aurora's colours round a loop */
    uint16_t       amber[4];          /* a fire's embers */
    uint16_t       white[4];          /* a sparkle */
} strip_fx_t;

/* `lo` at speed 0 to `hi` at 255, the same factor each step. */
static float fx_by_speed(float lo, float hi, uint8_t speed)
{
    return lo * powf(hi / lo, (float)speed / 255.0f);
}

/* Floating point, so once, when the effect, its speed, the strip's LEDs or the
 * colours an aurora takes change. `shown` is the gradient the strip shows,
 * NULL for a colour temperature. */
static void strip_fx_setup(strip_fx_t *fx, const strip_model_t *m, int effect, uint8_t speed,
                           const zbc_gradient_t *shown)
{
    fx->effect    = (uint8_t)effect;
    fx->speed     = speed;
    fx->period_ms = 1000;
    switch (effect) {
    case ZBC_EFFECT_RAINBOW:
        fx->period_ms = (uint32_t)(fx_by_speed(120000.0f, 2000.0f, speed) + 0.5f);
        for (int a = 0; a < STRIP_ANCHORS; a++) {
            float x, y;
            zbc_hs_to_xy(a * 360 / STRIP_STEPS, 100, &x, &y);
            strip_anchor(m, x, y, fx->table.d[a]);
        }
        break;
    case ZBC_EFFECT_AURORA: {
        fx->period_ms = (uint32_t)(fx_by_speed(60000.0f, 3000.0f, speed) + 0.5f);
        /* The gradient's colours, or an aurora's own: green, teal, violet and
         * back by a bluer teal, each next to one near it, so no blend between
         * two passes through white. */
        zbc_gradient_t pal = { .n = 4 };
        if (shown && zbc_gradient_valid(shown) && shown->n >= 2) {
            pal = *shown;
        } else {
            static const int16_t OWN[4][2] = { { 130, 95 }, { 170, 90 }, { 265, 80 }, { 195, 90 } };
            for (int i = 0; i < 4; i++) {
                float x, y;
                zbc_hs_to_xy(OWN[i][0], OWN[i][1], &x, &y);
                pal.x[i] = (uint16_t)(x * 65536.0f);
                pal.y[i] = (uint16_t)(y * 65536.0f);
            }
        }
        strip_colors_gradient(m, &pal, true, &fx->table);
        break;
    }
    case ZBC_EFFECT_CANDLE:
        fx->period_ms = (uint32_t)(1000.0f / fx_by_speed(1.0f, 8.0f, speed) + 0.5f);
        break;
    case ZBC_EFFECT_FIREPLACE:
        fx->period_ms = (uint32_t)(1000.0f / fx_by_speed(2.0f, 12.0f, speed) + 0.5f);
        strip_anchor(m, 0.61f, 0.37f, fx->amber);
        break;
    case ZBC_EFFECT_SPARKLE:
        fx->period_ms = (uint32_t)(1000.0f / fx_by_speed(0.5f, 30.0f, speed) + 0.5f);
        if (m->rgbw) {
            const uint16_t w[4] = { 0, 0, 0, STRIP_ONE };
            memcpy(fx->white, w, sizeof(w));
        } else {
            const uint16_t w[4] = { STRIP_ONE, STRIP_ONE, STRIP_ONE, 0 };
            memcpy(fx->white, w, sizeof(w));
        }
        break;
    default:
        break;
    }
}

/* The time `t_ms` into an effect that keeps it where it is when its speed
 * changes from `was` to `now`: the same point of the same cycle, so a speed
 * slider moves nothing but the speed. */
static uint32_t strip_fx_retime(const strip_fx_t *was, const strip_fx_t *now, uint32_t t_ms)
{
    if (!was->period_ms || !now->period_ms) {
        return t_ms;
    }
    /* A slower effect takes longer for as many cycles, and after a day at full speed
     * that no longer fits. Whole cycles are dropped then, which moves nothing. */
    const uint32_t cycles = (t_ms / was->period_ms) % (UINT32_MAX / now->period_ms);
    const uint64_t part   = (uint64_t)(t_ms % was->period_ms) * now->period_ms / was->period_ms;
    return (uint32_t)(cycles * (uint64_t)now->period_ms + part);
}

/* A well-mixed 32 bits of two numbers. */
static uint32_t fx_hash(uint32_t a, uint32_t b)
{
    uint32_t h = a * 0x9E3779B1u ^ (b + 0x7F4A7C15u) * 0x85EBCA77u;
    h ^= h >> 16;
    h *= 0x7FEB352Du;
    h ^= h >> 15;
    h *= 0x846CA68Bu;
    h ^= h >> 16;
    return h;
}

/* 0-65536 to 0-65536 along 3f^2 - 2f^3, which joins two values with no corner. */
static uint32_t fx_smooth(uint32_t f)
{
    return (uint32_t)(((uint64_t)f * f * (3u * 65536u - 2u * f)) >> 32);
}

/* Value noise, 0-65535: a random value at every whole `x` and `t`, both
 * 16.16 fixed point, joined smoothly between. `x` repeats every `wrap`
 * whole steps, so noise round a ring has no seam. */
static uint32_t fx_noise(uint32_t seed, uint32_t x, uint32_t wrap, uint32_t t)
{
    const uint32_t x0 = (x >> 16) % wrap, x1 = (x0 + 1) % wrap;
    const uint32_t t0 = t >> 16, t1 = t0 + 1;
    const uint32_t fx = fx_smooth(x & 0xFFFF), ft = fx_smooth(t & 0xFFFF);
    const uint32_t a = fx_hash(seed + x0 * 0x632BE5ABu, t0) >> 16, b = fx_hash(seed + x1 * 0x632BE5ABu, t0) >> 16;
    const uint32_t c = fx_hash(seed + x0 * 0x632BE5ABu, t1) >> 16, d = fx_hash(seed + x1 * 0x632BE5ABu, t1) >> 16;
    const uint32_t ab = (a * (65536u - fx) + b * fx) >> 16;
    const uint32_t cd = (c * (65536u - fx) + d * fx) >> 16;
    return (ab * (65536u - ft) + cd * ft) >> 16;
}

/* `t_ms` in whole cycles of the effect, 16.16. */
static uint32_t fx_cycles(const strip_fx_t *fx, uint32_t t_ms, uint32_t num, uint32_t den)
{
    return (uint32_t)((uint64_t)t_ms * 65536u * num / ((uint64_t)fx->period_ms * den));
}

/* How far through a sparkle pixel i is at `t_ms`: 65536 as it flashes, down to
 * 0 as it fades, 0 between. In each window a pixel flashes at most once, at a
 * moment of its own, with the chance that makes one flash a period over the
 * strip: `chance` in 65536ths. */
static uint32_t fx_flash(uint32_t i, uint32_t t_ms, uint32_t chance)
{
    const uint32_t w = t_ms / FX_SPARKLE_WINDOW, in = t_ms % FX_SPARKLE_WINDOW;
    const uint32_t h = fx_hash(0x5A4C3B2Au ^ (i * 0x9E3779B9u), w);
    if ((h & 0xFFFF) >= chance) {
        return 0;
    }
    const uint32_t start = (h >> 16) % (FX_SPARKLE_WINDOW - FX_SPARKLE_FLASH);
    if (in < start || in >= start + FX_SPARKLE_FLASH) {
        return 0;
    }
    /* Falls off as the square of what is left: a glint, not a ramp. */
    const uint32_t s = (FX_SPARKLE_FLASH - (in - start)) * 65536u / FX_SPARKLE_FLASH;
    return (uint32_t)(((uint64_t)s * s) >> 16);
}

static void fx_toward(const uint32_t a[4], const uint16_t b[4], uint32_t t, uint32_t c[4])
{
    for (int k = 0; k < 4; k++) {
        c[k] = (uint32_t)(((uint64_t)a[k] * (65536u - t) + (uint64_t)b[k] * t) >> 16);
    }
}

/* One frame of the effect, `t_ms` after it began, over the strip's own colours
 * (`from`, `to` and `mix`, as strip_render takes them) at `duty`. Dark is all
 * zeros, as a plain frame is. */
static void strip_fx_render(const strip_fx_t *fx, const strip_colors_t *from, const strip_colors_t *to,
                            uint32_t mix, uint32_t duty, uint32_t t_ms, const strip_geom_t *g, uint8_t *buf)
{
    const bool   rgbw = (g->flags & ZBC_STRIP_F_RGBW) != 0;
    const size_t bpp  = strip_bpp(g->flags);
    if (duty == 0) {
        memset(buf, 0, (size_t)g->pixels * bpp);
        return;
    }
    uint8_t at[3];
    strip_order(g->order, at);
    if (!from) {
        from = to;
    }
    /* What the whole frame shares. */
    uint32_t     phase = 0, span = 100, t1 = 0, t2 = 0, all = 0, chance = 0;
    strip_geom_t lay   = *g;
    switch (fx->effect) {
    case ZBC_EFFECT_RAINBOW:
        phase = (uint32_t)((uint64_t)(t_ms % fx->period_ms) * STRIP_POS_END / fx->period_ms);
        if (g->rainbow && g->rainbow < 100) {
            span = g->rainbow;
            /* The two ends of a part of the wheel do not meet: round a closed ring
             * it goes both ways from the first LED, or there would be a seam. */
            if (lay.flags & ZBC_STRIP_F_LOOP) {
                lay.flags ^= ZBC_STRIP_F_LOOP | ZBC_STRIP_F_MIRROR;
            }
        }
        break;
    case ZBC_EFFECT_AURORA:
        t1 = fx_cycles(fx, t_ms, 1, 2);
        t2 = fx_cycles(fx, t_ms, 5, 4);
        break;
    case ZBC_EFFECT_CANDLE:
    case ZBC_EFFECT_FIREPLACE:
        t1  = fx_cycles(fx, t_ms, 1, 1);
        t2  = fx_cycles(fx, t_ms, 17, 10);
        all = fx_noise(0x11C4F1E5u, 0, 1, t1);
        break;
    case ZBC_EFFECT_SPARKLE: {
        /* One flash a period over the strip: a pixel's chance in a window. */
        const uint64_t c = (uint64_t)FX_SPARKLE_WINDOW * 65536u / ((uint64_t)fx->period_ms * g->pixels);
        chance = c > 65536u ? 65536u : (uint32_t)c;
        break;
    }
    default:
        break;
    }

    for (uint32_t i = 0; i < g->pixels; i++) {
        const uint32_t pos = strip_pos(g, i);
        uint32_t       base[4], c[4];
        uint32_t       b = 65536;           /* of the level's light */
        strip_light_at(from, to, mix, pos, base);
        memcpy(c, base, sizeof(c));
        switch (fx->effect) {
        case ZBC_EFFECT_RAINBOW:
            /* The wheel turns along the strip, one turn a period: however much of
             * it shows at once, every LED goes through all of it. */
            strip_light_at(&fx->table, &fx->table, STRIP_MIX_ONE,
                           (strip_pos(&lay, i) * span / 100u + STRIP_POS_END - phase) % STRIP_POS_END, c);
            break;
        case ZBC_EFFECT_AURORA: {
            /* Where along its colours a pixel is, and how bright: two noises,
             * the colours drifting slower than the light. They also turn round
             * slowly, so none is left out where the noise seldom goes. */
            const uint32_t xc  = pos * FX_AURORA_CELLS * 64u / 15u;   /* 65536 / STRIP_POS_END = 64 / 15 */
            const uint32_t xs  = pos * FX_AURORA_SHADES * 64u / 15u;
            const uint32_t n1  = fx_noise(0xA0B1C2D3u, xc, FX_AURORA_CELLS, t1);
            const uint32_t n2  = fx_noise(0x3C2B1A09u, xs, FX_AURORA_SHADES, t2);
            const uint32_t at1 = (n1 / 2u + (t1 >> 2)) & 0xFFFF;
            strip_light_at(&fx->table, &fx->table, STRIP_MIX_ONE, at1 * STRIP_POS_END >> 16, c);
            b = 16384u + n2 * 3u / 4u;                                  /* 25 to 100 % */
            break;
        }
        case ZBC_EFFECT_CANDLE: {
            const uint32_t own = fx_noise(0x7E57C0DEu + i * 0x9E3779B9u, 0, 1, t2);
            const uint32_t n   = (all * 6u + own * 4u) / 10u;
            b = 45875u + (n * 19661u >> 16);                            /* 70 to 100 % */
            break;
        }
        case ZBC_EFFECT_FIREPLACE: {
            /* Deeper, and darker turns redder: towards the embers, from 15 % of
             * the way at its brightest to 80 %. */
            const uint32_t own = fx_noise(0xF12EF12Eu + i * 0x9E3779B9u, 0, 1, t2);
            const uint32_t n   = (all + own) / 2u;
            b = 26214u + (n * 39322u >> 16);                            /* 40 to 100 % */
            fx_toward(base, fx->amber, 9830u + (65535u - n) * 13u / 20u, c);
            break;
        }
        case ZBC_EFFECT_SPARKLE: {
            const uint32_t s = fx_flash(i, t_ms, chance);
            fx_toward(base, fx->white, s, c);
            b = 29491u + (s * 36045u >> 16);                            /* 45 to 100 % */
            break;
        }
        default:
            break;
        }
        strip_put(c, (uint32_t)(((uint64_t)duty * b) >> 16), true, at, rgbw, &buf[i * bpp]);
    }
}

/* `w` of STRIP_MIX_ONE of the way from frame `a` to frame `b`, into `b`: an
 * effect comes in, or goes, from whatever the strip showed. */
static void strip_bytes_blend(const uint8_t *a, uint8_t *b, size_t len, uint32_t w)
{
    if (w >= STRIP_MIX_ONE) {
        return;
    }
    for (size_t i = 0; i < len; i++) {
        b[i] = (uint8_t)strip_lerp(a[i], b[i], w, STRIP_MIX_ONE);
    }
}
/* >>> end host-test region: effects <<< */

/* How often a lit strip is sent the frame it already shows - see led_strip_out.h. */
#define STRIP_REFRESH_US  1000000LL
#define STRIP_DARK_REPEATS 3
/* A comparison for calibration (local_light_compare) ends on its own after this. */
#define STRIP_COMPARE_US  (5 * 60 * 1000000LL)
/* An effect comes in, goes, or gives way to another over this. */
#define FX_BLEND_DS       8

/* What a strip is, beyond a light: only a strip pays for it. */
typedef struct {
    led_strip_out_t *out;             /* NULL: no channel, the strip stays dark */
    strip_geom_t     geom;
    uint8_t          symbols;         /* of channel memory, in 48s */
    /* The LEDs' colours (led_mix.h), and what they were worked out from. */
    strip_model_t    model;
    uint16_t         white_k;
    uint8_t          gain[3];
    /* A colour temperature: `to` follows the light's `mireds` ramp, as a tunable
     * white light's channels do. Otherwise `shown` is the gradient asked for. */
    bool             ct;
    uint32_t         to_m;            /* the mireds `to` was worked out for; 0: none yet */
    zbc_gradient_t   shown;
    strip_colors_t   from, to;
    ramp_t           mix;             /* 0 to STRIP_MIX_ONE, from `from` to `to` */
    /* An effect over the colours; fx.effect ZBC_EFFECT_NONE is none. Its clock
     * starts at fx_t0. One starting, ending or giving way to another blends in
     * from the frame the strip showed, kept in `snap`. */
    strip_fx_t       fx;
    int64_t          fx_t0;
    ramp_t           fx_blend;        /* 0 to STRIP_MIX_ONE, from `snap` to the frames */
    /* Calibrating (local_light_compare): the two halves until then; 0, not. */
    int64_t          compare_until;
    uint8_t          cmp_w[4], cmp_rgb[4];
    bool             stale;           /* the strip does not show what it should */
    bool             animating;       /* an effect runs lit, or blends: a frame every FX_FRAME_US */
    bool             sent_lit;        /* the last frame lit anything: sent again every second */
    bool             sent_blend;      /* the last frame was blended: one more once the blend is over */
    uint8_t          dark_left;       /* how often the dark frame is still sent again */
    uint32_t         sent_duty, sent_mix;
    int64_t          sent_us;
    int64_t          save_due;        /* 0: the colour and the effect are as stored */
    uint8_t         *snap;            /* `len` bytes, after the frame */
    size_t           len;
    uint8_t          buf[];           /* the frame, while it goes out, then `snap` */
} strip_t;

_Static_assert(RAMP_GLIDE_POINTS == LOCAL_LIGHT_GLIDE_POINTS, "a glide's points are counted in two places");

typedef struct {
    bool          used;
    uint16_t      id;
    uint8_t       kind;
    int8_t        gpio;               /* an on/off light's pin; pin[0] of a PWM one */
    bool          active_low;
    uint8_t       boot;
    uint8_t       mix;
    uint16_t      pwm_hz;
    uint32_t      cold_m, neutral_m, warm_m;  /* cold_m < neutral_m < warm_m */
    zbc_mix_curve_t curve[ZBC_PWM_MAX_LIGHT_CH];  /* by role, ZBC_CH_* */

    /* PWM: the light's channels in the order their pulses take in the period,
     * each with the LEDs it drives (`role`, ZBC_CH_*). ch[0] < 0 on a PWM light
     * means it could not be given channels and stays dark. Numbered as in
     * light_math.h: a timer from ZBC_PWM_LEDC_TIMERS on is MCPWM. */
    uint8_t       nch;
    int8_t        pin[ZBC_PWM_MAX_LIGHT_CH];
    uint8_t       role[ZBC_PWM_MAX_LIGHT_CH];
    int8_t        timer;
    int8_t        ch[ZBC_PWM_MAX_LIGHT_CH];
    uint16_t      phase_deg;          /* where in the timer's period it starts */
    uint8_t       peak;               /* MCPWM: the channels centred on the peak */
    uint32_t      max;
    bool          configured;         /* channels bound to the pins */
    bool          sent_valid;
    zbc_pwm_out_t sent[ZBC_PWM_MAX_LIGHT_CH];

    /* State. */
    bool          on;
    bool          off_at_end;         /* a fade out: switch off when the level lands */
    bool          moving;             /* a ramp ran at the last tick: its landing is news */
    uint8_t       remembered;         /* the level to come back to, 1-254 */
    ramp_t        level;              /* thousandths of a ZCL level */
    ramp_t        mireds;
    int64_t       dirty_since;        /* 0 = nothing waiting to be stored */
    strip_t      *strip;              /* an LED strip's pixels and colour; NULL for any other light */
} live_light_t;

/* Every LEDC call is made holding s_lock: ledc_set_duty_with_hpoint and
 * ledc_update_duty are not thread-safe, and the fade task, a reload and a
 * command could otherwise interleave on one channel. A mutex rather than a
 * spinlock, because a reload configures pins and NVS is read under it. */
static live_light_t      s_live[CONFIG_ZBC_MAX_LIGHTS];
static uint16_t          s_timer_hz[ZBC_PWM_TIMERS];
/* Pins configured here, so one that stops being used is handed back rather than
 * left driven. Separate from buttons.c's table: the HTTP layer refuses a pin
 * either kind already holds, so the two never claim the same one. */
/* The pins the lights have, and which level leaves each one's light dark. */
enum { PIN_FREE, PIN_DARK_LOW, PIN_DARK_HIGH };
static uint8_t           s_owned[SOC_GPIO_PIN_COUNT];

static void own_pin(int gpio, bool active_low)
{
    s_owned[gpio] = active_low ? PIN_DARK_HIGH : PIN_DARK_LOW;
}
static SemaphoreHandle_t s_lock;
static TaskHandle_t      s_task;
static local_lights_fade_stats_t s_fade_stats;   /* fade_task's, under s_lock */
/* The overheat interlock - see local_lights_hold. Written under s_lock once the
 * lock exists; before that, only thermal_start() touches it. */
static volatile bool     s_held;
static bool              s_resume_once;   /* local_lights_resume_once: this boot only */

/* An MCPWM unit (light_math.h), under s_lock like LEDC. Its operator and
 * comparators are made at the first light planned on MCPWM and never deleted:
 * they hold the driver's group, and with it the clock divider mc_start_locked
 * fixes. Its timer is made for a frequency and deleted when no light uses the
 * unit at that frequency any more; s_timer_hz has the frequency. */
typedef struct {
    mcpwm_oper_handle_t  oper;
    mcpwm_cmpr_handle_t  cmp[2];      /* one an output */
    mcpwm_gen_handle_t   gen[2];      /* while a light's channel is bound to the output */
    mcpwm_timer_handle_t timer;       /* NULL: not in use */
    mcpwm_sync_handle_t  sync;        /* its zero, while another unit is locked to it */
    uint32_t             peak;
} mc_unit_t;
static mc_unit_t         s_mc[ZBC_PWM_MCPWM_UNITS];
static int8_t            s_mc_state;  /* 0 not started, 1 running, -1 refused */

const char *local_light_pin_problem(int gpio)
{
    const char *why = buttons_pin_problem(gpio);
    if (why) {
        return why;
    }
#if CONFIG_ZBC_UNLOCK_GPIO >= 0
    if (gpio == CONFIG_ZBC_UNLOCK_GPIO) {
        return "that pin is watched for the failsafe unlock, so it cannot drive a light";
    }
#endif
    zbc_thermal_cfg_t th;
    settings_thermal(&th);
    if (gpio >= 0 && gpio == th.gpio) {
        return "that pin reads the overheat sensor, so it cannot drive a light";
    }
    return NULL;
}

/* A light driven by PWM - tunable white or dimmable - rather than switched. */
static bool is_pwm(uint8_t kind)
{
    return zbc_light_pwm_channels(kind) > 0;
}

/* A light that dims: by PWM, or a strip, whose pixels dim themselves. */
static bool dims(uint8_t kind)
{
    return is_pwm(kind) || kind == ZBC_LIGHT_STRIP;
}

/* A strip with a data pin this board lets a light drive. */
static bool strip_ready(const zbc_light_t *c)
{
    return c->kind == ZBC_LIGHT_STRIP && c->gpio >= 0 && !local_light_pin_problem(c->gpio);
}

/* A PWM light's pins and the LEDs on each, in pulse order. Returns how many. */
static int light_channels(const zbc_light_t *c, int8_t pin[ZBC_PWM_MAX_LIGHT_CH],
                          uint8_t role[ZBC_PWM_MAX_LIGHT_CH])
{
    switch (c->kind) {
    case ZBC_LIGHT_DIM:
        pin[0] = c->gpio;
        role[0] = ZBC_CH_COLD;
        return 1;
    case ZBC_LIGHT_CWWW:
        pin[0] = c->gpio, pin[1] = c->gpio_warm;
        role[0] = ZBC_CH_COLD, role[1] = ZBC_CH_WARM;
        return 2;
    case ZBC_LIGHT_CNW:
        pin[0] = c->gpio, pin[1] = c->gpio_neutral, pin[2] = c->gpio_warm;
        role[0] = ZBC_CH_COLD, role[1] = ZBC_CH_NEUTRAL, role[2] = ZBC_CH_WARM;
        return 3;
    default:
        return 0;
    }
}

/* Every pin chosen, no two the same, and none this board refuses a light. */
static bool pwm_ready(const zbc_light_t *c)
{
    int8_t    pin[ZBC_PWM_MAX_LIGHT_CH];
    uint8_t   role[ZBC_PWM_MAX_LIGHT_CH];
    const int n = light_channels(c, pin, role);
    for (int i = 0; i < n; i++) {
        if (pin[i] < 0 || local_light_pin_problem(pin[i])) {
            return false;
        }
        for (int j = 0; j < i; j++) {
            if (pin[j] == pin[i]) {
                return false;
            }
        }
    }
    return n > 0;
}

static bool is_mc_channel(int ch)
{
    return ch >= ZBC_PWM_LEDC_CHANNELS;
}

static mc_unit_t *mc_unit_of(int ch)
{
    return &s_mc[(ch - ZBC_PWM_LEDC_CHANNELS) / 2];
}

static int mc_output_of(int ch)
{
    return (ch - ZBC_PWM_LEDC_CHANNELS) % 2;
}

/* The timer channel k of a light runs on: an MCPWM light may span two units. */
static int channel_timer(const live_light_t *l, int k)
{
    return is_mc_channel(l->ch[k]) ? ZBC_PWM_LEDC_TIMERS + (l->ch[k] - ZBC_PWM_LEDC_CHANNELS) / 2 : l->timer;
}

static live_light_t *find_locked(uint16_t id)
{
    for (size_t i = 0; i < CONFIG_ZBC_MAX_LIGHTS; i++) {
        if (s_live[i].used && s_live[i].id == id) {
            return &s_live[i];
        }
    }
    return NULL;
}

static void mark_dirty(live_light_t *l, int64_t now)
{
    if (l->boot != ZBC_LIGHT_BOOT_OFF) {
        l->dirty_since = now;        /* restarted by every change: debounced */
    }
}

/* One channel as `o`, writing only what differs from `was` (NULL: everything).
 * The GPIO matrix flips at once, while the new duty waits for the next period -
 * so the one period where a pulse starts or stops wrapping may be wrong. One
 * period long, and at phase 0 only "full" mixing ever wraps. */
static void set_channel_locked(int gpio, int ch, bool active_low, const zbc_pwm_out_t *o,
                               const zbc_pwm_out_t *was)
{
    if (!was || o->invert != was->invert) {
        esp_rom_gpio_connect_out_signal(gpio, ledc_periph_signal[0].sig_out0_idx + ch,
                                        o->invert != active_low, false);
    }
    if (!was || o->duty != was->duty || o->hpoint != was->hpoint || o->invert != was->invert) {
        ledc_set_duty_with_hpoint(LEDC_MODE, ch, o->duty, o->hpoint);
        ledc_update_duty(LEDC_MODE, ch);
    }
}

/* One MCPWM output at d counts of `peak`. Dark and full are levels forced at
 * once; the compare value takes over at the next zero, and is written under a
 * force too. Without that, the half period after a light left dark ran on the
 * value from before it went dark: on the bench, one pulse of 4000 counts in a
 * fade-in at 100. */
static void mc_set_locked(int ch, uint32_t d, uint32_t peak, bool at_peak)
{
    mc_unit_t            *m = mc_unit_of(ch);
    const int             o = mc_output_of(ch);
    const zbc_mcpwm_out_t w = zbc_mcpwm_out(d, peak, at_peak);
    if (!m->gen[o]) {
        return;
    }
    mcpwm_comparator_set_compare_value(m->cmp[o], w.cmp);
    mcpwm_generator_set_force_level(m->gen[o], w.force, true);
}

/* Writes the light's channels for where it is now. Only what changed goes to
 * the hardware, so an idle light costs nothing per tick. */
static void apply_pwm_locked(live_light_t *l, int64_t now)
{
    if (!is_pwm(l->kind) || !l->configured) {
        return;
    }
    const int64_t  lvl  = l->on ? ramp_now(&l->level, now) : 0;
    const uint32_t duty = zbc_level_to_duty(lvl > 0 ? (uint32_t)lvl : 0, l->max);
    const uint32_t m    = (uint32_t)ramp_now(&l->mireds, now);

    /* What each set of LEDs gets, by role; a dimmable light is all "cold". */
    uint32_t by_role[ZBC_PWM_MAX_LIGHT_CH] = { duty, 0, 0 };
    if (!zbc_light_tunable(l->kind)) {
        /* by_role as it stands */
    } else if (l->mix == ZBC_MIX_CUSTOM) {
        zbc_mix_custom(duty, m, l->cold_m, l->warm_m, l->curve, ZBC_PWM_MAX_LIGHT_CH, by_role);
    } else if (l->kind == ZBC_LIGHT_CNW) {
        zbc_mix3(duty, m, l->cold_m, l->neutral_m, l->warm_m, l->mix, by_role);
    } else {
        zbc_cwww_mix(duty, m, l->cold_m, l->warm_m, l->mix, &by_role[ZBC_CH_COLD], &by_role[ZBC_CH_WARM]);
    }

    uint32_t d[ZBC_PWM_MAX_LIGHT_CH];
    for (int i = 0; i < l->nch; i++) {
        d[i] = by_role[l->role[i]];
    }
    if (l->timer >= ZBC_PWM_LEDC_TIMERS) {
        /* Each output's pulse is centred where the plan put it: only the duty
         * goes out. */
        for (int i = 0; i < l->nch; i++) {
            if (!l->sent_valid || l->sent[i].duty != d[i]) {
                mc_set_locked(l->ch[i], d[i], l->max, (l->peak >> i) & 1);
            }
            l->sent[i] = (zbc_pwm_out_t){ .duty = d[i] };
        }
        l->sent_valid = true;
        return;
    }
    const uint32_t shift = (uint32_t)((uint64_t)l->max * l->phase_deg / 360);
    zbc_pwm_out_t  out[ZBC_PWM_MAX_LIGHT_CH];
    zbc_pwm_place_n(d, l->nch, l->max, shift, out);
    for (int i = 0; i < l->nch; i++) {
        set_channel_locked(l->pin[i], l->ch[i], l->active_low, &out[i], l->sent_valid ? &l->sent[i] : NULL);
        l->sent[i] = out[i];
    }
    l->sent_valid = true;
}

/* The strip's cross-fade starts again from what it shows now, towards whatever
 * `to` is about to be made. */
static void strip_refade_locked(live_light_t *l, int64_t now, uint16_t transition_ds)
{
    strip_t       *s   = l->strip;
    const uint32_t mix = (uint32_t)ramp_now(&s->mix, now);
    strip_colors_blend(&s->from, &s->to, mix > STRIP_MIX_ONE ? STRIP_MIX_ONE : mix, &s->from);
    ramp_start(&s->mix, 0, STRIP_MIX_ONE, transition_ds, now, RAMP_LINEAR);
    s->stale    = true;
    s->save_due = now + SAVE_AFTER_US;
}

/* An effect starts, ends or gives way to another: the strip blends over from
 * the frame it shows now. From dark there is nothing to blend from. */
static void strip_fx_blend_locked(strip_t *s, int64_t now)
{
    if (s->sent_lit && !s->compare_until) {
        memcpy(s->snap, s->buf, s->len);
        ramp_start(&s->fx_blend, 0, STRIP_MIX_ONE, FX_BLEND_DS, now, RAMP_LINEAR);
    } else {
        ramp_settle(&s->fx_blend, STRIP_MIX_ONE);
    }
    s->stale = true;
}

/* An aurora takes the colours the strip shows: given others, it draws its
 * curtains in those. The other effects read the colours as they draw. */
static void strip_fx_recolor_locked(strip_t *s, int64_t now)
{
    if (s->fx.effect == ZBC_EFFECT_AURORA) {
        strip_fx_blend_locked(s, now);
        strip_fx_setup(&s->fx, &s->model, s->fx.effect, s->fx.speed, s->ct ? NULL : &s->shown);
    }
}

/* The strip's settings as the table has them: the order of its bytes, its
 * layout, its LEDs' colours. Whatever of the colours and the effect those
 * change is worked out again; the channel and the frame's length stay. */
static void strip_restyle_locked(strip_t *s, const zbc_light_t *c)
{
    const uint16_t white_k = c->neutral_k ? c->neutral_k : ZBC_LIGHT_DEFAULT_NEUTRAL_K;
    const bool     rgbw    = (c->strip_flags & ZBC_STRIP_F_RGBW) != 0;
    const bool     model   = s->white_k != white_k || s->model.rgbw != rgbw ||
                             memcmp(s->gain, c->strip_gain, sizeof(s->gain)) != 0;
    const bool     loop    = ((s->geom.flags ^ c->strip_flags) & ZBC_STRIP_F_LOOP) != 0;
    s->geom.pixels = c->strip_pixels;
    s->geom.order  = c->strip_order;
    s->geom.flags  = c->strip_flags;
    s->geom.first  = zbc_strip_first_led(c->strip_turn, c->strip_pixels);
    s->geom.rainbow = c->strip_rainbow;
    if (model) {
        strip_model_init(&s->model, rgbw, white_k, c->strip_gain);
        s->white_k = white_k;
        memcpy(s->gain, c->strip_gain, sizeof(s->gain));
    }
    if (model || loop) {
        /* At once: a cross-fade from colours worked out for other LEDs, or laid
         * out another way, would pass through neither. */
        if (!s->ct) {
            strip_colors_gradient(&s->model, &s->shown, (s->geom.flags & ZBC_STRIP_F_LOOP) != 0, &s->to);
        }
        s->to_m = 0;                    /* a colour temperature: the next frame works it out */
        s->from = s->to;
        ramp_settle(&s->mix, STRIP_MIX_ONE);
        if (s->fx.effect != ZBC_EFFECT_NONE) {
            strip_fx_setup(&s->fx, &s->model, s->fx.effect, s->fx.speed, s->ct ? NULL : &s->shown);
        }
    }
    s->compare_until = 0;               /* saving the calibration ends the comparison */
    s->stale         = true;
}

/* Sends the strip the frame for where it is now, when that is not the one it
 * has - or, lit, when it has had it for a second, or an effect's next frame is
 * due. A frame still going out is left to finish; the strip stays stale and the
 * next tick tries again. */
static void apply_strip_locked(live_light_t *l, int64_t now)
{
    strip_t *s = l->strip;
    if (!s || !s->out || !l->configured) {
        return;
    }
    if (s->compare_until && now >= s->compare_until) {
        s->compare_until = 0;           /* back to what it showed before */
        s->stale         = true;
    }
    const int64_t  lvl  = l->on ? ramp_now(&l->level, now) : 0;
    const uint32_t duty = zbc_level_to_duty(lvl > 0 ? (uint32_t)lvl : 0, STRIP_DUTY_ONE);
    if (s->ct) {
        const uint32_t m = (uint32_t)ramp_now(&l->mireds, now);
        if (m != s->to_m && m > 0) {
            float x, y;
            zbc_kelvin_to_xy((int)(1000000u / m), &x, &y);
            strip_colors_xy(&s->model, x, y, &s->to);
            s->to_m  = m;
            s->stale = true;
        }
    }
    uint32_t mix = (uint32_t)ramp_now(&s->mix, now);
    if (mix > STRIP_MIX_ONE) {
        mix = STRIP_MIX_ONE;
    }
    const bool comparing = s->compare_until != 0;
    if (!comparing && !l->on) {
        ramp_settle(&s->fx_blend, STRIP_MIX_ONE);   /* off is dark now, not blended into */
    }
    const bool effect    = !comparing && s->fx.effect != ZBC_EFFECT_NONE;
    const bool blending  = !comparing && ramp_active(&s->fx_blend, now);
    const bool lit       = comparing || duty > 0;
    s->animating = blending || (effect && duty > 0);
    const bool changed = s->stale || (s->sent_blend && !blending) ||
                         (!comparing && (duty != s->sent_duty || mix != s->sent_mix ||
                                         (s->animating && now - s->sent_us >= FX_FRAME_US)));
    /* A frame cut short by a late interrupt leaves the pixels behind the cut as they
     * were, and nobody looks again at a strip that is off: the dark frame is repeated a
     * few times too. */
    const bool refresh = (lit || s->dark_left) && now - s->sent_us >= STRIP_REFRESH_US;
    if (!changed && !refresh) {
        return;
    }
    if (led_strip_out_busy(s->out)) {
        s->stale = true;
        return;
    }
    if (comparing) {
        strip_render_compare(s->cmp_w, s->cmp_rgb, &s->geom, s->buf);
    } else if (effect) {
        strip_fx_render(&s->fx, &s->from, &s->to, mix, duty, (uint32_t)((now - s->fx_t0) / 1000), &s->geom,
                        s->buf);
    } else {
        strip_render(&s->from, &s->to, mix, duty, &s->geom, s->buf);
    }
    if (blending) {
        strip_bytes_blend(s->snap, s->buf, s->len, (uint32_t)ramp_now(&s->fx_blend, now));
    }
    if (led_strip_out_send(s->out, s->buf, s->len) != ESP_OK) {
        s->stale = true;
        return;
    }
    s->dark_left  = lit ? 0 : s->sent_lit ? STRIP_DARK_REPEATS : s->dark_left ? s->dark_left - 1 : 0;
    s->stale      = false;
    s->sent_lit   = lit;
    s->sent_blend = blending;
    s->sent_duty  = duty;
    s->sent_mix   = mix;
    s->sent_us    = now;
}

/* The light's outputs for where it is now, whichever kind drives them. */
static void apply_locked(live_light_t *l, int64_t now)
{
    if (l->kind == ZBC_LIGHT_STRIP) {
        apply_strip_locked(l, now);
    } else {
        apply_pwm_locked(l, now);
    }
}

static void drive(int gpio, bool on, bool active_low)
{
    gpio_set_level(gpio, zbc_light_pin_level(on, active_low));
}

/* ------------------------------------------------------------- fade task */

static void fade_task(void *arg)
{
    (void)arg;
    int64_t moving_at = 0;            /* the last tick that left something moving */
    for (;;) {
        uint16_t          ids[CONFIG_ZBC_MAX_LIGHTS];
        zbc_light_state_t states[CONFIG_ZBC_MAX_LIGHTS];
        uint16_t          gids[LED_STRIP_OUT_MAX];
        zbc_gradient_t    grads[LED_STRIP_OUT_MAX];
        uint8_t           gfx[LED_STRIP_OUT_MAX][2];
        int               saves    = 0;
        int               gsaves   = 0;
        bool              active   = false;
        bool              landed   = false;
        int64_t           next_due = 0;

        xSemaphoreTake(s_lock, portMAX_DELAY);
        const int64_t now = esp_timer_get_time();
        for (size_t i = 0; i < CONFIG_ZBC_MAX_LIGHTS; i++) {
            live_light_t *l = &s_live[i];
            if (!l->used || !dims(l->kind) || !l->configured) {
                continue;
            }
            const bool level_moving = ramp_active(&l->level, now);
            if (!level_moving && l->off_at_end) {
                /* The fade out has landed: off, keeping the level to come back to. */
                l->on         = false;
                l->off_at_end = false;
                ramp_settle(&l->level, (int64_t)l->remembered * 1000);
                mark_dirty(l, now);
            }
            const bool moving = level_moving || ramp_active(&l->mireds, now) ||
                                (l->strip && ramp_active(&l->strip->mix, now));
            if (moving) {
                active = true;
            } else if (l->moving) {
                landed = true;
            }
            l->moving = moving;
            apply_locked(l, now);

            if (l->strip) {
                strip_t *s = l->strip;
                if (s->stale || s->animating) {
                    active = true;      /* a frame was still going out, or an effect runs: again next tick */
                } else if (s->sent_lit || s->dark_left) {
                    const int64_t due = s->sent_us + STRIP_REFRESH_US;
                    if (!next_due || due < next_due) {
                        next_due = due;
                    }
                }
                if (s->compare_until && (!next_due || s->compare_until < next_due)) {
                    next_due = s->compare_until;
                }
                if (s->save_due && s->save_due <= now && gsaves < LED_STRIP_OUT_MAX) {
                    gids[gsaves]   = l->id;
                    grads[gsaves]  = s->ct ? (zbc_gradient_t){ 0 } : s->shown;
                    gfx[gsaves][0] = s->fx.effect;
                    gfx[gsaves][1] = s->fx.speed;
                    gsaves++;
                    s->save_due = 0;
                } else if (s->save_due && (!next_due || s->save_due < next_due)) {
                    next_due = s->save_due;
                }
            }

            if (l->dirty_since) {
                const int64_t due = l->dirty_since + SAVE_AFTER_US;
                if (due <= now) {
                    ids[saves]    = l->id;
                    states[saves] = (zbc_light_state_t){
                        .on = l->on && !l->off_at_end, .level = l->remembered,
                        .mireds = (uint16_t)l->mireds.to,
                    };
                    saves++;
                    l->dirty_since = 0;
                } else if (!next_due || due < next_due) {
                    next_due = due;
                }
            }
        }
        /* The tick before asked to be woken TICK_MS on; how much later this one
         * came is the jump the fade just took. */
        if (moving_at) {
            const int64_t gap = now - moving_at;
            s_fade_stats.ticks++;
            if (gap > FADE_LATE_US) {
                s_fade_stats.late++;
            }
            if (gap / 1000 > s_fade_stats.max_gap_ms) {
                s_fade_stats.max_gap_ms = (uint32_t)(gap / 1000);
            }
        }
        moving_at = active ? now : 0;
        xSemaphoreGive(s_lock);

        /* A command bumps the revision when it is given, so the page's next poll
         * reads the light mid-ramp - still lit, during a fade out - and every poll
         * after it is "unchanged". Without this bump the room switch went back to
         * on once its optimistic off expired (12 s), with every light dark. */
        if (landed) {
            zbc_state_bump();
        }

        for (int s = 0; s < saves; s++) {
            light_db_save_state(ids[s], &states[s]);
        }
        for (int s = 0; s < gsaves; s++) {
            light_db_save_gradient(gids[s], &grads[s]);
            light_db_save_effect(gids[s], gfx[s][0], gfx[s][1]);
        }

        TickType_t wait = portMAX_DELAY;
        if (active) {
            wait = pdMS_TO_TICKS(TICK_MS);
        } else if (next_due) {
            const int64_t ms = (next_due - esp_timer_get_time()) / 1000 + 1;
            wait = pdMS_TO_TICKS(ms < 1 ? 1 : ms);
        }
        ulTaskNotifyTake(pdTRUE, wait ? wait : 1);
    }
}

static void wake(void)
{
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}

/* ----------------------------------------------------------------- reload */

/* What a light does when it is first set up: at boot, when a pin is first
 * picked, when its type changes. */
static void boot_state(const zbc_light_t *c, live_light_t *l, int64_t now)
{
    zbc_light_state_t st;
    const bool        stored = light_db_load_state(c->id, &st);
    /* Too hot: off whatever the power-on setting says. */
    l->on         = !s_held && zbc_light_boot_on(s_resume_once ? ZBC_LIGHT_BOOT_LAST : c->boot,
                                                 stored ? st.on : -1);
    /* A light that starts off stores nothing (mark_dirty), so what there is was left by
     * another setting or an earlier restart, however long ago. */
    const bool recent = stored && (s_resume_once || c->boot != ZBC_LIGHT_BOOT_OFF);
    l->remembered = recent && st.level ? st.level : 254;
    const uint32_t m = recent && st.mireds >= l->cold_m && st.mireds <= l->warm_m
                           ? st.mireds : (l->cold_m + l->warm_m) / 2;
    ramp_settle(&l->level, (int64_t)l->remembered * 1000);
    ramp_settle(&l->mireds, m);
    if (!stored) {
        mark_dirty(l, now);
    }
    ESP_LOGI(TAG, "Wired light %u starts %s", (unsigned)c->id, l->on ? "on" : "off");
}

static bool bind_channel(int gpio, int ch, int timer, bool active_low)
{
    const ledc_channel_config_t cc = {
        .gpio_num   = gpio,
        .speed_mode = LEDC_MODE,
        .channel    = (ledc_channel_t)ch,
        .intr_type  = LEDC_INTR_DISABLE,
        .timer_sel  = (ledc_timer_t)timer,
        .duty       = 0,
        .hpoint     = 0,
        .flags.output_invert = active_low,
    };
    const esp_err_t err = ledc_channel_config(&cc);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "PWM channel %d on GPIO %d refused (0x%x)", ch, gpio, err);
    }
    return err == ESP_OK;
}

/* MCPWM's operators and comparators, once. The group divides its clock once
 * for every timer in it, and the first timer made sets that divider: one that
 * came out at 2 (the default of IDF 5's driver; IDF 6's is 1) would leave a
 * timer later asked for the full 160 MHz, or a third of it, refused or running
 * at another resolution than its counts were worked out for. A timer made here
 * at 160 MHz sets 1, the operators keep the group - and the divider - after it
 * is deleted, and every timer after it is divided by its own divider alone, as
 * zbc_mcpwm_peak counts. */
static bool mc_start_locked(void)
{
    if (s_mc_state) {
        return s_mc_state > 0;
    }
    esp_err_t err = ESP_OK;
    for (int u = 0; u < ZBC_PWM_MCPWM_UNITS && err == ESP_OK; u++) {
        const mcpwm_operator_config_t oc = { .group_id = 0 };
        err = mcpwm_new_operator(&oc, &s_mc[u].oper);
        for (int o = 0; o < 2 && err == ESP_OK; o++) {
            /* A new duty from the next zero, so a pulse on the peak is never
             * cut and one on the zero is the old half and the new one once. */
            const mcpwm_comparator_config_t cc = { .flags.update_cmp_on_tez = true };
            err = mcpwm_new_comparator(s_mc[u].oper, &cc, &s_mc[u].cmp[o]);
        }
    }
    if (err == ESP_OK) {
        const mcpwm_timer_config_t tc = {
            .group_id      = 0,
            .clk_src       = MCPWM_TIMER_CLK_SRC_PLL160M,
            .resolution_hz = ZBC_PWM_MCPWM_CLK_HZ,
            .count_mode    = MCPWM_TIMER_COUNT_MODE_UP_DOWN,
            .period_ticks  = 2,
        };
        mcpwm_timer_handle_t t;
        err = mcpwm_new_timer(&tc, &t);
        if (err == ESP_OK) {
            mcpwm_del_timer(t);
        }
    }
    s_mc_state = err == ESP_OK ? 1 : -1;
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "MCPWM refused (0x%x): the lights planned on it stay dark", err);
    }
    return err == ESP_OK;
}

/* Unit u's timer at hz, or none for 0. The lights on it are unbound by now: a
 * light whose unit changes frequency is not carried over. */
static void mc_set_timer_locked(int u, uint16_t hz)
{
    mc_unit_t *m = &s_mc[u];
    const int  t = ZBC_PWM_LEDC_TIMERS + u;
    if (m->timer) {
        /* Deleted only once it has stopped at its zero, up to a period later:
         * the hardware timer takes a new timer's divider only from rest, and
         * one remade while it ran on kept the old divider (on the bench a unit
         * moved from 1000 Hz to 300 ran at 750). */
        mcpwm_timer_start_stop(m->timer, MCPWM_TIMER_STOP_EMPTY);
        vTaskDelay(pdMS_TO_TICKS(1000 / (s_timer_hz[t] ? s_timer_hz[t] : 100) + 2));
        mcpwm_timer_disable(m->timer);
        mcpwm_del_timer(m->timer);
        m->timer = NULL;
    }
    s_timer_hz[t] = 0;
    if (!hz) {
        return;
    }
    uint32_t                   div;
    const uint32_t             peak = zbc_mcpwm_peak(hz, &div);
    const mcpwm_timer_config_t tc   = {
        .group_id      = 0,
        .clk_src       = MCPWM_TIMER_CLK_SRC_PLL160M,
        .resolution_hz = ZBC_PWM_MCPWM_CLK_HZ / div,
        .count_mode    = MCPWM_TIMER_COUNT_MODE_UP_DOWN,
        .period_ticks  = 2 * peak,
    };
    mcpwm_timer_handle_t timer   = NULL;
    bool                 enabled = false;
    esp_err_t            err     = mcpwm_new_timer(&tc, &timer);
    if (err == ESP_OK) {
        err = mcpwm_operator_connect_timer(m->oper, timer);
    }
    if (err == ESP_OK) {
        err     = mcpwm_timer_enable(timer);
        enabled = err == ESP_OK;
    }
    if (err == ESP_OK) {
        err = mcpwm_timer_start_stop(timer, MCPWM_TIMER_START_NO_STOP);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "PWM timer %d (MCPWM unit %d) refused %u Hz (0x%x)", t, u, (unsigned)hz, err);
        if (enabled) {
            mcpwm_timer_disable(timer);
        }
        if (timer) {
            mcpwm_del_timer(timer);
        }
        return;
    }
    m->timer      = timer;
    m->peak       = peak;
    s_timer_hz[t] = hz;
    ESP_LOGI(TAG, "PWM timer %d (MCPWM unit %d): %u Hz at %u counts", t, u, (unsigned)hz, (unsigned)peak);
}

/* Every unit's lock to another let go and its sync source deleted, before any
 * timer is replaced. A unit let go runs on at the phase it has. */
static void mc_unlock_locked(void)
{
    const mcpwm_timer_sync_phase_config_t none = { .sync_src = NULL };
    for (int u = 0; u < ZBC_PWM_MCPWM_UNITS; u++) {
        if (s_mc[u].timer) {
            mcpwm_timer_set_phase_on_sync(s_mc[u].timer, &none);
        }
    }
    for (int u = 0; u < ZBC_PWM_MCPWM_UNITS; u++) {
        if (s_mc[u].sync) {
            mcpwm_del_sync_src(s_mc[u].sync);
            s_mc[u].sync = NULL;
        }
    }
}

/* Locks every unit to the first unit at its frequency, at its phase deg[u]:
 * at the first's zero the unit is set to where it then is in its own period.
 * A unit already in place is set to the count it has, so locking again after
 * a reload changes nothing; a unit just made takes its place at the first
 * zero. Same clock, same period: once placed, they stay placed. */
static void mc_lock_locked(const uint16_t deg[ZBC_PWM_MCPWM_UNITS])
{
    for (int u = 0; u < ZBC_PWM_MCPWM_UNITS; u++) {
        const uint16_t hz   = s_timer_hz[ZBC_PWM_LEDC_TIMERS + u];
        int            lead = -1;
        for (int v = 0; v < u && lead < 0; v++) {
            if (hz && s_timer_hz[ZBC_PWM_LEDC_TIMERS + v] == hz) {
                lead = v;
            }
        }
        if (lead < 0) {
            continue;
        }
        mc_unit_t *m = &s_mc[lead];
        if (!m->sync) {
            const mcpwm_timer_sync_src_config_t sc = { .timer_event = MCPWM_TIMER_EVENT_EMPTY };
            if (mcpwm_new_timer_sync_src(m->timer, &sc, &m->sync) != ESP_OK) {
                ESP_LOGW(TAG, "MCPWM unit %d cannot lead unit %d: their phases are left to chance", lead, u);
                m->sync = NULL;
                continue;
            }
        }
        /* Its zero `rel` degrees after the lead's: at the lead's zero it is
         * counting down to its own, rel/180 of its peak away - or, past half a
         * period, up from it. */
        const uint32_t                        rel  = (deg[u] + 360u - deg[lead]) % 360u;
        const uint32_t                        peak = s_mc[u].peak;
        const mcpwm_timer_sync_phase_config_t pc   = {
            .sync_src    = m->sync,
            .count_value = rel <= 180 ? peak * rel / 180 : peak * (360 - rel) / 180,
            .direction   = rel > 0 && rel <= 180 ? MCPWM_TIMER_DIRECTION_DOWN : MCPWM_TIMER_DIRECTION_UP,
        };
        mcpwm_timer_set_phase_on_sync(s_mc[u].timer, &pc);
    }
}

/* Binds an MCPWM output to the pin, dark, its pulse centred on its timer's
 * zero or peak (zbc_mcpwm_out): the compare value counting up sets the level
 * the output has at the peak, counting down the level it has at the zero, and
 * the zero and the peak set those again. */
static bool mc_bind_locked(int gpio, int ch, bool active_low, bool at_peak)
{
    mc_unit_t *m = mc_unit_of(ch);
    const int  o = mc_output_of(ch);
    if (!m->timer || m->gen[o]) {
        return false;
    }
    const mcpwm_generator_config_t gc         = { .gen_gpio_num = gpio, .flags.invert_pwm = active_low };
    const mcpwm_generator_action_t at_zero_is = at_peak ? MCPWM_GEN_ACTION_LOW : MCPWM_GEN_ACTION_HIGH;
    const mcpwm_generator_action_t at_peak_is = at_peak ? MCPWM_GEN_ACTION_HIGH : MCPWM_GEN_ACTION_LOW;
    mcpwm_gen_handle_t             g          = NULL;
    esp_err_t                      err        = mcpwm_new_generator(m->oper, &gc, &g);
    if (err == ESP_OK) {
        err = mcpwm_generator_set_force_level(g, 0, true);
    }
    if (err == ESP_OK) {
        err = mcpwm_generator_set_action_on_compare_event(
            g, MCPWM_GEN_COMPARE_EVENT_ACTION(MCPWM_TIMER_DIRECTION_UP, m->cmp[o], at_peak_is));
    }
    if (err == ESP_OK) {
        err = mcpwm_generator_set_action_on_compare_event(
            g, MCPWM_GEN_COMPARE_EVENT_ACTION(MCPWM_TIMER_DIRECTION_DOWN, m->cmp[o], at_zero_is));
    }
    if (err == ESP_OK) {
        err = mcpwm_generator_set_action_on_timer_event(
            g, MCPWM_GEN_TIMER_EVENT_ACTION(MCPWM_TIMER_DIRECTION_UP, MCPWM_TIMER_EVENT_EMPTY, at_zero_is));
    }
    if (err == ESP_OK) {
        err = mcpwm_generator_set_action_on_timer_event(
            g, MCPWM_GEN_TIMER_EVENT_ACTION(MCPWM_TIMER_DIRECTION_DOWN, MCPWM_TIMER_EVENT_FULL, at_peak_is));
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "PWM channel %d (MCPWM) on GPIO %d refused (0x%x)", ch, gpio, err);
        if (g) {
            mcpwm_del_generator(g);
        }
        return false;
    }
    m->gen[o] = g;
    return true;
}

/* Dark, then the output let go. The driver leaves the pin floating; it is
 * driven at the dark level instead, until a channel takes it or the reload
 * hands it back. */
static void mc_unbind_locked(int gpio, int ch, bool active_low)
{
    mc_unit_t *m = mc_unit_of(ch);
    const int  o = mc_output_of(ch);
    if (!m->gen[o]) {
        return;
    }
    mcpwm_generator_set_force_level(m->gen[o], 0, true);
    mcpwm_del_generator(m->gen[o]);
    m->gen[o] = NULL;
    drive(gpio, false, active_low);
    gpio_set_direction(gpio, GPIO_MODE_OUTPUT);
}

/* A channel of a light as it is stopped when not carried over: at the level
 * that leaves the LEDs dark, through whatever inversion is applied. */
static void stop_channel_locked(const live_light_t *l, int k)
{
    if (is_mc_channel(l->ch[k])) {
        mc_unbind_locked(l->pin[k], l->ch[k], l->active_low);
    } else {
        ledc_stop(LEDC_MODE, l->ch[k], l->sent[k].invert ? 1 : 0);
    }
}

static void save_waiting(void);

/* The last frame of a strip that is let go. Its LEDs hold their colour for as long as
 * they have power, so whatever the lights after it do not draw over goes dark first. */
static void strip_let_go_locked(const live_light_t *l, const live_light_t *next, size_t n)
{
    strip_t *s       = l->strip;
    bool     covered = false;
    for (size_t i = 0; i < n && !covered; i++) {
        const strip_t *t = next[i].used ? next[i].strip : NULL;
        covered = t && next[i].gpio == l->gpio && next[i].active_low == l->active_low &&
                  t->model.rgbw == s->model.rgbw && t->len >= s->len;
    }
    if (s->out && !covered) {
        led_strip_out_wait(s->out);
        memset(s->buf, 0, s->len);
        led_strip_out_send(s->out, s->buf, s->len);
    }
    led_strip_out_del(s->out);          /* once that frame is out */
    free(s);
}

esp_err_t local_lights_reload(void)
{
    if (!s_lock) {
        return ESP_OK;
    }
    /* A light that is rewired starts from what is stored. */
    save_waiting();
    /* The table and the lights built from it are ~3.3 KB at eight lights, so they
     * are on the heap for the reload's length, not on the caller's stack: a
     * light's PATCH runs this on httpd's 6 KB, and as locals they made a 3.5 KB
     * frame that the NVS call below it took past the end (bad-og, 2026-10-10:
     * a stack protection fault on every change of a light's mix). */
    struct {
        zbc_light_t  cfg[CONFIG_ZBC_MAX_LIGHTS];
        live_light_t next[CONFIG_ZBC_MAX_LIGHTS];
    } *buf = malloc(sizeof(*buf));
    if (!buf) {
        ESP_LOGW(TAG, "no memory to apply the wired lights' table");
        return ESP_ERR_NO_MEM;
    }
    zbc_light_t  *cfg  = buf->cfg;
    live_light_t *next = buf->next;
    const size_t  n    = light_db_snapshot(cfg, CONFIG_ZBC_MAX_LIGHTS);

    uint16_t hz[CONFIG_ZBC_MAX_LIGHTS]    = { 0 };
    uint8_t  chans[CONFIG_ZBC_MAX_LIGHTS] = { 0 };
    for (size_t i = 0; i < n; i++) {
        if (pwm_ready(&cfg[i])) {
            hz[i]    = cfg[i].pwm_hz;
            chans[i] = zbc_light_pwm_channels(cfg[i].kind);
        }
    }
    zbc_pwm_slot_t slot[CONFIG_ZBC_MAX_LIGHTS];
    uint16_t       timer_hz[ZBC_PWM_TIMERS];
    const char    *why = zbc_pwm_plan(hz, chans, n, slot, timer_hz);
    if (why) {
        /* The HTTP layer runs the same plan before it stores anything, so this is
         * a table from a build with other limits. Dark rather than half-driven. */
        ESP_LOGW(TAG, "PWM lights left dark: %s", why);
        memset(hz, 0, sizeof(hz));
        zbc_pwm_plan(hz, chans, n, slot, timer_hz);
    }

    int strips = 0, strips_seen = 0;
    for (size_t i = 0; i < n; i++) {
        strips += strip_ready(&cfg[i]) && strips < LED_STRIP_OUT_MAX;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    const int64_t now = esp_timer_get_time();
    bool          wanted[SOC_GPIO_PIN_COUNT] = { 0 };
    memset(next, 0, sizeof(buf->next));

    for (size_t i = 0; i < n; i++) {
        const zbc_light_t  *c     = &cfg[i];
        live_light_t       *l     = &next[i];
        const live_light_t *old   = find_locked(c->id);
        const bool          pwm   = is_pwm(c->kind) && pwm_ready(c);
        const bool          plain = c->kind == ZBC_LIGHT_ONOFF && c->gpio >= 0 &&
                                    !local_light_pin_problem(c->gpio);
        /* The chip's RMT drives two strips; a table with more is from a build
         * with other limits, as with PWM above. */
        const bool          strip = strip_ready(c) && strips_seen < LED_STRIP_OUT_MAX;
        if (strip_ready(c) && !strip) {
            ESP_LOGW(TAG, "Wired light %u left dark: the chip drives %d LED strips", (unsigned)c->id,
                     LED_STRIP_OUT_MAX);
        }
        if (!pwm && !plain && !strip) {
            continue;
        }
        l->used       = true;
        l->id         = c->id;
        l->kind       = c->kind;
        l->gpio       = c->gpio;
        l->active_low = c->active_low;
        l->boot       = c->boot;
        l->mix        = c->mix;
        l->pwm_hz     = pwm ? c->pwm_hz : 0;
        l->cold_m     = 1000000u / c->cold_k;
        l->warm_m     = 1000000u / c->warm_k;
        /* A two-channel light has no neutral; the midpoint keeps the three in order. */
        l->neutral_m  = c->kind == ZBC_LIGHT_CNW && c->neutral_k ? 1000000u / c->neutral_k
                                                                 : (l->cold_m + l->warm_m) / 2;
        memcpy(l->curve, c->curve, sizeof(l->curve));
        memset(l->pin, -1, sizeof(l->pin));
        memset(l->ch, -1, sizeof(l->ch));
        l->nch        = pwm ? (uint8_t)light_channels(c, l->pin, l->role) : 0;
        l->timer      = slot[i].timer;
        for (int k = 0; k < l->nch; k++) {
            l->ch[k] = slot[i].ch[k];
        }
        l->phase_deg  = pwm ? slot[i].phase_deg : 0;
        l->peak       = pwm ? slot[i].peak : 0;
        const bool mc = l->timer >= ZBC_PWM_LEDC_TIMERS;
        if (pwm && (!old || old->timer != l->timer || old->phase_deg != l->phase_deg)) {
            ESP_LOGI(TAG, "Wired light %u: PWM timer %d%s, phase %u deg", (unsigned)c->id, l->timer,
                     mc ? " (MCPWM)" : "", (unsigned)l->phase_deg);
        }
        l->max        = !pwm ? 0 : mc ? zbc_mcpwm_peak(c->pwm_hz, NULL) : (1u << zbc_pwm_resolution(c->pwm_hz));

        const bool same_wiring = old && old->kind == c->kind && old->gpio == l->gpio &&
                                 old->nch == l->nch && memcmp(old->pin, l->pin, sizeof(l->pin)) == 0;
        if (same_wiring) {
            /* Saving the editor must not flash the light. */
            l->on          = old->on;
            l->off_at_end  = old->off_at_end;
            l->moving      = old->moving;
            l->remembered  = old->remembered;
            l->level       = old->level;
            l->mireds      = old->mireds;
            l->dirty_since = old->dirty_since;
            if (pwm || strip) {
                /* The two colour temperatures may have moved. A colour on its way goes
                 * on: this runs for every light when any one of them is saved. */
                ramp_clamp(&l->mireds, l->cold_m, l->warm_m);
            }
            if (old->boot != l->boot) {
                mark_dirty(l, now);     /* from now on its state is stored: this one first */
            }
        } else {
            boot_state(c, l, now);
        }
        if (strip) {
            const uint8_t symbols = (uint8_t)(led_strip_out_symbols(strips_seen, strips) / 48);
            strips_seen++;
            strip_t   *was  = same_wiring ? old->strip : NULL;
            const bool rgbw = (c->strip_flags & ZBC_STRIP_F_RGBW) != 0;
            if (was && was->out && was->geom.pixels == c->strip_pixels && was->model.rgbw == rgbw &&
                was->symbols == symbols && old->active_low == c->active_low) {
                /* The same channel and the same frame: saving the editor does not
                 * flash it, and whatever else changed is redrawn in place. */
                l->strip      = was;
                l->configured = true;
                strip_restyle_locked(was, c);
            } else {
                const size_t len = strip_bytes(c->strip_pixels, c->strip_flags);
                strip_t     *s   = calloc(1, sizeof(*s) + 2 * len);
                if (!s) {
                    ESP_LOGW(TAG, "Wired light %u left dark: no memory for %u pixels", (unsigned)c->id,
                             (unsigned)c->strip_pixels);
                    l->used = false;
                    continue;
                }
                s->symbols = symbols;
                s->len     = len;
                s->snap    = s->buf + len;
                s->geom    = (strip_geom_t){ .pixels = c->strip_pixels, .flags = c->strip_flags };
                s->dark_left = STRIP_DARK_REPEATS;   /* the LEDs may have kept a colour over a restart */
                ramp_settle(&s->mix, STRIP_MIX_ONE);
                ramp_settle(&s->fx_blend, STRIP_MIX_ONE);
                if (was) {
                    /* The same strip with another length or another kind of LED:
                     * its colour and its effect stay. */
                    s->ct        = was->ct;
                    s->shown     = was->shown;
                    s->save_due  = was->save_due;
                    s->fx.effect = was->fx.effect;
                    s->fx.speed  = was->fx.speed;
                    s->fx_t0     = was->fx_t0;
                } else {
                    s->ct = !light_db_load_gradient(c->id, &s->shown);   /* none: the white boot_state gave it */
                    uint8_t effect, speed;
                    if (light_db_load_effect(c->id, &effect, &speed)) {
                        s->fx.effect = effect;
                        s->fx.speed  = speed;
                        s->fx_t0     = now;
                    }
                }
                strip_restyle_locked(s, c);    /* white_k 0: the LEDs and the colours worked out */
                l->strip = s;
            }
        }
        if (pwm && same_wiring && old->configured && old->timer == l->timer &&
            memcmp(old->ch, l->ch, sizeof(l->ch)) == 0 && old->pwm_hz == l->pwm_hz &&
            old->peak == l->peak && old->active_low == l->active_low) {
            l->configured = true;
            l->sent_valid = old->sent_valid;
            memcpy(l->sent, old->sent, sizeof(l->sent));
        }
        wanted[l->gpio] = true;
        for (int k = 0; k < l->nch; k++) {
            wanted[l->pin[k]] = true;
        }
    }

    /* Channels that are not carried over are stopped at the level that leaves
     * the LEDs dark - through whatever inversion is currently applied. */
    for (size_t j = 0; j < CONFIG_ZBC_MAX_LIGHTS; j++) {
        const live_light_t *o = &s_live[j];
        if (!o->used || !o->configured) {
            continue;
        }
        bool kept = false;
        for (size_t i = 0; i < n && !kept; i++) {
            kept = next[i].used && next[i].configured && next[i].id == o->id;
        }
        for (int k = 0; !kept && k < o->nch; k++) {
            stop_channel_locked(o, k);
        }
    }
    /* A strip that is gone, or is made anew, gives its channel back first: there
     * are two, and the new one may need this one's. */
    for (size_t j = 0; j < CONFIG_ZBC_MAX_LIGHTS; j++) {
        strip_t *o = s_live[j].used ? s_live[j].strip : NULL;
        bool     kept = false;
        for (size_t i = 0; o && i < n && !kept; i++) {
            kept = next[i].used && next[i].strip == o;
        }
        if (o && !kept) {
            strip_let_go_locked(&s_live[j], next, n);
            s_live[j].strip = NULL;
        }
    }
    for (int pin = 0; pin < SOC_GPIO_PIN_COUNT; pin++) {
        if (s_owned[pin] && !wanted[pin]) {
            /* That leaves it pulled up, which switches on whatever an active-high pin
             * drives through no more than a weak pull-down of its own. */
            gpio_reset_pin(pin);
            gpio_set_pull_mode(pin, s_owned[pin] == PIN_DARK_HIGH ? GPIO_PULLUP_ONLY : GPIO_PULLDOWN_ONLY);
            s_owned[pin] = PIN_FREE;
        }
    }

    /* Every timer on PLL_DIV, never LEDC_AUTO_CLK: the C6's low-speed timers
     * share one clock source, and auto could pick RC_FAST for a low frequency
     * and lock every later timer out ("timer clock conflict"). */
    for (int t = 0; t < ZBC_PWM_LEDC_TIMERS; t++) {
        if (timer_hz[t] == 0 || timer_hz[t] == s_timer_hz[t]) {
            continue;
        }
        const ledc_timer_config_t tc = {
            .speed_mode      = LEDC_MODE,
            .duty_resolution = (ledc_timer_bit_t)zbc_pwm_resolution(timer_hz[t]),
            .timer_num       = (ledc_timer_t)t,
            .freq_hz         = timer_hz[t],
            .clk_cfg         = LEDC_USE_PLL_DIV_CLK,
        };
        const esp_err_t err = ledc_timer_config(&tc);
        if (err == ESP_OK) {
            s_timer_hz[t] = timer_hz[t];
            ESP_LOGI(TAG, "PWM timer %d: %u Hz at %u bits", t, (unsigned)timer_hz[t],
                     (unsigned)tc.duty_resolution);
        } else {
            ESP_LOGW(TAG, "PWM timer %d refused %u Hz (0x%x)", t, (unsigned)timer_hz[t], err);
            s_timer_hz[t] = 0;
        }
    }

    /* MCPWM, started at the first light planned on it: the units' locks let go
     * while a timer is replaced, then made again for the plan's phases. */
    bool mc_wanted = false;
    for (int t = ZBC_PWM_LEDC_TIMERS; t < ZBC_PWM_TIMERS; t++) {
        mc_wanted |= timer_hz[t] != 0;
    }
    if (s_mc_state > 0 || (mc_wanted && mc_start_locked())) {
        uint16_t deg[ZBC_PWM_MCPWM_UNITS] = { 0 };
        for (size_t i = 0; i < n; i++) {
            for (int k = 0; k < chans[i] && slot[i].timer >= ZBC_PWM_LEDC_TIMERS; k++) {
                deg[(slot[i].ch[k] - ZBC_PWM_LEDC_CHANNELS) / 2] = zbc_mcpwm_unit_deg(&slot[i], k);
            }
        }
        mc_unlock_locked();
        for (int u = 0; u < ZBC_PWM_MCPWM_UNITS; u++) {
            const int t = ZBC_PWM_LEDC_TIMERS + u;
            if (timer_hz[t] != s_timer_hz[t]) {
                mc_set_timer_locked(u, timer_hz[t]);
            }
        }
        mc_lock_locked(deg);
    }

    for (size_t i = 0; i < n; i++) {
        live_light_t *l = &next[i];
        if (!l->used) {
            continue;
        }
        if (l->kind == ZBC_LIGHT_ONOFF) {
            /* The level is latched before the pin becomes an output, so a light
             * meant to stay off does not blink on while it is configured. */
            drive(l->gpio, l->on, l->active_low);
            gpio_config_t io = {
                .pin_bit_mask = 1ULL << l->gpio,
                .mode         = GPIO_MODE_OUTPUT,
                .pull_up_en   = GPIO_PULLUP_DISABLE,
                .pull_down_en = GPIO_PULLDOWN_DISABLE,
                .intr_type    = GPIO_INTR_DISABLE,
            };
            if (gpio_config(&io) != ESP_OK) {
                ESP_LOGW(TAG, "GPIO %d refused by the driver", l->gpio);
                l->used = false;
                continue;
            }
            /* Shelly OS leaves pad hold enabled across soft resets (OTA
             * conversion); release it after latching the level so the relay
             * responds without needing a power cycle. */
            gpio_hold_dis((gpio_num_t)l->gpio);
            drive(l->gpio, l->on, l->active_low);
            own_pin(l->gpio, l->active_low);
            if (l->boot == ZBC_LIGHT_BOOT_LAST) {
                light_db_save_state(l->id, &(zbc_light_state_t){ .on = l->on });
            }
            continue;
        }
        if (l->kind == ZBC_LIGHT_STRIP) {
            strip_t *s = l->strip;
            if (!s->out && led_strip_out_new(l->gpio, l->active_low, s->symbols * 48, &s->out) != ESP_OK) {
                continue;               /* no channel: dark, and commands answer "not wired up" */
            }
            gpio_hold_dis((gpio_num_t)l->gpio);   /* as for a relay above */
            own_pin(l->gpio, l->active_low);
            l->configured    = true;
            apply_strip_locked(l, now);
            continue;
        }
        if (l->configured) {
            continue;
        }
        bool ready = l->timer >= 0;
        for (int k = 0; ready && k < l->nch; k++) {
            ready = s_timer_hz[channel_timer(l, k)] == l->pwm_hz;
        }
        if (!ready) {
            continue;                   /* no channels, or a timer was refused: dark */
        }
        int bound = 0;
        while (bound < l->nch &&
               (is_mc_channel(l->ch[bound])
                    ? mc_bind_locked(l->pin[bound], l->ch[bound], l->active_low, (l->peak >> bound) & 1)
                    : bind_channel(l->pin[bound], l->ch[bound], l->timer, l->active_low))) {
            bound++;
        }
        if (bound < l->nch) {
            /* An MCPWM output stays taken until it is let go. */
            for (int k = 0; k < bound; k++) {
                if (is_mc_channel(l->ch[k])) {
                    mc_unbind_locked(l->pin[k], l->ch[k], l->active_low);
                    own_pin(l->pin[k], l->active_low);
                }
            }
            continue;
        }
        for (int k = 0; k < l->nch; k++) {
            gpio_hold_dis((gpio_num_t)l->pin[k]);
            own_pin(l->pin[k], l->active_low);
        }
        l->configured = true;
        l->sent_valid = false;
        apply_pwm_locked(l, now);
    }

    _Static_assert(sizeof(s_live) == sizeof(buf->next), "s_live and the reload's lights differ");
    memcpy(s_live, next, sizeof(s_live));
    xSemaphoreGive(s_lock);
    free(buf);
    wake();
    return ESP_OK;
}

void local_lights_resume_once(void)
{
    s_resume_once = true;
}

/* Stores where every light is, or only what the fade task has yet to (`waiting`): it
 * leaves a light ten quiet seconds first. */
static void save_states(bool waiting)
{
    /* Bounded: this is on the way into a restart, which must not hang on a light. */
    if (!s_lock || xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return;
    }
    uint16_t          ids[CONFIG_ZBC_MAX_LIGHTS];
    zbc_light_state_t states[CONFIG_ZBC_MAX_LIGHTS];
    uint16_t          gids[LED_STRIP_OUT_MAX];
    zbc_gradient_t    grads[LED_STRIP_OUT_MAX];
    uint8_t           gfx[LED_STRIP_OUT_MAX][2];
    int               n = 0, gn = 0;
    for (int i = 0; i < CONFIG_ZBC_MAX_LIGHTS; i++) {
        live_light_t *l = &s_live[i];
        if (l->used && l->strip && gn < LED_STRIP_OUT_MAX && (!waiting || l->strip->save_due)) {
            gids[gn]   = l->id;
            grads[gn]  = l->strip->ct ? (zbc_gradient_t){ 0 } : l->strip->shown;
            gfx[gn][0] = l->strip->fx.effect;
            gfx[gn][1] = l->strip->fx.speed;
            gn++;
            l->strip->save_due = 0;
        }
        if (l->used && (!waiting || l->dirty_since)) {
            ids[n]    = l->id;
            states[n] = (zbc_light_state_t){
                .on = l->on && !l->off_at_end, .level = l->remembered, .mireds = (uint16_t)l->mireds.to,
            };
            n++;
            l->dirty_since = 0;
        }
    }
    xSemaphoreGive(s_lock);
    for (int i = 0; i < n; i++) {
        light_db_save_state(ids[i], &states[i]);
    }
    for (int i = 0; i < gn; i++) {
        light_db_save_gradient(gids[i], &grads[i]);
        light_db_save_effect(gids[i], gfx[i][0], gfx[i][1]);
    }
}

static void save_waiting(void)
{
    save_states(true);
}

void local_lights_save_all(void)
{
    save_states(false);
}

__attribute__((weak)) void local_lights_before_restart(void)
{
    save_waiting();
}

esp_err_t local_lights_start(void)
{
    if (s_lock) {
        return ESP_OK;
    }
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        return ESP_ERR_NO_MEM;
    }
    /* Above the web server, the Zigbee main loop and the Matter bridge (all 5 or
     * below). A ramp is computed from the clock, so a tick another task holds up
     * is taken as one jump, and near black a jump of a few ticks is several
     * times the light. At priority 3, switching a room on and off over the API
     * left one fade tick in 28 over 20 ms late, and one in 16 with the page
     * polling, the worst 109 ms - an eighth of a 0.8 s fade at once (`wired` in
     * /api/status). A tick is a few
     * hundred microseconds of LEDC writes, only while something moves; Wi-Fi
     * and lwIP stay above it. */
    if (xTaskCreate(fade_task, "lights", 2560, NULL, 6, &s_task) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    if (esp_register_shutdown_handler(local_lights_before_restart) != ESP_OK) {
        ESP_LOGW(TAG, "No restart hook: a light changed just before a restart comes back as it was before");
    }
    local_lights_reload();
    s_resume_once = false;
    return ESP_OK;
}

/* ------------------------------------------------------------- interlock */

void local_lights_hold(bool held)
{
    if (!s_lock) {
        s_held = held;          /* before start: reload reads it for the power-on state */
        return;
    }
    uint16_t ids[CONFIG_ZBC_MAX_LIGHTS];
    int      saves = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const bool changed = s_held != held;
    s_held = held;
    if (held) {
        const int64_t now = esp_timer_get_time();
        for (size_t i = 0; i < CONFIG_ZBC_MAX_LIGHTS; i++) {
            live_light_t *l = &s_live[i];
            if (l->used && l->strip && l->strip->compare_until) {
                /* Being calibrated, it is lit whatever its state says. */
                l->strip->compare_until = 0;
                l->strip->stale         = true;
                if (!l->on) {
                    apply_locked(l, now);
                }
            }
            if (!l->used || (!l->on && !l->off_at_end)) {
                continue;
            }
            /* At once, not faded: this is a relay on a board that is too hot. */
            l->on         = false;
            l->off_at_end = false;
            if (l->kind == ZBC_LIGHT_ONOFF) {
                drive(l->gpio, false, l->active_low);
                if (l->boot == ZBC_LIGHT_BOOT_LAST) {
                    ids[saves++] = l->id;
                }
            } else {
                ramp_settle(&l->level, (int64_t)l->remembered * 1000);
                apply_locked(l, now);
                mark_dirty(l, now);
            }
            ESP_LOGW(TAG, "Wired light %u switched off: too hot", (unsigned)l->id);
        }
    }
    xSemaphoreGive(s_lock);
    for (int k = 0; k < saves; k++) {
        light_db_save_state(ids[k], &(zbc_light_state_t){ .on = 0 });
    }
    if (changed) {
        zbc_state_bump();
        wake();
    }
}

bool local_lights_held(void)
{
    return s_held;
}

/* ---------------------------------------------------------------- commands */

/* What a command needs of the light it is for. */
typedef enum {
    NEED_SWITCH,                      /* any light */
    NEED_LEVEL,                       /* a light that dims: tunable white, dimmable or a strip */
    NEED_CT,                          /* tunable white, two channels or three, or a strip */
    NEED_COLOR,                       /* a strip */
} need_t;

/* Returns with s_lock held on ESP_OK. */
static esp_err_t lock_light(uint16_t id, need_t need, live_light_t **out)
{
    if (!s_lock) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    live_light_t *l   = find_locked(id);
    esp_err_t     err = ESP_OK;
    if (!l || (dims(l->kind) && !l->configured)) {
        err = light_db_get(id, NULL) ? ESP_ERR_INVALID_STATE : ESP_ERR_NOT_FOUND;
    } else if ((need == NEED_LEVEL && !dims(l->kind)) ||
               (need == NEED_CT && !zbc_light_tunable(l->kind) && !l->strip) ||
               (need == NEED_COLOR && !l->strip)) {
        err = ESP_ERR_NOT_SUPPORTED;
    }
    if (err != ESP_OK) {
        xSemaphoreGive(s_lock);
        return err;
    }
    *out = l;
    return ESP_OK;
}

static void unlock_changed(live_light_t *l, int64_t now)
{
    if (l->strip && l->strip->compare_until) {
        l->strip->compare_until = 0;    /* a command ends a comparison */
        l->strip->stale         = true;
    }
    mark_dirty(l, now);
    xSemaphoreGive(s_lock);
    zbc_state_bump();                 /* a wired light is a device the page shows */
    wake();
}

esp_err_t local_light_set(uint16_t id, zb_onoff_cmd_t cmd)
{
    live_light_t   *l;
    const esp_err_t err = lock_light(id, NEED_SWITCH, &l);
    if (err != ESP_OK) {
        return err;
    }
    const int64_t now = esp_timer_get_time();
    const bool    was = l->on && !l->off_at_end;
    const bool    on  = cmd == ZB_ONOFF_TOGGLE ? !was : cmd == ZB_ONOFF_ON;
    if (on && s_held) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_ALLOWED;
    }

    if (l->kind == ZBC_LIGHT_ONOFF) {
        l->on = on;
        drive(l->gpio, on, l->active_low);
        const bool remember = l->boot == ZBC_LIGHT_BOOT_LAST;
        const int  pin      = l->gpio;
        xSemaphoreGive(s_lock);
        if (on != was) {
            ESP_LOGI(TAG, "Wired light %u (GPIO %d) %s", (unsigned)id, pin, on ? "on" : "off");
            /* As unlock_changed does for a light that dims: the page shows it, and on
             * a node this is what makes the Zigbee attributes follow. */
            zbc_state_bump();
        }
        if (remember) {
            light_db_save_state(id, &(zbc_light_state_t){ .on = on });
        }
        return ESP_OK;
    }

    l->on         = on;
    l->off_at_end = false;
    ramp_settle(&l->level, (int64_t)l->remembered * 1000);
    unlock_changed(l, now);
    return ESP_OK;
}

/* With the lock held, which this gives back. */
static esp_err_t set_level_locked(live_light_t *l, uint8_t level, uint16_t transition_ds)
{
    if (level > 0 && s_held) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_ALLOWED;
    }
    const int64_t now = esp_timer_get_time();
    if (level == 0) {
        if (l->on) {
            ramp_start(&l->level, ramp_now(&l->level, now), 0, transition_ds, now, RAMP_EASED_LIGHT);
            l->off_at_end = true;
        }
    } else {
        /* From dark, the ramp starts at the bottom rather than at the level the
         * light was switched off at: nothing is lit to jump to. That one is a
         * switch-on and eases; from lit it may be one link of a chain. */
        const bool from_dark = !l->on;
        l->on         = true;
        l->off_at_end = false;
        l->remembered = level;
        ramp_start(&l->level, from_dark ? 0 : ramp_now(&l->level, now), (int64_t)level * 1000,
                   transition_ds, now, from_dark ? RAMP_EASED_LIGHT : RAMP_LINEAR);
    }
    unlock_changed(l, now);
    return ESP_OK;
}

esp_err_t local_light_set_level(uint16_t id, uint8_t level, uint16_t transition_ds)
{
    live_light_t   *l;
    const esp_err_t err = lock_light(id, NEED_LEVEL, &l);
    if (err != ESP_OK) {
        return err;
    }
    return set_level_locked(l, level, transition_ds);
}

/* From dark, the colour comes up with the fade from the light's warmest, so a light
 * set cold last time does not start cold. Towards the colour it was left heading for: a
 * colour sent with the switch-on then takes over from wherever this has got to, and with
 * none sent it still ends where it should. Lit, it carries on from where it is. */
static void warm_up_with_fade_locked(live_light_t *l, uint8_t level, uint16_t transition_ds)
{
    if (!l->on && level > 0 && transition_ds && zbc_light_tunable(l->kind)) {
        ramp_start(&l->mireds, l->warm_m, l->mireds.to, transition_ds, esp_timer_get_time(), RAMP_EASED);
    }
}

esp_err_t local_light_on_at(uint16_t id, uint8_t level, uint16_t transition_ds)
{
    live_light_t   *l;
    const esp_err_t err = lock_light(id, NEED_LEVEL, &l);
    if (err != ESP_OK) {
        return err;
    }
    warm_up_with_fade_locked(l, level, transition_ds);
    return set_level_locked(l, level, transition_ds);
}

esp_err_t local_light_on(uint16_t id, uint16_t transition_ds)
{
    live_light_t   *l;
    const esp_err_t err = lock_light(id, NEED_SWITCH, &l);
    if (err != ESP_OK) {
        return err;
    }
    if (dims(l->kind) && transition_ds) {
        /* Not fade_in, which starts from black: an On that finds a fade still running
         * carries on from where the light is. */
        warm_up_with_fade_locked(l, l->remembered, transition_ds);
        return set_level_locked(l, l->remembered, transition_ds);
    }
    xSemaphoreGive(s_lock);
    return local_light_set(id, ZB_ONOFF_ON);
}

esp_err_t local_light_off(uint16_t id, uint16_t transition_ds)
{
    live_light_t   *l;
    const esp_err_t err = lock_light(id, NEED_SWITCH, &l);
    if (err != ESP_OK) {
        return err;
    }
    /* As local_light_on: no transition is Instant. local_light_fade_off is the
     * one that reads 0 as OffWithEffect's own fade. */
    const bool fades = dims(l->kind) && transition_ds;
    xSemaphoreGive(s_lock);
    return fades ? local_light_fade_off(id, transition_ds) : local_light_set(id, ZB_ONOFF_OFF);
}

esp_err_t local_light_fade_in(uint16_t id, uint8_t level, uint16_t transition_ds)
{
    live_light_t   *l;
    const esp_err_t err = lock_light(id, NEED_LEVEL, &l);
    if (err != ESP_OK) {
        return err;
    }
    if (s_held) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_ALLOWED;
    }
    const int64_t now = esp_timer_get_time();
    l->on         = true;
    l->off_at_end = false;
    l->remembered = level ? level : 1;
    /* From black, not from zb_fade_in's preset to level 1: a wired light has
     * nothing to preset, and level 1 is already a glow at 13 bits. */
    ramp_start(&l->level, 0, (int64_t)l->remembered * 1000, transition_ds, now, RAMP_EASED_LIGHT);
    unlock_changed(l, now);
    return ESP_OK;
}

esp_err_t local_light_fade_off(uint16_t id, uint16_t transition_ds)
{
    live_light_t   *l;
    const esp_err_t err = lock_light(id, NEED_LEVEL, &l);
    if (err != ESP_OK) {
        return err;
    }
    const int64_t now = esp_timer_get_time();
    if (l->on && !l->off_at_end) {
        ramp_start(&l->level, ramp_now(&l->level, now), 0, transition_ds ? transition_ds : FADE_OFF_DS, now,
                   RAMP_EASED_LIGHT);
        l->off_at_end = true;
    }
    unlock_changed(l, now);
    return ESP_OK;
}

esp_err_t local_light_glide(uint16_t id, const uint8_t *level, const uint16_t *mireds, int n,
                            uint16_t transition_ds, bool off)
{
    live_light_t   *l;
    const esp_err_t err = lock_light(id, NEED_LEVEL, &l);
    if (err != ESP_OK) {
        return err;
    }
    if (n < 2 || n > RAMP_GLIDE_POINTS) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_ARG;
    }
    if (!off && s_held) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_ALLOWED;
    }
    const int64_t now = esp_timer_get_time();
    const bool    lit = l->on && !l->off_at_end;
    if (off && !lit) {
        unlock_changed(l, now);       /* dark, or already fading out: as local_light_fade_off */
        return ESP_OK;
    }

    uint16_t pts[RAMP_GLIDE_POINTS];
    for (int i = 0; i < n; i++) {
        pts[i] = level[i];
    }
    /* A light still glowing carries on from where it is - fading out included,
     * which is lit to the eye and would otherwise drop to black first; a dark
     * one starts at black, whatever level it was switched off at. */
    const bool glowing = l->on;
    ramp_glide(&l->level, glowing ? ramp_now(&l->level, now) : 0, pts, n, 1000, transition_ds, now);
    if (mireds && l->strip && !l->strip->ct) {
        /* A strip showing a colour is taken to the colour temperatures of the
         * way, as a lamp told one leaves its colour. */
        strip_refade_locked(l, now, transition_ds);
        l->strip->ct   = true;
        l->strip->to_m = 0;
        strip_fx_recolor_locked(l->strip, now);
    }
    if (mireds && (zbc_light_tunable(l->kind) || l->strip)) {
        for (int i = 0; i < n; i++) {
            const uint32_t m = mireds[i];
            pts[i] = (uint16_t)(m < l->cold_m ? l->cold_m : (m > l->warm_m ? l->warm_m : m));
        }
        /* From dark the colour starts where the path does, at once: nothing is
         * lit to show the jump, and from wherever it was left - the middle of the
         * range after a restart - the dimmest moments would be in that colour. */
        ramp_glide(&l->mireds, glowing ? ramp_now(&l->mireds, now) : pts[0], pts, n, 1, transition_ds, now);
    }
    if (off) {
        l->off_at_end = true;         /* keeps the level to come back to */
    } else {
        l->on         = true;
        l->off_at_end = false;
        l->remembered = level[n - 1] ? level[n - 1] : 1;
    }
    unlock_changed(l, now);
    return ESP_OK;
}

esp_err_t local_light_set_ct(uint16_t id, uint16_t mireds, uint16_t transition_ds)
{
    live_light_t   *l;
    const esp_err_t err = lock_light(id, NEED_CT, &l);
    if (err != ESP_OK) {
        return err;
    }
    const int64_t  now = esp_timer_get_time();
    const uint32_t m   = mireds < l->cold_m ? l->cold_m : (mireds > l->warm_m ? l->warm_m : mireds);
    if (l->strip && !l->strip->ct) {
        /* From the colour or the gradient it shows, across to the white. */
        strip_refade_locked(l, now, transition_ds);
        l->strip->ct   = true;
        l->strip->to_m = 0;
        ramp_settle(&l->mireds, m);
        strip_fx_recolor_locked(l->strip, now);
        unlock_changed(l, now);
        return ESP_OK;
    }
    if (l->strip) {
        l->strip->save_due = now + SAVE_AFTER_US;
    }
    if (l->on && ramp_active(&l->level, now) &&
        (l->level.shape == RAMP_EASED_LIGHT || l->level.shape == RAMP_GLIDE)) {
        /* The colour of a switch-on or a switch-off (a warmth curve's, or Warm
         * while off's) moves with the light, on the fade's clock and curve,
         * whatever transition it was sent with. On its own straight line it
         * would change fastest while the light barely moved and land before it
         * (lighting.c gives a switch-on's colour a Zigbee round trip less), so a
         * light coming on would show its full-brightness colour while still
         * dim. */
        ramp_start(&l->mireds, ramp_now(&l->mireds, now), m, 0, now, RAMP_EASED);
        l->mireds.t1 = l->level.t1;
    } else {
        ramp_start(&l->mireds, ramp_now(&l->mireds, now), m, transition_ds, now, RAMP_LINEAR);
    }
    unlock_changed(l, now);
    return ESP_OK;
}

esp_err_t local_light_set_gradient(uint16_t id, const zbc_gradient_t *g, uint16_t transition_ds)
{
    if (!zbc_gradient_valid(g)) {
        return ESP_ERR_INVALID_ARG;
    }
    live_light_t   *l;
    const esp_err_t err = lock_light(id, NEED_COLOR, &l);
    if (err != ESP_OK) {
        return err;
    }
    const int64_t now  = esp_timer_get_time();
    strip_t      *s    = l->strip;
    const bool    same = !s->ct && zbc_gradient_near(&s->shown, g, 0);
    strip_refade_locked(l, now, transition_ds);
    strip_colors_gradient(&s->model, g, (s->geom.flags & ZBC_STRIP_F_LOOP) != 0, &s->to);
    s->ct    = false;
    s->shown = *g;
    if (!same) {
        strip_fx_recolor_locked(s, now);
    }
    unlock_changed(l, now);
    return ESP_OK;
}

esp_err_t local_light_set_xy(uint16_t id, uint16_t x, uint16_t y, uint16_t transition_ds)
{
    const zbc_gradient_t g = { .n = 1, .x = { x }, .y = { y } };
    return local_light_set_gradient(id, &g, transition_ds);
}

bool local_light_gradient(uint16_t id, zbc_gradient_t *out)
{
    if (!s_lock) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const live_light_t *l    = find_locked(id);
    const bool          have = l && l->strip && l->configured && !l->strip->ct;
    if (have && out) {
        *out = l->strip->shown;
    }
    xSemaphoreGive(s_lock);
    return have;
}

esp_err_t local_light_set_effect(uint16_t id, int effect, uint8_t speed)
{
    if (effect < 0 || effect >= ZBC_EFFECT_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }
    live_light_t   *l;
    const esp_err_t err = lock_light(id, NEED_COLOR, &l);
    if (err != ESP_OK) {
        return err;
    }
    if (effect != ZBC_EFFECT_NONE && !(ZBC_EFFECTS_STRIP & ZBC_EFFECT_BIT(effect))) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_SUPPORTED;
    }
    const int64_t now = esp_timer_get_time();
    strip_t      *s   = l->strip;
    if (effect != s->fx.effect) {
        strip_fx_blend_locked(s, now);
        strip_fx_setup(&s->fx, &s->model, effect, speed, s->ct ? NULL : &s->shown);
        s->fx_t0 = now;
    } else if (speed != s->fx.speed) {
        /* The same point of its cycle at the new speed: no jump to blend over. */
        const strip_fx_t was = s->fx;
        strip_fx_setup(&s->fx, &s->model, effect, speed, s->ct ? NULL : &s->shown);
        s->fx_t0 = now - (int64_t)strip_fx_retime(&was, &s->fx, (uint32_t)((now - s->fx_t0) / 1000)) * 1000;
    }
    s->stale    = true;
    s->save_due = now + SAVE_AFTER_US;
    unlock_changed(l, now);
    return ESP_OK;
}

bool local_light_effect(uint16_t id, uint8_t *effect, uint8_t *speed)
{
    if (!s_lock) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const live_light_t *l    = find_locked(id);
    const bool          have = l && l->strip && l->configured;
    if (have && effect) {
        *effect = l->strip->fx.effect;
    }
    if (have && speed) {
        *speed = l->strip->fx.speed;
    }
    xSemaphoreGive(s_lock);
    return have;
}

esp_err_t local_light_compare(uint16_t id, const uint8_t gain_pct[3], bool on)
{
    live_light_t   *l;
    const esp_err_t err = lock_light(id, NEED_COLOR, &l);
    if (err != ESP_OK) {
        return err;
    }
    strip_t *s = l->strip;
    if (!s->model.rgbw || (on && s_held)) {
        const bool rgbw = s->model.rgbw;
        xSemaphoreGive(s_lock);
        return rgbw ? ESP_ERR_NOT_ALLOWED : ESP_ERR_NOT_SUPPORTED;
    }
    if (on) {
        zbc_led_model_t m;
        zbc_led_model_init(&m, s->white_k, gain_pct);
        strip_compare_bytes(&m, s->cmp_w, s->cmp_rgb);
        s->compare_until = esp_timer_get_time() + STRIP_COMPARE_US;
        if (!s->compare_until) {
            s->compare_until = 1;
        }
    } else {
        s->compare_until = 0;
    }
    s->stale = true;
    xSemaphoreGive(s_lock);
    wake();
    return ESP_OK;
}

esp_err_t local_light_stop(uint16_t id)
{
    live_light_t   *l;
    const esp_err_t err = lock_light(id, NEED_LEVEL, &l);
    if (err != ESP_OK) {
        return err;
    }
    const int64_t now = esp_timer_get_time();
    if (!l->off_at_end) {
        const int64_t v = ramp_now(&l->level, now);
        ramp_settle(&l->level, v);
        if (l->on && v >= 1000) {
            l->remembered = (uint8_t)((v + 500) / 1000);
        }
    }
    unlock_changed(l, now);
    return ESP_OK;
}

bool local_light_get(uint16_t id, zbc_local_state_t *out)
{
    if (!s_lock) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const live_light_t *l    = find_locked(id);
    const bool          live = l && (l->kind == ZBC_LIGHT_ONOFF || l->configured);
    if (live && out) {
        const int64_t now = esp_timer_get_time();
        out->on = l->on ? 1 : 0;
        if (dims(l->kind)) {
            int64_t lvl = l->on ? (ramp_now(&l->level, now) + 500) / 1000 : l->remembered;
            out->level  = (int16_t)(lvl < 1 ? 1 : lvl);
            out->mireds = zbc_light_tunable(l->kind) || (l->strip && l->strip->ct)
                              ? (int32_t)ramp_now(&l->mireds, now) : -1;
            out->comes_back_to = l->remembered;
            out->fading_out    = l->off_at_end;
        } else {
            out->level  = -1;
            out->mireds = -1;
            out->comes_back_to = -1;
            out->fading_out    = false;
        }
    }
    xSemaphoreGive(s_lock);
    return live;
}

int local_light_pwm_phase(uint16_t id)
{
    if (!s_lock) {
        return -1;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const live_light_t *l   = find_locked(id);
    const int           deg = l && is_pwm(l->kind) && l->configured ? l->phase_deg : -1;
    xSemaphoreGive(s_lock);
    return deg;
}

void local_lights_fade_stats(local_lights_fade_stats_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_fade_stats;
    xSemaphoreGive(s_lock);
}

int local_light_state(uint16_t id)
{
    zbc_local_state_t st;
    return local_light_get(id, &st) ? st.on : -1;
}
