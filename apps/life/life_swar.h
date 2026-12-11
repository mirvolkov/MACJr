#ifndef MACJR_LIFE_SWAR_H
#define MACJR_LIFE_SWAR_H

#include <stdint.h>

/*
 * Bit-parallel ("SIMD within a register") Game of Life.
 *
 * The grid is LIFE_GH rows of LIFE_WW 32-bit words, one bit per cell, bit 0 =
 * the leftmost column of each word (column = word_index*32 + bit). Edges wrap
 * (toroidal). One generation advances 32 cells per word: the eight neighbours
 * are summed with bitwise full-adders -- no per-cell branches, no lookup.
 */
#define LIFE_GW 320                 /* columns (a multiple of 32)   */
#define LIFE_GH 240                 /* rows                         */
#define LIFE_WW (LIFE_GW / 32)      /* words per row (10)           */
#define LIFE_WORDS (LIFE_GH * LIFE_WW)

/*
 * A Life-like (2-state, outer-totalistic) rule, given as birth/survival
 * neighbour-count sets: bit n (n in 0..8) set means "n live neighbours".
 * `born` applies to a dead cell, `surv` to a live one. Conway's B3/S23 is
 * born = 1<<3, surv = (1<<2)|(1<<3). Any such rule runs on the same engine --
 * only this pair of masks changes (Life without Death, Seeds, Maze, ...).
 */
typedef struct {
    uint16_t born;   /* birth    neighbour-count set, bits 0..8 */
    uint16_t surv;   /* survival neighbour-count set, bits 0..8 */
} life_rule_t;

/* Advance one generation under `rule`: cur -> nxt (each LIFE_WORDS, distinct). */
void life_step(const uint32_t *cur, uint32_t *nxt, const life_rule_t *rule);

#endif
