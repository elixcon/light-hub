#include "http_wired.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"

#include "btn_gesture.h"
#include "button_db.h"
#include "colorspace.h"
#include "curve_db.h"
#include "http_util.h"
#include "led_strip_out.h"
#include "light_math.h"
#include "local_lights.h"
#include "name_copy.h"
#include "ntc.h"
#include "settings.h"
#include "thermal.h"

static const char *TAG = "http";

/* zbc_light_boot_t, as the API spells it. */
static const char *const LIGHT_BOOT_NAMES[ZBC_LIGHT_BOOT_COUNT] = { "off", "on", "last" };
static const char *const LIGHT_KIND_NAMES[ZBC_LIGHT_KIND_COUNT] = { "onoff", "cwww", "dim", "cwnwww", "strip" };
/* zbc_strip_order_t: the order a strip's pixels take their three colours in. */
static const char *const STRIP_ORDER_NAMES[ZBC_STRIP_ORDER_COUNT] = { "grb", "rgb", "brg", "rbg", "gbr", "bgr" };
static const char *const LIGHT_MIX_NAMES[ZBC_MIX_COUNT]         = { "constant", "full", "custom" };
/* How a strip's colours lie along it: end to end, round a ring, or round a
 * ring and back the same way (light_math.h, ZBC_STRIP_F_LOOP and _MIRROR). */
static const char *const STRIP_LAYOUT_NAMES[] = { "line", "loop", "mirrored" };
/* A calibration's three gains (led_mix.h), as the API names them. */
static const char *const GAIN_NAMES[3] = { "red", "green", "blue" };
/* A light's mixing curves, by ZBC_CH_* as the API names them. */
static const char *const LIGHT_CH_NAMES[ZBC_PWM_MAX_LIGHT_CH]  = { "cold", "neutral", "warm" };

/* {"points": [[x, y], ...]}, or null for a channel with no curve - the shape a
 * brightness curve has, so the page edits both with one chart. */
static cJSON *mix_curve_to_json(const zbc_mix_curve_t *c)
{
    if (c->n == 0) {
        return cJSON_CreateNull();
    }
    cJSON *obj    = cJSON_CreateObject();
    cJSON *points = cJSON_AddArrayToObject(obj, "points");
    for (int i = 0; i < c->n; i++) {
        cJSON *pair = cJSON_CreateArray();
        cJSON_AddItemToArray(pair, cJSON_CreateNumber(c->x[i]));
        cJSON_AddItemToArray(pair, cJSON_CreateNumber(c->y[i]));
        cJSON_AddItemToArray(points, pair);
    }
    return obj;
}

void wired_light_to_json(cJSON *d, uint16_t light_id, const zbc_light_t *lp)
{
    const zbc_light_t light = *lp;
    cJSON_AddNumberToObject(d, "id", light_id);
    if (light.gpio < 0) {
        cJSON_AddNullToObject(d, "gpio");
    } else {
        cJSON_AddNumberToObject(d, "gpio", light.gpio);
    }
    cJSON_AddBoolToObject(d, "active_low", light.active_low);
    cJSON_AddStringToObject(d, "power_on",
                            LIGHT_BOOT_NAMES[light.boot < ZBC_LIGHT_BOOT_COUNT ? light.boot : 0]);
    cJSON_AddStringToObject(d, "kind",
                            LIGHT_KIND_NAMES[light.kind < ZBC_LIGHT_KIND_COUNT ? light.kind : 0]);
    if (light.gpio_warm < 0) {
        cJSON_AddNullToObject(d, "gpio_warm");
    } else {
        cJSON_AddNumberToObject(d, "gpio_warm", light.gpio_warm);
    }
    cJSON_AddNumberToObject(d, "pwm_hz", light.pwm_hz);
    const int phase = local_light_pwm_phase(light_id);
    if (phase < 0) {
        cJSON_AddNullToObject(d, "pwm_phase");
    } else {
        cJSON_AddNumberToObject(d, "pwm_phase", phase);
    }
    cJSON_AddNumberToObject(d, "cold_kelvin", light.cold_k);
    cJSON_AddNumberToObject(d, "warm_kelvin", light.warm_k);
    if (light.gpio_neutral < 0) {
        cJSON_AddNullToObject(d, "gpio_neutral");
    } else {
        cJSON_AddNumberToObject(d, "gpio_neutral", light.gpio_neutral);
    }
    cJSON_AddNumberToObject(d, "neutral_kelvin", light.neutral_k);
    cJSON_AddStringToObject(d, "mix", LIGHT_MIX_NAMES[light.mix < ZBC_MIX_COUNT ? light.mix : 0]);
    cJSON *curves = cJSON_AddObjectToObject(d, "mix_curves");
    for (int c = 0; curves && c < ZBC_PWM_MAX_LIGHT_CH; c++) {
        cJSON_AddItemToObject(curves, LIGHT_CH_NAMES[c], mix_curve_to_json(&light.curve[c]));
    }
    /* An LED strip's pixels; kept, like the rest, while the light is another kind. */
    cJSON_AddNumberToObject(d, "pixels", light.strip_pixels ? light.strip_pixels : ZBC_STRIP_PIXELS_DEFAULT);
    cJSON_AddStringToObject(d, "order",
                            STRIP_ORDER_NAMES[light.strip_order < ZBC_STRIP_ORDER_COUNT ? light.strip_order : 0]);
    cJSON_AddBoolToObject(d, "rgbw", (light.strip_flags & ZBC_STRIP_F_RGBW) != 0);
    cJSON_AddBoolToObject(d, "reversed", (light.strip_flags & ZBC_STRIP_F_REVERSED) != 0);
    cJSON_AddStringToObject(d, "layout", STRIP_LAYOUT_NAMES[(light.strip_flags & ZBC_STRIP_F_LOOP)     ? 1
                                                            : (light.strip_flags & ZBC_STRIP_F_MIRROR) ? 2
                                                                                                       : 0]);
    cJSON_AddNumberToObject(d, "first_led",
                            zbc_strip_first_led(light.strip_turn,
                                                light.strip_pixels ? light.strip_pixels : ZBC_STRIP_PIXELS_DEFAULT));
    cJSON_AddNumberToObject(d, "rainbow_pct", light.strip_rainbow ? light.strip_rainbow : 100);
    /* An RGBW strip's white LED: stored where a three-white light keeps its
     * neutral white. */
    cJSON_AddNumberToObject(d, "white_kelvin", light.neutral_k);
    cJSON *cal = cJSON_AddObjectToObject(d, "calibration");
    for (int c = 0; cal && c < 3; c++) {
        cJSON_AddNumberToObject(cal, GAIN_NAMES[c], light.strip_gain[c] ? light.strip_gain[c] : 100);
    }
    /* Held off by the overheat protection; switching on is refused. */
    cJSON_AddBoolToObject(d, "held", local_lights_held());
}

