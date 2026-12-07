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

/* The FIELDS map generator: a world built from several independent
 * random fields laid over the map, with terrain chosen from their
 * combination through the ruleset's terrain properties.
 * See doc/README.mapgen-fields. */

#ifdef HAVE_CONFIG_H
#include <fc_config.h>
#endif

#include <math.h>

/* utility */
#include "log.h"
#include "mem.h"
#include "rand.h"

/* common */
#include "game.h"
#include "map.h"

/* server/generator */
#include "fields_math.h"
#include "mapgen_topology.h"

#include "fields_map.h"

/* The shape of one field's noise (see fields_octaves()). 'feature' is
 * the size of its main features in tiles, the same on every map, so a
 * larger map holds more of them rather than larger ones; 'roughness' is
 * the weight of each finer octave relative to the next coarser one (0
 * smooth, 1 ragged); 'broad' the same for each coarser octave, which
 * gives the features a weaker grouping on a larger scale. These are
 * choices of look, not rules of the game. */
struct field_shape {
  float feature;
  float roughness;
  float broad;
};

/* Feature sizes below are for a large map. A map whose longer side is
 * less than FIELDS_SCALE_FULL tiles shrinks them by the square root of
 * its side over that, but never below FIELDS_SCALE_MIN of their size
 * (see feature_scale()). Fixed sizes leave a small map two or three
 * features of each kind, all of one look; sizes in proportion to the
 * map make a large map the same few features magnified.
 * The square root is halfway between, in octaves: a map a quarter as
 * wide holds half as many features across. The floor keeps a feature
 * several tiles wide, so that it still reads as one. */
#define FIELDS_SCALE_FULL 256.0
#define FIELDS_SCALE_MIN 0.5

/* Elevation: landmasses of a few dozen tiles, with coasts ragged enough
 * to give bays and peninsulas. */
static const struct field_shape elevation_shape = { 16, 0.55, 0.5 };

/* Continents: a broad field added to the elevation that gathers the
 * landmasses into continents and leaves oceans between them. Its
 * features are larger than many maps; on a map no wider than one of
 * them it would only tilt the whole map, so it comes in by
 * FIELDS_CONTINENT_WEIGHT as the map's longer side grows from one to
 * two continent sizes, and small maps keep their islands. */
static const struct field_shape continent_shape = { 128, 0.5, 0.5 };
#define FIELDS_CONTINENT_WEIGHT 1.0

/* Volcanism: small, scattered hot spots. */
static const struct field_shape volcanism_shape = { 4, 0.7, 0.5 };

/* Mountain ranges follow the zero line of a ridge field
 * (fields_ridges()): ranges a few dozen tiles apart, winding a little,
 * each FIELDS_RIDGE_WIDTH standard deviations of the noise to either side
 * of its crest; the wider, the more of the land lies on a range's flanks.
 * A crest field raises and lowers the crest along its length, down to
 * FIELDS_CREST_FLOOR of its full height, so a range breaks into high
 * stretches (mountains) and low ones (hills: passes). */
static const struct field_shape ridge_shape = { 32, 0.4, 0.3 };
#define FIELDS_RIDGE_WIDTH 0.4
static const struct field_shape crest_shape = { 16, 0.5, 0.5 };
#define FIELDS_CREST_FLOOR 0.3

/* How far 'flatpoles' reaches from the pole varies along the parallel
 * by this share of its reach per standard deviation of a field of
 * features this size. A flattening that ends on a parallel cuts every
 * continent's polar coast along that parallel. */
#define FIELDS_POLE_REACH 0.25
static const struct field_shape reach_shape = { 32, 0.5, 0.5 };

/* Share of land height that comes from the ranges; the rest is height
 * above the shore, which keeps coasts low and continent cores a little
 * higher. */
#define FIELDS_RELIEF_WEIGHT 0.85

/* Most octaves a field may have: lattices up to 2^FIELDS_MAX_OCTAVES
 * tiles apart, more than the largest map. */
#define FIELDS_MAX_OCTAVES 13

/* Share of the map, by volcanism rank, that is volcanic, and how far
 * the hottest spot is lifted (in units of the ranked elevation). Lifted
 * ground makes island arcs at sea and peaks on land. */
