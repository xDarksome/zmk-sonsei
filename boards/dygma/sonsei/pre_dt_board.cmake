# SPDX-License-Identifier: MIT

# As ZMK's nRF52840 boards: silences the duplicate unit address warnings for
# the power, clock, acl and flash controller nodes.
list(APPEND EXTRA_DTC_FLAGS "-Wno-unique_unit_address_if_enabled")
