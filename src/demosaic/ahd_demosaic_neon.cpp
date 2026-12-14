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

/* NEON paths for ahd_interpolate() on AArch64; see internal/ahd_neon.h.

   Each reproduces the scalar code's arithmetic exactly: integer steps in int32 with
   the same shifts and clamps, and the CIELab conversion with the same fused
   multiply-adds and truncating conversions the compiler emits for cielab().
   test/ahd_neon_test.cpp checks the two give the same image. */

#include "../../internal/ahd_neon.h"

#if LIBRAW_AHD_NEON_AVAILABLE
#include <arm_neon.h>
#include <stdint.h>
#include <stdlib.h>

#if defined(__GNUC__) || defined(__clang__)
#define AHD_INLINE static inline __attribute__((always_inline))
#define AHD_RESTRICT __restrict__
#else
#define AHD_INLINE static inline
#define AHD_RESTRICT
#endif

namespace
{
/* Clamp int32x4x2 to 0..65535 (CLIP). */
AHD_INLINE uint16x8_t ahd_clip(int32x4_t lo, int32x4_t hi) { return vqmovun_high_s32(vqmovun_s32(lo), hi); }

/* ULIM(((n1 + ctr + n2) * 2 - f1 - f2) >> 2, n1, n2).
   Since 0 <= min(n1, n2) <= max(n1, n2) <= 65535, saturating the int32 result to
   0..65535 first preserves the exact ULIM clamp in 16-bit arithmetic. */
AHD_INLINE uint16x8_t ahd_green(uint16x8_t n1, uint16x8_t ctr, uint16x8_t n2, uint16x8_t f1, uint16x8_t f2)
{
  /* n1 + ctr + n2 and f1 + f2, widened to 32 bits as int promotion does in the scalar code. */
  uint32x4_t sl = vaddw_u16(vaddl_u16(vget_low_u16(n1), vget_low_u16(ctr)), vget_low_u16(n2));
  uint32x4_t sh = vaddw_high_u16(vaddl_high_u16(n1, ctr), n2);
  uint32x4_t fl = vaddl_u16(vget_low_u16(f1), vget_low_u16(f2));
  uint32x4_t fh = vaddl_high_u16(f1, f2);
  /* (s * 2 - f) >> 2, signed: the result can be negative, as with int in the scalar code. */
  int32x4_t rl = vshrq_n_s32(vsubq_s32(vreinterpretq_s32_u32(vshlq_n_u32(sl, 1)), vreinterpretq_s32_u32(fl)), 2);
  int32x4_t rh = vshrq_n_s32(vsubq_s32(vreinterpretq_s32_u32(vshlq_n_u32(sh, 1)), vreinterpretq_s32_u32(fh)), 2);
  uint16x8_t u = ahd_clip(rl, rh);
  /* ULIM(u, n1, n2): clamp u to [min(n1, n2), max(n1, n2)]. */
  return vmaxq_u16(vminq_u16(n1, n2), vminq_u16(u, vmaxq_u16(n1, n2)));
}

/* Single 16-pixel step of ahd_green_row_t. Computing horizontal green before loading the
   four vertical rows keeps peak register pressure well under 32 NEON registers.

   Lane i is the target at pix[2 * i]:
     e0[i] = pix[2 * i][C]      o1[i] = pix[2 * i + 1][1]
   e_prev/o_prev are the previous block's e0/o1 and en the next block's e0, so the
   horizontal neighbours are lane shifts across block boundaries:
     pix[-1][1] = vextq(o_prev, o1, 7)    pix[+1][1] = o1
     pix[-2][C] = vextq(e_prev, e0, 7)    pix[+2][C] = vextq(e0, en, 1) */
template <int C>
AHD_INLINE void ahd_green_step(const ushort (*AHD_RESTRICT pix)[4], int w, ushort (*AHD_RESTRICT oh)[3],
                               ushort (*AHD_RESTRICT ov)[3], uint16x8_t e_prev, uint16x8_t o_prev, uint16x8_t e0,
                               uint16x8_t o1, uint16x8_t en)
{
  const uint16x8_t z = vdupq_n_u16(0);
  uint16x8_t gh = ahd_green(vextq_u16(o_prev, o1, 7), e0, o1, vextq_u16(e_prev, e0, 7), vextq_u16(e0, en, 1));

  /* vst3q writes whole {R, G, B} triplets for all 16 pixels: G is the estimate at targets
     and the raw green between them (vzip interleaves the two), R and B are 0. The scalar
     code writes only the targets' G; every extra value here is either overwritten by
     ahd_interpolate_r_and_b_in_rgb_and_convert_to_cielab() or never read. */
  uint16x8x3_t sh0, sh1;
  sh0.val[0] = z;
  sh0.val[1] = vzip1q_u16(gh, o1);
  sh0.val[2] = z;
  sh1.val[0] = z;
  sh1.val[1] = vzip2q_u16(gh, o1);
  sh1.val[2] = z;
  vst3q_u16((uint16_t *)oh, sh0);
  vst3q_u16((uint16_t *)(oh + 8), sh1);

  /* Vertical: u1/d1 = pix[-w][1]/pix[+w][1] and u2/d2 = pix[-2w][C]/pix[+2w][C], the even
     lanes of each row, so no lane shift is needed. */
  uint16x8_t u1 =
      vuzp1q_u16(vld4q_u16((const uint16_t *)(pix - w)).val[1], vld4q_u16((const uint16_t *)(pix - w + 8)).val[1]);
  uint16x8_t d1 =
      vuzp1q_u16(vld4q_u16((const uint16_t *)(pix + w)).val[1], vld4q_u16((const uint16_t *)(pix + w + 8)).val[1]);
  uint16x8_t u2 = vuzp1q_u16(vld4q_u16((const uint16_t *)(pix - 2 * w)).val[C],
                             vld4q_u16((const uint16_t *)(pix - 2 * w + 8)).val[C]);
  uint16x8_t d2 = vuzp1q_u16(vld4q_u16((const uint16_t *)(pix + 2 * w)).val[C],
                             vld4q_u16((const uint16_t *)(pix + 2 * w + 8)).val[C]);

  uint16x8_t gv = ahd_green(u1, e0, d1, u2, d2);
  uint16x8x3_t sv0, sv1;
  sv0.val[0] = z;
  sv0.val[1] = vzip1q_u16(gv, o1);
  sv0.val[2] = z;
  sv1.val[0] = z;
  sv1.val[1] = vzip2q_u16(gv, o1);
  sv1.val[2] = z;
  vst3q_u16((uint16_t *)ov, sv0);
  vst3q_u16((uint16_t *)(ov + 8), sv1);
}

/* n blocks of eight targets at pix, pix+2, ... pix+14 (colour C). Templated on C (0 or 2)
   so vld4q channel selection is a compile-time constant with no stack spills. */
template <int C>
static void ahd_green_row_t(const ushort (*AHD_RESTRICT pix)[4], int w, ushort (*AHD_RESTRICT oh)[3],
                            ushort (*AHD_RESTRICT ov)[3], int n)
{
  if (n <= 0)
    return;
  const uint16x8_t z = vdupq_n_u16(0);
  /* First block: only lane 7 of the "previous block" is used, so load just that. */
  uint16x8_t e_prev = vsetq_lane_u16(pix[-2][C], z, 7);
  uint16x8_t o_prev = vsetq_lane_u16(pix[-1][1], z, 7);

  /* vld4q splits 8 pixels by channel (.val[k] = channel k); two loads cover 16 pixels.
     vuzp1q keeps the even pixels (targets), vuzp2q the odd ones (green). */
  uint16x8x4_t a0 = vld4q_u16((const uint16_t *)pix);
  uint16x8x4_t b0 = vld4q_u16((const uint16_t *)(pix + 8));
  uint16x8_t e0 = vuzp1q_u16(a0.val[C], b0.val[C]);
  uint16x8_t o1 = vuzp2q_u16(a0.val[1], b0.val[1]);

  for (int k = 0; k < n - 1; k++, pix += 16, oh += 16, ov += 16)
  {
    uint16x8x4_t an = vld4q_u16((const uint16_t *)(pix + 16));
    uint16x8x4_t bn = vld4q_u16((const uint16_t *)(pix + 24));
    uint16x8_t en = vuzp1q_u16(an.val[C], bn.val[C]);
    uint16x8_t on = vuzp2q_u16(an.val[1], bn.val[1]);
    ahd_green_step<C>(pix, w, oh, ov, e_prev, o_prev, e0, o1, en);
    e_prev = e0;
    o_prev = o1;
    e0 = en;
    o1 = on;
  }
  /* Last block: only lane 0 of the next block (pix[16][C]) is used; loading a whole block
     could read past the row. */
  ahd_green_step<C>(pix, w, oh, ov, e_prev, o_prev, e0, o1, vsetq_lane_u16(pix[16][C], z, 0));
}

/* cbrt[i] for the four 16-bit indices packed in idx4. NEON has no gather load, so this
   loads one lane at a time. */
AHD_INLINE float32x4_t ahd_cbrt4(const float *AHD_RESTRICT cbrt, uint64_t idx4)
{
  float32x4_t v = vld1q_dup_f32(cbrt + (idx4 & 0xffff));
  v = vld1q_lane_f32(cbrt + ((idx4 >> 16) & 0xffff), v, 1);
  v = vld1q_lane_f32(cbrt + ((idx4 >> 32) & 0xffff), v, 2);
  v = vld1q_lane_f32(cbrt + (idx4 >> 48), v, 3);
  return v;
}

/* cielab() for eight pixels. Holding xyz_cam in three float32x4_t vectors and using
   lane-indexed FMA keeps all nine coefficients in three registers instead of nine. */
AHD_INLINE void ahd_lab8(uint16x8_t r, uint16x8_t g, uint16x8_t b, const float *AHD_RESTRICT cbrt, float32x4_t xc0,
                         float32x4_t xc1, float32x4_t xc2, int16x8x3_t &lab)
{
  const float32x4_t half = vdupq_n_f32(0.5f);
  float32x4_t fr0 = vcvtq_f32_u32(vmovl_u16(vget_low_u16(r)));
  float32x4_t fg0 = vcvtq_f32_u32(vmovl_u16(vget_low_u16(g)));
  float32x4_t fb0 = vcvtq_f32_u32(vmovl_u16(vget_low_u16(b)));
  float32x4_t fr1 = vcvtq_f32_u32(vmovl_high_u16(r));
  float32x4_t fg1 = vcvtq_f32_u32(vmovl_high_u16(g));
  float32x4_t fb1 = vcvtq_f32_u32(vmovl_high_u16(b));

  /* xyz[k] = 0.5, then FORCC xyz[k] = fma(xyz_cam[k][c], rgb[c], xyz[k]): the same three
     FMAs in the same order (c = 0, 1, 2), so the rounding matches. Suffix 0/1 = pixels 0..3/4..7. */
  float32x4_t x0 = vfmaq_laneq_f32(vfmaq_laneq_f32(vfmaq_laneq_f32(half, fr0, xc0, 0), fg0, xc0, 1), fb0, xc0, 2);
  float32x4_t x1 = vfmaq_laneq_f32(vfmaq_laneq_f32(vfmaq_laneq_f32(half, fr1, xc0, 0), fg1, xc0, 1), fb1, xc0, 2);
  float32x4_t y0 = vfmaq_laneq_f32(vfmaq_laneq_f32(vfmaq_laneq_f32(half, fr0, xc1, 0), fg0, xc1, 1), fb0, xc1, 2);
  float32x4_t y1 = vfmaq_laneq_f32(vfmaq_laneq_f32(vfmaq_laneq_f32(half, fr1, xc1, 0), fg1, xc1, 1), fb1, xc1, 2);
  float32x4_t z0 = vfmaq_laneq_f32(vfmaq_laneq_f32(vfmaq_laneq_f32(half, fr0, xc2, 0), fg0, xc2, 1), fb0, xc2, 2);
  float32x4_t z1 = vfmaq_laneq_f32(vfmaq_laneq_f32(vfmaq_laneq_f32(half, fr1, xc2, 0), fg1, xc2, 1), fb1, xc2, 2);

  /* CLIP((int)xyz[k]): vcvtq_s32_f32 truncates toward zero like the C cast. */
  uint16x8_t ix = ahd_clip(vcvtq_s32_f32(x0), vcvtq_s32_f32(x1));
  uint16x8_t iy = ahd_clip(vcvtq_s32_f32(y0), vcvtq_s32_f32(y1));
  uint16x8_t iz = ahd_clip(vcvtq_s32_f32(z0), vcvtq_s32_f32(z1));

  /* xyz[k] = cbrt[...], four pixels per lookup. */
  float32x4_t cx0 = ahd_cbrt4(cbrt, vgetq_lane_u64(vreinterpretq_u64_u16(ix), 0));
  float32x4_t cx1 = ahd_cbrt4(cbrt, vgetq_lane_u64(vreinterpretq_u64_u16(ix), 1));
  float32x4_t cy0 = ahd_cbrt4(cbrt, vgetq_lane_u64(vreinterpretq_u64_u16(iy), 0));
  float32x4_t cy1 = ahd_cbrt4(cbrt, vgetq_lane_u64(vreinterpretq_u64_u16(iy), 1));
  float32x4_t cz0 = ahd_cbrt4(cbrt, vgetq_lane_u64(vreinterpretq_u64_u16(iz), 0));
  float32x4_t cz1 = ahd_cbrt4(cbrt, vgetq_lane_u64(vreinterpretq_u64_u16(iz), 1));

  /* lab[0] = short(64 * fma(116, y, -16)): vcvtq_n_s32_f32(v, 6) is trunc(v * 64), and
     multiplying by 64 is exact, so it is the same value.
     lab[1] = short(64 * 500 * (x - y)) and lab[2] = short(64 * 200 * (y - z)): 64 * 500 is an
     int constant, so both are a single float multiply by 32000 or 12800. The results stay
     within -32768..32767 because cbrt[] lies in [16/116, 1], so narrowing to 16 bits loses nothing. */
  const float32x4_t m16 = vdupq_n_f32(-16.f);
  lab.val[0] = vcombine_s16(vmovn_s32(vcvtq_n_s32_f32(vfmaq_n_f32(m16, cy0, 116.f), 6)),
                            vmovn_s32(vcvtq_n_s32_f32(vfmaq_n_f32(m16, cy1, 116.f), 6)));
  lab.val[1] = vcombine_s16(vmovn_s32(vcvtq_s32_f32(vmulq_n_f32(vsubq_f32(cx0, cy0), 32000.f))),
                            vmovn_s32(vcvtq_s32_f32(vmulq_n_f32(vsubq_f32(cx1, cy1), 32000.f))));
  lab.val[2] = vcombine_s16(vmovn_s32(vcvtq_s32_f32(vmulq_n_f32(vsubq_f32(cy0, cz0), 12800.f))),
                            vmovn_s32(vcvtq_s32_f32(vmulq_n_f32(vsubq_f32(cy1, cz1), 12800.f))));
}

/* Red/blue interpolation, ahd_interpolate_r_and_b_in_rgb_and_convert_to_cielab(), 16 pixels
   at a time. The row alternates green and colour F; GP says which lanes are green. Names:
     F   colour of the non-green pixels in this row
     C   = 2 - F, the colour missing at those pixels
     CG  colour above and below the green pixels; T1 = 2 - CG
     P/A/B   image row and the rows above and below; R/RA/RB the same rows of out_rgb
   Values are split into the 8 green lanes and the 8 non-green lanes ("ng").

   At a green pixel the scalar code computes
     rix[0][T1] = CLIP(pix[0][1] + ((pix[-1][T1] + pix[1][T1] - rix[-1][1] - rix[1][1]) >> 1))  -> g_t1
     rix[0][CG] = CLIP(pix[0][1] + ((A[CG] + B[CG] - RA[1] - RB[1]) >> 1))                     -> g_cg
   with psum_h = pix[-1][T1] + pix[1][T1] and ab_g = A[CG] + B[CG] precomputed by the caller,
   because both directions share them. At a non-green pixel it computes, from the diagonals,
     rix[0][C] = CLIP(rix[0][1] + ((A[-1][C] + A[1][C] + B[-1][C] + B[1][C]
                                    - RA[-1][1] - RA[1][1] - RB[-1][1] - RB[1][1] + 1) >> 2))  -> n_c
   which is done as cd = A[C] + B[C] - RA[1] - RB[1] at each green column (ab_c is A[C] + B[C])
   and then cd(left) + cd(right). If CG == C then cd is the same as the g_cg difference.
   Every pixel then keeps its own raw colour (rix[0][FC] = pix[0][FC]), and all 16 go to ahd_lab8().

   This is the GP == 0 case: even lanes 0..14 are green, odd lanes 1..15 are colour F. */
template <int F, int CG>
AHD_INLINE void ahd_rb_dir_gp0(ushort (*AHD_RESTRICT R)[3], short (*AHD_RESTRICT L)[3], uint16x8_t p_g,
                               uint16x8_t p_ng_f, uint32x4_t psum_h_l, uint32x4_t psum_h_h, uint32x4_t ab_g_l,
                               uint32x4_t ab_g_h, uint32x4_t ab_c_l, uint32x4_t ab_c_h, int ab16, uint16x8_t &r_prev_g,
                               const float *AHD_RESTRICT cbrt, float32x4_t xc0, float32x4_t xc1, float32x4_t xc2)
{
  const int T = LIBRAW_AHD_TILE;
  const int T1 = 2 - CG;
  const int C = 2 - F;
  const ushort(*RA)[3] = R - T;
  const ushort(*RB)[3] = R + T;
  const int32x4_t one = vdupq_n_s32(1);

  /* r_ng_g = rix[1][1] (green estimate at the non-green pixel to the right) and
     r_left_g = rix[-1][1], carried over from the previous block for lane 0. */
  uint16x8x3_t r0 = vld3q_u16((const uint16_t *)R), r1 = vld3q_u16((const uint16_t *)(R + 8));
  uint16x8_t r_ng_g = vuzp2q_u16(r0.val[1], r1.val[1]);
  uint16x8_t r_left_g = vextq_u16(r_prev_g, r_ng_g, 7);
  r_prev_g = r_ng_g;

  /* g_t1 */

  int32x4_t h_l = vsubq_s32(vreinterpretq_s32_u32(psum_h_l),
                            vreinterpretq_s32_u32(vaddl_u16(vget_low_u16(r_left_g), vget_low_u16(r_ng_g))));
  int32x4_t h_h = vsubq_s32(vreinterpretq_s32_u32(psum_h_h), vreinterpretq_s32_u32(vaddl_high_u16(r_left_g, r_ng_g)));
  uint16x8_t g_t1 =
      ahd_clip(vreinterpretq_s32_u32(vaddw_u16(vreinterpretq_u32_s32(vshrq_n_s32(h_l, 1)), vget_low_u16(p_g))),
               vreinterpretq_s32_u32(vaddw_high_u16(vreinterpretq_u32_s32(vshrq_n_s32(h_h, 1)), p_g)));

  uint16x8x3_t ra0 = vld3q_u16((const uint16_t *)RA), ra1 = vld3q_u16((const uint16_t *)(RA + 8));
  uint16x8x3_t rb0 = vld3q_u16((const uint16_t *)RB), rb1 = vld3q_u16((const uint16_t *)(RB + 8));
  /* g_cg: RA[1] + RB[1] above and below each green pixel. */
  uint16x8_t ra_even_g = vuzp1q_u16(ra0.val[1], ra1.val[1]);
  uint16x8_t rb_even_g = vuzp1q_u16(rb0.val[1], rb1.val[1]);
  uint32x4_t rab_l = vaddl_u16(vget_low_u16(ra_even_g), vget_low_u16(rb_even_g));
  uint32x4_t rab_h = vaddl_high_u16(ra_even_g, rb_even_g);

  int32x4_t dl = vsubq_s32(vreinterpretq_s32_u32(ab_g_l), vreinterpretq_s32_u32(rab_l));
  int32x4_t dh = vsubq_s32(vreinterpretq_s32_u32(ab_g_h), vreinterpretq_s32_u32(rab_h));
  uint16x8_t g_cg =
      ahd_clip(vreinterpretq_s32_u32(vaddw_u16(vreinterpretq_u32_s32(vshrq_n_s32(dl, 1)), vget_low_u16(p_g))),
               vreinterpretq_s32_u32(vaddw_high_u16(vreinterpretq_u32_s32(vshrq_n_s32(dh, 1)), p_g)));

  /* n_c at odd lane 2i+1: cd at green columns 2i (cd lane i) and 2i+2 (lane i+1). Lane 7
     needs column 16, which is outside this block, so it is computed directly as d16. */
  int32x4_t cd_l = (CG == C) ? dl : vsubq_s32(vreinterpretq_s32_u32(ab_c_l), vreinterpretq_s32_u32(rab_l));
  int32x4_t cd_h = (CG == C) ? dh : vsubq_s32(vreinterpretq_s32_u32(ab_c_h), vreinterpretq_s32_u32(rab_h));
  int d16 = ab16 - (int)RA[16][1] - (int)RB[16][1];
  int32x4_t d16v = vsetq_lane_s32(d16, vdupq_n_s32(0), 0);
  int32x4_t cd_nl = vextq_s32(cd_l, cd_h, 1);
  int32x4_t cd_nh = vextq_s32(cd_h, d16v, 1);

  uint16x8_t n_c = ahd_clip(
      vreinterpretq_s32_u32(vaddw_u16(vreinterpretq_u32_s32(vshrq_n_s32(vaddq_s32(vaddq_s32(cd_l, cd_nl), one), 2)),
                                      vget_low_u16(r_ng_g))),
      vreinterpretq_s32_u32(
          vaddw_high_u16(vreinterpretq_u32_s32(vshrq_n_s32(vaddq_s32(vaddq_s32(cd_h, cd_nh), one), 2)), r_ng_g)));

  /* Assemble R, G, B for all 16 pixels. Green pixels: R and B are g_t1/g_cg, G is the raw
     green. Non-green pixels: colour C is n_c, colour F is raw, G is the green-step estimate. */
  uint16x8_t g_r = (T1 == 0) ? g_t1 : g_cg;
  uint16x8_t g_b = (T1 == 2) ? g_t1 : g_cg;
  uint16x8_t ng_r = (C == 0) ? n_c : p_ng_f;
  uint16x8_t ng_b = (C == 2) ? n_c : p_ng_f;

  uint16x8x3_t out0, out1;
  out0.val[0] = vzip1q_u16(g_r, ng_r);
  out0.val[1] = vzip1q_u16(p_g, r_ng_g);
  out0.val[2] = vzip1q_u16(g_b, ng_b);
  out1.val[0] = vzip2q_u16(g_r, ng_r);
  out1.val[1] = vzip2q_u16(p_g, r_ng_g);
  out1.val[2] = vzip2q_u16(g_b, ng_b);
  vst3q_u16((uint16_t *)R, out0);
  vst3q_u16((uint16_t *)(R + 8), out1);

  int16x8x3_t lab0, lab1;
  ahd_lab8(out0.val[0], out0.val[1], out0.val[2], cbrt, xc0, xc1, xc2, lab0);
  ahd_lab8(out1.val[0], out1.val[1], out1.val[2], cbrt, xc0, xc1, xc2, lab1);
  vst3q_s16((int16_t *)L, lab0);
  vst3q_s16((int16_t *)(L + 8), lab1);
}

/* As ahd_rb_dir_gp0(), for GP == 1: even lanes 0..14 are colour F, odd lanes 1..15 are
   green. The neighbours are on the other side, so the lane shifts change:
     green pixel 2i+1:     rix[-1][1] = r_ng_g lane i, rix[1][1] = r_ng_g lane i+1 (r_right_g)
     non-green pixel 2i:   cd at green columns 2i-1 (previous lane, cd_prev) and 2i+1 */
template <int F, int CG>
AHD_INLINE void ahd_rb_dir_gp1(ushort (*AHD_RESTRICT R)[3], short (*AHD_RESTRICT L)[3], uint16x8_t p_g,
                               uint16x8_t p_ng_f, uint32x4_t psum_h_l, uint32x4_t psum_h_h, uint32x4_t ab_g_l,
                               uint32x4_t ab_g_h, uint32x4_t ab_c_l, uint32x4_t ab_c_h, int32x4_t &cd_prev,
                               const float *AHD_RESTRICT cbrt, float32x4_t xc0, float32x4_t xc1, float32x4_t xc2)
{
  const int T = LIBRAW_AHD_TILE;
  const int T1 = 2 - CG;
  const int C = 2 - F;
  const ushort(*RA)[3] = R - T;
  const ushort(*RB)[3] = R + T;
  const int32x4_t one = vdupq_n_s32(1);

  uint16x8x3_t r0 = vld3q_u16((const uint16_t *)R), r1 = vld3q_u16((const uint16_t *)(R + 8));
  uint16x8_t r_ng_g = vuzp1q_u16(r0.val[1], r1.val[1]);
  uint16x8_t r_right_g = vextq_u16(r_ng_g, vsetq_lane_u16(R[16][1], vdupq_n_u16(0), 0), 1);

  int32x4_t h_l = vsubq_s32(vreinterpretq_s32_u32(psum_h_l),
                            vreinterpretq_s32_u32(vaddl_u16(vget_low_u16(r_ng_g), vget_low_u16(r_right_g))));
  int32x4_t h_h = vsubq_s32(vreinterpretq_s32_u32(psum_h_h), vreinterpretq_s32_u32(vaddl_high_u16(r_ng_g, r_right_g)));
  uint16x8_t g_t1 =
      ahd_clip(vreinterpretq_s32_u32(vaddw_u16(vreinterpretq_u32_s32(vshrq_n_s32(h_l, 1)), vget_low_u16(p_g))),
               vreinterpretq_s32_u32(vaddw_high_u16(vreinterpretq_u32_s32(vshrq_n_s32(h_h, 1)), p_g)));

  uint16x8x3_t ra0 = vld3q_u16((const uint16_t *)RA), ra1 = vld3q_u16((const uint16_t *)(RA + 8));
  uint16x8x3_t rb0 = vld3q_u16((const uint16_t *)RB), rb1 = vld3q_u16((const uint16_t *)(RB + 8));
  uint16x8_t ra_odd_g = vuzp2q_u16(ra0.val[1], ra1.val[1]);
  uint16x8_t rb_odd_g = vuzp2q_u16(rb0.val[1], rb1.val[1]);
  uint32x4_t rab_l = vaddl_u16(vget_low_u16(ra_odd_g), vget_low_u16(rb_odd_g));
  uint32x4_t rab_h = vaddl_high_u16(ra_odd_g, rb_odd_g);

  int32x4_t dl = vsubq_s32(vreinterpretq_s32_u32(ab_g_l), vreinterpretq_s32_u32(rab_l));
  int32x4_t dh = vsubq_s32(vreinterpretq_s32_u32(ab_g_h), vreinterpretq_s32_u32(rab_h));
  uint16x8_t g_cg =
      ahd_clip(vreinterpretq_s32_u32(vaddw_u16(vreinterpretq_u32_s32(vshrq_n_s32(dl, 1)), vget_low_u16(p_g))),
               vreinterpretq_s32_u32(vaddw_high_u16(vreinterpretq_u32_s32(vshrq_n_s32(dh, 1)), p_g)));

  int32x4_t cd_l = (CG == C) ? dl : vsubq_s32(vreinterpretq_s32_u32(ab_c_l), vreinterpretq_s32_u32(rab_l));
  int32x4_t cd_h = (CG == C) ? dh : vsubq_s32(vreinterpretq_s32_u32(ab_c_h), vreinterpretq_s32_u32(rab_h));
  int32x4_t cd_pl = vextq_s32(cd_prev, cd_l, 3);
  int32x4_t cd_ph = vextq_s32(cd_l, cd_h, 3);
  cd_prev = cd_h;

  uint16x8_t n_c = ahd_clip(
      vreinterpretq_s32_u32(vaddw_u16(vreinterpretq_u32_s32(vshrq_n_s32(vaddq_s32(vaddq_s32(cd_pl, cd_l), one), 2)),
                                      vget_low_u16(r_ng_g))),
      vreinterpretq_s32_u32(
          vaddw_high_u16(vreinterpretq_u32_s32(vshrq_n_s32(vaddq_s32(vaddq_s32(cd_ph, cd_h), one), 2)), r_ng_g)));

  uint16x8_t g_r = (T1 == 0) ? g_t1 : g_cg;
  uint16x8_t g_b = (T1 == 2) ? g_t1 : g_cg;
  uint16x8_t ng_r = (C == 0) ? n_c : p_ng_f;
  uint16x8_t ng_b = (C == 2) ? n_c : p_ng_f;

  uint16x8x3_t out0, out1;
  out0.val[0] = vzip1q_u16(ng_r, g_r);
  out0.val[1] = vzip1q_u16(r_ng_g, p_g);
  out0.val[2] = vzip1q_u16(ng_b, g_b);
  out1.val[0] = vzip2q_u16(ng_r, g_r);
  out1.val[1] = vzip2q_u16(r_ng_g, p_g);
  out1.val[2] = vzip2q_u16(ng_b, g_b);
  vst3q_u16((uint16_t *)R, out0);
  vst3q_u16((uint16_t *)(R + 8), out1);

  int16x8x3_t lab0, lab1;
  ahd_lab8(out0.val[0], out0.val[1], out0.val[2], cbrt, xc0, xc1, xc2, lab0);
  ahd_lab8(out1.val[0], out1.val[1], out1.val[2], cbrt, xc0, xc1, xc2, lab1);
  vst3q_s16((int16_t *)L, lab0);
  vst3q_s16((int16_t *)(L + 8), lab1);
}

template <int F, int CG>
static void ahd_rb_blocks_gp0(const ushort (*AHD_RESTRICT P)[4], int w, ushort (*AHD_RESTRICT R0)[3],
                              short (*AHD_RESTRICT L0)[3], ushort (*AHD_RESTRICT R1)[3], short (*AHD_RESTRICT L1)[3],
                              int n16, const float *AHD_RESTRICT cbrt, const float (*AHD_RESTRICT xc)[4])
{
  const int T1 = 2 - CG;
  const int C = 2 - F;
  const float32x4_t xc0 = vld1q_f32(xc[0]), xc1 = vld1q_f32(xc[1]), xc2 = vld1q_f32(xc[2]);

  const ushort(*A)[4] = P - w;
  const ushort(*B)[4] = P + w;
  const uint16x8_t z = vdupq_n_u16(0);

  /* Values from column -1 for lane 0 of the first block; later blocks carry them over. */
  uint16x8_t p_prev_t1 = vsetq_lane_u16(P[-1][T1], z, 7);
  uint16x8_t r0_prev_g = vsetq_lane_u16(R0[-1][1], z, 7);
  uint16x8_t r1_prev_g = vsetq_lane_u16(R1[-1][1], z, 7);

  /* Each block loads the image rows once and computes everything the two directions share
     (psum_h, ab_g, ab_c), then runs ahd_rb_dir_gp0() for out_rgb[0] and out_rgb[1]. */
  for (int k = 0; k < n16; k++, P += 16, A += 16, B += 16, R0 += 16, L0 += 16, R1 += 16, L1 += 16)
  {
    uint16x8x4_t p0 = vld4q_u16((const uint16_t *)P), p1 = vld4q_u16((const uint16_t *)(P + 8));
    uint16x8_t p_g = vuzp1q_u16(p0.val[1], p1.val[1]);
    uint16x8_t p_ng_t1 = vuzp2q_u16(p0.val[T1], p1.val[T1]);
    uint16x8_t p_ng_f = (T1 == F) ? p_ng_t1 : vuzp2q_u16(p0.val[F], p1.val[F]);

    uint16x8_t p_left_t1 = vextq_u16(p_prev_t1, p_ng_t1, 7);
    p_prev_t1 = p_ng_t1;
    uint32x4_t psum_h_l = vaddl_u16(vget_low_u16(p_left_t1), vget_low_u16(p_ng_t1));
    uint32x4_t psum_h_h = vaddl_high_u16(p_left_t1, p_ng_t1);

    uint16x8x4_t a0 = vld4q_u16((const uint16_t *)A), a1 = vld4q_u16((const uint16_t *)(A + 8));
    uint16x8x4_t b0 = vld4q_u16((const uint16_t *)B), b1 = vld4q_u16((const uint16_t *)(B + 8));
    uint16x8_t a_g_cg = vuzp1q_u16(a0.val[CG], a1.val[CG]);
    uint16x8_t b_g_cg = vuzp1q_u16(b0.val[CG], b1.val[CG]);
    uint32x4_t ab_g_l = vaddl_u16(vget_low_u16(a_g_cg), vget_low_u16(b_g_cg));
    uint32x4_t ab_g_h = vaddl_high_u16(a_g_cg, b_g_cg);

    uint32x4_t ab_c_l = ab_g_l, ab_c_h = ab_g_h;
    if (CG != C)
    {
      uint16x8_t a_c = vuzp1q_u16(a0.val[C], a1.val[C]);
      uint16x8_t b_c = vuzp1q_u16(b0.val[C], b1.val[C]);
      ab_c_l = vaddl_u16(vget_low_u16(a_c), vget_low_u16(b_c));
      ab_c_h = vaddl_high_u16(a_c, b_c);
    }
    int ab16 = (int)A[16][C] + (int)B[16][C];

    ahd_rb_dir_gp0<F, CG>(R0, L0, p_g, p_ng_f, psum_h_l, psum_h_h, ab_g_l, ab_g_h, ab_c_l, ab_c_h, ab16, r0_prev_g,
                          cbrt, xc0, xc1, xc2);
    ahd_rb_dir_gp0<F, CG>(R1, L1, p_g, p_ng_f, psum_h_l, psum_h_h, ab_g_l, ab_g_h, ab_c_l, ab_c_h, ab16, r1_prev_g,
                          cbrt, xc0, xc1, xc2);
  }
}

template <int F, int CG>
static void ahd_rb_blocks_gp1(const ushort (*AHD_RESTRICT P)[4], int w, ushort (*AHD_RESTRICT R0)[3],
                              short (*AHD_RESTRICT L0)[3], ushort (*AHD_RESTRICT R1)[3], short (*AHD_RESTRICT L1)[3],
                              int n16, const float *AHD_RESTRICT cbrt, const float (*AHD_RESTRICT xc)[4])
{
  const int T = LIBRAW_AHD_TILE;
  const int T1 = 2 - CG;
  const int C = 2 - F;
  const float32x4_t xc0 = vld1q_f32(xc[0]), xc1 = vld1q_f32(xc[1]), xc2 = vld1q_f32(xc[2]);

  const ushort(*A)[4] = P - w;
  const ushort(*B)[4] = P + w;
  const uint16x8_t z = vdupq_n_u16(0);
  const int32x4_t z32 = vdupq_n_s32(0);

  /* cd at column -1 (a green column) for lane 0 of the first block. */
  int ab_m1 = (int)A[-1][C] + (int)B[-1][C];
  int32x4_t cd0_prev = vsetq_lane_s32(ab_m1 - (int)R0[-T - 1][1] - (int)R0[T - 1][1], z32, 3);
  int32x4_t cd1_prev = vsetq_lane_s32(ab_m1 - (int)R1[-T - 1][1] - (int)R1[T - 1][1], z32, 3);

  /* As in ahd_rb_blocks_gp0(), with green in the odd lanes. */
  for (int k = 0; k < n16; k++, P += 16, A += 16, B += 16, R0 += 16, L0 += 16, R1 += 16, L1 += 16)
  {
    uint16x8x4_t p0 = vld4q_u16((const uint16_t *)P), p1 = vld4q_u16((const uint16_t *)(P + 8));
    uint16x8_t p_g = vuzp2q_u16(p0.val[1], p1.val[1]);
    uint16x8_t p_ng_t1 = vuzp1q_u16(p0.val[T1], p1.val[T1]);
    uint16x8_t p_ng_f = (T1 == F) ? p_ng_t1 : vuzp1q_u16(p0.val[F], p1.val[F]);

    uint16x8_t p_right_t1 = vextq_u16(p_ng_t1, vsetq_lane_u16(P[16][T1], z, 0), 1);
    uint32x4_t psum_h_l = vaddl_u16(vget_low_u16(p_ng_t1), vget_low_u16(p_right_t1));
    uint32x4_t psum_h_h = vaddl_high_u16(p_ng_t1, p_right_t1);

    uint16x8x4_t a0 = vld4q_u16((const uint16_t *)A), a1 = vld4q_u16((const uint16_t *)(A + 8));
    uint16x8x4_t b0 = vld4q_u16((const uint16_t *)B), b1 = vld4q_u16((const uint16_t *)(B + 8));
    uint16x8_t a_g_cg = vuzp2q_u16(a0.val[CG], a1.val[CG]);
    uint16x8_t b_g_cg = vuzp2q_u16(b0.val[CG], b1.val[CG]);
    uint32x4_t ab_g_l = vaddl_u16(vget_low_u16(a_g_cg), vget_low_u16(b_g_cg));
    uint32x4_t ab_g_h = vaddl_high_u16(a_g_cg, b_g_cg);

    uint32x4_t ab_c_l = ab_g_l, ab_c_h = ab_g_h;
    if (CG != C)
    {
      uint16x8_t a_c = vuzp2q_u16(a0.val[C], a1.val[C]);
      uint16x8_t b_c = vuzp2q_u16(b0.val[C], b1.val[C]);
      ab_c_l = vaddl_u16(vget_low_u16(a_c), vget_low_u16(b_c));
      ab_c_h = vaddl_high_u16(a_c, b_c);
    }

    ahd_rb_dir_gp1<F, CG>(R0, L0, p_g, p_ng_f, psum_h_l, psum_h_h, ab_g_l, ab_g_h, ab_c_l, ab_c_h, cd0_prev, cbrt, xc0,
                          xc1, xc2);
    ahd_rb_dir_gp1<F, CG>(R1, L1, p_g, p_ng_f, psum_h_l, psum_h_h, ab_g_l, ab_g_h, ab_c_l, ab_c_h, cd1_prev, cbrt, xc0,
                          xc1, xc2);
  }
}

template <int F, int CG>
static void ahd_rb_row_dispatch_gp(const ushort (*P)[4], int w, ushort (*R0)[3], short (*L0)[3], ushort (*R1)[3],
                                   short (*L1)[3], int count, int gp, const float *cbrt, const float (*xc)[4])
{
  if (count < 16)
    return;
  int n16 = count / 16;
  if (gp == 0)
    ahd_rb_blocks_gp0<F, CG>(P, w, R0, L0, R1, L1, n16, cbrt, xc);
  else
    ahd_rb_blocks_gp1<F, CG>(P, w, R0, L0, R1, L1, n16, cbrt, xc);

  /* Overlapped final 16-pixel block for any trailing < 16 pixels. Safe because R[*][1]
     at non-green positions is written back unmodified, and green positions' R[*][1] is
     never read as a neighbour. */
  int rem = count - 16 * n16;
  if (rem > 0)
  {
    int tail = count - 16;
    int tail_gp = gp ^ (tail & 1);
    if (tail_gp == 0)
      ahd_rb_blocks_gp0<F, CG>(P + tail, w, R0 + tail, L0 + tail, R1 + tail, L1 + tail, 1, cbrt, xc);
    else
      ahd_rb_blocks_gp1<F, CG>(P + tail, w, R0 + tail, L0 + tail, R1 + tail, L1 + tail, 1, cbrt, xc);
  }
}

/* For one neighbour: ld = ldiff = ABS(L - L'), and abl/abh = abdiff = SQR(a - a') + SQR(b - b')
   for pixels 0..3/4..7.
   |x - y| of two shorts always fits in 16 unsigned bits, and its square in 32, so this
   equals the scalar int arithmetic, including the sum of squares wrapping past 2^32. */
AHD_INLINE void ahd_homo_diff(const int16x8x3_t &a, const int16x8x3_t &b, uint16x8_t &ld, uint32x4_t &abl,
                              uint32x4_t &abh)
{
  ld = vreinterpretq_u16_s16(vabdq_s16(a.val[0], b.val[0]));
  uint16x8_t ua = vreinterpretq_u16_s16(vabdq_s16(a.val[1], b.val[1]));
  uint16x8_t ub = vreinterpretq_u16_s16(vabdq_s16(a.val[2], b.val[2]));
  abl = vmlal_u16(vmull_u16(vget_low_u16(ua), vget_low_u16(ua)), vget_low_u16(ub), vget_low_u16(ub));
  abh = vmlal_high_u16(vmull_high_u16(ua, ua), ub, ub);
}

/* ldiff <= leps && abdiff <= abeps, as a mask: 0xffff where true, 0 where false. vuzp1q
   narrows the two 32-bit abdiff masks to 16-bit lanes. */
AHD_INLINE uint16x8_t ahd_homo_cmp(uint16x8_t ld, uint32x4_t abl, uint32x4_t abh, uint16x8_t leps, uint32x4_t el,
                                   uint32x4_t eh)
{
  uint16x8_t abok = vuzp1q_u16(vreinterpretq_u16_u32(vcleq_u32(abl, el)), vreinterpretq_u16_u32(vcleq_u32(abh, eh)));
  return vandq_u16(vcleq_u16(ld, leps), abok);
}

/* ahd_interpolate_build_homogeneity_map() for n blocks of 8 pixels. l0/l1 are the Lab rows
   of the two directions, hm the output row. For each pixel the scalar code computes
     leps  = MIN(MAX(ldiff[0][left], ldiff[0][right]), MAX(ldiff[1][up], ldiff[1][down]))
     abeps = the same with abdiff
     hm[d] = number of the 4 neighbours in direction d with ldiff <= leps && abdiff <= abeps
   Left/right neighbours are lane shifts across blocks (c*_prev, c*_next, as in the green
   kernel); up/down are the rows at -T/+T. Counts are made by subtracting masks, since a
   true mask is -1. */
static void ahd_homo_blocks(const short (*AHD_RESTRICT l0)[3], const short (*AHD_RESTRICT l1)[3],
                            char (*AHD_RESTRICT hm)[2], int n)
{
  if (n <= 0)
    return;
  const int T = LIBRAW_AHD_TILE;
  const int16x8_t z = vdupq_n_s16(0);

  /* Column -1 for lane 0 of the first block. */
  int16x8x3_t c0_prev, c1_prev;
  c0_prev.val[0] = vsetq_lane_s16(l0[-1][0], z, 7);
  c0_prev.val[1] = vsetq_lane_s16(l0[-1][1], z, 7);
  c0_prev.val[2] = vsetq_lane_s16(l0[-1][2], z, 7);
  c1_prev.val[0] = vsetq_lane_s16(l1[-1][0], z, 7);
  c1_prev.val[1] = vsetq_lane_s16(l1[-1][1], z, 7);
  c1_prev.val[2] = vsetq_lane_s16(l1[-1][2], z, 7);

  int16x8x3_t c0 = vld3q_s16((const int16_t *)l0);
  int16x8x3_t c1 = vld3q_s16((const int16_t *)l1);

  for (int k = 0; k < n; k++, l0 += 8, l1 += 8, hm += 8)
  {
    int16x8x3_t c0_next, c1_next;
    if (k + 1 < n)
    {
      c0_next = vld3q_s16((const int16_t *)(l0 + 8));
      c1_next = vld3q_s16((const int16_t *)(l1 + 8));
    }
    else
    {
      /* Last block: only column 8 is needed; a whole block could read past the row. */
      c0_next.val[0] = vsetq_lane_s16(l0[8][0], z, 0);
      c0_next.val[1] = vsetq_lane_s16(l0[8][1], z, 0);
      c0_next.val[2] = vsetq_lane_s16(l0[8][2], z, 0);
      c1_next.val[0] = vsetq_lane_s16(l1[8][0], z, 0);
      c1_next.val[1] = vsetq_lane_s16(l1[8][1], z, 0);
      c1_next.val[2] = vsetq_lane_s16(l1[8][2], z, 0);
    }

    /* Evaluate d=0 horizontal and d=1 vertical first to obtain (leps, el, eh) without
       holding all eight neighbour triplets live at once. */
    int16x8x3_t nb0_l, nb0_r;
    nb0_l.val[0] = vextq_s16(c0_prev.val[0], c0.val[0], 7);
    nb0_l.val[1] = vextq_s16(c0_prev.val[1], c0.val[1], 7);
    nb0_l.val[2] = vextq_s16(c0_prev.val[2], c0.val[2], 7);
    nb0_r.val[0] = vextq_s16(c0.val[0], c0_next.val[0], 1);
    nb0_r.val[1] = vextq_s16(c0.val[1], c0_next.val[1], 1);
    nb0_r.val[2] = vextq_s16(c0.val[2], c0_next.val[2], 1);

    uint16x8_t ld00, ld01, ld12, ld13;
    uint32x4_t abl00, abh00, abl01, abh01, abl12, abh12, abl13, abh13;
    ahd_homo_diff(c0, nb0_l, ld00, abl00, abh00);
    ahd_homo_diff(c0, nb0_r, ld01, abl01, abh01);
    ahd_homo_diff(c1, vld3q_s16((const int16_t *)(l1 - T)), ld12, abl12, abh12);
    ahd_homo_diff(c1, vld3q_s16((const int16_t *)(l1 + T)), ld13, abl13, abh13);

    /* ldXY/ablXY/abhXY: direction X, neighbour Y (0 left, 1 right, 2 up, 3 down). */
    uint16x8_t leps = vminq_u16(vmaxq_u16(ld00, ld01), vmaxq_u16(ld12, ld13));
    uint32x4_t el = vminq_u32(vmaxq_u32(abl00, abl01), vmaxq_u32(abl12, abl13));
    uint32x4_t eh = vminq_u32(vmaxq_u32(abh00, abh01), vmaxq_u32(abh12, abh13));

    /* n0/n1 = hm[0]/hm[1]: -mask + ... = 1 per true comparison. */
    uint16x8_t n0 = vsubq_u16(
        vreinterpretq_u16_s16(vnegq_s16(vreinterpretq_s16_u16(ahd_homo_cmp(ld00, abl00, abh00, leps, el, eh)))),
        ahd_homo_cmp(ld01, abl01, abh01, leps, el, eh));
    uint16x8_t n1 = vsubq_u16(
        vreinterpretq_u16_s16(vnegq_s16(vreinterpretq_s16_u16(ahd_homo_cmp(ld12, abl12, abh12, leps, el, eh)))),
        ahd_homo_cmp(ld13, abl13, abh13, leps, el, eh));

    uint16x8_t ld_t;
    uint32x4_t abl_t, abh_t;
    ahd_homo_diff(c0, vld3q_s16((const int16_t *)(l0 - T)), ld_t, abl_t, abh_t);
    n0 = vsubq_u16(n0, ahd_homo_cmp(ld_t, abl_t, abh_t, leps, el, eh));
    ahd_homo_diff(c0, vld3q_s16((const int16_t *)(l0 + T)), ld_t, abl_t, abh_t);
    n0 = vsubq_u16(n0, ahd_homo_cmp(ld_t, abl_t, abh_t, leps, el, eh));

    int16x8x3_t nb1_l, nb1_r;
    nb1_l.val[0] = vextq_s16(c1_prev.val[0], c1.val[0], 7);
    nb1_l.val[1] = vextq_s16(c1_prev.val[1], c1.val[1], 7);
    nb1_l.val[2] = vextq_s16(c1_prev.val[2], c1.val[2], 7);
    nb1_r.val[0] = vextq_s16(c1.val[0], c1_next.val[0], 1);
    nb1_r.val[1] = vextq_s16(c1.val[1], c1_next.val[1], 1);
    nb1_r.val[2] = vextq_s16(c1.val[2], c1_next.val[2], 1);
    ahd_homo_diff(c1, nb1_l, ld_t, abl_t, abh_t);
    n1 = vsubq_u16(n1, ahd_homo_cmp(ld_t, abl_t, abh_t, leps, el, eh));
    ahd_homo_diff(c1, nb1_r, ld_t, abl_t, abh_t);
    n1 = vsubq_u16(n1, ahd_homo_cmp(ld_t, abl_t, abh_t, leps, el, eh));

    /* Counts are 0..4; vst2 interleaves them into hm[i][0], hm[i][1]. */
    uint8x8x2_t out;
    out.val[0] = vmovn_u16(n0);
    out.val[1] = vmovn_u16(n1);
    vst2_u8((uint8_t *)hm, out);

    c0_prev = c0;
    c0 = c0_next;
    c1_prev = c1;
    c1 = c1_next;
  }
}

/* ahd_interpolate_combine_homogeneous_pixels() for n blocks of 8 pixels. The scalar code sums
   the homogeneity map over the 3x3 neighbourhood for each direction, then writes to the image
     the direction with the larger sum, or (rgb0 + rgb1) >> 1 for each channel if they are equal.

   Separable 3x3 homogeneity sum: add the three rows vertically first (each <= 4, so the
   vertical sum is <= 12 and fits in uint8_t), then slide horizontally with vext_u8 (the
   total is <= 36). vp/vc/vn are the previous, current and next columns' vertical sums;
   _a is direction 0 and _b direction 1. */
static void ahd_combine_blocks(ushort (*AHD_RESTRICT img)[4], const ushort (*AHD_RESTRICT r0)[3],
                               const ushort (*AHD_RESTRICT r1)[3], const char (*row0)[2], const char (*row1)[2],
                               const char (*row2)[2], int n)
{
  if (n <= 0)
    return;
  const uint8x8_t z8 = vdup_n_u8(0);
  uint8x8_t vp_a = vset_lane_u8((uint8_t)((uint8_t)row0[-1][0] + (uint8_t)row1[-1][0] + (uint8_t)row2[-1][0]), z8, 7);
  uint8x8_t vp_b = vset_lane_u8((uint8_t)((uint8_t)row0[-1][1] + (uint8_t)row1[-1][1] + (uint8_t)row2[-1][1]), z8, 7);

  uint8x8x2_t c0 = vld2_u8((const uint8_t *)row0);
  uint8x8x2_t c1 = vld2_u8((const uint8_t *)row1);
  uint8x8x2_t c2 = vld2_u8((const uint8_t *)row2);
  uint8x8_t vc_a = vadd_u8(vadd_u8(c0.val[0], c1.val[0]), c2.val[0]);
  uint8x8_t vc_b = vadd_u8(vadd_u8(c0.val[1], c1.val[1]), c2.val[1]);

  for (int k = 0; k < n; k++, img += 8, r0 += 8, r1 += 8, row0 += 8, row1 += 8, row2 += 8)
  {
    uint8x8_t vn_a, vn_b;
    if (k + 1 < n)
    {
      uint8x8x2_t n0 = vld2_u8((const uint8_t *)(row0 + 8));
      uint8x8x2_t n1 = vld2_u8((const uint8_t *)(row1 + 8));
      uint8x8x2_t n2 = vld2_u8((const uint8_t *)(row2 + 8));
      vn_a = vadd_u8(vadd_u8(n0.val[0], n1.val[0]), n2.val[0]);
      vn_b = vadd_u8(vadd_u8(n0.val[1], n1.val[1]), n2.val[1]);
    }
    else
    {
      vn_a = vset_lane_u8((uint8_t)((uint8_t)row0[8][0] + (uint8_t)row1[8][0] + (uint8_t)row2[8][0]), z8, 0);
      vn_b = vset_lane_u8((uint8_t)((uint8_t)row0[8][1] + (uint8_t)row1[8][1] + (uint8_t)row2[8][1]), z8, 0);
    }

    uint8x8_t s0 = vadd_u8(vadd_u8(vext_u8(vp_a, vc_a, 7), vc_a), vext_u8(vc_a, vn_a, 1));
    uint8x8_t s1 = vadd_u8(vadd_u8(vext_u8(vp_b, vc_b, 7), vc_b), vext_u8(vc_b, vn_b, 1));

    /* 8-bit masks sign-extended to 16 bits (0xff -> 0xffff). vhaddq_u16 is (a + b) >> 1
       without overflow. Channel 3 of the image is loaded and stored back unchanged, as the
       scalar memcpy/FORC3 leaves it. */
    uint16x8_t eq = vreinterpretq_u16_s16(vmovl_s8(vreinterpret_s8_u8(vceq_u8(s0, s1))));
    uint16x8_t gt = vreinterpretq_u16_s16(vmovl_s8(vreinterpret_s8_u8(vcgt_u8(s1, s0))));
    uint16x8x3_t a = vld3q_u16((const uint16_t *)r0), b = vld3q_u16((const uint16_t *)r1);
    uint16x8x4_t px = vld4q_u16((const uint16_t *)img);
    for (int c = 0; c < 3; c++)
      px.val[c] = vbslq_u16(eq, vhaddq_u16(a.val[c], b.val[c]), vbslq_u16(gt, b.val[c], a.val[c]));
    vst4q_u16((uint16_t *)img, px);

    vp_a = vc_a;
    vc_a = vn_a;
    vp_b = vc_b;
    vc_b = vn_b;
  }
}
} // namespace

