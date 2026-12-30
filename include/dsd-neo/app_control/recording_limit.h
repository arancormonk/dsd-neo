// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Which call recordings go when they take more than their storage limit: the one rule for every program that
 * applies it, so that two programs choose the same ones.
 *
 * The oldest go first, those of one second in the byte order of their paths, until 95% of the limit is left. What stays
 * counts; when it takes more than those 95% by itself, nothing goes for its sake and the others are held to the limit
 * on their own.
 *
 * The rule reads no file and no clock. A caller lists what counts, asks dsd_app_recording_limit_begin() for the order,
 * and walks it while dsd_app_recording_limit_next() says so, with a dsd_app_recording_limit_note() after each:
 *
 *     going = dsd_app_recording_limit_begin(&walk, limit, list, count, now, path_order, user);
 *     for (i = 0; i < going && dsd_app_recording_limit_next(&walk); i++) {
 *         outcome = ... look at list[i] again, remove it ...;
 *         dsd_app_recording_limit_note(&walk, &list[i], outcome, found);
 *     }
 *
 * What a player, an export or an upload holds for a while stays as well while it does, and the walk is worth trying again
 * once it is let go (dsd_app_recording_limit_retry()). One that is held only since the list was made turns out
 * DSD_APP_LIMIT_HELD.
 *
 * What only the caller can see stays its part. Before each removal it asks again what has to stay, and removes nothing
 * while it cannot tell. When that changed, or storage that was counted is away, it makes a new list and begins again:
 * the walk is no longer right, since what stays can have become more than the 95%.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_RECORDING_LIMIT_H_
#define DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_RECORDING_LIMIT_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief A recording that counts: one that can be looked at, on storage that is there. Times are seconds since the
 *  Unix epoch. A size below 0 counts as 0, and sums end at the largest number there is. */
typedef struct {
    int64_t bytes;
    int64_t start;     /**< when it began; for one that was never finished, its file's time */
    int64_t written;   /**< when its file was last written; read only with @c elsewhere */
    uint32_t id;       /**< the caller's number for it, which comes back with it and names it to the path order */
    uint8_t stays;     /**< 1 = never goes: a saved system or a session plays it, or it is still being written */
    uint8_t held;      /**< 1 = the player, an export or an upload holds it now: it stays until it is let go */
    uint8_t elsewhere; /**< 1 = another program holds its folder: it stays until it is an hour old by @c written */
} dsd_app_limit_recording;

/** @brief What a removal came to. */
typedef enum {
    DSD_APP_LIMIT_REMOVED = 0,
    DSD_APP_LIMIT_GONE,          /**< nothing was at its name any more */
    DSD_APP_LIMIT_NOT_RECORDING, /**< a link or something else that is no file is at its name, and was left */
    DSD_APP_LIMIT_UNREADABLE,    /**< its name could not be looked at: left, and it does not count now */
    DSD_APP_LIMIT_CHANGED,       /**< another file is at its name: left, and it counts with the size that was found */
    DSD_APP_LIMIT_HELD,          /**< the player, an export or an upload holds it: left, and it counts */
    DSD_APP_LIMIT_FAILED,        /**< the removal was refused: left, and it counts */
} dsd_app_limit_outcome;

/** @brief Where a walk stands. */
typedef struct {
    int64_t usage;  /**< what counts now, without what stays when that is over @c target by itself (@c aside) */
    int64_t target; /**< what the usage comes down to */
    int64_t limit;  /**< as it was given */
    int64_t others; /**< what may go and is still there */
    int64_t kept;   /**< what stays, and what was held */
    uint8_t held;   /**< 1 = a recording was held */
    uint8_t aside;  /**< 1 = @c kept is not in @c usage */
    uint8_t done;   /**< 1 = nothing goes any more */
} dsd_app_limit_walk;

/**
 * @brief The order of the paths of the recordings @p a and @p b, negative when the one of @p a comes first: strcmp() of
 * the absolute paths in UTF-8 (elsewhere than on Windows, in the bytes the file system has), with '/' between the parts
 * on every system. Asked only for two of one second.
 */
typedef int (*dsd_app_limit_path_order_fn)(void* user, uint32_t a, uint32_t b);

/** @brief Whether @p usage bytes are more than @p limit; never for a @p limit of 0 or less, which is none. */
int dsd_app_recording_limit_exceeded(int64_t limit, int64_t usage);

/**
 * @brief Begin a walk at @p now over the @p count recordings of @p list, which holds all that count, those that stay
 * included.
 * @return How many may go: they are at the front of @p list then, in their order. 0 when the limit is kept.
 */
size_t dsd_app_recording_limit_begin(dsd_app_limit_walk* walk, int64_t limit, dsd_app_limit_recording* list,
                                     size_t count, int64_t now, dsd_app_limit_path_order_fn path_order, void* user);

/** @brief Whether the next recording of the order goes. */
int dsd_app_recording_limit_next(const dsd_app_limit_walk* walk);

/** @brief Take note that removing @p recording came to @p outcome; @p found is the size of the file that was found for
 *  DSD_APP_LIMIT_CHANGED, or negative when it is not known. */
void dsd_app_recording_limit_note(dsd_app_limit_walk* walk, const dsd_app_limit_recording* recording,
                                  dsd_app_limit_outcome outcome, int64_t found);

/** @brief Whether the walk ended with more than its target there and a recording held: worth trying again once it is let
 *  go. */
int dsd_app_recording_limit_retry(const dsd_app_limit_walk* walk);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_RECORDING_LIMIT_H_ */
