/* SPDX-License-Identifier: MIT */

#pragma once

#include <stdint.h>

/* The battery level the keyscanner last reported, in percent. */
void sonsei_battery_level_set(uint8_t percent);

/* Writes Dygma's bootloader request and resets; returns only on failure. */
int sonsei_enter_bootloader(void);
