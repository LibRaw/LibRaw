/* -*- C++ -*-
 * File: ahd_neon_test.cpp
 * Copyright 2026 LibRaw LLC (info@libraw.org)
 *
 LibRaw is free software; you can redistribute it and/or modify
 it under the terms of the one of two licenses as you choose:

1. GNU LESSER GENERAL PUBLIC LICENSE version 2.1
   (See file LICENSE.LGPL provided in LibRaw distribution archive for details).

2. COMMON DEVELOPMENT AND DISTRIBUTION LICENSE (CDDL) Version 1.0
   (See file LICENSE.CDDL provided in LibRaw distribution archive for details).

 */

/* Unit tests checking that AHD's NEON paths give exactly the scalar code's output.

   Each case runs twice from the same input: once with the NEON paths enabled, and once
   with libraw_ahd_neon_set_enabled(false) (scalar code only). Outputs must match byte
   for byte.

   Suites:
   1. Stage tests. Each AHD step (green, red/blue + CIELab, homogeneity map, combine) runs
      on identical input buffers and its own output is compared. This catches a
      difference in Lab or in the homogeneity map even where it would not change the final
      image, which is most of the time. Inputs: random data in every channel, smooth
      low-noise data, clipped and black blocks; colour matrices from identity to
      saturating; for the homogeneity map, full-range random Lab as well (squared
      differences past 2^31, sums past 2^32).
   2. End-to-end dcraw_process() on synthetic Bayer images in all four CFA phases, across
      sizes crossing tile boundaries and leaving odd/even/exact remainders, with random,
      smooth, high-contrast, clipped, dark and low-noise content, black levels, WB
      multipliers, and colour matrices from identity to extreme.
   3. Direct ahd_interpolate() on exact-sized buffers (for ASan bounds checking): tiny
      dimensions (11x11..35x35), every tile-seam width around 512 (506..529), vertical
      seams, multi-tile images, an 8-row 3-colour filter with F == CG, filters the NEON
      paths must leave to the scalar code (non-Bayer, green above green, 4 colours),
      channel 3 preservation, and saturating colour matrices.
   4. Any raw files given on the command line.

   Exits 77 (automake's "skipped") where the NEON paths are not built.

   Build & run:
     make -f Makefile.devel check
   or:
     c++ -O2 -I. test/ahd_neon_test.cpp lib/libraw_r.a -lz [-fopenmp] -o bin/ahd_neon_test
     ./bin/ahd_neon_test [raw files...] */

/* For the AHD step functions, which libraw.h declares only for library builds. */
#define LIBRAW_LIBRARY_BUILD
#include "libraw/libraw.h"
#include "internal/ahd_neon.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
#ifdef _OPENMP
#include <omp.h>
#endif

static void set_scalar(bool on)
{
#if LIBRAW_AHD_NEON_AVAILABLE
  libraw_ahd_neon_set_enabled(!on);
#else
  (void)on;
#endif
}

/* Small deterministic generator, so failures reproduce. */
static unsigned long long rng_state = 0x9E3779B97F4A7C15ull;
static unsigned rnd()
{
  rng_state ^= rng_state << 13;
  rng_state ^= rng_state >> 7;
  rng_state ^= rng_state << 17;
  return (unsigned)(rng_state >> 16);
}
static float rndf(float lo, float hi) { return lo + (hi - lo) * (rnd() & 0xffffff) / float(0xffffff); }

static int imin(int a, int b) { return a < b ? a : b; }
static int fc(unsigned filt, int row, int col) { return (filt >> ((((row) << 1 & 14) + ((col) & 1)) << 1)) & 3; }

static const int T = LIBRAW_AHD_TILE;
typedef ushort TileRgb[T][T][3];
typedef short TileLab[T][T][3];
typedef char TileHm[T][2];