const char *gradient_from_json(const cJSON *json, zbc_gradient_t *out)
{
    const cJSON *colors = cJSON_GetObjectItem(json, "colors");
    const int    n      = cJSON_IsArray(colors) ? cJSON_GetArraySize(colors) : 0;
    memset(out, 0, sizeof(*out));
    if (n < 1 || n > ZBC_GRADIENT_MAX) {
        return "colors must be a list of 1 to 5 colours";
    }
    for (int i = 0; i < n; i++) {
        const cJSON *c   = cJSON_GetArrayItem(colors, i);
        const cJSON *hue = cJSON_GetObjectItem(c, "hue");
        const cJSON *sat = cJSON_GetObjectItem(c, "sat");
        const cJSON *k   = cJSON_GetObjectItem(c, "kelvin");
        float        x, y;
        if (cJSON_IsNumber(k) && k->valueint >= 1000 && k->valueint <= 10000) {
            zbc_kelvin_to_xy(k->valueint, &x, &y);
        } else if (cJSON_IsNumber(hue) && cJSON_IsNumber(sat) && hue->valueint >= 0 && hue->valueint <= 360 &&
                   sat->valueint >= 0 && sat->valueint <= 100) {
            zbc_hs_to_xy(hue->valueint % 360, sat->valueint, &x, &y);
        } else {
            return "a colour is {\"hue\": 0-360, \"sat\": 0-100} or {\"kelvin\": 1000-10000}";
        }
        out->x[i] = (uint16_t)(x * 65535.0f);
        out->y[i] = (uint16_t)(y * 65535.0f);
    }
    out->n = (uint8_t)n;
    return NULL;
}

void gradient_to_json(cJSON *ep, const zbc_gradient_t *g, const char *state)
{
    cJSON *go     = cJSON_AddObjectToObject(ep, "gradient");
    cJSON *colors = cJSON_AddArrayToObject(go, "colors");
    for (int i = 0; i < g->n; i++) {
        float h, sat;
        zbc_xy_to_hs((float)g->x[i] / 65536.0f, (float)g->y[i] / 65536.0f, &h, &sat);
        cJSON *c = cJSON_CreateObject();
        cJSON_AddNumberToObject(c, "hue", (int)lroundf(h) % 360);
        cJSON_AddNumberToObject(c, "sat", (int)lroundf(sat));
        cJSON_AddItemToArray(colors, c);
    }
    cJSON_AddStringToObject(go, "state", state);
}

const char *effect_from_json(const cJSON *json, int *effect, uint8_t *speed)
{
    const cJSON *name = cJSON_GetObjectItem(json, "effect");
    const int    e    = cJSON_IsString(name) ? zbc_effect_from_name(name->valuestring) : -1;
    if (e < 0) {
        return "effect must be none, rainbow, aurora, candle, fireplace, sparkle, opal, glisten, underwater, "
               "cosmos, sunbeam or enchant";
    }
    const cJSON *sp = cJSON_GetObjectItem(json, "speed");
    if (sp && (!cJSON_IsNumber(sp) || sp->valueint < 0 || sp->valueint > 255)) {
        return "speed must be 0-255, from the slowest to the fastest";
    }
    *effect = e;
    *speed  = sp ? (uint8_t)sp->valueint : ZBC_EFFECT_SPEED_DEFAULT;
    return NULL;
}

