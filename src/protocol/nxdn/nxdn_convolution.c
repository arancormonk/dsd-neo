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
#include <stdint.h>
#include <stdlib.h>
#include "dsd-neo/core/safe_api.h"

static const uint8_t CNXDNConvolution_BIT_MASK_TABLE[8] = {0x80U, 0x40U, 0x20U, 0x10U, 0x08U, 0x04U, 0x02U, 0x01U};

#define WRITE_BIT1(p, i, b)                                                                                            \
    ((p)[(i) >> 3] = (b) ? (((p)[(i) >> 3]) | CNXDNConvolution_BIT_MASK_TABLE[(i) & 7])                                \
                         : (((p)[(i) >> 3]) & ~CNXDNConvolution_BIT_MASK_TABLE[(i) & 7]))
#define READ_BIT1(p, i) (((p)[(i) >> 3]) & CNXDNConvolution_BIT_MASK_TABLE[(i) & 7])

static const uint8_t CNXDNConvolution_BRANCH_TABLE1[8] = {0U, 0U, 0U, 0U, 2U, 2U, 2U, 2U};
static const uint8_t CNXDNConvolution_BRANCH_TABLE2[8] = {0U, 2U, 2U, 0U, 0U, 2U, 2U, 0U};

static const unsigned int CNXDNConvolution_NUM_OF_STATES_D2 = 8U;
static const uint32_t CNXDNConvolution_M = 4U;
static const unsigned int CNXDNConvolution_K = 5U;

//NOTE:
static uint16_t m_metrics1[16];
static uint16_t m_metrics2[16];
static uint64_t m_decisions[8 * 300];
static uint16_t* m_oldMetrics = NULL;
static uint16_t* m_newMetrics = NULL;
static uint64_t* m_dp = NULL;

/* Functions ----------------------------------------------------------------*/

/*
 * Path costs are 16-bit and wrap. Only differences between them matter: a step compares two candidates modulo 65536,
 * which gives the exact answer while their true difference is below 32768, and nothing else reads a cost
 * (CNXDNConvolution_chainback() reads decisions only and always starts from state 0; save and restore copy costs).
 *
 * Bound. Let B be the largest branch cost one step can charge (each decoder states its own). No path cost ever
 * decreases, and every state can be reached from every state in four steps (the code's memory). So after any step
 * every cost lies between the best cost of four steps earlier (or the all-zero costs of CNXDNConvolution_init(), if
 * fewer steps have passed) and that best cost plus the four steps' branch costs: the costs never spread by more than
 * 4 * B. The two candidates a step compares differ by at most that spread plus one branch, 5 * B. This holds along
 * the chain of steps each cost vector was computed by, whatever start(), save and restore did in between, and with
 * hard and soft steps mixed, as long as each step keeps 5 * B under 32768.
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
 * Hard-decision step. s0, s1: observed values in 0..2 (a value above 2 reads as 2). A branch costs the summed distance
 * of the two observations from the bits it sends, its complement CNXDNConvolution_M minus that, so B = M = 4 and
 * 5 * B = 20 (path costs: above). Ties go to the upper predecessor (decision 1).
 */
