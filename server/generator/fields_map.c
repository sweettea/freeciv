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
#include <string.h>

/* utility */
#include "log.h"
#include "mem.h"
#include "rand.h"

/* common */
#include "extras.h"
#include "game.h"
#include "map.h"
#include "road.h"

/* server/generator */
#include "fields_math.h"
#include "mapgen_topology.h"
#include "mapgen_utils.h"
#include "temperature_map.h"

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

/* Temperature noise: broad, gentle departures from the latitude rule. */
static const struct field_shape temperature_shape = { 32, 0.5, 0.5 };

/* Rainfall: weather systems a dozen or two tiles across. */
static const struct field_shape rainfall_shape = { 16, 0.5, 0.5 };

/* Drainage and wildness: regions smaller than a landmass, so one
 * landmass holds several kinds of country. */
static const struct field_shape drainage_shape = { 8, 0.6, 0.5 };
static const struct field_shape wildness_shape = { 8, 0.6, 0.5 };

/* Fine relief: rises and hollows a tile or two across, which turn
 * water this way and that on the plains (see make_water()). */
static const struct field_shape fine_shape = { 2, 0.5, 0.5 };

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

/* With 'separatepoles' the polar ice keeps a strait of open sea from
 * all other land, from one tile to FIELDS_POLE_STRAIT wide, its width
 * varying along the coast with a field of features this size: the sea
 * between follows the land's own coasts. */
#define FIELDS_POLE_STRAIT 3
static const struct field_shape strait_shape = { 8, 0.5, 0.5 };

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

/* How far 'wetness' moves rainfall: from 0 to 100 it shifts the ranked
 * rainfall of every tile by this much in all, centred on 50. */
#define FIELDS_WETNESS_SHIFT 0.5

/* Earth's circulation cells meet at 30 and 60 degrees of latitude:
 * between the equator and 30 the wind blows from the east (trade
 * winds), between 30 and 60 from the west, beyond 60 from the east. As
 * colatitudes: */
#define FIELDS_TRADE_WIND_COLAT (MAX_COLATITUDE * 2 / 3)
#define FIELDS_POLAR_WIND_COLAT (MAX_COLATITUDE / 3)

/* The prevailing wind turns over this many colatitude units (10
 * degrees) to either side of a boundary between cells, rather than
 * flipping from one row to the next. */
#define FIELDS_WIND_SHIFT (MAX_COLATITUDE / 9)

/* Weather turns the wind: two noise fields, one per direction on the
 * plane, each with this deviation relative to the prevailing wind, so
 * that air crosses the land along winding paths and not along rows. */
static const struct field_shape wind_shape = { 32, 0.5, 0.5 };
#define FIELDS_WIND_TURN 0.5

/* However the weather turns it, the wind keeps within this angle of
 * east-west (fields_wind_limit()). Where the prevailing wind passes
 * through zero, along the boundaries between cells, the noise alone
 * would set its direction and it would blow north or south outright;
 * limited, it blows weakly east or west at a slant, and its rain
 * shadows lie offset at a slant rather than along a meridian. */
#define FIELDS_WIND_LIMIT (M_PI / 6.0)

/* How wind carries moisture inland (see fields_rain_shadow()): it looks
 * 32 tiles upwind for the sea; air long over land holds half the
 * moisture of sea air, and over each land tile air moves 8% of the way
 * toward that, so sea air dries and air behind a range recovers within
 * a dozen tiles or so; climbing the whole height of the land in small
 * steps rains out about 3/4 (1 - e^-1.4) of what it holds, falling on
 * the windward slope. */
static const struct fields_rain_params rain_params = {
  .reach = 32, .inland = 0.5, .mixing = 0.08,
  .shadow = 1.4, .orographic = 3.0
};

/* Passes of smoothing over the rain shadow, so that neighbouring rows
 * of wind, each followed on its own, blend into one weather. */
#define FIELDS_SHADOW_BLEND 2

/* Share of rainfall that comes from the wind and the rain shadow; the
 * rest comes from the rainfall noise field. */
#define FIELDS_SHADOW_WEIGHT 0.5