/* Exposes ahd_interpolate() and its steps on a caller-supplied image. */
struct AhdTestLibRaw : public LibRaw
{
  void set_image(int w, int h, int cols, unsigned filt, const float cam[3][4], const ushort (*src)[4])
  {
    imgdata.sizes.width = imgdata.sizes.iwidth = imgdata.sizes.raw_width = (ushort)w;
    imgdata.sizes.height = imgdata.sizes.iheight = imgdata.sizes.raw_height = (ushort)h;
    imgdata.idata.colors = cols;
    imgdata.idata.filters = filt;
    memcpy(imgdata.color.rgb_cam, cam, sizeof(float) * 12);
    size_t n = (size_t)w * h;
    free(imgdata.image);
    imgdata.image = (ushort(*)[4])malloc(n * sizeof(ushort[4]));
    memcpy(imgdata.image, src, n * sizeof(ushort[4]));
  }
  void free_image()
  {
    free(imgdata.image);
    imgdata.image = NULL;
  }
  ~AhdTestLibRaw() { free_image(); }
  void run_ahd(ushort (*dst)[4])
  {
    ahd_interpolate();
    memcpy(dst, imgdata.image, (size_t)imgdata.sizes.width * imgdata.sizes.height * sizeof(ushort[4]));
  }
  void init_lab() { cielab(0, 0); }
  void green(int top, int left, TileRgb *rgb) { ahd_interpolate_green_h_and_v(top, left, rgb); }
  void rb(int top, int left, TileRgb *rgb, TileLab *lab)
  {
    ahd_interpolate_r_and_b_and_convert_to_cielab(top, left, rgb, lab);
  }
  void homo(int top, int left, TileLab *lab, TileHm *hm) { ahd_interpolate_build_homogeneity_map(top, left, lab, hm); }
  void combine(int top, int left, TileRgb *rgb, TileHm *hm)
  {
    ahd_interpolate_combine_homogeneous_pixels(top, left, rgb, hm);
  }
};

/* ---------------------------------------------------------------- stage tests */

struct StageStats
{
  int fails[4];     /* cases with a difference, per stage */
  int last_case[4]; /* case that last counted, so a case counts once per stage */
  int cur_case;
  bool printed[4];
};
static const char *stage_names[4] = {"green", "red/blue + Lab", "homogeneity map", "combine"};

static void stage_fail(StageStats &st, int stage, const char *fmt, int w, int h, unsigned filt, int d, int r, int c,
                       int a, int b)
{
  if (st.last_case[stage] != st.cur_case)
    st.fails[stage]++;
  st.last_case[stage] = st.cur_case;
  if (st.printed[stage])
    return;
  st.printed[stage] = true;
  printf("FAIL %s %dx%d filt=0x%08x ", stage_names[stage], w, h, filt);
  printf(fmt, d, r, c, a, b);
  printf("\n");
}

