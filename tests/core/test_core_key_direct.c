// SPDX-License-Identifier: GPL-3.0-or-later
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/frontend_runtime.h>
#include <dsd-neo/app_control/snapshot.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/dmr_key_map.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/key_presence.h>
#include <dsd-neo/core/key_set.h>
#include <dsd-neo/core/keyring.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/scan_profile.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/cli.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <mbelib-neo/mbelib.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../src/app_control/commands_internal.h"
#include "test_support.h"

static int failures;

static void
check(int ok, const char* label) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", label);
        ++failures;
    }
}

/* Whether two TETRA air key tables hold the same keys, field by field: dsd_tetra_air_key has padding bytes. */
static int
tetra_air_keys_equal(const dsd_tetra_air_key* a, const dsd_tetra_air_key* b) {
    for (int i = 0; i < DSD_TETRA_AIR_KEY_SLOTS; i++) {
        if (a[i].loaded != b[i].loaded || a[i].kind != b[i].kind || a[i].alg != b[i].alg || a[i].mcc != b[i].mcc
            || a[i].mnc != b[i].mnc || a[i].la != b[i].la || a[i].cc != b[i].cc || a[i].carrier != b[i].carrier
            || memcmp(a[i].key, b[i].key, sizeof a[i].key) != 0) {
            return 0;
        }
    }
    return 1;
}

#ifdef DSD_NEO_TEST_ARGV_FREE_WRAP
static void* watched_argv[8];
static size_t watched_sizes[8];
static int watched_frees;
// GNU linker wrapper observes storage while still allocated; never prints bytes.
// NOLINTBEGIN(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
void __real_free(void* ptr);
void __wrap_free(void* ptr);

void
__wrap_free(void* ptr) {
    for (size_t i = 0; i < 8; ++i) {
        if (ptr && ptr == watched_argv[i]) {
            const unsigned char* bytes = ptr;
            int clear = 1;
            for (size_t j = 0; j < watched_sizes[i]; ++j) {
                clear &= bytes[j] == 0;
            }
            check(clear, "argv allocation securely erased before free");
            watched_argv[i] = NULL;
            ++watched_frees;
        }
    }
    __real_free(ptr);
}

// NOLINTEND(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
#endif

static void
seed(dsd_opts* opts, dsd_state* state) {
    initOpts(opts);
    initState(state);
    dsd_app_frontend_runtime_start(opts, state);
    state->K = 17;
    state->R = 19;
    state->RR = 23;
    state->rkey_array[7] = 29;
    state->rkey_array_loaded[7] = 1;
    opts->dmr_mute_encL = opts->dmr_mute_encR = 1;
}

static void
expected(const dsd_opts* opts, const dsd_state* state, int type, size_t width) {
    check(state->rkey_array[7] == 29 && state->rkey_array_loaded[7] == 1, "overlay preserves keyring");
    check(state->K == (type == 0 ? 0 : 17), "named basic scalar");
    check(state->R == (type == 2 ? 0xAB : type == 3 ? 32767 : 19), "named R scalar");
    check(state->RR == (type == 2 ? 0xAB : 23), "named RR scalar");
    if (type == 1) {
        check(state->K1 == (width == 10 ? 0x1111111111ULL : 0x1111111111111111ULL), "hex first scalar");
        check(state->K2 == (width == 10 ? 0 : 0x1111111111111111ULL), "hex second scalar");
        check(state->K3 == (width == 64 ? 0x1111111111111111ULL : 0), "hex third scalar");
        check(state->K4 == state->K3 && state->H == state->K1, "hex fourth and H scalar");
        check(state->aes_key_segments[0] == (width == 10 ? 0 : width / 16), "AES width");
        check(state->aes_key_loaded[0] == (width != 10), "AES activation");
    }
    check(state->keyloader == 0 && state->payload_keyid == 0 && state->payload_keyidR == 0, "direct activation");
    // The DMR encrypted-audio mute stays the user's (issue #655): a call the key decrypts plays by the vocoder's
    // verdict, one it cannot stays muted. Undecodable P25 audio is muted.
    check(opts->dmr_mute_encL == 1 && opts->dmr_mute_encR == 1, "every value leaves the DMR mute alone");
    check(opts->unmute_encrypted_p25 == 0, "every value keeps undecodable P25 muted");
}

static void
bootstrap_snapshot_secrets(void) {
    static dsd_opts opts;
    static dsd_state state;
    initOpts(&opts);
    initState(&state);
    char name[] = "test", keyflag[] = "-H", key[65], replay[] = "-r", file[] = "playback-marker.amb";
    DSD_MEMSET(key, '1', 64);
    key[64] = 0;
    char* argv[] = {name, keyflag, key, replay, file, NULL};
    int count = 0, exit_code = -1;
    check(dsd_runtime_bootstrap(5, argv, &opts, &state, &count, &exit_code) == DSD_BOOTSTRAP_CONTINUE,
          "full bootstrap accepted");
    check(state.K1 != 0 && state.K4 != 0, "bootstrap installed key");
    int absent = 1;
    for (int i = 0; i < state.cli_argc_effective; ++i) {
        if (strstr(state.cli_argv[i], key)) {
            absent = 0;
        }
    }
    check(absent, "retained argv contains no startup key");
    check(count == 5 && state.optind == 4 && strcmp(state.cli_argv[state.optind], file) == 0,
          "playback argument index preserved");
    dsd_app_frontend_runtime_start(&opts, &state);
    const dsd_state* snapshot = dsd_app_get_latest_snapshot();
    check(snapshot && !snapshot->cli_argv && snapshot->cli_argc_effective == 0, "snapshot excludes argv ownership");
    dsd_app_frontend_runtime_stop();
#ifdef DSD_NEO_TEST_ARGV_FREE_WRAP
    for (int i = 0; i < state.cli_argc_effective && i < 8; ++i) {
        watched_argv[i] = state.cli_argv[i];
        watched_sizes[i] = strlen(state.cli_argv[i]) + 1;
    }
#endif
    freeState(&state);
#ifdef DSD_NEO_TEST_ARGV_FREE_WRAP
    check(watched_frees == count, "teardown released every retained argv allocation");
#endif
    check(!state.cli_argv && state.cli_argc_effective == 0, "teardown clears argv ownership");
    snapshot = dsd_app_get_latest_snapshot();
    check(snapshot && !snapshot->cli_argv, "retained snapshot has no dangling argv");
    DSD_SECURE_ZERO(key, sizeof key);
    DSD_SECURE_ZERO(&state, sizeof state);
    DSD_SECURE_ZERO(&opts, sizeof opts);
}

/* Every key copy a state snapshot carries: the scalar and AES keys, the talkgroup autoload's copies of them and its
   slot keys, the CSI key, and the scalar key presence. */
#define SNAPSHOT_KEY(field) {offsetof(dsd_state, field), sizeof(((dsd_state*)0)->field)}

static const struct {
    size_t offset;
    size_t size;
} k_snapshot_keys[] = {
    SNAPSHOT_KEY(K),
    SNAPSHOT_KEY(K1),
    SNAPSHOT_KEY(K2),
    SNAPSHOT_KEY(K3),
    SNAPSHOT_KEY(K4),
    SNAPSHOT_KEY(R),
    SNAPSHOT_KEY(RR),
    SNAPSHOT_KEY(H),
    SNAPSHOT_KEY(dmr_tg_autoload),
    SNAPSHOT_KEY(A1),
    SNAPSHOT_KEY(A2),
    SNAPSHOT_KEY(A3),
    SNAPSHOT_KEY(A4),
    SNAPSHOT_KEY(aes_key),
    SNAPSHOT_KEY(csi_ee_key),
    SNAPSHOT_KEY(tyt_bp_key),
    SNAPSHOT_KEY(scalar_key_present),
    SNAPSHOT_KEY(basic_key_present),
};

#undef SNAPSHOT_KEY

static void
snapshot_keys_fill(dsd_state* state, uint8_t value) {
    for (size_t i = 0; i < sizeof k_snapshot_keys / sizeof k_snapshot_keys[0]; ++i) {
        DSD_MEMSET((uint8_t*)state + k_snapshot_keys[i].offset, value, k_snapshot_keys[i].size);
    }
}

static int
snapshot_keys_are(const dsd_state* state, uint8_t value) {
    for (size_t i = 0; i < sizeof k_snapshot_keys / sizeof k_snapshot_keys[0]; ++i) {
        const uint8_t* at = (const uint8_t*)state + k_snapshot_keys[i].offset;
        for (size_t b = 0; b < k_snapshot_keys[i].size; ++b) {
            if (at[b] != value) {
                return 0;
            }
        }
    }
    return 1;
}

/* The state snapshot outlives its session (snapshot.h): the frontend keeps reading the last one after a stop, and on
   Android until the next session publishes. Its key copies (the scalar and AES keys, the talkgroup autoload's copies
   of them and its slot keys, the CSI key) do not: the stop wipes the published copy and the consumer's, whatever else
   stays. */
static void
stopped_session_snapshot_keeps_no_key(void) {
    static dsd_opts opts;
    static dsd_state state;
    initOpts(&opts);
    initState(&state);
    snapshot_keys_fill(&state, 0x5AU);
    state.payload_algid = 0x21;
    dsd_app_frontend_runtime_start(&opts, &state);
    const dsd_state* snapshot = dsd_app_get_latest_snapshot();
    check(snapshot && snapshot_keys_are(snapshot, 0x5AU), "a running session's snapshot has its keys");
    dsd_app_snapshot_consumer_wipe_keys();
    check(snapshot && snapshot_keys_are(snapshot, 0U), "a reader's wipe clears its buffer's keys");
    snapshot = dsd_app_get_latest_snapshot();
    check(snapshot && snapshot_keys_are(snapshot, 0x5AU), "its next read in a running session copies them again");
    dsd_app_frontend_runtime_stop();
    /* A reader that reads no more (the terminal UI thread at its exit) wipes its own buffer, with no next read. */
    const dsd_state* last_read = snapshot;
    dsd_app_snapshot_consumer_wipe_keys();
    check(last_read && snapshot_keys_are(last_read, 0U), "a reader that read its last keeps no key in its buffer");
    snapshot = dsd_app_get_latest_snapshot();
    check(snapshot && snapshot_keys_are(snapshot, 0U), "a stopped session's snapshot keeps no key");
    check(snapshot && snapshot->payload_algid == 0x21, "a stopped session's snapshot keeps the rest");
    snapshot_keys_fill(&state, 0U);
    freeState(&state);
}