/* Dry country (desert, or tundra in the cold) is where the rain falls
 * short of what the land's warmth evaporates. Warmth is 0 on the cold
 * line and 1 on the tropical line, both of which the 'temperature'
 * setting moves (see make_temperature()), and at most FIELDS_HEAT_MAX
 * beyond it: so a hot world is a dry one, a cold one has little desert,
 * and the hottest land evaporates twice what the tropical line does.
 * Land is dry where rainfall (ranked over the land, 0..1, shifted by
 * 'wetness') is below FIELDS_DRY times its warmth. Drainage moves the
 * limit: well drained land dries out sooner, by FIELDS_DRAINAGE_DRYING
 * from the worst to the best drained. Water gathered from upstream
 * waters the ground too: the limit falls in proportion to the flow
 * through the tile, to nothing where a river's worth has gathered, so
 * drainage lines from wetter country cut into a desert and break it.
 * So does the floor of a valley cut by the water of a river's catchment
 * of land, though no river runs in it today: its floor keeps water from
 * the climates that cut it (wells, oases), so a valley that crosses dry
 * country is not desert; a valley draining less land is watered in
 * proportion. Only country far from every valley is a desert's core. */
#define FIELDS_DRY 0.2
#define FIELDS_HEAT_MAX 2.0
#define FIELDS_DRAINAGE_DRYING 0.2

/* Wet, badly drained lowland is swamp: rainfall above the first,
 * drainage below the second, height above the shore below the third. */
#define FIELDS_SWAMP_RAIN 0.7
#define FIELDS_SWAMP_DRAINAGE 0.3
#define FIELDS_LOWLAND 0.35

/* Resolution of one white noise draw. */
#define FIELDS_WHITE_STEPS 65536

/* Largest departure of temperature from the latitude rule, as a share
 * of MAX_COLATITUDE per standard deviation of the noise. */
#define FIELDS_TEMPERATURE_NOISE 0.04

/* How much colder the highest land is than the shore, as a share of its
 * colatitude: enough that the high ranges of temperate latitudes carry
 * cold country, not so much that tropical ranges freeze. */
#define FIELDS_LAPSE 0.3

/* Stream erosion (fields_erode()), on land height before it is ranked:
 * passes, and the share of its drop that a river's catchment cuts from
 * a tile in one pass (a smaller one cuts less, by the square root of
 * its share). */
#define FIELDS_EROSION_PASSES 3
#define FIELDS_EROSION 0.5

/* How hard water wears the land: the slope a valley floor keeps under a
 * river's catchment, in land height before ranking (ranges up to about
 * 1, plains within 1 - FIELDS_RELIEF_WEIGHT) per step. This is the
 * erosion's one dial, and the amount of solid mountain left reads it:
 * the lower, the deeper valleys cut into the ranges, so a broad range
 * is dissected into ridges with valleys between them, and the water of
 * two close ranges, gathering in the gap, wears it down to lowland. Too
 * low, and nearly all land is cut to the climb of its water from the
 * sea or a lake, so that every ridge between two valleys is hills and
 * the ranges themselves are lost in a net of them.
 * A smaller catchment keeps a steeper slope, a larger one a gentler,
 * by its share of a river's water to the power -FIELDS_CONCAVITY:
 * Earth's rivers steepen toward their heads about so (the slope falls
 * with the area drained to a power commonly put between 0.4 and 0.7).
 * The larger it is, the more the big streams cut against the ridges
 * between them. */
#define FIELDS_GRADE_SLOPE 0.0025
#define FIELDS_CONCAVITY 0.6

/* Erosion leaves land at least this high above the shore. */
#define FIELDS_LAND_FLOOR 0.001

/* A river begins where the rain of FIELDS_RIVER_SOURCE tiles has
 * gathered, at FIELDS_MEAN_RAIN a tile (the mean of rainfall ranked over
 * the land, before 'wetness' shifts it): on a large map, enough for
 * rivers to reach most lowland without filling every valley. A river is
 * a line a tile wide, so the share of the land it takes is its length
 * per tile of land, and that falls with the catchment in tiles (about
 * as its inverse square root) whatever the size of the features. A
 * catchment that shrank with the features' area would leave a small
 * map's land crowded with rivers (one in eight tiles at 80x50); one that
 * did not shrink would leave its smaller valleys dry. It shrinks with
 * the feature scale itself, the length of a valley: a smaller map's
 * valleys each still gather a river, and its share of river land is
 * larger by about the inverse square root of the scale. */
#define FIELDS_RIVER_SOURCE 20
#define FIELDS_MEAN_RAIN 0.5

/* Of the rain on the lowest land, the share that runs off into streams
 * (the rest soaks in or evaporates): on Earth's land about 0.3 m of
 * 0.8 m a year. Rain on a slope runs off before it can soak in, and
 * land that stands high above the water it drains to stands on long
 * slopes, so the share rises with the rank of that height over the
 * land, to all of it on the highest. Ranked, the land's mean share is
 * halfway between, and the river threshold counts that mean: rivers
 * gather as much water in all as at that mean share everywhere, but
 * high ground gathers a river's worth from a smaller catchment, so
 * rivers rise among the ranges and lowland streams start further
 * down. */
