cmake_minimum_required(VERSION 3.16)
set(COMPONENTS main __pio_env)
# Only the IPv4, station-only relay. Keep AP builds and bench tools independent.
if(SDKCONFIG MATCHES "sdkconfig[.]relay-(lan-motion(-check)?|paired)$")
    set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;cmake/lan-motion.defaults")
endif()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(reachy_sticks3)

# Only this build uses the corrected ESP-IDF enumerator. Keep the SDK intact.
idf_component_get_property(usb_target usb COMPONENT_LIB)
idf_component_get_property(usb_dir usb COMPONENT_DIR)
set(usb_enum "${usb_dir}/enum.c")
set(local_enum "${CMAKE_BINARY_DIR}/stick_usb_enum.c")
include(cmake/usb_enum_cleanup.cmake)
get_target_property(usb_sources ${usb_target} SOURCES)
if(NOT usb_enum IN_LIST usb_sources)
    message(FATAL_ERROR "Unexpected ESP-IDF USB component layout")
endif()
list(REMOVE_ITEM usb_sources "${usb_enum}")
set_property(TARGET ${usb_target} PROPERTY SOURCES ${usb_sources} "${local_enum}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${usb_enum}")

# Keep the managed CDC component unmodified as well.
idf_component_get_property(cdc_target espressif__usb_host_cdc_acm COMPONENT_LIB)
idf_component_get_property(cdc_dir espressif__usb_host_cdc_acm COMPONENT_DIR)
set(cdc_host "${cdc_dir}/cdc_acm_host.c")
set(local_cdc "${CMAKE_BINARY_DIR}/stick_cdc_host.c")
include(cmake/cdc_claim_order.cmake)
get_target_property(cdc_sources ${cdc_target} SOURCES)
if(NOT cdc_host IN_LIST cdc_sources)
    message(FATAL_ERROR "Unexpected CDC component layout")
endif()
list(REMOVE_ITEM cdc_sources "${cdc_host}")
set_property(TARGET ${cdc_target} PROPERTY SOURCES ${cdc_sources} "${local_cdc}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${cdc_host}")