/* The NXDN/dPMR working register (nxdn_payload_mi) holds the scrambler key at a scrambled call's start and the
   scrambler state run on from it after, so every snapshot key wipe clears it with R: a reader's own wipe, a reader that
   withholds keys, and the stop. An IV a VCALL_IV carried over the air (nxdn_iv_on_air) is no key and stays. */
static void
snapshot_wipes_nxdn_key_register(void) {
    static dsd_opts opts;
    static dsd_state state;
    const unsigned long long key = 0x1F2E3ULL;
    const unsigned long long on_air_iv = 0x1122334455667788ULL;

    initOpts(&opts);
    initState(&state);
    state.R = key;
    state.nxdn_payload_mi = key; /* nxdn_reset_payload_seed_if_forced(): the key loaded as the seed */
    state.nxdn_iv_on_air = 0U;
    dsd_app_frontend_runtime_start(&opts, &state);
    const dsd_state* snapshot = dsd_app_get_latest_snapshot();
    check(snapshot && snapshot->nxdn_payload_mi == key, "a running session's snapshot has the scrambler register");
    dsd_app_snapshot_consumer_wipe_keys();
    check(snapshot && snapshot->nxdn_payload_mi == 0ULL && snapshot->R == 0ULL,
          "a reader's wipe clears the scrambler register with the key");
    dsd_app_snapshot_consumer_withhold_keys(1);
    snapshot = dsd_app_get_latest_snapshot();
    check(snapshot && snapshot->nxdn_payload_mi == 0ULL, "a reader that withholds keys holds no scrambler register");
    dsd_app_snapshot_consumer_withhold_keys(0);
    snapshot = dsd_app_get_latest_snapshot();
    check(snapshot && snapshot->nxdn_payload_mi == key, "its next read with keys copies the register again");
    dsd_app_frontend_runtime_stop();
    snapshot = dsd_app_get_latest_snapshot();
    check(snapshot && snapshot->nxdn_payload_mi == 0ULL, "a stopped session's snapshot keeps no scrambler register");
    state.R = 0ULL;
    freeState(&state);

    initOpts(&opts);
    initState(&state);
    state.R = key;
    state.nxdn_payload_mi = on_air_iv; /* a CRC-verified VCALL_IV */
    state.nxdn_iv_on_air = 1U;
    dsd_app_frontend_runtime_start(&opts, &state);
    dsd_app_frontend_runtime_stop();
    snapshot = dsd_app_get_latest_snapshot();
    check(snapshot && snapshot->R == 0ULL && snapshot->nxdn_payload_mi == on_air_iv && snapshot->nxdn_iv_on_air == 1U,
          "a stopped session's snapshot keeps an IV received over the air");
    freeState(&state);
}

static int
opts_secrets_are_empty(const dsd_opts* opts) {
    for (size_t i = 0; i < sizeof opts->rdio_api_key; ++i) {
        if (opts->rdio_api_key[i] != '\0') {
            return 0;
        }
    }
    for (size_t i = 0; i < sizeof opts->rdio_api_url; ++i) {
        if (opts->rdio_api_url[i] != '\0') {
            return 0;
        }
    }
    for (size_t i = 0; i < sizeof opts->rr_app_key; ++i) {
        if (opts->rr_app_key[i] != '\0') {
            return 0;
        }
    }
    for (size_t i = 0; i < sizeof opts->api_token; ++i) {
        if (opts->api_token[i] != '\0') {
            return 0;
        }
    }
    return 1;
}

/* The options snapshot outlives its session as the state snapshot does. While the session runs, a frontend reads the
   rdio-scanner API key and URL and the RadioReference API key from it (the terminal UI's RadioReference panel and its
   config save); the API token never reaches it. The stop wipes them from the published copy and the consumer's,
   whatever else stays. */
static void
stopped_session_opts_snapshot_keeps_no_api_key(void) {
    static dsd_opts opts;
    static dsd_state state;
    initOpts(&opts);
    initState(&state);
    DSD_SNPRINTF(opts.rdio_api_key, sizeof opts.rdio_api_key, "%s", "rdio-test-key");
    DSD_SNPRINTF(opts.rdio_api_url, sizeof opts.rdio_api_url, "%s", "https://name:word@rdio.invalid/api");
    DSD_SNPRINTF(opts.rr_app_key, sizeof opts.rr_app_key, "%s", "rr-test-key");
    DSD_SNPRINTF(opts.api_token, sizeof opts.api_token, "%s", "api-test-token");
    DSD_SNPRINTF(opts.rr_username, sizeof opts.rr_username, "%s", "listener");
    dsd_app_frontend_runtime_start(&opts, &state);
    const dsd_opts* snapshot = dsd_app_get_latest_opts_snapshot();
    check(snapshot && strcmp(snapshot->rdio_api_key, "rdio-test-key") == 0
              && strcmp(snapshot->rdio_api_url, "https://name:word@rdio.invalid/api") == 0
              && strcmp(snapshot->rr_app_key, "rr-test-key") == 0 && snapshot->api_token[0] == '\0',
          "a running session's options snapshot has the API keys its frontends read, never the token");
    dsd_app_opts_snapshot_consumer_wipe_keys();
    check(snapshot && opts_secrets_are_empty(snapshot), "a reader's wipe clears its options buffer's API keys");
    snapshot = dsd_app_get_latest_opts_snapshot();
    check(snapshot && strcmp(snapshot->rr_app_key, "rr-test-key") == 0,
          "its next read in a running session copies the options again");
    dsd_app_frontend_runtime_stop();
    /* A reader that reads no more wipes its own buffer, with no next read. */
    const dsd_opts* last_read = snapshot;
    dsd_app_opts_snapshot_consumer_wipe_keys();
    check(last_read && opts_secrets_are_empty(last_read), "a reader that read its last keeps no API key in its buffer");
    snapshot = dsd_app_get_latest_opts_snapshot();
    check(snapshot && opts_secrets_are_empty(snapshot), "a stopped session's options snapshot keeps no API key");
    check(snapshot && strcmp(snapshot->rr_username, "listener") == 0,
          "a stopped session's options snapshot keeps the rest");
    DSD_SECURE_ZERO(opts.rdio_api_key, sizeof opts.rdio_api_key);
    DSD_SECURE_ZERO(opts.rdio_api_url, sizeof opts.rdio_api_url);
    DSD_SECURE_ZERO(opts.rr_app_key, sizeof opts.rr_app_key);
    DSD_SECURE_ZERO(opts.api_token, sizeof opts.api_token);
    freeState(&state);
}

/* Known stream bytes: RC4 with a nine-byte zero key after drop 256;
 * AES-128/256 OFB with zero key/IV after the first block (OpenSSL oracle).
 * Record the plaintext emitted by the real voice pipeline, not just mute flags. */
static void
zero_key_voice(void) {
    static const unsigned char stream[3][7] = {
        {0x3b, 0x3f, 0xa8, 0x3f, 0xd3, 0x55, 0xe2},
        {0xf7, 0x95, 0xbd, 0x4a, 0x52, 0xe2, 0x9e},
        {0x08, 0xc3, 0x74, 0x84, 0x8c, 0x22, 0x82},
    };
    char frame[4][24] = {{0}}, cipher[49] = {0};
    mbe_process_result decoded;
    int ready = 0;
    for (int seed_value = 1; seed_value < 96 && !ready; ++seed_value) {
        DSD_MEMSET(frame, 0, sizeof frame);
        frame[(seed_value + 0) % 4][(seed_value * 5 + 3) % 24] = 1;
        frame[(seed_value + 1) % 4][(seed_value * 7 + 11) % 24] = 1;
        frame[(seed_value + 2) % 4][(seed_value * 13 + 17) % 24] = 1;
        frame[(seed_value + 3) % 4][(seed_value * 19 + 23) % 24] = 1;
        ready = mbe_decodeAmbe3600x2450Frame((const char (*)[24])frame, cipher, &decoded) >= 0
                && !dmr_ambe49_should_skip_crypto(cipher);
    }
    check(ready, "encrypted AMBE fixture is active voice");
    for (int algorithm = 0; algorithm < 3; ++algorithm) {
        for (int live = 0; live < 3; ++live) {
            for (int slot = 0; slot < 2; ++slot) {
                static dsd_opts opts;
                static dsd_state state;
                initOpts(&opts);
                initState(&state);
                dsd_app_frontend_runtime_start(&opts, &state);
                const int algid = algorithm == 0 ? 0x21 : algorithm == 1 ? 0x24 : 0x25;
                check(!dsd_dmr_voice_slot_can_decrypt(&state, slot, algid, 0), "absent key cannot decrypt");
                dsd_app_key_direct_payload key = {0};
                key.key_type = algorithm == 0 ? DSD_APP_KEY_TYPE_RC4 : DSD_APP_KEY_TYPE_HEX;
                DSD_MEMSET(key.value, '0', algorithm == 0 ? 1 : algorithm == 1 ? 32 : 64);
                if (live == 2) {
                    if (algorithm == 0) {
                        check(dsd_app_command_set_u64(DSD_APP_CMD_KEY_RC4DES_SET, 0) > 0, "zero legacy scalar queued");
                    } else {
                        dsd_app_aes_key_payload aes = {0};
                        check(dsd_app_command_set_aes_key(&aes) > 0, "zero legacy AES queued");
                    }
                    check(dsd_app_drain_cmds(&opts, &state) == 1, "zero legacy key applied");
                } else if (live) {
                    check(dsd_app_command_submit(DSD_APP_CMD_KEY_DIRECT_SET, &key, sizeof key) > 0,
                          "zero live key queued");
                    check(dsd_app_drain_cmds(&opts, &state) == 1, "zero live key applied");
                } else {
                    char name[] = "zero-key-test", flag[] = "-H";
                    if (algorithm == 0) {
                        flag[1] = '1';
                    }
                    char* args[] = {name, flag, key.value, NULL};
                    check(dsd_parse_args(3, args, &opts, &state, NULL, NULL) == DSD_PARSE_CONTINUE,
                          "zero startup key parsed");
                }
                check(dsd_dmr_voice_slot_can_decrypt(&state, slot, algid, 0), "supplied zero key is decryptable");
                state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
                state.currentslot = slot;
                state.payload_algid = state.payload_algidR = algid;
                state.payload_mi = state.payload_miR = 0;
                state.dropL = state.dropR = 256;
                state.DMRvcL = state.DMRvcR = 0;
                DSD_MEMSET(state.aes_iv, 0, sizeof state.aes_iv);
                DSD_MEMSET(state.aes_ivR, 0, sizeof state.aes_ivR);
                opts.floating_point = 1;
                opts.dmr_stereo = 1;
                opts.errorbars = 0;
                FILE* recording = tmpfile();
                check(recording != NULL, "plaintext recording opens");
                if (slot) {
                    opts.mbe_out_fR = recording;
                } else {
                    opts.mbe_out_f = recording;
                }
                processMbeFrame(&opts, &state, DSD_VOICE_PROTOCOL_DMR, NULL, frame, NULL);
                char recovered[49] = {0}, expected_plain[49];
                for (int bit = 0; bit < 49; ++bit) {
                    expected_plain[bit] = cipher[bit] ^ ((stream[algorithm][bit / 8] >> (7 - bit % 8)) & 1);
                }
                if (recording) {
                    check(fseek(recording, 0, SEEK_SET) == 0, "plaintext recording rewinds");
                    opts.mbe_in_f = recording;
                    check(readAmbe2450Data(&opts, &state, recovered) == 0, "decrypted frame was recorded");
                    check(memcmp(recovered, expected_plain, sizeof recovered) == 0,
                          "zero key recovers known plaintext");
                    fclose(recording);
                    opts.mbe_in_f = opts.mbe_out_f = opts.mbe_out_fR = NULL;
                }
                dsd_app_frontend_runtime_stop();
                freeState(&state);
                DSD_SECURE_ZERO(&state, sizeof state);
            }
        }
    }
}

