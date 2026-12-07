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
  One smoothing pass: each tile becomes the mean of itself and its
  neighbours. Missing neighbours (map edge) are left out of the mean
  rather than counted as zero, so edges keep their level.
**************************************************************************/
static void smooth_pass(const int *adj, int n, const float *in, float *out)
{
  int i;

  for (i = 0; i < n; i++) {
    float sum = in[i];
    int count = 1;
    int d;

    for (d = 0; d < FIELDS_DIRS; d++) {
      int j = adj[i * FIELDS_DIRS + d];

      if (j >= 0) {
        sum += in[j];
        count++;
      }
    }
    out[i] = sum / count;
  }
}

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

/**********************************************************************//**
  The relief a range keeps after the water has cut it: its relief as
  raised ('relief'), times the share of its height that is left
  ('after' over 'before', within [0, 1]; 0 where 'before' is not above
  0). Along a crest that the water did not reach it is the crest's
  relief; where a valley has cut through it falls with the cut; land no
  range raised has none. 'out' may be any of the inputs.
**************************************************************************/
void fields_relief_left(const float *relief, const float *before,
                        const float *after, int n, float *out)
{
  int i;

  for (i = 0; i < n; i++) {
    float left = before[i] > 0.0 ? after[i] / before[i] : 0.0;

    left = left < 0.0 ? 0.0 : left > 1.0 ? 1.0 : left;
    out[i] = relief[i] * left;
  }
}

/**********************************************************************//**
  Smooth v[] in place with 'passes' passes of the neighbour mean. Returns
  FALSE only if memory runs out.
**************************************************************************/
bool fields_smooth(const struct fields_grid *grid, int passes, float *v)
{
  float *tmp = malloc(sizeof(*tmp) * grid->n);
  int pass;

  if (tmp == nullptr) {
    return FALSE;
  }
  for (pass = 0; pass < passes; pass++) {
    smooth_pass(grid->adj, grid->n, v, tmp);
    memcpy(v, tmp, sizeof(*v) * grid->n);
  }
  free(tmp);

  return TRUE;
}

/**********************************************************************//**
  Order floats, lowest first.
**************************************************************************/
static int float_cmp(const void *a, const void *b)
{
  float fa = *(const float *) a, fb = *(const float *) b;

  return fa < fb ? -1 : fa > fb ? 1 : 0;
}

/**********************************************************************//**
  The median of v[0 .. n - 1], n > 0: the middle value, or the mean of
  the two middle ones. Sorts v in place.
**************************************************************************/
float fields_median(float *v, int n)
{
  qsort(v, n, sizeof(*v), float_cmp);

  return n % 2 == 1 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2.0;
}

struct ranked {
  float value;
  float second;
  int index;
};

/**********************************************************************//**
  Order by value, then by the second key, then by index, so equal values
  rank the same way on every platform.
**************************************************************************/
static int ranked_cmp(const void *a, const void *b)
{
  const struct ranked *ra = a, *rb = b;

  if (ra->value != rb->value) {
    return ra->value < rb->value ? -1 : 1;
  }
  if (ra->second != rb->second) {
    return ra->second < rb->second ? -1 : 1;
  }

  return ra->index - rb->index;
}

/**********************************************************************//**
  Rank by 'first', ties by 'second' (if given), then by index; see
  fields_rank().
**************************************************************************/
static bool rank_keys(const float *first, const float *second,
                      const bool *mask, int n, float *out)
{
  struct ranked *r = malloc(sizeof(*r) * (n > 0 ? n : 1));
  int count = 0, i;

  if (r == nullptr) {
    return FALSE;
  }

  for (i = 0; i < n; i++) {
    if (mask == nullptr || mask[i]) {
      r[count].value = first[i];
      r[count].second = second != nullptr ? second[i] : 0.0;
      r[count].index = i;
      count++;
    }
  }
  qsort(r, count, sizeof(*r), ranked_cmp);
  for (i = 0; i < count; i++) {
    out[r[i].index] = count > 1 ? (float) i / (count - 1) : 0.5;
  }
  free(r);

  return TRUE;
}

/**********************************************************************//**
  Replace values by their rank, spread evenly over [0, 1]: the lowest
  tile gets 0, the highest 1. Only tiles with mask[i] set take part
  (all tiles if mask is nullptr); the others keep their 'out' value. A
  single tile gets 0.5.

  A ranked field has a known distribution, so "the highest 30% of the
  land" is simply "rank above 0.7", whatever the noise looked like.
  'in' and 'out' may be the same array. Returns FALSE only if memory
  runs out.
**************************************************************************/
bool fields_rank(const float *in, const bool *mask, int n, float *out)
{
  return rank_keys(in, nullptr, mask, n, out);
}

/**********************************************************************//**
  As fields_rank(), but tiles equal in 'first' are ordered by 'second'
  before their index: where the first key leaves many tiles alike (say,
  all land a feature never reached), the second still ranks them by
  something of the world, not by where they lie in the table. 'out' may
  be either input.
**************************************************************************/
bool fields_rank_by(const float *first, const float *second,
                    const bool *mask, int n, float *out)
{
  return rank_keys(first, second, mask, n, out);
}

/**********************************************************************//**
  Which of 'count' kinds a tile of rank 'rank' (0..1) takes, when the
  kinds share the ranked tiles in proportion to weight[], the first kind
  the lowest ranks: kind k takes the ranks from the sum of the weights
  before it to the sum up to it, over the sum of all. So a ranked field
  is split into shares by weight, and a kind of no weight takes none.
  Returns -1 if no kind has weight.
**************************************************************************/
int fields_pick_share(float rank, const int *weight, int count)
{
  int total = 0, sum = 0, k, last = -1;

  for (k = 0; k < count; k++) {
    total += weight[k] > 0 ? weight[k] : 0;
  }
  for (k = 0; k < count; k++) {
    if (weight[k] <= 0) {
      continue;
    }
    sum += weight[k];
    last = k;
    if (rank * total < sum) {
      return k;
    }
  }

  return last;
}

/**********************************************************************//**
  Difference of two positions along an axis of the given extent, taking
  the short way round if the axis wraps.
**************************************************************************/
static float axis_delta(float d, float extent, bool wrap)
{
  if (wrap && d > extent / 2) {
    return d - extent;
  }
  if (wrap && d < -extent / 2) {
    return d + extent;
  }

  return d;
}

/**********************************************************************//**
  The tile the wind comes from into each tile, for fields_rain_shadow().

  (wind_x[i], wind_y[i]) is the way the air moves at tile i, on the
  plane. Of the neighbours in adj[] the two closest in angle to where it
  comes from are taken, and one is chosen with a chance that falls
  linearly with its angle from the wind (dither[i], in [0, 1), decides):
  a path followed back from tile to tile then keeps the wind's direction
  on average instead of the eight directions of the neighbour table. A
  tile with no wind, or no neighbour within 90 degrees upwind, gets -1.
**************************************************************************/
void fields_upwind(const struct fields_plane *plane, const int *adj,
                   const float *wind_x, const float *wind_y,
                   const float *dither, int *upwind)
{
  int i, d;

  for (i = 0; i < plane->n; i++) {
    float ax = -wind_x[i], ay = -wind_y[i];
    float len = sqrt(ax * ax + ay * ay);
    float best[2] = { 0.0, 0.0 };       /* Cosines of the two closest */
    int pick[2] = { -1, -1 };

    upwind[i] = -1;
    if (len <= 0.0) {
      continue;
    }
    for (d = 0; d < FIELDS_DIRS; d++) {
      int j = adj[i * FIELDS_DIRS + d];
      float dx, dy, c;

      if (j < 0) {
        continue;
      }
      dx = axis_delta(plane->x[j] - plane->x[i], plane->width,
                      plane->wrap_x);
      dy = axis_delta(plane->y[j] - plane->y[i], plane->height,
                      plane->wrap_y);
      c = (ax * dx + ay * dy) / (len * sqrt(dx * dx + dy * dy));
      if (c > best[0] || pick[0] < 0) {
        best[1] = best[0];
        pick[1] = pick[0];
        best[0] = c;
        pick[0] = j;
      } else if (c > best[1] || pick[1] < 0) {
        best[1] = c;
        pick[1] = j;
      }
    }
    if (pick[0] < 0 || best[0] <= 0.0) {
      continue;
    }
    upwind[i] = pick[0];
    if (pick[1] >= 0 && best[1] > 0.0) {
      float t0 = acos(best[0] < 1.0 ? best[0] : 1.0);
      float t1 = acos(best[1] < 1.0 ? best[1] : 1.0);

      if (t0 + t1 > 0.0 && dither[i] >= t1 / (t0 + t1)) {
        upwind[i] = pick[1];
      }
    }
  }
}

