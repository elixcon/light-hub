# Host tests for the state machines in main/zb_coordinator.c and main/buttons.c,
# for the Matter lamps' command gate and endpoint discovery in
# main/matter_ctl.cpp and main/matter_commission.cpp,
# for the arithmetic in main/lighting.c, main/matter_bridge.cpp and
# main/settings.c, for the WLED interface's packets in main/wled.c, for the key
# format in main/auth.c, for the bootloader's ESP-IDF check in main/ota.c, for
# what a configuration backup carries and restores in
# main/config_backup.c, for the button table in main/button_db.c, for the device
# registry's stored records in main/device_db.c, for the stack scan of a
# crash record in main/crash_log.c, for the leaf modules
# main/remote.c, main/sun.c, main/tz.c, main/ntc.c and main/zb_ota_file.c, and for the updater's boot
# decision and partition table plans in updater/main/.
#
#   make            build and run everything
#   make clean      remove the binaries and the extracted regions
#
# Needs nothing but a C compiler. No ESP-IDF, no hardware, a couple of seconds.
#
# The code under test is **extracted from the source at build time**, between
# the `host-test region` markers in the source file, and never copied into
# this directory. Two copies would drift, and the drift would be silent - the
# tests would go on passing against code that is no longer what ships. If a
# marker is moved or deleted the extraction produces nothing and the build stops
# with a message saying which region is missing.
#
# What is tested here is what is hard to produce on hardware and expensive to
# get wrong: the order commands reach a lamp in, and which lamp gets read when.
# Both fail on a real mesh as "that light is being temperamental", which no
# amount of staring at a serial log resolves - and the serial port reboots the
# board, so looking at all destroys the run being measured.
#
# To add a test for another region: mark it in the source, add it to REGIONS,
# and #include the generated .inc from your test file.

CC      ?= cc
CFLAGS  ?= -Wall -Wextra -O1 -g -Wno-unused-function
SRC      = ../main/zb_coordinator.c
SRC_BTN  = ../main/buttons.c
SRC_LIGHT  = ../main/lighting.c
SRC_MATTER = ../main/matter_bridge.cpp
SRC_MCTL   = ../main/matter_ctl.cpp
SRC_MPAIR  = ../main/matter_commission.cpp
SRC_SET    = ../main/settings.c
SRC_AUTH   = ../main/auth.c
SRC_LDB    = ../main/light_db.c
SRC_LL     = ../main/local_lights.c
SRC_UPD    = ../updater/main/updater.c
SRC_CONV   = ../updater/main/convert.c

TESTS    = test_framedup test_nodemode test_fallback test_nodezcl test_variant test_gate test_settle test_sweep test_zremote test_remote test_matter test_slug \
           test_unlock test_btnstep test_authkey test_authload test_switchpoint test_prewarm test_lightaddr test_cwww test_ramp test_updater test_convert test_mdns_mini test_httpd_mini \
           test_sun test_tz test_ntc test_alstate test_thread_move test_chan_move test_done test_listen test_near test_linkgap test_reach test_zbota test_fadein test_roomlit \
           test_mctl_gate test_mctl_disc test_clause test_parent test_crash test_ent test_stream test_wled \
           test_config_backup test_idfver test_motion test_delayed test_nudged test_bdbpool test_devrow test_radio_mux test_srp_txt test_mctl_switch \
           test_thread_ota test_thread_dnssd \
           test_gradient test_huegrad test_strip test_ledmix test_effects test_held test_hostlocal test_dns test_namecopy
REGIONS  = held dns-answer host-local gate-types gate-body settle-types settle-body sweep zremote btnstep motion delayed nudged levels matter slug \
           authkey authload switchpoint prewarm fadein roomlit lightaddr cwww ramp pchip updater-decide convert-plan mdns-mini httpd-mini alstate linkgap reach zota-ring zota-wake zota-buf ota-redir \
           mctl-gate mctl-disc clause parent crash-scan ent-frame stream wled-parse cfg-plan idf-ver variant \
           bdb-types bdb-table mremote-types mremote-channels dev-types devrow radio-mux srp-txt tota-admit thread-dnssd thread-move chan-move done fade listen-window radio-pti acks near \
           grad-check strip effects ws-encode
