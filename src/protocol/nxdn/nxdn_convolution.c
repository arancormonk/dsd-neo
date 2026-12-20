// SPDX-License-Identifier: GPL-3.0-or-later
/*
 *   Copyright (C) 2009-2016,2018 by Jonathan Naylor G4KLX
 *
 *   Copyright (C) 2018 by Edouard Griffiths F4EXB:
 *   - Cosmetic changes to integrate with DSDcc
 *
 *   Copyright (C) 2018 by Louis HERVE F4HUZ:
 *   - Transform C++ lib into C lib to integrate with DSD
 *
 *   This program is free software; you can redistribute it and/or modify
 *   it under the terms of the GNU General Public License as published by
 *   the Free Software Foundation; either version 2 of the License, or
 *   (at your option) any later version.
 *
 *   This program is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *   GNU General Public License for more details.
 *
 *   You should have received a copy of the GNU General Public License
 *   along with this program; if not, write to the Free Software
 *   Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
 */

/* Include ------------------------------------------------------------------*/

#include <dsd-neo/protocol/nxdn/nxdn_convolution.h>
#include <stddef.h>
#include <stdint.h>

static const uint8_t CNXDNConvolution_BIT_MASK_TABLE[8] = {0x80U, 0x40U, 0x20U, 0x10U, 0x08U, 0x04U, 0x02U, 0x01U};

#define WRITE_BIT1(p, i, b)                                                                                            \
    ((p)[(i) >> 3] = (b) ? (((p)[(i) >> 3]) | CNXDNConvolution_BIT_MASK_TABLE[(i) & 7])                                \
                         : (((p)[(i) >> 3]) & ~CNXDNConvolution_BIT_MASK_TABLE[(i) & 7]))
#define READ_BIT1(p, i) (((p)[(i) >> 3]) & CNXDNConvolution_BIT_MASK_TABLE[(i) & 7])

/* The bits the branch of state pair i sends (first bit * 2 + second bit): 00 01 01 00 10 11 11 10, the generators'
   outputs that BRANCH_TABLE1 {0,0,0,0,2,2,2,2} and BRANCH_TABLE2 {0,2,2,0,0,2,2,0} gave as 0/2 pairs. */
static const uint8_t CNXDNConvolution_BRANCH_PAIR[8] = {0U, 1U, 1U, 0U, 2U, 3U, 3U, 2U};

static const unsigned int CNXDNConvolution_NUM_OF_STATES_D2 = 8U;
/* The weight of a hard observation: a soft observation's full weight, so that both steps charge on one scale. */
static const uint32_t CNXDNConvolution_HARD_WEIGHT = 255U;
static const unsigned int CNXDNConvolution_K = 5U;

static uint16_t m_metrics1[16];
static uint16_t m_metrics2[16];
static uint64_t m_decisions[8 * 300];
static uint16_t* m_oldMetrics = NULL;
static uint16_t* m_newMetrics = NULL;
static uint64_t* m_dp = NULL;

/* What a path from a state other than 0 starts at (CNXDNConvolution_start()): more than four steps' largest branch
   costs (4 * 1020 = 4080), so no such path is ever chosen, and little enough that the first steps' comparisons stay
   exact (bound below). */
static const uint16_t CNXDNConvolution_START_ELSEWHERE = 0x2000U;

/* Functions ----------------------------------------------------------------*/

/*
 * Path costs are 16-bit and wrap. Only differences between them matter: a step compares two candidates modulo 65536,
 * which gives the exact answer while their true difference is below 32768, and nothing else reads a cost
 * (CNXDNConvolution_chainback() reads decisions only and always starts from state 0).
 *
 * Fresh start. Every encoder starts from the all-zero register, so every decode starts there:
 * CNXDNConvolution_start() puts state 0 at cost 0 and every other state at P = CNXDNConvolution_START_ELSEWHERE. No
 * decode's costs carry into the next, so the order in which fields are decoded changes no field's result.
 *
 * One scale. A hard step charges what a soft step charges at full weight (r0 = r1 = 255): a branch costs 0, 255, 510,
 * 765 or 1020. A hard decode decides as a decoder charging plain distances (0..4) from state 0 alone: in both only
 * state-0 paths survive (below), and along them the costs here are exactly 255 times the plain ones, so every
 * comparison and tie between them comes out the same.
 *
 * Bound. A branch and its complement together cost 2 * (r0 + r1), so no branch costs more than B = 1020, hard or soft,
 * and no path cost ever decreases. Within its first t < 4 steps a path from state 0 costs at most t * B and a path from
 * elsewhere between P and P + t * B, so the costs spread by at most P + t * B and the candidates a step compares differ
 * by at most P + 4 * B = 12272. From the fourth step on every state can be reached from every state in four steps (the
 * code's memory), so every cost lies between the best cost of four steps earlier and that best cost plus the four
 * steps' branch costs: the spread is at most 4 * B, the candidates differ by at most 5 * B = 5100. Both are under 32768.
 *
 * Only state-0 paths survive. A path from another start state p, at any step t >= 4, is beaten by the path that goes
 * from state 0 to where p is at step 4 (at most 4 * B) and then follows p: it costs at most p's own cost (without P)
 * plus 4 * B, under p's P plus its own cost since P > 4 * B. Before step 4 a state reachable from state 0 has a state-0
 * path of at most 3 * B < P. The chainback starts from state 0, which state 0 always reaches.
 */
static uint32_t
CNXDNConvolution_in_range(uint8_t observed) {
    return observed > 2U ? 2U : observed;
}

/* a >= b for path costs that may have wrapped (see above). */
static uint8_t
CNXDNConvolution_at_least(uint16_t a, uint16_t b) {
    return (uint16_t)(a - b) < 0x8000U ? 1U : 0U;
}

