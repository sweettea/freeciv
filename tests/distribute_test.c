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

/* Unit tests of distribute(), which splits a city's trade into
 * science, tax and luxury by Hamilton's method. */

#ifdef HAVE_CONFIG_H
#include <fc_config.h>
#endif

#include <stdlib.h>

#include <criterion/criterion.h>

/* utility */
#include "distribute.h"
#include "shared.h"

/**********************************************************************//**
  Distribute number by ratios and expect the given split.
**************************************************************************/
static void expect_split(int number, unsigned groups,
                         const unsigned *ratios, const int *expected)
{
  int result[groups];
  unsigned i;

  distribute(number, groups, ratios, result);
  for (i = 0; i < groups; i++) {
    cr_expect_eq(result[i], expected[i],
                 "distribute(%d) group %u: got %d, expected %d",
                 number, i, result[i], expected[i]);
  }
}

Test(distribute, exact_split)
{
  expect_split(10, 3, (unsigned[]) {30, 40, 30}, (int[]) {3, 4, 3});
}

Test(distribute, nothing_to_split)
{
  expect_split(0, 3, (unsigned[]) {30, 40, 30}, (int[]) {0, 0, 0});
}

Test(distribute, single_group_takes_all)
{
  expect_split(9, 1, (unsigned[]) {5}, (int[]) {9});
}

Test(distribute, zero_ratio_gets_nothing)
{
  expect_split(7, 3, (unsigned[]) {0, 50, 50}, (int[]) {0, 4, 3});
}

/* 7 trade at 60/30/10 is 4.2, 2.1 and 0.7: the one left over goes
 * to the largest remainder, luxury. */
Test(distribute, largest_remainder_wins)
{
  expect_split(7, 3, (unsigned[]) {60, 30, 10}, (int[]) {4, 2, 1});
}

/* 2 at 3:1 is 1.5 and 0.5: equal remainders, so the one left over
 * goes to the group with the smaller whole part. */
Test(distribute, tie_goes_to_smaller_share)
{
  expect_split(2, 2, (unsigned[]) {3, 1}, (int[]) {1, 1});
}

/* Equal remainders and equal whole parts: the first group wins. */
Test(distribute, tie_goes_to_first_group)
{
  expect_split(10, 3, (unsigned[]) {50, 25, 25}, (int[]) {5, 3, 2});
}

Test(distribute, even_thirds_round_toward_first)
{
  expect_split(10, 3, (unsigned[]) {1, 1, 1}, (int[]) {4, 3, 3});
}

/* Nothing is lost or made up, and each share is its exact quota
 * rounded up or down. */
Test(distribute, shares_are_rounded_quotas)
{
  const unsigned ratios[][3] = {
    {30, 40, 30}, {100, 0, 0}, {33, 33, 34}, {10, 0, 90}, {1, 2, 4}
  };
  unsigned r;
  int number;

  for (r = 0; r < ARRAY_SIZE(ratios); r++) {
    int sum = ratios[r][0] + ratios[r][1] + ratios[r][2];

    for (number = 0; number <= 300; number++) {
      int result[3], total = 0, i;

      distribute(number, 3, ratios[r], result);
      for (i = 0; i < 3; i++) {
        int quota_x_sum = number * ratios[r][i];

        cr_assert_lt(abs(result[i] * sum - quota_x_sum), sum,
                     "distribute(%d) group %d: %d is not a rounded quota",
                     number, i, result[i]);
        total += result[i];
      }
      cr_assert_eq(total, number, "distribute(%d) gave out %d",
                   number, total);
    }
  }
}
