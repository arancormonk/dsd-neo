// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief App-control command dispatch registry and handler signature.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_COMMAND_DISPATCH_H_
#define DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_COMMAND_DISPATCH_H_

#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/rr_import_apply.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Preserve the original 16 KiB capacity for other payloads, and grow only to the
 * exact size of a larger structured payload. Every byte is repeated in 128 slots. */
enum {
    DSD_APP_CMD_STRUCT_DATA_MAX = sizeof(dsd_app_config_load_payload) > sizeof(dsd_app_rr_apply_payload)
        ? sizeof(dsd_app_config_load_payload)
        : sizeof(dsd_app_rr_apply_payload),
    DSD_APP_CMD_DISPATCH_DATA_MAX = DSD_APP_CMD_STRUCT_DATA_MAX > 16384 ? DSD_APP_CMD_STRUCT_DATA_MAX : 16384
};

/**
 * @brief Internal command payload envelope consumed by app-control dispatchers.
 */
struct dsd_app_command {
    size_t n;
    int id;
    uint8_t payload_truncated;
    dsd_managed_command* files; /**< the managed files it names, let go once it ran or never will; NULL: none */
    uint8_t data[DSD_APP_CMD_DISPATCH_DATA_MAX];
};

/** Common handler signature for UI command actions. */
typedef int (*dsd_app_command_handler)(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* cmd);

/** Registry entry mapping command id -> handler function. */
struct dsd_app_command_reg {
    int id;
    dsd_app_command_handler fn;
};

/** Per-domain registries (terminated with `{0, NULL}`). */
extern const struct dsd_app_command_reg dsd_app_actions_signal_search[];
extern const struct dsd_app_command_reg dsd_app_actions_audio[];
extern const struct dsd_app_command_reg dsd_app_actions_radio[];
extern const struct dsd_app_command_reg dsd_app_actions_trunk[];
extern const struct dsd_app_command_reg dsd_app_actions_logging[];

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_COMMAND_DISPATCH_H_ */
