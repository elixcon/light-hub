/* IEEE 802.15.4 public API wrapper for the native single-chip Radio Multiplexer.
 *
 * Compiled ONLY when CONFIG_IEEE802154_RADIO_MUX=y (otherwise CMake compiles
 * stock ESP-IDF esp_ieee802154.c).
 *
 * All standard single-PAN APIs route to ESP_IEEE802154_MUX_ZB (MULTIPAN_1) so
 * prebuilt esp-zigbee-lib requires zero binary patching. OpenThread's radio
 * port (esp_openthread_radio.c) is compiled with `-include
 * esp_ieee802154_ot_remap.h`, routing its calls to ESP_IEEE802154_MUX_OT
 * (MULTIPAN_0). */

#include <assert.h>
#include <stdint.h>
#include <string.h>
#include "sdkconfig.h"
#include "esp_ieee802154.h"
#include "esp_ieee802154_mux.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_ieee802154_ack.h"
#include "esp_ieee802154_dev.h"
#include "esp_ieee802154_event.h"
#include "esp_ieee802154_frame.h"
#include "esp_ieee802154_pib.h"
#include "esp_ieee802154_sec.h"
#include "esp_ieee802154_util.h"
#include "esp_log.h"
#include "esp_coex_i154.h"
#include "hal/ieee802154_ll.h"
#include "hal/ieee802154_common_ll.h"

esp_err_t esp_ieee802154_event_callback_list_register(esp_ieee802154_event_cb_list_t cb_list)
{
    return esp_ieee802154_mux_register_cb(ESP_IEEE802154_MUX_ZB, cb_list);
}

esp_err_t esp_ieee802154_event_callback_list_unregister(void)
{
    return esp_ieee802154_mux_unregister_cb(ESP_IEEE802154_MUX_ZB);
}

esp_err_t esp_ieee802154_enable(void)
{
    return esp_ieee802154_mux_enable(ESP_IEEE802154_MUX_ZB);
}

esp_err_t esp_ieee802154_disable(void)
{
    return esp_ieee802154_mux_disable(ESP_IEEE802154_MUX_ZB);
}

uint8_t esp_ieee802154_get_channel(void)
{
    return esp_ieee802154_mux_get_channel(ESP_IEEE802154_MUX_ZB);
}

esp_err_t esp_ieee802154_set_channel(uint8_t channel)
{
    return esp_ieee802154_mux_set_channel(ESP_IEEE802154_MUX_ZB, channel);
}

int8_t esp_ieee802154_get_txpower(void)
{
    return ieee802154_pib_get_power();
}

esp_err_t esp_ieee802154_set_txpower(int8_t power)
{
    esp_ieee802154_txpower_table_t power_table;
    for (int i = 0; i < 16; i++) {
        power_table.channel[i] = power;
    }
    return ieee802154_pib_set_power_table(power_table);
}

esp_err_t esp_ieee802154_set_power_table(esp_ieee802154_txpower_table_t power_table)
{
    return ieee802154_pib_set_power_table(power_table);
}

esp_err_t esp_ieee802154_get_power_table(esp_ieee802154_txpower_table_t *out_power_table)
{
    assert(out_power_table != NULL);
    return ieee802154_pib_get_power_table(out_power_table);
}

esp_err_t esp_ieee802154_set_power_with_channel(uint8_t channel, int8_t power)
{
    return ieee802154_pib_set_power_with_channel(channel, power);
}

esp_err_t esp_ieee802154_get_power_with_channel(uint8_t channel, int8_t *out_power)
{
    assert(out_power != NULL);
    return ieee802154_pib_get_power_with_channel(channel, out_power);
}

bool esp_ieee802154_get_promiscuous(void)
{
    return esp_ieee802154_mux_get_promiscuous(ESP_IEEE802154_MUX_ZB);
}

esp_err_t esp_ieee802154_set_promiscuous(bool enable)
{
    return esp_ieee802154_mux_set_promiscuous(ESP_IEEE802154_MUX_ZB, enable);
}

int8_t esp_ieee802154_get_cca_threshold(void)
{
    return ieee802154_pib_get_cca_threshold();
}

esp_err_t esp_ieee802154_set_cca_threshold(int8_t cca_threshold)
{
    ieee802154_pib_set_cca_threshold(cca_threshold);
    return ESP_OK;
}

esp_ieee802154_cca_mode_t esp_ieee802154_get_cca_mode(void)
{
    return ieee802154_pib_get_cca_mode();
}