#define FIELDS_VOLCANIC_SHARE 0.08
#define FIELDS_VOLCANIC_UPLIFT 0.35

/* Resolution of one white noise draw. */
#define FIELDS_WHITE_STEPS 65536

/* The world being built, as plain arrays indexed by tile index. */
struct fields_world {
  int n;
  int *adj;              /* Neighbour table, FIELDS_DIRS per tile */
  int *card;             /* The same, cardinal steps only (river steps) */
  struct fields_grid grid;
  float *px, *py;        /* Tile positions for noise */
  struct fields_plane plane;
  float extent;          /* Longer side of the plane */
  float scale;           /* Of feature sizes, by feature_scale() */
  float *elev;           /* Elevation, ranked over the map: 0..1 */
  float sea;             /* Elevation of the shore */
  bool *water;
  float *height;         /* Land elevation above the shore: 0..1; after
                          * the water, the relief the ranges have left,
                          * over the tile's neighbourhood, ranked */
  float *raw;            /* The same before ranking: relief and height
                          * above the shore as they are made */
  float *work;           /* Scratch */
  float *white;          /* White noise for the deepest field */
  int max_octaves;
};

/**********************************************************************//**
  Fill 'out' with a standardized random field of the given shape.
**************************************************************************/
static bool make_field(struct fields_world *w,
                       const struct field_shape *shape, float *out)
{
  float weights[FIELDS_MAX_OCTAVES];
  int octaves = fields_octaves(w->extent, shape->feature * w->scale,
                               shape->roughness, shape->broad,
                               FIELDS_MAX_OCTAVES, weights);
  int i;

  fc_assert_ret_val(octaves <= w->max_octaves, FALSE);
  for (i = 0; i < octaves * w->n; i++) {
    w->white[i] = (float) fc_rand(FIELDS_WHITE_STEPS) / FIELDS_WHITE_STEPS;
  }

  return fields_noise(&w->plane, w->white, octaves, weights, out);
}

/**********************************************************************//**
  How much feature sizes shrink on a map whose longer side is 'extent'
  tiles: 1 from FIELDS_SCALE_FULL up, then with the square root of the
  side, down to FIELDS_SCALE_MIN. It is continuous in the map size, so
  no size makes the look jump.
**************************************************************************/
static float feature_scale(float extent)
{
  return CLIP(FIELDS_SCALE_MIN, sqrt(extent / FIELDS_SCALE_FULL), 1.0);
}

/**********************************************************************//**
  Allocate the world's arrays, build its neighbour table from the map's
  own adjacency, which knows topology and wrapping, and place each tile
  on a plane for the noise.

  The plane uses natural coordinates, in which every topology is about
  as wide per tile as it is tall. On iso maps a cardinal step there is
  one unit across and one down, so those are scaled by 1/sqrt(2) to
  make a step about one unit. Wrapping is along native axes, which are
  the natural axes.
**************************************************************************/
static void world_init(struct fields_world *w)
{
  float weights[FIELDS_MAX_OCTAVES];
  int i;

  w->n = MAP_INDEX_SIZE;

  w->adj = fc_malloc(sizeof(*w->adj) * w->n * FIELDS_DIRS);
  w->card = fc_malloc(sizeof(*w->card) * w->n * FIELDS_DIRS);
  w->elev = fc_malloc(sizeof(*w->elev) * w->n);
  w->water = fc_malloc(sizeof(*w->water) * w->n);
  w->height = fc_malloc(sizeof(*w->height) * w->n);
  w->raw = fc_malloc(sizeof(*w->raw) * w->n);
  w->work = fc_malloc(sizeof(*w->work) * w->n);

  whole_map_iterate(&(wld.map), ptile) {
    int d;

    for (d = 0; d < FIELDS_DIRS; d++) {
      struct tile *adj = mapstep(&(wld.map), ptile, d);
      int slot = tile_index(ptile) * FIELDS_DIRS + d;

      w->adj[slot] = adj != nullptr ? tile_index(adj) : -1;
      w->card[slot] = is_cardinal_dir(d) ? w->adj[slot] : -1;
    }
  } whole_map_iterate_end;
  w->grid.n = w->n;
  w->grid.adj = w->adj;

  w->px = fc_malloc(sizeof(*w->px) * w->n);
  w->py = fc_malloc(sizeof(*w->py) * w->n);
  {
    float unit = MAP_IS_ISOMETRIC ? sqrt(0.5) : 1.0;

    for (i = 0; i < w->n; i++) {
      int x, y;

      index_to_native_pos(&x, &y, i);
      w->px[i] = (MAP_IS_ISOMETRIC ? 2 * x + (y & 1) : x) * unit;
      w->py[i] = y * unit;
    }
    w->plane.n = w->n;
    w->plane.x = w->px;
    w->plane.y = w->py;
    w->plane.width = (MAP_IS_ISOMETRIC ? 2 : 1) * MAP_NATIVE_WIDTH * unit;
    w->plane.height = MAP_NATIVE_HEIGHT * unit;
    w->plane.wrap_x = current_wrap_has_flag(WRAP_X);
    w->plane.wrap_y = current_wrap_has_flag(WRAP_Y);
  }

  /* Every field has as many octaves as fit the plane, whatever its
   * shape. */
  w->extent = MAX(w->plane.width, w->plane.height);
  w->scale = feature_scale(w->extent);

  w->max_octaves = fields_octaves(w->extent, 2, 0.5, 0.5,
                                  FIELDS_MAX_OCTAVES, weights);
  w->white = fc_malloc(sizeof(*w->white) * w->n * w->max_octaves);
}

