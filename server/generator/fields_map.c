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
#include "fcintl.h"
#include "log.h"
#include "mem.h"
#include "rand.h"

/* common */
#include "city.h"
#include "extras.h"
#include "game.h"
#include "map.h"
#include "player.h"
#include "road.h"
#include "terrain.h"
#include "unittype.h"

/* server */
#include "gamehand.h"

/* server/generator */
#include "fields_math.h"
#include "mapgen_topology.h"
#include "mapgen_utils.h"
#include "startpos.h"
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

/* Of the high ground (the top 'steepness' percent of the land), the
 * share at the top that is mountains rather than hills. At a little
 * over a quarter a range is a crest mostly one or two mountains wide
 * with hills on its flanks and in its passes, which reads as a range,
 * and the solid mountain where ranges meet is a fifth less than at a
 * third; at a half the crests are six to ten mountains wide. The share
 * is the same at every steepness, so steepness 100 is high ground
 * throughout but still has hills. */
#define FIELDS_PEAK_SHARE 0.27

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

/* Land whose mean of rainfall and wildness is above this is overgrown
 * (forest, or jungle in the tropics); tamer or drier land is open. */
#define FIELDS_FOLIAGE 0.6

/* Open land is grassland on its wetter side and plains on its drier
 * (choose_terrain()). Soils vary within a tile's country, so the two
 * meet not along a line but in a band where they mix: each tile's rank
 * by wetness is moved at random by up to half this either way. */
#define FIELDS_ECOTONE 0.5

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

/* Rock: hard and soft stretches a few tiles long, so that where waves
 * strike a coast they cut bays into the soft rock and leave the hard
 * standing as headlands between them (make_coasts()). The softest
 * FIELDS_SOFT_ROCK of the land (clay, sand, chalk) gives way to the
 * waves; the rest stands. */
static const struct field_shape rock_shape = { 3, 0.6, 0.5 };
#define FIELDS_SOFT_ROCK 0.5

/* Passes of spreading the waves' energy (fields_waves()): waves bend a
 * tile or two round a headland and into a bay. */
#define FIELDS_WAVE_SPREAD 2

/* The share of what the water cut from the valleys that is still on its
 * way down: the valleys were cut over millions of years of climates that
 * came and went, while the coasts are as young as the sea level, which
 * has stood where it is for some thousands; and much of what does come
 * down is mud carried out to deep water. So the share is of the order of
 * a thousandth to a hundredth. Where a stream is flatter than its graded
 * slope, some of it settles as a floodplain; the rest reaches the sea or
 * a lake. It is a volume: filling a sea tile takes its depth below the
 * shore, so a delta reaches far over a shallow shelf and stops where the
 * floor drops away, and a river from the ranges, which cut deeper, builds
 * more than one from the plains. Within that range the share is chosen so
 * that the largest deltas cover about what they do on Earth: those of the
 * Nile and the Mississippi about 1% of their basins, that of the Ganges
 * and Brahmaputra, fed by the Himalayas, about 6%. */
#define FIELDS_SEDIMENT_SHARE 0.005

/* A mouth whose sediment fills fewer tiles than this builds nothing, and
 * its sediment goes out to deep water: one or two tiles only fill the
 * mouth beside its banks, a nick in the shore line that reads as a dash,
 * not a delta. Three is the least that reaches out past both banks. A
 * chosen number, for the look of a coarse map: the volume alone gives
 * many such dashes. */
#define FIELDS_DELTA_MIN 3

/* How sediment spreads from a mouth (fields_deposit()): a tile's cost is
 * its distance from the mouth, so a delta grows out from it, and filling
 * it takes its depth of the load. Water as rough as the open sea makes it
 * three times dearer, so sediment settles near the shore and in the lee.
 * Where the waves are rough, a tile down the current from the mouth costs
 * half one across it, and one up it half as much again, so the drift draws
 * the delta along the shore. A tile out along the way the river's flow
 * leaves its mouth (its last step, turned seaward by the shore) costs, in
 * still water, 0.4 of one across it: the flow carries its sediment out as
 * far as the waves let it, so a calm sea gets a long lobe (the
 * Mississippi's), a rougher one a broad fan (the Nile's), a rough one a
 * point drawn along the shore. */
static const struct fields_settling settling = {
  .surf = 2.0, .drift = 0.5, .jet = 0.6, .least = FIELDS_DELTA_MIN
};

/* The sea takes its share of the coast in this many passes, finding the
 * waves again after each, so that a cut into soft rock deepens into a
 * bay until the bay is sheltered. */
#define FIELDS_WEAR_PASSES 4

/* The sea wears only coasts whose surf is at least this share of the
 * open sea's, so the calm water of a sheltered bay or strait cuts
 * nothing. On the coasts it wears, the rock, not the waves, decides
 * where the coast gives way (bays where it is soft, headlands where it
 * is hard); ordered by the waves, the cuts would go to the tip of every
 * point the waves strike from three sides, and leave the coast combed
 * straight. */
#define FIELDS_ROUGH_SURF 0.1

/* The sea cuts no further than this many tiles behind the coast that the
 * sea level drew: cliffs retreat only so far in the time the sea has
 * stood where it is. Deeper, the rock must be softer, so a cut is
 * deepest where the rock is softest. */
#define FIELDS_WEAR_DEPTH 2

/* A bay once begun shelters its own shore and turns the waves onto the
 * headlands either side, which waves a tile across cannot see: so the
 * sea takes no more than FIELDS_BAY_TILES within FIELDS_BAY_REACH steps
 * of each other, and a long soft shore becomes bays between headlands,
 * not a coast cut back in a row. */
#define FIELDS_BAY_TILES 4
#define FIELDS_BAY_REACH 3

/* Nor does it take more than this share of any landmass: a small island
 * stands in the open sea where the waves are strongest, and would
 * otherwise be the first land lost, though it is a city's only land. */
#define FIELDS_WEAR_SHARE 0.1

/* Worlds tried before keeping the best one seen. Each try draws new
 * fields from the same random stream, so the map stays the same for a
 * given seed. */
#define FIELDS_TRIES 5

/* A world is rejected if less than this share of its land (polar ice
 * aside) is terrain a player may start on. */
#define FIELDS_MIN_STARTER_SHARE 0.3

/* A world is also rejected if a start the common code would place on
 * it, in the 'startpos' mode asked for, has room on its continent for
 * fewer cities than this, or than the city founders each player
 * starts with ('startunits'), whichever is more: room for one city is
 * no room to grow. See start_fit(). */
#define FIELDS_START_CITIES 2

/* When the mode asked for does not fit, a later mode whose least start
 * has room for this many times the cities needed is preferred to one
 * that fits with less, whatever their order in the fallback. The starts
 * that end up short (the common code's own placing comes after
 * resources and lakes) are those forecast with less: 36 of 106 such
 * forecasts for SINGLE and 2or3 ended short, against none of 21 at
 * twice the need or more, at 160x100, landmass 15 to 30. */