esp_err_t esp_ieee802154_set_cca_mode(esp_ieee802154_cca_mode_t cca_mode)
{
    ieee802154_pib_set_cca_mode(cca_mode);
    return ESP_OK;
}

bool esp_ieee802154_get_auto_ack_tx(void)
{
    return ieee802154_pib_get_auto_ack_tx();
}

esp_err_t esp_ieee802154_set_auto_ack_tx(bool enable)
{
    ieee802154_pib_set_auto_ack_tx(enable);
    return ESP_OK;
}

bool esp_ieee802154_get_auto_ack_rx(void)
{
    return ieee802154_pib_get_auto_ack_rx();
}

esp_err_t esp_ieee802154_set_auto_ack_rx(bool enable)
{
    ieee802154_pib_set_auto_ack_rx(enable);
    return ESP_OK;
}

bool esp_ieee802154_get_coordinator(void)
{
    return esp_ieee802154_mux_get_coordinator(ESP_IEEE802154_MUX_ZB);
}

esp_err_t esp_ieee802154_set_coordinator(bool enable)
{
    return esp_ieee802154_mux_set_coordinator(ESP_IEEE802154_MUX_ZB, enable);
}

#if CONFIG_IEEE802154_MULTI_PAN_ENABLE

uint16_t esp_ieee802154_get_multipan_panid(esp_ieee802154_multipan_index_t index)
{
    assert(index < CONFIG_IEEE802154_INTERFACE_NUM);
    return ieee802154_ll_get_multipan_panid(index);
}

esp_err_t esp_ieee802154_set_multipan_panid(esp_ieee802154_multipan_index_t index, uint16_t panid)
{
    assert(index < CONFIG_IEEE802154_INTERFACE_NUM);
    ieee802154_ll_set_multipan_panid(index, panid);
    return ESP_OK;
}

uint16_t esp_ieee802154_get_multipan_short_address(esp_ieee802154_multipan_index_t index)
{
    assert(index < CONFIG_IEEE802154_INTERFACE_NUM);
    return ieee802154_ll_get_multipan_short_addr(index);
}

esp_err_t esp_ieee802154_set_multipan_short_address(esp_ieee802154_multipan_index_t index, uint16_t short_address)
{
    assert(index < CONFIG_IEEE802154_INTERFACE_NUM);
    ieee802154_ll_set_multipan_short_addr(index, short_address);
    return ESP_OK;
}

esp_err_t esp_ieee802154_get_multipan_extended_address(esp_ieee802154_multipan_index_t index, uint8_t *ext_addr)
{
    assert(index < CONFIG_IEEE802154_INTERFACE_NUM);
    assert(ext_addr != NULL);
    ieee802154_ll_get_multipan_ext_addr(index, ext_addr);
    return ESP_OK;
}

esp_err_t esp_ieee802154_set_multipan_extended_address(esp_ieee802154_multipan_index_t index, const uint8_t *ext_addr)
{
    assert(index < CONFIG_IEEE802154_INTERFACE_NUM);
    assert(ext_addr != NULL);
    ieee802154_ll_set_multipan_ext_addr(index, ext_addr);
    return ESP_OK;
}

uint8_t esp_ieee802154_get_multipan_enable(void)
{
    return ieee802154_ll_get_multipan_enable_mask();
}

esp_err_t esp_ieee802154_set_multipan_enable(uint8_t mask)
{
    assert(mask < (1 << CONFIG_IEEE802154_INTERFACE_NUM));
    ieee802154_ll_set_multipan_enable_mask(mask);
    return ESP_OK;
}

esp_ieee802154_pending_mode_t esp_ieee802154_multipan_get_pending_mode(esp_ieee802154_multipan_index_t index)
{
    assert(index < CONFIG_IEEE802154_INTERFACE_NUM);
    return ieee802154_pib_get_pending_mode(index);
}

esp_err_t esp_ieee802154_multipan_set_pending_mode(esp_ieee802154_multipan_index_t inf_index, esp_ieee802154_pending_mode_t pending_mode)
{
    assert(inf_index < CONFIG_IEEE802154_INTERFACE_NUM);
    ieee802154_pib_set_pending_mode(inf_index, pending_mode);
    return ESP_OK;
}

esp_err_t esp_ieee802154_multipan_add_pending_addr(esp_ieee802154_multipan_index_t inf_index, const uint8_t *addr, bool is_short)
{
    assert(inf_index < CONFIG_IEEE802154_INTERFACE_NUM);
    return ieee802154_add_pending_addr(inf_index, addr, is_short);
}

