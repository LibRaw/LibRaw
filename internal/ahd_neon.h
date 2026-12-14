/* -*- C++ -*-
 * Copyright 2019-2026 LibRaw LLC (info@libraw.org)
 *
 LibRaw is free software; you can redistribute it and/or modify
 it under the terms of the one of two licenses as you choose:

1. GNU LESSER GENERAL PUBLIC LICENSE version 2.1
   (See file LICENSE.LGPL provided in LibRaw distribution archive for details).

2. COMMON DEVELOPMENT AND DISTRIBUTION LICENSE (CDDL) Version 1.0
   (See file LICENSE.CDDL provided in LibRaw distribution archive for details).

 */

/* NEON row kernels for ahd_interpolate() (src/demosaic/ahd_demosaic_neon.cpp).
   Each reproduces the exact result of the scalar loop it replaces; ahd_interpolate()
   handles edges and small remainders with the scalar code.
   Define LIBRAW_NO_NEON to build without them. */

#ifndef LIBRAW_AHD_NEON_H
#define LIBRAW_AHD_NEON_H

#include "../libraw/libraw_types.h"
#include "../libraw/libraw_const.h"

/* Little-endian only: the kernels rely on the little-endian lane layout when reinterpreting vectors. */
#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(__AARCH64EB__) && !defined(LIBRAW_NO_NEON)
#define LIBRAW_AHD_NEON_AVAILABLE 1

/* Whether ahd_interpolate() uses these kernels. Defaults to on unless LIBRAW_NO_NEON is
   set in the environment at first use; libraw_ahd_neon_set_enabled() changes it (for
   tests: not while a decode is running). */
bool libraw_ahd_neon_enabled();
void libraw_ahd_neon_set_enabled(bool on);

/* ahd_interpolate_green_h_and_v: n blocks of eight targets at pix, pix + 2, ... (colour c).
   Returns false, having written nothing, if it does not handle colour c. */
bool libraw_ahd_neon_green_row(const ushort (*pix)[4], int w, int c, ushort (*oh)[3], ushort (*ov)[3], int n);

/* ahd_interpolate_r_and_b_and_convert_to_cielab: count (>= 16) pixels from pix across both
   directions (r0/l0 and r1/l1). Lanes with (lane & 1) == gp are green; f is the other
   lanes' colour; cg is the colour below a green lane. Returns false, having written nothing,
   if it does not handle this layout. */
bool libraw_ahd_neon_rb_row(const ushort (*pix)[4], int w, ushort (*r0)[3], short (*l0)[3], ushort (*r1)[3],
                            short (*l1)[3], int count, int gp, int f, int cg, const float *cbrt,
                            const float (*xyz_cam)[4]);

/* ahd_interpolate_build_homogeneity_map: count (>= 8) pixels. */
void libraw_ahd_neon_homogeneity_row(const short (*l0)[3], const short (*l1)[3], char (*hm)[2], int count);

/* ahd_interpolate_combine_homogeneous_pixels: count (>= 8) pixels at tile position (tr, tc). */
void libraw_ahd_neon_combine_row(ushort (*img)[4], const ushort (*r0)[3], const ushort (*r1)[3],
                                 const char (*hmap)[LIBRAW_AHD_TILE][2], int tr, int tc, int count);
#else
#define LIBRAW_AHD_NEON_AVAILABLE 0
#endif

#endif