#define FIELDS_RUNOFF (0.3 / 0.8)

/* A pit filled deeper than this (in land height, 0..1) holds a lake. */
#define FIELDS_LAKE_DEPTH 0.03

/* A lake loses to the air what its basin gathers once it covers this
 * share of the basin: a pit larger than that holds a lake without an
 * outlet, no larger. On Earth's land (rain about 0.8 m a year, of which
 * about 0.3 m runs off; open water evaporates about 1.2 m) the balance
 * is 0.3 / (1.2 - 0.8 + 0.3), about 0.4 of the basin. The land's rain
 * comes from the sea, so a world with more sea than Earth's
 * (FIELDS_EARTH_SEA) gives its land more and one with less gives less,
 * in proportion to sea over land; 'wetness' moves it with the rain.
 * So at landmass 85 lakes take at most a thirtieth of their basins, and
 * the sea can always make room for them (see make_elevation()). */
#define FIELDS_LAKE_BASIN 0.4
#define FIELDS_EARTH_SEA 0.71

/* The sea is moved at most this many times to leave 'landmass' percent
 * of the map as land once lakes have drowned their pits, stopping when
 * it is within FIELDS_SHORE_TOLERANCE of the map (a fifth of a point of
 * 'landmass'). */
#define FIELDS_SHORE_STEPS 8
#define FIELDS_SHORE_TOLERANCE 0.002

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
  struct fields_rain_params weather; /* rain_params at that scale */
  float *elev;           /* Elevation, ranked over the map: 0..1 */
  float sea;             /* Elevation of the shore */
  bool *water;
  float *height;         /* Land elevation above the shore: 0..1; after
                          * the water, the relief the ranges have left,
                          * over the tile's neighbourhood, ranked */
  float *peak;           /* Rank of a high tile's own relief left among
                          * the high tiles: 0..1 */
  float *relief;         /* The ranges' relief as raised, before any
                          * water: ridges and hot spots */
  float *raw;            /* The same before ranking: relief and height
                          * above the shore as they are made */
  temperature_type *temp; /* Temperature class */
  float *warmth;         /* 0 on the cold line, 1 on the tropical line */
  bool *ice;             /* Frozen sea made polar land */
  int *lake;             /* Lake tiles, by fields_lakes(); water */
  struct extra_type **river; /* River on the tile, or nullptr */
  float *filled;         /* Height with pits filled to their spill */
  float *flow;           /* Water flowing through the tile */
  float *valley;         /* Land draining through the tile, in tiles, as
                          * the valleys were cut */
  float river_flow;      /* Flow at which a river begins */
  int *down;             /* Where the tile's water goes, or -1 */
  int *order;            /* Land reached by the flood, sea-most first */
  int reached;           /* Length of order[] */
  float *rain;           /* Rainfall, ranked over the land, then shifted
                          * by 'wetness' */
  float *drain;          /* Drainage, ranked over the land */
  float *wild;           /* Wildness, ranked over the land */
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
  w->ice = fc_calloc(w->n, sizeof(*w->ice));
  w->lake = fc_calloc(w->n, sizeof(*w->lake));
  w->river = fc_calloc(w->n, sizeof(*w->river));
  w->filled = fc_malloc(sizeof(*w->filled) * w->n);
  w->flow = fc_malloc(sizeof(*w->flow) * w->n);
  w->valley = fc_calloc(w->n, sizeof(*w->valley));
  w->down = fc_malloc(sizeof(*w->down) * w->n);
  w->order = fc_malloc(sizeof(*w->order) * w->n);
  w->elev = fc_malloc(sizeof(*w->elev) * w->n);
  w->water = fc_malloc(sizeof(*w->water) * w->n);
  w->height = fc_malloc(sizeof(*w->height) * w->n);
  w->raw = fc_malloc(sizeof(*w->raw) * w->n);
  w->peak = fc_calloc(w->n, sizeof(*w->peak));
  w->relief = fc_calloc(w->n, sizeof(*w->relief));
  w->temp = fc_malloc(sizeof(*w->temp) * w->n);
  w->warmth = fc_malloc(sizeof(*w->warmth) * w->n);
  w->rain = fc_malloc(sizeof(*w->rain) * w->n);
  w->drain = fc_malloc(sizeof(*w->drain) * w->n);
  w->wild = fc_malloc(sizeof(*w->wild) * w->n);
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

  /* The wind's lengths (how far it looks for the sea, how soon air
   * recovers behind a range) are lengths in the weather, which shrinks
   * with the features. */
  w->weather = rain_params;
  w->weather.reach = MAX(1, (int) (rain_params.reach * w->scale + 0.5));
  w->weather.mixing = MIN(1.0, rain_params.mixing / w->scale);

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
  free(w->ice);
  free(w->lake);
  free(w->river);
  free(w->filled);
  free(w->flow);
  free(w->valley);
  free(w->down);
  free(w->order);
  free(w->elev);
  free(w->water);
  free(w->height);
  free(w->raw);
  free(w->peak);
  free(w->relief);
  free(w->temp);
  free(w->warmth);
  free(w->rain);
  free(w->drain);
  free(w->wild);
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
  How far 'wetness' moves every tile's rainfall (FIELDS_WETNESS_SHIFT).
