# SPDX-License-Identifier: MIT

if(CONFIG_SONSEI_BOOT_REQUEST)
  target_sources(app PRIVATE src/sonsei_boot_request.c)
endif()

if(CONFIG_SONSEI_BOOTLOADER_TOUCH)
  target_sources(app PRIVATE src/sonsei_bootloader.c)
endif()

if(CONFIG_DYGMA_BEHAVIOR_BOOTLOADER)
  target_sources(app PRIVATE src/behaviors/behavior_bootloader.c)
endif()

if(CONFIG_KSCAN_DYGMA_SONSEI)
  target_sources(app PRIVATE drivers/kscan/kscan_sonsei.c)
endif()

if(CONFIG_SONSEI_BATTERY)
  target_sources(app PRIVATE drivers/sensor/sonsei_battery.c)
endif()

if(CONFIG_SONSEI_SLIDE_SWITCH)
  target_sources(app PRIVATE src/sonsei_slide_switch.c)
endif()

zephyr_include_directories(include)

if(CONFIG_DYGMA_BEHAVIOR_MOUSE_KEYS)
  target_sources(app PRIVATE src/behaviors/behavior_mouse_keys.c)
endif()

if(CONFIG_DYGMA_BEHAVIOR_TAP_IF_ALONE)
  target_sources(app PRIVATE src/behaviors/behavior_tap_if_alone.c)
endif()

# The mouse keys watch the host's HID resolution multipliers report.
if(CONFIG_DYGMA_BEHAVIOR_MOUSE_KEYS AND CONFIG_ZMK_POINTING_SMOOTH_SCROLLING)
  zephyr_ld_options(-Wl,--wrap=zmk_pointing_resolution_multipliers_process_report)
endif()

if(CONFIG_SONSEI_ENDPOINT_LAYERS)
  target_sources(app PRIVATE src/sonsei_endpoint_layers.c)
endif()