/**********************************************************************//**
  Turn each wind (wind_x[i], wind_y[i]) toward the x axis so that it
  blows no more than 'limit' radians (0 < limit < pi / 2) off it, with
  its strength and the signs of both components kept: an angle a off the
  axis becomes limit * tanh(a / limit), so a wind nearly along the axis
  is hardly turned, and one across it is turned to just under the limit
  rather than all to the limit itself. A wind with no x component blows
  toward +x. A calm (zero) wind stays calm.
**************************************************************************/
void fields_wind_limit(float *wind_x, float *wind_y, int n, float limit)
{
  int i;

  for (i = 0; i < n; i++) {
    float len = sqrt(wind_x[i] * wind_x[i] + wind_y[i] * wind_y[i]);
    float a;

    if (len <= 0.0) {
      continue;
    }
    a = limit * tanh(atan2(fabs(wind_y[i]), fabs(wind_x[i])) / limit);
    wind_x[i] = (wind_x[i] < 0.0 ? -len : len) * cos(a);
    wind_y[i] = (wind_y[i] < 0.0 ? -len : len) * sin(a);
  }
}

/**********************************************************************//**
  Rainfall from moisture carried by the wind, with rain shadows.

  upwind[i] is the tile the wind comes from into tile i, or -1. For
  each land tile the wind's path is followed back until water (air
  starts saturated, moisture 1) or for params->reach tiles (air starts
  at params->inland, the moisture of air long over land). Walking
  forward again, over each land tile the air moves params->mixing of
  the way toward params->inland: sea air dries, and air dried by a range
  takes up water again from the land, so drying levels off instead of
  running on across a wide continent. On every rise in 'height' it
  also loses params->shadow per unit of rise: what rises rains out on
  the windward slope and is missing behind it, for a few tiles. The rain of
  a tile is the moisture that reaches it, raised by params->orographic
  per unit of its own rise. Water tiles get 1.

  'height' is land height above the shore (0 on water), so the
  parameters do not depend on how much of the map is land. Paths that
  wrap round the world end at params->reach, so the walk always ends.
  Returns FALSE only if memory runs out.
**************************************************************************/
bool fields_rain_shadow(const float *height, const bool *water,
                        const int *upwind, int n,
                        const struct fields_rain_params *params,
                        float *rain)
{
  int *path = malloc(sizeof(*path) * (params->reach + 1));
  int i;

  if (path == nullptr) {
    return FALSE;
  }

  for (i = 0; i < n; i++) {
    float moisture = params->inland;
    int len = 0, j = i, k;

    if (water[i]) {
      rain[i] = 1.0;
      continue;
    }

    /* Back along the wind to water, or as far as the reach. */
    path[len++] = i;
    while (len <= params->reach && (j = upwind[j]) >= 0) {
      if (water[j]) {
        moisture = 1.0;
        break;
      }
      path[len++] = j;
    }

    /* Forward with the wind to tile i. A rise is counted only from
     * land, so the step off the sea is not a rise. */
    for (k = len - 1; k >= 0; k--) {
      float rise = 0.0;

      if (k + 1 < len) {
        rise = height[path[k]] - height[path[k + 1]];
        rise = rise > 0.0 ? rise : 0.0;
      }
      if (k == 0) {
        rain[i] = moisture * (1.0 + params->orographic * rise);
      } else {
        float keep = 1.0 - params->shadow * rise;

        moisture += (params->inland - moisture) * params->mixing;
        moisture *= keep > 0.0 ? keep : 0.0;
      }
    }
  }
  free(path);

  return TRUE;
}

/**********************************************************************//**
  Steps over 'grid' from each tile to the nearest tile with from[i] set:
  0 on those, up to 'most'; tiles farther than 'most' (or cut off) get
  most + 1. Returns FALSE only if memory runs out.
**************************************************************************/
bool fields_distance(const struct fields_grid *grid, const bool *from,
                     int most, int *dist)
{
  int *queue = malloc(sizeof(*queue) * (grid->n > 0 ? grid->n : 1));
  int head = 0, tail = 0, i, d;

  if (queue == nullptr) {
    return FALSE;
  }
  for (i = 0; i < grid->n; i++) {
    dist[i] = from[i] ? 0 : most + 1;
    if (from[i]) {
      queue[tail++] = i;
    }
  }
  while (head < tail) {
    i = queue[head++];
    if (dist[i] >= most) {
      continue;
    }
    for (d = 0; d < FIELDS_DIRS; d++) {
      int j = grid->adj[i * FIELDS_DIRS + d];

      if (j >= 0 && dist[j] > dist[i] + 1) {
        dist[j] = dist[i] + 1;
        queue[tail++] = j;
      }
    }
  }
  free(queue);

  return TRUE;
}

struct heap_item {
  float value;
  int seq;            /* Order of pushing, for ties */
  int index;
};

/**********************************************************************//**
  Heap order: lower value first, then first pushed, so that among equal
  values (a flat, or a filled pit) the tiles nearest where the flood
  came in are reached first, and the result does not depend on the
  platform's sort.
**************************************************************************/
static bool heap_before(const struct heap_item *a,
                        const struct heap_item *b)
{
  return a->value < b->value
         || (a->value == b->value && a->seq < b->seq);
}

/**********************************************************************//**
  Push onto a binary min-heap of 'size' items.
**************************************************************************/
static void heap_push(struct heap_item *heap, int *size,
                      struct heap_item item)
{
  int k = (*size)++;

  while (k > 0 && heap_before(&item, &heap[(k - 1) / 2])) {
    heap[k] = heap[(k - 1) / 2];
    k = (k - 1) / 2;
  }
  heap[k] = item;
}

/**********************************************************************//**
  Pop the least item from a non-empty binary min-heap.
**************************************************************************/
static struct heap_item heap_pop(struct heap_item *heap, int *size)
{
  struct heap_item top = heap[0], last = heap[--(*size)];
  int k = 0;

  for (;;) {
    int child = 2 * k + 1;

    if (child >= *size) {
      break;
    }
    if (child + 1 < *size && heap_before(&heap[child + 1], &heap[child])) {
      child++;
    }
    if (!heap_before(&heap[child], &last)) {
      break;
    }
    heap[k] = heap[child];
    k = child;
  }
  heap[k] = last;

  return top;
}