/**********************************************************************//**
  Free the world's arrays.
**************************************************************************/
static void world_free(struct fields_world *w)
{
  free(w->adj);
  free(w->px);
  free(w->py);
  free(w->card);
  free(w->elev);
  free(w->water);
  free(w->height);
  free(w->raw);
  free(w->work);
  free(w->white);
}

/**********************************************************************//**
  Set the shore at elevation w->sea: which tiles are water, and the
  height of the land, from its height above the shore and the relief
  (w->raw), ranked over the land (w->height).
**************************************************************************/
static bool set_shore(struct fields_world *w, const float *relief,
                      bool *land)
{
  int i;

  for (i = 0; i < w->n; i++) {
    float base = (w->elev[i] - w->sea) / MAX(1.0 - w->sea, 1e-6);

    w->water[i] = w->elev[i] < w->sea;
    land[i] = !w->water[i];
    w->raw[i] = w->water[i] ? 0.0
      : (1.0 - FIELDS_RELIEF_WEIGHT) * base
        + FIELDS_RELIEF_WEIGHT * relief[i];
    w->height[i] = 0.0;
  }

  return fields_rank(w->raw, land, w->n, w->height);
}

/**********************************************************************//**
  How much the land at a tile is flattened toward a pole, 'flat' at
  the pole: from nothing at colatitude 'start' (times 1 + 'reach', a
  standard normal field scaled by FIELDS_POLE_REACH) down to 1 - flat
  at the pole, in a straight ramp, and that at a map edge near a pole.
**************************************************************************/
static float pole_factor(const struct tile *ptile, float reach, float flat,
                         float start)
{
  float span = start * MAX(0.1, 1.0 + FIELDS_POLE_REACH * reach);

  if (map_colatitude(ptile) > span) {
    /* Not near a pole; at a map edge that does not wrap, nothing. */
    return near_singularity(ptile) ? 0.0 : 1.0;
  }
  if (near_singularity(ptile)) {
    return 1.0 - flat;
  }

  return 1.0 - (1.0 - map_colatitude(ptile) / span) * flat;
}

