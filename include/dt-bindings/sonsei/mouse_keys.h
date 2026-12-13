/*
 * SPDX-License-Identifier: MIT
 */

#pragma once

/*
 * Parameter of a dygma,behavior-mouse-keys binding: a direction (two for a
 * diagonal, when moving) plus flags, or a modifier: MK_MOD, MK_SLOW or
 * MK_FAST (with MK_LOCK to toggle it). Slow and fast together cancel out.
 */
#define MK_UP 0x01
#define MK_DOWN 0x02
#define MK_LEFT 0x04
#define MK_RIGHT 0x08
#define MK_WHEEL 0x10 /* scroll instead of move */
#define MK_MOD 0x40   /* no direction: the speed modifier, see mod-percent */
#define MK_ALT 0x80   /* use the -alt speeds */
#define MK_SLOW 0x100 /* no direction: while held, speed-slow and wheel-steps-slow */
#define MK_FAST 0x200 /* no direction: while held, speed-fast and wheel-steps-fast */
#define MK_LOCK 0x400 /* with MK_SLOW or MK_FAST: toggle it on until the next toggle */

/* Diagonals: moving keys may combine two directions. */
#define MK_UP_LEFT (MK_UP | MK_LEFT)
#define MK_UP_RIGHT (MK_UP | MK_RIGHT)
#define MK_DOWN_LEFT (MK_DOWN | MK_LEFT)
#define MK_DOWN_RIGHT (MK_DOWN | MK_RIGHT)

#define MK_SCRL_UP (MK_WHEEL | MK_UP)
#define MK_SCRL_DOWN (MK_WHEEL | MK_DOWN)
#define MK_SCRL_LEFT (MK_WHEEL | MK_LEFT)
#define MK_SCRL_RIGHT (MK_WHEEL | MK_RIGHT)
