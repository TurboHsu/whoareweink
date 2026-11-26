cmake_minimum_required(VERSION 3.16)

set(MOINK_SRCS
    "main.c" "epd_drv.c" "settings.c" "ble_svc.c"
    "ota_web.c" "frame.c" "power.c" "store.c" "carousel.c"
    "calendar.c" "cal_face.c" "cal_font.c" "todo.c")

idf_component_register(
    SRCS ${MOINK_SRCS}
    INCLUDE_DIRS "."
    PRIV_REQUIRES driver nvs_flash bt esp_pm
                  esp_adc esp_hw_support
                  app_update spi_flash esp_partition esp_timer
)

set_property(SOURCE ${MOINK_SRCS} APPEND PROPERTY OBJECT_DEPENDS
             "${CMAKE_CURRENT_SOURCE_DIR}/version.h")
