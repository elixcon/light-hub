idf_component_register(
    SRCS
        "main.c"
        "antenna.c"
        "wifi_manager.c"
        "captive_dns.c"
        "ieee_str.c"
        "device_db.c"
        "settings.c"
        "state_rev.c"
        "heap_watch.c"
        "stack_watch.c"
        "crash_log.c"
        "config_backup.c"
        "auth.c"
        "auth_http.c"
        "group_db.c"
        "al_db.c"
        "sun.c"
        "tz.c"
        "ntc.c"
        "thermal.c"
        "colorspace.c"
        "gradient.c"
        "led_mix.c"
        "led_strip_out.c"
        "remote.c"
        "pchip.c"
        "curve_db.c"
        "button_db.c"
        "light_db.c"
        "mlight_db.c"
        "mremote_db.c"
        "mexp_db.c"
        "level_db.c"
        "local_lights.c"
        "lighting.c"
        "btn_gesture.c"
        "buttons.c"
        "zb_coordinator.c"
        "http_util.c"
        "http_wired.c"
        "http_server.c"
        "ota.c"
        "ota_stream.c"
        "matter_ota_file.c"
        "zb_ota_file.c"
        "zb_ota.c"
        "matter_bridge.cpp"
        "matter_ble.cpp"
        "matter_srp.cpp"
        "matter_switch.c"
        "matter_fabric.cpp"
        "matter_commission.cpp"
        "matter_ctl.cpp"
        "thread_mgr.c"
        "thread_ota.cpp"
        "radio_ed.c"
        "radio_coex.c"
        "icmp_limit.c"
        "wled.c"
    INCLUDE_DIRS "."
    LDFRAGMENTS "strip_rmt.lf"
)

include("${CMAKE_CURRENT_LIST_DIR}/../cmake/zbc_app.cmake")

# The Zigbee stack's energy scans go through radio_ed.c, which starts again a
# scan the 802.15.4 driver never finishes - see radio_ed.h. --wrap redirects the
# stack's calls and the driver's callback; the originals stay reachable as
# __real_*. receive, transmit and sleep are wrapped only to see a scan abandoned;
# ed_failed (the driver's own weak default, which does nothing) to see one refused.
foreach(zbc_sym esp_ieee802154_energy_detect esp_ieee802154_energy_detect_done
                esp_ieee802154_receive esp_ieee802154_transmit esp_ieee802154_sleep
                esp_ieee802154_ed_failed)
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=${zbc_sym}")
endforeach()

zbc_wrap_radio_coex(radio_coex.c)

# When the native single-chip Radio Multiplexer is enabled, force-include
# esp_ieee802154_ot_remap.h on ESP-IDF's esp_openthread_radio.c so OpenThread
# routes its 802.15.4 calls to MULTIPAN_0 while esp-zigbee-lib keeps the
# default symbols (routed to MULTIPAN_1) without binary patching.
if(CONFIG_IEEE802154_RADIO_MUX)
    idf_component_get_property(zbc_ot_dir openthread COMPONENT_DIR)
    idf_component_get_property(zbc_ot_lib openthread COMPONENT_LIB)
    idf_component_get_property(zbc_i154_dir ieee802154 COMPONENT_DIR)
    set_source_files_properties(
        "${zbc_ot_dir}/src/port/esp_openthread_radio.c"
        TARGET_DIRECTORY ${zbc_ot_lib}
        PROPERTIES COMPILE_OPTIONS
        "-include;${zbc_i154_dir}/include/esp_ieee802154_ot_remap.h")
endif()

# Local OpenThread SRP Server resolution hook for Matter-over-Thread nodes
# (matter_srp.cpp): intercepts chip::Dnssd::ChipDnssdResolve before Wi-Fi mDNS.
if(CONFIG_ZBC_THREAD)
    set(zbc_dnssd_resolve_sym "_ZN4chip5Dnssd16ChipDnssdResolveEPNS0_12DnssdServiceENS_4Inet11InterfaceIdEPFvPvS2_RKNS_4SpanINS3_9IPAddressEEENS_9ChipErrorEES5_")
    target_link_libraries(${COMPONENT_LIB} INTERFACE
        "-Wl,--wrap=${zbc_dnssd_resolve_sym}"
        "-Wl,--undefined=__wrap_${zbc_dnssd_resolve_sym}")
endif()

# CHIP's BLE central: a scan that ends early without a word, and 6 KB of tables
# it never gives back (matter_ble.cpp).
if(CONFIG_ENABLE_CHIPOBLE AND CONFIG_ENABLE_ESP32_BLE_CONTROLLER)
    foreach(zbc_sym peer_init ble_gap_disc)
        target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=${zbc_sym}"
                                                         "-Wl,--undefined=__wrap_${zbc_sym}")
    endforeach()
endif()

# lwIP's ICMP errors - "port unreachable" for every datagram nobody listens for -
# go out at a bounded rate (icmp_limit.c), so a flood cannot fill the Wi-Fi
# transmit queue with replies. Nothing else calls into icmp_limit.c, and lwIP's
# references come after libmain.a in the link, so the wrappers are named as
# undefined up front to pull the file in.
foreach(zbc_sym icmp_dest_unreach icmp6_dest_unreach)
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=${zbc_sym}"
                                                     "-Wl,--undefined=__wrap_${zbc_sym}")
endforeach()

# A crash leaves a record for the next boot (crash_log.c): esp_panic_handler is
# wrapped so the registers, the task and the stack's code addresses are copied
# to RTC memory before IDF's handler prints them to a serial port nobody reads.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_panic_handler")

# With CONFIG_ZBC_STACK_WATCH a task's stack is read as the task ends - see
# stack_watch.h.
if(CONFIG_ZBC_STACK_WATCH)
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=vTaskDelete")
endif()

# With CONFIG_ZBC_HEAP_WATCH_TASKS the heap's per-task bookkeeping goes to
# heap_watch.c, which keeps a few counters per task where IDF keeps a list entry
# per block - see heap_watch.h. heap_watch.c takes heap_t and the three
# prototypes from the heap component's private headers.
if(CONFIG_ZBC_HEAP_WATCH_TASKS)
    foreach(zbc_sym heap_caps_update_per_task_info_alloc heap_caps_update_per_task_info_free
                    heap_caps_update_per_task_info_realloc)
        target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=${zbc_sym}")
    endforeach()
    idf_component_get_property(zbc_heap_dir heap COMPONENT_DIR)
    set_source_files_properties(heap_watch.c PROPERTIES
        INCLUDE_DIRECTORIES "${zbc_heap_dir};${zbc_heap_dir}/private_include")
endif()

zbc_embed_page()
zbc_embed_full_table()
