// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

// LLVM 22/GCC 16 misclassifies these runtime test oracles as compile-time assertions.
// NOLINTBEGIN(cert-dcl03-c,misc-static-assert)

#define DSD_NEO_TEST_HOOKS 1

#include <cassert>
#include <cstdarg>
#include <cstring>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/rt_sched.h>
#include <errno.h>

const char* dsd_neo_rt_sched_test_role_or_default(const char* role);
int dsd_neo_rt_sched_test_resolve_role_rt_priority(const dsdneoRuntimeConfig* cfg, const char* role);
int dsd_neo_rt_sched_test_resolve_role_cpu_affinity(const dsdneoRuntimeConfig* cfg, const char* role);

static dsdneoRuntimeConfig g_config;
static const dsdneoRuntimeConfig* g_config_ptr = &g_config;
static int g_config_init_calls = 0;
static int g_rt_calls = 0;
static int g_affinity_calls = 0;
static int g_last_priority = -1;
static int g_last_cpu = -1;
static int g_rt_rc = 0;
static int g_affinity_rc = 0;
static int g_rt_errno = EPERM;
static int g_affinity_errno = EINVAL;
static int g_log_counts[4];
static char g_warn_text[512];

extern "C" const dsdneoRuntimeConfig*
dsd_neo_get_config(void) {
    return g_config_ptr;
}

extern "C" void
dsd_neo_config_init(void) {
    ++g_config_init_calls;
}

extern "C" int
dsd_thread_set_realtime_priority(int priority) {
    ++g_rt_calls;
    g_last_priority = priority;
    errno = g_rt_errno;
    return g_rt_rc;
}

extern "C" int
dsd_thread_set_affinity(int cpu_index) {
    ++g_affinity_calls;
    g_last_cpu = cpu_index;
    errno = g_affinity_errno;
    return g_affinity_rc;
}

extern "C" void
dsd_neo_log_write(dsd_neo_log_level_t level, const char* format, ...) {
    assert(format != nullptr);
    if (level >= LOG_LEVEL_ERROR && level <= LOG_LEVEL_DEBUG) {
        ++g_log_counts[level];
    }
    va_list ap;
    va_start(ap, format);
    if (level == LOG_LEVEL_WARN) {
        const size_t used = strlen(g_warn_text);
        DSD_VSNPRINTF(g_warn_text + used, sizeof(g_warn_text) - used, format, ap);
    }
    va_end(ap);
}

static void
reset_state(void) {
    DSD_MEMSET(&g_config, 0, sizeof(g_config));
    g_config_ptr = &g_config;
    g_config_init_calls = 0;
    g_rt_calls = 0;
    g_affinity_calls = 0;
    g_last_priority = -1;
    g_last_cpu = -1;
    g_rt_rc = 0;
    g_affinity_rc = 0;
    g_rt_errno = EPERM;
    g_affinity_errno = EINVAL;
    DSD_MEMSET(g_log_counts, 0, sizeof(g_log_counts));
    DSD_MEMSET(g_warn_text, 0, sizeof(g_warn_text));
}

static void
enable_config(void) {
    g_config.rt_sched_enable = 1;
    g_config.rt_prio_usb_is_set = 1;
    g_config.rt_prio_usb = 80;
    g_config.rt_prio_dongle_is_set = 1;
    g_config.rt_prio_dongle = 81;
    g_config.rt_prio_demod_is_set = 1;
    g_config.rt_prio_demod = 82;
    g_config.cpu_usb_is_set = 1;
    g_config.cpu_usb = 1;
    g_config.cpu_dongle_is_set = 1;
    g_config.cpu_dongle = 2;
    g_config.cpu_demod_is_set = 1;
    g_config.cpu_demod = 3;
}

static void
test_role_resolvers(void) {
    reset_state();
    enable_config();

    assert(strcmp(dsd_neo_rt_sched_test_role_or_default("USB"), "USB") == 0);
    assert(strcmp(dsd_neo_rt_sched_test_role_or_default(nullptr), "RT") == 0);
    assert(dsd_neo_rt_sched_test_resolve_role_rt_priority(nullptr, "USB") == 0);
    assert(dsd_neo_rt_sched_test_resolve_role_rt_priority(&g_config, nullptr) == 0);
    assert(dsd_neo_rt_sched_test_resolve_role_rt_priority(&g_config, "USB") == 80);
    assert(dsd_neo_rt_sched_test_resolve_role_rt_priority(&g_config, "DONGLE") == 81);
    assert(dsd_neo_rt_sched_test_resolve_role_rt_priority(&g_config, "DEMOD") == 82);
    assert(dsd_neo_rt_sched_test_resolve_role_rt_priority(&g_config, "OTHER") == 0);

    assert(dsd_neo_rt_sched_test_resolve_role_cpu_affinity(nullptr, "USB") == -1);
    assert(dsd_neo_rt_sched_test_resolve_role_cpu_affinity(&g_config, nullptr) == -1);
    assert(dsd_neo_rt_sched_test_resolve_role_cpu_affinity(&g_config, "USB") == 1);
    assert(dsd_neo_rt_sched_test_resolve_role_cpu_affinity(&g_config, "DONGLE") == 2);
    assert(dsd_neo_rt_sched_test_resolve_role_cpu_affinity(&g_config, "DEMOD") == 3);
    assert(dsd_neo_rt_sched_test_resolve_role_cpu_affinity(&g_config, "OTHER") == -1);
}