static void
presence_follows_material(void) {
    static dsd_opts opts;
    static dsd_state state;
    initOpts(&opts);
    initState(&state);
    check(dsd_key_apply_direct(&state, DSD_KEY_TYPE_BASIC, "0", DSD_KEY_APPLY_OVERLAY) == DSD_KEY_DIRECT_OK,
          "zero basic overlay accepted");
    check(dsd_key_apply_direct(&state, DSD_KEY_TYPE_RC4, "0", DSD_KEY_APPLY_OVERLAY) == DSD_KEY_DIRECT_OK,
          "zero scalar overlay accepted");
    state.keyloader = 1;
    check(dsd_dmr_voice_slot_can_decrypt(&state, 0, 0x21, 0), "loader mode alone does not delete left scalar");
    check(dsd_dmr_voice_slot_can_decrypt(&state, 1, 0x21, 0), "loader mode alone does not delete right scalar");
    keyring_activate_slot_with_kid(&state, 0, 77);
    check(!dsd_dmr_voice_slot_can_decrypt(&state, 0, 0x21, 0), "missing keyring entry retires left scalar presence");
    check(dsd_dmr_voice_slot_can_decrypt(&state, 1, 0x21, 0), "keyring replacement preserves companion scalar");
    check(dsd_dmr_missing_alg_key_can_decrypt(&state, 0), "keyring replacement preserves unrelated supplied basic key");
    dsd_key_set empty = {0};
    dsd_key_set_install(&state, &empty);
    check(!dsd_dmr_missing_alg_key_can_decrypt(&state, 0) && !dsd_dmr_missing_alg_key_can_decrypt(&state, 1),
          "empty key set retires all presence");
    freeState(&state);
}

static void
test_m17_key_widths(void) {
    static dsd_state state;
    static dsd_opts opts;
    const char* aes192 = "000000000000000100000000000000020000000000000003";
    for (int path = 0; path < 3; ++path) {
        seed(&opts, &state);
        if (path == 0) {
            check(dsd_key_apply_direct(&state, DSD_KEY_TYPE_M17_SCRAMBLER, "ABCDEF", DSD_KEY_APPLY_OVERLAY)
                      == DSD_KEY_DIRECT_OK,
                  "M17 typed 24-bit seed");
            check(dsd_key_apply_direct(&state, DSD_KEY_TYPE_M17_AES, aes192, DSD_KEY_APPLY_OVERLAY)
                      == DSD_KEY_DIRECT_OK,
                  "M17 typed AES192");
        } else if (path == 1) {
            char name[] = "test", seed_flag[] = "--m17-scrambler-key", seed_value[] = "ABCDEF";
            char aes_flag[] = "--m17-aes-key";
            char aes_value[65];
            DSD_SNPRINTF(aes_value, sizeof(aes_value), "%s", aes192);
            char* argv[] = {name, seed_flag, seed_value, aes_flag, aes_value, NULL};
            check(dsd_parse_args(5, argv, &opts, &state, NULL, NULL) == DSD_PARSE_CONTINUE, "M17 CLI typed widths");
        } else {
            dsd_app_key_direct_payload payload = {0};
            payload.key_type = DSD_APP_KEY_TYPE_M17_SCRAMBLER;
            DSD_SNPRINTF(payload.value, sizeof(payload.value), "%s", "ABCDEF");
            check(dsd_app_command_submit(DSD_APP_CMD_KEY_DIRECT_SET, &payload, sizeof(payload)) > 0, "M17 seed queued");
            payload.key_type = DSD_APP_KEY_TYPE_M17_AES;
            DSD_SNPRINTF(payload.value, sizeof(payload.value), "%s", aes192);
            check(dsd_app_command_submit(DSD_APP_CMD_KEY_DIRECT_SET, &payload, sizeof(payload)) > 0, "M17 AES queued");
            dsd_app_drain_cmds(&opts, &state);
            DSD_SECURE_ZERO(&payload, sizeof(payload));
        }
        check(state.R == 0xABCDEF, "M17 seed retains all 24 bits");
        check(state.aes_key_loaded[0] && state.aes_key_segments[0] == 3 && state.A3[0] == 3,
              "M17 AES192 retains three segments");
        check(dsd_key_apply_direct(&state, DSD_KEY_TYPE_M17_SCRAMBLER, "000000", DSD_KEY_APPLY_OVERLAY)
                  != DSD_KEY_DIRECT_OK,
              "M17 zero seed follows resolver availability");
        check(state.R == 0xABCDEF, "invalid M17 input preserves previous seed");
        check(dsd_key_apply_direct(&state, DSD_KEY_TYPE_HEX, aes192, DSD_KEY_APPLY_OVERLAY) != DSD_KEY_DIRECT_OK,
              "generic hex does not acquire unsupported width");
        freeState(&state);
    }
}

/* TETRA air keys (--tetra-key mcc,mnc,key[,teaN] or mcc,mnc,<reduced key>,la=,cc=,carrier=): parsed strictly, an
 * 80-bit key filed one per network and a TEA1 reduced key one per channel, kept by other direct keys, carried by the key
 * set and wiped with the other keys. */