static void run_stage_case(AhdTestLibRaw &lr, StageStats &st, int w, int h, unsigned filt, int content, int matrix,
                           std::vector<char> &bn, std::vector<char> &bs)
{
  const size_t n = (size_t)w * h;
  std::vector<ushort> img(n * 4);
  for (int r = 0; r < h; r++)
    for (int c = 0; c < w; c++)
    {
      ushort *p = &img[((size_t)r * w + c) * 4];
      const int f = fc(filt, r, c);
      if (content == 0) /* random in every channel: catches reads of the wrong channel */
        for (int k = 0; k < 4; k++)
          p[k] = (ushort)(rnd() & 0xffff);
      else if (content == 1) /* smooth, low noise, per-channel gradients */
        p[f] = (ushort)(3000 + 20 * ((r + 2 * c + 97 * f) % 400) + (rnd() & 15));
      else /* clipped, black and random blocks */
      {
        const int b = (r / 7 + c / 5) % 3;
        p[f] = b == 0 ? 65535 : b == 1 ? 0 : (ushort)(rnd() & 0xffff);
      }
    }
  float cam[3][4];
  for (int i = 0; i < 3; i++)
    for (int j = 0; j < 4; j++)
      cam[i][j] = j == 3        ? 0.f
                  : matrix == 0 ? (i == j ? 1.f : 0.f)
                  : matrix == 1 ? (i == j ? rndf(1.2f, 1.8f) : rndf(-0.5f, 0.1f))
                  : matrix == 2 ? rndf(-3.f, 3.f)
                  : matrix == 3 ? rndf(-40.f, 40.f)
                                : rndf(-9000.f, 9000.f);
  lr.set_image(w, h, 3, filt, cam, (const ushort(*)[4]) & img[0]);
  lr.init_lab();

  const int top = 2, left = 2;
  TileRgb *rgb_n = (TileRgb *)&bn[0], *rgb_s = (TileRgb *)&bs[0];
  TileLab *lab_n = (TileLab *)&bn[12 * T * T], *lab_s = (TileLab *)&bs[12 * T * T];
  TileHm *hm_n = (TileHm *)&bn[24 * T * T], *hm_s = (TileHm *)&bs[24 * T * T];

  /* Green: compare the targets the scalar loop writes. */
  memset(&bn[0], 0x5a, bn.size());
  memset(&bs[0], 0x5a, bs.size());
  set_scalar(false);
  lr.green(top, left, rgb_n);
  set_scalar(true);
  lr.green(top, left, rgb_s);
  {
    const int rl = imin(top + T, h - 2), cl = imin(left + T, w - 2);
    bool bad = false;
    for (int d = 0; d < 2 && !bad; d++)
      for (int r = top; r < rl && !bad; r++)
        for (int c = left + (fc(filt, r, left) & 1); c < cl && !bad; c += 2)
          if (rgb_n[d][r - top][c - left][1] != rgb_s[d][r - top][c - left][1])
          {
            stage_fail(st, 0, "dir %d row %d col %d: %d vs %d", w, h, filt, d, r, c, rgb_n[d][r - top][c - left][1],
                       rgb_s[d][r - top][c - left][1]);
            bad = true;
          }
  }

  /* Red/blue + Lab, from the scalar green output in both. */
  memcpy(rgb_n, rgb_s, sizeof(TileRgb) * 2);
  set_scalar(false);
  lr.rb(top, left, rgb_n, lab_n);
  set_scalar(true);
  lr.rb(top, left, rgb_s, lab_s);
  {
    const int rl = imin(top + T - 1, h - 3), cl = imin(left + T - 1, w - 3);
    bool bad = false;
    for (int d = 0; d < 2 && !bad; d++)
      for (int r = top + 1; r < rl && !bad; r++)
        for (int c = left + 1; c < cl && !bad; c++)
          for (int k = 0; k < 3 && !bad; k++)
          {
            const int tr = r - top, tc = c - left;
            if (rgb_n[d][tr][tc][k] != rgb_s[d][tr][tc][k])
            {
              stage_fail(st, 1, "dir %d row %d col %d rgb: %d vs %d", w, h, filt, d, r, c, rgb_n[d][tr][tc][k],
                         rgb_s[d][tr][tc][k]);
              bad = true;
            }
            else if (lab_n[d][tr][tc][k] != lab_s[d][tr][tc][k])
            {
              stage_fail(st, 1, "dir %d row %d col %d Lab: %d vs %d", w, h, filt, d, r, c, lab_n[d][tr][tc][k],
                         lab_s[d][tr][tc][k]);
              bad = true;
            }
          }
  }

  /* Homogeneity map, from the scalar Lab output and from full-range random Lab. */
  for (int src = 0; src < 2; src++)
  {
    if (src == 1)
      for (size_t i = 0; i < 2 * (size_t)T * T * 3; i++)
        ((short *)lab_s)[i] = (short)(rnd() & 0xffff);
    memcpy(lab_n, lab_s, sizeof(TileLab) * 2);
    set_scalar(false);
    lr.homo(top, left, lab_n, hm_n);
    set_scalar(true);
    lr.homo(top, left, lab_s, hm_s);
    const int rl = imin(top + T - 2, h - 4), cl = imin(left + T - 2, w - 4);
    bool bad = false;
    for (int r = top + 2; r < rl && !bad; r++)
      for (int c = left + 2; c < cl && !bad; c++)
        for (int d = 0; d < 2 && !bad; d++)
          if (hm_n[r - top][c - left][d] != hm_s[r - top][c - left][d])
          {
            stage_fail(st, 2, src ? "random Lab, dir %d row %d col %d: %d vs %d" : "dir %d row %d col %d: %d vs %d", w,
                       h, filt, d, r, c, hm_n[r - top][c - left][d], hm_s[r - top][c - left][d]);
            bad = true;
          }
  }

  /* Combine, from random homogeneity counts and the scalar red/blue output, into the
     whole image (channel 3 included). */
  for (size_t i = 0; i < (size_t)T * T * 2; i++)
    ((char *)hm_s)[i] = (char)(rnd() % 5);
  memcpy(hm_n, hm_s, sizeof(TileHm) * T);
  memcpy(rgb_n, rgb_s, sizeof(TileRgb) * 2);
  std::vector<ushort> out_n(img), out_s(img);
  lr.set_image(w, h, 3, filt, cam, (const ushort(*)[4]) & img[0]);
  set_scalar(false);
  lr.combine(top, left, rgb_n, hm_n);
  memcpy(&out_n[0], lr.imgdata.image, n * sizeof(ushort[4]));
  lr.set_image(w, h, 3, filt, cam, (const ushort(*)[4]) & img[0]);
  set_scalar(true);
  lr.combine(top, left, rgb_s, hm_s);
  memcpy(&out_s[0], lr.imgdata.image, n * sizeof(ushort[4]));
  set_scalar(false);
  if (out_n != out_s)
  {
    size_t i = 0;
    while (out_n[i] == out_s[i])
      i++;
    stage_fail(st, 3, "ch %d row %d col %d: %d vs %d", w, h, filt, (int)(i % 4), (int)(i / 4 / w), (int)(i / 4 % w),
               out_n[i], out_s[i]);
  }
  lr.free_image();
}