#define FIELDS_START_SPARE 2.0

/* The tiles' biome hints (tile->biome), for a tileset to draw a region
 * alike: the climate (cold or frozen, temperate, tropical) and, within
 * it, FIELDS_BIOME_REGIONS bands of a broad field of the hints' own,
 * with features as large as the temperature's, so that two deserts or
 * two forests of one climate may differ. Each region is many tiles
 * across. hint = 1 + FIELDS_BIOME_REGIONS * climate + band, so 1 to 15:
 * a tileset may read the climate and the band apart. */
static const struct field_shape biome_shape = { 32, 0.5, 0.5 };
#define FIELDS_BIOME_REGIONS 5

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
  float *cut;            /* How deep the water cut the tile's valley */
  float *load;           /* Sediment passing on from the tile, or reaching
                          * the sea or a lake there */
  float *laid;           /* Sediment settled on the tile's floodplain */
  float river_flow;      /* Flow at which a river begins */
  int *down;             /* Where the tile's water goes, or -1 */
  int *order;            /* Land reached by the flood, sea-most first */
  int reached;           /* Length of order[] */
  float *wind_x, *wind_y; /* The way the wind blows, on the plane */
  int *upwind;           /* Tile the wind comes from, or -1 */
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
  w->cut = fc_calloc(w->n, sizeof(*w->cut));
  w->load = fc_calloc(w->n, sizeof(*w->load));
  w->laid = fc_calloc(w->n, sizeof(*w->laid));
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
  w->wind_x = fc_malloc(sizeof(*w->wind_x) * w->n);
  w->wind_y = fc_malloc(sizeof(*w->wind_y) * w->n);
  w->upwind = fc_malloc(sizeof(*w->upwind) * w->n);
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
  Clear what a try at the world sets only in places, before the next.