static void
test_tetra_air_keys(void) {
    static dsd_state state;
    static dsd_opts opts;
    static const uint8_t want[10] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A};
    seed(&opts, &state);
    check(dsd_key_apply_direct(&state, DSD_KEY_TYPE_TETRA_AIR, "262,1001,0102030405060708090A", DSD_KEY_APPLY_OVERLAY)
              == DSD_KEY_DIRECT_OK,
          "TETRA key accepted");
    const dsd_tetra_air_key* k = &state.tetra_air_keys[0];
    check(k->loaded && k->mcc == 262 && k->mnc == 1001 && memcmp(k->key, want, sizeof want) == 0,
          "TETRA key filed under its network");
    check(k->kind == DSD_TETRA_AIR_KEY_CK && k->alg == 0U, "an 80-bit key that names no algorithm");

    static const char* const bad[] = {
        "1024,1,00000000000000000000",
        "1,16384,00000000000000000000",
        "1,1,000000000000000000000",
        "1,1,0000000000000000000",
        "1,1,0000000000000000000G",
        "-1,1,00000000000000000000",
        "1,1",
        "1,1,00000000000000000000,1",
        "",
        /* The algorithm an 80-bit key may name: TEA1 to TEA3, nothing else, and only there. */
        "1,1,00000000000000000000,tea4",
        "1,1,00000000000000000000,tea0",
        "1,1,00000000000000000000,tea",
        "1,1,00000000000000000000,tea12",
        "1,1,00000000000000000000,tea1,",
        "1,1,00000000000000000000,",
        "1,1,00000000,tea1",
        /* A reduced key is 8 hex digits and needs its whole channel, in order. */
        "1,1,00000000",
        "1,1,0000000,la=1,cc=1,carrier=1",
        "1,1,000000000,la=1,cc=1,carrier=1",
        "1,1,0000000G,la=1,cc=1,carrier=1",
        "1,1,00000000,la=1,cc=1",
        "1,1,00000000,cc=1,la=1,carrier=1",
        "1,1,00000000,la=16384,cc=1,carrier=1",
        "1,1,00000000,la=1,cc=64,carrier=1",
        "1,1,00000000,la=1,cc=1,carrier=4096",
        "1,1,00000000,la=-1,cc=1,carrier=1",
        "1,1,00000000,la=,cc=1,carrier=1",
        "1,1,00000000,LA=1,cc=1,carrier=1",
        "1,1,00000000,la=1,cc=1,carrier=1,tea1",
        "1,1,00000000000000000000,la=1,cc=1,carrier=1",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        check(dsd_key_apply_direct(&state, DSD_KEY_TYPE_TETRA_AIR, bad[i], DSD_KEY_APPLY_OVERLAY) != DSD_KEY_DIRECT_OK,
              "malformed TETRA key refused");
    }
    check(state.tetra_air_keys[0].loaded && state.tetra_air_keys[1].loaded == 0, "refusals leave the table alone");

    check(dsd_key_apply_direct(&state, DSD_KEY_TYPE_TETRA_AIR, "262,1001,FFFFFFFFFFFFFFFFFFFF", DSD_KEY_APPLY_OVERLAY)
              == DSD_KEY_DIRECT_OK,
          "same network replaced");
    check(state.tetra_air_keys[0].key[0] == 0xFF && state.tetra_air_keys[1].loaded == 0,
          "replacement, not a duplicate");
    check(dsd_key_apply_direct(&state, DSD_KEY_TYPE_TETRA_AIR, "262,1002,00000000000000000001", DSD_KEY_APPLY_OVERLAY)
                  == DSD_KEY_DIRECT_OK
              && dsd_key_apply_direct(&state, DSD_KEY_TYPE_TETRA_AIR, "262,1003,00000000000000000002",
                                      DSD_KEY_APPLY_OVERLAY)
                     == DSD_KEY_DIRECT_OK
              && dsd_key_apply_direct(&state, DSD_KEY_TYPE_TETRA_AIR, "262,1004,00000000000000000003",
                                      DSD_KEY_APPLY_OVERLAY)
                     == DSD_KEY_DIRECT_OK,
          "four networks fit");

    /* An 80-bit key that names its algorithm, in either case; naming another replaces the network's key. */
    check(dsd_key_apply_direct(&state, DSD_KEY_TYPE_TETRA_AIR, "262,1002,00000000000000000011,TEA2",
                               DSD_KEY_APPLY_OVERLAY)
                  == DSD_KEY_DIRECT_OK
              && state.tetra_air_keys[1].mnc == 1002 && state.tetra_air_keys[1].alg == 2U
              && state.tetra_air_keys[1].kind == DSD_TETRA_AIR_KEY_CK && state.tetra_air_keys[1].key[9] == 0x11,
          "an 80-bit key names TEA2 and replaces the network's key");
    check(dsd_key_apply_direct(&state, DSD_KEY_TYPE_TETRA_AIR, "262,1002,00000000000000000011,tea3",
                               DSD_KEY_APPLY_OVERLAY)
                  == DSD_KEY_DIRECT_OK
              && state.tetra_air_keys[1].alg == 3U && state.tetra_air_keys[4].loaded == 0,
          "an 80-bit key names TEA3");

    /* A TEA1 reduced key: its register big-endian in the first four bytes, filed per channel beside the network's
     * 80-bit key; all-zero is a register like any other. */
    check(dsd_key_apply_direct(&state, DSD_KEY_TYPE_TETRA_AIR, "262,1001,1A2b3C4d,la=4097,cc=25,carrier=654",
                               DSD_KEY_APPLY_OVERLAY)
              == DSD_KEY_DIRECT_OK,
          "a reduced key loads");
    const dsd_tetra_air_key* r = &state.tetra_air_keys[4];
    static const uint8_t want_reduced[10] = {0x1A, 0x2B, 0x3C, 0x4D, 0, 0, 0, 0, 0, 0};
    check(r->loaded && r->kind == DSD_TETRA_AIR_KEY_TEA1_REDUCED && r->alg == 1U && r->mcc == 262 && r->mnc == 1001
              && r->la == 4097 && r->cc == 25 && r->carrier == 654 && memcmp(r->key, want_reduced, 10) == 0,
          "the reduced key is TEA1 for its channel, register big-endian");
    check(state.tetra_air_keys[0].loaded && state.tetra_air_keys[0].kind == DSD_TETRA_AIR_KEY_CK
              && state.tetra_air_keys[0].mnc == 1001,
          "the network's 80-bit key stays beside it");
    check(dsd_key_apply_direct(&state, DSD_KEY_TYPE_TETRA_AIR, "262,1001,00000000,la=4097,cc=25,carrier=654",
                               DSD_KEY_APPLY_OVERLAY)
                  == DSD_KEY_DIRECT_OK
              && r->key[0] == 0 && r->key[3] == 0 && state.tetra_air_keys[5].loaded == 0,
          "the same channel's reduced key is replaced, all-zero accepted");
    check(dsd_key_apply_direct(&state, DSD_KEY_TYPE_TETRA_AIR, "262,1001,00000001,la=4097,cc=25,carrier=655",
                               DSD_KEY_APPLY_OVERLAY)
                  == DSD_KEY_DIRECT_OK
              && state.tetra_air_keys[5].carrier == 655 && state.tetra_air_keys[4].carrier == 654,
          "another carrier is another reduced key");
    check(dsd_key_apply_direct(&state, DSD_KEY_TYPE_TETRA_AIR, "262,1001,00000002,la=4098,cc=25,carrier=654",
                               DSD_KEY_APPLY_OVERLAY)
                  == DSD_KEY_DIRECT_OK
              && dsd_key_apply_direct(&state, DSD_KEY_TYPE_TETRA_AIR, "262,1001,00000003,la=4097,cc=26,carrier=654",
                                      DSD_KEY_APPLY_OVERLAY)
                     == DSD_KEY_DIRECT_OK
              && state.tetra_air_keys[6].la == 4098 && state.tetra_air_keys[7].cc == 26,
          "another location area or colour code is another reduced key");

    /* Sixteen keys in all. */
    char spec[64];
    for (unsigned mnc = 2000U; mnc < 2008U; mnc++) {
        DSD_SNPRINTF(spec, sizeof spec, "262,%u,00000000000000000004", mnc);
        check(dsd_key_apply_direct(&state, DSD_KEY_TYPE_TETRA_AIR, spec, DSD_KEY_APPLY_OVERLAY) == DSD_KEY_DIRECT_OK,
              "keys fill the table");
    }
    check(state.tetra_air_keys[DSD_TETRA_AIR_KEY_SLOTS - 1].loaded && DSD_TETRA_AIR_KEY_SLOTS == 16,
          "sixteen keys fit");
    check(dsd_key_apply_direct(&state, DSD_KEY_TYPE_TETRA_AIR, "262,1005,00000000000000000004", DSD_KEY_APPLY_OVERLAY)
              == DSD_KEY_DIRECT_INVALID_ARGUMENT,
          "a seventeenth key is refused");
    check(dsd_key_apply_direct(&state, DSD_KEY_TYPE_TETRA_AIR, "262,1001,00000004,la=1,cc=1,carrier=1",
                               DSD_KEY_APPLY_OVERLAY)
              == DSD_KEY_DIRECT_INVALID_ARGUMENT,
          "and so is a seventeenth reduced key");
    check(state.tetra_air_keys[0].mnc == 1001 && state.tetra_air_keys[0].key[0] == 0xFF,
          "the refused key evicts nothing");
    check(dsd_key_apply_direct(&state, DSD_KEY_TYPE_TETRA_AIR, "262,1001,00000005,la=4097,cc=25,carrier=654",
                               DSD_KEY_APPLY_OVERLAY)
                  == DSD_KEY_DIRECT_OK
              && r->key[3] == 0x05,
          "a full table still replaces a key it holds");

    char hex10[11] = "0123456789";
    check(dsd_key_apply_direct(&state, DSD_KEY_TYPE_HEX, hex10, DSD_KEY_APPLY_OVERLAY) == DSD_KEY_DIRECT_OK,
          "a hex key applies after TETRA keys");
    check(state.tetra_air_keys[0].loaded && state.tetra_air_keys[3].mnc == 1004, "a hex key keeps the TETRA keys");

    dsd_key_set captured = {0};
    dsd_key_set again = {0};
    check(dsd_key_set_capture(&captured, &state) == 0, "key set captures TETRA keys");
    static dsd_state other;
    static dsd_opts other_opts;
    seed(&other_opts, &other);
    dsd_key_set_install(&other, &captured);
    check(tetra_air_keys_equal(other.tetra_air_keys, state.tetra_air_keys), "install carries TETRA keys");
    check(dsd_key_set_capture(&again, &other) == 0 && dsd_key_set_equal(&captured, &again), "TETRA keys compare equal");
    other.tetra_air_keys[2].key[9] ^= 1U;
    dsd_key_set_free(&again);
    check(dsd_key_set_capture(&again, &other) == 0 && !dsd_key_set_equal(&captured, &again),
          "a different TETRA key compares unequal");
    dsd_key_set_free(&again);
    dsd_key_set_free(&captured);
    freeState(&other);

    char name[] = "test";
    char flag[] = "--tetra-key";
    char value[] = "1,2,00000000000000000005";
    char* argv[] = {name, flag, value, NULL};
    freeState(&state);
    seed(&opts, &state);
    check(state.tetra_air_keys[0].loaded == 0, "initState clears TETRA keys");
    check(dsd_parse_args(3, argv, &opts, &state, NULL, NULL) == DSD_PARSE_CONTINUE && state.tetra_air_keys[0].loaded
              && state.tetra_air_keys[0].mcc == 1 && state.tetra_air_keys[0].key[9] == 5,
          "CLI --tetra-key loads the key");
    char bad_value[] = "1,2,5";
    char* bad_argv[] = {name, flag, bad_value, NULL};
    static dsd_state bad_state;
    static dsd_opts bad_opts;
    seed(&bad_opts, &bad_state);
    check(dsd_parse_args(3, bad_argv, &bad_opts, &bad_state, NULL, NULL) == DSD_PARSE_ERROR,
          "CLI --tetra-key refuses a short key");
    freeState(&bad_state);
    freeState(&state);

    /* Both new forms through the command line, the = spelling too. */
    char named[] = "1,2,00000000000000000005,tea2";
    char reduced[] = "--tetra-key=1,2,DEADBEEF,la=3,cc=4,carrier=5";
    char* new_argv[] = {name, flag, named, reduced, NULL};
    seed(&opts, &state);
    check(dsd_parse_args(4, new_argv, &opts, &state, NULL, NULL) == DSD_PARSE_CONTINUE
              && state.tetra_air_keys[0].alg == 2U && state.tetra_air_keys[1].kind == DSD_TETRA_AIR_KEY_TEA1_REDUCED
              && state.tetra_air_keys[1].key[0] == 0xDE && state.tetra_air_keys[1].carrier == 5,
          "CLI --tetra-key takes a named algorithm and a reduced key");
    freeState(&state);
}

