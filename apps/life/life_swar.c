/*
 * Bit-parallel Game of Life -- see life_swar.h.
 *
 * Each cell's next state is a 3x3 all-ones convolution (the neighbour count)
 * plus a threshold. Packed one bit per cell, we can't use '+' -- a carry would
 * leak from one cell's bit into its neighbour's. So the count is built from
 * XOR/AND full-adders that keep every cell's arithmetic inside its own bit
 * column, advancing 32 cells per word.
 *
 * Including the centre cell, the 3x3 sum S is 0..9, so S == neighbours + self.
 * A dead cell (self=0) has S == its neighbour count n; a live cell (self=1)
 * has S == n + 1. So from a rule's neighbour-count sets:
 *   next = self ? surv has (S-1) : born has S
 * We decode S into ten one-hot masks eq[0..9] and OR in the ones the rule
 * selects -- any Life-like rule, no per-cell branching, still 32 cells/word.
 */
#include "life_swar.h"

#include <stddef.h>

/* Horizontal neighbours within a row, carrying the boundary bit across words:
 * bit k of LSH is the cell to its left (column-1), of RSH the one to its right. */
#define LSH(r, prev) (((r) << 1) | ((prev) >> 31))
#define RSH(r, next) (((r) >> 1) | ((next) << 31))

/* self + left + right of one row -> 2-bit count (s1,s0), per cell 0..3. */
#define ROW3(l, c, r, s0, s1)                        \
    do {                                             \
        uint32_t _l = (l), _c = (c), _r = (r);       \
        (s0) = _l ^ _c ^ _r;                         \
        (s1) = (_l & _c) | (_l & _r) | (_c & _r);    \
    } while (0)

void life_step(const uint32_t *cur, uint32_t *nxt, const life_rule_t *rule) {
    const uint16_t born = rule->born, surv = rule->surv;
    for (int y = 0; y < LIFE_GH; y++) {
        const uint32_t *M = cur + (size_t)y * LIFE_WW;
        const uint32_t *U = cur + (size_t)((y == 0 ? LIFE_GH : y) - 1) * LIFE_WW;     /* row above, wrap */
        const uint32_t *D = cur + (size_t)((y + 1 == LIFE_GH) ? 0 : y + 1) * LIFE_WW; /* row below, wrap */
        uint32_t *N = nxt + (size_t)y * LIFE_WW;

        for (int x = 0; x < LIFE_WW; x++) {
            int xl = (x == 0) ? LIFE_WW - 1 : x - 1;           /* word to the left,  wrap */
            int xr = (x + 1 == LIFE_WW) ? 0 : x + 1;           /* word to the right, wrap */

            uint32_t um = U[x], mm = M[x], dm = D[x];
            uint32_t ul = LSH(um, U[xl]), ur = RSH(um, U[xr]);
            uint32_t ml = LSH(mm, M[xl]), mr = RSH(mm, M[xr]);
            uint32_t dl = LSH(dm, D[xl]), dr = RSH(dm, D[xr]);

            uint32_t t0, t1, m0, m1, b0, b1;
            ROW3(ul, um, ur, t0, t1);
            ROW3(ml, mm, mr, m0, m1);   /* the middle row's count includes the centre cell */
            ROW3(dl, dm, dr, b0, b1);

            /* add the three 2-bit numbers -> S (0..9) as bits S3..S0 */
            uint32_t low      = t0 ^ m0 ^ b0;
            uint32_t carryLow = (t0 & m0) | (t0 & b0) | (m0 & b0);
            uint32_t p0 = t1 ^ m1,       p1 = t1 & m1;
            uint32_t q0 = b1 ^ carryLow, q1 = b1 & carryLow;
            uint32_t S0 = low;
            uint32_t S1 = p0 ^ q0;
            uint32_t c4 = p0 & q0;
            uint32_t S2 = p1 ^ q1 ^ c4;
            uint32_t S3 = (p1 & q1) | (p1 & c4) | (q1 & c4);

            /* decode S (0..9) into one-hot masks, then apply the rule */
            uint32_t n0 = ~S0, n1 = ~S1, n2 = ~S2, n3 = ~S3;
            uint32_t eq[10];
            eq[0] = n3 & n2 & n1 & n0;               /* 0000 */
            eq[1] = n3 & n2 & n1 & S0;               /* 0001 */
            eq[2] = n3 & n2 & S1 & n0;               /* 0010 */
            eq[3] = n3 & n2 & S1 & S0;               /* 0011 */
            eq[4] = n3 & S2 & n1 & n0;               /* 0100 */
            eq[5] = n3 & S2 & n1 & S0;               /* 0101 */
            eq[6] = n3 & S2 & S1 & n0;               /* 0110 */
            eq[7] = n3 & S2 & S1 & S0;               /* 0111 */
            eq[8] = S3 & n2 & n1 & n0;               /* 1000 */
            eq[9] = S3 & n2 & n1 & S0;               /* 1001 */

            uint32_t bornm = 0, survm = 0;
            for (int n = 0; n <= 8; n++) {
                if (born & (1u << n)) bornm |= eq[n];       /* dead cell: S == n     */
                if (surv & (1u << n)) survm |= eq[n + 1];   /* live cell: S == n + 1 */
            }
            N[x] = (bornm & ~mm) | (survm & mm);
        }
    }
}
