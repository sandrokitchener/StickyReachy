# ESP32-S3: 2 hub interrupt pipes + 3 CDC pipes + 1 UVC stream.
# Reserve channels for data streams. Control transfers only need a channel
# from the first enqueue through the final dequeue, not while EP0 is idle.
set(hcd "${usb_dir}/hcd_dwc.c")
file(SHA256 "${hcd}" digest)
if(NOT digest STREQUAL "5f8700d6e1cfcc50d5b3d12dc65b9f59d5469ab11778096425f51d5dd1c29a3d")
    message(FATAL_ERROR "Review ESP-IDF DWC pipe lifecycle before enabling paired USB")
endif()
file(READ "${hcd}" source)
function(hcd_edit before after)
    string(REPLACE "${before}" "${after}" patched "${source}")
    if(patched STREQUAL source)
        message(FATAL_ERROR "DWC patch context missing: ${before}")
    endif()
    set(source "${patched}" PARENT_SCOPE)
endfunction()
hcd_edit("    usb_dwc_hal_chan_t *chan_obj;" "    usb_dwc_hal_chan_t *chan_obj;\n    bool channel_bound;")
# Port reset, address and MPS updates keep the software characteristics current.
hcd_edit("usb_dwc_hal_chan_set_ep_char(port->hal, pipe->chan_obj, &pipe->ep_char);"
         "if (pipe->channel_bound) usb_dwc_hal_chan_set_ep_char(port->hal, pipe->chan_obj, &pipe->ep_char);")
hcd_edit("usb_dwc_hal_chan_set_ep_char(pipe->port->hal, pipe->chan_obj, &pipe->ep_char);"
         "if (pipe->channel_bound) usb_dwc_hal_chan_set_ep_char(pipe->port->hal, pipe->chan_obj, &pipe->ep_char);")
hcd_edit("bool chan_allocated = usb_dwc_hal_chan_alloc(port->hal, pipe->chan_obj, (void *) pipe);"
         "pipe->channel_bound = !is_default && usb_dwc_hal_chan_alloc(port->hal, pipe->chan_obj, (void *) pipe);\n    bool chan_allocated = is_default || pipe->channel_bound;")
hcd_edit("    usb_dwc_hal_chan_free(pipe->port->hal, pipe->chan_obj);"
         "    if (pipe->channel_bound) usb_dwc_hal_chan_free(pipe->port->hal, pipe->chan_obj);")
hcd_edit("    if (pipe->port->flags.conn_dev_ena // Skip halting"
         "    if (!pipe->channel_bound) { pipe->state = HCD_PIPE_STATE_HALTED; return ESP_OK; }\n    if (pipe->port->flags.conn_dev_ena // Skip halting")
# Both changes run under HCD_ENTER_CRITICAL. Fail before touching the URB
# when the two remaining channels are already handling control transfers.
hcd_edit("    urb->hcd_ptr = (void *)pipe;" [=[
    if (!pipe->channel_bound) {
        HCD_CHECK_FROM_CRIT(usb_dwc_hal_chan_alloc(pipe->port->hal, pipe->chan_obj, pipe),
                            ESP_ERR_NOT_SUPPORTED);
        pipe->channel_bound = true;
        usb_dwc_hal_chan_set_ep_char(pipe->port->hal, pipe->chan_obj, &pipe->ep_char);
    }
    urb->hcd_ptr = (void *)pipe;]=])
hcd_edit("            pipe->cs_flags.has_urb = 0;" [=[
            pipe->cs_flags.has_urb = 0;
            if (pipe->ep_char.type == USB_DWC_XFER_TYPE_CTRL && pipe->channel_bound) {
                assert(!pipe->multi_buffer_control.buffer_is_executing);
                usb_dwc_hal_chan_free(pipe->port->hal, pipe->chan_obj);
                pipe->channel_bound = false;
            }]=])
# A missed attach or failed initial reset can leave an empty port with no
# pending events. Reuse the IDF recovery sequence, with stronger preconditions
# for a retry. The check and the reset must share the driver's critical section.
hcd_edit("esp_err_t hcd_port_recover(hcd_port_handle_t port_hdl)" [=[
static esp_err_t recover_port(hcd_port_handle_t port_hdl, bool retry)]=])
hcd_edit("port->initialized && port->state == HCD_PORT_STATE_RECOVERY" [=[port->initialized &&
                        (retry ? ((port->state == HCD_PORT_STATE_DISCONNECTED ||
                                   port->state == HCD_PORT_STATE_DISABLED) &&
                                  port->last_event != HCD_PORT_EVENT_OVERCURRENT &&
                                  port->hal->channels.num_allocated == 0)
                               : port->state == HCD_PORT_STATE_RECOVERY)]=])
hcd_edit("void *hcd_port_get_context(hcd_port_handle_t port_hdl)" [=[
esp_err_t hcd_port_recover(hcd_port_handle_t port_hdl)
{
    return recover_port(port_hdl, false);
}

bool stick_root_connected(void)
{
    HCD_ENTER_CRITICAL();
    bool connected = usb_dwc_hal_port_check_if_connected(s_hcd_obj->port_obj->hal);
    HCD_EXIT_CRITICAL();
    return connected;
}

// Called only by the single USB library event task, after draining events.
// The library stays installed and the hub remains logically powered.
esp_err_t stick_retry_empty_port(void)
{
    port_t *port = s_hcd_obj->port_obj;
    esp_err_t err = recover_port((hcd_port_handle_t)port, true);
    if (err != ESP_OK) return err;
    return hcd_port_command((hcd_port_handle_t)port, HCD_PORT_CMD_POWER_ON);
}

void *hcd_port_get_context(hcd_port_handle_t port_hdl)]=])

# Keep initial attachment unchanged. Use 110 ms on empty-bus recovery.
hcd_edit("static bool _port_debounce(port_t *port)\n{" "static unsigned stick_debounce_ms = DEBOUNCE_DELAY_MS;\nstatic bool _port_debounce(port_t *port)\n{")
hcd_edit("vTaskDelay(pdMS_TO_TICKS(DEBOUNCE_DELAY_MS));" "vTaskDelay(pdMS_TO_TICKS(stick_debounce_ms));")
hcd_edit("    port->state = HCD_PORT_STATE_NOT_POWERED;\n    port->last_event = HCD_PORT_EVENT_NONE;" "    if (retry) stick_debounce_ms = 110;\n    port->state = HCD_PORT_STATE_NOT_POWERED;\n    port->last_event = HCD_PORT_EVENT_NONE;")
set(local_hcd "${CMAKE_BINARY_DIR}/stick_hcd_dwc.c")
file(WRITE "${local_hcd}" "${source}")
get_target_property(sources ${usb_target} SOURCES)
if(NOT hcd IN_LIST sources)
    message(FATAL_ERROR "Unexpected ESP-IDF USB source layout")
endif()
list(REMOVE_ITEM sources "${hcd}")
set_property(TARGET ${usb_target} PROPERTY SOURCES ${sources} "${local_hcd}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${hcd}")