void effects_to_json(cJSON *ep, uint32_t offered, int effect, uint8_t speed, const char *state)
{
    cJSON *list = cJSON_AddArrayToObject(ep, "effects");
    for (int e = ZBC_EFFECT_NONE + 1; list && e < ZBC_EFFECT_COUNT; e++) {
        if (offered & ZBC_EFFECT_BIT(e)) {
            cJSON_AddItemToArray(list, cJSON_CreateString(zbc_effect_name(e)));
        }
    }
    /* None running is null, and so is an end the lamp has confirmed: an
     * effect of "none" is only shown while it is being ended. */
    const char *name = zbc_effect_name(effect);
    if (!name || (effect == ZBC_EFFECT_NONE && (!state || strcmp(state, "shown") == 0))) {
        cJSON_AddNullToObject(ep, "effect");
        return;
    }
    cJSON *o = cJSON_AddObjectToObject(ep, "effect");
    cJSON_AddStringToObject(o, "name", name);
    cJSON_AddNumberToObject(o, "speed", speed);
    if (state) {
        cJSON_AddStringToObject(o, "state", state);
    }
}

bool curve_from_json(const cJSON *obj, zbc_curve_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!obj || cJSON_IsNull(obj)) {
        return true;
    }
    const cJSON *points = cJSON_GetObjectItem(obj, "points");
    if (!cJSON_IsArray(points)) {
        return false;
    }
    int n = cJSON_GetArraySize(points);
    if (n < 2 || n > ZBC_CURVE_MAX_POINTS) {
        return false;
    }
    for (int i = 0; i < n; i++) {
        const cJSON *pair = cJSON_GetArrayItem(points, i);
        if (!cJSON_IsArray(pair) || cJSON_GetArraySize(pair) != 2) {
            return false;
        }
        const cJSON *x = cJSON_GetArrayItem(pair, 0);
        const cJSON *y = cJSON_GetArrayItem(pair, 1);
        if (!cJSON_IsNumber(x) || !cJSON_IsNumber(y) ||
            x->valueint < 0 || x->valueint > 255 || y->valueint < 0 || y->valueint > 65535) {
            return false;
        }
        out->x[i] = (uint8_t)x->valueint;
        out->y[i] = (uint16_t)y->valueint;
    }
    out->n = (uint8_t)n;
    return true;
}

const char *button_pin_problem(int pin)
{
    const char *why = buttons_pin_problem(pin);
    if (why) {
        return why;
    }
    zbc_thermal_cfg_t th;
    settings_thermal(&th);
    if (pin >= 0 && pin == th.gpio) {
        return "that pin reads the overheat sensor";
    }
    return NULL;
}

static const char *const ANTENNA_NAMES[] = { "none", "xiao", "xiao_external" };
_Static_assert(sizeof(ANTENNA_NAMES) / sizeof(ANTENNA_NAMES[0]) == ZBC_ANTENNA_COUNT, "a name per antenna");

const char *antenna_name(void)
{
    return ANTENNA_NAMES[settings_antenna()];
}

const char *antenna_from_json(const cJSON *v, int thermal_gpio, uint8_t *out, const char **status)
{
    *status     = "400 Bad Request";
    const int a = name_index(ANTENNA_NAMES, ZBC_ANTENNA_COUNT, v);
    if (a < 0) {
        return "antenna must be none, xiao or xiao_external";
    }
    *out = (uint8_t)a;
    if (a == ZBC_ANTENNA_NONE) {
        return NULL;
    }
    *status = "409 Conflict";
    const int pins[] = { ZBC_ANTENNA_POWER_GPIO, ZBC_ANTENNA_SELECT_GPIO };
    for (int i = 0; i < 2; i++) {
        if (light_db_pin_taken(pins[i], 0)) {
            return "a wired light uses GPIO 3 or 14, which this board's antenna switch needs";
        }
        if (button_db_pin_taken(pins[i], 0)) {
            return "a button uses GPIO 3 or 14, which this board's antenna switch needs";
        }
        if (pins[i] == thermal_gpio) {
            return "the overheat sensor is on GPIO 3, which this board's antenna switch needs";
        }
    }
    return NULL;
}

const char LIGHTS_NOT_APPLIED[] = "stored, but there is too little memory free to change the pins now: "
                                  "it takes effect at the next restart";

static const char *const PULL_NAMES[]  = { "none", "up", "down" };
static const char *const INPUT_NAMES[] = { "button", "switch" };