/**********************************************************************//**
  Make the elevation field and set the sea level so that 'landmass'
  percent of the map is land; then raise the land's ranges.

  The landmass noise, with the continent field on larger maps, is
  ranked and lifted where the volcanism field is hottest,
  then lowered toward the poles (pole_factor()) by 'flatpoles', with
  'separatepoles' also to nothing at the pole across the polar
  latitudes (within 2 * ICE_BASE_LEVEL, the frozen line), so that no
  continent reaches a pole (the ice keeps its strait from them, see
  make_polar_ice()), and at map edges that do not wrap, then ranked
  again. Since a
  ranked field is spread evenly over [0, 1], the shore is simply at
  1 - landmass / 100.

  Land height mixes height above the shore with the ranges: ridges
  (fields_ridges()) whose crests the crest field raises and lowers, and
  the volcanic hot spots, whichever is higher. It is ranked over the
  land, so that a share of the land is a threshold on it.
**************************************************************************/
static bool make_elevation(struct fields_world *w)
{
  float continent = FIELDS_CONTINENT_WEIGHT
    * CLIP(0.0, w->extent / continent_shape.feature - 1.0, 1.0);
  float *heat = fc_malloc(sizeof(*heat) * w->n);
  float *reach = fc_malloc(sizeof(*reach) * w->n);
  bool *land = fc_malloc(sizeof(*land) * w->n);
  bool ok;
  int i;

  ok = make_field(w, &elevation_shape, w->elev);
  if (ok && continent > 0.0) {
    ok = make_field(w, &continent_shape, w->work);
    for (i = 0; ok && i < w->n; i++) {
      w->elev[i] += continent * w->work[i];
    }
  }
  ok = ok && fields_rank(w->elev, nullptr, w->n, w->elev)
       && make_field(w, &volcanism_shape, heat)
       && fields_rank(heat, nullptr, w->n, heat);

  for (i = 0; ok && i < w->n; i++) {
    heat[i] = MAX(0.0, (heat[i] - (1.0 - FIELDS_VOLCANIC_SHARE))
                       / FIELDS_VOLCANIC_SHARE);
    w->elev[i] += FIELDS_VOLCANIC_UPLIFT * heat[i];
  }

  /* The ranges' fields are drawn before the pole's reach, so that a
   * world keeps its ranges whatever is added after them. */
  ok = ok && make_field(w, &ridge_shape, w->work)
       && make_field(w, &crest_shape, w->height)
       && make_field(w, &reach_shape, reach);
  if (ok) {
    whole_map_iterate(&(wld.map), ptile) {
      i = tile_index(ptile);
      w->elev[i] *= pole_factor(ptile, reach[i],
                                wld.map.server.flatpoles / 100.0,
                                2.5 * ICE_BASE_LEVEL);
      if (wld.map.server.separatepoles) {
        w->elev[i] *= pole_factor(ptile, reach[i], 1.0,
                                  2 * ICE_BASE_LEVEL);
      }
    } whole_map_iterate_end;
  }

  ok = ok && fields_rank(w->elev, nullptr, w->n, w->elev)
       && fields_rank(w->height, nullptr, w->n, w->height);

  if (ok) {
    float land_share = CLIP(0.01, wld.map.server.landpercent / 100.0, 1.0);

    /* The relief, into heat[]. */
    fields_ridges(w->work, w->n, FIELDS_RIDGE_WIDTH, w->work);
    for (i = 0; i < w->n; i++) {
      float crest = FIELDS_CREST_FLOOR
                    + (1.0 - FIELDS_CREST_FLOOR) * w->height[i];

      heat[i] = MAX(w->work[i] * crest, heat[i]);
    }

    /* 'flatpoles' flattens the land at the poles, so it takes the
     * relief down by the same factor as the elevation: at 100 the polar
     * land has no ranges. */
    whole_map_iterate(&(wld.map), ptile) {
      i = tile_index(ptile);
      heat[i] *= pole_factor(ptile, reach[i],
                             wld.map.server.flatpoles / 100.0,
                             2.5 * ICE_BASE_LEVEL);
    } whole_map_iterate_end;

    w->sea = 1.0 - land_share;
    ok = set_shore(w, heat, land);
  }
  free(heat);
  free(reach);
  free(land);

  return ok;
}

/**********************************************************************//**
  Make the fields of a FIELDS world. Returns FALSE only if memory runs
  out.
**************************************************************************/
bool make_fields_map(void)
{
  struct fields_world w;
  bool ok;

  world_init(&w);
  ok = make_elevation(&w);
  if (!ok) {
    log_error("FIELDS generator ran out of memory.");
  }
  world_free(&w);

  return ok;
}