static int run_stage_tests(int &cases)
{
  static const unsigned filters_list[] = {0x94949494u, 0x16161616u, 0x61616161u, 0x49494949u, 0x94169416u};
  static const int dims[][2] = {{600, 600}, {530, 60}, {60, 530}, {100, 100}, {41, 41}, {523, 37}, {22, 22}, {40, 24}};
  const int nfilts = (int)(sizeof(filters_list) / sizeof(filters_list[0]));
  const int ndims = (int)(sizeof(dims) / sizeof(dims[0]));
  std::vector<char> bn((size_t)26 * T * T), bs((size_t)26 * T * T);
  StageStats st;
  memset(&st, 0, sizeof(st));
  for (int s = 0; s < 4; s++)
    st.last_case[s] = -1;
  AhdTestLibRaw lr;
  int n = 0;
  for (int fi = 0; fi < nfilts; fi++)
    for (int di = 0; di < ndims; di++)
      for (int content = 0; content < 3; content++)
        for (int rep = 0; rep < 2; rep++)
        {
          st.cur_case = n;
          run_stage_case(lr, st, dims[di][0], dims[di][1], filters_list[fi], content, (fi + di + content + rep) % 5, bn,
                         bs);
          n++;
        }
  cases += n;
  int failures = 0;
  for (int s = 0; s < 4; s++)
  {
    if (st.fails[s])
      printf("FAIL stage %s: %d of %d cases differ\n", stage_names[s], st.fails[s], n);
    failures += st.fails[s];
  }
  if (!failures)
    printf("ok   stage suite (%d cases x 4 stages)\n", n);
  return failures;
}

/* ---------------------------------------------------------------- end to end */

struct Case
{
  std::string name;
  std::vector<unsigned char> data; /* 16-bit samples */
  int w, h;
  unsigned char pattern;
  unsigned black;
  float cam[3][4];
  float mul[4];
};

