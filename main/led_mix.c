/* See led_mix.h. */
#include "led_mix.h"

#include "colorspace.h"

/* Red, green and blue: the middle of each range in the SK6812 RGBW datasheets,
 * chromaticity from the dominant wavelengths (about 625, 525 and 470 nm) and
 * luminous intensity in millicandela. The white LED's intensity is an
 * estimate: the datasheets give one for their cold white bin and none for the
 * warm ones, and a warm phosphor gives less light than a cold one. Its colour
 * is the Planckian point at the kelvin the light is set up with. None of it is
 * exact for a given strip; the gains correct what matters (led_mix.h). */
static const float LED_XY[3][2] = {
    { 0.690f, 0.310f },
    { 0.170f, 0.700f },
    { 0.135f, 0.060f },
};
static const float LED_MCD[ZBC_LED_COUNT] = { 290.0f, 815.0f, 210.0f, 1200.0f };

static void xy_to_xyz(float x, float y, float lum, float out[3])
{
    out[0] = x / y * lum;
    out[1] = lum;
    out[2] = (1.0f - x - y) / y * lum;
}

static void mul3(const float m[3][3], const float v[3], float out[3])
{
    for (int r = 0; r < 3; r++) {
        out[r] = m[r][0] * v[0] + m[r][1] * v[1] + m[r][2] * v[2];
    }
}

/* By the adjugate. The three LEDs are three corners of a triangle, never on one
 * line, so the determinant is never 0. */
static void invert3(const float a[3][3], float inv[3][3])
{
    const float c00 = a[1][1] * a[2][2] - a[1][2] * a[2][1];
    const float c01 = a[1][2] * a[2][0] - a[1][0] * a[2][2];
    const float c02 = a[1][0] * a[2][1] - a[1][1] * a[2][0];
    const float det = a[0][0] * c00 + a[0][1] * c01 + a[0][2] * c02;
    inv[0][0] = c00 / det;
    inv[0][1] = (a[0][2] * a[2][1] - a[0][1] * a[2][2]) / det;
    inv[0][2] = (a[0][1] * a[1][2] - a[0][2] * a[1][1]) / det;
    inv[1][0] = c01 / det;
    inv[1][1] = (a[0][0] * a[2][2] - a[0][2] * a[2][0]) / det;
    inv[1][2] = (a[0][2] * a[1][0] - a[0][0] * a[1][2]) / det;
    inv[2][0] = c02 / det;
    inv[2][1] = (a[0][1] * a[2][0] - a[0][0] * a[2][1]) / det;
    inv[2][2] = (a[0][0] * a[1][1] - a[0][1] * a[1][0]) / det;
}

void zbc_led_model_init(zbc_led_model_t *m, int white_k, const uint8_t gain_pct[3])
{
    for (int k = 0; k < 3; k++) {
        int g = gain_pct ? gain_pct[k] : 0;
        if (g == 0) {
            g = 100;
        } else if (g < ZBC_LED_GAIN_MIN) {
            g = ZBC_LED_GAIN_MIN;
        }
        /* Driven harder for the same light is an LED the model takes for a
         * dimmer one. Scaling a primary's column scales only its own drive in
         * every solution, so a gain moves one colour and leaves the others. */
        xy_to_xyz(LED_XY[k][0], LED_XY[k][1], LED_MCD[k] * 100.0f / (float)g, m->xyz[k]);
    }
    zbc_kelvin_to_xy(white_k, &m->wx, &m->wy);
    xy_to_xyz(m->wx, m->wy, LED_MCD[ZBC_LED_W], m->xyz[ZBC_LED_W]);

    float a[3][3];
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            a[r][c] = m->xyz[c][r];
        }
    }
    invert3(a, m->inv);
    mul3(m->inv, m->xyz[ZBC_LED_W], m->w_rgb);

    /* Every white LED there is sits inside the three's triangle, which reaches
     * down to about 1750 K on the Planckian locus. One set up warmer than that
     * would have a negative drive in its own match, and a colour pulled towards
     * it might never come inside: those are pulled towards the three at equal
     * drives instead. */
    const bool inside = m->w_rgb[0] > 0.0f && m->w_rgb[1] > 0.0f && m->w_rgb[2] > 0.0f;
    const float y_rgb = m->xyz[0][1] + m->xyz[1][1] + m->xyz[2][1];
    for (int k = 0; k < 3; k++) {
        m->pull[k] = inside ? m->w_rgb[k] / m->xyz[ZBC_LED_W][1] : 1.0f / y_rgb;
    }
}

bool zbc_led_mix(const zbc_led_model_t *m, float x, float y, float out[4])
{
    out[0] = out[1] = out[2] = out[3] = 0.0f;
    if (!(y >= 1e-4f)) {
        return false;
    }
    const float t[3] = { x / y, 1.0f, (1.0f - x - y) / y };
    float       d[3];
    mul3(m->inv, t, d);

    /* Outside the triangle: as far towards the white as it takes for no drive
     * to be negative. Mixing with a light of Y = 1 at drives `pull` moves the
     * chromaticity along the straight line between the two. */
    float lam = 0.0f;
    for (int k = 0; k < 3; k++) {
        if (d[k] < 0.0f) {
            const float l = -d[k] / (m->pull[k] - d[k]);
            if (l > lam) {
                lam = l;
            }
        }
    }
    if (lam > 0.0f) {
        for (int k = 0; k < 3; k++) {
            d[k] = (1.0f - lam) * d[k] + lam * m->pull[k];
            if (d[k] < 0.0f) {
                d[k] = 0.0f;
            }
        }
    }

    /* As much of the white LED as fits: the most of its light that can be taken
     * out of the three without one of them going negative. */
    float w = -1.0f;
    for (int k = 0; k < 3; k++) {
        if (m->w_rgb[k] > 1e-6f) {
            const float r = d[k] / m->w_rgb[k];
            if (w < 0.0f || r < w) {
                w = r;
            }
        }
    }
    if (w < 0.0f) {
        w = 0.0f;
    }
    for (int k = 0; k < 3; k++) {
        d[k] -= w * m->w_rgb[k];
        if (d[k] < 0.0f) {
            d[k] = 0.0f;
        }
    }

    /* As bright as the colour allows: its strongest LED at full. */
    float top = w;
    for (int k = 0; k < 3; k++) {
        if (d[k] > top) {
            top = d[k];
        }
    }
    if (!(top > 0.0f)) {
        return false;
    }
    for (int k = 0; k < 3; k++) {
        out[k] = d[k] / top;
    }
    out[3] = w / top;
    return true;
}

void zbc_led_compare(const zbc_led_model_t *m, float w_half[4], float rgb_half[4])
{
    float top = 1.0f;
    for (int k = 0; k < 3; k++) {
        if (m->w_rgb[k] > top) {
            top = m->w_rgb[k];
        }
    }
    for (int k = 0; k < 3; k++) {
        w_half[k]   = 0.0f;
        rgb_half[k] = m->w_rgb[k] > 0.0f ? m->w_rgb[k] / top : 0.0f;
    }
    w_half[3]   = 1.0f / top;
    rgb_half[3] = 0.0f;
}

void zbc_led_xyz(const zbc_led_model_t *m, const float drive[4], float xyz[3])
{
    for (int c = 0; c < 3; c++) {
        xyz[c] = 0.0f;
        for (int k = 0; k < ZBC_LED_COUNT; k++) {
            xyz[c] += drive[k] * m->xyz[k][c];
        }
    }
}