void button_wiring_to_json(cJSON *o, const zbc_button_t *b)
{
    if (b->gpio < 0) {
        cJSON_AddNullToObject(o, "gpio");
    } else {
        cJSON_AddNumberToObject(o, "gpio", b->gpio);
    }
    cJSON_AddBoolToObject(o, "inverted", b->inverted);
    cJSON_AddStringToObject(o, "pull", PULL_NAMES[b->pull <= ZBC_PULL_DOWN ? b->pull : 0]);
    cJSON_AddStringToObject(o, "input", INPUT_NAMES[b->input < ZBC_INPUT_COUNT ? b->input : 0]);
}

const char *button_wiring_from_json(const cJSON *json, zbc_button_t *b)
{
    const cJSON *gpio = cJSON_GetObjectItem(json, "gpio");
    if (cJSON_IsNull(gpio)) {
        b->gpio = -1;
    } else if (cJSON_IsNumber(gpio)) {
        const int   pin = gpio->valueint;
        const char *why = button_pin_problem(pin);
        if (why) {
            return why;
        }
        b->gpio = (int8_t)pin;
    } else if (gpio) {
        return "gpio must be a pin number or null";
    }
    const cJSON *inverted = cJSON_GetObjectItem(json, "inverted");
    if (cJSON_IsBool(inverted)) {
        b->inverted = cJSON_IsTrue(inverted);
    } else if (inverted) {
        return "inverted must be true or false";
    }
    const cJSON *pull = cJSON_GetObjectItem(json, "pull");
    if (pull) {
        const int p = name_index(PULL_NAMES, 3, pull);
        if (p < 0) {
            return "pull must be none, up or down";
        }
        b->pull = (uint8_t)p;
    }
    const cJSON *input = cJSON_GetObjectItem(json, "input");
    if (input) {
        const int k = name_index(INPUT_NAMES, ZBC_INPUT_COUNT, input);
        if (k < 0) {
            return "input must be button or switch";
        }
        b->input = (uint8_t)k;
    }
    return NULL;
}

/* --------------------------------------------------------------- wired lights */

/* A wired light is created and wired here, and otherwise used through the
 * ordinary device routes under its made-up address - switching, curves, group
 * membership, rename and delete. See light_db.h. */

/* POST /api/lights  {"name": "Porch"} -> {"id", "ieee", "ep"} */
static esp_err_t lights_post(httpd_req_t *req)
{
    cJSON *json = read_json_body(req);
    if (!json) {
        return ESP_FAIL;
    }
    const char *name = name_from_json(json);
    if (!name) {
        cJSON_Delete(json);
        return send_error(req, "400 Bad Request", "name is required");
    }
    uint16_t  id  = 0;
    esp_err_t err = light_db_create(name, &id);
    cJSON_Delete(json);

    if (err == ESP_ERR_NO_MEM) {
        return send_error(req, "507 Insufficient Storage", "no room for another wired light");
    }
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "could not create the light");
    }

    uint8_t ieee[ZBC_IEEE_LEN];
    char    ieee_str[19];
    zbc_light_ieee(id, ieee);
    zbc_ieee_to_str(ieee, ieee_str);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "id", id);
    cJSON_AddStringToObject(root, "ieee", ieee_str);
    cJSON_AddNumberToObject(root, "ep", ZBC_LIGHT_EP);
    return send_json(req, root, "201 Created");
}

/* Why the chip could not run every PWM light once `cand` is stored for light
 * `id`, or NULL. The same plan local_lights_reload runs, so nothing is accepted
 * here that would then sit dark. */
static const char *pwm_plan_problem(const zbc_light_t *cand, uint16_t id)
{
    zbc_light_t    all[CONFIG_ZBC_MAX_LIGHTS];
    const size_t   n                            = light_db_snapshot(all, CONFIG_ZBC_MAX_LIGHTS);
    uint16_t       hz[CONFIG_ZBC_MAX_LIGHTS]    = { 0 };
    uint8_t        chans[CONFIG_ZBC_MAX_LIGHTS] = { 0 };
    zbc_pwm_slot_t slot[CONFIG_ZBC_MAX_LIGHTS];
    uint16_t       timer_hz[ZBC_PWM_TIMERS];
    for (size_t i = 0; i < n; i++) {
        const zbc_light_t *l  = all[i].id == id ? cand : &all[i];
        const uint8_t      ch = zbc_light_pwm_channels(l->kind);
        /* Only a light with every pin chosen takes its channels, as in reload. */
        if (ch && l->gpio >= 0 && (ch < 2 || l->gpio_warm >= 0) && (ch < 3 || l->gpio_neutral >= 0)) {
            hz[i]    = l->pwm_hz;
            chans[i] = ch;
        }
    }
    return zbc_pwm_plan(hz, chans, n, slot, timer_hz);
}

/* A kelvin field, if present. Returns a reason on refusal. */
static const char *kelvin_from_json(const cJSON *json, const char *field, uint16_t *out)
{
    const cJSON *k = cJSON_GetObjectItem(json, field);
    if (!k) {
        return NULL;
    }
    if (!cJSON_IsNumber(k) || k->valueint < ZBC_LIGHT_KELVIN_MIN || k->valueint > ZBC_LIGHT_KELVIN_MAX) {
        return "a colour temperature must be 1000-10000 K";
    }
    *out = (uint16_t)k->valueint;
    return NULL;
}