/**********************************************************************//**
  Route water downhill to the sea over the neighbour table 'card' (the
  steps a river may take).

  This is a priority flood: starting from all water tiles, land is
  reached lowest first (on a flat, nearest first), so every land tile
  is reached from a neighbour
  no higher than its own filled level. That neighbour is down[i], the
  way its water leaves; following down[] from any reached land tile
  ends at water without a loop, because down[i] was always reached
  before i. A pit is filled to its spill level: filled[i] is height[i]
  raised to that level, and filled[i] - height[i] is the depth a lake
  there would have.

  order[0 .. *count - 1] lists the reached land tiles in the order they
  were reached, sea-most first. Land with no path to water (or a map
  with no water) is not reached: down[] is -1 there and it is not in
  order[]. Returns FALSE only if memory runs out.
**************************************************************************/
bool fields_flow(const float *height, const bool *water, const int *card,
                 int n, float *filled, int *down, int *order, int *count)
{
  struct heap_item *heap = malloc(sizeof(*heap) * (n > 0 ? n : 1));
  bool *reached = calloc(n > 0 ? n : 1, sizeof(*reached));
  int size = 0, seq = 0, i;

  if (heap == nullptr || reached == nullptr) {
    free(heap);
    free(reached);
    return FALSE;
  }

  *count = 0;
  for (i = 0; i < n; i++) {
    filled[i] = height[i];
    down[i] = -1;
    if (water[i]) {
      struct heap_item item = { height[i], seq++, i };

      reached[i] = TRUE;
      heap_push(heap, &size, item);
    }
  }

  while (size > 0) {
    struct heap_item item = heap_pop(heap, &size);
    int d;

    if (!water[item.index]) {
      order[(*count)++] = item.index;
    }
    for (d = 0; d < FIELDS_DIRS; d++) {
      int j = card[item.index * FIELDS_DIRS + d];
      struct heap_item next;

      if (j < 0 || reached[j]) {
        continue;
      }
      reached[j] = TRUE;
      filled[j] = height[j] > item.value ? height[j] : item.value;
      down[j] = item.index;
      next.value = filled[j];
      next.seq = seq++;
      next.index = j;
      heap_push(heap, &size, next);
    }
  }
  free(heap);
  free(reached);

  return TRUE;
}

/**********************************************************************//**
  Let water take its own way down. fields_flow() gives each tile one
  way out, to its lowest neighbour; on a smooth slope that is the same
  direction tile after tile, and water crosses a long ruler-straight
  line. Water runs down every slope open to it, the steepest most. So
  each tile in order[] takes, among its neighbours in 'card' that were
  reached before it and are no higher once pits are filled, one with a
  chance in proportion to the drop to it (on a flat, where there is no
  drop, any of them alike); dither[i] in [0, 1) decides. Those
  neighbours are nearer the water in the flood's order, so every path
  still ends at water without a loop, and down[] is rewritten in place.
  Returns FALSE only if memory runs out.
**************************************************************************/
bool fields_wander(const float *filled, const int *card, const int *order,
                   int count, int n, const float *dither, int *down)
{
  int *pos = malloc(sizeof(*pos) * (n > 0 ? n : 1));
  int i, k, d;

  if (pos == nullptr) {
    return FALSE;
  }
  for (i = 0; i < n; i++) {
    pos[i] = -1;               /* Water, or not reached */
  }
  for (k = 0; k < count; k++) {
    pos[order[k]] = k;
  }

  for (k = 0; k < count; k++) {
    int ways[FIELDS_DIRS], m = 0;
    float drop[FIELDS_DIRS], total = 0.0, pick;

    i = order[k];
    for (d = 0; d < FIELDS_DIRS; d++) {
      int j = card[i * FIELDS_DIRS + d];

      /* A neighbour of a reached tile is reached land or water, and
       * water (pos -1) ends every way. */
      if (j < 0 || pos[j] >= k || filled[j] > filled[i]) {
        continue;
      }
      ways[m] = j;
      drop[m] = filled[i] - filled[j];
      total += drop[m];
      m++;
    }
    if (m == 0) {
      continue;
    }
    pick = dither[i] * (total > 0.0 ? total : m);
    for (d = 0; d < m - 1; d++) {
      pick -= total > 0.0 ? drop[d] : 1.0;
      if (pick < 0.0) {
        break;
      }
    }
    down[i] = ways[d];
  }
  free(pos);

  return TRUE;
}

/**********************************************************************//**
  Whether 'from' drains through 'to' along down[].
**************************************************************************/
static bool drains_through(const int *down, int from, int to)
{
  for (; from >= 0; from = down[from]) {
    if (from == to) {
      return TRUE;
    }
  }

  return FALSE;
}

/**********************************************************************//**
  Whether tiles a and b are one step apart in 'card'.
**************************************************************************/
static bool borders(const int *card, int a, int b)
{
  int d;

  for (d = 0; d < FIELDS_DIRS; d++) {
    if (card[a * FIELDS_DIRS + d] == b) {
      return TRUE;
    }
  }

  return FALSE;
}

/**********************************************************************//**
  Keep rivers apart: two rivers do not run side by side. Where four
  river tiles (river[i] set) stand in a square of 'card' steps, the
  head of the smallest river among them (a river tile no other river
  tile drains into, through down[]) stops being river, and so on until
  no such square is left: the smaller river starts below the point
  where the two part. Only heads are taken, so every river tile left
  still drains into a river, a lake or the sea. Where no tile of the
  square is a head, one river doubles back on itself around a rise: a
  tile of the square that drains through another it borders flows into
  it directly, cutting off the bend (down[] is rewritten), and the
  tiles cut off, no longer fed, are taken as heads. Returns the number
  of tiles taken, or -1 if memory runs out.
**************************************************************************/
int fields_space_rivers(const int *card, int n, int *down,
                        const float *flow, bool *river)
{
  int *up = calloc(n > 0 ? n : 1, sizeof(*up));
  int i, taken = 0;
  bool changed = TRUE;

  if (up == nullptr) {
    return -1;
  }
  for (i = 0; i < n; i++) {
    if (river[i] && down[i] >= 0) {
      up[down[i]]++;
    }
  }

  while (changed) {
    changed = FALSE;
    for (i = 0; i < n; i++) {
      int d1, d2;

      if (!river[i]) {
        continue;
      }
      /* Squares i, a, c, b: a and b two neighbours of i, c a neighbour
       * of both other than i. */
      for (d1 = 0; d1 < FIELDS_DIRS && river[i]; d1++) {
        int a_ = card[i * FIELDS_DIRS + d1];

        for (d2 = d1 + 1; a_ >= 0 && river[a_] && d2 < FIELDS_DIRS
                          && river[i]; d2++) {
          int b_ = card[i * FIELDS_DIRS + d2], e1;

          if (b_ < 0 || !river[b_]) {
            continue;
          }
          for (e1 = 0; e1 < FIELDS_DIRS; e1++) {
            int c_ = card[a_ * FIELDS_DIRS + e1], e2, sq[4], k, head = -1;
            bool shared = FALSE;

            if (c_ < 0 || c_ == i || !river[c_]) {
              continue;
            }
            for (e2 = 0; e2 < FIELDS_DIRS; e2++) {
              shared = shared || card[b_ * FIELDS_DIRS + e2] == c_;
            }
            if (!shared) {
              continue;
            }
            sq[0] = i;
            sq[1] = a_;
            sq[2] = b_;
            sq[3] = c_;
            for (k = 0; k < 4; k++) {
              if (up[sq[k]] == 0
                  && (head < 0 || flow[sq[k]] < flow[head])) {
                head = sq[k];
              }
            }
            if (head >= 0) {
              river[head] = FALSE;
              if (down[head] >= 0 && up[down[head]] > 0) {
                up[down[head]]--;
              }
              taken++;
              changed = TRUE;
              break;
            }
            for (k = 0; k < 4 && head < 0; k++) {
              int m;

              for (m = 0; m < 4 && head < 0; m++) {
                int f = sq[k], t = sq[m];

                if (f == t || down[f] == t || !borders(card, f, t)
                    || !drains_through(down, f, t)) {
                  continue;
                }
                up[down[f]]--;
                down[f] = t;
                up[t]++;
                head = f;           /* Something was done */
              }
            }
            if (head >= 0) {
              changed = TRUE;
              break;
            }
          }
        }
      }
    }
  }
  free(up);

  return taken;
}