INCS     = $(REGIONS:%=%.inc)

.PHONY: all clean FORCE
all: $(TESTS)
	@for t in $(TESTS); do \
	    printf '%-14s ' "$$t"; ./$$t || exit 1; \
	done

# Everything between a region's two markers, the markers themselves included -
# they are comments, so they cost nothing and they show up in the extracted file
# when something needs debugging.
# Which file each region lives in.
FROM_gate-types   = $(SRC)
FROM_gate-body    = $(SRC)
FROM_settle-types = $(SRC)
FROM_settle-body  = $(SRC)
FROM_sweep        = $(SRC_BTN)
FROM_clause       = $(SRC_BTN)
FROM_zremote      = $(SRC_BTN)
FROM_btnstep      = ../main/btn_gesture.c
FROM_motion       = $(SRC_BTN)
FROM_delayed      = $(SRC_BTN)
FROM_nudged       = $(SRC_BTN)
FROM_levels       = ../main/light_math.h
FROM_matter       = $(SRC_MATTER)
FROM_slug         = $(SRC_SET)
FROM_authkey      = $(SRC_AUTH)
FROM_authload     = $(SRC_AUTH)
FROM_switchpoint  = $(SRC_LIGHT)
FROM_prewarm      = $(SRC_LIGHT)
FROM_fadein       = $(SRC_LIGHT)
FROM_roomlit      = $(SRC_LIGHT)
FROM_lightaddr    = $(SRC_LDB)
FROM_cwww         = $(SRC_LL)
FROM_ramp         = $(SRC_LL)
FROM_pchip        = ../main/pchip.c
FROM_linkgap      = $(SRC)
FROM_reach        = $(SRC)
FROM_parent       = $(SRC)
FROM_updater-decide = $(SRC_UPD)
FROM_convert-plan   = $(SRC_CONV)
FROM_mdns-mini      = ../updater/main/mdns_mini.c
FROM_httpd-mini     = ../updater/main/httpd_mini.c
FROM_alstate      = $(SRC_LIGHT)
FROM_zota-ring    = ../main/ota_stream.c
FROM_zota-wake    = ../main/zb_ota.c
FROM_zota-buf     = ../main/ota_stream.c
FROM_ota-redir    = ../main/ota_stream.c
FROM_tota-admit   = ../main/thread_ota.cpp
FROM_thread-dnssd = ../main/thread_mgr.c
FROM_thread-move  = ../main/thread_mgr.c
FROM_chan-move    = $(SRC)
FROM_done         = $(SRC)
FROM_fade         = $(SRC)
FROM_listen-window = ../main/radio_coex.c
FROM_radio-pti = ../main/radio_coex.c
FROM_acks         = ../main/radio_coex.c
FROM_near         = $(SRC)
FROM_mctl-gate    = $(SRC_MCTL)
FROM_mctl-disc    = $(SRC_MPAIR)
FROM_crash-scan   = ../main/crash_log.c
FROM_ent-frame    = $(SRC)
FROM_stream       = $(SRC_LIGHT)
FROM_wled-parse   = ../main/wled.c
FROM_cfg-plan     = ../main/config_backup.c
FROM_idf-ver      = ../main/ota.c
FROM_variant      = ../main/ota.c
FROM_held         = ../main/wifi_manager.c
FROM_dns-answer   = ../main/captive_dns.c
FROM_host-local   = ../main/auth_http.c
FROM_bdb-types    = ../main/button_db.h
FROM_bdb-table    = ../main/button_db.c
FROM_mremote-types    = ../main/mremote_db.h
FROM_mremote-channels = ../main/mremote_db.c
FROM_dev-types    = ../main/device_db.h
FROM_devrow       = ../main/device_db.c
FROM_radio-mux    = ../components/ieee802154/esp_ieee802154_mux.c
FROM_srp-txt      = ../main/matter_srp.cpp
FROM_grad-check   = $(SRC)
FROM_strip        = $(SRC_LL)
FROM_ws-encode    = ../main/led_strip_out.c
FROM_effects      = $(SRC_LL)

