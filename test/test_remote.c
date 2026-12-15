/* Host test for the remote decoder in main/remote.c.
 *
 * It is a leaf - no ESP-IDF, no state - so it is compiled whole rather than
 * lifted out of a bigger file, and every row of every table can be driven here.
 * The tables come from two hardware revisions of one Aqara switch that do not
 * resemble each other at all, and from the standard commands a rocker sends; a
 * mistake in any of them reads on hardware as "that button does nothing", which
 * is indistinguishable from a flat battery.
 *
 *   make -C test
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#include "node_proto.h"
#include "remote.h"

static int s_checks;

static void ok(bool cond, const char *what)
{
    s_checks++;
    if (!cond) { printf("FAIL: %s\n", what); exit(1); }
}

/* Which remote the frames below come from; each test says. */
static zb_remote_model_t s_model = ZB_REMOTE_MODEL_OTHER;

static void decoded_is(zb_remote_ev_t got, uint8_t key, zb_remote_ev_t want, uint8_t want_key,
                       const char *what)
{
    s_checks++;
    /* Only a real press names a key; NONE and IGNORED leave it alone. */
    const bool carries_key = want != ZB_REMOTE_NONE && want != ZB_REMOTE_IGNORED;
    if (got != want || (carries_key && key != want_key)) {
        printf("FAIL: %s (got %s key %d, wanted %s key %d)\n", what, remote_event_name(got), key,
               remote_event_name(want), want_key);
        exit(1);
    }
}

static void attr_is(uint16_t cl, uint16_t at, uint32_t v, zb_remote_ev_t want, uint8_t want_key,
                    const char *what)
{
    uint8_t key = 0xEE;
    const zb_remote_ev_t got = remote_decode_attr(s_model, cl, at, v, &key);
    decoded_is(got, key, want, want_key, what);
}

static void cmd_is(uint16_t cl, uint8_t cmd, const uint8_t *p, uint16_t len, zb_remote_ev_t want,
                   uint8_t want_key, const char *what)
{
    uint8_t key = 0xEE;
    const zb_remote_ev_t got = remote_decode_cmd(s_model, cl, cmd, p, len, &key);
    decoded_is(got, key, want, want_key, what);
}

/* The 2018 revision, lumi.remote.b1acn01: Multistate Input PresentValue is the
 * whole of its protocol, and it decodes its own gestures. */
static void test_the_multistate_switch(void)
{
    s_model = ZB_REMOTE_MODEL_AQARA;
    /* It counts, so a 1 is final and must not wait for a second press. */
    attr_is(0x0012, 0x0055, 1,   ZB_REMOTE_SINGLE,  0, "present value 1 is a single press");
    attr_is(0x0012, 0x0055, 2,   ZB_REMOTE_DOUBLE,  0, "present value 2 is a double");
    attr_is(0x0012, 0x0055, 3,   ZB_REMOTE_TRIPLE,  0, "present value 3 is a triple");
    attr_is(0x0012, 0x0055, 0,   ZB_REMOTE_HOLD,    0, "present value 0 is a hold");
    attr_is(0x0012, 0x0055, 255, ZB_REMOTE_RELEASE, 0, "present value 255 is the release");
    attr_is(0x0012, 0x0055, 4,   ZB_REMOTE_NONE,    0, "present value 4 is not a gesture we have");
    attr_is(0x0012, 0x006f, 1,   ZB_REMOTE_NONE,    0, "status flags are not a press");
    /* The attribute says what it is whoever sends it. */
    s_model = ZB_REMOTE_MODEL_OTHER;
    attr_is(0x0012, 0x0055, 3,   ZB_REMOTE_TRIPLE,  0, "whatever the model string");
}

/* The 2016 revision, lumi.sensor_switch.aq2: On/Off as an *input* cluster, so
 * it looks like a lamp, plus a manufacturer attribute for the click count. */
