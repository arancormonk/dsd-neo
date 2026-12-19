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
#include "dsd-neo/core/safe_api.h"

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

/*
 * Retained path costs, one bank per protocol. NXDN's decodes (CNXDNConvolution_start()) and M17's
 * (CNXDNConvolution_start_m17()) each start from the costs the previous decode of their own protocol left, so neither
 * protocol's decodes carry into the other's. A bank's steps alternate between its two arrays; latest says which one
 * holds its last decode's final costs. For the bank in use that is m_oldMetrics, written back at the next start().
 */
typedef struct {
    uint16_t metrics[2][16];
    uint8_t latest;
} CNXDNConvolution_bank;

enum { CNXDNConvolution_BANK_NXDN = 0, CNXDNConvolution_BANK_M17 = 1 };

static CNXDNConvolution_bank m_banks[2];
static CNXDNConvolution_bank* m_bank = NULL; /* the bank the steps since the last start work on */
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
 * One scale. A hard step charges what a soft step charges at full weight (r0 = r1 = 255): a branch costs 0, 255, 510,
 * 765 or 1020, and costs a decode leaves mean the same to the next one whichever step left them. From
 * CNXDNConvolution_init() a hard-only decode's costs are exactly 255 times those of a hard step that charges plain
 * distances (0..4, the step this replaced): both start at zero and each step adds 255 times the other's branch.
 * Multiplying every compared value by 255 changes no comparison and no tie, so a hard-only decode decides as the
 * plain-distance step did for as long as that step's costs had not wrapped past 16 bits.
 *
 * Bound. A branch and its complement together cost 2 * (r0 + r1), so no branch costs more than B = 1020, hard or soft.
 * No path cost ever decreases, and every state can be reached from every state in four steps (the code's memory). So
 * after any step every cost lies between the best cost of four steps earlier (or the all-zero costs of
 * CNXDNConvolution_init(), if fewer steps have passed) and that best cost plus the four steps' branch costs: the costs
 * never spread by more than 4 * B. The two candidates a step compares differ by at most that spread plus one branch,
 * 5 * B = 5100, under 32768. This holds along the chain of steps each cost vector was computed by, whatever start(),
 * save and restore did in between, with hard and soft steps mixed.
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

/* The array that holds the latest costs of bank @p id. */
static uint16_t*
CNXDNConvolution_latest(unsigned int id) {
    if (&m_banks[id] == m_bank && m_oldMetrics != NULL) {
        return m_oldMetrics;
    }
    return m_banks[id].metrics[m_banks[id].latest];
}

/*
 * A decode starts from the final costs of the previous decode in @p bank, whatever its step count. (Before the banks,
 * start() always took the first array, which after an odd number of steps held the costs of the second-to-last step.)
 * Fresh costs per decode are a separate change.
 */
static void
CNXDNConvolution_start_bank(CNXDNConvolution_bank* bank) {
    if (m_bank != NULL && m_oldMetrics != NULL) {
        m_bank->latest = m_oldMetrics == m_bank->metrics[1] ? 1U : 0U;
    }
    m_bank = bank;
    m_oldMetrics = bank->metrics[bank->latest];
    m_newMetrics = bank->metrics[bank->latest ^ 1U];
    m_dp = m_decisions;
}

void
CNXDNConvolution_start(void) {
    CNXDNConvolution_start_bank(&m_banks[CNXDNConvolution_BANK_NXDN]);
}

void
CNXDNConvolution_start_m17(void) {
    CNXDNConvolution_start_bank(&m_banks[CNXDNConvolution_BANK_M17]);
}

_Static_assert(sizeof(CNXDNConvolution_costs) == sizeof(m_banks[0].metrics[0]),
               "the saved costs hold every state's path cost");

void
CNXDNConvolution_save(CNXDNConvolution_costs* out) {
    if (out != NULL) {
        DSD_MEMCPY(out->metrics, CNXDNConvolution_latest(CNXDNConvolution_BANK_NXDN), sizeof(out->metrics));
    }
}

void
CNXDNConvolution_restore(const CNXDNConvolution_costs* saved) {
    if (saved != NULL) {
        DSD_MEMCPY(CNXDNConvolution_latest(CNXDNConvolution_BANK_NXDN), saved->metrics, sizeof(saved->metrics));
    }
}

void
CNXDNConvolution_init(void) {
    DSD_MEMSET(m_banks, 0x0, sizeof(m_banks));
    DSD_MEMSET(m_decisions, 0x0, sizeof(m_decisions));
    m_bank = NULL;
    m_oldMetrics = NULL;
    m_newMetrics = NULL;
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
