idf_build_get_property(target IDF_TARGET)

if(${target} STREQUAL "linux")
    return() # This component is not supported by the POSIX/Linux simulator
endif()

set(IDF_I154_DIR "$ENV{IDF_PATH}/components/ieee802154")

set(srcs "")
set(include "include" "${IDF_I154_DIR}/include")
set(private_include "")

if(CONFIG_IEEE802154_ENABLED)
    list(APPEND srcs
        "${IDF_I154_DIR}/driver/esp_ieee802154_ack.c"
        "${IDF_I154_DIR}/driver/esp_ieee802154_dev.c"
        "${IDF_I154_DIR}/driver/esp_ieee802154_frame.c"
        "${IDF_I154_DIR}/driver/esp_ieee802154_pib.c"
        "${IDF_I154_DIR}/driver/esp_ieee802154_util.c"
        "${IDF_I154_DIR}/driver/esp_ieee802154_sec.c"
        "${IDF_I154_DIR}/driver/esp_ieee802154_timer.c")

    if(CONFIG_IEEE802154_RADIO_MUX)
        list(APPEND srcs
            "esp_ieee802154.c"
            "esp_ieee802154_event.c"
            "esp_ieee802154_mux.c")
    else()
        list(APPEND srcs
            "${IDF_I154_DIR}/esp_ieee802154.c"
            "${IDF_I154_DIR}/driver/esp_ieee802154_event.c")
    endif()

    list(APPEND private_include "${IDF_I154_DIR}/private_include")

    if(CONFIG_IEEE802154_TEST)
        list(REMOVE_ITEM private_include "${IDF_I154_DIR}/private_include")
        list(APPEND include "${IDF_I154_DIR}/private_include")
    endif()
endif()

if(CONFIG_IEEE802154_DEBUG)
    list(APPEND srcs "${IDF_I154_DIR}/driver/esp_ieee802154_debug.c")
endif()

idf_component_register(
    SRCS "${srcs}"
    INCLUDE_DIRS "${include}"
    PRIV_INCLUDE_DIRS "${private_include}"
    LDFRAGMENTS linker.lf
    REQUIRES esp_coex
    PRIV_REQUIRES esp_phy esp_timer soc hal esp_pm esp_hal_ieee802154 freertos
)
