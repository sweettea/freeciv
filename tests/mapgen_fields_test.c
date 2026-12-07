/***********************************************************************
 Freeciv - Copyright (C) 2026 - The Freeciv Project
   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; either version 2, or (at your option)
   any later version.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.
***********************************************************************/

/* Unit test of the FIELDS map generator's arithmetic
 * (server/generator/fields_math.c) on small hand-made maps. It links
 * no Freeciv library: the arithmetic must not need one. */

#ifdef HAVE_CONFIG_H
#include <fc_config.h>
#endif

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

/* utility */
#include "log.h"                /* __FC_LINE__ */

/* server/generator */
#include "fields_math.h"

static int failures = 0;

#define CHECK(cond)                                                      \
  do {                                                                   \
    if (!(cond)) {                                                       \
      fprintf(stderr, "%s:%d: check failed: %s\n",                       \
              __FILE__, __FC_LINE__, #cond);                             \
      failures++;                                                        \
    }                                                                    \
  } while (FALSE)

#define CLOSE(a, b) (fabs((double) (a) - (double) (b)) < 1e-4)

/* A row of tiles, each joined to the next by the west (3) and east (4)
 * slots of the neighbour table. */
static void make_row(int *adj, int n)
{
  int i, d;

  for (i = 0; i < n; i++) {
    for (d = 0; d < FIELDS_DIRS; d++) {
      adj[i * FIELDS_DIRS + d] = -1;
    }
    adj[i * FIELDS_DIRS + 3] = i > 0 ? i - 1 : -1;
    adj[i * FIELDS_DIRS + 4] = i < n - 1 ? i + 1 : -1;
  }
}

/**********************************************************************//**
  Ranks spread evenly over [0, 1], ties in index order, masks respected.
**************************************************************************/
static void test_rank(void)
{
  float in[4] = { 3.0, 1.0, 2.0, 1.0 };
  float out[4] = { -1.0, -1.0, -1.0, -1.0 };
  bool mask[4] = { TRUE, FALSE, TRUE, TRUE };

  CHECK(fields_rank(in, nullptr, 4, out));
  CHECK(CLOSE(out[0], 1.0));
  CHECK(CLOSE(out[1], 0.0));            /* Equal to tile 3; lower index */
  CHECK(CLOSE(out[2], 2.0 / 3.0));
  CHECK(CLOSE(out[3], 1.0 / 3.0));

  out[1] = -1.0;
  CHECK(fields_rank(in, mask, 4, out));
  CHECK(CLOSE(out[0], 1.0));
  CHECK(CLOSE(out[1], -1.0));           /* Outside the mask: untouched */
  CHECK(CLOSE(out[2], 0.5));
  CHECK(CLOSE(out[3], 0.0));

  CHECK(fields_rank(in, nullptr, 1, out));
  CHECK(CLOSE(out[0], 0.5));
}

/**********************************************************************//**
  Ranks by a first key, ties by a second before the index: tiles 1 and 3
  tie at 0 in the first key and are ordered by the second, against their
  index; tile 0 stays last whatever its second key. Output may be an
  input.
**************************************************************************/
static void test_rank_by(void)
{
  float first[4] = { 2.0, 0.0, 1.0, 0.0 };
  float second[4] = { -5.0, 0.7, 9.0, 0.2 };
  float out[4];

  CHECK(fields_rank_by(first, second, nullptr, 4, out));
  CHECK(CLOSE(out[3], 0.0));            /* Tie, lower second key */
  CHECK(CLOSE(out[1], 1.0 / 3.0));
  CHECK(CLOSE(out[2], 2.0 / 3.0));
  CHECK(CLOSE(out[0], 1.0));            /* First key decides */

  CHECK(fields_rank_by(first, second, nullptr, 4, second));
  CHECK(CLOSE(second[3], 0.0) && CLOSE(second[0], 1.0));
}

/**********************************************************************//**
  Shares by rank, worked by hand: weights 1, 0 and 3 split the ranks
  at a quarter, the kind of no weight taking none; weights 3 and 1 at
  three quarters; no weight, no kind.
**************************************************************************/
static void test_pick_share(void)
{
  int weight[3] = { 1, 0, 3 }, uneven[2] = { 3, 1 }, none[2] = { 0, 0 };

  CHECK(fields_pick_share(0.0, weight, 3) == 0);
  CHECK(fields_pick_share(0.24, weight, 3) == 0);
  CHECK(fields_pick_share(0.26, weight, 3) == 2);
  CHECK(fields_pick_share(1.0, weight, 3) == 2);
  CHECK(fields_pick_share(0.5, uneven, 2) == 0);
  CHECK(fields_pick_share(0.76, uneven, 2) == 1);
  CHECK(fields_pick_share(0.5, none, 2) == -1);
}

/**********************************************************************//**
  Relief left: an uncut crest keeps its relief (tile 0), a half-cut one
  half (tile 1), a cut below nothing keeps nothing (tile 2); height
  gained is no gain of relief (tile 3); land with no height before has
  none (tile 4), nor land the ranges never raised (tile 5).
**************************************************************************/
static void test_relief_left(void)
{
  float relief[6] = { 0.8, 0.8, 0.8, 0.5, 0.9, 0.0 };
  float before[6] = { 0.9, 0.6, 0.4, 0.3, 0.0, 0.5 };
  float after[6] = { 0.9, 0.3, -0.1, 0.6, 0.2, 0.5 };
  float out[6];

  fields_relief_left(relief, before, after, 6, out);
  CHECK(CLOSE(out[0], 0.8));
  CHECK(CLOSE(out[1], 0.4));
  CHECK(CLOSE(out[2], 0.0));
  CHECK(CLOSE(out[3], 0.5));
  CHECK(CLOSE(out[4], 0.0));
  CHECK(CLOSE(out[5], 0.0));
}

/**********************************************************************//**
  Mean of the neighbours, missing ones left out.
**************************************************************************/
static void test_smooth(void)
{
  int adj[3 * FIELDS_DIRS];
  struct fields_grid grid = { 3, adj };
  float v[3] = { 0.0, 3.0, 0.0 };

  make_row(adj, 3);
  CHECK(fields_smooth(&grid, 1, v));
  CHECK(CLOSE(v[0], 1.5));
  CHECK(CLOSE(v[1], 1.0));
  CHECK(CLOSE(v[2], 1.5));
}

/**********************************************************************//**
  Noise is standardized, repeatable, and has no seam across a wrap.
**************************************************************************/
static void test_noise(void)
{
  enum { W = 64, H = 32, N = W * H + 2, OCT = 4 };
  static float x[N], y[N], white[N * OCT], a[N], b[N];
  struct fields_plane plane = { N, x, y, W, H, TRUE, FALSE };
  float weights[OCT] = { 0.125, 0.25, 0.5, 1.0 };
  double mean = 0.0, var = 0.0, step = 0.0;
  int i;

  for (i = 0; i < W * H; i++) {
    x[i] = i % W;
    y[i] = i / W;
  }
  /* Two probes a hair either side of the seam, on row 10. */
  x[N - 2] = W - 0.001;
  x[N - 1] = 0.0;
  y[N - 2] = y[N - 1] = 10.0;
  srand(7);
  for (i = 0; i < N * OCT; i++) {
    white[i] = (float) rand() / RAND_MAX;
  }

  CHECK(fields_noise(&plane, white, OCT, weights, a));
  CHECK(fields_noise(&plane, white, OCT, weights, b));
  for (i = 0; i < N; i++) {
    mean += a[i];
    var += a[i] * a[i];
    CHECK(a[i] == b[i]);
  }
  mean /= N;
  var = var / N - mean * mean;
  CHECK(fabs(mean) < 1e-3);
  CHECK(fabs(var - 1.0) < 1e-3);

  /* Across the seam the field moves no more than between neighbours. */
  for (i = 0; i < W * H; i++) {
    if (i % W > 0) {
      step = fmax(step, fabs(a[i] - a[i - 1]));
    }
  }
  CHECK(fabs(a[N - 2] - a[N - 1]) < 0.01 * step + 1e-3);
}

/**********************************************************************//**
  Octaves fit the extent and peak at the feature size, worked by hand.
**************************************************************************/
static void test_octaves(void)
{
  float w[8];

  float prev[8];
  int i, k, n, prev_n;

  /* Lattices 2, 4, 8, 16, 32, 64 fit in 100; the feature is octave 3.
   * The 64 lattice has come in by log2(100) - 6 = 0.644. */
  CHECK(fields_octaves(100.0, 16.0, 0.5, 0.25, 8, w) == 6);
  CHECK(CLOSE(w[0], 0.125) && CLOSE(w[1], 0.25) && CLOSE(w[2], 0.5));
  CHECK(CLOSE(w[3], 1.0));
  CHECK(CLOSE(w[4], 0.25) && CLOSE(w[5], 0.0625 * (log2(100.0) - 6.0)));

  /* A feature between octaves: 24 tiles is octave 3.585, so octave 3
   * has 0.5^0.585 = 2/3 and octave 4 0.5^0.415 = 3/4. The 256 lattice
   * has only just begun to fit. */
  CHECK(fields_octaves(256.0, 24.0, 0.5, 0.5, 8, w) == 8);
  CHECK(CLOSE(w[3], 2.0 / 3.0) && CLOSE(w[4], 0.75));
  CHECK(CLOSE(w[6], 0.1875) && CLOSE(w[7], 0.0));

  /* A map smaller than the feature: the feature is taken as half the
   * extent, 10 tiles, octave 2.32: weights 1/5, 2/5, 4/5 below, and the
   * 16 lattice, 0.32 into its fade, beyond. */
  CHECK(fields_octaves(20.0, 128.0, 0.5, 0.25, 8, w) == 4);
  CHECK(CLOSE(w[0], 0.2) && CLOSE(w[1], 0.4) && CLOSE(w[2], 0.8));
  CHECK(CLOSE(w[3], pow(0.25, 4.0 - log2(10.0)) * (log2(20.0) - 4.0)));

  /* A lattice as long as the extent fits, with no weight yet. */
  CHECK(fields_octaves(64.0, 16.0, 0.5, 0.5, 8, w) == 6);
  CHECK(CLOSE(w[5], 0.0));

  /* No jump: small steps of extent or feature move every weight a
   * little, across the sizes where octaves come in or the feature
   * passes from one octave to the next. */
  for (k = 0; k < 2; k++) {
    prev_n = 0;
    for (i = 0; i < 1200; i++) {
      float extent = k == 0 ? 20.0 * pow(1.003, i) : 300.0;
      float feature = k == 0 ? 16.0 : 3.0 * pow(1.003, i);
      int j;

      n = fields_octaves(extent, feature, 0.6, 0.5, 8, w);
      for (j = n; j < 8; j++) {
        w[j] = 0.0;
      }
      for (j = 0; i > 0 && j < 8; j++) {
        CHECK(fabs(w[j] - prev[j]) < 0.03);
      }
      for (j = 0; j < 8; j++) {
        prev[j] = w[j];
      }
      CHECK(n >= prev_n);
      prev_n = n;
    }
  }

  /* The cap on octaves holds; a tiny map still has one. */
  CHECK(fields_octaves(1000.0, 16.0, 0.5, 0.5, 4, w) == 4);
  CHECK(fields_octaves(1.0, 16.0, 0.5, 0.5, 4, w) == 1);
  CHECK(CLOSE(w[0], 1.0));
}

/**********************************************************************//**
  Ridges peak where the noise crosses zero and vanish at the width.
**************************************************************************/
static void test_ridges(void)
{
  float v[5] = { 0.0, 0.2, -0.2, 0.4, -1.0 };

  fields_ridges(v, 5, 0.4, v);
  CHECK(CLOSE(v[0], 1.0));
  CHECK(CLOSE(v[1], 0.5) && CLOSE(v[2], 0.5));
  CHECK(CLOSE(v[3], 0.0) && CLOSE(v[4], 0.0));
}

/**********************************************************************//**
  Upwind neighbours on a 3x3 grid wrapping east-west: the closest
  direction, the dithered choice between two, the wrap, and calm.
**************************************************************************/
static void test_upwind(void)
{
  enum { N = 9 };
  float x[N], y[N], wx[N], wy[N], dither[N];
  struct fields_plane plane = { N, x, y, 3, 3, TRUE, FALSE };
  int adj[N * FIELDS_DIRS], up[N], i;

  for (i = 0; i < N; i++) {
    int d = 0, dx, dy;

    x[i] = i % 3;
    y[i] = i / 3;
    for (dy = -1; dy <= 1; dy++) {
      for (dx = -1; dx <= 1; dx++) {
        int ny = i / 3 + dy;

        if (dx == 0 && dy == 0) {
          continue;
        }
        adj[i * FIELDS_DIRS + d++]
          = (ny < 0 || ny > 2) ? -1 : ny * 3 + (i % 3 + dx + 3) % 3;
      }
    }
    wx[i] = 1.0;
    wy[i] = 0.0;
    dither[i] = 0.99;
  }

  /* Due east: from the west, whatever the dither; across the wrap. */
  fields_upwind(&plane, adj, wx, wy, dither, up);
  CHECK(up[4] == 3);
  CHECK(up[3] == 5);

  /* Three eighths of the way from west to north-west: north-west
   * three times in four. */
  wy[4] = tan(3 * M_PI / 16);
  dither[4] = 0.74;
  fields_upwind(&plane, adj, wx, wy, dither, up);
  CHECK(up[4] == 0);
  dither[4] = 0.76;
  fields_upwind(&plane, adj, wx, wy, dither, up);
  CHECK(up[4] == 3);

  /* A quarter of the way: west three times in four. */
  wy[4] = tan(M_PI / 16);
  dither[4] = 0.74;
  fields_upwind(&plane, adj, wx, wy, dither, up);
  CHECK(up[4] == 3);
  dither[4] = 0.76;
  fields_upwind(&plane, adj, wx, wy, dither, up);
  CHECK(up[4] == 0);

  /* Calm air has no upwind tile; nor does wind from off the map. */
  wx[4] = wy[4] = 0.0;
  wx[1] = 0.0;
  wy[1] = 1.0;
  fields_upwind(&plane, adj, wx, wy, dither, up);
  CHECK(up[4] == -1);
  CHECK(up[1] == -1);
}

/**********************************************************************//**
  Winds turned to within 30 degrees of the x axis, worked by hand: an
  angle a off the axis becomes 30 * tanh(a / 30) degrees, strength and
  signs kept.
**************************************************************************/
static void test_wind_limit(void)
{
  float limit = M_PI / 6.0;
  float wx[7] = { 1.0, -2.0, 0.0, cos(M_PI / 18.0), -1.0, 0.0, 0.0 };
  float wy[7] = { 0.0, 0.0, 1.0, -sin(M_PI / 18.0), -1.0, 0.0, -3.0 };
  float a;
  int i;

  fields_wind_limit(wx, wy, 7, limit);
  /* Along the axis: unchanged, either way. */
  CHECK(CLOSE(wx[0], 1.0) && CLOSE(wy[0], 0.0));
  CHECK(CLOSE(wx[1], -2.0) && CLOSE(wy[1], 0.0));
  /* Across it: to 30 tanh(3) = 29.85 degrees, toward +x. */
  a = limit * tanh(3.0);
  CHECK(CLOSE(wx[2], cos(a)) && CLOSE(wy[2], sin(a)));
  /* 10 degrees off: to 30 tanh(1/3) = 9.645 degrees, still southward. */
  a = limit * tanh(1.0 / 3.0);
  CHECK(CLOSE(wx[3], cos(a)) && CLOSE(wy[3], -sin(a)));
  CHECK(fabs(atan2(-wy[3], wx[3]) * 180.0 / M_PI - 9.645) < 0.01);
  /* 45 degrees off, toward -x and -y: to 27.15 degrees, length kept. */
  a = limit * tanh(1.5);
  CHECK(CLOSE(wx[4], -sqrt(2.0) * cos(a))
        && CLOSE(wy[4], -sqrt(2.0) * sin(a)));
  /* Calm stays calm. */
  CHECK(wx[5] == 0.0 && wy[5] == 0.0);
  /* Straight down: toward +x, length 3, under the limit. */
  CHECK(wx[6] > 0.0 && wy[6] < 0.0
        && CLOSE(sqrt(wx[6] * wx[6] + wy[6] * wy[6]), 3.0));

  /* No wind of any direction ends beyond the limit. */
  for (i = 0; i < 360; i++) {
    float x = cos(i * M_PI / 180.0), y = sin(i * M_PI / 180.0);

    fields_wind_limit(&x, &y, 1, limit);
    CHECK(atan2(fabs(y), fabs(x)) < limit);
  }
}

/**********************************************************************//**
  Rain shadow on a row with the wind from the west, worked by hand:
  water, then land of heights 0, 0, 0.5, 0, 0.
**************************************************************************/
static void test_rain_shadow(void)
{
  float height[6] = { 0.0, 0.0, 0.0, 0.5, 0.0, 0.0 };
  bool water[6] = { TRUE, FALSE, FALSE, FALSE, FALSE, FALSE };
  int upwind[6] = { -1, 0, 1, 2, 3, 4 };
  struct fields_rain_params p = {
    .reach = 10, .inland = 0.5, .mixing = 0.1,
    .shadow = 1.0, .orographic = 2.0
  };
  float rain[6];

  CHECK(fields_rain_shadow(height, water, upwind, 6, &p, rain));
  CHECK(CLOSE(rain[0], 1.0));
  CHECK(CLOSE(rain[1], 1.0));             /* Straight off the sea */
  CHECK(CLOSE(rain[2], 0.95));            /* A tenth of the way to 0.5 */
  CHECK(CLOSE(rain[3], 0.905 * 2.0));     /* Windward: rise 0.5 */
  CHECK(CLOSE(rain[4], 0.8645 * 0.5));    /* Lee: half rained out */
  CHECK(CLOSE(rain[5], 0.43225 + 0.1 * (0.5 - 0.43225))); /* Recharge */

  /* No water within reach: the air starts as inland air and stays. */
  water[0] = FALSE;
  p.reach = 2;
  CHECK(fields_rain_shadow(height, water, upwind, 6, &p, rain));
  CHECK(CLOSE(rain[0], 0.5));
  CHECK(CLOSE(rain[2], 0.5));
}

/**********************************************************************//**
  Flow routing on a row (water, then heights 0.3, 0.1, 0.5, 0.2) worked
  by hand, and on a random grid: every reached land tile drains to water
  without a loop, and flow grows downstream.
**************************************************************************/
static void test_flow(void)
{
  enum { W = 20, H = 15, N = W * H };
  float height[5] = { 0.0, 0.3, 0.1, 0.5, 0.2 };
  bool water[5] = { TRUE, FALSE, FALSE, FALSE, FALSE };
  float rain[5] = { 0.0, 1.0, 1.0, 1.0, 1.0 };
  int adj[5 * FIELDS_DIRS], down[5], order[5], count;
  float filled[5], flow[5];
  static float gh[N], gfilled[N], grain[N], gflow[N];
  static bool gwater[N];
  static int gadj[N * FIELDS_DIRS], gdown[N], gorder[N];
  int i, gcount;

  make_row(adj, 5);
  CHECK(fields_flow(height, water, adj, 5, filled, down, order, &count));
  CHECK(count == 4);
  CHECK(order[0] == 1 && order[1] == 2 && order[2] == 3 && order[3] == 4);
  CHECK(down[0] == -1 && down[1] == 0 && down[2] == 1 && down[3] == 2
        && down[4] == 3);
  CHECK(CLOSE(filled[2], 0.3));           /* A pit 0.2 deep */
  CHECK(CLOSE(filled[4], 0.5));           /* A pit 0.3 deep */
  fields_accumulate(down, order, count, rain, 5, flow);
  CHECK(CLOSE(flow[4], 1.0) && CLOSE(flow[3], 2.0) && CLOSE(flow[2], 3.0)
        && CLOSE(flow[1], 4.0) && CLOSE(flow[0], 4.0));

  /* Water at both ends: the pit between drains over the lower rim. */
  {
    float h2[5] = { 0.0, 0.9, 0.1, 0.5, 0.0 };
    bool w2[5] = { TRUE, FALSE, FALSE, FALSE, TRUE };

    CHECK(fields_flow(h2, w2, adj, 5, filled, down, order, &count));
    CHECK(count == 3);
    CHECK(down[2] == 3);
    CHECK(CLOSE(filled[2], 0.5));
  }

  /* No water: nothing is reached. */
  water[0] = FALSE;
  CHECK(fields_flow(height, water, adj, 5, filled, down, order, &count));
  CHECK(count == 0);

  /* A random grid with a lake of water in the middle, four-way steps. */
  srand(11);
  for (i = 0; i < N; i++) {
    int x = i % W, y = i / W, d;

    gh[i] = (float) rand() / RAND_MAX;
    gwater[i] = (x == W / 2 && y == H / 2);
    grain[i] = 1.0;
    for (d = 0; d < FIELDS_DIRS; d++) {
      gadj[i * FIELDS_DIRS + d] = -1;
    }
    gadj[i * FIELDS_DIRS + 1] = y > 0 ? i - W : -1;
    gadj[i * FIELDS_DIRS + 3] = x > 0 ? i - 1 : -1;
    gadj[i * FIELDS_DIRS + 4] = x < W - 1 ? i + 1 : -1;
    gadj[i * FIELDS_DIRS + 6] = y < H - 1 ? i + W : -1;
  }
  CHECK(fields_flow(gh, gwater, gadj, N, gfilled, gdown, gorder, &gcount));
  CHECK(gcount == N - 1);
  fields_accumulate(gdown, gorder, gcount, grain, N, gflow);
  for (i = 0; i < gcount; i++) {
    int t = gorder[i], steps = 0;

    while (!gwater[t] && steps <= N) {
      CHECK(gflow[gdown[t]] >= gflow[t]);
      CHECK(gfilled[gdown[t]] <= gfilled[t]);
      t = gdown[t];
      steps++;
    }
    CHECK(gwater[t]);
  }
  CHECK(CLOSE(gflow[W * (H / 2) + W / 2], N - 1));
}

/**********************************************************************//**
  Lakes on a row worked by hand: water, then heights 0.6, 0.2, 0.1, 0.3,
  0.7, 0.5. The flood fills tiles 2-4 to 0.6 (a pit of three tiles whose
  basin is the five tiles 2-6) and tile 6 to 0.7 (a pit of one tile, its
  own basin).
**************************************************************************/
static void test_lakes(void)
{
  float height[7] = { 0.0, 0.6, 0.2, 0.1, 0.3, 0.7, 0.5 };
  bool water[7] = { TRUE, FALSE, FALSE, FALSE, FALSE, FALSE, FALSE };
  int adj[7 * FIELDS_DIRS], down[7], order[7], lake[7], count, i;
  float filled[7], level[7];

  make_row(adj, 7);
  CHECK(fields_flow(height, water, adj, 7, filled, down, order, &count));
  CHECK(count == 6);

  /* Water enough for every pit: both lakes fill and overflow. */
  CHECK(fields_lakes(height, filled, down, order, count, 7, 0.05, 1.0,
                     lake) == 4);
  CHECK(lake[0] == 0 && lake[1] == 0 && lake[5] == 0);
  CHECK(lake[2] == FIELDS_LAKE_OPEN && lake[3] == FIELDS_LAKE_OPEN
        && lake[4] == FIELDS_LAKE_OPEN && lake[6] == FIELDS_LAKE_OPEN);

  /* Open lakes stand at their spill: 0.6 between tiles 1 and 5, 0.7
   * against the map's edge. */
  CHECK(fields_lake_levels(adj, 7, lake, height, filled, level));
  CHECK(CLOSE(level[2], 0.6) && CLOSE(level[3], 0.6)
        && CLOSE(level[6], 0.7));

  /* Half its basin: the big pit keeps two tiles (2.5 of room), its
   * deepest, and is closed; the small one has half a tile, none. */
  CHECK(fields_lakes(height, filled, down, order, count, 7, 0.05, 0.5,
                     lake) == 2);
  CHECK(lake[3] == FIELDS_LAKE_CLOSED && lake[2] == FIELDS_LAKE_CLOSED);
  CHECK(lake[4] == 0 && lake[6] == 0);

  /* The closed lake stands at its highest tile (0.2), not at the pit's
   * spill (0.6); other tiles are left alone. */
  for (i = 0; i < 7; i++) {
    level[i] = 9.0;
  }
  CHECK(fields_lake_levels(adj, 7, lake, height, filled, level));
  CHECK(CLOSE(level[2], 0.2) && CLOSE(level[3], 0.2));
  CHECK(CLOSE(level[4], 9.0) && CLOSE(level[1], 9.0));

  /* Deeper than 0.35 only: tiles 2 (0.4) and 3 (0.5). */
  CHECK(fields_lakes(height, filled, down, order, count, 7, 0.35, 1.0,
                     lake) == 2);
  CHECK(lake[2] == FIELDS_LAKE_OPEN && lake[3] == FIELDS_LAKE_OPEN
        && lake[4] == 0);
}

/**********************************************************************//**
  Base levels on a row: sea, land, a lake at 0.5, land above it. Land
  below the lake drains to the sea (0); the lake and the land draining
  into it stand on the lake's surface.
**************************************************************************/
static void test_base_levels(void)
{
  float height[5] = { 0.0, 0.2, 0.5, 0.6, 0.7 }, base[5];
  int down[5] = { -1, 0, 1, 2, 3 }, order[4] = { 1, 2, 3, 4 };
  int lake[5] = { 0, 0, FIELDS_LAKE_OPEN, 0, 0 };

  fields_base_levels(down, order, 4, 5, lake, height, base);
  CHECK(CLOSE(base[0], 0.0) && CLOSE(base[1], 0.0));
  CHECK(CLOSE(base[2], 0.5) && CLOSE(base[3], 0.5) && CLOSE(base[4], 0.5));
}

/**********************************************************************//**
  Runoff by rank, half running off at rank 0 and all at rank 1: ranks
  0, 0.5 and 1 keep 0.5, 0.75 and 1 of their rain. The sea tile, not in
  order[], keeps all of its rain.
**************************************************************************/
static void test_runoff(void)
{
  float rank[4] = { 0.0, 0.0, 0.5, 1.0 };
  float rain[4] = { 1.0, 2.0, 1.0, 1.0 };
  int order[3] = { 1, 2, 3 };

  fields_runoff(rank, order, 3, 0.5, rain);
  CHECK(CLOSE(rain[0], 1.0) && CLOSE(rain[1], 1.0));
  CHECK(CLOSE(rain[2], 0.75) && CLOSE(rain[3], 1.0));
}

/**********************************************************************//**
  Erosion worked by hand: water, then heights 0.2 and 0.6 draining
  toward it, flows 2 and 1.
**************************************************************************/
static void test_erode(void)
{
  float height[3] = { 0.0, 0.2, 0.6 };
  float flow[3] = { 2.0, 2.0, 1.0 };
  int down[3] = { -1, 0, 1 };
  int order[2] = { 1, 2 };
  int fixed[3] = { 0, 1, 0 };

  /* A river's catchment is 4: flows 2 and 1 cut by sqrt(1/2) and
   * sqrt(1/4) of half their drops, measured before either is cut. */
  CHECK(fields_erode(height, flow, down, order, 2, 3, 0.5, 4.0, 0.0,
                     nullptr));
  CHECK(CLOSE(height[0], 0.0));
  CHECK(CLOSE(height[1], 0.2 - 0.5 * 0.2 * sqrt(0.5)));
  CHECK(CLOSE(height[2], 0.6 - 0.5 * 0.4 * 0.5));

  /* A catchment of 1: both are rivers and cut their whole drops at
   * strength 1, more water no faster; the floor holds. */
  height[1] = 0.2;
  height[2] = 0.6;
  CHECK(fields_erode(height, flow, down, order, 2, 3, 1.0, 1.0, 0.15,
                     nullptr));
  CHECK(CLOSE(height[1], 0.15));
  CHECK(CLOSE(height[2], 0.2));
  height[1] = 0.2;
  height[2] = 0.6;
  CHECK(fields_erode(height, flow, down, order, 2, 3, 0.5, 1.0, 0.0,
                     nullptr));
  CHECK(CLOSE(height[1], 0.1));         /* Twice a river's: as a river */

  /* A fixed tile (a lake) is not cut. */
  height[1] = 0.2;
  height[2] = 0.6;
  CHECK(fields_erode(height, flow, down, order, 2, 3, 0.5, 4.0, 0.0,
                     fixed));
  CHECK(CLOSE(height[1], 0.2));
  CHECK(CLOSE(height[2], 0.5));
}

/**********************************************************************//**
  Grading worked by hand on a row: water, then heights 0.5, 0.6, 0.2,
  0.9 draining toward it, flows 4, 3, 2, 1, slope 0.1 for a river's
  catchment of 4.
**************************************************************************/
static void test_grade(void)
{
  float height[5] = { 0.0, 0.5, 0.6, 0.2, 0.9 };
  float flow[5] = { 4.0, 4.0, 3.0, 2.0, 1.0 };
  int down[5] = { -1, 0, 1, 2, 3 };
  int order[4] = { 1, 2, 3, 4 };
  int fixed[5] = { 0, 0, 1, 0, 0 };
  float g2 = 0.1 + 0.1 * sqrt(4.0 / 3.0);

  fields_grade(height, flow, down, order, 4, 0.1, 0.5, 4.0, 0.0, nullptr);
  CHECK(CLOSE(height[1], 0.1));           /* A river: 0.1 a step */
  CHECK(CLOSE(height[2], g2));
  CHECK(CLOSE(height[3], 0.2));           /* Below its profile: kept */
  CHECK(CLOSE(height[4], 0.2 + 0.1 * 2.0)); /* From the land below */

  /* A fixed tile keeps its height, and the profile goes on from it;
   * the floor holds. */
  height[1] = 0.5;
  height[2] = 0.6;
  height[3] = 0.2;
  height[4] = 0.9;
  fields_grade(height, flow, down, order, 4, 0.1, 0.5, 4.0, 0.15, fixed);
  CHECK(CLOSE(height[1], 0.15));
  CHECK(CLOSE(height[2], 0.6));
  CHECK(CLOSE(height[4], 0.4));

  /* Concavity 1: a stream with three quarters of a river's water keeps
   * 4/3 of its slope. */
  height[1] = 0.5;
  height[2] = 0.6;
  fields_grade(height, flow, down, order, 4, 0.1, 1.0, 4.0, 0.0, nullptr);
  CHECK(CLOSE(height[2], 0.1 + 0.1 * 4.0 / 3.0));
}

/* A 2x2 grid: tile 0 at the north-west, 1 east of it, 2 south of it,
 * 3 at the south-east, with cardinal slots north 1, west 3, east 4,
 * south 6. */
static void make_square(int *card)
{
  int i;

  for (i = 0; i < 4 * FIELDS_DIRS; i++) {
    card[i] = -1;
  }
  card[1 * FIELDS_DIRS + 3] = 0;
  card[1 * FIELDS_DIRS + 6] = 3;
  card[2 * FIELDS_DIRS + 1] = 0;
  card[2 * FIELDS_DIRS + 4] = 3;
  card[3 * FIELDS_DIRS + 1] = 1;
  card[3 * FIELDS_DIRS + 3] = 2;
  card[0 * FIELDS_DIRS + 4] = 1;
  card[0 * FIELDS_DIRS + 6] = 2;
}

/**********************************************************************//**
  Water's way down on a 2x2 grid with water at the north-west, worked
  by hand: on slopes by the drop, on a flat alike.
**************************************************************************/
static void test_wander(void)
{
  float height[4] = { 0.0, 0.5, 0.3, 0.9 };
  bool water[4] = { TRUE, FALSE, FALSE, FALSE };
  float dither[4] = { 0.0, 0.3, 0.3, 0.3 };
  int card[4 * FIELDS_DIRS], down[4], order[4], count;
  float filled[4];

  make_square(card);
  CHECK(fields_flow(height, water, card, 4, filled, down, order, &count));
  CHECK(count == 3 && down[3] == 2);    /* Its lowest neighbour */

  /* From tile 3, drops 0.4 north and 0.6 west: north below 0.4. */
  CHECK(fields_wander(filled, card, order, count, 4, dither, down));
  CHECK(down[3] == 1 && down[1] == 0 && down[2] == 0);
  dither[3] = 0.5;
  CHECK(fields_wander(filled, card, order, count, 4, dither, down));
  CHECK(down[3] == 2);

  /* A flat: tile 3 is reached from tile 1, first in; either way down
   * alike, by the dither. */
  height[1] = height[2] = height[3] = 0.5;
  CHECK(fields_flow(height, water, card, 4, filled, down, order, &count));
  CHECK(order[0] == 1 && order[1] == 2 && order[2] == 3);
  dither[3] = 0.4;
  CHECK(fields_wander(filled, card, order, count, 4, dither, down));
  CHECK(down[3] == 1);
  dither[3] = 0.6;
  CHECK(fields_wander(filled, card, order, count, 4, dither, down));
  CHECK(down[3] == 2);
}

/**********************************************************************//**
  On a flat the flood reaches tiles first in, first out: a 3x2 flat
  with water at the south-east (tile 5). Tile 1, pushed after tile 4,
  is reached after it although its index is lower.
**************************************************************************/
static void test_flow_flat(void)
{
  float height[6] = { 0.5, 0.5, 0.5, 0.5, 0.5, 0.0 };
  bool water[6] = { FALSE, FALSE, FALSE, FALSE, FALSE, TRUE };
  int card[6 * FIELDS_DIRS], down[6], order[6], count, i;
  float filled[6];

  for (i = 0; i < 6; i++) {
    int x = i % 3, y = i / 3, d;

    for (d = 0; d < FIELDS_DIRS; d++) {
      card[i * FIELDS_DIRS + d] = -1;
    }
    card[i * FIELDS_DIRS + 1] = y > 0 ? i - 3 : -1;
    card[i * FIELDS_DIRS + 3] = x > 0 ? i - 1 : -1;
    card[i * FIELDS_DIRS + 4] = x < 2 ? i + 1 : -1;
    card[i * FIELDS_DIRS + 6] = y < 1 ? i + 3 : -1;
  }
  CHECK(fields_flow(height, water, card, 6, filled, down, order, &count));
  CHECK(count == 5);
  CHECK(order[0] == 2 && order[1] == 4 && order[2] == 1 && order[3] == 3
        && order[4] == 0);
}

/**********************************************************************//**
  Median of odd and even counts.
**************************************************************************/
static void test_median(void)
{
  float odd[3] = { 3.0, 1.0, 2.0 };
  float even[4] = { 4.0, 1.0, 3.0, 2.0 };

  CHECK(CLOSE(fields_median(odd, 3), 2.0));
  CHECK(CLOSE(fields_median(even, 4), 2.5));
}

/**********************************************************************//**
  Distances on a row, capped.
**************************************************************************/
static void test_distance(void)
{
  int adj[5 * FIELDS_DIRS], dist[5];
  bool from[5] = { TRUE, FALSE, FALSE, FALSE, FALSE };
  struct fields_grid grid = { 5, adj };

  make_row(adj, 5);
  CHECK(fields_distance(&grid, from, 2, dist));
  CHECK(dist[0] == 0 && dist[1] == 1 && dist[2] == 2 && dist[3] == 3
        && dist[4] == 3);
  from[4] = TRUE;
  CHECK(fields_distance(&grid, from, 5, dist));
  CHECK(dist[2] == 2 && dist[3] == 1 && dist[4] == 0);
}

/**********************************************************************//**
  Rivers kept apart, worked by hand. Two rivers side by side on a 2x3
  grid: the smaller is taken from its head until no square is left.
  One river doubling back around a 2x2 square fed from a fifth tile:
  the bend is cut off and the tile cut off taken.
**************************************************************************/
static void test_space_rivers(void)
{
  int card[6 * FIELDS_DIRS], down[6] = { 2, 3, 4, 5, -1, -1 };
  float flow[6] = { 1.0, 0.5, 2.0, 1.0, 3.0, 1.5 };
  bool river[6] = { TRUE, TRUE, TRUE, TRUE, TRUE, TRUE };
  int i;

  for (i = 0; i < 6; i++) {
    int x = i % 2, y = i / 2, d;

    for (d = 0; d < FIELDS_DIRS; d++) {
      card[i * FIELDS_DIRS + d] = -1;
    }
    card[i * FIELDS_DIRS + 1] = y > 0 ? i - 2 : -1;
    card[i * FIELDS_DIRS + 3] = x > 0 ? i - 1 : -1;
    card[i * FIELDS_DIRS + 4] = x < 1 ? i + 1 : -1;
    card[i * FIELDS_DIRS + 6] = y < 2 ? i + 2 : -1;
  }
  CHECK(fields_space_rivers(card, 6, down, flow, river) == 2);
  CHECK(river[0] && river[2] && river[4] && river[5]);
  CHECK(!river[1] && !river[3]);

  /* 4 -> 0 -> 1 -> 3 -> 2 -> water, tile 4 north of tile 0. */
  {
    int card2[5 * FIELDS_DIRS], down2[5] = { 1, 3, -1, 2, 0 };
    float flow2[5] = { 2.0, 3.0, 5.0, 4.0, 1.0 };
    bool river2[5] = { TRUE, TRUE, TRUE, TRUE, TRUE };

    make_square(card2);
    for (i = 4 * FIELDS_DIRS; i < 5 * FIELDS_DIRS; i++) {
      card2[i] = -1;
    }
    card2[0 * FIELDS_DIRS + 1] = 4;
    card2[4 * FIELDS_DIRS + 6] = 0;
    CHECK(fields_space_rivers(card2, 5, down2, flow2, river2) == 1);
    CHECK(down2[0] == 2 && !river2[1]);
    CHECK(river2[0] && river2[2] && river2[3] && river2[4]);
  }
}

/**********************************************************************//**
  Run all tests; the exit status says whether any failed.
**************************************************************************/
int main(void)
{
  test_rank();
  test_rank_by();
  test_pick_share();
  test_relief_left();
  test_smooth();
  test_noise();
  test_octaves();
  test_ridges();
  test_upwind();
  test_wind_limit();
  test_rain_shadow();
  test_flow();
  test_flow_flat();
  test_lakes();
  test_base_levels();
  test_runoff();
  test_erode();
  test_grade();
  test_wander();
  test_space_rivers();
  test_median();
  test_distance();

  if (failures > 0) {
    fprintf(stderr, "%d check(s) failed\n", failures);
    return EXIT_FAILURE;
  }
  printf("all checks passed\n");

  return EXIT_SUCCESS;
}