/**********************************************************************//**
  The share of each reached tile's rain that runs off, applied to rain[]
  in place: from 'flat' at rank 0 to all of it at rank 1, in proportion
  to rank[i] (0..1). Tiles not in order[] are left alone.
**************************************************************************/
void fields_runoff(const float *rank, const int *order, int count,
                   float flat, float *rain)
{
  int k;

  for (k = 0; k < count; k++) {
    int i = order[k];

    rain[i] *= flat + (1.0 - flat) * rank[i];
  }
}

/**********************************************************************//**
  Water flow: each tile in order[] collects its own rain and all that
  drains into it through down[]. flow[] is 0 for tiles not in order[]
  except where land drains into them (the water at a river's mouth).
**************************************************************************/
void fields_accumulate(const int *down, const int *order, int count,
                       const float *rain, int n, float *flow)
{
  int i, k;

  for (i = 0; i < n; i++) {
    flow[i] = 0.0;
  }
  for (k = 0; k < count; k++) {
    flow[order[k]] = rain[order[k]];
  }

  /* Upstream tiles come later in order[], so walking it backwards
   * hands each tile's whole flow on before its downstream tile is
   * passed. */
  for (k = count - 1; k >= 0; k--) {
    int t = order[k];

    if (down[t] >= 0) {
      flow[down[t]] += flow[t];
    }
  }
}

struct pit_tile {
  int pit;
  float height;
  int index;
};

/**********************************************************************//**
  Order by pit, then lowest first, then by index.
**************************************************************************/
static int pit_tile_cmp(const void *a, const void *b)
{
  const struct pit_tile *pa = a, *pb = b;

  if (pa->pit != pb->pit) {
    return pa->pit - pb->pit;
  }
  if (pa->height != pb->height) {
    return pa->height < pb->height ? -1 : 1;
  }

  return pa->index - pb->index;
}

/**********************************************************************//**
  Lakes in the pits of a flow routing (fields_flow()), each no larger
  than its basin's water can keep.

  A pit is the land filled above its own height, joined through down[];
  its basin is every tile that drains into it. Tiles of a pit filled
  more than 'depth' can hold its lake. A lake loses to the air as much
  water as its basin gathers when it covers 'share' of the basin: a
  pit that holds no more than that fills to its spill and overflows
  (lake[i] = FIELDS_LAKE_OPEN); a larger one holds a lake on that many
  of its deepest tiles, and no water leaves it (FIELDS_LAKE_CLOSED).
  Every other tile gets 0. So lakes never cover more than 'share' of
  the land that drains into them.

  Returns the number of lake tiles, or -1 if memory runs out.
**************************************************************************/
int fields_lakes(const float *height, const float *filled, const int *down,
                 const int *order, int count, int n, float depth,
                 float share, int *lake)
{
  float *area = malloc(sizeof(*area) * (n > 0 ? n : 1));
  int *pit = malloc(sizeof(*pit) * (n > 0 ? n : 1));
  struct pit_tile *cand = malloc(sizeof(*cand) * (count > 0 ? count : 1));
  int i, k, m = 0, lakes = 0;

  if (area == nullptr || pit == nullptr || cand == nullptr) {
    free(area);
    free(pit);
    free(cand);
    return -1;
  }

  for (i = 0; i < n; i++) {
    area[i] = 0.0;
    pit[i] = -1;
    lake[i] = 0;
  }
  for (k = 0; k < count; k++) {
    area[order[k]] = 1.0;
  }
  for (k = count - 1; k >= 0; k--) {
    if (down[order[k]] >= 0) {
      area[down[order[k]]] += area[order[k]];
    }
  }

  /* Sea-most first: the first tile of a pit reached names it, and the
   * pit's whole basin drains through that tile. */
  for (k = 0; k < count; k++) {
    int d;

    i = order[k];
    d = down[i];
    if (filled[i] > height[i]) {
      pit[i] = (d >= 0 && pit[d] >= 0) ? pit[d] : i;
      if (filled[i] - height[i] > depth) {
        cand[m].pit = pit[i];
        cand[m].height = height[i];
        cand[m].index = i;
        m++;
      }
    }
  }
  qsort(cand, m, sizeof(*cand), pit_tile_cmp);

  for (k = 0; k < m; ) {
    int end = k, room, kind, j;

    while (end < m && cand[end].pit == cand[k].pit) {
      end++;
    }
    room = (int) (share * area[cand[k].pit]);
    kind = end - k <= room ? FIELDS_LAKE_OPEN : FIELDS_LAKE_CLOSED;
    for (j = k; j < end && j - k < room; j++) {
      lake[cand[j].index] = kind;
      lakes++;
    }
    k = end;
  }

  free(area);
  free(pit);
  free(cand);

  return lakes;
}

/**********************************************************************//**
  The surface of each lake tile from fields_lakes(), into level[] (other
  tiles are left alone). An open lake fills its pit to the spill, so its
  surface is filled[i]. A closed lake covers only its pit's deepest
  tiles, so its surface is the height of its highest tile: the greatest
  height[] over the closed lake tiles joined to it through 'card'. Its
  pit's spill level is higher, and land draining into the lake would be
  measured from a level the water never reaches. Returns FALSE only if
  memory runs out.
**************************************************************************/
bool fields_lake_levels(const int *card, int n, const int *lake,
                        const float *height, const float *filled,
                        float *level)
{
  int *queue = malloc(sizeof(*queue) * (n > 0 ? n : 1));
  bool *seen = calloc(n > 0 ? n : 1, sizeof(*seen));
  int i;

  if (queue == nullptr || seen == nullptr) {
    free(queue);
    free(seen);
    return FALSE;
  }

  for (i = 0; i < n; i++) {
    int head = 0, tail = 0, k;
    float top;

    if (lake[i] == FIELDS_LAKE_OPEN) {
      level[i] = filled[i];
    }
    if (lake[i] != FIELDS_LAKE_CLOSED || seen[i]) {
      continue;
    }
    seen[i] = TRUE;
    queue[tail++] = i;
    top = height[i];
    while (head < tail) {
      int t = queue[head++], d;

      top = height[t] > top ? height[t] : top;
      for (d = 0; d < FIELDS_DIRS; d++) {
        int j = card[t * FIELDS_DIRS + d];

        if (j >= 0 && !seen[j] && lake[j] == FIELDS_LAKE_CLOSED) {
          seen[j] = TRUE;
          queue[tail++] = j;
        }
      }
    }
    for (k = 0; k < tail; k++) {
      level[queue[k]] = top;
    }
  }
  free(queue);
  free(seen);

  return TRUE;
}

/**********************************************************************//**
  The level of the water each tile drains to, into base[]: a lake tile's
  own height (its surface), a reached land tile the level its
  downstream tile drains to, anything else 0 (the sea). order[] lists
  the reached tiles sea-most first, so each tile's downstream tile is
  done before it.
**************************************************************************/
void fields_base_levels(const int *down, const int *order, int count,
                        int n, const int *lake, const float *height,
                        float *base)
{
  int i, k;

  for (i = 0; i < n; i++) {
    base[i] = 0.0;
  }
  for (k = 0; k < count; k++) {
    i = order[k];
    base[i] = lake[i] ? height[i] : down[i] >= 0 ? base[down[i]] : 0.0;
  }
}

