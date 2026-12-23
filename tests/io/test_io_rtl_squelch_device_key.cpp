// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The device part of the auto squelch's floor context (issue #899 B12). In an rtl, rtltcp or Airspy spec the start
 * frequency, the squelch field and the volume set no noise, so a start that changes only those finds the floors learned
 * before; every other field (device index, endpoint, serial, gain, PPM, DSP bandwidth, bias) keeps them apart as
 * before, and any other spec (SoapySDR, an I/Q replay path, a sound device) counts whole, as it always has. An rtl
 * spec's serial counts in one form however it is spelled.
 */

#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/real_if_settings.h>
#include <memory>
#include <stdint.h>
#include <stdio.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "rtl_stream_test_support.h"

namespace {

/* FNV-1a of the whole string: the key every spec had before. */
uint32_t
whole_hash(const char* spec) {
    uint32_t h = 2166136261U;
    for (const char* c = spec; *c != '\0'; c++) {
        h = (h ^ (uint32_t)(unsigned char)*c) * 16777619U;
    }
    return h;
}

int
expect(int same, const char* a, const char* b) {
    const int got = rtl_stream_test_squelch_device_hash(a) == rtl_stream_test_squelch_device_hash(b);
    if (got != same) {
        DSD_FPRINTF(stderr, "IO_RTL_SQUELCH_DEVICE_KEY: \"%s\" and \"%s\" %s one key\n", a, b,
                    got ? "share" : "do not share");
        return 1;
    }
    return 0;
}

int
expect_whole(const char* spec) {
    if (rtl_stream_test_squelch_device_hash(spec) != whole_hash(spec)) {
        DSD_FPRINTF(stderr, "IO_RTL_SQUELCH_DEVICE_KEY: \"%s\" is not keyed whole\n", spec);
        return 1;
    }
    return 0;
}

/* Issue #947: a receiver's IF recording keys its floor by the IF, its spectrum and the channel read as well as its
   path: each picks another signal out of the same file. The same settings share a key; a recording read as I/Q keys
   by its spec alone, as before. */
int
test_real_if_key(void) {
    std::unique_ptr<dsd_opts> a(new dsd_opts());
    DSD_SNPRINTF(a->audio_in_dev, sizeof a->audio_in_dev, "%s", "iqreplay:/captures/r8600_if.wav");
    const uint32_t spec_key = rtl_stream_test_squelch_device_hash(a->audio_in_dev);
    int rc = 0;
    if (rtl_stream_test_squelch_device_key(a.get()) != spec_key) {
        DSD_FPRINTF(stderr, "IO_RTL_SQUELCH_DEVICE_KEY: an I/Q replay is not keyed by its spec alone\n");
        rc = 1;
    }
    a->iq_replay_real_if = 1U;
    dsd_real_if_settings_default(&a->real_if);
    std::unique_ptr<dsd_opts> b(new dsd_opts(*a));
    const uint32_t key = rtl_stream_test_squelch_device_key(a.get());
    rc |= key == spec_key || rtl_stream_test_squelch_device_key(b.get()) != key;
    b->real_if.lane = DSD_REAL_IF_SETTINGS_LANE_RIGHT;
    rc |= rtl_stream_test_squelch_device_key(b.get()) == key;
    *b = *a;
    b->real_if.if_hz = 11000U;
    rc |= rtl_stream_test_squelch_device_key(b.get()) == key;
    *b = *a;
    b->real_if.inverted = 1U;
    rc |= rtl_stream_test_squelch_device_key(b.get()) == key;
    if (rc != 0) {
        DSD_FPRINTF(stderr, "IO_RTL_SQUELCH_DEVICE_KEY: an IF recording's settings do not key its floor\n");
    }
    /* A live receiver opened after the replay, the IF settings still in the options, keys by its spec alone. */
    b->real_if.lane = DSD_REAL_IF_SETTINGS_LANE_RIGHT;
    DSD_SNPRINTF(b->audio_in_dev, sizeof b->audio_in_dev, "%s", "airspy:162.475M:48:0:2");
    if (rtl_stream_test_squelch_device_key(b.get()) != rtl_stream_test_squelch_device_hash(b->audio_in_dev)) {
        DSD_FPRINTF(stderr, "IO_RTL_SQUELCH_DEVICE_KEY: a live receiver is keyed by an earlier replay's IF settings\n");
        rc = 1;
    }
    return rc;
}

/* Issue #1072: a SoapySDR spec names only the device, so the settings that change its noise under the same spec key the
   floor too. Another receiver's floor leaves the SoapySDR settings still in the options out. */
int
test_soapy_settings_key(void) {
    const auto keys_apart = [](void (*change)(dsd_opts*)) {
        std::unique_ptr<dsd_opts> a(new dsd_opts());
        DSD_SNPRINTF(a->audio_in_dev, sizeof a->audio_in_dev, "%s", "soapy:driver=airspy");
        std::unique_ptr<dsd_opts> b(new dsd_opts(*a));
        change(b.get());
        const int soapy_apart =
            rtl_stream_test_squelch_device_key(a.get()) != rtl_stream_test_squelch_device_key(b.get());
        DSD_SNPRINTF(b->audio_in_dev, sizeof b->audio_in_dev, "%s", "rtl:0:851.375M:30:0:48:0:2");
        const int rtl_same =
            rtl_stream_test_squelch_device_key(b.get()) == rtl_stream_test_squelch_device_hash(b->audio_in_dev);
        return soapy_apart && rtl_same;
    };
    const int ok =
        keys_apart([](dsd_opts* o) { DSD_SNPRINTF(o->soapy_gains, sizeof o->soapy_gains, "%s", "LNA:10"); })
        && keys_apart([](dsd_opts* o) { DSD_SNPRINTF(o->soapy_antenna, sizeof o->soapy_antenna, "%s", "LNAW"); })
        && keys_apart([](dsd_opts* o) { DSD_SNPRINTF(o->soapy_settings, sizeof o->soapy_settings, "%s", "biastee=1"); })
        && keys_apart([](dsd_opts* o) { DSD_SNPRINTF(o->soapy_profile, sizeof o->soapy_profile, "%s", "rtlsdr"); })
        && keys_apart([](dsd_opts* o) { o->soapy_bandwidth_hz = 200000; });
    if (!ok) {
        DSD_FPRINTF(stderr, "IO_RTL_SQUELCH_DEVICE_KEY: a SoapySDR device's settings do not key its floor\n");
    }
    /* The device reads a profile in any case, and none as auto: one floor. */
    const auto key_of = [](const char* spec, const char* profile, const char* gains, const char* antenna) {
        std::unique_ptr<dsd_opts> o(new dsd_opts());
        DSD_SNPRINTF(o->audio_in_dev, sizeof o->audio_in_dev, "%s", spec);
        DSD_SNPRINTF(o->soapy_profile, sizeof o->soapy_profile, "%s", profile);
        DSD_SNPRINTF(o->soapy_gains, sizeof o->soapy_gains, "%s", gains);
        DSD_SNPRINTF(o->soapy_antenna, sizeof o->soapy_antenna, "%s", antenna);
        return rtl_stream_test_squelch_device_key(o.get());
    };
    const char* const dev = "soapy:driver=x";
    const int same = key_of(dev, "", "", "") == key_of(dev, "auto", "", "")
                     && key_of(dev, "", "", "") == key_of(dev, "Auto", "", "")
                     && key_of(dev, "rtlsdr", "", "") == key_of(dev, "RTLSDR", "", "");
    /* The same letters in all, cut elsewhere: at the spec's end, and between two settings. */
    const int fields = key_of("soapy:label=r", "auto", "", "") != key_of("soapy:label=", "rauto", "", "")
                       && key_of(dev, "", "LNA:1", "0") != key_of(dev, "", "LNA:10", "");
    if (!same || !fields) {
        DSD_FPRINTF(stderr, "IO_RTL_SQUELCH_DEVICE_KEY: SoapySDR settings: one profile one key %d, fields apart %d\n",
                    same, fields);
    }
    return ok && same && fields ? 0 : 1;
}

} // namespace

