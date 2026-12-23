// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Issue #1072: a SoapySDR device that opens and then refuses its settings (an antenna or driver setting it does not
 * have) fails the stream's start. The failed open releases all it built, the rings included, so the start that puts the
 * previous input back does not build over them. The sanitizer presets count what a leak leaves.
 */
#include <cstdlib>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/io/rtl_stream_c.h>
#include <dsd-neo/io/rtl_stream_fwd.h>
#include <dsd-neo/runtime/config.h>
#include <stdio.h>
#include "rtl_stream_test_support.h"

struct rtl_device;

namespace {
rtl_device_test_soapy_gain_fake g_fake{};
int g_created;
int g_destroyed;
int g_configured;
/* The fake device's own release is running: it ends in rtl_device_destroy(), which LLD wraps inside its own object too,
   where GNU ld and mold do not. */
bool g_releasing;

void
release_fake(rtl_device* dev) {
    g_releasing = true;
    rtl_device_test_soapy_gain_device_free(dev);
    g_releasing = false;
}
} // namespace

// GNU ld --wrap entry points must keep the reserved __wrap_* symbol name.
// NOLINTBEGIN(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,misc-use-internal-linkage)
extern "C" {
struct rtl_device* __wrap_rtl_device_create_soapy(const char* soapy_args, struct input_ring_state* input_ring);
int __wrap_rtl_device_configure_soapy(struct rtl_device* dev, const struct rtl_soapy_config* config);
void __real_rtl_device_destroy(struct rtl_device* dev);
void __wrap_rtl_device_destroy(struct rtl_device* dev);

struct rtl_device*
__wrap_rtl_device_create_soapy(const char* soapy_args, struct input_ring_state* input_ring) {
    (void)soapy_args;
    (void)input_ring;
    rtl_device* dev = rtl_device_test_soapy_gain_device(&g_fake, 0);
    g_created += dev != nullptr;
    return dev;
}

int
__wrap_rtl_device_configure_soapy(struct rtl_device* dev, const struct rtl_soapy_config* config) {
    (void)dev;
    (void)config;
    g_configured++;
    return -1;
}

void
__wrap_rtl_device_destroy(struct rtl_device* dev) {
    if (g_releasing) {
        __real_rtl_device_destroy(dev);
    } else if (dev) {
        g_destroyed++;
        release_fake(dev);
    }
}
}

// NOLINTEND(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,misc-use-internal-linkage)

int
main(void) {
    static const double rates[] = {2.5e6};
    g_fake.listed_rates = rates;
    g_fake.listed_rate_count = 1U;
    rtl_device* probe = rtl_device_test_soapy_gain_device(&g_fake, 0);
    if (!probe) {
        DSD_FPRINTF(stderr, "IO_SOAPY_REFUSED_SETTINGS: skipped, a build without SoapySDR\n");
        return 0;
    }
    release_fake(probe);

    dsd_opts* opts = static_cast<dsd_opts*>(calloc(1, sizeof(dsd_opts)));
    if (!opts) {
        return 1;
    }
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "soapy:driver=fake");
    DSD_SNPRINTF(opts->soapy_settings, sizeof opts->soapy_settings, "%s", "no_such_setting=1");
    opts->rtlsdr_center_freq = 851012500U;
    opts->rtl_dsp_bw_khz = 48;
    opts->rtl_volume_multiplier = 2;
    dsd_neo_config_init();
    int rc = 0;
    for (int attempt = 1; attempt <= 2; attempt++) {
        RtlSdrContext* ctx = nullptr;
        const int started = rtl_stream_create(opts, &ctx) == 0 && ctx && rtl_stream_start(ctx) == 0;
        /* The output ring is the pipeline's: there until the failed open is torn down. */
        const int ring_left = rtl_stream_voice_lane_available();
        if (started || g_configured != attempt || g_created != attempt || g_destroyed != attempt || ring_left) {
            DSD_FPRINTF(stderr,
                        "IO_SOAPY_REFUSED_SETTINGS: start %d: started %d, configured %d, devices opened %d and closed "
                        "%d, output ring left %d\n",
                        attempt, started, g_configured, g_created, g_destroyed, ring_left);
            rc = 1;
        }
        if (ctx) {
            (void)rtl_stream_destroy(ctx);
        }
    }
    free(opts);
    if (rc == 0) {
        DSD_FPRINTF(stderr, "IO_SOAPY_REFUSED_SETTINGS: OK\n");
    }
    return rc;
}