static bool decode(const Case *c, const char *file, std::vector<unsigned short> &out, int &w, int &h)
{
  LibRaw lr;
  libraw_output_params_t &p = lr.imgdata.params;
  p.user_qual = 3; /* AHD */
  p.output_color = 0;
  p.output_bps = 16;
  p.no_auto_bright = 1;
  p.gamm[0] = p.gamm[1] = 1;
  int e = c ? lr.open_bayer(&c->data[0], (unsigned)c->data.size(), (unsigned short)c->w, (unsigned short)c->h, 0, 0, 0,
                            0, 0, c->pattern, 0, 0, c->black)
            : lr.open_file(file);
  if (e == LIBRAW_SUCCESS)
    e = lr.unpack();
  if (e != LIBRAW_SUCCESS)
  {
    printf("  cannot open: %s\n", libraw_strerror(e));
    return false;
  }
  if (c)
  {
    /* dcraw_process() starts from the copy in rawdata, so set the matrix there too. */
    memcpy(lr.imgdata.color.rgb_cam, c->cam, sizeof c->cam);
    memcpy(lr.imgdata.rawdata.color.rgb_cam, c->cam, sizeof c->cam);
    memcpy(p.user_mul, c->mul, sizeof c->mul);
  }
  if ((e = lr.dcraw_process()) != LIBRAW_SUCCESS)
  {
    printf("  cannot process: %s\n", libraw_strerror(e));
    return false;
  }
  if (c && memcmp(lr.imgdata.color.rgb_cam, c->cam, sizeof c->cam))
  {
    printf("  colour matrix was not used\n");
    return false;
  }
  /* The output image, through the public API: a few layouts (Fuji's rotated sensors)
     change the image size after interpolation. */
  libraw_processed_image_t *img = lr.dcraw_make_mem_image(&e);
  if (!img)
  {
    printf("  cannot make image: %s\n", libraw_strerror(e));
    return false;
  }
  w = img->width;
  h = img->height;
  const unsigned short *px = (const unsigned short *)img->data;
  out.assign(px, px + img->data_size / 2);
  LibRaw::dcraw_clear_mem(img);
  return true;
}

static int check_e2e(const Case *c, const char *file, const std::string &name)
{
  std::vector<unsigned short> simd, scalar;
  int w = 0, h = 0, w2 = 0, h2 = 0;
  set_scalar(false);
  bool ok1 = decode(c, file, simd, w, h);
  set_scalar(true);
  bool ok2 = decode(c, file, scalar, w2, h2);
  set_scalar(false);
  if (!ok1 || !ok2)
  {
    printf("%s %s\n", c ? "FAIL" : "SKIP", name.c_str());
    return c ? 1 : 0;
  }
  if (w != w2 || h != h2 || simd != scalar)
  {
    size_t i = 0;
    while (i < simd.size() && i < scalar.size() && simd[i] == scalar[i])
      i++;
    printf("FAIL %s (%dx%d): first difference at row %d col %d channel %d: %u vs %u\n", name.c_str(), w, h,
           (int)(i / 3 / w), (int)(i / 3 % w), (int)(i % 3), i < simd.size() ? simd[i] : 0,
           i < scalar.size() ? scalar[i] : 0);
    return 1;
  }
  return 0;
}

