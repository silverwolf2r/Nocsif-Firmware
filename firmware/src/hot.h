/*
 * hot.h — keep a speed-critical function at -O2 inside a file that is built for size.
 *
 * The cold files (NOCSIF_COLD_SRCS in src/CMakeLists.txt) are compiled with -Os to keep firmware.bin well
 * inside its 4 MB slot. A few of them hold a per-pixel, per-packet or per-frame loop: put NOCSIF_HOT in front
 * of that function, and of any static helper it calls per pixel (GCC does not inline an -Os helper into an
 * -O2 function when the helper would have to grow). Leave everything else alone.
 */
#pragma once

#define NOCSIF_HOT __attribute__((optimize("O2")))
