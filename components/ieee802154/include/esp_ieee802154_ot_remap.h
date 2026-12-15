/* Force-included ONLY on ESP-IDF's esp_openthread_radio.c via CMake
 * COMPILE_OPTIONS ("-include") when CONFIG_IEEE802154_RADIO_MUX is enabled.
 *
 * Includes esp_ieee802154.h first (so its #pragma once guard prevents double
 * declaration), then redirects OpenThread's radio calls to client slot
 * ESP_IEEE802154_MUX_OT (ESP_IEEE802154_MULTIPAN_0). */
#pragma once

#include "sdkconfig.h"
#if CONFIG_IEEE802154_RADIO_MUX

#include "esp_ieee802154.h"
#include "esp_ieee802154_mux.h"

#define esp_ieee802154_event_callback_list_register(cb)    esp_ieee802154_mux_register_cb(ESP_IEEE802154_MUX_OT, (cb))
#define esp_ieee802154_event_callback_list_unregister()    esp_ieee802154_mux_unregister_cb(ESP_IEEE802154_MUX_OT)
#define esp_ieee802154_enable()                            esp_ieee802154_mux_enable(ESP_IEEE802154_MUX_OT)
#define esp_ieee802154_disable()                           esp_ieee802154_mux_disable(ESP_IEEE802154_MUX_OT)
#define esp_ieee802154_set_channel(ch)                     esp_ieee802154_mux_set_channel(ESP_IEEE802154_MUX_OT, (ch))
#define esp_ieee802154_get_channel()                       esp_ieee802154_mux_get_channel(ESP_IEEE802154_MUX_OT)
#define esp_ieee802154_set_panid(pan)                      esp_ieee802154_mux_set_panid(ESP_IEEE802154_MUX_OT, (pan))
#define esp_ieee802154_get_panid()                         esp_ieee802154_mux_get_panid(ESP_IEEE802154_MUX_OT)
#define esp_ieee802154_set_short_address(addr)             esp_ieee802154_mux_set_short_address(ESP_IEEE802154_MUX_OT, (addr))
#define esp_ieee802154_get_short_address()                 esp_ieee802154_mux_get_short_address(ESP_IEEE802154_MUX_OT)
#define esp_ieee802154_set_extended_address(ext)           esp_ieee802154_mux_set_extended_address(ESP_IEEE802154_MUX_OT, (ext))
#define esp_ieee802154_get_extended_address(ext)           esp_ieee802154_mux_get_extended_address(ESP_IEEE802154_MUX_OT, (ext))
#define esp_ieee802154_set_pending_mode(m)                 esp_ieee802154_mux_set_pending_mode(ESP_IEEE802154_MUX_OT, (m))
#define esp_ieee802154_get_pending_mode()                  esp_ieee802154_mux_get_pending_mode(ESP_IEEE802154_MUX_OT)
#define esp_ieee802154_add_pending_addr(a, s)              esp_ieee802154_mux_add_pending_addr(ESP_IEEE802154_MUX_OT, (a), (s))
#define esp_ieee802154_clear_pending_addr(a, s)            esp_ieee802154_mux_clear_pending_addr(ESP_IEEE802154_MUX_OT, (a), (s))
#define esp_ieee802154_reset_pending_table(s)              esp_ieee802154_mux_reset_pending_table(ESP_IEEE802154_MUX_OT, (s))
#define esp_ieee802154_set_promiscuous(en)                 esp_ieee802154_mux_set_promiscuous(ESP_IEEE802154_MUX_OT, (en))
#define esp_ieee802154_get_promiscuous()                   esp_ieee802154_mux_get_promiscuous(ESP_IEEE802154_MUX_OT)
#define esp_ieee802154_set_rx_when_idle(en)                esp_ieee802154_mux_set_rx_when_idle(ESP_IEEE802154_MUX_OT, (en))
#define esp_ieee802154_get_rx_when_idle()                  esp_ieee802154_mux_get_rx_when_idle(ESP_IEEE802154_MUX_OT)
#define esp_ieee802154_set_coordinator(en)                 esp_ieee802154_mux_set_coordinator(ESP_IEEE802154_MUX_OT, (en))
#define esp_ieee802154_get_coordinator()                   esp_ieee802154_mux_get_coordinator(ESP_IEEE802154_MUX_OT)
#define esp_ieee802154_set_transmit_security(f, k, a)      esp_ieee802154_mux_set_transmit_security(ESP_IEEE802154_MUX_OT, (f), (k), (a))
#define esp_ieee802154_transmit(f, c)                      esp_ieee802154_mux_transmit(ESP_IEEE802154_MUX_OT, (f), (c))
#define esp_ieee802154_transmit_at(f, c, t)                esp_ieee802154_mux_transmit_at(ESP_IEEE802154_MUX_OT, (f), (c), (t))
#define esp_ieee802154_receive()                           esp_ieee802154_mux_receive(ESP_IEEE802154_MUX_OT)
#define esp_ieee802154_receive_at(t, d)                    esp_ieee802154_mux_receive_at(ESP_IEEE802154_MUX_OT, (t), (d))
#define esp_ieee802154_sleep()                             esp_ieee802154_mux_sleep(ESP_IEEE802154_MUX_OT)
#define esp_ieee802154_energy_detect(d)                    esp_ieee802154_mux_energy_detect(ESP_IEEE802154_MUX_OT, (d))
#define esp_ieee802154_receive_handle_done(f)              esp_ieee802154_mux_receive_handle_done(ESP_IEEE802154_MUX_OT, (f))
#define esp_ieee802154_get_state()                         esp_ieee802154_mux_get_state(ESP_IEEE802154_MUX_OT)

#endif /* CONFIG_IEEE802154_RADIO_MUX */
