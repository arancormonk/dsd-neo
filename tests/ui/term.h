// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The terminfo calls ncurses_init.c makes, for the test's fake curses (curses.h beside this file). */
#ifndef DSD_NEO_TESTS_UI_TERM_H
#define DSD_NEO_TESTS_UI_TERM_H

typedef struct term TERMINAL;

extern TERMINAL* cur_term;
int setupterm(const char* term, int filedes, int* errret);
int del_curterm(TERMINAL* oterm);

#endif /* DSD_NEO_TESTS_UI_TERM_H */