**************************************************************************/
static float wetness_shift(void)
{
  return (wld.map.server.wetness - 50) / 100.0 * FIELDS_WETNESS_SHIFT;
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
  percent of the map is land once lakes have drowned the pits; then
  raise the land's ranges.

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

  Ranges ring basins, and their deep pits hold lakes, each no larger
  than its basin's water keeps (fields_lakes(), FIELDS_LAKE_BASIN); the
  lakes are decided here and stay water from now on. They take land, so
  the sea is moved by the land missing and the lakes made again, a few
  times: the ranking of elevation makes each move exact in tiles, and
  as lakes take at most a share of the land that drains into them, each
  move leaves less missing than the one before.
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
    int target = wld.map.server.landpercent * w->n / 100;
    float land_share = CLIP(0.01, wld.map.server.landpercent / 100.0, 1.0);
    float share = FIELDS_LAKE_BASIN
                  * MAX(0.0, FIELDS_MEAN_RAIN + wetness_shift())
                  / FIELDS_MEAN_RAIN
                  * ((1.0 - land_share) / land_share)
                  / (FIELDS_EARTH_SEA / (1.0 - FIELDS_EARTH_SEA));
    float best_sea = 0.0;
    int step, best = -1;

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
    memcpy(w->relief, heat, sizeof(*heat) * w->n);

    /* Each step moves the sea by the land missing; the best level seen
     * is kept, so a world whose pits outgrow every move still keeps the
     * nearest. */
    w->sea = 1.0 - land_share;
    for (step = 0; ok; step++) {
      int lakes, dry = 0, missing;

      ok = set_shore(w, heat, land)
           && fields_flow(w->height, w->water, w->card, w->n, w->filled,
                          w->down, w->order, &w->reached);
      lakes = ok ? fields_lakes(w->height, w->filled, w->down, w->order,
                                w->reached, w->n, FIELDS_LAKE_DEPTH, share,
                                w->lake) : -1;
      ok = lakes >= 0;
      for (i = 0; i < w->n; i++) {
        dry += land[i];
      }
      missing = target - (dry - lakes);
      if (best < 0 || abs(missing) < best) {
        best = abs(missing);
        best_sea = w->sea;
      }
      if (!ok || abs(missing) <= FIELDS_SHORE_TOLERANCE * w->n) {
        break;
      }
      if (step == FIELDS_SHORE_STEPS - 1) {
        /* Not met: go back to the nearest. */
        w->sea = best_sea;
        ok = set_shore(w, heat, land)
             && fields_flow(w->height, w->water, w->card, w->n, w->filled,
                            w->down, w->order, &w->reached)
             && fields_lakes(w->height, w->filled, w->down, w->order,
                             w->reached, w->n, FIELDS_LAKE_DEPTH, share,
                             w->lake) >= 0;
        break;
      }
      w->sea = CLIP(0.0, w->sea - (float) missing / w->n, 1.0);
    }
    log_verbose("FIELDS: sea moved %d times; lakes take at most %.3f of "
                "a basin; land %d tiles from landmass", step, share, best);

    /* A lake's surface is its level (fields_lake_levels()). */
    ok = ok && fields_lake_levels(w->card, w->n, w->lake, w->height,
                                  w->filled, w->height);
    for (i = 0; ok && i < w->n; i++) {
      if (w->lake[i]) {
        w->water[i] = TRUE;
      }
    }
  }
  free(heat);
  free(reach);
  free(land);

  return ok;
}

