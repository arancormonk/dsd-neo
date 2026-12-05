// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The app teardown's wait for the session to give up its USB receiver (android/teardown_receiver.{h,cpp}, issue #979).
 *
 * The wait runs on a scripted clock that only its own sleeps and looks advance (a sleep by what was asked plus an
 * oversleep the case sets, a look by the time the case says a look takes), so no case depends on a real clock or a
 * thread: it returns at once when nothing is owned, returns when the session lets go, never asks for a sleep past its
 * deadline, looks once more after the deadline was read, and reports the time that had passed and what that last look
 * found. The two record texts checked here are the ones
 * UI_QT_DIAGNOSTICS_LOG runs through the log's redaction; keep the two tests in step.
 *
 * The ownership test is the production one. Built with the radio pipeline's definition (ANDROID_TEARDOWN_RECEIVER) the
 * io layer's two descriptor queries are stood in for here, so each backend can hold a descriptor alone; built without
 * it (ANDROID_TEARDOWN_RECEIVER_NO_RADIO) no descriptor can be held and only the run record counts.
 */

#include "teardown_receiver.h"

#include <cstdint>
#include <cstdio>
#include <dsd-neo/core/safe_api.h>
#include <string>
#include <vector>

#include "run_status.h"

using dsd_android::ReceiverOwner;
using dsd_android::ReceiverWait;
using dsd_android::ReceiverWaitHooks;
using dsd_android::ReceiverWaitResult;

#ifdef USE_RADIO
#include <dsd-neo/io/rtl_device.h>

/* The io layer's two descriptor queries, which this executable does not link. */
static int g_rtl_in_use;
static int g_airspy_in_use;

int
rtl_device_preopened_fd_in_use(void) {
    return g_rtl_in_use;
}

int
rtl_device_airspy_preopened_fd_in_use(void) {
    return g_airspy_in_use;
}
#endif

