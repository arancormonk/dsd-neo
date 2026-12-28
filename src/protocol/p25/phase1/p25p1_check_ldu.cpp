// SPDX-License-Identifier: ISC
#include <dsd-neo/fec/ReedSolomon.hpp>
#include <dsd-neo/protocol/p25/p25p1_check_ldu.h>
#include <dsd-neo/protocol/p25/p25p1_soft.h>
#include <stddef.h>
#include <stdint.h>
#include "dsd-neo/core/safe_api.h"

namespace {

const DSDReedSolomon_24_12_13&
reed_solomon_24_12_13_instance(void) {
    static const DSDReedSolomon_24_12_13 codec;
    return codec;
}

const DSDReedSolomon_24_16_9&
reed_solomon_24_16_9_instance(void) {
    static const DSDReedSolomon_24_16_9 codec;
    return codec;
}

} // namespace

int
check_and_fix_reedsolomon_24_12_13(char* data, const char* parity) {
    return reed_solomon_24_12_13_instance().decode(data, parity);
}

int
check_and_fix_reedsolomon_24_12_13_soft(char* data, const char* parity, const int* erasures, int n_erasures) {
    return reed_solomon_24_12_13_instance().decode_soft(data, parity, erasures, n_erasures);
}

int
check_and_fix_reedsolomon_24_16_9(char* data, const char* parity) {
    return reed_solomon_24_16_9_instance().decode(data, parity);
}

int
check_and_fix_reedsolomon_24_16_9_soft(char* data, const char* parity, const int* erasures, int n_erasures) {
    return reed_solomon_24_16_9_instance().decode_soft(data, parity, erasures, n_erasures);
}

int
p25p1_rs_24_16_9_soft_reliability(char* data, const char* parity, const uint8_t* data_reliab,
                                  const uint8_t* parity_reliab) {
    if (data == NULL || parity == NULL || data_reliab == NULL || parity_reliab == NULL) {
        return 1;
    }

    int erasures[P25P1_LDU2_ES_MAX_SOFT_ERASURES];
    int n_ranked = p25p1_build_rs_ranked_erasures(data_reliab, 16, parity_reliab, 8, P25P1_LDU2_ES_MAX_SOFT_ERASURES,
                                                  erasures, P25P1_LDU2_ES_MAX_SOFT_ERASURES);
    char original_data[16 * 6];
    DSD_MEMCPY(original_data, data, sizeof(original_data));

    for (int n = 1; n <= n_ranked; n++) {
        char candidate_data[16 * 6];
        DSD_MEMCPY(candidate_data, original_data, sizeof(candidate_data));
        if (check_and_fix_reedsolomon_24_16_9_soft(candidate_data, parity, erasures, n) == 0) {
            DSD_MEMCPY(data, candidate_data, sizeof(candidate_data));
            return 0;
        }
    }
    return 1;
}