/**********************************************************************//**
  One pass of stream erosion: each reached land tile is lowered by
  'strength' times its drop to its downstream tile, times the square
  root of its flow over 'river' (at most 1): water as much as a river
  cuts its valley down toward the bed below it, a smaller stream by the
  square root of its share. All drops are measured before any is
  applied, so the order of tiles does not matter. Nothing goes below
  'lowest', so land stays land, and tiles with fixed[i] set (if 'fixed'
  is given) are not cut. Returns FALSE only if memory runs out.
**************************************************************************/
bool fields_erode(float *height, const float *flow, const int *down,
                  const int *order, int count, int n, float strength,
                  float river, float lowest, const int *fixed)
{
  float *cut = malloc(sizeof(*cut) * (n > 0 ? n : 1));
  int k;

  if (cut == nullptr) {
    return FALSE;
  }

  for (k = 0; k < count; k++) {
    int i = order[k];
    float drop, share;

    cut[i] = 0.0;
    if (down[i] < 0 || (fixed != nullptr && fixed[i])) {
      continue;
    }
    drop = height[i] - height[down[i]];
    share = river > 0.0 ? flow[i] / river : 1.0;
    if (drop > 0.0) {
      cut[i] = strength * drop * sqrt(share < 1.0 ? share : 1.0);
    }
  }
  for (k = 0; k < count; k++) {
    int i = order[k];

    height[i] -= cut[i];
    height[i] = height[i] > lowest ? height[i] : lowest;
  }
  free(cut);

  return TRUE;
}

/**********************************************************************//**
  Cut valleys to the graded profile of their streams. A stream keeps a
  slope that is gentler the more water it carries: 'slope' per step for
  as much water as 'river', times its share of that water to the power
  -'concavity' (steeper for less water, gentler for more). Walking
  order[] sea-most first, each reached land tile's graded height is that
  of its downstream tile plus its stream's slope; the land is lowered to
  it where it stands higher, and where it stands lower the profile goes
  on from the land. So ridges, where little water gathers, keep their
  height, while valleys with much water are cut down through the ranges
  they cross, leaving gaps and spurs. The profile follows down[], the
  course the water already takes. Nothing goes below 'lowest'; tiles
  with fixed[i] set (if 'fixed' is given) keep their height, and so does
  a tile with no downstream tile.
**************************************************************************/
void fields_grade(float *height, const float *flow, const int *down,
                  const int *order, int count, float slope,
                  float concavity, float river, float lowest,
                  const int *fixed)
{
  int k;

  for (k = 0; k < count; k++) {
    int i = order[k];
    float f, graded;

    if (down[i] < 0 || (fixed != nullptr && fixed[i])) {
      continue;
    }
    f = flow[i] > 1e-6 ? flow[i] : 1e-6;
    graded = height[down[i]] + slope * pow(river / f, concavity);
    if (height[i] > graded) {
      height[i] = graded > lowest ? graded : lowest;
    }
  }
}

/**********************************************************************//**
  Sediment carried down the water's way, settling where a stream runs
  flatter than its graded slope. Each tile in order[] puts sediment[i]
  into its stream, and load[] gathers what each tile passes on down[],
  as fields_accumulate() gathers water (a tile not in order[] keeps what
  reaches it: the sea at a mouth). Walking upstream first, where a tile
  with ground[i] set has as much water as 'river' (flow[i]) and stands
  below its stream's graded height (its downstream tile's height plus
  the slope fields_grade() gives that water), the stream cannot carry
  all its load: it lays down what it carries up to that height, and if
  it has more, raises its banks (ground beside it in 'adj' with less
  water than 'river', standing lower than the stream now does) to its
  level, so a floodplain is level ground beside its river. What settles
  is taken from what goes on, so a river that builds a plain upstream
  brings less to its mouth. Tiles with fixed[i] set (if 'fixed' is
  given) keep what reaches them: a lake. Heights are raised in place;
  laid[] is what settled on each tile.
**************************************************************************/
void fields_floodplain(const int *adj, float *height, const bool *ground,
                       const float *sediment, const float *flow,
                       const int *down, const int *order, int count, int n,
                       float slope, float concavity, float river,
                       const int *fixed, float *load, float *laid)
{
  int i, k, d;

  for (i = 0; i < n; i++) {
    load[i] = 0.0;
    laid[i] = 0.0;
  }
  for (k = 0; k < count; k++) {
    load[order[k]] = sediment[order[k]];
  }
  for (k = count - 1; k >= 0; k--) {
    int t = order[k];

    if (fixed != nullptr && fixed[t]) {
      continue;
    }
    if (down[t] < 0) {
      continue;
    }
    if (ground[t] && flow[t] >= river && river > 0.0) {
      float graded = height[down[t]]
                     + slope * pow(river / flow[t], concavity);
      float take = graded - height[t];

      if (take > 0.0) {
        take = take < load[t] ? take : load[t];
        height[t] += take;
        laid[t] += take;
        load[t] -= take;
        for (d = 0; d < FIELDS_DIRS && load[t] > 0.0; d++) {
          int j = adj[t * FIELDS_DIRS + d];

          if (j >= 0 && ground[j] && flow[j] < river
              && height[j] < height[t]) {
            take = height[t] - height[j];
            take = take < load[t] ? take : load[t];
            height[j] += take;
            laid[j] += take;
            load[t] -= take;
          }
        }
      }
    }
    load[down[t]] += load[t];
  }
}

/**********************************************************************//**
  Wave energy over the sea, into energy[]. Waves grow with their fetch,
  the open water the wind has blown over: for each tile with sea[i] set,
  the steps followed back along upwind[] over sea, until land, a tile
  with no upwind tile or 'reach' steps, over 'reach' (so 1 is a sea
  grown as far as it will). Then 'passes' passes spread it as waves
  bend round headlands and into bays: each sea tile takes the mean of
  itself and its neighbours in 'grid', land counting 0, since the shore
  takes the waves' energy and gives none back. So the water off a
  headland stays rough while a bay, ringed by land, is calm. Land gets
  0. Returns FALSE only if memory runs out.
**************************************************************************/
bool fields_waves(const struct fields_grid *grid, const int *upwind,
                  const bool *sea, int reach, int passes, float *energy)
{
  float *tmp = malloc(sizeof(*tmp) * (grid->n > 0 ? grid->n : 1));
  int i, pass, d;

  if (tmp == nullptr) {
    return FALSE;
  }
  for (i = 0; i < grid->n; i++) {
    int steps = 0, j = i;

    energy[i] = 0.0;
    if (!sea[i] || reach <= 0) {
      continue;
    }
    while (steps < reach && (j = upwind[j]) >= 0 && sea[j]) {
      steps++;
    }
    energy[i] = (float) steps / reach;
  }
  for (pass = 0; pass < passes; pass++) {
    for (i = 0; i < grid->n; i++) {
      float sum = energy[i];
      int count = 1;

      if (!sea[i]) {
        tmp[i] = 0.0;
        continue;
      }
      for (d = 0; d < FIELDS_DIRS; d++) {
        int j = grid->adj[i * FIELDS_DIRS + d];

        if (j >= 0) {
          sum += sea[j] ? energy[j] : 0.0;
          count++;
        }
      }
      tmp[i] = sum / count;
    }
    memcpy(energy, tmp, sizeof(*energy) * grid->n);
  }
  free(tmp);

  return TRUE;
}

/**********************************************************************//**
  The surf on each land tile, into surf[]: how hard the waves strike it.
  Of its neighbours in adj[] with sea[j] set, each sends its energy[j],
  times (1 + cos a) / 2 for the angle a between the wind there
  (wind_x[j], wind_y[j]) and the way from it to the tile: waves driven
  straight at the shore strike with all their energy, waves running
  along it with half, and none come against the wind. The tile takes
  the most of these. Sea tiles, and a tile with no sea beside it, get
  0. Calm air sends half, as waves along the shore.
**************************************************************************/
void fields_surf(const struct fields_plane *plane, const int *adj,
                 const bool *sea, const float *energy, const float *wind_x,
                 const float *wind_y, float *surf)
{
  int i, d;

  for (i = 0; i < plane->n; i++) {
    surf[i] = 0.0;
    if (sea[i]) {
      continue;
    }
    for (d = 0; d < FIELDS_DIRS; d++) {
      int j = adj[i * FIELDS_DIRS + d];
      float dx, dy, len, c = 0.0, s;

      if (j < 0 || !sea[j]) {
        continue;
      }
      dx = axis_delta(plane->x[i] - plane->x[j], plane->width,
                      plane->wrap_x);
      dy = axis_delta(plane->y[i] - plane->y[j], plane->height,
                      plane->wrap_y);
      len = sqrt(wind_x[j] * wind_x[j] + wind_y[j] * wind_y[j])
            * sqrt(dx * dx + dy * dy);
      if (len > 0.0) {
        c = (wind_x[j] * dx + wind_y[j] * dy) / len;
      }
      s = energy[j] * (1.0 + c) / 2.0;
      surf[i] = s > surf[i] ? s : surf[i];
    }
  }
}