/* -1 until first use, then 0 or 1. Read on every tile/row, so it is cached rather than
   looked up in the environment each time. Uses compiler atomic builtins so this file
   compiles cleanly even in strict C++98 mode without <atomic>. */
static int ahd_neon_state = -1;

bool libraw_ahd_neon_enabled()
{
#if defined(__GNUC__) || defined(__clang__)
  int s = __atomic_load_n(&ahd_neon_state, __ATOMIC_RELAXED);
#else
  int s = ahd_neon_state;
#endif
  if (s < 0)
  {
    s = getenv("LIBRAW_NO_NEON") == NULL ? 1 : 0;
#if defined(__GNUC__) || defined(__clang__)
    __atomic_store_n(&ahd_neon_state, s, __ATOMIC_RELAXED);
#else
    ahd_neon_state = s;
#endif
  }
  return s != 0;
}

void libraw_ahd_neon_set_enabled(bool on)
{
#if defined(__GNUC__) || defined(__clang__)
  __atomic_store_n(&ahd_neon_state, on ? 1 : 0, __ATOMIC_RELAXED);
#else
  ahd_neon_state = on ? 1 : 0;
#endif
}

bool libraw_ahd_neon_green_row(const ushort (*pix)[4], int w, int c, ushort (*oh)[3], ushort (*ov)[3], int n)
{
  if (c == 0)
    ahd_green_row_t<0>(pix, w, oh, ov, n);
  else if (c == 2)
    ahd_green_row_t<2>(pix, w, oh, ov, n);
  else
    return false;
  return true;
}

