/* ISR event bridge from ESP-IDF's stock esp_ieee802154_dev.c into the
 * Multi-PAN Radio Multiplexer (esp_ieee802154_mux.c).
 *
 * Compiled ONLY when CONFIG_IEEE802154_RADIO_MUX=y. */

#include "esp_ieee802154_event.h"
#include "esp_ieee802154_mux.h"

esp_err_t ieee802154_event_callback_list_register(esp_ieee802154_event_cb_list_t cb_list)
{
    return esp_ieee802154_mux_register_cb(ESP_IEEE802154_MUX_ZB, cb_list);
}

esp_err_t ieee802154_event_callback_list_unregister(void)
{
    return esp_ieee802154_mux_unregister_cb(ESP_IEEE802154_MUX_ZB);
}

void ieee802154_inner_receive_done(uint8_t *data, esp_ieee802154_frame_info_t *frame_info)
{
    ieee802154_mux_isr_receive_done(data, frame_info);
}

void ieee802154_inner_receive_sfd_done(void)
{
    ieee802154_mux_isr_receive_sfd_done();
}

void ieee802154_inner_transmit_done(const uint8_t *frame, const uint8_t *ack,
                                    esp_ieee802154_frame_info_t *ack_frame_info)
{
    ieee802154_mux_isr_transmit_done(frame, ack, ack_frame_info);
}

void ieee802154_inner_transmit_failed(const uint8_t *frame, esp_ieee802154_tx_error_t error)
{
    ieee802154_mux_isr_transmit_failed(frame, error);
}

void ieee802154_inner_transmit_sfd_done(uint8_t *frame)
{
    ieee802154_mux_isr_transmit_sfd_done(frame);
}

void ieee802154_inner_energy_detect_done(int8_t power)
{
    ieee802154_mux_isr_energy_detect_done(power);
}

esp_err_t ieee802154_inner_enh_ack_generator(uint8_t *frame, esp_ieee802154_frame_info_t *frame_info,
                                             uint8_t *enhack_frame)
{
    return ieee802154_mux_isr_enh_ack_generator(frame, frame_info, enhack_frame);
}