/* {"red", "green", "blue"}, any of them, in per cent: how much more or less of
 * that colour's LED a strip's model drives (led_mix.h). 100 is stored as 0,
 * which is what a light from before calibration has. */
static const char *gains_from_json(const cJSON *json, uint8_t gain[3])
{
    for (int c = 0; c < 3; c++) {
        const cJSON *v = cJSON_GetObjectItem(json, GAIN_NAMES[c]);
        if (!v) {
            continue;
        }
        if (!cJSON_IsNumber(v) || v->valueint < ZBC_LED_GAIN_MIN || v->valueint > ZBC_LED_GAIN_MAX) {
            return "red, green and blue must be 25-255 %";
        }
        gain[c] = v->valueint == 100 ? 0 : (uint8_t)v->valueint;
    }
    return NULL;
}

/* Fills `out` from the request body, leaving whatever the body does not mention
 * as it was. Returns a reason on refusal, NULL on success. */
static const char *light_from_json(const cJSON *json, zbc_light_t *out, uint16_t id)
{
    const uint8_t was_kind = out->kind;
    const cJSON *name = cJSON_GetObjectItem(json, "name");
    if (cJSON_IsString(name)) {
        if (name->valuestring[0] == '\0') {
            return "a light needs a name";
        }
        zbc_name_copy(out->name, name->valuestring, sizeof(out->name));
    }

    const cJSON *gpio = cJSON_GetObjectItem(json, "gpio");
    if (cJSON_IsNull(gpio)) {
        out->gpio = -1;
    } else if (cJSON_IsNumber(gpio)) {
        const char *why = local_light_pin_problem(gpio->valueint);
        if (why) {
            return why;
        }
        out->gpio = (int8_t)gpio->valueint;
    } else if (gpio) {
        return "gpio must be a pin number or null";
    }

    const cJSON *low = cJSON_GetObjectItem(json, "active_low");
    if (cJSON_IsBool(low)) {
        out->active_low = cJSON_IsTrue(low);
    } else if (low) {
        return "active_low must be true or false";
    }

    const cJSON *boot = cJSON_GetObjectItem(json, "power_on");
    if (boot) {
        const int i = name_index(LIGHT_BOOT_NAMES, ZBC_LIGHT_BOOT_COUNT, boot);
        if (i < 0) {
            return "power_on must be off, on or last";
        }
        out->boot = (uint8_t)i;
    }

    const cJSON *kind = cJSON_GetObjectItem(json, "kind");
    if (kind) {
        const int i = name_index(LIGHT_KIND_NAMES, ZBC_LIGHT_KIND_COUNT, kind);
        if (i < 0) {
            return "kind must be onoff, dim, cwww, cwnwww or strip";
        }
        out->kind = (uint8_t)i;
    }

    const cJSON *pixels = cJSON_GetObjectItem(json, "pixels");
    if (pixels) {
        if (!cJSON_IsNumber(pixels) || pixels->valueint < 1 || pixels->valueint > ZBC_STRIP_PIXELS_MAX) {
            return "pixels must be 1-300";
        }
        out->strip_pixels = (uint16_t)pixels->valueint;
    }
    const cJSON *order = cJSON_GetObjectItem(json, "order");
    if (order) {
        const int i = name_index(STRIP_ORDER_NAMES, ZBC_STRIP_ORDER_COUNT, order);
        if (i < 0) {
            return "order must be grb, rgb, brg, rbg, gbr or bgr";
        }
        out->strip_order = (uint8_t)i;
    }
    const cJSON *rgbw = cJSON_GetObjectItem(json, "rgbw");
    if (rgbw && !cJSON_IsBool(rgbw)) {
        return "rgbw must be true or false";
    }
    const cJSON *reversed = cJSON_GetObjectItem(json, "reversed");
    if (reversed && !cJSON_IsBool(reversed)) {
        return "reversed must be true or false";
    }
    if (rgbw) {
        out->strip_flags = (uint8_t)(cJSON_IsTrue(rgbw) ? out->strip_flags | ZBC_STRIP_F_RGBW
                                                        : out->strip_flags & ~ZBC_STRIP_F_RGBW);
    }
    if (reversed) {
        out->strip_flags = (uint8_t)(cJSON_IsTrue(reversed) ? out->strip_flags | ZBC_STRIP_F_REVERSED
                                                            : out->strip_flags & ~ZBC_STRIP_F_REVERSED);
    }
    const cJSON *layout = cJSON_GetObjectItem(json, "layout");
    if (layout) {
        const int i = name_index(STRIP_LAYOUT_NAMES, 3, layout);
        if (i < 0) {
            return "layout must be line, loop or mirrored";
        }
        out->strip_flags = (uint8_t)((out->strip_flags & ~(ZBC_STRIP_F_LOOP | ZBC_STRIP_F_MIRROR)) |
                                     (i == 1 ? ZBC_STRIP_F_LOOP : i == 2 ? ZBC_STRIP_F_MIRROR : 0));
    }
    /* Stored as a share of the ring, so it stays where it was on the ring when
     * the count of LEDs changes; exact for a ring of fewer than 256. */
    const cJSON *first = cJSON_GetObjectItem(json, "first_led");
    if (first) {
        const uint16_t n = out->strip_pixels ? out->strip_pixels : ZBC_STRIP_PIXELS_DEFAULT;
        if (!cJSON_IsNumber(first) || first->valueint < 0 || first->valueint >= n) {
            return "first_led must be one of the strip's LEDs, from 0";
        }
        out->strip_turn = zbc_strip_turn_of((uint16_t)first->valueint, n);
    }
    /* 100 is stored as 0, which is what a light from before this has. */
    const cJSON *rainbow = cJSON_GetObjectItem(json, "rainbow_pct");
    if (rainbow) {
        if (!cJSON_IsNumber(rainbow) || rainbow->valueint < 1 || rainbow->valueint > 100) {
            return "rainbow_pct must be 1-100";
        }
        out->strip_rainbow = rainbow->valueint == 100 ? 0 : (uint8_t)rainbow->valueint;
    }
    const cJSON *cal = cJSON_GetObjectItem(json, "calibration");
    if (cal) {
        if (!cJSON_IsObject(cal)) {
            return "calibration must be {\"red\", \"green\", \"blue\"} in per cent";
        }
        const char *why = gains_from_json(cal, out->strip_gain);
        if (why) {
            return why;
        }
    }
    if (out->kind == ZBC_LIGHT_STRIP) {
#if !CONFIG_ZBC_LED_STRIP
        return "this firmware was built without LED strips";
#endif
        /* Each takes one of the chip's RMT transmit channels. */
        zbc_light_t  all[CONFIG_ZBC_MAX_LIGHTS];
        const size_t count = light_db_snapshot(all, CONFIG_ZBC_MAX_LIGHTS);
        int          others = 0;
        for (size_t i = 0; i < count; i++) {
            others += all[i].id != id && all[i].kind == ZBC_LIGHT_STRIP;
        }
        if (others >= LED_STRIP_OUT_MAX) {
            return "this chip drives two LED strips, and two lights are strips already";
        }
    }

    const cJSON *warm = cJSON_GetObjectItem(json, "gpio_warm");
    if (cJSON_IsNull(warm)) {
        out->gpio_warm = -1;
    } else if (cJSON_IsNumber(warm)) {
        const char *why = local_light_pin_problem(warm->valueint);
        if (why) {
            return why;
        }
        out->gpio_warm = (int8_t)warm->valueint;
    } else if (warm) {
        return "gpio_warm must be a pin number or null";
    }

    const cJSON *neutral = cJSON_GetObjectItem(json, "gpio_neutral");
    if (cJSON_IsNull(neutral)) {
        out->gpio_neutral = -1;
    } else if (cJSON_IsNumber(neutral)) {
        const char *why = local_light_pin_problem(neutral->valueint);
        if (why) {
            return why;
        }
        out->gpio_neutral = (int8_t)neutral->valueint;
    } else if (neutral) {
        return "gpio_neutral must be a pin number or null";
    }

    const cJSON *hz = cJSON_GetObjectItem(json, "pwm_hz");
    if (hz) {
        if (!cJSON_IsNumber(hz) || hz->valueint < (int)ZBC_PWM_HZ_MIN || hz->valueint > (int)ZBC_PWM_HZ_MAX) {
            return "pwm_hz must be 100-19531";
        }
        out->pwm_hz = (uint16_t)hz->valueint;
    }

    const char *kwhy = kelvin_from_json(json, "cold_kelvin", &out->cold_k);
    if (!kwhy) {
        kwhy = kelvin_from_json(json, "warm_kelvin", &out->warm_k);
    }
    if (!kwhy) {
        kwhy = kelvin_from_json(json, "neutral_kelvin", &out->neutral_k);
    }
    if (!kwhy) {
        kwhy = kelvin_from_json(json, "white_kelvin", &out->neutral_k);
    }
    if (kwhy) {
        return kwhy;
    }
    if (out->warm_k >= out->cold_k) {
        return out->kind == ZBC_LIGHT_STRIP ? "the warmest white has to be warmer - fewer kelvin - than the coolest"
                                            : "the warm white has to be warmer - fewer kelvin - than the cold white";
    }
    const bool three    = out->kind == ZBC_LIGHT_CNW;
    const bool new_kind = out->kind != was_kind;
    if (three && new_kind && !cJSON_GetObjectItem(json, "neutral_kelvin") &&
        (out->neutral_k <= out->warm_k || out->neutral_k >= out->cold_k)) {
        /* The field was a strip's white LED until now, or the two whites moved while
         * nothing showed it. The middle in mireds, as a new light has it. */
        out->neutral_k = (uint16_t)(2u * out->warm_k * (uint32_t)out->cold_k / ((uint32_t)out->warm_k + out->cold_k));
    }
    if (three && (out->neutral_k <= out->warm_k || out->neutral_k >= out->cold_k)) {
        return "the neutral white has to lie between the warm and the cold white";
    }

    const cJSON *mix = cJSON_GetObjectItem(json, "mix");
    if (mix) {
        const int i = name_index(LIGHT_MIX_NAMES, ZBC_MIX_COUNT, mix);
        if (i < 0) {
            return "mix must be constant, full or custom";
        }
        out->mix = (uint8_t)i;
    }

    /* {"cold": {"points": [[x, y], ...]} | null, "neutral": ..., "warm": ...};
     * a channel left out keeps its curve. */
    const cJSON *curves = cJSON_GetObjectItem(json, "mix_curves");
    if (curves && !cJSON_IsObject(curves)) {
        return "mix_curves must be an object of cold, neutral and warm";
    }
    for (int c = 0; curves && c < ZBC_PWM_MAX_LIGHT_CH; c++) {
        const cJSON *item = cJSON_GetObjectItem(curves, LIGHT_CH_NAMES[c]);
        if (!item) {
            continue;
        }
        zbc_curve_t     parsed;
        zbc_mix_curve_t mc = { 0 };
        bool            ok = curve_from_json(item, &parsed) && parsed.n <= ZBC_MIX_MAX_POINTS;
        for (int k = 0; ok && k < parsed.n; k++) {
            ok      = parsed.y[k] <= 100;
            mc.x[k] = parsed.x[k];
            mc.y[k] = (uint8_t)parsed.y[k];
        }
        mc.n = parsed.n;
        if (!ok || !zbc_mix_curve_valid(&mc)) {
            return "a mixing curve has 2-6 points, from 1 to 100 and ascending, each 0-100 %";
        }
        out->curve[c] = mc;
    }

    const bool tunable = zbc_light_tunable(out->kind);
    if (tunable && out->mix == ZBC_MIX_CUSTOM &&
        (!out->curve[0].n || !out->curve[2].n || (three && !out->curve[1].n))) {
        /* A white without a curve never lights. */
        if (mix || curves) {
            return "a custom mix needs a curve for every white of the light";
        }
        out->mix = ZBC_MIX_CONSTANT;    /* a type with one more white than the curves are for */
    }
    /* A pin kept from an earlier type was fine then; the board may have given it to
     * something else since. */
    const int8_t pins[] = { out->gpio, tunable ? out->gpio_warm : -1, three ? out->gpio_neutral : -1 };
    for (size_t i = 0; new_kind && i < sizeof(pins) / sizeof(pins[0]); i++) {
        const char *why = pins[i] >= 0 ? local_light_pin_problem(pins[i]) : NULL;
        if (why) {
            return why;
        }
    }
    if (tunable && out->gpio >= 0 && out->gpio == out->gpio_warm) {
        return "the cold and warm white need two different pins";
    }
    if (three && out->gpio_neutral >= 0 && (out->gpio_neutral == out->gpio || out->gpio_neutral == out->gpio_warm)) {
        return "the neutral white needs a pin of its own";
    }

    /* A pin is driven by one light or read by one button, never both: a button
     * on a light's pin would read its own light, and a light on a button's pin
     * would short the button. */
    if (light_db_pin_taken(out->gpio, id)) {
        return "another light already uses that pin";
    }
    if (button_db_pin_taken(out->gpio, 0)) {
        return "a button already uses that pin";
    }
    if (tunable && light_db_pin_taken(out->gpio_warm, id)) {
        return "another light already uses the warm white pin";
    }
    if (tunable && button_db_pin_taken(out->gpio_warm, 0)) {
        return "a button already uses the warm white pin";
    }
    if (three && light_db_pin_taken(out->gpio_neutral, id)) {
        return "another light already uses the neutral white pin";
    }
    if (three && button_db_pin_taken(out->gpio_neutral, 0)) {
        return "a button already uses the neutral white pin";
    }
    return pwm_plan_problem(out, id);
}