/* What --tetra-key prints for each argument it takes, refused or loaded: @p argc arguments after the program name. */
static int
tetra_key_cli_output(char** args, int argc, char* out, size_t out_size) {
    static dsd_state state;
    static dsd_opts opts;
    char name[] = "test";
    char* argv[8] = {name};
    for (int i = 0; i < argc && i < 7; i++) {
        argv[i + 1] = args[i];
    }
    seed(&opts, &state);
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "tetra_key_cli") != 0) {
        freeState(&state);
        return -1;
    }
    const int rc = dsd_parse_args(argc + 1, argv, &opts, &state, NULL, NULL);
    (void)dsd_test_capture_stderr_end(&cap);
    freeState(&state);
    return dsd_test_capture_stderr_read(&cap, out, out_size) == 0 ? rc : -1;
}

/* A refused --tetra-key names the grammar and its limits, never the key it was given; a loaded one prints nothing of
 * it either. */
static void
test_tetra_air_key_output(void) {
    static char out[4096];
    char flag[] = "--tetra-key";
    char bad_reduced[] = "1,2,DEADBEEF,la=3,cc=64,carrier=5";
    char* refused[] = {flag, bad_reduced};
    check(tetra_key_cli_output(refused, 2, out, sizeof out) == DSD_PARSE_ERROR, "a bad reduced key is refused");
    check(strstr(out, "--tetra-key requires") != NULL && strstr(out, "la=") != NULL && strstr(out, "16 keys") != NULL,
          "the refusal names both forms and the table size");
    check(strstr(out, "DEADBEEF") == NULL && strstr(out, "deadbeef") == NULL, "the refusal never echoes the key");

    char bad_ck[] = "1,2,0123456789ABCDEF0123,tea4";
    char* refused_ck[] = {flag, bad_ck};
    check(tetra_key_cli_output(refused_ck, 2, out, sizeof out) == DSD_PARSE_ERROR && strstr(out, "0123456789") == NULL,
          "a refused 80-bit key is not echoed");

    char good_reduced[] = "1,2,CAFEF00D,la=3,cc=4,carrier=5";
    char good_ck[] = "1,2,0123456789ABCDEF0123,tea2";
    char* loaded[] = {flag, good_reduced, flag, good_ck};
    check(tetra_key_cli_output(loaded, 4, out, sizeof out) == DSD_PARSE_CONTINUE, "both forms load");
    check(strstr(out, "CAFEF00D") == NULL && strstr(out, "cafef00d") == NULL && strstr(out, "0123456789") == NULL,
          "loading prints no key");
}

/* The Hytera OTA key is session material: a global replacement of the decryption keys (DSD_APP_CMD_DECRYPTION_APPLY,
   a direct key or none at all), with no scan row's keys active and with one active (which replaces the baseline), a
   direct key set while a row is active, and the row's own keys going in and out, all leave it as it was. */
/* 1 when @p state still holds the session's OTA key @p ota. */
static int
ota_key_kept(const dsd_state* state, const uint8_t ota[16]) {
    return state->dmr_hytera_ota_key_present == 1U
           && memcmp(state->dmr_hytera_ota_key, ota, sizeof state->dmr_hytera_ota_key) == 0;
}

static void
test_global_replacement_keeps_hytera_ota_key(void) {
    static const uint8_t ota[16] = {0xC0, 0xFF, 0xEE, 0x11, 0x22, 0x33, 0x44, 0x55,
                                    0x66, 0x77, 0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD};
    dsd_state* const state = (dsd_state*)calloc(1, sizeof(dsd_state));
    dsd_opts* const opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    check(state != NULL && opts != NULL, "OTA: fixtures allocated");
    if (state == NULL || opts == NULL) {
        free(state);
        free(opts);
        return;
    }
    for (int with_row = 0; with_row <= 1; with_row++) {
        for (int source = 0; source <= 1; source++) {
            seed(opts, state);
            dsd_key_set_dmr_ota(state, ota);
            dsd_key_set row = {0};
            if (with_row) {
                check(dsd_key_set_load_direct(&row, NULL, "51") == DSD_KEY_DIRECT_OK, "OTA: row prepared");
                row.keyloader = 1;
                check(dsd_scan_keys_enter(state, &row) == 1, "OTA: keyed row entered");
            }
            dsd_app_decryption_payload p = {0};
            p.request_id = 2001U + (uint32_t)(with_row * 2 + source);
            p.session_generation = dsd_app_command_session_generation();
            p.fields = DSD_APP_DECRYPTION_MATERIAL;
            p.source = source ? DSD_APP_KEY_SOURCE_DIRECT : DSD_APP_KEY_SOURCE_NONE;
            p.key_type = DSD_APP_KEY_TYPE_BASIC;
            DSD_SNPRINTF(p.value, sizeof(p.value), "%s", "73");
            check(dsd_app_command_submit(DSD_APP_CMD_DECRYPTION_APPLY, &p, sizeof(p)) > 0, "OTA: replacement queued");
            dsd_app_drain_cmds(opts, state);
            dsd_app_decryption_result result = {0};
            check(dsd_app_decryption_result_get(&result) && result.request_id == p.request_id
                      && result.status == DSD_APP_KEY_APPLIED,
                  "OTA: replacement applied");
            /* With a row active the row's key stays in effect and the replacement goes to the baseline. */
            check(with_row ? state->scan_keys_active_set != 0 && state->K == 51U
                                 && state->scan_keys_baseline.scalars.K == (source ? 73U : 0U)
                           : state->K == (source ? 73U : 0U),
                  "OTA: the replacement reached the keys");
            check(ota_key_kept(state, ota), "OTA: a global key replacement keeps the session's OTA key");
            if (with_row) {
                dsd_app_key_direct_payload direct = {DSD_APP_KEY_TYPE_BASIC, "74"};
                check(dsd_app_command_submit(DSD_APP_CMD_KEY_DIRECT_SET, &direct, sizeof direct) > 0,
                      "OTA: direct key queued");
                DSD_SECURE_ZERO(&direct, sizeof direct);
                dsd_app_drain_cmds(opts, state);
                check(state->K == 51U && state->scan_keys_baseline.scalars.K == 74U,
                      "OTA: the direct key reached the baseline under the row");
                check(ota_key_kept(state, ota), "OTA: a direct key keeps the session's OTA key");
                dsd_scan_keys_leave(state);
                check(state->scan_keys_active_set == 0 && state->K == 74U,
                      "OTA: leaving the row restores the baseline");
            }
            check(ota_key_kept(state, ota), "OTA: leaving the row keeps the session's OTA key");
            DSD_SECURE_ZERO(&p, sizeof(p));
            dsd_key_set_free(&row);
            freeState(state);
            check(state->dmr_hytera_ota_key_present == 0U && state->dmr_hytera_ota_key[0] == 0U,
                  "OTA: freeState wipes it");
        }
    }
    free(state);
    free(opts);
}

static void
test_retained_decryption_request(void) {
    static dsd_state state;
    static dsd_opts opts;
    seed(&opts, &state);
    state.K = 19;
    state.M = 0x24;
    state.keyloader = 1;
    DSD_SNPRINTF(state.key_profile_ref, sizeof(state.key_profile_ref), "%s", "existing-profile");
    dsd_app_decryption_payload p = {0};
    p.request_id = 1001;
    p.session_generation = dsd_app_command_session_generation();
    check(p.session_generation != 0, "live session has a command generation");
    check(dsd_app_command_submit(DSD_APP_CMD_DECRYPTION_APPLY, &p, sizeof(p)) > 0, "unchanged request queued");
    dsd_app_drain_cmds(&opts, &state);
    dsd_app_decryption_result result = {0};
    check(dsd_app_decryption_result_get(&result) && result.request_id == p.request_id
              && result.status == DSD_APP_KEY_APPLIED,
          "retained no-op result");
    check(state.K == 19 && state.M == 0x24 && state.keyloader == 1
              && strcmp(state.key_profile_ref, "existing-profile") == 0,
          "unchanged request preserves keys, loader and force");
    p.request_id++;
    p.fields = DSD_APP_DECRYPTION_MATERIAL | DSD_APP_DECRYPTION_MAP | DSD_APP_DECRYPTION_FORCE;
    p.source = DSD_APP_KEY_SOURCE_DIRECT_OVERLAY;
    p.key_type = DSD_APP_KEY_TYPE_BASIC;
    p.force = 0x21;
    DSD_SNPRINTF(p.value, sizeof(p.value), "%s", "73");
    DSD_SNPRINTF(p.map_file, sizeof(p.map_file), "%s", "dsd-neo-missing-map-fixture.csv");
    check(dsd_app_command_submit(DSD_APP_CMD_DECRYPTION_APPLY, &p, sizeof(p)) > 0, "invalid map request queued");
    dsd_app_drain_cmds(&opts, &state);
    dsd_app_decryption_result_get(&result);
    check(result.status == DSD_APP_KEY_FILE_ERROR && state.K == 19 && state.M == 0x24 && state.keyloader == 1,
          "failed preparation preserves all prior fields");
    p.request_id++;
    p.fields &= ~DSD_APP_DECRYPTION_MAP;
    p.map_file[0] = '\0';
    check(dsd_app_command_submit(DSD_APP_CMD_DECRYPTION_APPLY, &p, sizeof(p)) > 0, "valid defaults request queued");
    dsd_app_drain_cmds(&opts, &state);
    dsd_app_decryption_result_get(&result);
    check(result.status == DSD_APP_KEY_APPLIED && state.K == 73 && state.M == 0x21 && state.keyloader == 0,
          "decoder-owned completion applies changed fields");
    dsd_app_command_session_set_open(0);
    dsd_app_command_session_set_open(1);
    p.request_id++;
    DSD_SNPRINTF(p.value, sizeof(p.value), "%s", "92");
    check(dsd_app_command_submit(DSD_APP_CMD_DECRYPTION_APPLY, &p, sizeof(p)) > 0,
          "old session request admitted for validation");
    dsd_app_drain_cmds(&opts, &state);
    dsd_app_decryption_result_get(&result);
    check(result.status == DSD_APP_KEY_STALE && state.K == 73, "old session cannot mutate the replacement session");
    p.session_generation = dsd_app_command_session_generation();
    p.request_id++;
    check(dsd_app_command_submit(DSD_APP_CMD_DECRYPTION_APPLY, &p, sizeof(p)) > 0, "pending request queued");
    dsd_app_command_session_set_open(0);
    dsd_app_decryption_result_get(&result);
    check(result.request_id == p.request_id && result.status == DSD_APP_KEY_CANCELLED && state.K == 73,
          "session close retains cancellation without mutation");
    DSD_SECURE_ZERO(&p, sizeof(p));
    freeState(&state);
}