namespace {

int g_failures;

void
expect(const char* what, bool ok) {
    if (!ok) {
        g_failures++;
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
    }
}

/* The scripted world of one wait. */
struct Script {
    uint64_t now = 0;
    uint64_t release_at = UINT64_MAX; /* from this clock value on nothing is owned */
    bool held = false;                /* while owned: a descriptor is held, else only the session is pending */
    uint64_t held_until = UINT64_MAX; /* from this clock value on no descriptor is held, only the session pending */
    unsigned int oversleep = 0;       /* each sleep takes this much longer than asked */
    unsigned int look_cost = 0;       /* each look takes this long */
    int looks = 0;
    std::vector<unsigned int> sleeps; /* what each sleep asked for */
    std::vector<uint64_t> slept_at;   /* the clock when it was asked */
};

Script g_script;

/* More looks than any wait here makes (the most is a few hundred): a wait that stops advancing towards its deadline,
 * with looks that cost nothing and no sleep, would spin for ever. It fails instead, and is let go. */
constexpr int kMaxLooks = 10000;

ReceiverOwner
script_look() {
    g_script.looks++;
    if (g_script.looks > kMaxLooks) {
        if (g_script.looks == kMaxLooks + 1) {
            expect("the wait ends within its looks' bound", false);
        }
        return ReceiverOwner::None;
    }
    const bool owned = g_script.now < g_script.release_at;
    const bool held = g_script.held && g_script.now < g_script.held_until;
    g_script.now += g_script.look_cost;
    if (!owned) {
        return ReceiverOwner::None;
    }
    return held ? ReceiverOwner::Open : ReceiverOwner::Session;
}

uint64_t
script_now() {
    return g_script.now;
}

void
script_sleep(unsigned int ms) {
    g_script.sleeps.push_back(ms);
    g_script.slept_at.push_back(g_script.now);
    g_script.now += ms + g_script.oversleep;
}

const ReceiverWaitHooks kHooks{&script_look, &script_now, &script_sleep};

/* A wait that starts at clock value 7000, an odd start so no elapsed time is the clock's own value. */
ReceiverWaitResult
run_wait_slow_looks(uint64_t release_after, bool held, unsigned int oversleep, unsigned int look_cost,
                    uint64_t bound_ms, unsigned int poll_ms) {
    g_script = Script();
    g_script.now = 7000;
    g_script.release_at = release_after == UINT64_MAX ? UINT64_MAX : 7000 + release_after;
    g_script.held = held;
    g_script.oversleep = oversleep;
    g_script.look_cost = look_cost;
    return dsd_android::wait_for_receiver(kHooks, bound_ms, poll_ms);
}

ReceiverWaitResult
run_wait(uint64_t release_after, bool held, unsigned int oversleep, uint64_t bound_ms, unsigned int poll_ms) {
    return run_wait_slow_looks(release_after, held, oversleep, 0, bound_ms, poll_ms);
}

/* No sleep was asked past the deadline: each fits in what was left of the bound when it was asked. */
bool
sleeps_within(uint64_t bound_ms) {
    for (size_t i = 0; i < g_script.sleeps.size(); ++i) {
        const uint64_t elapsed = g_script.slept_at[i] - 7000;
        if (elapsed >= bound_ms || g_script.sleeps[i] > bound_ms - elapsed) {
            return false;
        }
    }
    return true;
}

void
wait_cases() {
    /* Nothing owned: one look, no sleep, no record. */
    ReceiverWaitResult r = run_wait(0, true, 0, 2000, 10);
    expect("nothing owned: not waited for", r.outcome == ReceiverWait::NotOwned && r.waited_ms == 0);
    expect("nothing owned: one look and no sleep", g_script.sleeps.empty() && g_script.looks == 1);
    expect("nothing owned: no record", dsd_android::receiver_wait_record(r).empty());

    /* Released after a few polls, each of which takes 13 ms instead of the 10 asked: the time is the clock's. */
    r = run_wait(40, true, 3, 2000, 10);
    expect("released: the outcome", r.outcome == ReceiverWait::Released);
    expect("released: after four polls of 13 ms", g_script.sleeps.size() == 4 && r.waited_ms == 52);
    expect("released: each poll asked for the interval",
           g_script.sleeps == std::vector<unsigned int>({10, 10, 10, 10}));
    expect("released: one look a round and no record",
           g_script.looks == 5 && dsd_android::receiver_wait_record(r).empty());

    /* The last sleep is cut to what is left of the bound, and the look after it is the one at the deadline: a
     * release during that last sleep is seen, not reported as a timeout. */
    r = run_wait(95, true, 0, 100, 30);
    expect("released in the last sleep: seen by the look at the deadline",
           r.outcome == ReceiverWait::Released && r.waited_ms == 100);
    expect("the last sleep is what was left of the bound",
           g_script.sleeps == std::vector<unsigned int>({30, 30, 30, 10}));

    /* Never released, a descriptor still held. */
    r = run_wait(UINT64_MAX, true, 0, 100, 30);
    expect("never released, held: the receiver is still open", r.outcome == ReceiverWait::StillOpen);
    expect("never released: stops at the bound", r.waited_ms == 100 && sleeps_within(100));
    expect("never released: one look a round, the last after the deadline was read", g_script.looks == 5);
    expect("never released, held: its record",
           dsd_android::receiver_wait_record(r) == "teardown: the USB receiver is still open after 100 ms; exiting");

    /* Never released, no descriptor held: the receiver is closed and the session's engine has not ended. */
    r = run_wait(UINT64_MAX, false, 0, 100, 30);
    expect("never released, not held: the engine has not finished", r.outcome == ReceiverWait::EngineNotFinished);
    expect("never released, not held: its record",
           dsd_android::receiver_wait_record(r)
               == "teardown: the session's engine has not finished after 100 ms; exiting");

    /* Sleeps that overrun: each takes 55 ms instead of the 30 asked, so the second ends 10 ms past the bound. The
     * wait asks for nothing more, and says how long it really was. */
    r = run_wait(UINT64_MAX, true, 25, 100, 30);
    expect("oversleeping: two sleeps, the second cut to what was left",
           g_script.sleeps == std::vector<unsigned int>({30, 30}) && sleeps_within(100));
    expect("oversleeping: the time that really passed", r.outcome == ReceiverWait::StillOpen && r.waited_ms == 110);

    /* The receiver is given up while the clock passes the deadline: a look takes 3 ms, the one started at 99 ms still
     * finds the descriptor held and ends at 102 ms, and the release comes at 100 ms. The deadline is read first and
     * the look taken after it, so this is a release; a look taken before the clock was read would be reported as a
     * receiver still open. The look at 99 ms used up the bound, so no sleep follows it: the last look comes at once. */
    r = run_wait_slow_looks(100, true, 0, 3, 100, 30);
    expect("released as the deadline passed: not a timeout", r.outcome == ReceiverWait::Released);
    expect("released as the deadline passed: no record", dsd_android::receiver_wait_record(r).empty());
    expect("released as the deadline passed: no sleep after the look that used up the bound",
           g_script.sleeps == std::vector<unsigned int>({30, 30, 30}) && r.waited_ms == 102 && sleeps_within(100));

    /* The same looks with the session never ending: a timeout, whose record says what its own last look found. */
    r = run_wait_slow_looks(UINT64_MAX, false, 0, 3, 100, 30);
    expect("slow looks, never released: the engine has not finished, the time read after the last look",
           r.outcome == ReceiverWait::EngineNotFinished && r.waited_ms == 105);
    expect("slow looks, never released: no sleep asked past the deadline",
           g_script.sleeps == std::vector<unsigned int>({30, 30, 30}) && sleeps_within(100));

    /* A look that leaves a little of the bound: 2 ms looks, the one started at 96 ms ends at 98 ms, and the sleep after
     * it is what the clock read after the look leaves, 2 ms, not the 4 ms the clock read before it would. */
    r = run_wait_slow_looks(UINT64_MAX, false, 0, 2, 100, 30);
    expect("a short remainder after a slow look: the last sleep is what the clock left after the look",
           g_script.sleeps == std::vector<unsigned int>({30, 30, 30, 2}) && sleeps_within(100));
    expect("a short remainder after a slow look: then the timeout, the time read after the last look",
           r.outcome == ReceiverWait::EngineNotFinished && r.waited_ms == 102);

    /* The descriptor is closed during the last sleep but uploads keep the session pending: the timeout's record is the
     * last look's, an engine that has not finished, not the earlier looks' open receiver. */
    g_script = Script();
    g_script.now = 7000;
    g_script.held = true;
    g_script.held_until = 7000 + 95;
    r = dsd_android::wait_for_receiver(kHooks, 100, 30);
    expect("a descriptor closed during the last sleep: the engine has not finished",
           r.outcome == ReceiverWait::EngineNotFinished && r.waited_ms == 100);

    /* An odd bound and interval: the remainder is slept exactly. */
    r = run_wait(UINT64_MAX, false, 0, 2000, 7);
    expect("an interval that does not divide the bound: the last sleep is the remainder",
           g_script.sleeps.size() == 286 && g_script.sleeps.back() == 5 && r.waited_ms == 2000 && sleeps_within(2000));

    /* The shipped bound and interval. */
    expect("the bound is two seconds, looked at every 10 ms",
           dsd_android::kReceiverReleaseWaitMs == 2000 && dsd_android::kReceiverReleasePollMs == 10);
}

/* A session's record: configured with this receiver, and still running. */
dsd_android::RunStatus
pending_session(dsd_android::ReceiverSource source) {
    dsd_android::RunStatus status;
    status.begin(7);
    status.note_configured(source);
    return status;
}

void
set_held(bool rtl, bool airspy) {
#ifdef USE_RADIO
    g_rtl_in_use = rtl ? 1 : 0;
    g_airspy_in_use = airspy ? 1 : 0;
#else
    (void)rtl;
    (void)airspy;
#endif
}

void
ownership_cases() {
    using namespace dsd_android;
#ifdef USE_RADIO
    const bool radio = true;
#else
    const bool radio = false;
#endif
    const RunStatus none;
    RunStatus finished = pending_session(kReceiverRtl);
    finished.finish(0, false, 0);

    /* What a held descriptor makes of a look: Open with the radio pipeline, and without it whatever the record says. */
    const ReceiverOwner open_else_none = radio ? ReceiverOwner::Open : ReceiverOwner::None;
    const ReceiverOwner open_else_session = radio ? ReceiverOwner::Open : ReceiverOwner::Session;

    set_held(false, false);
    expect("no descriptor held", !receiver_descriptor_held());
    expect("no session and no descriptor: nobody", local_receiver_owner(none) == ReceiverOwner::None);
    expect("a session with an RTL-SDR that has not ended",
           local_receiver_owner(pending_session(kReceiverRtl)) == ReceiverOwner::Session);
    expect("a session with an Airspy that has not ended",
           local_receiver_owner(pending_session(kReceiverAirspy)) == ReceiverOwner::Session);
    expect("a session with no local receiver owns none",
           local_receiver_owner(pending_session(kReceiverNone)) == ReceiverOwner::None);
    expect("a finished session owns none", local_receiver_owner(finished) == ReceiverOwner::None);
    RunStatus discarded = pending_session(kReceiverRtl);
    discarded.discard_configured();
    expect("a configured session given up owns none", local_receiver_owner(discarded) == ReceiverOwner::None);

    /* Each backend's descriptor alone, then both: held with the radio pipeline, never without it. A held descriptor
     * comes first, whatever the record says. */
    set_held(true, false);
    expect("the RTL-SDR's descriptor alone", receiver_descriptor_held() == radio);
    expect("a finished session whose RTL-SDR is still open", local_receiver_owner(finished) == open_else_none);
    expect("a pending session whose RTL-SDR is open",
           local_receiver_owner(pending_session(kReceiverRtl)) == open_else_session);
    set_held(false, true);
    expect("the Airspy's descriptor alone", receiver_descriptor_held() == radio);
    expect("a finished session whose Airspy is still open", local_receiver_owner(finished) == open_else_none);
    set_held(true, true);
    expect("both descriptors", receiver_descriptor_held() == radio);
    expect("no session, both descriptors", local_receiver_owner(none) == open_else_none);
    set_held(false, false);
    expect("released again", !receiver_descriptor_held() && local_receiver_owner(finished) == ReceiverOwner::None);
}

} // namespace

int
main() {
    wait_cases();
    ownership_cases();
    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "%d expectation(s) failed\n", g_failures);
        return 1;
    }
    return 0;
}