int
main(void) {
    int rc = 0;
    rc |= test_real_if_key();
    rc |= test_soapy_settings_key();
    /* The app's RTL-SDR spec: another start frequency, squelch field or volume trim, or none of the last two. */
    const char* rtl = "rtl:0:851.375M:30:0:48:0:2";
    rc |= expect(1, rtl, "rtl:0:162.475M:30:0:48:0:2");
    rc |= expect(1, rtl, "rtl:0:851.375M:30:0:48:noise+10:2");
    rc |= expect(1, rtl, "rtl:0:851.375M:30:0:48:auto+12:3");
    rc |= expect(1, rtl, "rtl:0:851.375M:30:0:48:-60:1");
    rc |= expect(1, rtl, "rtl:0:851.375M:30:0:48");
    rc |= expect(1, rtl, "rtl:0::30:0:48::");
    rc |= expect(1, "rtl:0:851.375M:30:0:48:0:2:bias=1", "rtl:0:160M:30:0:48:noise+10:4:bias=1");
    /* rtl_tcp: the same. */
    const char* tcp = "rtltcp:127.0.0.1:1234:851.375M:30:0:48:0:2";
    rc |= expect(1, tcp, "rtltcp:127.0.0.1:1234:852.0125M:30:0:48:noise+10:2");
    rc |= expect(1, tcp, "rtltcp:127.0.0.1:1234:154.43M:30:0:48:auto:5");
    rc |= expect(1, tcp, "rtltcp:127.0.0.1:1234:851.375M:30:0:48");
    /* Fields that set the noise, or name another receiver: apart, as before. */
    rc |= expect(0, rtl, "rtl:1:851.375M:30:0:48:0:2");
    rc |= expect(0, rtl, "rtl:0:851.375M:40:0:48:0:2");
    rc |= expect(0, rtl, "rtl:0:851.375M:30:5:48:0:2");
    rc |= expect(0, rtl, "rtl:0:851.375M:30:0:24:0:2");
    rc |= expect(0, rtl, "rtl:0:851.375M:30:0:48:0:2:bias=1");
    rc |= expect(0, rtl, "rtl::851.375M:30:0:48:0:2");
    rc |= expect(0, tcp, "rtltcp:127.0.0.1:1235:851.375M:30:0:48:0:2");
    rc |= expect(0, tcp, "rtltcp:192.168.0.2:1234:851.375M:30:0:48:0:2");
    rc |= expect(0, tcp, "rtltcp:127.0.0.1:1234:851.375M:20:0:48:0:2");
    rc |= expect(0, tcp, "rtltcp:127.0.0.1:1234:851.375M:30:0:48:0:2:bias=1");
    rc |= expect(0, tcp, "rtltcp:127.0.0.1:1234:851.375M:30:5:48:0:2");
    rc |= expect(0, tcp, "rtltcp:127.0.0.1:1234:851.375M:30:0:24:0:2");
    rc |= expect(0, rtl, "rtltcp:0:851.375M:30:0:48:0:2");
    /* A dongle named by serial: one key however the spec spells the serial (rtl:<sn> or rtl:serial=<sn>), another
       serial another key, and not the key of the index it may be found at. An index is keyed as written, as before,
       so floors learned under it stay. */
    const char* sn = "rtl:serial=00000001:851.375M:30:0:48:0:2";
    rc |= expect(1, sn, "rtl:00000001:851.375M:30:0:48:0:2");
    rc |= expect(1, sn, "rtl:00000001:162.475M:30:0:48:noise+10:3");
    rc |= expect(1, "rtl:serial=00000001", "rtl:00000001");
    rc |= expect(1, "rtl:serial=A1B2:851M:30:0:48:0:2:bias=1", "rtl:A1B2:160M:30:0:48:0:2:bias=1");
    rc |= expect(0, sn, "rtl:00000002:851.375M:30:0:48:0:2");
    rc |= expect(0, sn, "rtl:serial=00000002:851.375M:30:0:48:0:2");
    rc |= expect(0, sn, "rtl:1:851.375M:30:0:48:0:2");
    rc |= expect(0, sn, "rtl:00000001:851.375M:40:0:48:0:2");
    rc |= expect(0, "rtl:serial=1090", "rtl:1090");
    rc |= expect_whole("rtl:serial=00000001");
    rc |= expect_whole("rtl:1090");
    /* The bare forms, which name only the kind (and an rtltcp endpoint), are keyed as written. */
    rc |= expect_whole("rtl");
    rc |= expect_whole("rtltcp");
    rc |= expect_whole("rtltcp:127.0.0.1:1234");
    rc |= expect_whole("rtl:0");
    rc |= expect(0, "rtltcp:127.0.0.1:1234", "rtltcp:127.0.0.1:1235");
    /* Airspy (airspy[:serial=...][:freq[:bw[:sql[:vol]]]], the app's spec): the same, the serial and the bandwidth
       keeping floors apart. A stream opens on the parsed spec, the device alone, which is keyed as written. */
    const char* airspy = "airspy:162.475M:48:0:2";
    rc |= expect(1, airspy, "airspy:851.375M:48:noise+10:3");
    rc |= expect(1, airspy, "airspy:162.475M:48:auto+12");
    rc |= expect(1, airspy, "airspy:162.475M:48");
    rc |= expect(1, "airspy:serial=0x1234:162.475M:48:0:2", "airspy:serial=0x1234:851M:48:-60:1");
    rc |= expect(1, "airspy:serial=0x1234:162.475M::noise+10:3", "airspy:serial=0x1234");
    rc |= expect(0, airspy, "airspy:162.475M:24:0:2");
    rc |= expect(0, "airspy:serial=0x1234:162.475M:48:0:2", "airspy:serial=0x5678:162.475M:48:0:2");
    rc |= expect(0, airspy, "airspy:serial=0x1234:162.475M:48:0:2");
    /* Any other spec is keyed whole: a SoapySDR spec at another frequency is another key, an I/Q replay path or a
       device string is its whole text. */
    rc |= expect_whole("soapy:driver=rtlsdr:851.375M:30:0:48:0:2");
    rc |= expect(0, "soapy:driver=rtlsdr:851.375M:30:0:48:0:2", "soapy:driver=rtlsdr:852M:30:0:48:0:2");
    rc |= expect_whole("iqreplay:/captures/rtl:0:851.375M.cu8");
    rc |= expect_whole("airspy:serial=0x1234");
    rc |= expect_whole("rtlfoo:0:851.375M");
    rc |= expect_whole("pulse");
    rc |= expect_whole("");
    rc |= expect(1, "", NULL);
    if (rc == 0) {
        printf("IO_RTL_SQUELCH_DEVICE_KEY: OK\n");
    }
    return rc;
}
