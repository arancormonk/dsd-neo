// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/** @file
 * @brief The options that start something from the list, read before the decoder's own command line: `--systems`,
 * `--system NAME` and `--list-systems`. */

#ifndef DSD_NEO_APPS_DSD_CLI_START_OPTIONS_H_
#define DSD_NEO_APPS_DSD_CLI_START_OPTIONS_H_

#ifdef __cplusplus
extern "C" {
#endif

/** What a command line asks of the list. */
typedef enum {
    DSD_START_ASKS_NOTHING = 0, /**< None of the three: the command line is the decoder's, as it stands. */
    DSD_START_ASKS_LIST,        /**< `--systems`: the numbered list. */
    DSD_START_ASKS_ONE,         /**< `--system NAME` */
    DSD_START_ASKS_PRINT,       /**< `--list-systems` */
    DSD_START_ASKS_WRONG,       /**< One of them, and something that does not go with it: dsd_start_asked::error. */
} dsd_start_question;

typedef struct {
    dsd_start_question question;
    const char* name;   /**< of DSD_START_ASKS_ONE, in @p argv */
    const char* error;  /**< of DSD_START_ASKS_WRONG: a sentence without an argument's text */
    int host_argc;      /**< how many of @p host_argv there are */
    int names_frontend; /**< whether one of those is -N or --frontend */
} dsd_start_asked;

/**
 * @brief Read @p argv by the tables of the decoder's own parser, so that what is another option's value is none of
 * these (`-o --systems`), and nothing after a `--` is.
 *
 * `--system` takes the next argument whatever it begins with, or what follows `--system=`. Beside one of the three
 * stand only options of the program itself: -N, --frontend, -o and those of the API, and beside `--list-systems` none.
 * One without the value that it needs is refused.
 *
 * @param host_argv Room for @p argc pointers. Receives those options with their values, in their order.
 */
dsd_start_asked dsd_start_read_options(int argc, char** argv, char** host_argv);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_APPS_DSD_CLI_START_OPTIONS_H_ */