static void test_the_on_off_switch(void)
{
    s_model = ZB_REMOTE_MODEL_AQARA;
    attr_is(0x0006, 0x8000, 2,   ZB_REMOTE_DOUBLE, 0, "click count 2 is a double");
    attr_is(0x0006, 0x8000, 3,   ZB_REMOTE_TRIPLE, 0, "click count 3 is a triple");
    attr_is(0x0006, 0x8000, 4,   ZB_REMOTE_SINGLE, 0, "a quadruple still switches the light");
    attr_is(0x0006, 0x8000, 128, ZB_REMOTE_SINGLE, 0, "and so does five or more");
    attr_is(0x0006, 0x8000, 1,   ZB_REMOTE_NONE,   0, "a count of 1 is not reported this way");

    /* One press is two reports - down and up - so only one edge may count, or
     * every click would fire twice. */
    attr_is(0x0006, 0x0000, 0, ZB_REMOTE_SINGLE, 0, "the attribute going false is the press");
    /* Ignored, not unrecognised: it is half of a press we have counted, and a
       caller that logs what it did not understand must not report it. */
    attr_is(0x0006, 0x0000, 1, ZB_REMOTE_IGNORED, 0, "and it coming back true is not a second one");
    /* From a device not known to count its own presses, the same report is a
       click that a second one may still make a double. */
    s_model = ZB_REMOTE_MODEL_OTHER;
    attr_is(0x0006, 0x0000, 0, ZB_REMOTE_CLICK, 0, "an unknown switch's press may pair up");
}

/* A standard remote reports nothing and sends the commands it would send to a
 * lamp. On and Off are one key, not two: a Hue Smart Button is a single physical
 * button that sends On to turn on and OffWithEffect to turn off, so splitting
 * them by command would put one button on two keys and a rule bound to either
 * would fire on every other press. */
static void test_on_off_commands(void)
{
    s_model = ZB_REMOTE_MODEL_OTHER;
    cmd_is(0x0006, 0x00, NULL, 0, ZB_REMOTE_CLICK, 0, "Off is the on/off press");
    cmd_is(0x0006, 0x01, NULL, 0, ZB_REMOTE_CLICK, 0, "and so is On");
    cmd_is(0x0006, 0x02, NULL, 0, ZB_REMOTE_CLICK, 0, "and Toggle");
    /* A ROM001 says "off" with OffWithEffect, so it must decode as a press. */
    cmd_is(0x0006, 0x40, NULL, 0, ZB_REMOTE_CLICK, 0, "and OffWithEffect, which a Hue button sends");
    cmd_is(0x0006, 0x41, NULL, 0, ZB_REMOTE_NONE,  0, "OnWithRecallGlobalScene is not a press");
}

/* Move and Step are not the same kind of thing, and treating them alike is the
 * mistake this test exists to pin. Move is continuous and only ends at its Stop;
 * Step is one discrete nudge, and a remote that dims by repeating it is running
 * its own sweep. */
static void test_level_commands(void)
{
    s_model = ZB_REMOTE_MODEL_OTHER;
    const uint8_t up[]   = { 0x00, 50 };
    const uint8_t down[] = { 0x01, 50 };

    cmd_is(0x0008, 0x01, up,   2, ZB_REMOTE_HOLD, 2, "Move up holds the up half");
    cmd_is(0x0008, 0x01, down, 2, ZB_REMOTE_HOLD, 1, "Move down holds the down half");
    cmd_is(0x0008, 0x05, up,   2, ZB_REMOTE_HOLD, 2, "MoveWithOnOff is the same hold");

    /* A ROM001 held for six seconds sends seven Steps ~800 ms apart, the last one
       back up - it reverses at the rail by itself. So a Step is a click, and a
       dim_* rule on the short press nudges once per Step; read as a hold, a
       short press would fire the long-press rule. */
    cmd_is(0x0008, 0x02, down, 2, ZB_REMOTE_CLICK, 1, "Step down is one nudge, not a hold");
    cmd_is(0x0008, 0x02, up,   2, ZB_REMOTE_CLICK, 2, "Step up likewise");
    cmd_is(0x0008, 0x06, up,   2, ZB_REMOTE_CLICK, 2, "and StepWithOnOff");

    /* Stop carries no direction, so it ends whichever key is holding. */
    cmd_is(0x0008, 0x03, NULL, 0, ZB_REMOTE_RELEASE, ZB_REMOTE_KEY_ANY, "Stop releases whatever is held");
    cmd_is(0x0008, 0x07, NULL, 0, ZB_REMOTE_RELEASE, ZB_REMOTE_KEY_ANY, "and so does StopWithOnOff");

    /* A truncated Move has no direction to read, and guessing one would send the
     * lights the wrong way. */
    cmd_is(0x0008, 0x01, NULL, 0, ZB_REMOTE_NONE, 0, "a Move with no payload is not acted on");
    cmd_is(0x0008, 0x02, NULL, 0, ZB_REMOTE_NONE, 0, "nor a Step with none");
    cmd_is(0x0008, 0x00, up,   2, ZB_REMOTE_NONE, 0, "MoveToLevel is not a button press");
}