/**********************************************************************//**
  The surface current of the sea, into (cur_x[i], cur_y[i]): the wind
  drives the water its own way, but beside a shore the water cannot run
  into the land, so there the part of the wind toward the land is taken
  away and the current runs along the shore (the longshore drift that
  waves breaking at a slant set up). The way toward the land is the sum
  of the unit steps to the tile's neighbours in adj[] without sea[j].
  Land tiles get no current.
**************************************************************************/
void fields_current(const struct fields_plane *plane, const int *adj,
                    const bool *sea, const float *wind_x,
                    const float *wind_y, float *cur_x, float *cur_y)
{
  int i, d;

  for (i = 0; i < plane->n; i++) {
    float nx = 0.0, ny = 0.0, len, into;

    cur_x[i] = 0.0;
    cur_y[i] = 0.0;
    if (!sea[i]) {
      continue;
    }
    for (d = 0; d < FIELDS_DIRS; d++) {
      int j = adj[i * FIELDS_DIRS + d];
      float dx, dy, step;

      if (j < 0 || sea[j]) {
        continue;
      }
      dx = axis_delta(plane->x[j] - plane->x[i], plane->width,
                      plane->wrap_x);
      dy = axis_delta(plane->y[j] - plane->y[i], plane->height,
                      plane->wrap_y);
      step = sqrt(dx * dx + dy * dy);
      if (step > 0.0) {
        nx += dx / step;
        ny += dy / step;
      }
    }
    cur_x[i] = wind_x[i];
    cur_y[i] = wind_y[i];
    len = sqrt(nx * nx + ny * ny);
    if (len <= 0.0) {
      continue;
    }
    into = (wind_x[i] * nx + wind_y[i] * ny) / len;
    if (into > 0.0) {
      cur_x[i] -= into * nx / len;
      cur_y[i] -= into * ny / len;
    }
  }
}

/**********************************************************************//**
  Whether the tiles of source 'root' (owner[i] == root's owner), joined
  to root by steps in 'card', include one with a neighbour in 'card'
  that is water and no source's: whether a river can run from root
  across its land to water. seen[] and queue[] are scratch; seen[]
  holds no 'stamp' on entry.
**************************************************************************/
static bool reaches_water(const int *card, const bool *water,
                          const int *owner, int root, int stamp,
                          int *seen, int *queue)
{
  int head = 0, tail = 0;

  seen[root] = stamp;
  queue[tail++] = root;
  while (head < tail) {
    int t = queue[head++], d;

    for (d = 0; d < FIELDS_DIRS; d++) {
      int j = card[t * FIELDS_DIRS + d];

      if (j < 0 || seen[j] == stamp) {
        continue;
      }
      if (water[j] && owner[j] < 0) {
        return TRUE;
      }
      if (owner[j] == owner[root]) {
        seen[j] = stamp;
        queue[tail++] = j;
      }
    }
  }

  return FALSE;
}

/**********************************************************************//**
  Cosine of the angle between (dx, dy), of length 'step', and the vector
  (vx, vy); 0 if either is nothing.
**************************************************************************/
static float step_cosine(float dx, float dy, float step, float vx,
                         float vy)
{
  float vl = sqrt(vx * vx + vy * vy);

  return step > 0.0 && vl > 0.0 ? (dx * vx + dy * vy) / (step * vl) : 0.0;
}

/**********************************************************************//**
  The way a river's flow leaves its mouth m, from its last tile 'in' (-1
  for none) into (out_x, out_y): out along its last step, turned
  seaward by the shore, the sum of the unit vectors of that step and of
  the shore's outward normal at the mouth (the sum of the steps to m
  from its land neighbours in 'adj'). A step alone could point only
  along the grid; the normal takes every neighbour the map has.
**************************************************************************/
static void river_outflow(const struct fields_plane *plane, const int *adj,
                          const bool *water, int m, int in, float *out_x,
                          float *out_y)
{
  float nx = 0.0, ny = 0.0, nl, rx, ry, rl;
  int d;

  for (d = 0; d < FIELDS_DIRS; d++) {
    int j = adj[m * FIELDS_DIRS + d];

    if (j >= 0 && !water[j]) {
      nx += axis_delta(plane->x[m] - plane->x[j], plane->width,
                       plane->wrap_x);
      ny += axis_delta(plane->y[m] - plane->y[j], plane->height,
                       plane->wrap_y);
    }
  }
  nl = sqrt(nx * nx + ny * ny);
  *out_x = nl > 0.0 ? nx / nl : 0.0;
  *out_y = nl > 0.0 ? ny / nl : 0.0;
  if (in >= 0) {
    rx = axis_delta(plane->x[m] - plane->x[in], plane->width,
                    plane->wrap_x);
    ry = axis_delta(plane->y[m] - plane->y[in], plane->height,
                    plane->wrap_y);
    rl = sqrt(rx * rx + ry * ry);
    *out_x += rl > 0.0 ? rx / rl : 0.0;
    *out_y += rl > 0.0 ? ry / rl : 0.0;
  }
}