static int run_e2e_tests(int &cases)
{
  static const unsigned char patterns[4] = {LIBRAW_OPENBAYER_RGGB, LIBRAW_OPENBAYER_BGGR, LIBRAW_OPENBAYER_GRBG,
                                            LIBRAW_OPENBAYER_GBRG};
  static const char *pattern_names[4] = {"RGGB", "BGGR", "GRBG", "GBRG"};
  static const char *content_names[6] = {"random", "smooth", "edges", "clipped", "dark", "low-noise"};
  static const int sizes[][2] = {{35, 33},  {38, 34},  {64, 48},    {517, 389},
                                 {528, 36}, {537, 41}, {1031, 777}, {2053, 1029}};
  const int nsizes = (int)(sizeof(sizes) / sizeof(sizes[0]));
  int failures = 0, n = 0;
  for (int si = 0; si < nsizes; si++)
    for (int pi = 0; pi < 4; pi++)
      for (int ci = 0; ci < 6; ci++)
      {
        Case c;
        c.w = sizes[si][0];
        c.h = sizes[si][1];
        c.pattern = patterns[pi];
        c.black = (ci == 4) ? 2048 : (rnd() & 1) * 512;
        c.data.resize((size_t)c.w * c.h * 2);
        for (int y = 0; y < c.h; y++)
          for (int x = 0; x < c.w; x++)
          {
            unsigned v;
            switch (ci)
            {
            case 0:
              v = rnd() & 0xffff;
              break;
            case 1:
              v = (unsigned)(20000 + 15000 * ((x * 7 + y * 3) % 997) / 997.0);
              break;
            case 2:
              v = ((x / 3 + y / 5) & 1) ? 60000 : 300 + (rnd() & 255);
              break;
            case 3:
              v = ((x / 40 + y / 40) & 1) ? 65535 : rnd() & 0xffff;
              break;
            case 4:
              v = 2048 + (rnd() & 1023);
              break;
            default: /* gentle colour gradients with a little noise, like real images */
              v = 4000 + 12 * ((x + 2 * y + 131 * ((x & 1) + 2 * (y & 1))) % 600) + (rnd() & 15);
              break;
            }
            c.data[2 * ((size_t)y * c.w + x)] = (unsigned char)(v & 0xff);
            c.data[2 * ((size_t)y * c.w + x) + 1] = (unsigned char)(v >> 8);
          }
        int matrix = (si * 4 + pi + ci) % 3;
        for (int i = 0; i < 3; i++)
          for (int j = 0; j < 4; j++)
            c.cam[i][j] = j == 3        ? 0.f
                          : matrix == 0 ? (i == j ? 1.f : 0.f)
                          : matrix == 1 ? (i == j ? rndf(1.2f, 1.8f) : rndf(-0.5f, 0.1f))
                                        : rndf(-3.f, 3.f);
        for (int j = 0; j < 4; j++)
          c.mul[j] = rndf(0.5f, 3.f);
        c.mul[3] = c.mul[1];
        char namebuf[128];
        snprintf(namebuf, sizeof(namebuf), "%s %s %dx%d matrix%d", pattern_names[pi], content_names[ci], c.w, c.h,
                 matrix);
        failures += check_e2e(&c, NULL, std::string(namebuf));
        n++;
      }
  cases += n;
  if (!failures)
    printf("ok   end-to-end open_bayer suite (%d cases)\n", n);
  return failures;
}

/* ---------------------------------------------------------------- direct ahd_interpolate() */