/**********************************************************************//**
  Make the temperature field: colatitude (which already knows
  'northlatitude', 'southlatitude' and the topology), cooled with
  height above the shore, plus broad noise. The latitudes decide how
  much of the world lies in each climate and the 'temperature' setting
  where the lines between climates fall; height and weather should only
  move those lines about, not widen the frozen zone. So when the map
  spans a wide enough range of colatitude the result is spread evenly
  back over that range, the same share of tiles at each colatitude as
  latitude alone gives. It is then classified into zones by the game's
  levels for the 'temperature' setting (mapgen_topology.h), and the
  warmth of each tile (see FIELDS_DRY) taken from the same levels.
**************************************************************************/
static bool make_temperature(struct fields_world *w)
{
  float *t = w->work;
  int i;

  if (!make_field(w, &temperature_shape, t)) {
    return FALSE;
  }

  whole_map_iterate(&(wld.map), ptile) {
    i = tile_index(ptile);
    t[i] = map_colatitude(ptile) * (1.0 - FIELDS_LAPSE * w->height[i])
           + FIELDS_TEMPERATURE_NOISE * MAX_COLATITUDE * t[i];
  } whole_map_iterate_end;

  if (REAL_COLATITUDE_RANGE(wld.map) >= MAX_COLATITUDE * 2 / 5) {
    if (!fields_rank(t, nullptr, w->n, t)) {
      return FALSE;
    }
    for (i = 0; i < w->n; i++) {
      t[i] = MIN_REAL_COLATITUDE(wld.map)
             + t[i] * REAL_COLATITUDE_RANGE(wld.map);
    }
  }

  for (i = 0; i < w->n; i++) {
    w->warmth[i] = CLIP(0.0, (float) (t[i] - COLD_LEVEL)
                             / MAX(1, TROPICAL_LEVEL - COLD_LEVEL),
                        FIELDS_HEAT_MAX);
    if (t[i] >= TROPICAL_LEVEL) {
      w->temp[i] = TT_TROPICAL;
    } else if (t[i] >= COLD_LEVEL) {
      w->temp[i] = TT_TEMPERATE;
    } else if (t[i] >= 2 * ICE_BASE_LEVEL) {
      w->temp[i] = TT_COLD;
    } else {
      w->temp[i] = TT_FROZEN;
    }
  }

  return TRUE;
}

/**********************************************************************//**
  The prevailing wind at a colatitude, east-west on the plane: +1 from
  the west, -1 from the east, turning smoothly across the boundaries
  between cells.
**************************************************************************/
static float prevailing_wind(int colat)
{
  float polar = CLIP(-1.0, (float) (colat - FIELDS_POLAR_WIND_COLAT)
                           / FIELDS_WIND_SHIFT, 1.0);
  float trade = CLIP(-1.0, (float) (FIELDS_TRADE_WIND_COLAT - colat)
                           / FIELDS_WIND_SHIFT, 1.0);

  return MIN(polar, trade);
}

/**********************************************************************//**
  Make the wind's rainfall with its rain shadows (fields_rain_shadow())
  into 'out', ranked over the land. The wind is the prevailing wind of
  the latitude turned by noise, kept within FIELDS_WIND_LIMIT of
  east-west; each tile's upwind neighbour follows it
  (fields_upwind()). It is laid on the same plane as the noise and uses
  the map's own neighbour table, so it works on every topology and wrap.
**************************************************************************/
static bool make_rain_shadow(struct fields_world *w, const bool *land,
                             float *out)
{
  int *upwind = fc_malloc(sizeof(*upwind) * w->n);
  float *wind_x = fc_malloc(sizeof(*wind_x) * w->n);
  float *wind_y = fc_malloc(sizeof(*wind_y) * w->n);
  bool ok = make_field(w, &wind_shape, wind_x)
            && make_field(w, &wind_shape, wind_y);

  if (ok) {
    int i;

    whole_map_iterate(&(wld.map), ptile) {
      i = tile_index(ptile);
      wind_x[i] = prevailing_wind(map_colatitude(ptile))
                  + FIELDS_WIND_TURN * wind_x[i];
      wind_y[i] *= FIELDS_WIND_TURN;
    } whole_map_iterate_end;
    fields_wind_limit(wind_x, wind_y, w->n, FIELDS_WIND_LIMIT);

    /* 'out' holds the dither until the rain is written over it. */
    for (i = 0; i < w->n; i++) {
      out[i] = (float) fc_rand(FIELDS_WHITE_STEPS) / FIELDS_WHITE_STEPS;
    }
    fields_upwind(&w->plane, w->adj, wind_x, wind_y, out, upwind);
  }

  ok = ok && fields_rain_shadow(w->height, w->water, upwind, w->n,
                                &w->weather, out)
       && fields_smooth(&w->grid, FIELDS_SHADOW_BLEND, out)
       && fields_rank(out, land, w->n, out);
  free(upwind);
  free(wind_x);
  free(wind_y);

  return ok;
}

