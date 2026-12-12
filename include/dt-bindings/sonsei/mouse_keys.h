/*
 * SPDX-License-Identifier: MIT
 */

#pragma once

/* Parameter of a dygma,behavior-mouse-keys binding: one direction, plus flags. */
#define MK_UP 0x01
#define MK_DOWN 0x02
#define MK_LEFT 0x04
#define MK_RIGHT 0x08
#define MK_WHEEL 0x10 /* scroll instead of move */
#define MK_ALT 0x80   /* use the -alt speeds */

#define MK_SCRL_UP (MK_WHEEL | MK_UP)
#define MK_SCRL_DOWN (MK_WHEEL | MK_DOWN)
#define MK_SCRL_LEFT (MK_WHEEL | MK_LEFT)
#define MK_SCRL_RIGHT (MK_WHEEL | MK_RIGHT)