/* The whole of one short press of a Hue Smart Button, in the order it arrives:
 * three frames 23 ms and 395 ms apart. Decoded as a hold, a release and nothing,
 * the press would run the dim rule for a fifth of a second and never the off
 * rule. */
static void test_a_hue_smart_button_short_press(void)
{
    s_model = ZB_REMOTE_MODEL_OTHER;
    const uint8_t step_down[] = { 0x01, 0x1e, 0x08, 0x00 };
    const uint8_t effect[]    = { 0x00, 0x00 };

    cmd_is(0x0008, 0x02, step_down, 4, ZB_REMOTE_CLICK, 1, "the Step is a nudge");
    cmd_is(0x0008, 0x03, NULL,      0, ZB_REMOTE_RELEASE, ZB_REMOTE_KEY_ANY,
           "the Stop 23 ms later releases nothing, because nothing is held");
    cmd_is(0x0006, 0x40, effect,    2, ZB_REMOTE_CLICK, 0, "and the OffWithEffect is the press itself");
}

/* IKEA SYMFONISK sound controller (E1744), from the zigbee2mqtt converter and
 * the ZHA quirk. Its double and triple press are Level Steps - the command a Hue
 * button sends while held - so they are told apart by model, and belong to the
 * press key, not to the turn keys. */
static void test_the_symfonisk_sound_controller(void)
{
    const uint8_t turn_right[] = { 0x00, 0xc3 };               /* Move up, rate 195 */
    const uint8_t turn_left[]  = { 0x01, 0xc3 };
    const uint8_t double_[]    = { 0x00, 0x01, 0x00, 0x00 };   /* Step up by 1 */
    const uint8_t triple[]     = { 0x01, 0x01, 0x00, 0x00 };

    s_model = ZB_REMOTE_MODEL_E1744;
    cmd_is(0x0006, 0x02, NULL,       0, ZB_REMOTE_SINGLE,  0, "E1744: a press is Toggle, and final");
    cmd_is(0x0008, 0x01, turn_right, 2, ZB_REMOTE_HOLD,    2, "E1744: turning right holds up");
    cmd_is(0x0008, 0x01, turn_left,  2, ZB_REMOTE_HOLD,    1, "E1744: turning left holds down");
    cmd_is(0x0008, 0x03, NULL,       0, ZB_REMOTE_RELEASE, ZB_REMOTE_KEY_ANY,
           "E1744: stopping is Stop");
    cmd_is(0x0008, 0x02, double_,    4, ZB_REMOTE_DOUBLE,  0, "E1744: a double press is Step up");
    cmd_is(0x0008, 0x02, triple,     4, ZB_REMOTE_TRIPLE,  0, "E1744: a triple press is Step down");
    cmd_is(0x0008, 0x06, double_,    4, ZB_REMOTE_DOUBLE,  0, "E1744: StepWithOnOff likewise");
    /* The same frames from any other remote decode by command. */
    s_model = ZB_REMOTE_MODEL_OTHER;
    cmd_is(0x0008, 0x02, double_,    4, ZB_REMOTE_CLICK,   2, "another remote's Step up is still a nudge");
    cmd_is(0x0006, 0x02, NULL,       0, ZB_REMOTE_CLICK,   0, "and its Toggle may still pair up");
}

/* IKEA rocker's side buttons ("tradfriArrowSingle", command 0x07 on Scenes). */
static void test_ikea_scenes_arrows(void)
{
    const uint8_t right[] = { 0x00, 0x01 };   /* 256, little-endian */
    const uint8_t left[]  = { 0x01, 0x01 };   /* 257 */

    s_model = ZB_REMOTE_MODEL_OTHER;
    cmd_is(0x0005, 0x07, right, 2, ZB_REMOTE_CLICK, 2, "a rocker's right arrow is key 2");
    cmd_is(0x0005, 0x07, left,  2, ZB_REMOTE_CLICK, 1, "and its left arrow key 1");
    cmd_is(0x0005, 0x07, right, 1, ZB_REMOTE_NONE,  0, "a truncated one is not guessed at");
}

/* Philips Hue dimmer switch gen 1 (RWL021). Its endpoint 1 sends what
 * Zigbee2MQTT's converter lists as ignored in favour of Philips' own cluster:
 * On from the On button, OffWithEffect from the Off button, Steps from up and
 * down (repeated while held, like a Hue Smart Button) and a Stop. Four buttons,
 * so On and Off are two keys here and nowhere else. */