/* A live decryption request's profile reference (issue #1037 B4) is the one reference grammar, or empty for none: one
   outside it ("-x", an option's name, a space, a '.') is refused as invalid at the queue, whoever built the payload,
   and changes nothing; a valid one and an empty one apply. */
static void
test_decryption_request_profile_ref(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        check(0, "profile ref: out of memory");
        return;
    }
    seed(opts, state);
    dsd_app_command_session_set_open(1);
    DSD_SNPRINTF(state->key_profile_ref, sizeof(state->key_profile_ref), "%s", "existing-profile");

    static const struct {
        const char* ref;
        int applied;
    } rows[] = {
        {"-x", 0}, {"--print-config", 0}, {"a b", 0}, {"a.b", 0}, {"site-A_1", 1}, {"", 1},
    };

    dsd_app_decryption_payload p = {0};
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        DSD_MEMSET(&p, 0, sizeof(p));
        p.request_id = 2001U + (uint64_t)i;
        p.session_generation = dsd_app_command_session_generation();
        p.fields = DSD_APP_DECRYPTION_MATERIAL;
        p.source = DSD_APP_KEY_SOURCE_DIRECT;
        p.key_type = DSD_APP_KEY_TYPE_BASIC;
        DSD_SNPRINTF(p.value, sizeof(p.value), "%s", "42");
        DSD_SNPRINTF(p.profile_ref, sizeof(p.profile_ref), "%s", rows[i].ref);
        char before[sizeof state->key_profile_ref];
        DSD_MEMCPY(before, state->key_profile_ref, sizeof before);
        const unsigned long long k_before = state->K;
        check(dsd_app_command_submit(DSD_APP_CMD_DECRYPTION_APPLY, &p, sizeof(p)) > 0, "profile ref: request queued");
        dsd_app_drain_cmds(opts, state);
        dsd_app_decryption_result result = {0};
        const int got = dsd_app_decryption_result_get(&result) && result.request_id == p.request_id;
        if (rows[i].applied) {
            check(got && result.status == DSD_APP_KEY_APPLIED && strcmp(state->key_profile_ref, rows[i].ref) == 0
                      && state->K == 42U,
                  "profile ref: a reference in the grammar, or none, applies");
        } else {
            check(got && result.status == DSD_APP_KEY_INVALID
                      && memcmp(state->key_profile_ref, before, sizeof before) == 0 && state->K == k_before,
                  "profile ref: a reference outside the grammar is refused and changes nothing");
        }
    }
    DSD_SECURE_ZERO(&p, sizeof(p));
    dsd_app_frontend_runtime_stop();
    freeState(state);
    free(state);
    free(opts);
}

/* ---- A live key change for the target on air keeps each key type to its family (issue #890) ---- */

/* The class of the fake target on air, and how many keys the fake coordinator installed for it. */
static unsigned int g_target_key_mode;
static int g_target_key_installs;

/* The coordinator's material rule for the target on air (validate_target_decryption() in trunk_scan.c): a key set
   the target's class takes is installed. */
static int
fake_target_decryption_apply(dsd_opts* opts, dsd_state* state, const char* target_id, uint64_t generation,
                             uint32_t fields, const dsd_key_set* keys, const dsd_dmr_key_map* map, int force) {
    (void)opts;
    (void)state;
    (void)target_id;
    (void)generation;
    (void)map;
    (void)force;
    if ((fields & DSD_TRUNK_KEY_MATERIAL) && !dsd_scan_keys_compatible(keys, g_target_key_mode)) {
        return DSD_TRUNK_KEY_INVALID;
    }
    g_target_key_installs++;
    return DSD_TRUNK_KEY_APPLIED;
}

/* One target-scoped direct key of @p type and @p value for a target of class @p mode; returns the result status. */
static int
target_key_apply(dsd_opts* opts, dsd_state* state, unsigned int mode, int type, const char* value) {
    g_target_key_mode = mode;
    g_target_key_installs = 0;
    dsd_app_decryption_payload p = {0};
    p.request_id = 2001U + (uint64_t)type;
    p.session_generation = dsd_app_command_session_generation();
    p.scope = DSD_APP_KEY_SCOPE_TARGET;
    p.fields = DSD_APP_DECRYPTION_MATERIAL;
    p.source = DSD_APP_KEY_SOURCE_DIRECT;
    p.key_type = type;
    p.tune_generation = dsd_trunk_tuning_generation();
    p.key_epoch = state->enc_lockout_key_epoch;
    DSD_SNPRINTF(p.target_id, sizeof p.target_id, "%s", state->trunk_scan_active_id);
    DSD_SNPRINTF(p.value, sizeof p.value, "%s", value);
    dsd_app_decryption_result result = {0};
    const int queued = dsd_app_command_submit(DSD_APP_CMD_DECRYPTION_APPLY, &p, sizeof p) > 0;
    dsd_app_drain_cmds(opts, state);
    const int got = queued && dsd_app_decryption_result_get(&result) && result.request_id == p.request_id;
    DSD_SECURE_ZERO(&p, sizeof p);
    return got ? result.status : 0;
}

/* An M17 key (scrambler or AES) is the session's alone: M17 targets take no key of their own, and no other class
   decodes M17. Flattened, an M17 scrambler of up to four hex digits looks like a dPMR or NXDN scrambler key and an M17
   AES key like any AES key, so the live path refuses the type before it flattens it, as the scan-list parser does;
   a dPMR scrambler key and an NXDN one still apply. */
static void
test_target_key_keeps_m17_types_to_m17(void) {
    static dsd_state state;
    static dsd_opts opts;
    seed(&opts, &state);
    DSD_SNPRINTF(state.trunk_scan_active_id, sizeof state.trunk_scan_active_id, "%s", "dmo");
    dsd_trunk_scan_hooks hooks = {0};
    hooks.decryption_apply = fake_target_decryption_apply;
    dsd_trunk_scan_hooks_set(&hooks);
    static const char k_aes[] = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    int status = target_key_apply(&opts, &state, DSD_SCAN_MODE_DPMR, DSD_APP_KEY_TYPE_M17_SCRAMBLER, "AB");
    check(status != DSD_APP_KEY_APPLIED && g_target_key_installs == 0, "dPMR target refuses an M17 scrambler key");
    status = target_key_apply(&opts, &state, DSD_SCAN_MODE_NXDN96, DSD_APP_KEY_TYPE_M17_SCRAMBLER, "1234");
    check(status != DSD_APP_KEY_APPLIED && g_target_key_installs == 0, "NXDN target refuses an M17 scrambler key");
    status = target_key_apply(&opts, &state, DSD_SCAN_MODE_DMR, DSD_APP_KEY_TYPE_M17_AES, k_aes);
    check(status != DSD_APP_KEY_APPLIED && g_target_key_installs == 0, "DMR target refuses an M17 AES key");
    status = target_key_apply(&opts, &state, DSD_SCAN_MODE_DPMR, DSD_APP_KEY_TYPE_SCRAMBLER, "171");
    check(status == DSD_APP_KEY_APPLIED && g_target_key_installs == 1, "dPMR target takes its scrambler key");
    status = target_key_apply(&opts, &state, DSD_SCAN_MODE_NXDN96, DSD_APP_KEY_TYPE_SCRAMBLER, "4660");
    check(status == DSD_APP_KEY_APPLIED && g_target_key_installs == 1, "NXDN target takes its scrambler key");
    dsd_trunk_scan_hooks_set(NULL);
    freeState(&state);
}

/* ---- The talkgroup key autoload against every other writer of the working key (issue #834) ---- */

#define AUTOLOAD_TG          123U
#define AUTOLOAD_TG_KEY      0x33ULL /* also Basic Privacy key 51 */
#define AUTOLOAD_UNKEYED_TG  456U
#define AUTOLOAD_OPERATOR_BP 70ULL

/* The talkgroup key autoload holds the working key: the operator's own Basic Privacy key @p operator_k (no Hytera key)
   was replaced by talkgroup 123's imported key 0x33 on slot 0, as a frame of that talkgroup's call leaves it. */
static void
autoload_seed(dsd_opts* opts, dsd_state* state, unsigned long long operator_k) {
    seed(opts, state);
    state->K = operator_k;
    state->basic_key_present = 1U;
    state->H = state->K1 = state->K2 = state->K3 = state->K4 = 0ULL;
    state->hytera_key_segments = 0U;
    const uint32_t cell = keyring_dmr_tg_key_cell(AUTOLOAD_TG);
    state->rkey_array[cell] = AUTOLOAD_TG_KEY;
    state->rkey_array_loaded[cell] = 1U;
    uint32_t from = 0U;
    check(keyring_dmr_tg_autoload_apply(state, 0U, AUTOLOAD_TG, &from) == 1 && dsd_dmr_tg_autoload_holds(state)
              && state->H == AUTOLOAD_TG_KEY && state->K == AUTOLOAD_TG_KEY,
          "the autoload keys talkgroup 123's call");
}