static void
test_disabled_and_missing_config_paths(void) {
    reset_state();
    g_config_ptr = nullptr;
    maybe_set_thread_realtime_and_affinity("USB");
    assert(g_config_init_calls == 1);
    assert(g_rt_calls == 0);
    assert(g_affinity_calls == 0);

    reset_state();
    maybe_set_thread_realtime_and_affinity("USB");
    assert(g_config_init_calls == 0);
    assert(g_rt_calls == 0);
    assert(g_affinity_calls == 0);
}

static void
test_public_call_success_and_failure_paths(void) {
    reset_state();
    enable_config();
    maybe_set_thread_realtime_and_affinity("USB");
    assert(g_rt_calls == 1);
    assert(g_last_priority == 80);
    assert(g_affinity_calls == 1);
    assert(g_last_cpu == 1);
    assert(g_log_counts[LOG_LEVEL_INFO] == 2);

    reset_state();
    enable_config();
    g_rt_rc = EINVAL;
    g_affinity_rc = EPERM;
    maybe_set_thread_realtime_and_affinity("DONGLE");
    assert(g_rt_calls == 1);
    assert(g_last_priority == 81);
    assert(g_affinity_calls == 1);
    assert(g_last_cpu == 2);
    assert(g_log_counts[LOG_LEVEL_WARN] == 2);
    /* Each warning names the code its wrapper returned, not the unrelated value the stubs leave in errno. */
    char expected[128];
    DSD_SNPRINTF(expected, sizeof(expected), "elevated privileges). errno=%d (", EINVAL);
    assert(strstr(g_warn_text, expected) != nullptr);
    DSD_SNPRINTF(expected, sizeof(expected), "to CPU 2. errno=%d (", EPERM);
    assert(strstr(g_warn_text, expected) != nullptr);

    reset_state();
    enable_config();
    g_config.cpu_demod_is_set = 0;
    maybe_set_thread_realtime_and_affinity("DEMOD");
    assert(g_rt_calls == 1);
    assert(g_last_priority == 82);
    assert(g_affinity_calls == 0);

    reset_state();
    enable_config();
    maybe_set_thread_realtime_and_affinity(nullptr);
    assert(g_rt_calls == 1);
    assert(g_last_priority == 0);
    assert(g_affinity_calls == 0);
}

/* The USB reader's sequence: its DONGLE role, then only what the USB role configures on top. */
static void
apply_reader_roles(void) {
    maybe_set_thread_realtime_and_affinity("DONGLE");
    maybe_apply_thread_role_overrides("USB");
}

/* Realtime on, with the DONGLE role set (@p dongle) and the USB role set (@p usb), nothing else. */
static void
reader_role_config(int dongle, int usb) {
    reset_state();
    g_config.rt_sched_enable = 1;
    g_config.rt_prio_dongle_is_set = dongle;
    g_config.rt_prio_dongle = dongle ? 81 : 0;
    g_config.cpu_dongle_is_set = dongle;
    g_config.cpu_dongle = dongle ? 2 : 0;
    g_config.rt_prio_usb_is_set = usb;
    g_config.rt_prio_usb = usb ? 80 : 0;
    g_config.cpu_usb_is_set = usb;
    g_config.cpu_usb = usb ? 1 : 0;
}

/* #963 B7: the USB role, applied on the reader thread after DONGLE, changes only what it configures. */
static void
test_usb_role_overrides_only_its_configured_parts(void) {
    /* DONGLE only: the USB role leaves the DONGLE priority and CPU in place. */
    reader_role_config(1, 0);
    apply_reader_roles();
    assert(g_rt_calls == 1 && g_last_priority == 81);
    assert(g_affinity_calls == 1 && g_last_cpu == 2);

    /* USB only: DONGLE takes the default priority and no CPU, then USB sets both. */
    reader_role_config(0, 1);
    apply_reader_roles();
    assert(g_rt_calls == 2 && g_last_priority == 80);
    assert(g_affinity_calls == 1 && g_last_cpu == 1);

    /* Both: USB's settings land last. */
    reader_role_config(1, 1);
    apply_reader_roles();
    assert(g_rt_calls == 2 && g_last_priority == 80);
    assert(g_affinity_calls == 2 && g_last_cpu == 1);

    /* The priority alone, or the CPU alone, is applied alone. */
    reader_role_config(1, 0);
    g_config.rt_prio_usb_is_set = 1;
    g_config.rt_prio_usb = 70;
    apply_reader_roles();
    assert(g_rt_calls == 2 && g_last_priority == 70);
    assert(g_affinity_calls == 1 && g_last_cpu == 2);
    reader_role_config(1, 0);
    g_config.cpu_usb_is_set = 1;
    g_config.cpu_usb = 5;
    apply_reader_roles();
    assert(g_rt_calls == 1 && g_last_priority == 81);
    assert(g_affinity_calls == 2 && g_last_cpu == 5);

    /* Realtime off, or no role: nothing. */
    reader_role_config(1, 1);
    g_config.rt_sched_enable = 0;
    maybe_apply_thread_role_overrides("USB");
    assert(g_rt_calls == 0 && g_affinity_calls == 0);
    reader_role_config(1, 1);
    maybe_apply_thread_role_overrides(nullptr);
    assert(g_rt_calls == 0 && g_affinity_calls == 0);
    /* A missing config is initialised first, as for the full role. */
    reset_state();
    g_config_ptr = nullptr;
    maybe_apply_thread_role_overrides("USB");
    assert(g_config_init_calls == 1 && g_rt_calls == 0);
}

int
main(void) {
    test_role_resolvers();
    test_disabled_and_missing_config_paths();
    test_public_call_success_and_failure_paths();
    test_usb_role_overrides_only_its_configured_parts();
    return 0;
}

// NOLINTEND(cert-dcl03-c,misc-static-assert)