**************************************************************************/
static void world_clear(struct fields_world *w)
{
  memset(w->ice, 0, sizeof(*w->ice) * w->n);
  memset(w->lake, 0, sizeof(*w->lake) * w->n);
  memset(w->river, 0, sizeof(*w->river) * w->n);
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
  free(w->cut);
  free(w->load);
  free(w->laid);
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
  free(w->wind_x);
  free(w->wind_y);
  free(w->upwind);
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
  The wind is kept in the world, for the waves at the coasts.
**************************************************************************/
static bool make_rain_shadow(struct fields_world *w, const bool *land,
                             float *out)
{
  int *upwind = w->upwind;
  float *wind_x = w->wind_x;
  float *wind_y = w->wind_y;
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
  - a share of what was cut is carried down again, and where a stream
    is flatter than its graded slope some settles on it and its low
    banks (fields_floodplain()): level ground beside the river, with no
    relief of the ranges left, watered by it; the rest reaches the sea
    or a lake, for the coasts (make_coasts());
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
  float *sediment;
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

    /* What the water carried away, and the share of it still on its way
     * (FIELDS_SEDIMENT_SHARE): where a stream is flatter
     * than its graded slope, some settles as its floodplain
     * (fields_floodplain()), and the rest reaches the sea or a lake
     * (w->load), to build deltas (make_coasts()). */
    dry_land = fc_malloc(sizeof(*dry_land) * w->n);
    sediment = fc_malloc(sizeof(*sediment) * w->n);
    for (i = 0; i < w->n; i++) {
      dry_land[i] = !w->water[i] && !w->ice[i];
      w->cut[i] = dry_land[i] ? MAX(0.0, unworn[i] - w->raw[i]) : 0.0;
      sediment[i] = FIELDS_SEDIMENT_SHARE * w->cut[i];
    }
    fields_floodplain(w->adj, w->raw, dry_land, sediment, w->valley,
                      w->down, w->order, w->reached, w->n,
                      FIELDS_GRADE_SLOPE, FIELDS_CONCAVITY, valley, w->lake,
                      w->load, w->laid);
    {
      double carried = 0.0, laid = 0.0;
      int plain = 0;

      for (i = 0; i < w->n; i++) {
        carried += sediment[i];
        laid += w->laid[i];
        plain += w->laid[i] > 0.0;
      }
      log_verbose("FIELDS: floodplains: %d tiles, %.1f%% of the sediment",
                  plain, carried > 0.0 ? 100.0 * laid / carried : 0.0);
    }
    free(sediment);

    /* Hills and mountains are rugged land: what counts is how far land
     * stands above the water it drains to, not above the sea. A basin
     * that drains to a lake high among ranges is level country around
     * it, though high. The same holds of the land before the water. */
    fields_base_levels(w->down, w->order, w->reached, w->n, w->lake,
                       w->raw, w->filled);
    for (i = 0; i < w->n; i++) {
      float drop = w->filled[i];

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
    for (i = 0; i < w->n; i++) {
      /* A floodplain is what its river laid over the rock: none of the
       * ranges' relief is left there, and the country beside it does
       * not lift it into high ground. */
      w->peak[i] = w->laid[i] > 0.0 ? 0.0 : w->peak[i];
    }
    memcpy(unworn, w->peak, sizeof(*unworn) * w->n);
    ok = fields_smooth(&w->grid, 1, unworn)
         && fields_smooth(&w->grid, 1, w->raw);
    for (i = 0; ok && i < w->n; i++) {
      unworn[i] = w->laid[i] > 0.0 ? 0.0 : unworn[i];
    }
    ok = ok && fields_rank_by(unworn, w->raw, dry_land, w->n, w->height);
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

/* A tile and a score, for ordering. */
struct coast_tile {
  float score;
  int index;
};

/**********************************************************************//**
  Order by score, highest first, then by index.
**************************************************************************/
static int coast_tile_cmp(const void *a, const void *b)
{
  const struct coast_tile *ca = a, *cb = b;

  if (ca->score != cb->score) {
    return ca->score > cb->score ? -1 : 1;
  }

  return ca->index - cb->index;
}

/**********************************************************************//**
  The bodies of water that are not lakes, joined by any step: body[i] is
  the first tile of i's body, or -1 for land and lakes, and size[] of
  that first tile is its number of tiles.
**************************************************************************/
static void water_bodies(const struct fields_world *w, int *body, int *size)
{
  int *queue = fc_malloc(sizeof(*queue) * w->n);
  int i;

  for (i = 0; i < w->n; i++) {
    body[i] = -1;
  }
  for (i = 0; i < w->n; i++) {
    int head = 0, tail = 0;

    if (body[i] >= 0 || !w->water[i] || w->lake[i]) {
      continue;
    }
    body[i] = i;
    queue[tail++] = i;
    while (head < tail) {
      int t = queue[head++], d;

      for (d = 0; d < FIELDS_DIRS; d++) {
        int j = w->adj[t * FIELDS_DIRS + d];

        if (j >= 0 && body[j] < 0 && w->water[j] && !w->lake[j]) {
          body[j] = i;
          queue[tail++] = j;
        }
      }
    }
    size[i] = tail;
  }
  free(queue);
}

/**********************************************************************//**
  The sea that waves cross: water that is not a lake (lake shores stay as
  the lakes made them) and not frozen (sea ice damps the waves). A body
  of water no larger than the ruleset's lake_max_size is a lake too,
  though it lies below the shore: regenerate_lakes() will make it one.
  Such bodies are marked in small[], if given.
**************************************************************************/
static void wave_sea(const struct fields_world *w, bool *sea, bool *small)
{
  int *body = fc_malloc(sizeof(*body) * w->n);
  int *size = fc_malloc(sizeof(*size) * w->n);
  int i;

  water_bodies(w, body, size);
  for (i = 0; i < w->n; i++) {
    bool lake = body[i] >= 0
                && size[body[i]] <= terrain_control.lake_max_size;

    sea[i] = body[i] >= 0 && !lake && w->temp[i] != TT_FROZEN;
    if (small != nullptr) {
      small[i] = lake;
    }
  }
  free(body);
  free(size);
}

/**********************************************************************//**
  Whether the sea may take land tile i: lowland (high ground is hard rock
  and stands as cliffs), not frozen, not ice, not land just built, with no
  river (a river's mouth is fed by its own sediment) and no lake beside
  it, nor a body of water small enough to be one (small[]); and taking it
  leaves no land beside it alone, which would be drowned as a tiny island.
**************************************************************************/
static bool may_wear(const struct fields_world *w, int i, const bool *built,
                     const bool *small)
{
  int d, e;

  if (w->water[i] || w->ice[i] || built[i] || w->river[i] != nullptr
      || w->temp[i] == TT_FROZEN
      || w->height[i] > 1.0 - wld.map.server.steepness / 100.0) {
    return FALSE;
  }
  for (d = 0; d < FIELDS_DIRS; d++) {
    int j = w->adj[i * FIELDS_DIRS + d];
    bool other = FALSE;

    if (j >= 0 && (w->lake[j] || small[j])) {
      return FALSE;
    }
    if (j < 0 || w->water[j]) {
      continue;
    }
    for (e = 0; e < FIELDS_DIRS && !other; e++) {
      int k = w->adj[j * FIELDS_DIRS + e];

      other = k >= 0 && k != i && !w->water[k];
    }
    if (!other) {
      return FALSE;
    }
  }

  return TRUE;
}

/**********************************************************************//**
  The sea takes up to 'target' tiles of land where its waves are rough
  (FIELDS_ROUGH_SURF), the softest rock first: rock[] is ranked over the
  land, and a tile is worn if it is below FIELDS_SOFT_ROCK, and softer
  the further it lies behind the first coast (inland[] steps, up to
  FIELDS_WEAR_DEPTH). No more than FIELDS_WEAR_SHARE of any landmass is
  taken, nor more than FIELDS_BAY_TILES within FIELDS_BAY_REACH steps of
  any tile. It works in FIELDS_WEAR_PASSES passes, finding the waves
  again after each: a cut into soft rock opens the coast behind it, and
  deepens into a bay until the bay, ringed by land, is too calm to cut.
  Hard rock between stands as headlands. Returns FALSE only if memory
  runs out; *worn is the number taken.
**************************************************************************/
static bool wear_coasts(struct fields_world *w, const float *rock,
                        const int *inland, const bool *built, int target,
                        int *worn)
{
  bool *sea = fc_malloc(sizeof(*sea) * w->n);
  bool *small = fc_malloc(sizeof(*small) * w->n);
  float *energy = fc_malloc(sizeof(*energy) * w->n);
  float *surf = fc_malloc(sizeof(*surf) * w->n);
  struct coast_tile *cand = fc_malloc(sizeof(*cand) * w->n);
  int *label = fc_malloc(sizeof(*label) * w->n);
  int *spare = fc_calloc(w->n, sizeof(*spare));
  int *queue = fc_malloc(sizeof(*queue) * w->n);
  int *near = fc_calloc(w->n, sizeof(*near));
  int *seen = fc_malloc(sizeof(*seen) * w->n);
  int *step = fc_malloc(sizeof(*step) * w->n);
  bool ok = TRUE;
  int walks = 0, pass, i, k;

  /* Each landmass, and how many of its tiles the sea may take. */
  for (i = 0; i < w->n; i++) {
    label[i] = -1;
    seen[i] = -1;
  }
  for (i = 0; i < w->n; i++) {
    int head = 0, tail = 0;

    if (w->water[i] || label[i] >= 0) {
      continue;
    }
    label[i] = i;
    queue[tail++] = i;
    while (head < tail) {
      int t = queue[head++], d;

      for (d = 0; d < FIELDS_DIRS; d++) {
        int j = w->adj[t * FIELDS_DIRS + d];

        if (j >= 0 && !w->water[j] && label[j] < 0) {
          label[j] = i;
          queue[tail++] = j;
        }
      }
    }
    spare[i] = tail * FIELDS_WEAR_SHARE;
  }

  *worn = 0;
  for (pass = 0; ok && pass < FIELDS_WEAR_PASSES && *worn < target;
       pass++) {
    int left = FIELDS_WEAR_PASSES - pass;
    int want = (target - *worn + left - 1) / left, m = 0;

    wave_sea(w, sea, small);
    ok = fields_waves(&w->grid, w->upwind, sea, w->weather.reach,
                      FIELDS_WAVE_SPREAD, energy);
    if (!ok) {
      break;
    }
    fields_surf(&w->plane, w->adj, sea, energy, w->wind_x, w->wind_y,
                surf);
    for (i = 0; i < w->n; i++) {
      /* Deeper behind the first coast, the rock must be softer. */
      float soft = FIELDS_SOFT_ROCK * (FIELDS_WEAR_DEPTH + 1 - inland[i])
                   / FIELDS_WEAR_DEPTH;

      if (surf[i] >= FIELDS_ROUGH_SURF && rock[i] < soft
          && spare[label[i]] > 0
          && near[i] < FIELDS_BAY_TILES && may_wear(w, i, built, small)) {
        /* On a rough coast the rock decides: cuts centre on the
         * softest and leave the edges of a soft stretch standing. */
        cand[m].score = FIELDS_SOFT_ROCK - rock[i];
        cand[m].index = i;
        m++;
      }
    }
    qsort(cand, m, sizeof(*cand), coast_tile_cmp);

    /* One taken can leave a neighbour alone: ask again for each. */
    for (k = 0; k < m && want > 0; k++) {
      i = cand[k].index;
      if (spare[label[i]] > 0 && may_wear(w, i, built, small)) {
        int head = 0, tail = 0, full = 0;

        /* The tiles within the bay's reach, and whether one of them has
         * its bay already. */
        seen[i] = ++walks;
        step[i] = 0;
        queue[tail++] = i;
        while (head < tail) {
          int t = queue[head++], d;

          full += near[t] >= FIELDS_BAY_TILES;
          for (d = 0; step[t] < FIELDS_BAY_REACH && d < FIELDS_DIRS; d++) {
            int j = w->adj[t * FIELDS_DIRS + d];

            if (j >= 0 && seen[j] != walks) {
              seen[j] = walks;
              step[j] = step[t] + 1;
              queue[tail++] = j;
            }
          }
        }
        if (full > 0) {
          continue;
        }
        for (head = 0; head < tail; head++) {
          near[queue[head]]++;
        }
        spare[label[i]]--;
        w->water[i] = TRUE;
        w->elev[i] = w->sea;            /* The shallowest sea */
        (*worn)++;
        want--;
      }
    }
  }
  free(sea);
  free(small);
  free(energy);
  free(surf);
  free(cand);
  free(label);
  free(spare);
  free(queue);
  free(near);
  free(seen);
  free(step);

  return ok;
}

/**********************************************************************//**
  The coasts: what the water cut from the valleys is put down where the
  rivers meet the sea, and the sea takes as much where its waves strike
  soft rock.

  The waves are the wind's (fields_waves(), fields_surf()): they grow over
  open water and strike the coasts the wind blows onto. The surface
  current is the wind's too, turned along the shore beside the land
  (fields_current()). The sediment of each tile's valley (w->cut) is
  carried down the water's way to the sea (a lake keeps what reaches it,
  as does a body of water too small to be anything but a lake, and no
  delta leaves a sea that small), and what of FIELDS_SEDIMENT_SHARE of it
  the floodplains did not keep (make_water()) builds new land at the
  mouth, a tile for its depth below the shore, if that is at least
  FIELDS_DELTA_MIN tiles: out into calm water as a delta, over the
  shallows and no further than the floor drops away, or along the shore
  with the current where the sea is rough (fields_deposit()). New land
  takes the climate of the land it was built from, with the river's water,
  and is lowland. A river runs on across its delta to the sea
  (fields_channels()).

  'landmass' is the land's share of the map, and the shore was set to
  meet it, so the sea takes as many tiles as were built (wear_coasts()),
  and if it finds fewer it may take, the last built go back to the sea:
  the coasts change the land's shape, never its amount. Nothing is built
  within FIELDS_POLE_STRAIT of polar ice, so the strait 'separatepoles'
  keeps is as the ice left it, nor on water a river already flows into,
  nor at a mouth beside a larger river's delta, or where the river
  carried on would close a ring with a river running along the coast
  (fields_square()). Returns FALSE only if memory runs out.
**************************************************************************/
static bool make_coasts(struct fields_world *w)
{
  int n = w->n;
  bool *sea = fc_malloc(sizeof(*sea) * n);
  bool *ground = fc_malloc(sizeof(*ground) * n);
  bool *fed = fc_calloc(n, sizeof(*fed));
  bool *flowing = fc_malloc(sizeof(*flowing) * n);
  bool *mouthed = fc_calloc(n, sizeof(*mouthed));
  bool *open = fc_malloc(sizeof(*open) * n);
  bool *built = fc_calloc(n, sizeof(*built));
  bool *channel = fc_calloc(n, sizeof(*channel));
  float *rock = fc_malloc(sizeof(*rock) * n);
  float *energy = fc_malloc(sizeof(*energy) * n);
  float *cur_x = fc_malloc(sizeof(*cur_x) * n);
  float *cur_y = fc_malloc(sizeof(*cur_y) * n);
  float *depth = fc_malloc(sizeof(*depth) * n);
  int *feeder = fc_malloc(sizeof(*feeder) * n);
  int *dist = fc_malloc(sizeof(*dist) * n);
  int *inland = fc_malloc(sizeof(*inland) * n);
  int *parent = fc_malloc(sizeof(*parent) * n);
  int *settled = fc_malloc(sizeof(*settled) * n);
  int *root = fc_malloc(sizeof(*root) * n);
  struct fields_mouth *river_mouth = fc_malloc(sizeof(*river_mouth) * n);
  struct coast_tile *mouths = fc_malloc(sizeof(*mouths) * n);
  bool any_ice = FALSE, ok;
  int sources = 0, count = 0, worn = 0, deltas = 0, i, k;

  for (i = 0; i < n; i++) {
    ground[i] = !w->water[i] && !w->ice[i];
    /* The sea floor is the land's height carried on below the shore: its
     * height above the shore, as set_shore() takes it, falls below 0.
     * New land is filled to the least height land has. */
    depth[i] = (1.0 - FIELDS_RELIEF_WEIGHT)
               * MAX(0.0, w->sea - w->elev[i]) / MAX(1.0 - w->sea, 1e-6)
               + FIELDS_LAND_FLOOR;
    any_ice = any_ice || w->ice[i];
    feeder[i] = -1;
    flowing[i] = w->river[i] != nullptr;
  }
  wave_sea(w, sea, nullptr);
  ok = make_field(w, &rock_shape, rock)
       && fields_rank(rock, ground, n, rock)
       && fields_waves(&w->grid, w->upwind, sea, w->weather.reach,
                       FIELDS_WAVE_SPREAD, energy)
       && fields_distance(&w->grid, sea, FIELDS_WEAR_DEPTH, inland)
       && (!any_ice
           || fields_distance(&w->grid, w->ice, FIELDS_POLE_STRAIT, dist));
  if (ok) {
    fields_current(&w->plane, w->adj, sea, w->wind_x, w->wind_y, cur_x,
                   cur_y);

    /* Each mouth's river, the one carrying most water into it. Water a
     * river flows into is not built on, but by that river's own delta. */
    for (k = 0; k < w->reached; k++) {
      int m;

      i = w->order[k];
      m = w->down[i];
      if (m < 0 || !w->water[m] || w->river[i] == nullptr) {
        continue;
      }
      fed[m] = TRUE;
      if (sea[m] && !w->lake[i]
          && (feeder[m] < 0 || w->flow[i] > w->flow[feeder[m]])) {
        feeder[m] = i;
      }
    }
    for (i = 0; i < n; i++) {
      open[i] = sea[i] && !fed[i]
                && (!any_ice || dist[i] > FIELDS_POLE_STRAIT);
      if (feeder[i] >= 0 && w->load[i] > 0.0) {
        mouths[sources].score = w->load[i];
        mouths[sources].index = i;
        sources++;
      }
    }

    /* The largest first: they claim the calm water near them. No delta
     * beside a larger river's delta, nor where its first tile, with the
     * river on it, would close a ring with a river along the coast. */
    qsort(mouths, sources, sizeof(*mouths), coast_tile_cmp);
    for (k = 0; k < sources; k++) {
      bool beside = FALSE;
      int d;

      i = mouths[k].index;
      for (d = 0; d < FIELDS_DIRS; d++) {
        int j = w->card[i * FIELDS_DIRS + d];

        beside = beside || (j >= 0 && mouthed[j]);
      }
      river_mouth[k].tile = i;
      river_mouth[k].inlet = feeder[i];
      river_mouth[k].load = 0.0;
      flowing[i] = TRUE;
      if (beside || fields_square(w->card, flowing, i)) {
        flowing[i] = FALSE;
      } else {
        mouthed[i] = TRUE;
        river_mouth[k].load = mouths[k].score;
      }
    }
    count = fields_deposit(&w->plane, w->adj, w->card, w->water, open,
                           energy, depth, cur_x, cur_y, river_mouth,
                           sources, &settling, parent, settled);
    ok = count >= 0;
  }
  if (ok) {
    /* Deltas do not make a sea into a lake: where they would leave a
     * body of water no larger than lake_max_size, the sediment goes to
     * its floor and nothing is built in it. A delta lies all in the body
     * its mouth is in. */
    int *body = fc_malloc(sizeof(*body) * n);
    int *size = fc_malloc(sizeof(*size) * n);
    int *filled = fc_calloc(n, sizeof(*filled));
    int kept = 0;

    water_bodies(w, body, size);
    for (k = 0; k < count; k++) {
      filled[body[settled[k]]]++;
    }
    for (k = 0; k < count; k++) {
      int t = settled[k], b = body[t];

      if (size[b] - filled[b] > terrain_control.lake_max_size) {
        settled[kept++] = t;
      } else {
        parent[t] = -1;
      }
    }
    count = kept;
    free(body);
    free(size);
    free(filled);
  }

  /* New land, lowland, with the climate and the water of the land it was
   * built from: the river's, at its mouth. */
  for (k = 0; ok && k < count; k++) {
    int t = settled[k], from = parent[t] >= 0 ? parent[t] : feeder[t];

    root[t] = parent[t] >= 0 ? root[parent[t]] : t;
    built[t] = TRUE;
    w->water[t] = FALSE;
    w->height[t] = 0.0;
    w->peak[t] = 0.0;
    w->rain[t] = w->rain[from];
    w->drain[t] = w->drain[from];
    w->wild[t] = w->wild[from];
    w->flow[t] = w->flow[from];
    w->valley[t] = w->valley[from];
  }

  ok = ok && wear_coasts(w, rock, inland, built, count, &worn);
  if (ok) {
    /* The last built go back to the sea if it took fewer. */
    for (k = count - 1; k >= worn; k--) {
      w->water[settled[k]] = TRUE;
    }
    count = MIN(count, worn);
    for (i = 0; i < n; i++) {
      flowing[i] = w->river[i] != nullptr;
    }
    ok = fields_channels(w->card, n, w->water, flowing, parent, settled,
                         count, channel);
  }
  for (k = 0; ok && k < count; k++) {
    int t = settled[k];

    deltas += parent[t] < 0;
    if (channel[t]) {
      w->river[t] = w->river[feeder[root[t]]];
    }
  }
  if (ok) {
    log_verbose("FIELDS: coasts: %d tiles built at %d mouths, as many "
                "worn", count, deltas);
  }

  free(sea);
  free(ground);
  free(fed);
  free(flowing);
  free(mouthed);
  free(open);
  free(built);
  free(channel);
  free(rock);
  free(energy);
  free(cur_x);
  free(cur_y);
  free(feeder);
  free(dist);
  free(inland);
  free(parent);
  free(settled);
  free(root);
  free(depth);
  free(river_mouth);
  free(mouths);

  return ok;
}

/**********************************************************************//**
  Choose the terrain of a water tile: deeper ocean further below the
  shore, frozen in the frozen zone if the ruleset has frozen ocean.
  Lakes start as shallow ocean; regenerate_lakes() makes small ones
  lake terrain afterwards.
**************************************************************************/
static struct terrain *water_terrain(const struct fields_world *w, int i)
{
  int depth = w->lake[i] ? 0
    : (w->sea - w->elev[i]) * TERRAIN_OCEAN_DEPTH_MAXIMUM
      / MAX(w->sea, 1e-6);
  struct terrain *ocean = nullptr;

  if (HAS_POLES && w->temp[i] == TT_FROZEN) {
    ocean = pick_ocean(depth, TRUE);
  }

  return ocean != nullptr ? ocean : pick_ocean(depth, FALSE);
}

/**********************************************************************//**
  Choose the terrain of a land tile from all its fields, through the
  ruleset's terrain properties alone:

  - polar ice: the most frozen terrain;
  - the top 'steepness' percent of the land: mountainous terrain, its
    upper part avoiding green (peaks), the rest preferring it (hills);
  - frozen: the most frozen terrain;
  - dry (rainfall under a limit that warmth raises, drainage moves and
    water from upstream or a valley floor lowers): dry terrain, or
    cold open terrain in the cold;
  - wet, badly drained lowland: wet terrain without foliage;
  - wet and wild: foliage, tropical in the tropics;
  - otherwise open land: cold; or temperate and green, for which nullptr
    is returned and choose_terrain() chooses by *wet, the rain beyond
    the dry limit.
**************************************************************************/
static struct terrain *land_terrain(const struct fields_world *w, int i,
                                    float *wet)
{
  float high = wld.map.server.steepness / 100.0;
  float watered = MAX(CLIP(0.0, w->flow[i] / w->river_flow, 1.0),
                      CLIP(0.0, w->valley[i]
                                / (FIELDS_RIVER_SOURCE * w->scale), 1.0));

  if (w->laid[i] > 0.0) {
    watered = 1.0;               /* A floodplain, watered by its river */
  }
  float dry = (FIELDS_DRY * w->warmth[i]
               + FIELDS_DRAINAGE_DRYING * (w->drain[i] - 0.5))
              * (1.0 - watered);
  bool cold = w->temp[i] == TT_COLD;
  bool tropical = w->temp[i] == TT_TROPICAL;

  *wet = w->rain[i] - dry;
  if (w->ice[i]) {
    return pick_terrain(MG_FROZEN, MG_UNUSED, MG_TROPICAL);
  }

  /* Relief before cold: ranges run on into the frozen zone, unless
   * 'flatpoles' has flattened them there. */
  if (w->height[i] > 1.0 - high) {
    return w->peak[i] > 1.0 - FIELDS_PEAK_SHARE
      ? pick_terrain(MG_MOUNTAINOUS, MG_UNUSED, MG_GREEN)
      : pick_terrain(MG_MOUNTAINOUS, MG_GREEN, MG_UNUSED);
  }
  if (w->temp[i] == TT_FROZEN) {
    return pick_terrain(MG_FROZEN, MG_UNUSED, MG_TROPICAL);
  }
  if (w->rain[i] < dry) {
    return cold ? pick_terrain(MG_COLD, MG_UNUSED, MG_WET)
      : pick_terrain(MG_DRY, tropical ? MG_TROPICAL : MG_TEMPERATE,
                     MG_COLD);
  }
  if (w->rain[i] > FIELDS_SWAMP_RAIN
      && w->drain[i] < FIELDS_SWAMP_DRAINAGE
      && w->height[i] < FIELDS_LOWLAND) {
    return pick_terrain(MG_WET, MG_UNUSED, MG_FOLIAGE);
  }
  if ((w->rain[i] + w->wild[i]) / 2.0 > FIELDS_FOLIAGE) {
    return tropical ? pick_terrain(MG_FOLIAGE, MG_TROPICAL, MG_COLD)
      : pick_terrain(MG_FOLIAGE, MG_UNUSED, MG_TROPICAL);
  }

  return cold ? pick_terrain(MG_COLD, MG_UNUSED, MG_WET) : nullptr;
}

/**********************************************************************//**
  Order open terrains driest first: the one that feeds less (plains
  against grassland), then the one that yields more shields, then by
  terrain index.
**************************************************************************/
static int drier_first(const void *a, const void *b)
{
  const struct terrain *ta = *(const struct terrain *const *) a;
  const struct terrain *tb = *(const struct terrain *const *) b;

  if (ta->output[O_FOOD] != tb->output[O_FOOD]) {
    return ta->output[O_FOOD] - tb->output[O_FOOD];
  }
  if (ta->output[O_SHIELD] != tb->output[O_SHIELD]) {
    return tb->output[O_SHIELD] - ta->output[O_SHIELD];
  }

  return terrain_index(ta) - terrain_index(tb);
}

/**********************************************************************//**
  Choose every tile's terrain into ter[] (land_terrain()).

  Open land, temperate and green, is grassland or plains: no terrain
  property says which is wetter, so the one that feeds more is taken
  as the wetter, the one that yields more shields as the drier
  (drier_first()). The open land is ranked by how much rain it has
  beyond its dry limit, so a river's water counts, and the open
  terrains share it by their weight for temperate land, as
  pick_terrain() would share it by chance, driest first: grassland on
  the wetter side and along the rivers, plains on the drier side, mixed
  in a band between (FIELDS_ECOTONE).

  Where a river runs on terrain that cannot have one, the river wins:
  the water has gathered there and keeps its course, so the tile takes a
  terrain the ruleset lets a river cross. Returns FALSE only if memory
  runs out.
**************************************************************************/
static bool choose_terrain(const struct fields_world *w,
                           struct terrain **ter)
{
  struct terrain *open[MAX_NUM_TERRAINS];
  int weight[MAX_NUM_TERRAINS], kinds = 0, i;
  bool *mask = fc_calloc(w->n, sizeof(*mask));
  float *wet = fc_malloc(sizeof(*wet) * w->n);
  bool ok;

  /* What pick_terrain(MG_TEMPERATE, MG_GREEN, MG_MOUNTAINOUS) would
   * choose among. */
  terrain_type_iterate(pterrain) {
    if (!terrain_has_flag(pterrain, TER_NOT_GENERATED)
        && pterrain->property[MG_MOUNTAINOUS] == 0
        && pterrain->property[MG_GREEN] > 0
        && pterrain->property[MG_TEMPERATE] > 0) {
      open[kinds++] = pterrain;
    }
  } terrain_type_iterate_end;
  qsort(open, kinds, sizeof(*open), drier_first);
  for (i = 0; i < kinds; i++) {
    weight[i] = open[i]->property[MG_TEMPERATE];
  }

  for (i = 0; i < w->n; i++) {
    ter[i] = w->water[i] ? water_terrain(w, i)
                         : land_terrain(w, i, &wet[i]);
    mask[i] = ter[i] == nullptr;
  }
  ok = fields_rank(wet, mask, w->n, wet);

  for (i = 0; ok && i < w->n; i++) {
    if (mask[i]) {
      float mix = (float) fc_rand(FIELDS_WHITE_STEPS) / FIELDS_WHITE_STEPS;
      int k = fields_pick_share(CLIP(0.0, wet[i]
                                          + FIELDS_ECOTONE * (mix - 0.5),
                                     1.0),
                                weight, kinds);

      ter[i] = k >= 0 ? open[k]
                      : pick_terrain(MG_TEMPERATE, MG_GREEN, MG_MOUNTAINOUS);
    }
    if (w->river[i] != nullptr
        && !terrain_has_flag(ter[i], TER_CAN_HAVE_RIVER)) {
      struct terrain *alt = pick_terrain_by_flag(TER_CAN_HAVE_RIVER);

      if (alt != T_UNKNOWN) {
        ter[i] = alt;
      }
    }
  }
  free(mask);
  free(wet);

  return ok;
}

/**********************************************************************//**
  The rejection rule: how many more start-worthy tiles (terrain with the
  Starter flag) the world would need for FIELDS_MIN_STARTER_SHARE of its
  land. 0 means the world is accepted.
**************************************************************************/
static int starter_shortfall(const struct fields_world *w,
                             struct terrain **ter, int *land,
                             int *starters)
{
  int i;

  *land = 0;
  *starters = 0;
  for (i = 0; i < w->n; i++) {
    if (!w->water[i] && !w->ice[i]) {
      (*land)++;
      *starters += terrain_has_flag(ter[i], TER_STARTER);
    }
  }
  return MAX(0, (int) ceil(*land * FIELDS_MIN_STARTER_SHARE) - *starters);
}

/* The common code's ways of placing players on continents (the
 * 'startpos' setting), in the order mapgen.c falls back from one to
 * the next when one fails. */
#define FIELDS_START_VARIABLE 3
#define FIELDS_START_MODES 4

/* How a world suits the start positions the common code will give it. */
struct start_fit {
  int mode;      /* The FIELDS_START_* mode to use */
  int steps;     /* Its steps from the mode asked for, along the common
                  * code's fallback; FIELDS_START_MODES if none fits */
  float room;    /* Least room for cities at any start in that mode */
};

/* The 'startpos' value of each FIELDS_START_* mode, and its name. */
static const enum map_startpos start_modes[FIELDS_START_MODES] = {
  MAPSTARTPOS_SINGLE, MAPSTARTPOS_2or3, MAPSTARTPOS_ALL,
  MAPSTARTPOS_VARIABLE
};
static const char *const start_mode_names[FIELDS_START_MODES] = {
  "SINGLE", "2or3", "ALL", "VARIABLE"
};

/**********************************************************************//**
  The FIELDS_START_* mode the 'startpos' setting asks for; the default
  is VARIABLE, as create_start_positions() makes it.
**************************************************************************/
static int asked_start_mode(void)
{
  int m;

  for (m = 0; m < FIELDS_START_MODES; m++) {
    if (start_modes[m] == wld.map.server.startpos) {
      return m;
    }
  }

  return FIELDS_START_VARIABLE;
}

/**********************************************************************//**
  The cities a start needs room for: FIELDS_START_CITIES, or the city
  founders in 'startunits' if there are more.
**************************************************************************/
static int start_cities(void)
{
  const char *c;
  int founders = 0;

  for (c = game.server.start_units; *c != '\0'; c++) {
    founders += *c == 'c';
  }

  return MAX(FIELDS_START_CITIES, founders);
}

/**********************************************************************//**
  The unit a player's start must suit, as the server hands it to
  map_fractal_generate(): the first in 'startunits' the ruleset has.
**************************************************************************/
static struct unit_type *start_unit(void)
{
  struct unit_type *utype = nullptr;
  int i, len = strlen(game.server.start_units);

  for (i = 0; utype == nullptr && i < len; i++) {
    utype = crole_to_unit_type(game.server.start_units[i], nullptr);
  }

  return utype != nullptr ? utype : get_role_unit(L_FIRSTBUILD, 0);
}

/**********************************************************************//**
  A city's work area at the ruleset's initial radius, for
  fields_city_sites().
**************************************************************************/
static int city_area(int tile, int *out, void *data)
{
  const int *radius_sq = data;
  struct tile *center = index_to_tile(&(wld.map), tile);
  int len = 0;

  city_tile_iterate(&(wld.map), *radius_sq, center, ptile) {
    out[len++] = tile_index(ptile);
  } city_tile_iterate_end;

  return len;
}

/**********************************************************************//**
  Each tile's biome hint (FIELDS_BIOME_REGIONS), into biome[]. The
  random state is put back afterwards, so the hints change nothing else
  of the world or the game.
**************************************************************************/
static bool make_biomes(struct fields_world *w, int *biome)
{
  RANDOM_STATE state = fc_rand_state();
  float *band = fc_malloc(sizeof(*band) * w->n);
  bool ok;
  int i;

  FC_STATIC_ASSERT(FIELDS_BIOME_REGIONS * 3 <= TILE_BIOME_MAX,
                   fields_biomes_fit_tile_biome);

  ok = make_field(w, &biome_shape, band)
       && fields_rank(band, nullptr, w->n, band);
  for (i = 0; ok && i < w->n; i++) {
    int climate = (w->temp[i] & TT_TROPICAL) ? 2
                  : (w->temp[i] & TT_TEMPERATE) ? 1 : 0;

    biome[i] = 1 + FIELDS_BIOME_REGIONS * climate
               + MIN(FIELDS_BIOME_REGIONS - 1,
                     (int) (band[i] * FIELDS_BIOME_REGIONS));
  }
  free(band);
  fc_rand_set_state(state);

  return ok;
}

/**********************************************************************//**
  Put ter[] and river[] on the map, in place of any river already
  there; returns the river tiles. With 'drown', land with no land
  around it that is not frozen becomes the shallowest sea, as
  remove_tiny_islands() will make it when 'tinyisles' is off.
**************************************************************************/
static int write_world(const struct fields_world *w, struct terrain **ter,
                       struct extra_type **river, bool drown)
{
  int rivers = 0;

  whole_map_iterate(&(wld.map), ptile) {
    int i = tile_index(ptile), d;
    struct terrain *pterrain = ter[i];
    bool alone = drown && !w->water[i]
                 && pterrain->property[MG_FROZEN] == 0;

    for (d = 0; alone && d < FIELDS_DIRS; d++) {
      int j = w->adj[i * FIELDS_DIRS + d];

      alone = j < 0 || w->water[j];
    }
    if (alone) {
      pterrain = most_shallow_ocean(terrain_has_flag(ter[i], TER_FROZEN));
    }
    tile_set_terrain(ptile, pterrain);
    extra_type_by_cause_iterate(EC_ROAD, pextra) {
      if (tile_has_extra(ptile, pextra)
          && road_has_flag(extra_road_get(pextra), RF_RIVER)) {
        tile_remove_extra(ptile, pextra);
      }
    } extra_type_by_cause_iterate_end;
    if (river[i] != nullptr && pterrain == ter[i]
        && terrain_has_flag(pterrain, TER_CAN_HAVE_RIVER)) {
      tile_add_extra(ptile, river[i]);
      rivers++;
    }
  } whole_map_iterate_end;

  return rivers;
}

/**********************************************************************//**
  Remove every start position.
**************************************************************************/
static void clear_start_positions(void)
{
  while (map_startpos_count() > 0) {
    struct tile *ptile = nullptr;

    map_startpos_iterate(psp) {
      ptile = startpos_tile(psp);
      break;
    } map_startpos_iterate_end;
    map_startpos_remove(ptile);
  }
}

/**********************************************************************//**
  How the world in ter[] and river[] suits its start positions. The
  world is put on the map as the common code will see it, continents
  numbered, and create_start_positions() asked where it would place the
  players: in the 'startpos' mode asked for, then in each mode after it
  along mapgen.c's fallback (SINGLE, 2or3, ALL, VARIABLE). A start's
  room is how many cities its continent holds without two sharing a
  tile of their work areas, filled outward from the starts on it
  (fields_city_sites()), over the starts on that continent. The mode
  asked for is used if its least room is at least 'need'; otherwise
  the best later one by fields_fit_better(): the first with
  FIELDS_START_SPARE times 'need' to spare, else the first that fits,
  else the one with the most room. The random state is restored
  after each placing, and the start positions removed, so the world
  and the game go on as if this had not been asked. Resources and huts,
  which come later, change a few tiles' worth, so the common code's own
  placing afterwards can differ a little from this one.
**************************************************************************/
static void start_fit(const struct fields_world *w, struct terrain **ter,
                      struct extra_type **river, int need,
                      struct start_fit *fit)
{
  struct unit_type *initial = start_unit();
  int radius_sq = game.info.init_city_radius_sq;
  int asked = asked_start_mode();
  int *label = fc_malloc(sizeof(*label) * w->n);
  bool *site = fc_malloc(sizeof(*site) * w->n);
  bool *from = fc_calloc(w->n, sizeof(*from));
  int *room, *starts, count, m, steps;
  RANDOM_STATE state = fc_rand_state();

  fit->mode = asked;
  fit->steps = FIELDS_START_MODES;
  fit->room = 0.0;

  write_world(w, ter, river, !wld.map.server.tinyisles);
  assign_continent_numbers();
  count = wld.map.num_continents;
  room = fc_calloc(count + 1, sizeof(*room));
  starts = fc_calloc(count + 1, sizeof(*starts));
  whole_map_iterate(&(wld.map), ptile) {
    int i = tile_index(ptile);

    label[i] = MAX(-1, tile_continent(ptile) - 1);
    site[i] = label[i] >= 0
              && !terrain_has_flag(tile_terrain(ptile), TER_NO_CITIES);
  } whole_map_iterate_end;

  for (m = asked; initial != nullptr && m < FIELDS_START_MODES; m++) {
    enum log_level level = log_get_level();
    float least = 0.0;
    bool placed;
    int c;

    /* The common code's notes, and its message when a mode cannot
     * place everyone, answer this question; they are not news to the
     * server's operator. */
    log_set_level(MIN(level, LOG_WARN));
    placed = create_start_positions(m == asked ? wld.map.server.startpos
                                    : start_modes[m], initial);
    log_set_level(level);
    memset(starts, 0, sizeof(*starts) * (count + 1));
    memset(from, 0, sizeof(*from) * w->n);
    map_startpos_iterate(psp) {
      struct tile *ptile = startpos_tile(psp);

      starts[tile_continent(ptile) - 1]++;
      from[tile_index(ptile)] = TRUE;
    } map_startpos_iterate_end;
    clear_start_positions();
    fc_rand_set_state(state);

    if (placed
        && fields_city_sites(&w->grid, label, count, site, from,
                             city_area, city_map_tiles(radius_sq),
                             &radius_sq, room)) {
      least = -1.0;
      for (c = 0; c < count; c++) {
        if (starts[c] > 0
            && (least < 0.0 || (float) room[c] / starts[c] < least)) {
          least = (float) room[c] / starts[c];
        }
      }
    }
    log_verbose("FIELDS: with startpos %s the start with least room "
                "has room for %.1f cities of %d",
                start_mode_names[m], least, need);

    steps = least >= need ? m - asked : FIELDS_START_MODES;
    if (fields_fit_better(steps, least, 0, fit->steps, fit->room, 0,
                          FIELDS_START_SPARE * need, FIELDS_START_MODES)) {
      fit->mode = m;
      fit->steps = steps;
      fit->room = least;
    }
    /* No later mode beats the one asked for, nor the first with room to
     * spare. */
    if (fit->steps == 0
        || (fit->steps < FIELDS_START_MODES
            && fit->room >= FIELDS_START_SPARE * need)) {
      break;
    }
  }
  free(label);
  free(site);
  free(from);
  free(room);
  free(starts);
}

/**********************************************************************//**
  Generate the whole map with the FIELDS generator: terrain and rivers.
  Continents, lakes, resources, huts and start positions are left to
  the common code in map_fractal_generate().

  Up to FIELDS_TRIES worlds are made; the first that passes the
  rejection rules is kept: every start has room for enough cities in
  the 'startpos' mode asked for (start_fit()), and enough of the land
  is start-worthy (starter_shortfall()). Otherwise the best is kept by
  fields_fit_better(): a later mode with room to spare
  (FIELDS_START_SPARE) before one that only just fits, then how far
  along the common code's fallback a mode fits it, then start-worthy
  land, then room. If that world fits only a later mode, or none,
  'startpos' is set to the mode that suits it best, so that no player
  is given a start with no room when another mode has room for all.

  Returns FALSE if the world could not be made; the caller then falls
  back to another generator.
**************************************************************************/
bool make_fields_map(void)
{
  struct fields_world w;
  struct terrain **ter, **best;
  struct extra_type **best_river;
  int *biome, *best_biome;
  struct start_fit best_fit = { 0, FIELDS_START_MODES, 0.0 };
  int best_short = -1, best_land = 0, try;
  int need = start_cities();
  /* A scenario's own start positions are kept; none are placed. */
  bool check_starts = map_startpos_count() == 0;
  bool ok = TRUE;

  world_init(&w);
  ter = fc_malloc(sizeof(*ter) * w.n);
  best = fc_malloc(sizeof(*best) * w.n);
  best_river = fc_calloc(w.n, sizeof(*best_river));
  biome = fc_malloc(sizeof(*biome) * w.n);
  best_biome = fc_malloc(sizeof(*best_biome) * w.n);

  for (try = 0;
       ok && try < FIELDS_TRIES
       && (best_short != 0 || best_fit.steps != 0);
       try++) {
    int land, starters, shortfall;
    struct start_fit fit;

    world_clear(&w);
    ok = make_elevation(&w) && make_temperature(&w);
    ok = ok && make_polar_ice(&w) && make_moisture(&w) && make_water(&w)
         && make_coasts(&w) && choose_terrain(&w, ter)
         && make_biomes(&w, biome);
    if (!ok) {
      break;
    }

    shortfall = starter_shortfall(&w, ter, &land, &starters);
    if (check_starts) {
      start_fit(&w, ter, w.river, need, &fit);
    } else {
      fit.mode = asked_start_mode();
      fit.steps = 0;
      fit.room = 0.0;
    }
    log_verbose("FIELDS: try %d: %d start-worthy tiles of %d land, "
                "%d short; startpos %s %s", try + 1, starters, land,
                shortfall, start_mode_names[fit.mode],
                fit.steps < FIELDS_START_MODES ? "fits"
                : "comes closest");
    if (best_short < 0
        || fields_fit_better(fit.steps, fit.room, shortfall,
                             best_fit.steps, best_fit.room, best_short,
                             FIELDS_START_SPARE * need,
                             FIELDS_START_MODES)) {
      struct terrain **swap_ter = best;
      struct extra_type **swap_river = best_river;
      int *swap_biome = best_biome;

      best = ter;
      ter = swap_ter;
      best_biome = biome;
      biome = swap_biome;
      best_river = w.river;
      w.river = swap_river;
      best_short = shortfall;
      best_land = land;
      best_fit = fit;
    }
  }

  if (ok) {
    int rivers = 0;

    if (best_short > 0 || best_fit.steps > 0) {
      log_verbose("FIELDS: no world passed; keeping the closest.");
    }
    if (best_fit.steps == FIELDS_START_MODES) {
      log_normal(_("No world made has room for %d cities at every start "
                   "in any start position mode; using startpos %s, "
                   "where the start with least room has room for "
                   "%.1f."),
                 need, start_mode_names[best_fit.mode], best_fit.room);
    } else if (best_fit.steps > 0) {
      log_normal(_("No world made has room for %d cities at every start "
                   "with startpos %s; using %s."),
                 need, start_mode_names[asked_start_mode()],
                 start_mode_names[best_fit.mode]);
    }
    if (best_fit.mode != asked_start_mode()) {
      wld.map.server.startpos = start_modes[best_fit.mode];
    }
    rivers = write_world(&w, best, best_river, FALSE);
    whole_map_iterate(&(wld.map), ptile) {
      ptile->biome = best_biome[tile_index(ptile)];
    } whole_map_iterate_end;

    log_verbose("FIELDS: land %d of %d tiles (%.1f%%, landmass %d%%) "
                "besides polar ice, rivers %d", best_land, w.n,
                100.0 * best_land / w.n, wld.map.server.landpercent,
                rivers);
  } else {
    log_error("FIELDS generator ran out of memory.");
  }

  free(ter);
  free(best);
  free(best_river);
  free(biome);
  free(best_biome);
  world_free(&w);

  return ok;
}