/* The Basic Privacy and Hytera working key a writer is to leave. */
typedef struct {
    unsigned long long k;
    unsigned long long h;
    unsigned long long k1;
    uint8_t segments;
} autoload_key;

static int
autoload_key_is(const dsd_state* state, const autoload_key* want) {
    return state->K == want->k && state->basic_key_present == 1U && state->H == want->h && state->K1 == want->k1
           && state->hytera_key_segments == want->segments;
}

/* After @p what wrote the working key, whatever its value, the autoload owns it no more: the key written is @p want, a
   capture (a scan's saved keys, a profile save) takes it, and a call on a talkgroup with no key leaves it alone. */
static void
autoload_released(dsd_state* state, const char* what, const autoload_key* want) {
    char label[224];
    DSD_SNPRINTF(label, sizeof label, "%s: the key written is the one expected", what);
    check(autoload_key_is(state, want), label);
    DSD_SNPRINTF(label, sizeof label, "%s: the autoload holds the working key no more", what);
    check(!dsd_dmr_tg_autoload_holds(state), label);
    dsd_key_set saved = {0};
    DSD_SNPRINTF(label, sizeof label, "%s: a capture takes the key written", what);
    check(dsd_key_set_capture(&saved, state) == 0 && saved.scalars.K == want->k && saved.scalars.H == want->h
              && saved.scalars.K1 == want->k1 && saved.scalars.hytera_key_segments == want->segments,
          label);
    dsd_key_set_free(&saved);
    uint32_t from = 0U;
    (void)keyring_dmr_tg_autoload_apply(state, 0U, AUTOLOAD_UNKEYED_TG, &from);
    DSD_SNPRINTF(label, sizeof label, "%s: a call on a talkgroup with no key keeps the key written", what);
    check(autoload_key_is(state, want), label);
}

/* The working key the autoload installed for talkgroup 123, as a key set's scalars. */
static void
autoload_tg_scalars(dsd_key_set* ks) {
    DSD_MEMSET(ks, 0, sizeof(*ks));
    ks->present = 1;
    ks->scalars.K = AUTOLOAD_TG_KEY;
    ks->scalars.basic_key_present = 1U;
    ks->scalars.H = AUTOLOAD_TG_KEY;
    ks->scalars.K1 = AUTOLOAD_TG_KEY;
    ks->scalars.hytera_key_segments = 1U;
}

static void
autoload_drain(dsd_opts* opts, dsd_state* state, int cmd, const void* payload, size_t size, const char* what) {
    char label[160];
    DSD_SNPRINTF(label, sizeof label, "%s: queued and applied", what);
    check(dsd_app_command_submit(cmd, payload, size) == DSD_APP_COMMAND_SUBMIT_QUEUED
              && dsd_app_drain_cmds(opts, state) == 1,
          label);
}

/* App-control key commands (the terminal menu, the control API): a Basic Privacy, Hytera or AES key, a typed key. */
static void
test_autoload_key_commands(void) {
    static dsd_state state;
    static dsd_opts opts;

    autoload_seed(&opts, &state, AUTOLOAD_OPERATOR_BP);
    const uint32_t basic = (uint32_t)AUTOLOAD_TG_KEY;
    autoload_drain(&opts, &state, DSD_APP_CMD_KEY_BASIC_SET, &basic, sizeof basic, "Basic Privacy key command");
    const autoload_key basic_want = {AUTOLOAD_TG_KEY, 0ULL, 0ULL, 0U};
    autoload_released(&state, "a Basic Privacy key command of the autoload's value", &basic_want);
    freeState(&state);

    autoload_seed(&opts, &state, AUTOLOAD_TG_KEY);

    const struct {
        uint64_t H, K1, K2, K3, K4;
    } hytera = {AUTOLOAD_TG_KEY, AUTOLOAD_TG_KEY, 0U, 0U, 0U};

    autoload_drain(&opts, &state, DSD_APP_CMD_KEY_HYTERA_SET, &hytera, sizeof hytera, "Hytera key command");
    const autoload_key hytera_want = {AUTOLOAD_TG_KEY, AUTOLOAD_TG_KEY, AUTOLOAD_TG_KEY, 1U};
    autoload_released(&state, "a Hytera key command of the autoload's value", &hytera_want);
    freeState(&state);

    autoload_seed(&opts, &state, AUTOLOAD_OPERATOR_BP);

    const struct {
        uint64_t K1, K2, K3, K4;
    } aes = {1U, 2U, 3U, 4U};

    autoload_drain(&opts, &state, DSD_APP_CMD_KEY_AES_SET, &aes, sizeof aes, "AES key command");
    const autoload_key aes_want = {AUTOLOAD_OPERATOR_BP, 0ULL, 0ULL, 0U};
    autoload_released(&state, "an AES key command (the talkgroup's Basic Privacy key does not stay)", &aes_want);
    freeState(&state);

    /* Basic Privacy 51, talkgroup 123's 0x33 loaded, then HEX 0000000033 typed in overlay mode: every field equals
       what the autoload installed. */
    autoload_seed(&opts, &state, AUTOLOAD_TG_KEY);
    dsd_app_key_direct_payload typed = {0};
    typed.key_type = DSD_APP_KEY_TYPE_HEX;
    DSD_SNPRINTF(typed.value, sizeof typed.value, "%s", "0000000033");
    autoload_drain(&opts, &state, DSD_APP_CMD_KEY_DIRECT_SET, &typed, sizeof typed, "typed HEX key");
    DSD_SECURE_ZERO(&typed, sizeof typed);
    autoload_released(&state, "a typed HEX key of the autoload's value", &hytera_want);
    freeState(&state);
}

/* A decryption request (the Qt and Android key profiles): a typed key over the keys, and a key replacing them. */
static void
test_autoload_decryption_requests(void) {
    static dsd_state state;
    static dsd_opts opts;
    const autoload_key hytera_want = {AUTOLOAD_TG_KEY, AUTOLOAD_TG_KEY, AUTOLOAD_TG_KEY, 1U};
    for (int replace = 0; replace < 2; replace++) {
        autoload_seed(&opts, &state, AUTOLOAD_TG_KEY);
        dsd_app_decryption_payload p = {0};
        p.request_id = 2001U + (uint64_t)replace;
        p.session_generation = dsd_app_command_session_generation();
        p.fields = DSD_APP_DECRYPTION_MATERIAL;
        p.scope = DSD_APP_KEY_SCOPE_DEFAULTS;
        p.source = replace ? DSD_APP_KEY_SOURCE_DIRECT : DSD_APP_KEY_SOURCE_DIRECT_OVERLAY;
        p.key_type = replace ? DSD_APP_KEY_TYPE_BASIC : DSD_APP_KEY_TYPE_HEX;
        DSD_SNPRINTF(p.value, sizeof p.value, "%s", replace ? "51" : "0000000033");
        autoload_drain(&opts, &state, DSD_APP_CMD_DECRYPTION_APPLY, &p, sizeof p, "decryption request");
        DSD_SECURE_ZERO(&p, sizeof p);
        dsd_app_decryption_result result = {0};
        check(dsd_app_decryption_result_get(&result) && result.status == DSD_APP_KEY_APPLIED,
              "the decryption request is applied");
        const autoload_key basic_want = {AUTOLOAD_TG_KEY, 0ULL, 0ULL, 0U};
        autoload_released(&state,
                          replace ? "a decryption request's key replacing the keys"
                                  : "a decryption request's typed HEX key of the autoload's value",
                          replace ? &basic_want : &hytera_want);
        freeState(&state);
    }
}

/* Key sets installed (a profile, a scoped key set) and a scan row's keys equal to what the autoload installed; the
   scan's leave puts the operator's own key back. */
static void
test_autoload_key_sets(void) {
    static dsd_state state;
    static dsd_opts opts;
    const autoload_key tg_want = {AUTOLOAD_TG_KEY, AUTOLOAD_TG_KEY, AUTOLOAD_TG_KEY, 1U};

    autoload_seed(&opts, &state, AUTOLOAD_TG_KEY);
    dsd_key_set ks;
    autoload_tg_scalars(&ks);
    dsd_key_set_install(&state, &ks);
    autoload_released(&state, "a key set installed with the autoload's key", &tg_want);
    freeState(&state);

    autoload_seed(&opts, &state, AUTOLOAD_OPERATOR_BP);
    check(dsd_scan_keys_enter(&state, &ks) == 1, "a scan row's keys go in");
    autoload_released(&state, "a scan row's keys equal to the autoload's", &tg_want);
    dsd_scan_keys_leave(&state);
    const autoload_key operator_want = {AUTOLOAD_OPERATOR_BP, 0ULL, 0ULL, 0U};
    check(autoload_key_is(&state, &operator_want), "the scan's leave puts the operator's own key back");
    dsd_key_set_free(&ks);
    freeState(&state);

    autoload_seed(&opts, &state, AUTOLOAD_TG_KEY);
    check(dsd_key_apply_direct(&state, DSD_KEY_TYPE_HEX, "0000000033", DSD_KEY_APPLY_OVERLAY) == DSD_KEY_DIRECT_OK,
          "a direct HEX key in overlay mode is applied");
    autoload_released(&state, "a direct HEX key in overlay mode of the autoload's value", &tg_want);
    freeState(&state);
}

/* The CLI's -H (a direct key, overlay mode) and -2 (the TYT Basic key, a field of its own) on a state the autoload
   keyed. */