esp_err_t esp_ieee802154_multipan_clear_pending_addr(esp_ieee802154_multipan_index_t inf_index, const uint8_t *addr, bool is_short)
{
    assert(inf_index < CONFIG_IEEE802154_INTERFACE_NUM);
    return ieee802154_clear_pending_addr(inf_index, addr, is_short);
}

esp_err_t esp_ieee802154_multipan_reset_pending_table(esp_ieee802154_multipan_index_t inf_index, bool is_short)
{
    assert(inf_index < CONFIG_IEEE802154_INTERFACE_NUM);
    ieee802154_reset_pending_table(inf_index, is_short);
    return ESP_OK;
}

#endif // CONFIG_IEEE802154_MULTI_PAN_ENABLE

esp_err_t esp_ieee802154_set_ack_timeout(uint32_t timeout)
{
    uint32_t target_reg_value = (timeout + 15) / 16;
    if ((timeout % 16) != 0) {
        ESP_LOGW(IEEE802154_TAG, "Ack timeout should be a multiple of 16, input %" PRIu32 ", will be replaced by %" PRIu32,
                 timeout, target_reg_value * 16);
    }
    ieee802154_ll_set_ack_timeout(target_reg_value);
    return ESP_OK;
}

uint32_t esp_ieee802154_get_ack_timeout(void)
{
    return ieee802154_ll_get_ack_timeout() * 16;
}

uint16_t esp_ieee802154_get_panid(void)
{
    return esp_ieee802154_mux_get_panid(ESP_IEEE802154_MUX_ZB);
}

esp_err_t esp_ieee802154_set_panid(uint16_t panid)
{
    return esp_ieee802154_mux_set_panid(ESP_IEEE802154_MUX_ZB, panid);
}

uint16_t esp_ieee802154_get_short_address(void)
{
    return esp_ieee802154_mux_get_short_address(ESP_IEEE802154_MUX_ZB);
}

esp_err_t esp_ieee802154_set_short_address(uint16_t short_address)
{
    return esp_ieee802154_mux_set_short_address(ESP_IEEE802154_MUX_ZB, short_address);
}

esp_err_t esp_ieee802154_get_extended_address(uint8_t *ext_addr)
{
    return esp_ieee802154_mux_get_extended_address(ESP_IEEE802154_MUX_ZB, ext_addr);
}

esp_err_t esp_ieee802154_set_extended_address(const uint8_t *ext_addr)
{
    return esp_ieee802154_mux_set_extended_address(ESP_IEEE802154_MUX_ZB, ext_addr);
}

esp_ieee802154_pending_mode_t esp_ieee802154_get_pending_mode(void)
{
    return esp_ieee802154_mux_get_pending_mode(ESP_IEEE802154_MUX_ZB);
}

esp_err_t esp_ieee802154_set_pending_mode(esp_ieee802154_pending_mode_t pending_mode)
{
    return esp_ieee802154_mux_set_pending_mode(ESP_IEEE802154_MUX_ZB, pending_mode);
}

esp_err_t esp_ieee802154_set_rx_when_idle(bool enable)
{
    return esp_ieee802154_mux_set_rx_when_idle(ESP_IEEE802154_MUX_ZB, enable);
}

bool esp_ieee802154_get_rx_when_idle(void)
{
    return esp_ieee802154_mux_get_rx_when_idle(ESP_IEEE802154_MUX_ZB);
}

esp_err_t esp_ieee802154_transmit(const uint8_t *frame, bool cca)
{
    return esp_ieee802154_mux_transmit(ESP_IEEE802154_MUX_ZB, frame, cca);
}

esp_err_t esp_ieee802154_transmit_at(const uint8_t *frame, bool cca, uint32_t time)
{
    return esp_ieee802154_mux_transmit_at(ESP_IEEE802154_MUX_ZB, frame, cca, time);
}

esp_err_t esp_ieee802154_sleep(void)
{
    return esp_ieee802154_mux_sleep(ESP_IEEE802154_MUX_ZB);
}

esp_err_t esp_ieee802154_receive(void)
{
    return esp_ieee802154_mux_receive(ESP_IEEE802154_MUX_ZB);
}

esp_err_t esp_ieee802154_receive_at(uint32_t time, uint32_t duration)
{
    return esp_ieee802154_mux_receive_at(ESP_IEEE802154_MUX_ZB, time, duration);
}

esp_err_t esp_ieee802154_energy_detect(uint32_t duration)
{
    return esp_ieee802154_mux_energy_detect(ESP_IEEE802154_MUX_ZB, duration);
}

esp_err_t esp_ieee802154_cca(void)
{
    return ieee802154_cca();
}