/* PATCH /api/lights/{id}  {"name", "gpio", "active_low", "power_on"}, any subset */
static esp_err_t light_patch(httpd_req_t *req, uint16_t id)
{
    zbc_light_t l;
    if (!light_db_get(id, &l)) {
        return send_error(req, "404 Not Found", "unknown light");
    }
    cJSON *json = read_json_body(req);
    if (!json) {
        return ESP_FAIL;
    }
    const char *why = light_from_json(json, &l, id);
    cJSON_Delete(json);
    if (why) {
        /* Conflicts with something else on the board, rather than a bad value. */
        const bool conflict = strstr(why, "already uses") || strstr(why, "no PWM");
        return send_error(req, conflict ? "409 Conflict" : "400 Bad Request", why);
    }

    esp_err_t err = light_db_set(id, &l);
    if (err == ESP_ERR_INVALID_ARG) {
        return send_error(req, "400 Bad Request", "that light configuration does not make sense");
    }
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "could not store the light");
    }
    /* Now rather than at the next reboot, for the reason buttons_reload is. */
    if (local_lights_reload() != ESP_OK) {
        return send_error(req, "503 Service Unavailable", LIGHTS_NOT_APPLIED);
    }
    return send_ok(req, "200 OK");
}

/* POST /api/lights/{id}/compare  {"red", "green", "blue"} | {"off": true}:
 * an RGBW strip shows its white LED beside the same white from red, green and
 * blue at these gains, for calibrating it by eye (local_light_compare). The
 * gains left out are the stored ones. Saving `calibration` ends it, as does any
 * command to the light. */