static void test_the_hue_dimmer(void)
{
    const uint8_t step_up[]   = { 0x00, 0x1e, 0x09, 0x00 };
    const uint8_t step_down[] = { 0x01, 0x1e, 0x09, 0x00 };
    const uint8_t effect[]    = { 0x00, 0x00 };

    s_model = ZB_REMOTE_MODEL_HUE_DIMMER;
    cmd_is(0x0006, 0x01, NULL,      0, ZB_REMOTE_CLICK, 0, "RWL021: the On button is key 0");
    cmd_is(0x0006, 0x40, effect,    2, ZB_REMOTE_CLICK, 3, "RWL021: the Off button is key 3");
    cmd_is(0x0006, 0x00, NULL,      0, ZB_REMOTE_CLICK, 3, "RWL021: and a plain Off would be too");
    cmd_is(0x0008, 0x02, step_up,   4, ZB_REMOTE_CLICK, 2, "RWL021: up is a Step up");
    cmd_is(0x0008, 0x02, step_down, 4, ZB_REMOTE_CLICK, 1, "RWL021: down is a Step down");
    cmd_is(0x0008, 0x03, NULL,      0, ZB_REMOTE_RELEASE, ZB_REMOTE_KEY_ANY, "RWL021: then a Stop");
    /* It counts nothing itself, so its presses may still pair into doubles. */

    /* Its Philips cluster: button, three unknown bytes, type (Zigbee2MQTT's
       hueNotification). The press edge waits; the short release is the click. */
    const uint8_t on_press[]      = { 1, 0x00, 0x00, 0x30, 0, 0x00, 0x00, 0x00 };
    const uint8_t on_short[]      = { 1, 0x00, 0x00, 0x30, 2, 0x00, 0x01, 0x00 };
    const uint8_t on_hold[]       = { 1, 0x00, 0x00, 0x30, 1, 0x00, 0x08, 0x00 };
    const uint8_t on_long[]       = { 1, 0x00, 0x00, 0x30, 3, 0x00, 0x10, 0x00 };
    const uint8_t up_short[]      = { 2, 0x00, 0x00, 0x30, 2, 0x00, 0x01, 0x00 };
    const uint8_t down_hold[]     = { 3, 0x00, 0x00, 0x30, 1, 0x00, 0x08, 0x00 };
    const uint8_t off_short[]     = { 4, 0x00, 0x00, 0x30, 2, 0x00, 0x01, 0x00 };
    const uint8_t bad_button[]    = { 5, 0x00, 0x00, 0x30, 2, 0x00, 0x01, 0x00 };
    cmd_is(0xFC00, 0x00, on_press,  8, ZB_REMOTE_IGNORED, 0, "RWL021 0xFC00: the press edge is not yet a click");
    cmd_is(0xFC00, 0x00, on_short,  8, ZB_REMOTE_CLICK,   0, "RWL021 0xFC00: On, short release, is a click of key 0");
    cmd_is(0xFC00, 0x00, on_hold,   8, ZB_REMOTE_HOLD,    0, "RWL021 0xFC00: On held is a hold - its only way to say so");
    cmd_is(0xFC00, 0x00, on_long,   8, ZB_REMOTE_RELEASE, 0, "RWL021 0xFC00: and the long release ends it");
    cmd_is(0xFC00, 0x00, up_short,  8, ZB_REMOTE_CLICK,   2, "RWL021 0xFC00: Up is key 2, a click not a Step");
    cmd_is(0xFC00, 0x00, down_hold, 8, ZB_REMOTE_HOLD,    1, "RWL021 0xFC00: Down held is key 1 held");
    cmd_is(0xFC00, 0x00, off_short, 8, ZB_REMOTE_CLICK,   3, "RWL021 0xFC00: Off is key 3");
    cmd_is(0xFC00, 0x00, bad_button,8, ZB_REMOTE_NONE,    0, "a fifth button is not guessed at");
    cmd_is(0xFC00, 0x00, on_short,  4, ZB_REMOTE_NONE,    0, "nor a frame too short to carry the type");

    /* A Hue Smart Button is one button sending both: still one key. */
    s_model = ZB_REMOTE_MODEL_OTHER;
    cmd_is(0x0006, 0x40, effect,    2, ZB_REMOTE_CLICK, 0, "a one-button remote's Off stays key 0");
    /* Philips' cluster from anything not known to be a dimmer is left alone. */
    cmd_is(0xFC00, 0x00, on_short,  8, ZB_REMOTE_NONE,  0, "0xFC00 from another model is not decoded");
}