/**********************************************************************//**
  Settle sediment from river mouths as new land.

  Mouth s puts down mouths[s].load, a volume, starting at the water tile
  mouths[s].tile where its river comes out (taken if it is still water).
  A water tile takes its depth[] of the volume to fill, so the same load
  builds more land over a shallow floor than over a deep one. The
  sediment grows from the mouth over the tiles with open[i] set, by
  steps in 'adj' (every neighbour the map has), each time filling the
  tile beside its land that costs least to carry sediment to. A tile's
  cost is its reach on the plane from the mouth (u - m), so the sediment
  thins with its reach and a delta grows out from its mouth as a lobe,
  - times e = 1 + surf * energy[u], for the waves' energy where it
    settles: rough water carries sediment away;
  - times (1 - drift * min(energy[u], 1) * a) for the cosine a between
    the reach and the current (cur_x, cur_y) at the mouth: waves
    breaking at a slant drive the drift along the shore, so it is felt
    where they are;
  - times (1 - jet * b / e) for the cosine b between the reach and the
    way the river's flow leaves the mouth (river_outflow(), from
    mouths[s].inlet, its last tile, -1 for none): the flow carries its
    sediment out as far as the waves let it.
  The lines of equal cost round a mouth are, for the river's flow alone,
  ellipses with the mouth at a focus, and with the drift too, egg
  shapes drawn out along both; the same on any grid, as the plane is.
  So a mouth on a calm sea builds a long lobe out into it, one on a
  rougher sea a broader fan, and one on a rough coast a point drawn
  along the shore with the current. The floor decides how far it
  reaches: over a shelf the load fills many tiles, and when the tile it
  is carried to next is deeper than what is left, what is left settles
  there under water and the delta ends; it is not carried past deep
  water to shallower tiles beyond. A mouth whose sediment fills fewer
  than how->least tiles fills none. Mouths are served in the order
  given, so the first claims the calm water near it.

  Each settled tile's parent[] is the tile it was reached from, -1 for
  a mouth's own tile; settled[] lists the settled tiles in the order
  they were settled, so each comes after its parent. A tile is not
  settled if, with it, none of the mouth's land joined to its mouth by
  steps in 'card' would have a neighbour in 'card' that is water
  ('water', less what has been settled): a river along such steps must
  still reach water. That mouth then settles no more. Returns the number
  settled, or -1 if memory runs out.
**************************************************************************/
int fields_deposit(const struct fields_plane *plane, const int *adj,
                   const int *card, const bool *water, const bool *open,
                   const float *energy, const float *depth,
                   const float *cur_x, const float *cur_y,
                   const struct fields_mouth *mouths, int count_mouths,
                   const struct fields_settling *how, int *parent,
                   int *settled)
{
  int n = plane->n;
  /* Each settled tile pushes each of its neighbours at most once. */
  struct heap_item *heap = malloc(sizeof(*heap)
                                  * ((size_t) n * FIELDS_DIRS + 1));
  float *cost = malloc(sizeof(*cost) * (n > 0 ? n : 1));
  int *via = malloc(sizeof(*via) * (n > 0 ? n : 1));
  int *touched = malloc(sizeof(*touched) * (n > 0 ? n : 1));
  int *owner = malloc(sizeof(*owner) * (n > 0 ? n : 1));
  int *seen = malloc(sizeof(*seen) * (n > 0 ? n : 1));
  int *queue = malloc(sizeof(*queue) * (n > 0 ? n : 1));
  int count = 0, stamp = 0, i, s;

  if (heap == nullptr || cost == nullptr || via == nullptr
      || touched == nullptr || owner == nullptr || seen == nullptr
      || queue == nullptr) {
    free(heap);
    free(cost);
    free(via);
    free(touched);
    free(owner);
    free(seen);
    free(queue);
    return -1;
  }
  for (i = 0; i < n; i++) {
    parent[i] = -1;
    cost[i] = -1.0;
    owner[i] = -1;
    seen[i] = -1;
  }

  for (s = 0; s < count_mouths; s++) {
    int size = 0, seq = 0, ntouched = 0, first = count;
    int m = mouths[s].tile;
    float out_x, out_y, left = mouths[s].load;
    struct heap_item root = { 0.0, seq++, m };

    if (m < 0 || !water[m] || owner[m] >= 0) {
      continue;
    }
    via[m] = -1;
    cost[m] = 0.0;
    river_outflow(plane, adj, water, m, mouths[s].inlet, &out_x, &out_y);
    touched[ntouched++] = m;
    heap_push(heap, &size, root);

    while (size > 0 && left > 0.0) {
      struct heap_item item = heap_pop(heap, &size);
      int t = item.index, d;

      if (owner[t] >= 0 || item.value > cost[t]) {
        continue;   /* Settled, or reachable more cheaply */
      }
      if (depth[t] > left) {
        break;      /* What is left settles under water here */
      }
      owner[t] = s;
      settled[count++] = t;
      if (!reaches_water(card, water, owner, m, stamp++, seen, queue)) {
        /* It would cut the river off from water: stop this mouth. */
        owner[t] = -1;
        count--;
        break;
      }
      parent[t] = via[t];
      left -= depth[t];

      for (d = 0; d < FIELDS_DIRS; d++) {
        int u = adj[t * FIELDS_DIRS + d];
        float dx, dy, reach, rough, drift, jet, c;
        struct heap_item next;

        if (u < 0 || owner[u] >= 0 || !open[u] || cost[u] >= 0.0) {
          continue;
        }
        dx = axis_delta(plane->x[u] - plane->x[m], plane->width,
                        plane->wrap_x);
        dy = axis_delta(plane->y[u] - plane->y[m], plane->height,
                        plane->wrap_y);
        reach = sqrt(dx * dx + dy * dy);
        rough = 1.0 + how->surf * energy[u];
        drift = (energy[u] < 1.0 ? energy[u] : 1.0)
                * step_cosine(dx, dy, reach, cur_x[m], cur_y[m]);
        jet = step_cosine(dx, dy, reach, out_x, out_y);
        c = reach * rough * (1.0 - how->drift * drift)
            * (1.0 - how->jet * jet / rough);
        if (cost[u] < 0.0) {
          touched[ntouched++] = u;
        }
        cost[u] = c;
        via[u] = t;
        next.value = c;
        next.seq = seq++;
        next.index = u;
        heap_push(heap, &size, next);
      }
    }
    for (i = 0; i < ntouched; i++) {
      cost[touched[i]] = -1.0;
    }
    if (count - first < how->least) {
      /* Too little to reach out past the mouth's banks. */
      for (i = first; i < count; i++) {
        owner[settled[i]] = -1;
        parent[settled[i]] = -1;
      }
      count = first;
    }
  }
  free(heap);
  free(cost);
  free(via);
  free(touched);
  free(owner);
  free(seen);
  free(queue);

  return count;
}

/**********************************************************************//**
  Whether tile t is one corner of a ring of four tiles with mark[] set,
  each a step in 'card' from the next: four river tiles so set read as
  a pool, not as rivers (the squares fields_space_rivers() undoes).
**************************************************************************/
bool fields_square(const int *card, const bool *mark, int t)
{
  int d1, d2, e1, e2;

  for (d1 = 0; d1 < FIELDS_DIRS; d1++) {
    int a = card[t * FIELDS_DIRS + d1];

    for (d2 = d1 + 1; a >= 0 && mark[a] && d2 < FIELDS_DIRS; d2++) {
      int b = card[t * FIELDS_DIRS + d2];

      for (e1 = 0; b >= 0 && mark[b] && e1 < FIELDS_DIRS; e1++) {
        int c = card[a * FIELDS_DIRS + e1];

        for (e2 = 0; c >= 0 && c != t && mark[c] && e2 < FIELDS_DIRS;
             e2++) {
          if (card[b * FIELDS_DIRS + e2] == c) {
            return TRUE;
          }
        }
      }
    }
  }

  return FALSE;
}

/* A settled tile that may end a channel. */
struct channel_end {
  int depth;
  int order;
  int tile;
};

/**********************************************************************//**
  Order channel ends deepest first, then first settled.
**************************************************************************/
static int channel_end_cmp(const void *a, const void *b)
{
  const struct channel_end *ea = a, *eb = b;

  if (ea->depth != eb->depth) {
    return eb->depth - ea->depth;
  }

  return ea->order - eb->order;
}

/**********************************************************************//**
  Mark (or with 'set' FALSE, unmark) in mark[] the way from tile t back
  along back[] to its start; returns whether no tile of it is then a
  corner of a ring of marked tiles.
**************************************************************************/
static bool mark_way(const int *card, const int *back, bool *mark, int t,
                     bool set)
{
  bool clear = TRUE;
  int u;

  for (u = t; u >= 0; u = back[u]) {
    mark[u] = set;
  }
  for (u = t; set && u >= 0 && clear; u = back[u]) {
    clear = !fields_square(card, mark, u);
  }

  return clear;
}

