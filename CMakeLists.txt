# SPDX-License-Identifier: MIT

if(CONFIG_SONSEI_BOOTLOADER_TOUCH)
  target_sources(app PRIVATE src/sonsei_bootloader.c)
endif()
