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
#ifndef FC__FIELDS_MATH_H
#define FC__FIELDS_MATH_H

/* The arithmetic of the FIELDS map generator, on plain arrays.
 *
 * Nothing here knows about tiles, terrains or the map topology. A map is
 * handed in as a neighbour table (for anything that moves from tile to
 * tile: smoothing, water) and as a position per tile on a plane that may
 * wrap (for noise). That keeps every function testable with a hand-made
 * grid, and makes topology and wrapping the caller's business alone. */

/* utility */
#include "support.h"            /* bool type */

/* Slots per tile in a neighbour table: the eight map directions. A
 * topology that has fewer (hex) leaves the unused slots at -1. */
#define FIELDS_DIRS 8

/* Not every math.h defines it. */
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* A map as a neighbour table: adj[i * FIELDS_DIRS + d] is the tile one
 * step from tile i in direction d, or -1 if there is none (map edge or
 * unused direction). */
struct fields_grid {
  int n;
  const int *adj;
};

/* A map as positions on a plane, in tile steps: tile i is at (x[i],
 * y[i]), with 0 <= x < width and 0 <= y < height. A wrapping axis
 * joins at its extent. */
struct fields_plane {
  int n;
  const float *x;
  const float *y;
  float width;
  float height;
  bool wrap_x;
  bool wrap_y;
};

/* How air carries moisture inland in fields_rain_shadow(). */
struct fields_rain_params {
  int reach;          /* Upwind tiles examined before giving up on water */
  float inland;       /* Moisture of air that crossed no water in reach */
  float mixing;       /* Share by which air over a land tile moves
                       * toward 'inland' moisture */
  float shadow;       /* Share lost per unit of rise (rained out) */
  float orographic;   /* Extra rain per unit of rise on a windward slope */
};

/* A river mouth whose sediment fields_deposit() settles. */
struct fields_mouth {
  int tile;           /* The water tile the river comes out into */
  int inlet;          /* The river's last tile, for its way; or -1 */
  float load;         /* Volume of its sediment, in tiles times height */
};

/* How sediment spreads in fields_deposit(). */
struct fields_settling {
  float surf;         /* Extra cost of a tile, per unit of the waves'
                       * energy where it settles */
  float drift;        /* Share of a tile's cost the current takes away
                       * down it from the mouth (and adds up it) */
  float jet;          /* Share the river's own way takes away straight
                       * out from the mouth, in still water */
  int least;          /* A mouth that would fill fewer tiles fills none */
};

int fields_octaves(float extent, float feature, float roughness,
                   float broad, int max, float *weights);
bool fields_noise(const struct fields_plane *plane, const float *white,
                  int octaves, const float *weights, float *out);
void fields_ridges(const float *noise, int n, float width, float *out);
void fields_relief_left(const float *relief, const float *before,
                        const float *after, int n, float *out);
bool fields_smooth(const struct fields_grid *grid, int passes,
                   float *v);
float fields_median(float *v, int n);
bool fields_rank(const float *in, const bool *mask, int n, float *out);
bool fields_rank_by(const float *first, const float *second,
                    const bool *mask, int n, float *out);
int fields_pick_share(float rank, const int *weight, int count);
bool fields_distance(const struct fields_grid *grid, const bool *from,
                     int most, int *dist);
bool fields_flow(const float *height, const bool *water, const int *card,
                 int n, float *filled, int *down, int *order, int *count);
bool fields_wander(const float *filled, const int *card, const int *order,
                   int count, int n, const float *dither, int *down);
int fields_space_rivers(const int *card, int n, int *down,
                        const float *flow, bool *river);
void fields_runoff(const float *rank, const int *order, int count,
                   float flat, float *rain);
void fields_accumulate(const int *down, const int *order, int count,
                       const float *rain, int n, float *flow);
/* Kinds of lake tile from fields_lakes(). */
#define FIELDS_LAKE_OPEN 1      /* Filled to its spill; water flows on */
#define FIELDS_LAKE_CLOSED 2    /* Smaller than its pit; water stays */

int fields_lakes(const float *height, const float *filled, const int *down,
                 const int *order, int count, int n, float depth,
                 float share, int *lake);
void fields_base_levels(const int *down, const int *order, int count,
                        int n, const int *lake, const float *height,
                        float *base);
bool fields_lake_levels(const int *card, int n, const int *lake,
                        const float *height, const float *filled,
                        float *level);
bool fields_erode(float *height, const float *flow, const int *down,
                  const int *order, int count, int n, float strength,
                  float river, float lowest, const int *fixed);
void fields_grade(float *height, const float *flow, const int *down,
                  const int *order, int count, float slope,
                  float concavity, float river, float lowest,
                  const int *fixed);
void fields_floodplain(const int *adj, float *height, const bool *ground,
                       const float *sediment, const float *flow,
                       const int *down, const int *order, int count, int n,
                       float slope, float concavity, float river,
                       const int *fixed, float *load, float *laid);
bool fields_waves(const struct fields_grid *grid, const int *upwind,
                  const bool *sea, int reach, int passes, float *energy);
void fields_surf(const struct fields_plane *plane, const int *adj,
                 const bool *sea, const float *energy, const float *wind_x,
                 const float *wind_y, float *surf);
void fields_current(const struct fields_plane *plane, const int *adj,
                    const bool *sea, const float *wind_x,
                    const float *wind_y, float *cur_x, float *cur_y);
int fields_deposit(const struct fields_plane *plane, const int *adj,
                   const int *card, const bool *water, const bool *open,
                   const float *energy, const float *depth,
                   const float *cur_x, const float *cur_y,
                   const struct fields_mouth *mouths, int count_mouths,
                   const struct fields_settling *how, int *parent,
                   int *settled);
bool fields_square(const int *card, const bool *mark, int t);
bool fields_channels(const int *card, int n, const bool *water,
                     const bool *river, const int *parent,
                     const int *settled, int count, bool *channel);
void fields_upwind(const struct fields_plane *plane, const int *adj,
                   const float *wind_x, const float *wind_y,
                   const float *dither, int *upwind);
void fields_wind_limit(float *wind_x, float *wind_y, int n, float limit);
bool fields_rain_shadow(const float *height, const bool *water,
                        const int *upwind, int n,
                        const struct fields_rain_params *params,
                        float *rain);

/* The tiles of a city's work area around 'tile', into out[]; returns
 * how many. */
typedef int (*fields_area_fn)(int tile, int *out, void *data);
bool fields_city_sites(const struct fields_grid *grid, const int *label,
                       int count, const bool *site, const bool *from,
                       fields_area_fn area, int area_max, void *data,
                       int *sites);

bool fields_fit_better(int steps, float room, int shortfall,
                       int best_steps, float best_room, int best_shortfall,
                       float spare, int modes);

#endif /* FC__FIELDS_MATH_H */