esp_ieee802154_state_t esp_ieee802154_get_state(void)
{
    return esp_ieee802154_mux_get_state(ESP_IEEE802154_MUX_ZB);
}

esp_err_t esp_ieee802154_set_transmit_security(uint8_t *frame, uint8_t *key, uint8_t *addr)
{
    return esp_ieee802154_mux_set_transmit_security(ESP_IEEE802154_MUX_ZB, frame, key, addr);
}

esp_err_t esp_ieee802154_add_pending_addr(const uint8_t *addr, bool is_short)
{
    return esp_ieee802154_mux_add_pending_addr(ESP_IEEE802154_MUX_ZB, addr, is_short);
}

esp_err_t esp_ieee802154_clear_pending_addr(const uint8_t *addr, bool is_short)
{
    return esp_ieee802154_mux_clear_pending_addr(ESP_IEEE802154_MUX_ZB, addr, is_short);
}

esp_err_t esp_ieee802154_reset_pending_table(bool is_short)
{
    return esp_ieee802154_mux_reset_pending_table(ESP_IEEE802154_MUX_ZB, is_short);
}

int8_t esp_ieee802154_get_recent_rssi(void)
{
    return ieee802154_get_recent_rssi();
}

uint8_t esp_ieee802154_get_recent_lqi(void)
{
    return ieee802154_get_recent_lqi();
}

esp_err_t esp_ieee802154_receive_handle_done(const uint8_t *frame)
{
    return esp_ieee802154_mux_receive_handle_done(ESP_IEEE802154_MUX_ZB, frame);
}

__attribute__((weak)) void esp_ieee802154_receive_done(uint8_t *data, esp_ieee802154_frame_info_t *frame_info)
{
}

__attribute__((weak)) void esp_ieee802154_receive_sfd_done(void)
{
}

__attribute__((weak)) void esp_ieee802154_receive_failed(uint16_t error)
{
}

__attribute__((weak)) void esp_ieee802154_transmit_done(const uint8_t *frame, const uint8_t *ack,
                                                        esp_ieee802154_frame_info_t *ack_frame_info)
{
}

__attribute__((weak)) void esp_ieee802154_transmit_failed(const uint8_t *frame, esp_ieee802154_tx_error_t error)
{
}

__attribute__((weak)) void esp_ieee802154_transmit_sfd_done(uint8_t *frame)
{
}

__attribute__((weak)) void esp_ieee802154_cca_done(bool channel_free)
{
}

__attribute__((weak)) void esp_ieee802154_energy_detect_done(int8_t power)
{
}

__attribute__((weak)) void esp_ieee802154_ed_failed(uint16_t error)
{
    ieee802154_mux_isr_ed_failed(error);
}

__attribute__((weak)) void esp_ieee802154_receive_at_done(void)
{
}

__attribute__((weak)) esp_err_t esp_ieee802154_enh_ack_generator(uint8_t *frame,
                                                                 esp_ieee802154_frame_info_t *frame_info,
                                                                 uint8_t *enhack_frame)
{
    ESP_EARLY_LOGE(IEEE802154_TAG, "Not implemented for the enh-ack generating handler");
    return ESP_FAIL;
}

#if CONFIG_IEEE802154_TXRX_STATISTIC
void esp_ieee802154_txrx_statistic_clear(void)
{
    ieee802154_txrx_statistic_clear();
}

void esp_ieee802154_txrx_statistic_print(void)
{
    ieee802154_txrx_statistic_print();
}
#endif // CONFIG_IEEE802154_TXRX_STATISTIC

#if CONFIG_IEEE802154_RX_BUFFER_STATISTIC
void esp_ieee802154_rx_buffer_statistic_clear(void)
{
    ieee802154_rx_buffer_statistic_clear();
}

void esp_ieee802154_rx_buffer_statistic_print(void)
{
    ieee802154_rx_buffer_statistic_print();
}
#endif // CONFIG_IEEE802154_RX_BUFFER_STATISTIC

#if CONFIG_IEEE802154_RECORD
void esp_ieee802154_record_print(void)
{
    ieee802154_record_print();
}
#endif // CONFIG_IEEE802154_RECORD

#if !CONFIG_IEEE802154_TEST && (CONFIG_ESP_COEX_SW_COEXIST_ENABLE || CONFIG_EXTERNAL_COEX_ENABLE)
void esp_ieee802154_set_coex_config(esp_ieee802154_coex_config_t config)
{
    ieee802154_set_coex_config(config);
}

esp_ieee802154_coex_config_t esp_ieee802154_get_coex_config(void)
{
    return ieee802154_get_coex_config();
}
#endif
