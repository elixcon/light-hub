/* Native single-chip IEEE 802.15.4 Radio Multiplexer for OpenThread + Zigbee.
 *
 * Maps OpenThread onto ESP_IEEE802154_MULTIPAN_0 and Zigbee onto
 * ESP_IEEE802154_MULTIPAN_1. Standard single-PAN esp_ieee802154_* functions
 * route to ESP_IEEE802154_MUX_ZB (so prebuilt esp-zigbee-lib needs zero binary
 * patching), while esp_openthread_radio.c is compiled with
 * `-include esp_ieee802154_ot_remap.h` to route its calls to ESP_IEEE802154_MUX_OT. */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_ieee802154_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ESP_IEEE802154_MUX_OT = ESP_IEEE802154_MULTIPAN_0,
    ESP_IEEE802154_MUX_ZB = ESP_IEEE802154_MULTIPAN_1,
    ESP_IEEE802154_MUX_CLIENT_COUNT = 2,
} esp_ieee802154_mux_client_t;

typedef struct {
    uint32_t tx_ok[2];
    uint32_t tx_fail[2];
    uint32_t tx_queued[2];
    uint32_t tx_dropped_offch[2];
    uint32_t rx_routed[2];
    uint32_t rx_shared;
    uint32_t ed_virtualized[2];
    uint8_t  locked_channel;
    uint8_t  hw_channel;
    bool     survey_active;
} esp_ieee802154_mux_stats_t;

/* Channel lock & coordinated channel survey / migration control. */
void    esp_ieee802154_mux_lock_channel(uint8_t channel);
void    esp_ieee802154_mux_unlock_channel(void);
uint8_t esp_ieee802154_mux_get_locked_channel(void);
void    esp_ieee802154_mux_set_transition_channel(uint8_t old_ch, uint8_t new_ch);
void    esp_ieee802154_mux_set_survey_mode(bool active, uint8_t home_channel);
void    esp_ieee802154_mux_get_stats(esp_ieee802154_mux_stats_t *out);
void    esp_ieee802154_mux_set_zb_ed_abort_mask(uint32_t abort_mask);
bool    esp_ieee802154_mux_ed_is_hw_active(void);

/* Client-indexed virtualized radio API. */
esp_err_t esp_ieee802154_mux_enable(esp_ieee802154_mux_client_t client);
esp_err_t esp_ieee802154_mux_disable(esp_ieee802154_mux_client_t client);
esp_err_t esp_ieee802154_mux_register_cb(esp_ieee802154_mux_client_t client,
                                         esp_ieee802154_event_cb_list_t cb_list);
esp_err_t esp_ieee802154_mux_unregister_cb(esp_ieee802154_mux_client_t client);

esp_err_t esp_ieee802154_mux_set_channel(esp_ieee802154_mux_client_t client, uint8_t channel);
uint8_t   esp_ieee802154_mux_get_channel(esp_ieee802154_mux_client_t client);

esp_err_t esp_ieee802154_mux_set_panid(esp_ieee802154_mux_client_t client, uint16_t panid);
uint16_t  esp_ieee802154_mux_get_panid(esp_ieee802154_mux_client_t client);

esp_err_t esp_ieee802154_mux_set_short_address(esp_ieee802154_mux_client_t client, uint16_t short_address);
uint16_t  esp_ieee802154_mux_get_short_address(esp_ieee802154_mux_client_t client);

esp_err_t esp_ieee802154_mux_set_extended_address(esp_ieee802154_mux_client_t client, const uint8_t *ext_addr);
esp_err_t esp_ieee802154_mux_get_extended_address(esp_ieee802154_mux_client_t client, uint8_t *ext_addr);

esp_err_t                     esp_ieee802154_mux_set_pending_mode(esp_ieee802154_mux_client_t client,
                                                                  esp_ieee802154_pending_mode_t mode);
esp_ieee802154_pending_mode_t esp_ieee802154_mux_get_pending_mode(esp_ieee802154_mux_client_t client);
esp_err_t esp_ieee802154_mux_add_pending_addr(esp_ieee802154_mux_client_t client, const uint8_t *addr, bool is_short);
esp_err_t esp_ieee802154_mux_clear_pending_addr(esp_ieee802154_mux_client_t client, const uint8_t *addr, bool is_short);
esp_err_t esp_ieee802154_mux_reset_pending_table(esp_ieee802154_mux_client_t client, bool is_short);

esp_err_t esp_ieee802154_mux_set_promiscuous(esp_ieee802154_mux_client_t client, bool enable);
bool      esp_ieee802154_mux_get_promiscuous(esp_ieee802154_mux_client_t client);
esp_err_t esp_ieee802154_mux_set_rx_when_idle(esp_ieee802154_mux_client_t client, bool enable);
bool      esp_ieee802154_mux_get_rx_when_idle(esp_ieee802154_mux_client_t client);
esp_err_t esp_ieee802154_mux_set_coordinator(esp_ieee802154_mux_client_t client, bool enable);
bool      esp_ieee802154_mux_get_coordinator(esp_ieee802154_mux_client_t client);

esp_err_t esp_ieee802154_mux_set_transmit_security(esp_ieee802154_mux_client_t client,
                                                   uint8_t *frame, uint8_t *key, uint8_t *addr);
esp_err_t esp_ieee802154_mux_transmit(esp_ieee802154_mux_client_t client, const uint8_t *frame, bool cca);
esp_err_t esp_ieee802154_mux_transmit_at(esp_ieee802154_mux_client_t client, const uint8_t *frame, bool cca, uint32_t time);
esp_err_t esp_ieee802154_mux_receive(esp_ieee802154_mux_client_t client);
esp_err_t esp_ieee802154_mux_receive_at(esp_ieee802154_mux_client_t client, uint32_t time, uint32_t duration);
esp_err_t esp_ieee802154_mux_sleep(esp_ieee802154_mux_client_t client);
esp_err_t esp_ieee802154_mux_energy_detect(esp_ieee802154_mux_client_t client, uint32_t duration);
esp_err_t esp_ieee802154_mux_receive_handle_done(esp_ieee802154_mux_client_t client, const uint8_t *frame);
esp_ieee802154_state_t esp_ieee802154_mux_get_state(esp_ieee802154_mux_client_t client);

/* Internal ISR dispatchers called by esp_ieee802154_event.c. */
void      ieee802154_mux_isr_receive_done(uint8_t *data, esp_ieee802154_frame_info_t *frame_info);
void      ieee802154_mux_isr_receive_sfd_done(void);
void      ieee802154_mux_isr_transmit_done(const uint8_t *frame, const uint8_t *ack,
                                           esp_ieee802154_frame_info_t *ack_frame_info);
void      ieee802154_mux_isr_transmit_failed(const uint8_t *frame, esp_ieee802154_tx_error_t error);
void      ieee802154_mux_isr_transmit_sfd_done(uint8_t *frame);
void      ieee802154_mux_isr_energy_detect_done(int8_t power);
void      ieee802154_mux_isr_ed_failed(uint16_t error);
esp_err_t ieee802154_mux_isr_enh_ack_generator(uint8_t *frame, esp_ieee802154_frame_info_t *frame_info,
                                               uint8_t *enhack_frame);

#ifdef __cplusplus
}
#endif
