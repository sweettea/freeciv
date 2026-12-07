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

#ifdef HAVE_CONFIG_H
#include <fc_config.h>
#endif

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "fields_math.h"

/**********************************************************************//**
  Shift and scale v[] to mean 0 and standard deviation 1. A constant
  array becomes all zeroes.
**************************************************************************/
static void standardize(float *v, int n)
{
  double mean = 0.0, var = 0.0;
  int i;

  for (i = 0; i < n; i++) {
    mean += v[i];
  }
  mean /= n;
  for (i = 0; i < n; i++) {
    var += (v[i] - mean) * (v[i] - mean);
  }
  var /= n;
  for (i = 0; i < n; i++) {
    v[i] = var > 0.0 ? (v[i] - mean) / sqrt(var) : 0.0;
  }
}

/* One axis of a noise lattice. */
struct lattice_axis {
  int cells;          /* Lattice points along the axis */
  float size;         /* Distance between lattice points */
  bool wrap;
};

/**********************************************************************//**
  Lay lattice points every 'size' along an axis of the given extent.
  A wrapping axis gets a whole number of cells, so the noise meets
  itself seamlessly; an open one gets room for the spline's reach.
**************************************************************************/
static struct lattice_axis lattice_axis(float extent, bool wrap, float size)
{
  struct lattice_axis axis;

  axis.wrap = wrap;
  if (wrap) {
    axis.cells = extent / size + 0.5;
    axis.cells = axis.cells > 0 ? axis.cells : 1;
    axis.size = extent / axis.cells;
  } else {
    axis.cells = (int) (extent / size) + 4;
    axis.size = size;
  }

  return axis;
}

/**********************************************************************//**
  Lattice index of the k-th spline tap (k = -1 .. 2) around 'base'.
**************************************************************************/
static int lattice_index(const struct lattice_axis *axis, int base, int k)
{
  int idx = base + k;

  if (axis->wrap) {
    idx %= axis->cells;
    return idx < 0 ? idx + axis->cells : idx;
  }

  /* Positions start at 0, so base - 1 >= -1. */
  return idx + 1;
}

/**********************************************************************//**
  Cubic B-spline weights of the four taps around fraction t.
**************************************************************************/
static void bspline(float t, float w[4])
{
  float t2 = t * t, t3 = t2 * t;

  w[0] = (1.0 - t) * (1.0 - t) * (1.0 - t) / 6.0;
  w[1] = (3.0 * t3 - 6.0 * t2 + 4.0) / 6.0;
  w[2] = (-3.0 * t3 + 3.0 * t2 + 3.0 * t + 1.0) / 6.0;
  w[3] = t3 / 6.0;
}

/**********************************************************************//**
  The octaves of a field whose features are about 'feature' tiles
  across, on a plane whose longer side is 'extent' tiles. Octave L has
  lattice points 2^(L+1) tiles apart; the octaves run from 2 tiles up to
  the largest lattice that fits in the extent, at most 'max' of them.

  The feature size sits at a point t = log2(feature) - 1 on the octave
  scale, between two octaves when it is not a power of two. Octaves
  finer than t fall off by 'roughness' per octave (near 0 smooth, near 1
  ragged); coarser ones by 'broad' per octave, so a larger map gains
  more features of the same size, grouped by broad but weaker
  structure, rather than the same features magnified. A feature larger
  than half the extent is taken as half the extent.

  Every weight moves continuously with the feature and the extent: an
  octave that has just begun to fit comes in by log2(extent) - (L + 1),
  reaching its full weight once the extent is twice its lattice. So no
  map size or feature size makes the field jump from one look to
  another.

  Fills weights[0 .. n - 1] and returns n, at least 1.
**************************************************************************/
int fields_octaves(float extent, float feature, float roughness,
                   float broad, int max, float *weights)
{
  float fit = log2(extent > 1.0 ? extent : 1.0) - 1.0;
  float top = log2(feature > 2.0 ? feature : 2.0) - 1.0;
  int octaves = 1, level;

  while (octaves < max && (float) (2 << octaves) <= extent) {
    octaves++;
  }
  top = top < fit - 1.0 ? top : fit - 1.0;
  top = top > 0.0 ? top : 0.0;
  for (level = 0; level < octaves; level++) {
    float fade = level == 0 ? 1.0 : fit - level;

    fade = fade < 1.0 ? fade : 1.0;
    weights[level] = (level <= top ? pow(roughness, top - level)
                                   : pow(broad, level - top))
                     * (fade > 0.0 ? fade : 0.0);
  }

  return octaves;
}

/**********************************************************************//**
  Make a smooth random field: value noise in several octaves.

  Octave L puts random values from white[L * n ...] on a lattice with
  points about 2^(L+1) apart and spreads them over the tiles with a
  cubic B-spline, which is smooth and shows no lattice. Each octave is
  standardized and weighted by weights[L] (see fields_octaves()). A
  wrapping axis gets a whole number of lattice cells in each octave,
  so the field has no seam.

  The result is standardized (mean 0, deviation 1). Returns FALSE only
  if memory runs out, leaving 'out' unspecified.
**************************************************************************/
bool fields_noise(const struct fields_plane *plane, const float *white,
                  int octaves, const float *weights, float *out)
{
  const int n = plane->n;
  float *octave = malloc(sizeof(*octave) * (n > 0 ? n : 1));
  int level, i;

  if (octave == nullptr) {
    return FALSE;
  }
  for (i = 0; i < n; i++) {
    out[i] = 0.0;
  }

  for (level = 0; level < octaves; level++) {
    const float *values = white + (size_t) level * n;
    float size = (float) (2 << level);
    struct lattice_axis ax = lattice_axis(plane->width, plane->wrap_x,
                                          size);
    struct lattice_axis ay = lattice_axis(plane->height, plane->wrap_y,
                                          size);
    float weight = weights[level];

    for (i = 0; i < n; i++) {
      float gx = plane->x[i] / ax.size, gy = plane->y[i] / ay.size;
      int bx = (int) floor(gx), by = (int) floor(gy);
      float wx[4], wy[4], v = 0.0;
      int kx, ky;

      bspline(gx - bx, wx);
      bspline(gy - by, wy);
      for (ky = 0; ky < 4; ky++) {
        size_t row = (size_t) lattice_index(&ay, by, ky - 1) * ax.cells;

        for (kx = 0; kx < 4; kx++) {
          size_t idx = row + lattice_index(&ax, bx, kx - 1);

          v += wx[kx] * wy[ky] * values[idx % n];
        }
      }
      octave[i] = v;
    }
    standardize(octave, n);
    for (i = 0; i < n; i++) {
      out[i] += weight * octave[i];
    }
  }
  standardize(out, n);
  free(octave);

  return TRUE;
}

/**********************************************************************//**
  Ridges from a standardized noise field: 1 where the noise crosses
  zero, falling linearly to 0 where it is 'width' (in standard
  deviations) away from zero. The zero line of a smooth field is a set
  of long winding curves, so this draws chains, not blobs; the share of
  tiles on a ridge grows with 'width'. 'noise' and 'out' may be the same
  array.
**************************************************************************/
void fields_ridges(const float *noise, int n, float width, float *out)
{
  int i;

  for (i = 0; i < n; i++) {
    float r = 1.0 - fabs(noise[i]) / width;

    out[i] = r > 0.0 ? r : 0.0;
  }
}
