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

int fields_octaves(float extent, float feature, float roughness,
                   float broad, int max, float *weights);
bool fields_noise(const struct fields_plane *plane, const float *white,
                  int octaves, const float *weights, float *out);
void fields_ridges(const float *noise, int n, float width, float *out);

#endif /* FC__FIELDS_MATH_H */