# FORCE rather than a plain mtime dependency: make compares timestamps to the
# second, so an edit and a re-run inside the same second leaves the extracted
# copy stale and the tests pass against code that is no longer in the file -
# which is the one failure this whole arrangement exists to prevent, wearing a
# disguise. Extraction is a sed over one file, so doing it every time costs
# nothing, and neither does the rebuild it forces - the whole suite is a second.
.SECONDEXPANSION:
%.inc: $$(FROM_$$*) Makefile FORCE
	@sed -n '/>>> host-test region: $*  *<<</,/>>> end host-test region: $*  *<<</p' \
	    $(FROM_$*) > $@.tmp
	@test -s $@.tmp || { \
	    echo "test/Makefile: no '$*' region in $(FROM_$*)."; \
	    echo "  Either a marker was moved or deleted, or the region was renamed."; \
	    echo "  Look for '>>> host-test region: $* <<<'."; \
	    rm -f $@.tmp; exit 1; }
	@mv -f $@.tmp $@

# And the binaries for the same reason: the extracted copy having changed is no
# use if the compiler is not run over it, and the timestamps tie there too.
$(TESTS): FORCE

FORCE:

test_gate:   test_gate.c   gate-types.inc   gate-body.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_settle: test_settle.c gate-types.inc settle-types.inc settle-body.inc
	@$(CC) $(CFLAGS) -o $@ $<

# The region is plain C inside a C++ file, so it compiles as C here and as C++
# on the device - which is the point of keeping it free of namespaces.
test_matter: test_matter.c levels.inc matter.inc
	@$(CC) $(CFLAGS) -o $@ $<

# Plain C inside C++ files as well, like the `matter` region.
test_mctl_gate: test_mctl_gate.c mctl-gate.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_mctl_disc: test_mctl_disc.c mctl-disc.inc ../main/name_copy.h
	@$(CC) $(CFLAGS) -o $@ $<

test_srp_txt: test_srp_txt.c srp-txt.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_sweep:  test_sweep.c  sweep.inc bdb-types.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_clause: test_clause.c clause.inc bdb-types.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_btnstep: test_btnstep.c btnstep.inc ../main/btn_gesture.h
	@$(CC) $(CFLAGS) -o $@ $<

test_zremote: test_zremote.c zremote.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_motion: test_motion.c motion.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_delayed: test_delayed.c delayed.inc bdb-types.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_nudged: test_nudged.c nudged.inc bdb-types.inc
	@$(CC) $(CFLAGS) -o $@ $<

# The button types come from the header's region, so the stored records and the
# table are tested against the real zbc_button_t.
test_bdbpool: test_bdbpool.c bdb-types.inc bdb-table.inc
	@$(CC) $(CFLAGS) -o $@ $<

# The device types come from the header's region, so the records are tested
# against the real zbc_device_t.
test_devrow: test_devrow.c dev-types.inc devrow.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_radio_mux: test_radio_mux.c radio-mux.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_slug:   test_slug.c   slug.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_linkgap: test_linkgap.c linkgap.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_reach:  test_reach.c  reach.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_parent: test_parent.c parent.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_unlock: test_unlock.c ../main/btn_gesture.h
	@$(CC) $(CFLAGS) -o $@ $<

test_held: test_held.c held.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_hostlocal: test_hostlocal.c host-local.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_dns: test_dns.c dns-answer.inc
	@$(CC) $(CFLAGS) -fsanitize=address -o $@ $<

test_namecopy: test_namecopy.c ../main/name_copy.h
	@$(CC) $(CFLAGS) -o $@ $<