static int run_direct_tests(int &cases)
{
  static const unsigned filters_list[] = {
      0x94949494u, /* RGGB */
      0x16161616u, /* BGGR */
      0x61616161u, /* GRBG */
      0x49494949u, /* GBRG */
      0x94169416u, /* 8-row 3-colour filter with F == CG (<0,0> and <2,2> instantiations) */
      0x04949494u, /* non-Bayer 3-colour filter: must stay scalar */
      0x91919191u, /* green above green (G R / G B columns): must stay scalar */
      0x94949494u  /* 4 colours (cols = 4 below): must stay scalar */
  };
  static const int filter_cols[] = {3, 3, 3, 3, 3, 3, 3, 4};
  static const int dims[][2] = {
      {11, 11},  {11, 40},  {40, 11},  {12, 12},   {13, 13},   {14, 14},   {15, 15},   {16, 16},  {17, 17},  {18, 18},
      {19, 19},  {20, 20},  {21, 21},  {22, 22},   {23, 23},   {24, 24},   {25, 25},   {31, 31},  {32, 32},  {33, 33},
      {34, 34},  {35, 35},  {506, 12}, {507, 12},  {508, 12},  {509, 12},  {510, 12},  {511, 12}, {512, 12}, {513, 12},
      {514, 12}, {515, 12}, {516, 12}, {517, 12},  {518, 12},  {519, 12},  {520, 12},  {521, 12}, {522, 12}, {523, 12},
      {524, 12}, {525, 12}, {526, 12}, {527, 12},  {528, 12},  {529, 12},  {12, 513},  {12, 514}, {12, 515}, {12, 516},
      {12, 517}, {12, 518}, {12, 525}, {518, 518}, {523, 525}, {1020, 14}, {1021, 14}, {1025, 14}};
  const int ndims = (int)(sizeof(dims) / sizeof(dims[0]));
  const int nfilts = (int)(sizeof(filters_list) / sizeof(filters_list[0]));

  int failures = 0;
  AhdTestLibRaw lr;
#ifdef _OPENMP
  const int max_threads = omp_get_max_threads();
#endif

  for (int di = 0; di < ndims; di++)
  {
    const int w = dims[di][0], h = dims[di][1];
    const size_t n = (size_t)w * h;
    std::vector<ushort> src(n * 4), out_neon(n * 4), out_scal(n * 4);

    for (int fi = 0; fi < nfilts; fi++)
    {
      const unsigned filt = filters_list[fi];
      const int cols = filter_cols[fi];
      const int mode = (di + fi) % 5;

      for (size_t i = 0; i < n; i++)
        for (int c = 0; c < 4; c++)
          src[i * 4 + c] = (mode == 0)   ? (ushort)(rnd() & 0xffff)
                           : (mode == 1) ? (((i + c) & 1) ? 65535 : 0)
                           : (mode == 2) ? (ushort)65535
                           : (mode == 3) ? (ushort)0
                                         : (c == 3 ? (ushort)0xBEEF : (ushort)(rnd() & 0xffff));

      float cam[3][4];
      for (int r = 0; r < 3; r++)
        for (int c = 0; c < 4; c++)
          cam[r][c] = (c == 3)      ? 0.f
                      : (mode == 1) ? (r == c ? 100.f : -100.f)
                      : (mode == 2) ? rndf(-9000.f, 9000.f)
                                    : rndf(-3.f, 3.f);

#ifdef _OPENMP
      /* With filters other than the four Bayer phases, the scalar AHD reads channels
         that a neighbouring tile's combine step writes, so its result depends on tile
         order: run those single-threaded. */
      omp_set_num_threads(fi < 4 ? max_threads : 1);
#endif
      set_scalar(false);
      lr.set_image(w, h, cols, filt, cam, (const ushort(*)[4]) & src[0]);
      lr.run_ahd((ushort(*)[4]) & out_neon[0]);
      set_scalar(true);
      lr.set_image(w, h, cols, filt, cam, (const ushort(*)[4]) & src[0]);
      lr.run_ahd((ushort(*)[4]) & out_scal[0]);
      set_scalar(false);
      lr.free_image();

      cases++;
      if (out_neon != out_scal)
      {
        size_t i = 0;
        while (i < out_neon.size() && out_neon[i] == out_scal[i])
          i++;
        printf("FAIL direct %dx%d filt=0x%08x cols=%d mode=%d at row %d col %d ch %d: %u vs %u\n", w, h, filt, cols,
               mode, (int)(i / 4 / w), (int)(i / 4 % w), (int)(i % 4), out_neon[i], out_scal[i]);
        failures++;
      }
    }
  }
#ifdef _OPENMP
  omp_set_num_threads(max_threads);
#endif
  if (!failures)
    printf("ok   direct boundary/filter suite (%d cases)\n", ndims * nfilts);
  return failures;
}

int main(int argc, char **argv)
{
#if !LIBRAW_AHD_NEON_AVAILABLE
  (void)argc;
  (void)argv;
  printf("SKIP: the AHD NEON paths are not built on this platform\n");
  return 77;
#else
  int failures = 0, cases = 0;
  failures += run_stage_tests(cases);
  failures += run_e2e_tests(cases);
  failures += run_direct_tests(cases);
  for (int a = 1; a < argc; a++)
  {
    int f = check_e2e(NULL, argv[a], argv[a]);
    if (!f)
      printf("ok   %s\n", argv[a]);
    failures += f;
    cases++;
  }
  printf("%d of %d cases differ\n", failures, cases);
  return failures ? 1 : 0;
#endif
}
