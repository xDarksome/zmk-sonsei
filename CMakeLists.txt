# SPDX-License-Identifier: MIT

if(CONFIG_SONSEI_BOOTLOADER_TOUCH)
  target_sources(app PRIVATE src/sonsei_bootloader.c)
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