test_authkey: test_authkey.c authkey.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_authload: test_authload.c authload.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_idfver: test_idfver.c idf-ver.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_variant: test_variant.c variant.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_switchpoint: test_switchpoint.c switchpoint.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_prewarm: test_prewarm.c prewarm.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_fadein: test_fadein.c fadein.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_roomlit: test_roomlit.c fadein.inc roomlit.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_updater: test_updater.c updater-decide.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_convert: test_convert.c convert-plan.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_mdns_mini: test_mdns_mini.c mdns-mini.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_httpd_mini: test_httpd_mini.c httpd-mini.inc
	@$(CC) $(CFLAGS) -o $@ $<

# The shape goes through zbc_pchip and, without points, zbc_al_mix: the real
# pchip region and the whole of sun.c, a leaf.
test_alstate: test_alstate.c alstate.inc pchip.inc ../main/sun.c ../main/sun.h ../main/light_math.h
	@$(CC) $(CFLAGS) -I../main -o $@ test_alstate.c ../main/sun.c -lm

test_crash: test_crash.c crash-scan.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_ent:    test_ent.c    ent-frame.inc ../main/gradient.c ../main/gradient.h
	@$(CC) $(CFLAGS) -o $@ $< ../main/gradient.c

test_stream: test_stream.c stream.inc
	@$(CC) $(CFLAGS) -o $@ $< -lm

test_wled:   test_wled.c   wled-parse.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_config_backup: test_config_backup.c cfg-plan.inc
	@$(CC) $(CFLAGS) -o $@ $<

# zb_ota_file.c is a leaf too: OTA file header, Content-Range, and ZCL frames.
# zota-ring, zota-wake and zota-buf are regions of zb_ota.c, which is not.
test_zbota: test_zbota.c zota-ring.inc zota-wake.inc zota-buf.inc ../main/zb_ota_file.c ../main/zb_ota_file.h
	@$(CC) $(CFLAGS) -I../main -o $@ test_zbota.c ../main/zb_ota_file.c

# sun.c is a leaf like remote.c, so it is compiled whole.
test_sun: test_sun.c ../main/sun.c ../main/sun.h
	@$(CC) $(CFLAGS) -I../main -o $@ test_sun.c ../main/sun.c -lm

# gradient.c is a leaf: a gradient, and Philips' format for one.
test_gradient: test_gradient.c ../main/gradient.c ../main/gradient.h ../main/colorspace.c ../main/colorspace.h
	@$(CC) $(CFLAGS) -I../main -o $@ test_gradient.c ../main/gradient.c ../main/colorspace.c -lm

# A Hue gradient lamp made of gradient.c's decoder, against the coordinator's
# led_mix.c is a leaf: an RGBW pixel's colours, with as much of its white LED as fits.
test_ledmix: test_ledmix.c ../main/led_mix.c ../main/led_mix.h ../main/colorspace.c ../main/colorspace.h
	@$(CC) $(CFLAGS) -I../main -o $@ test_ledmix.c ../main/led_mix.c ../main/colorspace.c -lm

# decisions about one (region `grad-check`).
test_huegrad: test_huegrad.c grad-check.inc ../main/gradient.c ../main/gradient.h
	@$(CC) $(CFLAGS) -I../main -o $@ test_huegrad.c ../main/gradient.c

# A strip of addressable LEDs, simulated: the frame local_lights.c renders
# (region `strip`) through the pulses led_strip_out.c makes of it (`ws-encode`).
test_strip: test_strip.c strip.inc ws-encode.inc cwww.inc pchip.inc ../main/light_math.h ../main/gradient.c ../main/colorspace.c ../main/led_mix.c
	@$(CC) $(CFLAGS) -I../main -o $@ test_strip.c ../main/gradient.c ../main/colorspace.c ../main/led_mix.c -lm

# The effects a strip runs (region `effects`), over what it renders (`strip`).
test_effects: test_effects.c strip.inc effects.inc cwww.inc pchip.inc ../main/light_math.h ../main/gradient.c ../main/colorspace.c ../main/led_mix.c
	@$(CC) $(CFLAGS) -I../main -o $@ test_effects.c ../main/gradient.c ../main/colorspace.c ../main/led_mix.c -lm

