set(sources
    "main.c"
    "espnow_rx.c"
    "arbiter.c"
    "arbiter_core.c"
    "registry.c"
    "nvs_store.c"
)

# Диагностическая сборка без HID (CONFIG_RECEIVER_ENABLE_HID=n) не тянет TinyUSB:
# hid_keyboard.c исключается из сборки, а USB остаётся консоли USB-Serial/JTAG.
if(CONFIG_RECEIVER_ENABLE_HID)
    list(APPEND sources "hid_keyboard.c")
endif()

idf_component_register(
    SRCS
        ${sources}
    INCLUDE_DIRS
        "."
        "${CMAKE_CURRENT_LIST_DIR}/../../shared"
    PRIV_REQUIRES
        esp_event
        esp_netif
        esp_timer
        esp_wifi
        nvs_flash
)
