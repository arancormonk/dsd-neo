// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Whether a start of `dsd-neo` opens the desktop window or decodes in the terminal.
 */

#ifndef DSD_NEO_APPS_DSD_CLI_LAUNCH_RULE_H_
#define DSD_NEO_APPS_DSD_CLI_LAUNCH_RULE_H_

#ifdef __cplusplus
extern "C" {
#endif

/** What a start asks for. */
typedef enum {
    DSD_LAUNCH_TERMINAL = 0,     /**< The command line, with the arguments as given. */
    DSD_LAUNCH_WINDOW_IF_IT_CAN, /**< The window, or the command line where it cannot open. */
    DSD_LAUNCH_WINDOW_ASKED,     /**< `--frontend gui`: the window, or an error. */
} dsd_launch_choice;

/** What the choice is made from. A variable that is not set is NULL. */
typedef struct {
    int argc;
    const char* first_argument;  /**< NULL without one. */
    const char* second_argument; /**< NULL without one. */
    const char* config;          /**< DSD_NEO_CONFIG */
    const char* no_bootstrap;    /**< DSD_NEO_NO_BOOTSTRAP */
    const char* api_port;        /**< DSD_NEO_API_PORT */
} dsd_launch_facts;

/**
 * @brief The choice for a start.
 *
 * `--frontend gui` asks for the window when nothing else is on the command line; with more, the command line refuses it
 * (dsd_cli_check_values()). A start without arguments opens the window, unless one of the three variables prepared a start
 * in the terminal. Whether a window can open here is for dsd_launch_window() to say.
 */
dsd_launch_choice dsd_launch_choose(const dsd_launch_facts* facts);

/** @brief Whether DSD_NEO_NO_BOOTSTRAP forbids every question. */
int dsd_launch_forbids_questions(const dsd_launch_facts* facts);

/** @brief Whether a start in the terminal asks what to start: nothing says it, and no question is forbidden. Whether
 * there is somebody to ask is for the caller to see. */
int dsd_launch_asks(const dsd_launch_facts* facts);

/**
 * @brief Whether neither the command line @p argv nor the variables have anything that could keep a start in the terminal
 * from coming to a screen: no argument, or only --systems, --interactive-setup, -N and --frontend terminal.
 *
 * Only such a start may make the first library. Nothing else is foreseen: whatever names an input, a mode, a config or
 * the API can turn out wrong later in the start.
 */
int dsd_launch_is_plain(const dsd_launch_facts* facts, int argc, char** argv);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_APPS_DSD_CLI_LAUNCH_RULE_H_ */