/*
 * One step for both decoders. sent0, sent1: what sending 0 (index 0) or 2 (index 1) costs at each position; both: what
 * a branch and its complement cost together (every bit of one is the other's opposite). Ties go to the upper
 * predecessor (decision 1).
 */
static inline void
CNXDNConvolution_step(const uint16_t* sent0, const uint16_t* sent1, uint16_t both) {
    const uint16_t branches[4] = {
        (uint16_t)(sent0[0] + sent1[0]),
        (uint16_t)(sent0[0] + sent1[1]),
        (uint16_t)(sent0[1] + sent1[0]),
        (uint16_t)(sent0[1] + sent1[1]),
    };

    *m_dp = 0U;

    for (uint8_t i = 0U; i < CNXDNConvolution_NUM_OF_STATES_D2; i++) {
        uint8_t j = i * 2U;

        const uint16_t branch = branches[CNXDNConvolution_BRANCH_PAIR[i]];
        const uint16_t complement = (uint16_t)(both - branch);

        uint16_t m0 = (uint16_t)(m_oldMetrics[i] + branch);
        uint16_t m1 = (uint16_t)(m_oldMetrics[i + CNXDNConvolution_NUM_OF_STATES_D2] + complement);
        uint8_t decision0 = CNXDNConvolution_at_least(m0, m1);
        m_newMetrics[j + 0U] = decision0 != 0U ? m1 : m0;

        m0 = (uint16_t)(m_oldMetrics[i] + complement);
        m1 = (uint16_t)(m_oldMetrics[i + CNXDNConvolution_NUM_OF_STATES_D2] + branch);
        uint8_t decision1 = CNXDNConvolution_at_least(m0, m1);
        m_newMetrics[j + 1U] = decision1 != 0U ? m1 : m0;

        *m_dp |= ((uint64_t)(decision1) << (j + 1U)) | ((uint64_t)(decision0) << (j + 0U));
    }

    ++m_dp;

    uint16_t* tmp = m_oldMetrics;
    m_oldMetrics = m_newMetrics;
    m_newMetrics = tmp;
}

/*
 * Hard-decision step. s0, s1: observed values in 0..2 (a value above 2 reads as 2), each at full weight
 * (CNXDNConvolution_HARD_WEIGHT): the soft step's costs at r0 = r1 = 255 (one scale, above).
 */
void
CNXDNConvolution_decode(uint8_t s0, uint8_t s1) {
    const uint32_t o0 = CNXDNConvolution_in_range(s0);
    const uint32_t o1 = CNXDNConvolution_in_range(s1);
    const uint16_t sent0[2] = {
        (uint16_t)(o0 * CNXDNConvolution_HARD_WEIGHT),
        (uint16_t)((2U - o0) * CNXDNConvolution_HARD_WEIGHT),
    };
    const uint16_t sent1[2] = {
        (uint16_t)(o1 * CNXDNConvolution_HARD_WEIGHT),
        (uint16_t)((2U - o1) * CNXDNConvolution_HARD_WEIGHT),
    };
    CNXDNConvolution_step(sent0, sent1, (uint16_t)(4U * CNXDNConvolution_HARD_WEIGHT));
}

void
CNXDNConvolution_chainback(unsigned char* out, unsigned int nBits) {

    uint32_t state = 0U;
    while (nBits-- > 0) {
        --m_dp;

        uint32_t i = state >> (9 - CNXDNConvolution_K);
        uint8_t bit = (uint8_t)(*m_dp >> i) & 1;
        state = (bit << 7) | (state >> 1);

        WRITE_BIT1(out, nBits, bit != 0U);
    }
}

void
CNXDNConvolution_start(void) {
    m_metrics1[0] = 0U;
    for (size_t i = 1U; i < sizeof(m_metrics1) / sizeof(m_metrics1[0]); i++) {
        m_metrics1[i] = CNXDNConvolution_START_ELSEWHERE;
    }
    /* Each step writes all of m_newMetrics, and the chainback reads only this decode's decisions. */
    m_oldMetrics = m_metrics1;
    m_newMetrics = m_metrics2;
    m_dp = m_decisions;
}

/*
 * Soft-decision variant of CNXDNConvolution_decode.
 * s0, s1: observed values in 0..2 as in the hard version (a value above 2 reads as 2)
 * r0, r1: reliability weights (0..255, higher = more confident; 0 for a punctured position)
 *
 * Each branch costs its own weighted distance from the observation: with d = |sent - observed| per bit, a branch
 * costs d0 * r0 + d1 * r1 and its complement (2 - d0) * r0 + (2 - d1) * r1, in exact integers. A zero weight takes
 * only its own position out of both costs; a step costs every branch the same only when both weights are zero. With
 * one common positive weight at every position of a decode, the decisions are the hard step's (at 255 the costs are
 * too); zero weights are not that: from a fresh decoder a (0, 0) step chains back 1 at zero weights, 0 as a hard
 * step. Ties go to the upper predecessor (decision 1), as in the hard version.
 */
void
CNXDNConvolution_decode_soft(uint8_t s0, uint8_t s1, uint8_t r0, uint8_t r1) {
    const uint32_t o0 = CNXDNConvolution_in_range(s0);
    const uint32_t o1 = CNXDNConvolution_in_range(s1);
    const uint16_t sent0[2] = {(uint16_t)(o0 * r0), (uint16_t)((2U - o0) * r0)};
    const uint16_t sent1[2] = {(uint16_t)(o1 * r1), (uint16_t)((2U - o1) * r1)};
    CNXDNConvolution_step(sent0, sent1, (uint16_t)((2U * (uint32_t)r0) + (2U * (uint32_t)r1)));
}