/* A ZG-101ZL. Each gesture is a tuyaAction saying what it was, then about 200 ms
 * later the command a bound lamp would get: Toggle, On or Off. Its hold has no
 * release, so it is a tick that silence ends. The trailing command is an echo
 * when it follows the action; alone, it is a whole gesture already counted. */
/* A Light Node's wired buttons, on its own cluster: decoded by the cluster whatever the
 * model says, since that is what makes it a node. */
static void test_a_light_nodes_buttons(void)
{
    s_model = ZB_REMOTE_MODEL_OTHER;
    const uint8_t click[]   = { 2, NODE_BTN_CLICK }, hold[] = { 2, NODE_BTN_HOLD };
    const uint8_t release[] = { 2, NODE_BTN_RELEASE }, flip[] = { 7, NODE_BTN_SINGLE };
    const uint8_t local[]   = { 2, NODE_BTN_LOCAL }, unknown[] = { 2, 99 }, high[] = { 8, NODE_BTN_CLICK };
    const uint8_t second[]  = { 2, NODE_BTN_SECOND };
    cmd_is(NODE_PROTO_CLUSTER, NODE_CMD_BUTTON, second,  2, ZB_REMOTE_AGAIN,   2, "a press close behind a click");
    cmd_is(NODE_PROTO_CLUSTER, NODE_CMD_BUTTON, click,   2, ZB_REMOTE_CLICK,   2, "a click, which a second may make a double");
    cmd_is(NODE_PROTO_CLUSTER, NODE_CMD_BUTTON, hold,    2, ZB_REMOTE_HOLD,    2, "a hold");
    cmd_is(NODE_PROTO_CLUSTER, NODE_CMD_BUTTON, release, 2, ZB_REMOTE_RELEASE, 2, "its release");
    cmd_is(NODE_PROTO_CLUSTER, NODE_CMD_BUTTON, flip,    2, ZB_REMOTE_SINGLE,  7, "a switch's flip, final at once");
    /* Already toggled at the node: acted on here too, it would toggle twice. */
    cmd_is(NODE_PROTO_CLUSTER, NODE_CMD_BUTTON, local,   2, ZB_REMOTE_IGNORED, 2, "a press the node acted on itself");
    cmd_is(NODE_PROTO_CLUSTER, NODE_CMD_BUTTON, unknown, 2, ZB_REMOTE_NONE,    2, "an event nobody sends");
    cmd_is(NODE_PROTO_CLUSTER, NODE_CMD_BUTTON, high,    2, ZB_REMOTE_NONE, 0xEE, "a key past the last");
    cmd_is(NODE_PROTO_CLUSTER, NODE_CMD_BUTTON, click,   1, ZB_REMOTE_NONE, 0xEE, "too short");
    cmd_is(NODE_PROTO_CLUSTER, NODE_CMD_BUTTON, NULL,    0, ZB_REMOTE_NONE, 0xEE, "empty");
    cmd_is(NODE_PROTO_CLUSTER, NODE_CMD_WIFI_STATE, click, 2, ZB_REMOTE_NONE, 0xEE, "its Wi-Fi state is not a press");
}

