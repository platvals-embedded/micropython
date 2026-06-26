# USER_C_MODULE: uhci (UART DMA). 빌드:
#   idf.py -D MICROPY_BOARD=ESP32_C5_WROOM_1_N8R8 \
#          -D USER_C_MODULES=<abs>/micropython/ports/esp32/usercmod/uhci/micropython.cmake build
# driver/uhci.h 는 IDF esp_driver_uart 컴포넌트(미파이 esp32 빌드에 포함)에서 온다.
add_library(usermod_uhci INTERFACE)

target_sources(usermod_uhci INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/uhci.c
)
target_include_directories(usermod_uhci INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
)

target_link_libraries(usermod INTERFACE usermod_uhci)
