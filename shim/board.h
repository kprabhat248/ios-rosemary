#pragma once
/*
 * Board selection: exactly one of the two headers below, chosen at compile
 * time by boards (build.sh BOARD=...). Everything the shim hardcodes about
 * *where* hardware lives lives in one of them; .c files stay board-neutral
 * and reference the GICD_/FB_/UFS_/... macros only.
 */
#if defined(BOARD_ROSEMARY)
#include "board/rosemary.h"
#else
#include "board/sweet.h"
#endif