# tz.c too: the POSIX time zone rules the sunrise and sunset limits are read in.
test_tz: test_tz.c ../main/tz.c ../main/tz.h
	@$(CC) $(CFLAGS) -I../main -o $@ test_tz.c ../main/tz.c

# ntc.c is a leaf as well: the NTC divider and the overheat decision.
# The Light Node's leaf modules, compiled whole like ntc.c and sun.c.
test_framedup: test_framedup.c ../main/frame_dup.h
	@$(CC) $(CFLAGS) -o $@ test_framedup.c

NODE_DIR = ../node/main
test_nodemode: test_nodemode.c $(NODE_DIR)/node_mode.c $(NODE_DIR)/node_mode.h
	@$(CC) $(CFLAGS) -I$(NODE_DIR) -o $@ test_nodemode.c $(NODE_DIR)/node_mode.c

test_fallback: test_fallback.c $(NODE_DIR)/node_fallback.c $(NODE_DIR)/node_fallback.h ../main/node_proto.h
	@$(CC) $(CFLAGS) -I$(NODE_DIR) -I../main -o $@ test_fallback.c $(NODE_DIR)/node_fallback.c

test_nodezcl: test_nodezcl.c $(NODE_DIR)/node_zcl.c $(NODE_DIR)/node_zcl.h grad-check.inc ../main/gradient.c ../main/gradient.h
	@$(CC) $(CFLAGS) -I$(NODE_DIR) -I../main -o $@ test_nodezcl.c $(NODE_DIR)/node_zcl.c ../main/gradient.c

test_ntc: test_ntc.c ../main/ntc.c ../main/ntc.h
	@$(CC) $(CFLAGS) -I../main -o $@ test_ntc.c ../main/ntc.c -lm

# light_math.h is a leaf header, so these regions compile against the real one.
test_lightaddr: test_lightaddr.c lightaddr.inc ../main/light_math.h
	@$(CC) $(CFLAGS) -I../main -o $@ $<

test_cwww: test_cwww.c cwww.inc pchip.inc ../main/light_math.h
	@$(CC) $(CFLAGS) -I../main -o $@ $< -lm

test_ramp: test_ramp.c ramp.inc cwww.inc pchip.inc ../main/light_math.h
	@$(CC) $(CFLAGS) -I../main -o $@ $< -lm

# remote.c is a leaf - no ESP-IDF, nothing to extract - so it is compiled whole
# rather than lifted out of a bigger file. Same reason colorspace.c can be.
test_remote: test_remote.c ../main/remote.c ../main/remote.h ../main/node_proto.h
	@$(CC) $(CFLAGS) -I../main -o $@ test_remote.c ../main/remote.c

test_mctl_switch: test_mctl_switch.c mremote-types.inc mremote-channels.inc ../main/matter_switch.c ../main/matter_switch.h ../main/remote.h
	@$(CC) $(CFLAGS) -I../main -o $@ test_mctl_switch.c ../main/matter_switch.c

test_thread_ota: test_thread_ota.c tota-admit.inc ota-redir.inc ../main/matter_ota_file.c ../main/matter_ota_file.h
	@$(CC) $(CFLAGS) -I../main -o $@ test_thread_ota.c ../main/matter_ota_file.c

test_thread_move: test_thread_move.c thread-move.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_chan_move: test_chan_move.c chan-move.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_done: test_done.c done.inc fade.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_near: test_near.c acks.inc near.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_listen: test_listen.c listen-window.inc radio-pti.inc
	@$(CC) $(CFLAGS) -o $@ $<

test_thread_dnssd: test_thread_dnssd.c thread-dnssd.inc
	@$(CC) $(CFLAGS) -o $@ $<

clean:
	@rm -rf $(TESTS) $(INCS) $(INCS:%=%.tmp) $(TESTS:%=%.dSYM)
