// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * dsd_curl_ca_bundle_instead_of(): a libcurl that is told of a CA bundle this system does not have, as the AppImage's
 * is outside Debian's family, gets the first one the system does have; any other libcurl is left alone.
 * dsd_curl_builtin_ca_bundle(): which one a libcurl is told of, as far as that is known.
 */

#include "curl_common.h"
#include "test_support.h"

#include <curl/curl.h>
#include <curl/curlver.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_failures = 0;

static void
expect(const char* what, const char* got, const char* want) {
    const int same = (got == NULL || want == NULL) ? got == want : strcmp(got, want) == 0;
    if (!same) {
        DSD_FPRINTF(stderr, "FAIL: %s (got %s, want %s)\n", what, got ? got : "none", want ? want : "none");
        g_failures++;
    }
}

int
main(void) {
    char dir[512];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "ca_bundle")) {
        DSD_FPRINTF(stderr, "no temporary folder\n");
        return 1;
    }
    char missing[600];
    char file[600];
    char link[600];
    char broken[600];
    char closed[600];
    DSD_SNPRINTF(missing, sizeof missing, "%s/missing.pem", dir);
    DSD_SNPRINTF(file, sizeof file, "%s/bundle.pem", dir);
    DSD_SNPRINTF(link, sizeof link, "%s/link.pem", dir);
    DSD_SNPRINTF(broken, sizeof broken, "%s/broken.pem", dir);
    DSD_SNPRINTF(closed, sizeof closed, "%s/closed.pem", dir);
    FILE* made = dsd_fopen_private(file, "wb");
    FILE* made_closed = dsd_fopen_private(closed, "wb");
    if (made == NULL || made_closed == NULL || fclose(made) != 0 || fclose(made_closed) != 0
        || symlink("bundle.pem", link) != 0 || symlink("missing.pem", broken) != 0 || chmod(closed, 0) != 0) {
        DSD_FPRINTF(stderr, "the files could not be made\n");
        return 1;
    }

    const char* const places[] = {missing, dir, broken, link, file};
    const size_t count = sizeof places / sizeof places[0];
    expect("a missing bundle is replaced by the first file there, a link like any", //
           dsd_curl_ca_bundle_instead_of(missing, places, count), link);
    expect("so is one whose link leads nowhere", dsd_curl_ca_bundle_instead_of(broken, places, count), link);
    expect("and a folder in its place", dsd_curl_ca_bundle_instead_of(dir, places, count), link);
    expect("a bundle that is there stays", dsd_curl_ca_bundle_instead_of(file, places, count), NULL);
    expect("also by a link", dsd_curl_ca_bundle_instead_of(link, places, count), NULL);
    expect("a libcurl without one stays as it is", dsd_curl_ca_bundle_instead_of(NULL, places, count), NULL);
    expect("an empty name is none", dsd_curl_ca_bundle_instead_of("", places, count), NULL);
    expect("a system with none of them", dsd_curl_ca_bundle_instead_of(missing, places, 3), NULL);
    expect("no places at all", dsd_curl_ca_bundle_instead_of(missing, places, 0), NULL);
    if (geteuid() != 0) { // root reads it all the same
        const char* const guarded[] = {closed, file};
        expect("a bundle that may not be read is as good as none", dsd_curl_ca_bundle_instead_of(closed, guarded, 2),
               file);
    }

    curl_version_info_data info;
    DSD_MEMSET(&info, 0, sizeof info);
#if LIBCURL_VERSION_NUM >= 0x074600
    info.age = CURLVERSION_SEVENTH;
    info.cainfo = "/opt/company/roots.pem";
    expect("a libcurl that names its bundle is believed", dsd_curl_builtin_ca_bundle(&info), "/opt/company/roots.pem");
    info.cainfo = NULL;
    expect("also when it has none", dsd_curl_builtin_ca_bundle(&info), NULL);
#endif
#ifdef DSD_CURL_CA_BUNDLE
    const char* const told = DSD_CURL_CA_BUNDLE;
#else
    const char* const told = NULL;
#endif
    info.age = CURLVERSION_FIRST;
    expect("of an older one only what the build was told is known", dsd_curl_builtin_ca_bundle(&info), told);
    expect("and of one that says nothing", dsd_curl_builtin_ca_bundle(NULL), told);

    (void)unlink(link);
    (void)unlink(broken);
    (void)unlink(file);
    (void)unlink(closed);
    (void)rmdir(dir);
    return g_failures == 0 ? 0 : 1;
}