/**********************************************************************//**
  Make rainfall, drainage and wildness, each ranked over the land so
  their thresholds mean shares of the land. Rainfall mixes the wind's
  rain shadows with its own noise; 'wetness' then shifts the rainfall
  of every tile alike.
**************************************************************************/
static bool make_moisture(struct fields_world *w)
{
  bool *land = fc_malloc(sizeof(*land) * w->n);
  float shift = wetness_shift();
  bool ok;
  int i;

  for (i = 0; i < w->n; i++) {
    land[i] = !w->water[i];
  }
  ok = make_field(w, &rainfall_shape, w->rain)
       && fields_rank(w->rain, land, w->n, w->rain)
       && make_rain_shadow(w, land, w->work);
  for (i = 0; ok && i < w->n; i++) {
    w->rain[i] = FIELDS_SHADOW_WEIGHT * w->work[i]
                 + (1.0 - FIELDS_SHADOW_WEIGHT) * w->rain[i];
  }
  ok = ok && fields_rank(w->rain, land, w->n, w->rain)
       && make_field(w, &drainage_shape, w->drain)
       && fields_rank(w->drain, land, w->n, w->drain)
       && make_field(w, &wildness_shape, w->wild)
       && fields_rank(w->wild, land, w->n, w->wild);
  free(land);

  for (i = 0; ok && i < w->n; i++) {
    w->rain[i] += shift;
  }

  return ok;
}

/**********************************************************************//**
  Where the ruleset has no frozen ocean, frozen sea becomes polar land.
  'separatepoles' asks that the poles be separate continents, so then
  the ice keeps a strait of open sea from all land, frozen or not, one
  to FIELDS_POLE_STRAIT tiles wide as a smooth field varies it along
  the coast: a continent reaching into the cold keeps its own glacier,
  that glacier does not join it to the polar ice, and the sea between
  follows the continent's coast. Without it, the ice may reach any
  coast. It is decided before the rivers, so that a river running to
  the pole crosses the ice to open water. Returns FALSE only if memory
  runs out.
**************************************************************************/
static bool make_polar_ice(struct fields_world *w)
{
  bool sep = wld.map.server.separatepoles;
  int *dist = nullptr;
  int i;

  if (!HAS_POLES || pick_ocean(0, TRUE) != nullptr) {
    return TRUE;
  }

  if (sep) {
    bool *land = fc_malloc(sizeof(*land) * w->n);
    bool ok;

    dist = fc_malloc(sizeof(*dist) * w->n);
    for (i = 0; i < w->n; i++) {
      land[i] = !w->water[i];
    }
    ok = fields_distance(&w->grid, land, FIELDS_POLE_STRAIT, dist)
         && make_field(w, &strait_shape, w->work)
         && fields_rank(w->work, nullptr, w->n, w->work);
    free(land);
    if (!ok) {
      free(dist);
      return FALSE;
    }
  }

  for (i = 0; i < w->n; i++) {
    w->ice[i] = w->water[i] && !w->lake[i] && w->temp[i] == TT_FROZEN;
    if (w->ice[i] && sep) {
      int strait = 1 + MIN(FIELDS_POLE_STRAIT - 1,
                           (int) (w->work[i] * FIELDS_POLE_STRAIT));

      w->ice[i] = dist[i] > strait;
    }
  }
  free(dist);

  for (i = 0; i < w->n; i++) {
    if (w->ice[i]) {
      w->water[i] = FALSE;
      w->height[i] = 0.0;
      w->raw[i] = 0.0;
    }
  }

  return TRUE;
}

/**********************************************************************//**
  Route the rain over the land (fields_flow(), fields_accumulate()) from
  the sea: lakes are passed through at their surface, except that a
  closed lake keeps the water that reaches it.
**************************************************************************/
static bool route_water(struct fields_world *w, const float *height,
                        const bool *sea, const float *dither,
                        const float *rain)
{
  int i;

  if (!fields_flow(height, sea, w->card, w->n, w->filled,
                   w->down, w->order, &w->reached)
      || !fields_wander(w->filled, w->card, w->order, w->reached, w->n,
                        dither, w->down)) {
    return FALSE;
  }
  for (i = 0; i < w->n; i++) {
    if (w->lake[i] == FIELDS_LAKE_CLOSED) {
      w->down[i] = -1;
    }
  }
  fields_accumulate(w->down, w->order, w->reached, rain, w->n, w->flow);

  return TRUE;
}

