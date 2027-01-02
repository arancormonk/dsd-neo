// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Holds a whole program at a step of its start on the library, as test_gui_first_start.py asks for it.
 *
 * DSD_TEST_HAND is a port of this computer where the test listens. DSD_TEST_STOP is the step: a name of kStartSteps, or
 * "Replace:" and the end of the path that is about to get its new content. The first time the program comes there it
 * says its process id to the test, and goes on once the test has closed the connection. Without them nothing happens.
 */

#include <cstdlib>
#include <cstring>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/sockets.h>
#if !DSD_PLATFORM_WIN_NATIVE
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include <string>

#include "library_files.h"
#include "library_start_steps.h"

namespace {

using dsd_library::FileStep;
using dsd_library::StartStep;

constexpr struct {
    const char* name;
    StartStep step;
} kStartSteps[] = {{"AloneLooked", StartStep::AloneLooked}, {"Made", StartStep::Made}, {"Decided", StartStep::Decided}};

constexpr char kReplace[] = "Replace:";

char g_stop[256]; // empty once it was there

/* Who is to be ended there; only where a test does that by the number. */
long
process_id() {
#if DSD_PLATFORM_WIN_NATIVE
    return 0;
#else
    return static_cast<long>(getpid());
#endif
}

void
stop_here() {
    g_stop[0] = '\0';
    char port[16] = {};
    (void)dsd_env_copy("DSD_TEST_HAND", port, sizeof port);
    sockaddr_in at = {};
    if (dsd_socket_init() != 0
        || dsd_socket_resolve("127.0.0.1", static_cast<int>(std::strtol(port, nullptr, 10)), &at) != 0) {
        std::abort(); // the test waits for it in vain, and says so
    }
    const dsd_socket_t test = dsd_socket_create(AF_INET, SOCK_STREAM, 0);
    if (test == DSD_INVALID_SOCKET
        || dsd_socket_connect(test, reinterpret_cast<const sockaddr*>(&at), sizeof at) != 0) {
        std::abort();
    }
    const std::string process = std::to_string(process_id()) + '\n';
    (void)dsd_socket_send(test, process.c_str(), process.size(), 0);
    char byte = 0;
    while (dsd_socket_recv(test, &byte, 1, 0) > 0) {}
    (void)dsd_socket_close(test);
}

void
at_start_step(StartStep step) {
    for (const auto& known : kStartSteps) {
        if (known.step == step && std::strcmp(g_stop, known.name) == 0) {
            stop_here();
        }
    }
}

dsd_library::StepFate
at_file_step(FileStep step, const char* path) {
    const std::string asked = g_stop;
    const std::string at = path;
    if (step == FileStep::Replace && asked.rfind(kReplace, 0) == 0) {
        const std::string end = asked.substr(sizeof kReplace - 1);
        if (at.size() >= end.size() && at.compare(at.size() - end.size(), end.size(), end) == 0) {
            stop_here();
        }
    }
    return dsd_library::StepFate::Go;
}

/* Before main(), which has nothing of this. */
const struct Hand {
    Hand() noexcept {
        const std::size_t need = dsd_env_copy("DSD_TEST_STOP", g_stop, sizeof g_stop);
        if (need > 1 && need <= sizeof g_stop) {
            dsd_library::start_hook_for_test(&at_start_step);
            dsd_library::step_hook_for_test(&at_file_step);
        }
    }
} g_hand;

} // namespace
