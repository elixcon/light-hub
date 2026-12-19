/* The light of an addressable RGBW LED, and a colour made of it with as much of
 * its white LED as the colour allows.
 *
 * An SK6812 RGBW pixel has a red, a green and a blue LED and a phosphor white
 * one. The white is the light worth having: a full spectrum, where three narrow
 * peaks make a white that looks right on the wall and wrong on a face or a
 * plant. So a colour near white is made of the white LED, with only as much
 * red, green and blue as it takes to move that white to the colour asked for,
 * and a saturated colour, which the white LED cannot help with, of the three.
 *
 * That takes knowing what each LED gives: its chromaticity and how bright it
 * is. Taking the white LED for red, green and blue together, `min(r, g, b)` of
 * an sRGB mix, is right only for a white LED of exactly that colour, which a
 * 2700 K one is not: it gave a strip that went pink or green as a colour
 * temperature moved, and never used the white LED at all for the warmest
 * whites, which sRGB's triangle does not reach. Here the white LED is a light
 * of its own colour, and each colour is solved for.
 *
 * The figures are datasheet typicals and an estimate for the white (see
 * led_mix.c). Real LEDs differ from batch to batch, which the three
 * calibration gains correct by eye (docs/wired-lights.md): a strip shows the
 * white LED on one half and the model's own match of it from the other three
 * on the other, and the gains are set until the two halves look alike.
 *
 * A leaf module, as colorspace.c is: it needs colorspace.c and nothing else, so
 * it compiles with `cc` and is checked on the host (test_ledmix). Floating point, so the
 * node, which has no FPU, runs it only when a colour changes: a strip's colours
 * are worked out here at a few dozen points and every frame is integer
 * arithmetic between them (local_lights.c).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A calibration gain, in percent of the model's own figure: 100 changes
 * nothing, 0 is taken as 100. */
#define ZBC_LED_GAIN_MIN 25
#define ZBC_LED_GAIN_MAX 255

/* The LEDs as the model has them: red, green, blue, white. */
enum { ZBC_LED_R, ZBC_LED_G, ZBC_LED_B, ZBC_LED_W, ZBC_LED_COUNT };

typedef struct {
    float xyz[ZBC_LED_COUNT][3];      /* CIE XYZ of each LED at full, gains applied */
    float inv[3][3];                  /* XYZ to the red, green and blue drives */
    float w_rgb[3];                   /* the white LED at full, as red, green and blue drives */
    float pull[3];                    /* what an out-of-gamut colour is taken towards, drives at Y = 1 */
    float wx, wy;                     /* the white LED's chromaticity */
} zbc_led_model_t;

/* The model for a white LED of `white_k` kelvin, the Planckian point there,
 * and red, green and blue at `gain_pct` (NULL: 100 each). A gain says how much
 * harder its LED is driven than the model's figures alone would drive it: red
 * at 120 is a fifth more red light in every mix that has red in it. */
void zbc_led_model_init(zbc_led_model_t *m, int white_k, const uint8_t gain_pct[3]);

/* The drives for CIE xy: red, green, blue and white, each 0-1 of that LED at
 * full, the largest of the four 1. As much white as the colour allows, so one
 * of red, green and blue is 0 whenever the white LED is lit. A colour outside
 * the three LEDs' triangle is brought in towards the white LED along a straight
 * line, which keeps its hue as seen from that white, and then has no white in
 * it. False, all four 0, for an xy nothing can be made of. */
bool zbc_led_mix(const zbc_led_model_t *m, float x, float y, float out[4]);

/* For calibration: the white LED alone, and the same light, by the model, from
 * red, green and blue. Both at one scale, the largest drive of either 1, so
 * the two halves of the strip are as bright as each other if the model is
 * right. */
void zbc_led_compare(const zbc_led_model_t *m, float w_half[4], float rgb_half[4]);

/* The light of four drives, by the model: CIE XYZ. */
void zbc_led_xyz(const zbc_led_model_t *m, const float drive[4], float xyz[3]);

#ifdef __cplusplus
}
#endif
