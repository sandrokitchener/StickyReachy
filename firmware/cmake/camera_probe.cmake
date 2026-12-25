# Patch only the build-tree copy. Keep Espressif's enumeration, interface
# selection, transfer checks, retries, URBs and frame assembly intact.
idf_component_get_property(uvc_target espressif__usb_host_uvc COMPONENT_LIB)
idf_component_get_property(uvc_dir espressif__usb_host_uvc COMPONENT_DIR)
set(uvc_host "${uvc_dir}/uvc_host.c")
file(READ "${uvc_host}" source)
string(SHA256 digest "${source}")
if(NOT digest STREQUAL "b2e4d8b249b3b49b7c8816ae3b240b97aa0ebb2ce65af7b22530b0cb9f4e0bea")
    message(FATAL_ERROR "Review camera negotiation against usb_host_uvc before building (expected 2.6.1)")
endif()
function(uvc_edit before after)
    string(REPLACE "${before}" "${after}" patched "${source}")
    if(patched STREQUAL source)
        message(FATAL_ERROR "Missing usb_host_uvc patch context: ${before}")
    endif()
    set(source "${patched}" PARENT_SCOPE)
endfunction()

# Record the actual EP0 payload after completion, before the driver's existing
# exact-length check. Leave its public function and every other caller alone.
uvc_edit([=[static const char *TAG = "uvc";]=] [=[
#include "reachy_uvc.h"
static const char *TAG = "uvc";]=])
uvc_edit([=[esp_err_t uvc_host_usb_ctrl(uvc_host_stream_hdl_t stream_hdl, uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue, uint16_t wIndex, uint16_t wLength, uint8_t *data)]=]
[=[esp_err_t uvc_host_usb_ctrl(uvc_host_stream_hdl_t stream_hdl, uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue, uint16_t wIndex, uint16_t wLength, uint8_t *data)
{
    return camera_control(stream_hdl, bmRequestType, bRequest, wValue, wIndex, wLength, data, NULL);
}

static esp_err_t camera_control(uvc_host_stream_hdl_t stream_hdl, uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue, uint16_t wIndex, uint16_t wLength, uint8_t *data, camera_probe_info_t *receipt)]=])
uvc_edit("        if (status == USB_TRANSFER_STATUS_COMPLETED) {"
[=[        if (receipt) {
            int bytes = p_uvc_host_driver->ctrl_transfer->actual_num_bytes;
            receipt->status = status;
            receipt->received = bytes >= (int)sizeof(usb_setup_packet_t) ? bytes - (int)sizeof(usb_setup_packet_t) : -1;
        }
        if (status == USB_TRANSFER_STATUS_COMPLETED) {]=])
uvc_edit("        uvc_host_stream_control_probe(uvc_stream, &real_format, &vs_result),"
[=[        stream_config->user_ctx == &camera_probe
            ? camera_probe_stream(uvc_stream, &real_format, &vs_result)
            : uvc_host_stream_control_probe(uvc_stream, &real_format, &vs_result),]=])
uvc_edit("        uvc_host_stream_control_commit(stream_hdl, &format),"
[=[        stream_hdl->constant.cb_arg == &camera_probe
            ? camera_commit(stream_hdl)
            : uvc_host_stream_control_commit(stream_hdl, &format),]=])
set(local_uvc "${CMAKE_BINARY_DIR}/stick_uvc_host.c")
file(WRITE "${local_uvc}" "${source}")
get_target_property(uvc_sources ${uvc_target} SOURCES)
if(NOT uvc_host IN_LIST uvc_sources)
    message(FATAL_ERROR "Unexpected usb_host_uvc source layout")
endif()
list(REMOVE_ITEM uvc_sources "${uvc_host}")
set_property(TARGET ${uvc_target} PROPERTY SOURCES ${uvc_sources} "${local_uvc}")
target_include_directories(${uvc_target} PRIVATE "${CMAKE_CURRENT_LIST_DIR}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${uvc_host}")
