# ESP-IDF 5.5.0 enum_cancel() releases the enumeration lock and closes the
# device when the descriptor filter rejects it. set_next_stage() then sees
# CANCEL as already handled and goes straight to IDLE. Run the normal cancel
# stage once to notify the owning port and let USBH reclaim the default pipe.
file(READ "${usb_enum}" source)
string(SHA256 checksum "${source}")
if(NOT checksum STREQUAL "94bbc3ca1f89611fbd332bbe3883e06ff1e25650875802ba36238b290ad74932")
    message(FATAL_ERROR "Review USB filter cleanup against this SDK before building (expected ESP-IDF 5.5.0)")
endif()
string(REPLACE "res = select_active_configuration();" [=[res = select_active_configuration();
        if (p_enum_driver->single_thread.stage == ENUM_STAGE_CANCEL) {
            res = stage_cancel();
        }]=] patched "${source}")
file(WRITE "${local_enum}" "${patched}")