static esp_err_t light_compare(httpd_req_t *req, uint16_t id)
{
    zbc_light_t l;
    if (!light_db_get(id, &l)) {
        return send_error(req, "404 Not Found", "unknown light");
    }
    cJSON *json = read_json_body(req);
    if (!json) {
        return ESP_FAIL;
    }
    uint8_t     gain[3];
    const bool  off = cJSON_IsTrue(cJSON_GetObjectItem(json, "off"));
    memcpy(gain, l.strip_gain, sizeof(gain));
    const char *why = off ? NULL : gains_from_json(json, gain);
    cJSON_Delete(json);
    if (why) {
        return send_error(req, "400 Bad Request", why);
    }
    const esp_err_t err = local_light_compare(id, gain, !off);
    if (err == ESP_ERR_NOT_SUPPORTED) {
        return send_error(req, "409 Conflict", "only an RGBW LED strip is calibrated");
    }
    if (err == ESP_ERR_NOT_ALLOWED) {
        return send_error(req, "409 Conflict", "the overheat protection holds the wired lights off");
    }
    if (err == ESP_ERR_INVALID_STATE) {
        return send_error(req, "409 Conflict", "the strip has no data pin yet");
    }
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "could not start the comparison");
    }
    return send_ok(req, "202 Accepted");
}

