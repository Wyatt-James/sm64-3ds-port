#pragma once

/*
 * This file contains the usual libctru includes with type redefinition guards.
 * All 3DS includes must be done inside of an equivalent define/undef block
 * to avoid type redefinition issues.
 */

// WYATT_TODO move to makefile? Eh probably fine
#define GPUCMD_DISABLE_BOUNDS_CHECKS
#define GPUCMD_INLINE_THRESH 6
#define GPUCMD_ASSUME_WRITES_ALIGNED
// GPUCMD_ENABLE_ZERO_PADDING Disabled because it's slow

#define u64 __3ds_u64
#define s64 __3ds_s64
#define u32 __3ds_u32
#define vu32 __3ds_vu32
#define vs32 __3ds_vs32
#define s32 __3ds_s32
#define u16 __3ds_u16
#define s16 __3ds_s16
#define u8 __3ds_u8
#define s8 __3ds_s8
#include <3ds.h>
#undef u64
#undef s64
#undef u32
#undef vu32
#undef vs32
#undef s32
#undef u16
#undef s16
#undef u8
#undef s8