static void
test_autoload_cli_keys(void) {
    static dsd_state state;
    static dsd_opts opts;
    char name[] = "test";

    autoload_seed(&opts, &state, AUTOLOAD_TG_KEY);
    char hex_flag[] = "-H";
    char hex_value[] = "0000000033";
    char* hex_argv[] = {name, hex_flag, hex_value, NULL};
    check(dsd_parse_args(3, hex_argv, &opts, &state, NULL, NULL) == DSD_PARSE_CONTINUE, "-H parses");
    const autoload_key hex_want = {AUTOLOAD_TG_KEY, AUTOLOAD_TG_KEY, AUTOLOAD_TG_KEY, 1U};
    autoload_released(&state, "the CLI's -H of the autoload's value", &hex_want);
    freeState(&state);

    /* -2 is no working key: the autoload holds the talkgroup's until a call on a talkgroup with no key, which puts the
       operator's back, and a capture takes the operator's. The -2 key stays through it all. */
    autoload_seed(&opts, &state, AUTOLOAD_OPERATOR_BP);
    char tyt_flag[] = "-2";
    char tyt_value[] = "33";
    char* tyt_argv[] = {name, tyt_flag, tyt_value, NULL};
    check(dsd_parse_args(3, tyt_argv, &opts, &state, NULL, NULL) == DSD_PARSE_CONTINUE, "-2 parses");
    const autoload_key held = {AUTOLOAD_TG_KEY, AUTOLOAD_TG_KEY, AUTOLOAD_TG_KEY, 1U};
    check(dsd_dmr_tg_autoload_holds(&state) && autoload_key_is(&state, &held),
          "the CLI's -2 leaves the autoload's hold and its key");
    dsd_key_set saved = {0};
    check(dsd_key_set_capture(&saved, &state) == 0 && saved.scalars.K == AUTOLOAD_OPERATOR_BP && saved.scalars.H == 0ULL
              && saved.scalars.hytera_key_segments == 0U,
          "a capture beside -2 takes the operator's key, no word of the -2 key");
    dsd_key_set_free(&saved);
    uint32_t from = 0U;
    (void)keyring_dmr_tg_autoload_apply(&state, 0U, AUTOLOAD_UNKEYED_TG, &from);
    const autoload_key operator_key = {AUTOLOAD_OPERATOR_BP, 0ULL, 0ULL, 0U};
    check(!dsd_dmr_tg_autoload_holds(&state) && autoload_key_is(&state, &operator_key),
          "a call on a talkgroup with no key puts the operator's key back beside -2");
    check(state.tyt_bp == 1 && state.tyt_bp_key == 0x33U, "the -2 key stays through the autoload's changes");
    freeState(&state);
}

int
main(void) {
    bootstrap_snapshot_secrets();
    stopped_session_snapshot_keeps_no_key();
    snapshot_wipes_nxdn_key_register();
    stopped_session_opts_snapshot_keeps_no_api_key();
    zero_key_voice();
    presence_follows_material();
    test_tetra_air_keys();
    test_tetra_air_key_output();
    test_global_replacement_keeps_hytera_ota_key();
    test_target_key_keeps_m17_types_to_m17();
    static dsd_state state;
    static dsd_opts opts;
    const int types[] = {0, 1, 1, 1, 2, 3};
    const size_t widths[] = {1, 10, 32, 64, 2, 5};
    const char* flags[] = {"-b", "-H", "-H", "-H", "-1", "-R"};
    for (size_t i = 0; i < 6; ++i) {
        char value[72] = {0};
        if (types[i] == 1) {
            DSD_MEMSET(value, '1', widths[i]);
        } else {
            DSD_SNPRINTF(value, sizeof value, "%s", types[i] == 0 ? "0" : types[i] == 2 ? "AB" : "32767");
        }
        for (int path = 0; path < 3; ++path) {
            seed(&opts, &state);
            if (path == 0) {
                check(dsd_key_apply_direct(&state, (dsd_key_type)types[i], value, DSD_KEY_APPLY_OVERLAY)
                          == DSD_KEY_DIRECT_OK,
                      "helper accepts type");
                dsd_key_apply_mute_policy(&opts, &state);
            } else if (path == 1) {
                char name[] = "test";
                char flag[3];
                DSD_SNPRINTF(flag, sizeof flag, "%s", flags[i]);
                char* argv[] = {name, flag, value, NULL};
                check(dsd_parse_args(3, argv, &opts, &state, NULL, NULL) == DSD_PARSE_CONTINUE, "CLI accepts type");
            } else {
                dsd_app_key_direct_payload payload = {0};
                payload.key_type = types[i];
                DSD_SNPRINTF(payload.value, sizeof payload.value, "%s", value);
                check(dsd_app_command_submit(DSD_APP_CMD_KEY_DIRECT_SET, &payload, sizeof payload)
                          == DSD_APP_COMMAND_SUBMIT_QUEUED,
                      "queue accepts type");
                DSD_SECURE_ZERO(&payload, sizeof payload);
                check(dsd_app_drain_cmds(&opts, &state) == 1, "queue drains type");
            }
            expected(&opts, &state, types[i], widths[i]);
            check(dsd_key_apply_direct(&state, (dsd_key_type)types[i], value, DSD_KEY_APPLY_REPLACE)
                      == DSD_KEY_DIRECT_OK,
                  "replace accepts each type");
            check(state.rkey_array[7] == 0 && state.rkey_array_loaded[7] == 0, "each replacement clears keyring");
            check(state.K == 0 && (types[i] == 2 || types[i] == 3 || state.R == 0),
                  "replacement clears unrelated scalars");
            freeState(&state);
        }
        DSD_SECURE_ZERO(value, sizeof value);
    }
    // Every width accepts zero through startup and live entry, with the same mute rule.
    for (size_t i = 0; i < 6; ++i) {
        for (int path = 0; path < 2; ++path) {
            seed(&opts, &state);
            dsd_app_key_direct_payload zero = {0};
            zero.key_type = types[i];
            DSD_MEMSET(zero.value, '0', types[i] == 1 ? widths[i] : 1);
            if (path == 0) {
                char name[] = "test";
                char flag[3];
                DSD_SNPRINTF(flag, sizeof flag, "%s", flags[i]);
                char* argv[] = {name, flag, zero.value, NULL};
                check(dsd_parse_args(3, argv, &opts, &state, NULL, NULL) == DSD_PARSE_CONTINUE, "zero CLI accepted");
            } else {
                dsd_app_command_submit(DSD_APP_CMD_KEY_DIRECT_SET, &zero, sizeof zero);
                dsd_app_drain_cmds(&opts, &state);
            }
            check(opts.dmr_mute_encL == 1 && opts.dmr_mute_encR == 1, "all zero types share mute policy");
            check((types[i] != 0 || state.K == 0) && (types[i] != 1 || state.K1 == 0) && (types[i] < 2 || state.R == 0),
                  "zero scalar installed");
            DSD_SECURE_ZERO(&zero, sizeof zero);
            freeState(&state);
        }
    }
    seed(&opts, &state);
    check(dsd_key_apply_direct(&state, DSD_KEY_TYPE_BASIC, "256", DSD_KEY_APPLY_REPLACE) == DSD_KEY_DIRECT_INVALID_DEC,
          "bad decimal reason");
    check(state.K == 17 && state.rkey_array[7] == 29, "failure is atomic");
    check(dsd_key_apply_direct(&state, DSD_KEY_TYPE_BASIC, "0", DSD_KEY_APPLY_REPLACE) == DSD_KEY_DIRECT_OK,
          "replace accepted");
    check(state.K == 0 && state.R == 0 && state.RR == 0 && state.rkey_array_loaded[7] == 0 && state.rkey_array[7] == 0,
          "replace clears other keys");
    dsd_key_set row = {0};
    check(dsd_key_set_load_direct(&row, NULL, "51") == DSD_KEY_DIRECT_OK, "row prepared");
    row.keyloader = 1;
    check(dsd_scan_keys_enter(&state, &row) == 1, "keyed row entered");
    dsd_app_key_direct_payload payload = {DSD_APP_KEY_TYPE_BASIC, "73"};
    dsd_app_command_submit(DSD_APP_CMD_KEY_DIRECT_SET, &payload, sizeof payload);
    DSD_SECURE_ZERO(&payload, sizeof payload);
    dsd_app_drain_cmds(&opts, &state);
    check(state.K == 51 && state.scan_keys_baseline.scalars.K == 73, "live change updates baseline under row");
    check(state.keyloader == 1, "live scalar edit preserves active keyloader");
    dsd_scan_keys_leave(&state);
    check(state.K == 73, "unkeyed hop restores updated baseline");
    dsd_scan_keys_enter(&state, &row);
    check(state.K == 51, "keyed hop restores row");
    dsd_scan_keys_leave(&state);
    check(state.K == 73, "second unkeyed hop retains change");
    dsd_key_set_free(&row);
    freeState(&state);
    for (int mode = 0; mode < 3; ++mode) {
        for (int path = 0; path < 3; ++path) {
            seed(&opts, &state);
            if (path == 0) {
                check(dsd_key_apply_force(&state, mode) == DSD_KEY_DIRECT_OK, "force helper");
            } else if (path == 1) {
                char name[] = "test";
                char flag[] = "-4";
                if (mode == 2) {
                    flag[1] = '0';
                }
                char* argv[] = {name, mode ? flag : NULL, NULL};
                check(dsd_parse_args(mode ? 2 : 1, argv, &opts, &state, NULL, NULL) == DSD_PARSE_CONTINUE, "force CLI");
            } else {
                dsd_app_command_set_i32(DSD_APP_CMD_FORCE_KEY_SET, mode);
                dsd_app_drain_cmds(&opts, &state);
            }
            check(state.M == (mode == 2 ? 0x21 : mode), "force expected state");
            freeState(&state);
        }
    }
    test_retained_decryption_request();
    test_decryption_request_profile_ref();
    test_autoload_key_commands();
    test_autoload_decryption_requests();
    test_autoload_key_sets();
    test_autoload_cli_keys();
    test_m17_key_widths();
    return failures ? 1 : 0;
}