esp_err_t light_dispatch(httpd_req_t *req)
{
    ESP_LOGI(TAG, "<- %s", req->uri);
    char id_str[8];
    if (!uri_segment(req->uri, 2, id_str, sizeof(id_str))) {
        if (req->method == HTTP_POST) {
            return lights_post(req);
        }
        return send_error(req, "404 Not Found", "no such light route");
    }
    int id = atoi(id_str);
    if (id <= 0 || id > 0xffff) {
        return send_error(req, "400 Bad Request", "malformed light id");
    }
    char tail[16];
    const bool has_tail = uri_segment(req->uri, 3, tail, sizeof(tail));
    if (req->method == HTTP_PATCH && !has_tail) {
        return light_patch(req, (uint16_t)id);
    }
    if (req->method == HTTP_POST && has_tail && strcmp(tail, "compare") == 0) {
        return light_compare(req, (uint16_t)id);
    }
    return send_error(req, "404 Not Found", "no such light route");
}

/* Overheat protection. On every poll, like the rest of the status, so the
 * temperature moves without a revision bump; a change of state bumps one. */
cJSON *thermal_json(void)
{
    thermal_status_t th;
    thermal_get(&th);
    cJSON *t = cJSON_CreateObject();
    static const char *const THERMAL_STATES[] = { "ok", "hot", "fault" };
    cJSON_AddStringToObject(t, "state", !th.configured ? "off" : THERMAL_STATES[th.state < 3 ? th.state : 2]);
    if (th.configured && th.have) {
        cJSON_AddNumberToObject(t, "temp_c", th.deci_c / 10.0);
        cJSON_AddNumberToObject(t, "max_c", th.max_deci_c / 10.0);
    } else {
        cJSON_AddNullToObject(t, "temp_c");
        cJSON_AddNullToObject(t, "max_c");
    }
    cJSON_AddNumberToObject(t, "trip_c", th.trip_c);
    cJSON_AddNumberToObject(t, "release_c", th.trip_c - ZBC_THERMAL_RELEASE_DECI_C / 10.0);
    cJSON_AddNumberToObject(t, "trips", th.trips);
    cJSON_AddNumberToObject(t, "mv", th.mv);
    cJSON_AddBoolToObject(t, "held", local_lights_held());
    return t;
}

/* The wired lights' fade task: how often it came late while something moved.
 * Free-running since boot, like the radio counters - sample around a fade. */
cJSON *wired_json(void)
{
    local_lights_fade_stats_t f;
    local_lights_fade_stats(&f);
    cJSON *w = cJSON_CreateObject();
    cJSON_AddNumberToObject(w, "fade_ticks", f.ticks);
    cJSON_AddNumberToObject(w, "fade_late", f.late);
    cJSON_AddNumberToObject(w, "fade_max_gap_ms", f.max_gap_ms);
    return w;
}