void
CNXDNConvolution_decode(uint8_t s0, uint8_t s1) {
    const int o0 = (int)CNXDNConvolution_in_range(s0);
    const int o1 = (int)CNXDNConvolution_in_range(s1);

    *m_dp = 0U;

    for (uint8_t i = 0U; i < CNXDNConvolution_NUM_OF_STATES_D2; i++) {
        uint8_t j = i * 2U;
        const uint16_t metric =
            (uint16_t)(abs(CNXDNConvolution_BRANCH_TABLE1[i] - o0) + abs(CNXDNConvolution_BRANCH_TABLE2[i] - o1));
        const uint16_t complement = (uint16_t)(CNXDNConvolution_M - metric);

        uint16_t m0 = (uint16_t)(m_oldMetrics[i] + metric);
        uint16_t m1 = (uint16_t)(m_oldMetrics[i + CNXDNConvolution_NUM_OF_STATES_D2] + complement);
        uint8_t decision0 = CNXDNConvolution_at_least(m0, m1);
        m_newMetrics[j + 0U] = decision0 != 0U ? m1 : m0;

        m0 = (uint16_t)(m_oldMetrics[i] + complement);
        m1 = (uint16_t)(m_oldMetrics[i + CNXDNConvolution_NUM_OF_STATES_D2] + metric);
        uint8_t decision1 = CNXDNConvolution_at_least(m0, m1);
        m_newMetrics[j + 1U] = decision1 != 0U ? m1 : m0;

        *m_dp |= ((uint64_t)(decision1) << (j + 1U)) | ((uint64_t)(decision0) << (j + 0U));
    }

    ++m_dp;

    uint16_t* tmp = m_oldMetrics;
    m_oldMetrics = m_newMetrics;
    m_newMetrics = tmp;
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

    m_oldMetrics = m_metrics1;
    m_newMetrics = m_metrics2;
    m_dp = m_decisions;
}

_Static_assert(sizeof(CNXDNConvolution_costs) == sizeof(m_metrics1), "the saved costs hold every state's path cost");

void
CNXDNConvolution_save(CNXDNConvolution_costs* out) {
    if (out != NULL) {
        DSD_MEMCPY(out->metrics, m_metrics1, sizeof(out->metrics));
    }
}

void
CNXDNConvolution_restore(const CNXDNConvolution_costs* saved) {
    if (saved != NULL) {
        DSD_MEMCPY(m_metrics1, saved->metrics, sizeof(m_metrics1));
    }
}

void
CNXDNConvolution_init(void) {
    DSD_MEMSET(m_metrics1, 0x0, sizeof(m_metrics1));
    DSD_MEMSET(m_metrics2, 0x0, sizeof(m_metrics2));
    DSD_MEMSET(m_decisions, 0x0, sizeof(m_decisions));
}

/*
 * Soft-decision variant of CNXDNConvolution_decode.
 * s0, s1: observed values in 0..2 as in the hard version (a value above 2 reads as 2)
 * r0, r1: reliability weights (0..255, higher = more confident; 0 for a punctured position)
 *
 * Each branch costs its own weighted distance from the observation: with d = |sent - observed| per bit, a branch
 * costs d0 * r0 + d1 * r1 and its complement (2 - d0) * r0 + (2 - d1) * r1, in exact integers. A zero weight leaves
 * both branches the same cost, and at equal weights a decode from a fresh decoder decides as the hard one does. Ties
 * go to the upper predecessor (decision 1), as in the hard version. A branch and its complement together cost
 * 2 * (r0 + r1), so B = 2 * (255 + 255) = 1020 and 5 * B = 5100 (path costs: above CNXDNConvolution_decode()).
 */
void
CNXDNConvolution_decode_soft(uint8_t s0, uint8_t s1, uint8_t r0, uint8_t r1) {
    /* What sending 0 (index 0) or 2 (index 1) costs at each position: every bit of a branch is its complement's
       opposite, so their distances add up to 2 per position. */
    const uint32_t o0 = CNXDNConvolution_in_range(s0);
    const uint32_t o1 = CNXDNConvolution_in_range(s1);
    const uint16_t sent0[2] = {(uint16_t)(o0 * r0), (uint16_t)((2U - o0) * r0)};
    const uint16_t sent1[2] = {(uint16_t)(o1 * r1), (uint16_t)((2U - o1) * r1)};
    const uint16_t both = (uint16_t)((2U * (uint32_t)r0) + (2U * (uint32_t)r1));

    *m_dp = 0U;

    for (uint8_t i = 0U; i < CNXDNConvolution_NUM_OF_STATES_D2; i++) {
        uint8_t j = i * 2U;

        const uint16_t branch =
            (uint16_t)(sent0[CNXDNConvolution_BRANCH_TABLE1[i] >> 1U] + sent1[CNXDNConvolution_BRANCH_TABLE2[i] >> 1U]);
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
