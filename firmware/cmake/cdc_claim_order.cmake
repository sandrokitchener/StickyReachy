# CDC 2.4.1 starts a bulk IN transfer before it claims the notification
# interface. A failed second claim then cannot release the busy data interface.
# Move that poll below the claims so both failure paths have no in-flight URBs.
file(READ "${cdc_host}" source)
string(SHA256 checksum "${source}")
if(NOT checksum STREQUAL "5fab31bbbee71923cd352bf851089fd009b9dd91214da1dac7b92387c8a270d0")
    message(FATAL_ERROR "Review USB start order against this CDC driver before building (expected 2.4.1)")
endif()
set(bulk_poll [=[    if (cdc_dev->data.in_xfer) {
        ESP_LOGD(TAG, "Submitting poll for BULK IN transfer");
        ESP_ERROR_CHECK(cdc_acm_submit_poll(cdc_dev->data.in_xfer, &cdc_dev->data.in_polling, "BULK IN"));
    }
]=])
# The resume routine also submits bulk IN. Match only the startup call.
set(before_claim "    // If notification are supported, claim its interface and start polling its IN endpoint")
string(REPLACE "${bulk_poll}\n${before_claim}" "${before_claim}" patched "${source}")
if(patched STREQUAL source)
    message(FATAL_ERROR "Failed to locate pre-claim CDC poll")
endif()
set(after_claims "    // Everything OK, add the device into list and return")
string(REPLACE "${after_claims}" "${bulk_poll}\n${after_claims}" reordered "${patched}")
if(reordered STREQUAL patched)
    message(FATAL_ERROR "Failed to locate post-claim CDC insertion point")
endif()
file(WRITE "${local_cdc}" "${reordered}")
