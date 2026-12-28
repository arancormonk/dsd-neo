// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The window's end of the pipe to the dsd-neo that started it (apps/dsd-gui/launch_word.h).
 */

#include <QByteArray>
#include <QString>
#include <QtLogging>
#include <array>
#include <signal.h>
#include <sys/types.h>
#include <unistd.h>

#include "launch_word.h"

namespace {

int g_failures = 0;

void
check(const char* label, bool cond) {
    if (!cond) {
        qWarning("FAIL: %s", label);
        g_failures++;
    }
}

/* The program's arguments with @p option among them. */
struct Arguments {
    explicit Arguments(const QByteArray& text) : option(text) {}

    QByteArray option;
    std::array<const char*, 2> argv = {"dsd-neo-gui", option.constData()};
};

QByteArray
handed(int fd) {
    return QByteArrayLiteral("--launched=") + QByteArray::number(fd);
}

/* All that is said before the other end closes. */
QByteArray
heard(int fd) {
    std::array<char, 64> said = {};
    const ssize_t length = read(fd, said.data(), said.size());
    return length > 0 ? QByteArray(said.data(), length) : QByteArray();
}

void
test_a_word_is_heard() {
    std::array<int, 2> ends = {-1, -1};
    check("heard: a pipe", pipe(ends.data()) == 0);
    const Arguments arguments(handed(ends[1]));
    dsd_gui::LaunchWord word(2, arguments.argv.data());
    check("heard: awaited", word.awaited());
    check("heard: said", word.open() && heard(ends[0]) == "open\n");
    check("heard: once, and the pipe is closed", !word.awaited() && heard(ends[0]).isEmpty());
    check("heard: a second word is nobody's, and no failure", word.say("raised"));
    (void)close(ends[0]);
}

/* With nobody to hear it the start is not the window's: dsd-neo can go on in its terminal. */
void
test_nobody_hears_it() {
    std::array<int, 2> ends = {-1, -1};
    check("unheard: a pipe", pipe(ends.data()) == 0);
    const Arguments arguments(handed(ends[1]));
    dsd_gui::LaunchWord word(2, arguments.argv.data());
    (void)close(ends[0]);
    check("unheard: no start", word.awaited() && !word.open());
}

void
test_started_by_itself() {
    dsd_gui::LaunchWord none(1, Arguments(QByteArray()).argv.data());
    check("by itself: nothing is awaited, and it opens", !none.awaited() && none.open());
    for (const char* wrong : {"--launched=", "--launched=x", "--launched=2", "--launched=99999", "--launched=4,5"}) {
        const Arguments arguments{QByteArray(wrong)};
        check(wrong, !dsd_gui::LaunchWord(2, arguments.argv.data()).awaited());
    }
}

void
test_platforms() {
    check("platforms", dsd_gui::shows_windows(QStringLiteral("wayland"))
                           && dsd_gui::shows_windows(QStringLiteral("xcb"))
                           && !dsd_gui::shows_windows(QStringLiteral("offscreen"))
                           && !dsd_gui::shows_windows(QStringLiteral("minimal")));
}

} // namespace

int
main() {
    (void)signal(SIGPIPE, SIG_IGN); // as main() of the window does
    test_a_word_is_heard();
    test_nobody_hears_it();
    test_started_by_itself();
    test_platforms();
    if (g_failures == 0) {
        qInfo("GUI_LAUNCH_WORD: all passed");
    }
    return g_failures == 0 ? 0 : 1;
}