/**********************************************************************//**
  Water and the shape it gives the land, on land height before it is
  ranked (w->raw), where the plains are low and the ranges high, so
  cutting a range does not lift the plains above it:

  - fine relief, as high as the plains fall in a tile, turns water this
    way and that where the land is nearly flat;
  - water is routed downhill (route_water()), each tile taking one of
    its downhill ways, the steeper the likelier (fields_wander());
  - streams cut their valleys for a few passes (fields_erode()), then
    each valley is cut down to its stream's graded profile along the
    course the water takes (fields_grade()), by the land that drains
    through it, so ranges get gaps where rivers cross them and spurs
    between their valleys;
  - rivers are laid where today's rain gathered along those courses
    passes a river's worth (FIELDS_RIVER_SOURCE). The lakes were decided
    with the sea (make_elevation()) and are not cut.

  'wetness' moves every tile's rain, so a wetter world gathers enough
  water for a river sooner and has more and longer rivers. Flow only
  grows downstream, so a tile with enough flow for a river drains into
  a river, a lake or the sea: every river reaches water. Finally the
  land is ranked by the relief the ranges have left, so that
  'steepness' still means a share of the land, and the ranges keep
  their crests where the water did not cut them.
**************************************************************************/
static bool make_water(struct fields_world *w)
{
  float *rain = w->work;
  float valley = FIELDS_RIVER_SOURCE * w->scale;
  float threshold = valley * FIELDS_MEAN_RAIN
                    * (FIELDS_RUNOFF + 1.0) / 2.0;
  float *area = fc_malloc(sizeof(*area) * w->n);
  float *dither = fc_malloc(sizeof(*dither) * w->n);
  bool *sea = fc_malloc(sizeof(*sea) * w->n);
  float *fine = fc_calloc(w->n, sizeof(*fine));
  float *unworn = fc_malloc(sizeof(*unworn) * w->n);
  bool *dry_land;
  bool ok = TRUE;
  int pass, i, k;

  w->river_flow = threshold;
  for (i = 0; i < w->n; i++) {
    sea[i] = w->water[i] && !w->lake[i];
    area[i] = w->water[i] ? 0.0 : 1.0;
    dither[i] = (float) fc_rand(FIELDS_WHITE_STEPS) / FIELDS_WHITE_STEPS;
    rain[i] = (w->water[i] || w->temp[i] == TT_FROZEN)
      ? 0.0 : MAX(0.0, w->rain[i]);
  }

  /* The land has fine relief, rises and hollows a tile or two across,
   * as high as the plains fall in a tile (the median fall along the
   * water's way over land below FIELDS_LOWLAND): where the land is
   * nearly flat they turn the water this way and that, where it is
   * steep they hardly do. They steer the water only: the land's height
   * gives them back before it is ranked into hills and mountains, so
   * that where erosion has cut the ranges low, rises a tile across on
   * the plains do not become lone hills. fine[] keeps what each tile
   * was raised. */
  {
    float *falls = fc_malloc(sizeof(*falls) * w->n);
    int m = 0;

    ok = route_water(w, w->raw, sea, dither, area)
         && make_field(w, &fine_shape, fine);
    for (i = 0; ok && i < w->n; i++) {
      if (!w->water[i] && !w->ice[i] && w->down[i] >= 0
          && w->height[i] < FIELDS_LOWLAND) {
        falls[m++] = w->raw[i] - w->raw[w->down[i]];
      }
    }
    if (ok && m > 0) {
      float fall = fields_median(falls, m);

      for (i = 0; i < w->n; i++) {
        float before = w->raw[i];

        if (!w->water[i] && !w->ice[i]) {
          w->raw[i] = MAX(FIELDS_LAND_FLOOR, w->raw[i] + fall * fine[i]);
        }
        fine[i] = w->raw[i] - before;
      }
    } else {
      memset(fine, 0, sizeof(*fine) * w->n);
    }
    free(falls);
  }

  /* Valleys are carved by the land that drains through them, over
   * climates that came and went; today's rain only decides where rivers
   * run now. */
  for (pass = 0; ok && pass <= FIELDS_EROSION_PASSES; pass++) {
    ok = route_water(w, w->raw, sea, dither, area);
    if (ok && pass == 0) {
      /* A lake's surface is its level, from which the land draining
       * into it is graded. */
      ok = fields_lake_levels(w->card, w->n, w->lake, w->raw, w->filled,
                              w->raw);
      /* The land as the water found it. */
      memcpy(unworn, w->raw, sizeof(*unworn) * w->n);
    }
    ok = ok && (pass == FIELDS_EROSION_PASSES
                || fields_erode(w->raw, w->flow, w->down, w->order,
                                w->reached, w->n, FIELDS_EROSION, valley,
                                FIELDS_LAND_FLOOR, w->lake));
  }
  if (ok) {
    /* The last routing gathered land, not rain: the valleys' catchments. */
    memcpy(w->valley, w->flow, sizeof(*w->valley) * w->n);
    fields_grade(w->raw, w->flow, w->down, w->order, w->reached,
                 FIELDS_GRADE_SLOPE, FIELDS_CONCAVITY, valley,
                 FIELDS_LAND_FLOOR, w->lake);

    /* Hills and mountains are rugged land: what counts is how far land
     * stands above the water it drains to, not above the sea. A basin
     * that drains to a lake high among ranges is level country around
     * it, though high. The same holds of the land before the water. */
    fields_base_levels(w->down, w->order, w->reached, w->n, w->lake,
                       w->raw, w->filled);
    dry_land = fc_malloc(sizeof(*dry_land) * w->n);
    for (i = 0; i < w->n; i++) {
      float drop = w->filled[i];

      dry_land[i] = !w->water[i] && !w->ice[i];
      drop += dry_land[i] ? fine[i] : 0.0;
      w->raw[i] -= drop;
      unworn[i] -= drop;
    }

    /* Rugged land is what the ranges' relief still makes of it once the
     * water has cut it (fields_relief_left()): along a crest the water
     * did not reach, the crest stands; where a valley crossed it, there
     * is a gap; between valleys cut down from a broad range, the spurs
     * keep only what is left of their height. Ranked by height above
     * its water instead, a range cut low would be outranked by broad
     * country between ranges, and its high ground would scatter into
     * patches. Land the ranges never raised keeps no relief of theirs;
     * among itself it ranks by height above its water, below all land
     * they did.
     *
     * Whether country is rugged is a matter of its neighbourhood, so
     * the high ground ('steepness' of the land) is chosen over a tile
     * and its neighbours: rises a tile across in cut-down country do
     * not become lone hills. Which of its tiles are peaks is a matter
     * of the tile: the mountains are the top FIELDS_PEAK_SHARE of the
     * high ground by its own relief left, so they follow the crest
     * where it stands, with hills on its flanks and in its gaps. */
    fields_relief_left(w->relief, unworn, w->raw, w->n, w->peak);
    memcpy(unworn, w->peak, sizeof(*unworn) * w->n);
    ok = fields_smooth(&w->grid, 1, unworn)
         && fields_smooth(&w->grid, 1, w->raw)
         && fields_rank_by(unworn, w->raw, dry_land, w->n, w->height);
    for (i = 0; ok && i < w->n; i++) {
      dry_land[i] = dry_land[i]
                    && (w->height[i]
                        > 1.0 - wld.map.server.steepness / 100.0);
    }
    ok = ok && fields_rank_by(w->peak, w->raw, dry_land, w->n, w->peak);
    free(dry_land);
  }
  if (ok) {
    fields_runoff(w->height, w->order, w->reached, FIELDS_RUNOFF, rain);
    fields_accumulate(w->down, w->order, w->reached, rain, w->n, w->flow);
  }
  free(area);
  free(dither);
  free(sea);
  free(fine);
  free(unworn);
  if (!ok) {
    return FALSE;
  }

  {
    struct extra_type *types[MAX_EXTRA_TYPES];
    bool *is_river;
    int ntypes = 0;

    /* The ruleset's generated river types, as in river_types_init(). */
    extra_type_by_cause_iterate(EC_ROAD, priver) {
      if (road_has_flag(extra_road_get(priver), RF_RIVER)
          && priver->generated) {
        types[ntypes++] = priver;
      }
    } extra_type_by_cause_iterate_end;

    /* Where enough water flows, but two rivers do not run side by side
     * (fields_space_rivers()). */
    is_river = fc_calloc(w->n, sizeof(*is_river));
    for (k = 0; k < w->reached; k++) {
      i = w->order[k];
      is_river[i] = !w->lake[i] && w->flow[i] >= threshold;
    }
    ok = fields_space_rivers(w->card, w->n, w->down, w->flow,
                             is_river) >= 0;

    /* Sea-most first, so a tile's downstream tile is decided before it:
     * a river keeps one type from its source to its mouth. */
    for (k = 0; ok && ntypes > 0 && k < w->reached; k++) {
      int down;

      i = w->order[k];
      down = w->down[i];
      if (!is_river[i]) {
        continue;
      }
      w->river[i] = (down >= 0 && w->river[down] != nullptr)
        ? w->river[down] : types[fc_rand(ntypes)];
    }
    free(is_river);
    if (!ok) {
      return FALSE;
    }
  }

  return TRUE;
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
  ok = make_elevation(&w) && make_temperature(&w);
  ok = ok && make_polar_ice(&w) && make_moisture(&w) && make_water(&w);
  if (!ok) {
    log_error("FIELDS generator ran out of memory.");
  }
  world_free(&w);

  return ok;
}
