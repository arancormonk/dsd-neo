// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Realtime scheduling and CPU affinity API.
 *
 * Declares utilities to enable SCHED_FIFO priority scheduling and optional
 * CPU pinning for critical threads, controlled via environment variables.
 */

#ifndef DSD_NEO_RT_SCHED_H
#define DSD_NEO_RT_SCHED_H

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Optionally enable realtime scheduling and set CPU affinity for the current thread.
 *
 * Controlled by environment variables. When `DSD_NEO_RT_SCHED=1`, attempts to switch
 * the calling thread to SCHED_FIFO with a priority derived from `DSD_NEO_RT_PRIO_<ROLE>`
 * if present. If `DSD_NEO_CPU_<ROLE>` is set to a valid CPU index, pins the thread
 * to that CPU.
 *
 * @param role Optional role label (e.g. "DEMOD", "DONGLE", "USB").
 */
void maybe_set_thread_realtime_and_affinity(const char* role);

/**
 * @brief Apply, on top of what the current thread already has, only the parts of @p role that are configured.
 *
 * With `DSD_NEO_RT_SCHED=1`: the priority `DSD_NEO_RT_PRIO_<ROLE>` names, when it names one, and the CPU
 * `DSD_NEO_CPU_<ROLE>` names, when it names one. An unconfigured part leaves the thread as it is, so a thread that
 * took a broader role first (the USB reader takes "DONGLE", then "USB") keeps that role's settings where this one sets
 * none. Nothing happens when realtime scheduling is off or @p role is NULL.
 *
 * @param role Role label (e.g. "USB").
 */
void maybe_apply_thread_role_overrides(const char* role);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_RT_SCHED_H */