bool libraw_ahd_neon_rb_row(const ushort (*pix)[4], int w, ushort (*r0)[3], short (*l0)[3], ushort (*r1)[3],
                            short (*l1)[3], int count, int gp, int f, int cg, const float *cbrt,
                            const float (*xyz_cam)[4])
{
  if (count < 16 || (gp != 0 && gp != 1))
    return false;
  if (f == 0 && cg == 2)
    ahd_rb_row_dispatch_gp<0, 2>(pix, w, r0, l0, r1, l1, count, gp, cbrt, xyz_cam);
  else if (f == 2 && cg == 0)
    ahd_rb_row_dispatch_gp<2, 0>(pix, w, r0, l0, r1, l1, count, gp, cbrt, xyz_cam);
  else if (f == 0 && cg == 0)
    ahd_rb_row_dispatch_gp<0, 0>(pix, w, r0, l0, r1, l1, count, gp, cbrt, xyz_cam);
  else if (f == 2 && cg == 2)
    ahd_rb_row_dispatch_gp<2, 2>(pix, w, r0, l0, r1, l1, count, gp, cbrt, xyz_cam);
  else
    return false;
  return true;
}

void libraw_ahd_neon_homogeneity_row(const short (*l0)[3], const short (*l1)[3], char (*hm)[2], int count)
{
  if (count < 8)
    return;
  int n = count / 8;
  ahd_homo_blocks(l0, l1, hm, n);
  /* Leftover pixels: re-run one block ending at the row end. It recomputes some pixels from
     the same Lab input, so they get the same values. */
  if (count - 8 * n > 0)
  {
    int tail = count - 8;
    ahd_homo_blocks(l0 + tail, l1 + tail, hm + tail, 1);
  }
}

void libraw_ahd_neon_combine_row(ushort (*img)[4], const ushort (*r0)[3], const ushort (*r1)[3],
                                 const char (*hmap)[LIBRAW_AHD_TILE][2], int tr, int tc, int count)
{
  if (count < 8)
    return;
  const char(*row0)[2] = &hmap[tr - 1][tc];
  const char(*row1)[2] = &hmap[tr][tc];
  const char(*row2)[2] = &hmap[tr + 1][tc];
  int n = count / 8;
  ahd_combine_blocks(img, r0, r1, row0, row1, row2, n);
  /* Leftover pixels: re-run one block ending at the row end. The pixels it repeats are
     computed only from r0, r1 and the map, which it does not change, so they get the same
     values again. */
  if (count - 8 * n > 0)
  {
    int tail = count - 8;
    ahd_combine_blocks(img + tail, r0 + tail, r1 + tail, row0 + tail, row1 + tail, row2 + tail, 1);
  }
}

#endif