/**********************************************************************//**
  The channel a river takes across its delta, for the land settled by
  fields_deposit() (parent[] and settled[0 .. count - 1]): each delta is
  the land with the same source tile (parent -1) at the root of its
  parent[] chain. The channel runs from the source by steps in 'card'
  over the delta's own land, the fewest steps to each tile, to the tile
  furthest from the source so reached that has a neighbour in 'card'
  that is water (water[], with the settled tiles already land), the
  first settled of those if several are as far: channel[i] is set on
  the way, so a river laid along it reaches water. Two rivers do not
  run side by side: a way that would make four river tiles a ring of
  'card' steps, with the tiles river[] marks (if given), every delta's
  source (a river will run there too) and the channels already laid,
  is passed over for the next furthest; if every way would, the
  furthest is taken. Other tiles are left alone. Returns
  FALSE only if memory runs out.
**************************************************************************/
bool fields_channels(const int *card, int n, const bool *water,
                     const bool *river, const int *parent,
                     const int *settled, int count, bool *channel)
{
  int *root = malloc(sizeof(*root) * (n > 0 ? n : 1));
  int *depth = malloc(sizeof(*depth) * (n > 0 ? n : 1));
  int *back = malloc(sizeof(*back) * (n > 0 ? n : 1));
  int *order = malloc(sizeof(*order) * (n > 0 ? n : 1));
  int *queue = malloc(sizeof(*queue) * (count > 0 ? count : 1));
  bool *mark = calloc(n > 0 ? n : 1, sizeof(*mark));
  struct channel_end *ends = malloc(sizeof(*ends) * (count > 0 ? count : 1));
  int i, k, d;

  if (root == nullptr || depth == nullptr || back == nullptr
      || order == nullptr || queue == nullptr || mark == nullptr
      || ends == nullptr) {
    free(root);
    free(depth);
    free(back);
    free(order);
    free(queue);
    free(mark);
    free(ends);
    return FALSE;
  }
  for (i = 0; i < n; i++) {
    root[i] = -1;
    depth[i] = -1;
    mark[i] = river != nullptr && river[i];
  }
  for (k = 0; k < count; k++) {
    int t = settled[k];

    root[t] = parent[t] < 0 ? t : root[parent[t]];
    order[t] = k;
    mark[t] = mark[t] || parent[t] < 0;
  }

  for (k = 0; k < count; k++) {
    int src = settled[k], head = 0, tail = 0, ncand = 0, pick = -1;

    if (parent[src] >= 0) {
      continue;
    }
    depth[src] = 0;
    back[src] = -1;
    queue[tail++] = src;
    while (head < tail) {
      int t = queue[head++];
      bool outlet = FALSE;

      for (d = 0; d < FIELDS_DIRS; d++) {
        int j = card[t * FIELDS_DIRS + d];

        if (j < 0) {
          continue;
        }
        outlet = outlet || water[j];
        if (root[j] == src && depth[j] < 0) {
          depth[j] = depth[t] + 1;
          back[j] = t;
          queue[tail++] = j;
        }
      }
      if (outlet) {
        ends[ncand].depth = depth[t];
        ends[ncand].order = order[t];
        ends[ncand].tile = t;
        ncand++;
      }
    }
    qsort(ends, ncand, sizeof(*ends), channel_end_cmp);
    for (i = 0; i < ncand && pick < 0; i++) {
      if (mark_way(card, back, mark, ends[i].tile, TRUE)) {
        pick = ends[i].tile;
      } else {
        mark_way(card, back, mark, ends[i].tile, FALSE);
      }
    }
    if (pick < 0 && ncand > 0) {
      pick = ends[0].tile;
    }
    for (i = pick; i >= 0; i = back[i]) {
      mark[i] = TRUE;
      channel[i] = TRUE;
    }
  }
  free(root);
  free(depth);
  free(back);
  free(order);
  free(queue);
  free(mark);
  free(ends);

  return TRUE;
}

/**********************************************************************//**
  How many cities each labelled piece of land holds without any two
  sharing a tile of their work areas: sites[l] for l in 0 .. count - 1.
  A city may stand on tiles with site[i] set; area() gives the work
  area around a tile, at most 'area_max' tiles, which may include tiles
  of other pieces or water. Each piece is filled alone, as if no other
  were there, greedily outward from its tiles with from[i] set (or from
  its lowest tile if none) by steps over the grid within the piece: a
  packing a player starting there could make, not the most that fit.
  Returns FALSE if memory ran out.
**************************************************************************/
bool fields_city_sites(const struct fields_grid *grid, const int *label,
                       int count, const bool *site, const bool *from,
                       fields_area_fn area, int area_max, void *data,
                       int *sites)
{
  int n = grid->n;
  int *first = calloc(count + 1, sizeof(*first));
  int *seeds = malloc(sizeof(*seeds) * (n > 0 ? n : 1));
  int *queue = malloc(sizeof(*queue) * (n > 0 ? n : 1));
  int *owner = malloc(sizeof(*owner) * (n > 0 ? n : 1));
  int *tiles = malloc(sizeof(*tiles) * (area_max > 0 ? area_max : 1));
  bool *seen = calloc(n > 0 ? n : 1, sizeof(*seen));
  int i, k, d;
  bool ok = first != nullptr && seeds != nullptr && queue != nullptr
            && owner != nullptr && tiles != nullptr && seen != nullptr;

  /* The 'from' tiles of each piece, together, in tile order. */
  for (i = 0; ok && i < n; i++) {
    owner[i] = -1;
    if (label[i] >= 0 && from[i]) {
      first[label[i] + 1]++;
    }
  }
  for (k = 0; ok && k < count; k++) {
    first[k + 1] += first[k];
    sites[k] = 0;
  }
  for (i = 0; ok && i < n; i++) {
    if (label[i] >= 0 && from[i]) {
      seeds[first[label[i]]++] = i;
    }
  }

  /* Piece by piece, in the order of their lowest tiles. A tile's owner
   * is the last piece whose city covered it, so filling the pieces one
   * after another keeps them apart without clearing anything. */
  for (i = 0; ok && i < n; i++) {
    int l = label[i], head = 0, tail = 0;

    if (l < 0 || seen[i]) {
      continue;
    }
    for (k = l > 0 ? first[l - 1] : 0; k < first[l]; k++) {
      seen[seeds[k]] = TRUE;
      queue[tail++] = seeds[k];
    }
    if (tail == 0) {
      seen[i] = TRUE;
      queue[tail++] = i;
    }
    while (head < tail) {
      int t = queue[head++], len, j;
      bool free_area = site[t];

      for (d = 0; d < FIELDS_DIRS; d++) {
        int u = grid->adj[t * FIELDS_DIRS + d];

        if (u >= 0 && label[u] == l && !seen[u]) {
          seen[u] = TRUE;
          queue[tail++] = u;
        }
      }
      if (!free_area) {
        continue;
      }
      len = area(t, tiles, data);
      for (j = 0; j < len && free_area; j++) {
        free_area = owner[tiles[j]] != l;
      }
      if (free_area) {
        sites[l]++;
        for (j = 0; j < len; j++) {
          owner[tiles[j]] = l;
        }
      }
    }
  }
  free(first);
  free(seeds);
  free(queue);
  free(owner);
  free(tiles);
  free(seen);

  return ok;
}

/**********************************************************************//**
  The rank of a world by how it suits its start positions, for
  fields_fit_better(): 0 if the mode asked for fits; 1 if a later mode
  fits with at least 'spare' room at its least start; 2 if a later mode
  fits with less; 3 if none fits.
**************************************************************************/
static int fit_rank(int steps, float room, float spare, int modes)
{
  if (steps == 0) {
    return 0;
  }
  if (steps < modes) {
    return room >= spare ? 1 : 2;
  }

  return 3;
}

/**********************************************************************//**
  Whether one world suits its start positions better than another, as
  make_fields_map() keeps the best of its draws. A world is told by the
  steps from the 'startpos' mode asked for, along the common code's
  fallback, to the mode used (0 for the mode asked for; 'modes' if no
  mode fits), the least room at any start in that mode, and its
  shortfall of start-worthy tiles. The mode asked for fitting beats all;
  then a later mode with 'spare' room to the least start beats a later
  mode that fits with less, whichever comes first in the fallback; then
  fewer steps, a smaller shortfall, more room.
**************************************************************************/
bool fields_fit_better(int steps, float room, int shortfall,
                       int best_steps, float best_room, int best_shortfall,
                       float spare, int modes)
{
  int rank = fit_rank(steps, room, spare, modes);
  int best_rank = fit_rank(best_steps, best_room, spare, modes);

  if (rank != best_rank) {
    return rank < best_rank;
  }
  if (steps != best_steps) {
    return steps < best_steps;
  }
  if (shortfall != best_shortfall) {
    return shortfall < best_shortfall;
  }

  return room > best_room;
}
