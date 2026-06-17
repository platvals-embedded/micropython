include(boards/mpconfigboard_esp32c5_common.cmake)

# Quad PSRAM (R8 = 8MiB) is enabled by the common cmake (sdkconfig.spiram_quad).
# This board only adds the 8MiB flash (N8) size + partition table on top.
list(APPEND SDKCONFIG_DEFAULTS
    boards/sdkconfig.flash_qio_80m
    boards/ESP32_C5_WROOM_1_N8R8/sdkconfig.board
)