static void test_the_tuya_button(void)
{
    s_model = ZB_REMOTE_MODEL_TUYA_BUTTON;
    const uint8_t single[] = { 0 }, dbl[] = { 1 }, hold[] = { 2 }, other[] = { 3 };
    cmd_is(0x0006, 0xfd, single, 1, ZB_REMOTE_SINGLE,    0, "tuyaAction 0 is a single press");
    cmd_is(0x0006, 0xfd, dbl,    1, ZB_REMOTE_DOUBLE,    0, "1 is a double");
    cmd_is(0x0006, 0xfd, hold,   1, ZB_REMOTE_HOLD_TICK, 0, "2 is a hold with no release");
    cmd_is(0x0006, 0xfd, other,  1, ZB_REMOTE_NONE,      0, "3 is nothing it sends");
    cmd_is(0x0006, 0xfd, NULL,   0, ZB_REMOTE_NONE,      0, "nor is an empty one");
    cmd_is(0x0006, 0x02, NULL,   0, ZB_REMOTE_SINGLE,    0, "a Toggle on its own is final");
    cmd_is(0x0006, 0x00, NULL,   0, ZB_REMOTE_SINGLE,    0, "and so is an Off");

    /* The gaps measured on one: 190-200 ms. */
    ok(remote_is_echo(0x0006, 0x02, 195 * 1000), "Toggle after a single is its echo");
    ok(remote_is_echo(0x0006, 0x01, 195 * 1000), "On after a double");
    ok(remote_is_echo(0x0006, 0x00, 195 * 1000), "Off after a hold");
    ok(remote_is_echo(0x0006, 0x02, 0), "however soon");
    ok(!remote_is_echo(0x0006, 0x02, 2000 * 1000), "not seconds later: a press whose action was lost");
    ok(!remote_is_echo(0x0006, 0x02, -1), "nor from a remote that never sent one");
    ok(!remote_is_echo(0x0006, 0xfd, 195 * 1000), "an action is never an echo");
    ok(!remote_is_echo(0x0008, 0x02, 195 * 1000), "nor is a Level Step");

    /* Every Tuya scene switch sends it the same way, whatever its model. */
    s_model = ZB_REMOTE_MODEL_OTHER;
    cmd_is(0x0006, 0xfd, dbl, 1, ZB_REMOTE_DOUBLE, 0, "tuyaAction from any model");
}

/* Anything else has to decode to nothing, or a lamp answering a read would read
 * as somebody pressing something. */
static void test_everything_else_is_not_a_press(void)
{
    s_model = ZB_REMOTE_MODEL_OTHER;
    attr_is(0x0000, 0x0005, 0,  ZB_REMOTE_NONE, 0, "the model name is not a press");
    attr_is(0x0008, 0x0000, 42, ZB_REMOTE_NONE, 0, "a level report is not a press");
    attr_is(0x0300, 0x0007, 3,  ZB_REMOTE_NONE, 0, "a colour temperature is not a press");
    cmd_is(0x0300, 0x0a, NULL, 0, ZB_REMOTE_NONE, 0, "a colour command is not a press");
    cmd_is(0x0005, 0x05, NULL, 0, ZB_REMOTE_NONE, 0, "RecallScene is not one either, yet");
}

/* Every caller passes a key pointer, but the decoder must not depend on it. */
static void test_a_null_key_is_allowed(void)
{
    ok(remote_decode_attr(ZB_REMOTE_MODEL_OTHER, 0x0012, 0x0055, 1, NULL) == ZB_REMOTE_SINGLE,
       "a null key is harmless");
    ok(remote_decode_cmd(ZB_REMOTE_MODEL_OTHER, 0x0006, 0x02, NULL, 0, NULL) == ZB_REMOTE_CLICK,
       "for commands too");
}

/* The strings are the ModelIdentifiers the devices report. */
static void test_models(void)
{
    ok(remote_model("SYMFONISK Sound Controller") == ZB_REMOTE_MODEL_E1744, "the SYMFONISK");
    ok(remote_model("lumi.sensor_switch.aq2") == ZB_REMOTE_MODEL_AQARA, "the 2016 Aqara");
    ok(remote_model("lumi.remote.b1acn01") == ZB_REMOTE_MODEL_AQARA, "the 2018 Aqara");
    ok(remote_model("ROM001") == ZB_REMOTE_MODEL_OTHER, "a Hue button is decoded by command");
    ok(remote_model("RWL021") == ZB_REMOTE_MODEL_HUE_DIMMER, "the Hue dimmer");
    ok(remote_model("RWL020") == ZB_REMOTE_MODEL_HUE_DIMMER, "and its US twin");
    ok(remote_model("ZG-101ZL") == ZB_REMOTE_MODEL_TUYA_BUTTON, "the HOBEIAN button");
    ok(remote_model("") == ZB_REMOTE_MODEL_OTHER, "an empty model - not interrogated yet");
    ok(remote_model(NULL) == ZB_REMOTE_MODEL_OTHER, "and none at all");
}

int main(void)
{
    test_models();
    test_the_multistate_switch();
    test_the_on_off_switch();
    test_on_off_commands();
    test_level_commands();
    test_a_hue_smart_button_short_press();
    test_the_symfonisk_sound_controller();
    test_ikea_scenes_arrows();
    test_the_hue_dimmer();
    test_the_tuya_button();
    test_a_light_nodes_buttons();
    test_everything_else_is_not_a_press();
    test_a_null_key_is_allowed();
    printf("all %d checks passed\n", s_checks);
    return 0;
}
