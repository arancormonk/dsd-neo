// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The Vertex key->keystream map dsd_import.c builds before it touches the state.
 *
 * Module-private: dsd_import.c parses a whole Vertex mapping file into this heap buffer and wipes all of it on every
 * exit. The CSV import test includes it to check that each wipe covers the whole buffer, which the compiler cannot
 * tell from the pointer alone.
 */

#ifndef DSD_NEO_SRC_CORE_FILE_VERTEX_MAP_INTERNAL_H_
#define DSD_NEO_SRC_CORE_FILE_VERTEX_MAP_INTERNAL_H_

#include <dsd-neo/core/state.h>
#include <stdint.h>

typedef struct {
    unsigned long long key[DSD_VERTEX_KS_MAP_MAX];
    uint8_t bits[DSD_VERTEX_KS_MAP_MAX][882];
    int mod[DSD_VERTEX_KS_MAP_MAX];
    int frame_mode[DSD_VERTEX_KS_MAP_MAX];
    int frame_off[DSD_VERTEX_KS_MAP_MAX];
    int frame_step[DSD_VERTEX_KS_MAP_MAX];
    int count;
} vertex_map_tmp_t;

#endif /* DSD_NEO_SRC_CORE_FILE_VERTEX_MAP_INTERNAL_H_ */
