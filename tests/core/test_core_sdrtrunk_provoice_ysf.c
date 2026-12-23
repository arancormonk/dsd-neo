// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* -r of the two SDRTrunk exports that go through no key code: EDACS ProVoice (IMBE 7100x4400, 42 hex digits a frame)
 * and YSF (AMBE+2 half rate, 18, or IMBE full rate, 36). What each frame decodes to, which frames each output takes,
 * how the call is named, and which files are refused. Their recordings, journal and exports are in CORE_WAV_JOURNAL. */

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/fec/block_codes.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/log.h>
#include <sndfile.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "core/file/mbe_file_internal.h"
#include "core/file/sdrtrunk_test_support.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "sdrtrunk_provoice_clear_call.h"
#include "test_support.h"

static int
expect_int(const char* tag, long long got, long long want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %lld want %lld\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_str(const char* tag, const char* got, const char* want) {
    if (strcmp(got, want) != 0) {
        DSD_FPRINTF(stderr, "%s: got \"%s\" want \"%s\"\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_has(const char* tag, const char* text, const char* part, int want) {
    if ((strstr(text, part) != NULL) != (want != 0)) {
        DSD_FPRINTF(stderr, "%s: \"%s\" %s \"%s\"\n", tag, text, want ? "lacks" : "holds", part);
        return 1;
    }
    return 0;
}

/* --- One playback --- */

typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    char dir[DSD_TEST_PATH_MAX];
    dsd_mbe_file_result result;
} play_rig;

/* The last line the run logged that names the played file. */
static char g_last_log[512];

static void
log_tap(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)level;
    (void)ctx;
    if (text != NULL && strstr(text, "SDRTrunk MBE file") != NULL) {
        DSD_SNPRINTF(g_last_log, sizeof g_last_log, "%s", text);
    }
}

static int
remove_entry(const char* name, void* user) {
    char path[DSD_TEST_PATH_MAX * 2];
    if (dsd_test_path_join(path, sizeof path, (const char*)user, name) == 0) {
        (void)remove(path);
    }
    return 0;
}

static int
rig_open(play_rig* r) {
    DSD_MEMSET(r, 0, sizeof *r);
    r->opts = (dsd_opts*)calloc(1, sizeof(*r->opts));
    r->state = (dsd_state*)calloc(1, sizeof(*r->state));
    if (r->opts == NULL || r->state == NULL || !dsd_test_mkdtemp(r->dir, sizeof r->dir, "dsdneo_sdrtrunk_pv_ysf")) {
        DSD_FPRINTF(stderr, "rig: setup failed\n");
        exit(2);
    }
    dsd_decode_clock_use_test(1800000000ULL * 1000000000ULL);
    initOpts(r->opts);
    initState(r->state);
    InitAllFecFunction();
    r->opts->playfiles = 1;
    r->opts->audio_out = 0;
    r->opts->audio_out_type = 9;
    g_last_log[0] = '\0';
    return 0;
}

static void
rig_close(play_rig* r) {
    freeState(r->state);
    free(r->state);
    free(r->opts);
    (void)dsd_dir_list(r->dir, remove_entry, r->dir);
    (void)dsd_test_rmdir(r->dir);
    dsd_decode_clock_use_system();
}

/* Plays @p json on @p r as one file, the earlier file's call left on the slot as the reader finds it. */
static int
rig_play(play_rig* r, const char* json) {
    FILE* in = tmpfile();
    if (in == NULL || fputs(json, in) < 0) {
        DSD_FPRINTF(stderr, "rig: input failed\n");
        exit(2);
    }
    r->opts->mbe_in_f = in;
    r->result = dsd_sdrtrunk_json_play(r->opts, r->state, in, "call.mbe", DSD_SDRTRUNK_CALLER_DIRECT, NULL);
    r->opts->mbe_in_f = NULL;
    (void)fclose(in);
    return 0;
}

/* --- Golden vectors --- */

enum { GOLDEN_PARAMS = 23 };

typedef struct {
    const char* hex;                  /* the frame as an export carries it */
    const char params[GOLDEN_PARAMS]; /* its parameter bits as -Z prints them: 88 IMBE, or 49 AMBE in 56 */
} golden_frame;

/* The frame bits of tests/fixtures/iq/provoice.iq from its second frame on (the live decoder reads the first past), as
   a symbol capture holds them, made into "hex" values by SDRTrunk's VoiceMessage.getIMBEFrames(). The parameters are
   the live decode's of the fixture; and JMBE's (CorrectedProVoiceFrame) but for the last three, whose Hamming words a
   bit error damaged: JMBE inverts another bit there than the one the code's generator names. */
static const golden_frame k_golden_provoice[] = {
    {"26A640E07B9448CAC411D4F8849E0040900047F3CC", "9A60C9BA7394FFF6679FC4"},
    {"F1BE40FEDB01C3D594CDDCE82EAE005EF20039C22E", "9DF2282F3B0DFFFCE88738"},
    {"F1BE40A847265E90126D8C38BEAC00CD320005B490", "9E62D8FF6302FFF0125B40"},
    {"26A6405E47E3104044E745F4849E00595800554644", "99D80913F7DAFFFF44C554"},
    {"26A640024EB374EAA0606AB8149C0034B800689B9C", "99F25ABA6044FFF873B22C"},
    {"D0D140E8CE8BD2882A0872DEAE6E001D3A008BAC74", "A1D9C3EABA15E2F15C6BA2"},
    {"26A64048B7E7D0FEC28FA77A849E004FF800BAEF34", "995839AC7DCFFFFD59EEBA"},
    {"2934C0499CC64DF776DEE7D09D6600FBB000392370", "C970978284C412021D8938"},
    {"2934C01FD8A6C10E08143332AC46000E10009EAFCE", "C96828CCBDD20008E7EAF2"},
    {"F1BE407EAD761A0996D0C494BEAC00C06A004A3086", "9E4B8832CBECFFF3C218A4"},
    {"2934C0AE573E78B9E073433C3C4C005DB80041142E", "C90FE33B3D850004E85104"},
    {"10B78040539CA0CF6826CA8E04F600AD400052A9AA", "79AFE18A7D318004AB2A94"},
};

/* The voice frames of tests/fixtures/iq/ysf.iq (V/D mode 2) from the first the live decoder takes, made into 72-bit
   frames by SDRTrunk's YSFMessageFactory and VoiceVDMode2; the parameters are JMBE's (CorrectedAMBEFrame) and the live
   decode's of the fixture. */
static const golden_frame k_golden_ysf_vd2[] = {
    {"87D06741F010BEB3BE", "A0875D7ECB5700"}, {"938D0204E079376EA2", "B0992D7FA07800"},
    {"E2CD4421E211F62F3B", "B0811C7E227380"}, {"97F9076B7D149E3D1C", "B1409831EBD700"},
    {"8AEAC1526C9DD59741", "F87ED1080C7E80"}, {"E14D2352C04CFBA6FB", "90957D7EAC1980"},
    {"910D663080143EA665", "908B5D7DA45080"}, {"910C467296034F8675", "90823DAD852980"},
    {"C37E0215A218EBD58B", "909BB762C64E80"}, {"A01C6411A5606FD276", "908AB16E468D00"},
};

/* V/D mode 1 sends the vocoder's own frames, channel code included: five real voice frames (the voice of KD0WY_DT1 in
   SDRTrunk's YSFTestVectors.java, GPL-3.0-or-later, Copyright (C) 2014-2026 Dennis Sheirer) put in a V/D mode 1
   frame's voice channels with 0 to 3 of their protected bits inverted, and cut out by SDRTrunk's extractFrames() and
   VoiceVDMode1. The parameters are JMBE's. */
static const golden_frame k_golden_ysf_vd1[] = {
    {"EA53C03326D63212B6", "C82207EE665500"}, {"1979C674477B2BC49D", "D81B94E1E4E980"},
    {"864DE01264E249C567", "D8270986240A80"}, {"887BC750477F0B96BB", "D8175DAE6CED80"},
    {"6FD0916903F7AFABC7", "492526FADAEA80"},
};

/* Voice full rate: the voice of VW_SUB_HEADER and VW_VOICE in the same file (a real transmission's, with its channel
   errors), cut out by SDRTrunk's YSFMessageFactory and VoiceFullRate. The parameters are JMBE's (CorrectedIMBEFrame).
   */
static const golden_frame k_golden_ysf_vw[] = {
    {"2051F9C802CC7C3B100B00B6AAE9BFA289ED", "183E92321E4000240B0052"},
    {"A0CECD38C4844125E39040FA8070AEFA8A1B", "A0465A512A720002555AD1"},
    {"1261BDAA302C035EAA511F769C73C9744FF8", "18603F5F7DCC041FB2FE6A"},
    {"7252DF9433241B3BFC837C977E3D8DB7025F", "18700F1F7BDC04843EEA4B"},
    {"0A83D7CA87CA4B31199D9B6C6244961C0F58", "18515DAD9F38042E5A019A"},
    {"3AA39CD636086380D3110B2A5AD790009DFF", "18515DCDB804C5C395F603"},
    {"2AA3BECAD60E6F96F6337CEE58D098380F59", "1851DC8CFF1C0555982E02"},
};

#define GOLDEN_COUNT(table) ((int)(sizeof(table) / sizeof((table)[0])))

#define K_PV_FRAME          "26A640E07B9448CAC411D4F8849E0040900047F3CC"
#define K_PV_SHORT          "26A640E07B9448CAC411D4F8849E0040900047F3C"
#define K_VD_FRAME          "87D06741F010BEB3BE"
#define K_VW_FRAME          "7252DF9433241B3BFC837C977E3D8DB7025F"
#define K_PV_MI             "0123456789ABCDEF"

#define K_PV_TO             "\"from\":\"5678\",\"to\":\"1234\","
#define K_PV_HEAD(type, ids, encrypted)                                                                                \
    "{\"protocol\":\"EDACS-PROVOICE-IMBE7100\",\"version\":2,\"call_type\":\"" type "\"," ids                          \
    "\"encrypted\":" encrypted ",\"frames\":["
#define K_YSF_HEAD(type, ids)                                                                                          \
    "{\"protocol\":\"YSF\",\"version\":2,\"call_type\":\"" type "\"," ids "\"encrypted\":false,\"frames\":["
#define K_HEX(digits) "{\"time\":1700000000000,\"hex\":\"" digits "\"}"
#define K_MI(digits)  "{\"encryption_mi\":\"" K_PV_MI "\",\"time\":1700000000000,\"hex\":\"" digits "\"}"
#define K_PV          K_HEX(K_PV_FRAME)
#define K_PV_CLEAR    K_PV "," K_PV "," K_PV "," K_PV
#define K_PV_FLAGGED  K_MI(K_PV_FRAME) "," K_PV "," K_PV "," K_PV
#define K_VD          K_HEX(K_VD_FRAME)
#define K_VW          K_HEX(K_VW_FRAME)

/* An export of the frames of @p n tables under @p head. */
static void
golden_json(char* out, size_t cap, const char* head, const golden_frame* frames, int n) {
    size_t len = (size_t)DSD_SNPRINTF(out, cap, "%s", head);
    for (int i = 0; i < n && len < cap; i++) {
        len += (size_t)DSD_SNPRINTF(out + len, cap - len, "%s{\"time\":%lld,\"hex\":\"%s\"}", i > 0 ? "," : "",
                                    1700000000000LL + (long long)i * 20LL, frames[i].hex);
    }
    if (len < cap) {
        (void)DSD_SNPRINTF(out + len, cap - len, "]}");
    }
}

/* The parameter field of the next FRAME line of @p kind in the frame log text at @p *at. */
static int
next_logged(const char** at, const char* kind, char out[GOLDEN_PARAMS]) {
    const char* p = strstr(*at, kind);
    const char* data = p != NULL ? strstr(p, "data=") : NULL;
    out[0] = '\0';
    if (data == NULL) {
        return 0;
    }
    data += 5;
    size_t n = strcspn(data, " \r\n");
    n = n < GOLDEN_PARAMS - 1U ? n : GOLDEN_PARAMS - 1U;
    DSD_MEMCPY(out, data, n);
    out[n] = '\0';
    *at = data;
    return 1;
}

/* Reads the whole of @p path into @p out as text. */
static void
read_text(const char* path, char* out, size_t cap) {
    out[0] = '\0';
    FILE* f = dsd_fopen_existing_regular_file(path, "rb");
    if (f != NULL) {
        out[fread(out, 1, cap - 1U, f)] = '\0';
        (void)fclose(f);
    }
}

static int
golden_case(const char* label, const char* head, const char* kind, const golden_frame* frames, int n, int protocol) {
    static char json[8192];
    static char text[16384];
    char tag[160];
    play_rig r;
    rig_open(&r);
    char log_path[DSD_TEST_PATH_MAX * 2];
    int rc = dsd_test_path_join(log_path, sizeof log_path, r.dir, "frames.log");
    DSD_SNPRINTF(r.opts->frame_log_file, sizeof r.opts->frame_log_file, "%s", log_path);
    golden_json(json, sizeof json, head, frames, n);
    rig_play(&r, json);
    dsd_frame_log_close(r.opts);
    rc |= expect_int(label, r.result.outcome, DSD_MBE_FILE_PLAYED);
    rc |= expect_int(label, (long long)r.result.frames_played, n);
    rc |= expect_int(label, r.result.first_protocol, protocol);
    read_text(log_path, text, sizeof text);
    const char* at = text;
    for (int i = 0; i < n; i++) {
        char got[GOLDEN_PARAMS];
        (void)next_logged(&at, kind, got);
        DSD_SNPRINTF(tag, sizeof tag, "%s: frame %d", label, i);
        rc |= expect_str(tag, got, frames[i].params);
    }
    rig_close(&r);
    return rc;
}

/* Each frame decodes to the parameters JMBE corrects it to, which for the fixtures' frames are the live decode's. */
static int
test_golden_parameters(void) {
    int rc = 0;
    rc |= golden_case("golden ProVoice", K_PV_HEAD("GROUP", K_PV_TO, "false"), "FRAME IMBE", k_golden_provoice,
                      GOLDEN_COUNT(k_golden_provoice), DSD_SDRTRUNK_PROTO_PROVOICE);
    rc |= golden_case("golden YSF V/D2", K_YSF_HEAD("AMBE+2 HALF RATE", ""), "FRAME AMBE", k_golden_ysf_vd2,
                      GOLDEN_COUNT(k_golden_ysf_vd2), DSD_SDRTRUNK_PROTO_YSF);
    rc |= golden_case("golden YSF V/D1", K_YSF_HEAD("AMBE+2 HALF RATE", ""), "FRAME AMBE", k_golden_ysf_vd1,
                      GOLDEN_COUNT(k_golden_ysf_vd1), DSD_SDRTRUNK_PROTO_YSF);
    rc |= golden_case("golden YSF full rate", K_YSF_HEAD("IMBE FULL RATE", ""), "FRAME IMBE", k_golden_ysf_vw,
                      GOLDEN_COUNT(k_golden_ysf_vw), DSD_SDRTRUNK_PROTO_YSF);
    /* The frame's length alone says its codec, whatever "call_type" says. */
    rc |= golden_case("golden YSF full rate marked half", K_YSF_HEAD("AMBE+2 HALF RATE", ""), "FRAME IMBE",
                      k_golden_ysf_vw, GOLDEN_COUNT(k_golden_ysf_vw), DSD_SDRTRUNK_PROTO_YSF);
    return rc;
}

/* --- What each output takes --- */

typedef enum { OUT_SPEAKER = 0, OUT_STATIC_WAV, OUT_CALL_WAV, OUT_MBE, OUT_COUNT } output_kind;

static const char* const k_output_names[OUT_COUNT] = {"speaker", "-w", "-P", "-d"};

typedef struct {
    const char* dir;
    long frames;
    uint32_t sum;           /* of every byte of audio or record, so two runs' content compares */
    unsigned char last[13]; /* the last capture record read */
} capture_total;

static void
sum_bytes(capture_total* total, const unsigned char* bytes, size_t n) {
    for (size_t i = 0; i < n; i++) {
        total->sum = (total->sum ^ bytes[i]) * 16777619U;
    }
}

/* One capture file's records: 13 bytes after an .imc header, 8 after an .amb one. */
static int
count_capture(const char* name, void* user) {
    capture_total* total = (capture_total*)user;
    const size_t len = strlen(name);
    const char* ext = len > 4U ? name + len - 4U : "";
    const size_t record = strcmp(ext, ".imc") == 0 ? 13U : strcmp(ext, ".amb") == 0 ? 8U : 0U;
    char path[DSD_TEST_PATH_MAX * 2];
    FILE* f = NULL;
    if (record != 0U && dsd_test_path_join(path, sizeof path, total->dir, name) == 0) {
        f = dsd_fopen_existing_regular_file(path, "rb");
    }
    if (f != NULL) {
        unsigned char bytes[13];
        (void)fread(bytes, 1, 4U, f);
        while (fread(bytes, 1, record, f) == record) {
            total->frames++;
            sum_bytes(total, bytes, record);
            DSD_MEMCPY(total->last, bytes, record);
        }
        (void)fclose(f);
    }
    return 0;
}

/* Settings a run plays with: none of them may change a ProVoice or YSF call. */
typedef enum { KEYS_NONE = 0, KEYS_FORCED_RC4, KEYS_FORCED_AES, KEYS_BASIC_PRIVACY, KEYS_COUNT } key_setup;

static void
load_keys(dsd_state* state, key_setup keys) {
    if (keys == KEYS_NONE) {
        return;
    }
    state->keyloader = 1;
    state->R = 0x1234567890ULL;
    state->scalar_key_present[0] = 1;
    state->K = 42ULL;
    state->M = keys == KEYS_FORCED_RC4 ? 0x21 : keys == KEYS_FORCED_AES ? 0x25 : 1;
    state->payload_mi = 0x12345678ULL;
}

/* @p json played with only @p out on: the 20 ms frames it took and their sum. Each run is a file of its own. */
static capture_total
play_to(const char* json, output_kind out, key_setup keys, dsd_mbe_file_outcome* outcome) {
    play_rig r;
    rig_open(&r);
    capture_total total = {r.dir, 0, 2166136261U, {0}};
    load_keys(r.state, keys);
    char path[DSD_TEST_PATH_MAX * 2];
    (void)dsd_test_path_join(path, sizeof path, r.dir, out == OUT_SPEAKER ? "speaker.raw" : "voice.wav");
    int fd = -1;
    if (out == OUT_SPEAKER) {
        char raw[DSD_TEST_PATH_MAX];
        fd = dsd_test_mkstemp(raw, sizeof raw, "dsdneo_pv_speaker");
        DSD_SNPRINTF(path, sizeof path, "%s", raw);
        r.opts->audio_out = 1;
        r.opts->audio_out_type = 1;
        r.opts->audio_out_fd = fd;
        r.opts->pulse_digi_out_channels = 1;
        r.opts->pulse_digi_rate_out = 8000;
    } else if (out == OUT_MBE) {
        DSD_SNPRINTF(r.opts->mbe_out_dir, sizeof r.opts->mbe_out_dir, "%s", r.dir);
    } else {
        SF_INFO info;
        DSD_MEMSET(&info, 0, sizeof info);
        info.samplerate = 8000;
        info.channels = out == OUT_STATIC_WAV ? 2 : 1;
        info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;
        r.opts->static_wav_file = out == OUT_STATIC_WAV ? 1 : 0;
        r.opts->dmr_stereo_wav = out == OUT_CALL_WAV ? 1 : 0;
        r.opts->wav_out_f = sf_open(path, SFM_WRITE, &info);
    }
    rig_play(&r, json);
    if (outcome != NULL) {
        *outcome = r.result.outcome;
    }
    if (out == OUT_SPEAKER) {
        r.opts->audio_out_fd = -1;
        (void)dsd_close(fd);
        static unsigned char bytes[1 << 16];
        FILE* f = dsd_fopen_existing_regular_file(path, "rb");
        const size_t n = f != NULL ? fread(bytes, 1, sizeof bytes, f) : 0U;
        if (f != NULL) {
            (void)fclose(f);
        }
        (void)remove(path);
        total.frames = (long)(n / (160U * sizeof(short)));
        sum_bytes(&total, bytes, n);
    } else if (out == OUT_MBE) {
        (void)dsd_dir_list(r.dir, count_capture, &total);
    } else {
        (void)sf_close(r.opts->wav_out_f);
        r.opts->wav_out_f = NULL;
        SF_INFO info;
        DSD_MEMSET(&info, 0, sizeof info);
        SNDFILE* f = sf_open(path, SFM_READ, &info);
        static short pcm[1 << 16];
        const sf_count_t n = f != NULL ? sf_read_short(f, pcm, (sf_count_t)(sizeof pcm / sizeof pcm[0])) : 0;
        total.frames = info.channels > 0 ? (long)(n / info.channels / 160) : 0;
        sum_bytes(&total, (const unsigned char*)pcm, (size_t)n * sizeof(short));
        if (f != NULL) {
            (void)sf_close(f);
        }
    }
    total.dir = NULL;
    rig_close(&r);
    return total;
}

typedef struct {
    const char* label;
    const char* json;
    dsd_mbe_file_outcome outcome;
    long frames; /* the frames that reach each output */
} mute_case;

static const mute_case k_mute_cases[] = {
    {"clear call", K_PV_HEAD("GROUP", K_PV_TO, "false") K_PV_CLEAR "," K_PV_CLEAR "]}", DSD_MBE_FILE_PLAYED, 8},
    {"encrypted call", K_PV_HEAD("GROUP", K_PV_TO, "true") K_PV_FLAGGED "," K_PV_FLAGGED "]}", DSD_MBE_FILE_PLAYED, 0},
    {"encrypted call, first groups unmarked",
     K_PV_HEAD("GROUP", K_PV_TO, "true") K_PV_CLEAR "," K_PV_CLEAR "," K_PV_FLAGGED "]}", DSD_MBE_FILE_PLAYED, 0},
    {"flagged middle group", K_PV_HEAD("GROUP", K_PV_TO, "false") K_PV_CLEAR "," K_PV_FLAGGED "," K_PV_CLEAR "]}",
     DSD_MBE_FILE_PLAYED, 8},
    {"flagged first group", K_PV_HEAD("GROUP", K_PV_TO, "false") K_PV_FLAGGED "," K_PV_CLEAR "]}", DSD_MBE_FILE_PLAYED,
     4},
    {"two flagged groups in a row",
     K_PV_HEAD("GROUP", K_PV_TO, "false") K_PV_CLEAR "," K_PV_FLAGGED "," K_PV_FLAGGED "," K_PV_CLEAR "]}",
     DSD_MBE_FILE_PLAYED, 8},
    /* A lost frame counts as one of its group's four: the group ends where it was sent to. */
    {"malformed frame in a flagged group",
     K_PV_HEAD("GROUP", K_PV_TO, "false") K_MI(K_PV_FRAME) "," K_HEX(K_PV_SHORT) "," K_PV "," K_PV "," K_PV_CLEAR "]}",
     DSD_MBE_FILE_PLAYED, 4},
    {"malformed frame that marks its group",
     K_PV_HEAD("GROUP", K_PV_TO, "false") K_MI(K_PV_SHORT) "," K_PV "," K_PV "," K_PV "," K_PV_CLEAR "]}",
     DSD_MBE_FILE_PLAYED, 4},
    {"malformed frame in a clear group",
     K_PV_HEAD("GROUP", K_PV_TO, "false") K_PV "," K_HEX(K_PV_SHORT) "," K_PV "," K_PV "]}", DSD_MBE_FILE_PLAYED, 3},
    /* An algorithm marks the group as the vector does. */
    {"group marked by an algorithm",
     K_PV_HEAD("GROUP", K_PV_TO, "false") "{\"encryption_algorithm\":1,\"hex\":\"" K_PV_FRAME "\"}," K_PV "," K_PV
                                          "," K_PV "," K_PV_CLEAR "]}",
     DSD_MBE_FILE_PLAYED, 4},
    {"YSF half rate", K_YSF_HEAD("AMBE+2 HALF RATE", "") K_VD "," K_VD "," K_VD "]}", DSD_MBE_FILE_PLAYED, 3},
    {"YSF full rate", K_YSF_HEAD("IMBE FULL RATE", "") K_VW "," K_VW "]}", DSD_MBE_FILE_PLAYED, 2},
    {"YSF of both rates", K_YSF_HEAD("AMBE+2 HALF RATE", "") K_VD "," K_VW "," K_VD "," K_VW "]}", DSD_MBE_FILE_PLAYED,
     4},
    {"YSF with a malformed frame", K_YSF_HEAD("AMBE+2 HALF RATE", "") K_VD "," K_HEX("87D0") "," K_VD "]}",
     DSD_MBE_FILE_PLAYED, 2},
    /* YSF has no encryption: a file that says its call is encrypted is taken at its word. */
    {"YSF marked encrypted",
     "{\"protocol\":\"YSF\",\"version\":2,\"call_type\":\"AMBE+2 HALF RATE\",\"encrypted\":true,\"frames\":[" K_VD
     "," K_VD "]}",
     DSD_MBE_FILE_PLAYED, 0},
    {"YSF with a marked frame", K_YSF_HEAD("AMBE+2 HALF RATE", "") K_VD "," K_MI(K_VD_FRAME) "," K_VD "]}",
     DSD_MBE_FILE_PLAYED, 1},
    /* A ProVoice call whose encryption is not known before its voice is refused. */
    {"ProVoice, encrypted after the frames",
     "{\"protocol\":\"EDACS-PROVOICE-IMBE7100\",\"version\":2,\"call_type\":\"GROUP\",\"frames\":[" K_PV_CLEAR
     "],\"encrypted\":true}",
     DSD_MBE_FILE_NO_CONTENT, 0},
    {"ProVoice, encrypted left out",
     "{\"protocol\":\"EDACS-PROVOICE-IMBE7100\",\"version\":2,\"call_type\":\"GROUP\",\"frames\":[" K_PV_CLEAR "]}",
     DSD_MBE_FILE_NO_CONTENT, 0},
    {"ProVoice, a vector after its hex",
     K_PV_HEAD("GROUP", K_PV_TO, "false") "{\"hex\":\"" K_PV_FRAME "\",\"encryption_mi\":\"" K_PV_MI "\"}," K_PV_CLEAR
                                          "]}",
     DSD_MBE_FILE_NO_CONTENT, 0},
    {"ProVoice, two records",
     K_PV_HEAD("GROUP", K_PV_TO, "false") K_PV_CLEAR "]}" K_PV_HEAD("GROUP", K_PV_TO, "true") K_PV_CLEAR "]}",
     DSD_MBE_FILE_NO_CONTENT, 0},
    {"ProVoice, a record inside another protocol's file",
     "{\"protocol\":\"DMR\",\"version\":2,\"encrypted\":false,\"frames\":[{\"hex\":\"3ABF032D9ADEE4CB50\"}]}" K_PV_HEAD(
         "GROUP", K_PV_TO, "false") K_PV_CLEAR "]}",
     DSD_MBE_FILE_PLAYED_NONSTANDARD, 1},
};

/* Each case's frames through the speaker, -w, -P and -d, each alone; and the same audio and records whatever keys are
   loaded or algorithm is forced. -P takes nothing from a file not in SDRTrunk's shape. */
static int
test_outputs_take_only_clear_frames(void) {
    int rc = 0;
    for (size_t c = 0; c < sizeof k_mute_cases / sizeof k_mute_cases[0]; c++) {
        const mute_case* mc = &k_mute_cases[c];
        for (int out = 0; out < OUT_COUNT; out++) {
            char tag[200];
            dsd_mbe_file_outcome outcome = DSD_MBE_FILE_UNOPENED;
            const capture_total plain = play_to(mc->json, (output_kind)out, KEYS_NONE, &outcome);
            DSD_SNPRINTF(tag, sizeof tag, "%s: outcome (%s)", mc->label, k_output_names[out]);
            rc |= expect_int(tag, outcome, mc->outcome);
            DSD_SNPRINTF(tag, sizeof tag, "%s: frames on %s", mc->label, k_output_names[out]);
            const int unrecorded = out == OUT_CALL_WAV && mc->outcome == DSD_MBE_FILE_PLAYED_NONSTANDARD;
            rc |= expect_int(tag, plain.frames, unrecorded ? 0 : mc->frames);
            if (mc->outcome != DSD_MBE_FILE_PLAYED) {
                continue; /* the other protocol's record does take the keys */
            }
            for (int keys = KEYS_FORCED_RC4; keys < KEYS_COUNT; keys++) {
                const capture_total keyed = play_to(mc->json, (output_kind)out, (key_setup)keys, NULL);
                DSD_SNPRINTF(tag, sizeof tag, "%s: keys %d change nothing on %s", mc->label, keys, k_output_names[out]);
                rc |= expect_int(tag, keyed.frames, plain.frames);
                rc |= expect_int(tag, keyed.sum, plain.sum);
            }
        }
    }
    return rc;
}

/* An export of three messages, the middle one's first frame carrying @p mark (members, each with its comma), in a call
   marked @p encrypted; every frame's audio is its own. */
static void
marked_group_json(char* out, size_t cap, const char* encrypted, const char* mark) {
    size_t len = (size_t)DSD_SNPRINTF(out, cap,
                                      "{\"protocol\":\"EDACS-PROVOICE-IMBE7100\",\"version\":2,\"call_type\":\"GROUP\","
                                      "\"encrypted\":%s,\"frames\":[",
                                      encrypted);
    for (int i = 0; i < 12 && len < cap; i++) {
        len += (size_t)DSD_SNPRINTF(out + len, cap - len, "%s{%s\"time\":1700000000000,\"hex\":\"%s\"}",
                                    i > 0 ? "," : "", i == 4 ? mark : "", k_golden_provoice[i].hex);
    }
    if (len < cap) {
        (void)DSD_SNPRINTF(out + len, cap - len, "]}");
    }
}

typedef struct {
    const char* label;
    const char* encrypted;
    const char* mark;
    long frames; /* of the twelve, those each output takes */
} mark_case;

#define K_VECTOR(value) "\"encryption_mi\":\"" value "\","

static const mark_case k_mark_cases[] = {
    /* A clear message's field, and that with 7 and 8 of its first 32 bits inverted: low, high, spread. */
    {"clear field", "false", K_VECTOR("6969696969696969"), 12},
    {"7 low bits off", "false", K_VECTOR("6969691669696969"), 12},
    {"8 low bits off", "false", K_VECTOR("6969699669696969"), 8},
    {"7 high bits off", "false", K_VECTOR("9769696969696969"), 12},
    {"8 high bits off", "false", K_VECTOR("9669696969696969"), 8},
    {"7 spread bits off", "false", K_VECTOR("7878787969696969"), 12},
    {"8 spread bits off", "false", K_VECTOR("7878787869696969"), 8},
    /* What follows the first 32 bits says nothing: a clear message's changes too. */
    {"clear first half, the second half inverted", "false", K_VECTOR("6969696996969696"), 12},
    {"random first half, clear second half", "false", K_VECTOR("3C5A0FE169696969"), 8},
    {"a random vector", "false", K_VECTOR("3C5A0FE1B2D47788"), 8},
    {"lower case", "false", K_VECTOR("3c5a0fe1b2d47788"), 8},
    /* A value that is no 64-bit field in hex says nothing of a clear one. */
    {"15 digits", "false", K_VECTOR("696969696969696"), 8},
    {"17 digits", "false", K_VECTOR("69696969696969696"), 8},
    {"a 0x prefix", "false", K_VECTOR("0x6969696969696969"), 8},
    {"16 characters, one no digit", "false", K_VECTOR("696969696969696G"), 8},
    {"16 characters with a space", "false", K_VECTOR("69696969 9696969"), 8},
    {"an empty vector", "false", K_VECTOR(""), 8},
    /* SDRTrunk writes a ProVoice frame no algorithm and no key ID: either marks the group, a clear field or not. */
    {"an algorithm", "false", "\"encryption_algorithm\":1,", 8},
    {"a key ID", "false", "\"encryption_key_id\":0,", 8},
    {"an algorithm, then a clear field", "false", "\"encryption_algorithm\":128," K_VECTOR("6969696969696969"), 8},
    {"a key ID, then a clear field", "false", "\"encryption_key_id\":7," K_VECTOR("6969696969696969"), 8},
    /* The call's own mark needs no vector. */
    {"encrypted call, clear field", "true", K_VECTOR("6969696969696969"), 0},
    {"encrypted call, no vector", "true", "", 0},
};

/* Which vectors mute their message's four frames, and those alone, on each output. */
static int
test_which_vector_mutes(void) {
    static char json[4096];
    int rc = 0;
    for (size_t c = 0; c < sizeof k_mark_cases / sizeof k_mark_cases[0]; c++) {
        const mark_case* mc = &k_mark_cases[c];
        marked_group_json(json, sizeof json, mc->encrypted, mc->mark);
        for (int out = 0; out < OUT_COUNT; out++) {
            char tag[200];
            dsd_mbe_file_outcome outcome = DSD_MBE_FILE_UNOPENED;
            const capture_total got = play_to(json, (output_kind)out, KEYS_NONE, &outcome);
            DSD_SNPRINTF(tag, sizeof tag, "%s: frames on %s", mc->label, k_output_names[out]);
            rc |= expect_int(tag, outcome, DSD_MBE_FILE_PLAYED);
            rc |= expect_int(tag, got.frames, mc->frames);
        }
    }
    return rc;
}

/* The muted frames are the vector's own message's: the records left are those of the other eight. */
static int
test_vector_mutes_its_own_frames(void) {
    static char json[4096];
    play_rig r;
    rig_open(&r);
    marked_group_json(json, sizeof json, "false", K_VECTOR("3C5A0FE1B2D47788"));
    DSD_SNPRINTF(r.opts->mbe_out_dir, sizeof r.opts->mbe_out_dir, "%s", r.dir);
    rig_play(&r, json);
    capture_total total = {r.dir, 0, 0U, {0}};
    (void)dsd_dir_list(r.dir, count_capture, &total);
    int rc = expect_int("random vector: eight records", total.frames, 8);
    char last[GOLDEN_PARAMS];
    for (size_t i = 0; i < 11U; i++) {
        DSD_SNPRINTF(last + (2U * i), sizeof last - (2U * i), "%02X", total.last[i + 1U]);
    }
    rc |= expect_str("random vector: the last record is the last frame's", last, k_golden_provoice[11].params);
    rig_close(&r);
    return rc;
}

/* The export of the clear call whole, as SDRTrunk wrote it, 18 vectors included: every frame of it is heard, recorded
   and captured, with the same audio as without the vectors, and nothing is said of muting. */
static int
test_clear_call_plays_whole(void) {
    static char with[32768];
    static char without[32768];
    int rc = 0;
    int vectors = 0;
    char* const texts[2] = {with, without};
    for (int v = 0; v < 2; v++) {
        size_t len = (size_t)DSD_SNPRINTF(texts[v], sizeof with, "%s", K_PV_HEAD("GROUP", "", "false"));
        for (int i = 0; i < 168; i++) {
            const provoice_export_message* m = &k_provoice_clear_call[i / 4];
            char mark[64] = "";
            if (v == 0 && i % 4 == 0 && m->mi != NULL) {
                DSD_SNPRINTF(mark, sizeof mark, "\"encryption_mi\":\"%s\",", m->mi);
                vectors++;
            }
            len += (size_t)DSD_SNPRINTF(texts[v] + len, sizeof with - len, "%s{%s\"time\":%lld,\"hex\":\"%s\"}",
                                        i > 0 ? "," : "", mark, 1700000000000LL + (long long)i * 20LL, m->hex[i % 4]);
        }
        (void)DSD_SNPRINTF(texts[v] + len, sizeof with - len, "]}");
    }
    rc |= expect_int("clear call: its vectors", vectors, 18);
    for (int out = 0; out < OUT_COUNT; out++) {
        const capture_total plain = play_to(without, (output_kind)out, KEYS_NONE, NULL);
        const capture_total got = play_to(with, (output_kind)out, KEYS_NONE, NULL);
        rc |= expect_int(k_output_names[out], got.frames, 168);
        rc |= expect_int(k_output_names[out], got.sum, plain.sum);
        rc |= expect_str("clear call: nothing said", g_last_log, "");
    }
    return rc;
}

/* A YSF record names the YSF's own members in any order: a forced algorithm that ran on the members ahead of
   "protocol", as another protocol's needs, leaves nothing behind. */
static int
test_forced_algorithm_before_the_protocol(void) {
    static const char k_json[] =
        "{\"version\":2,\"encrypted\":false,\"protocol\":\"YSF\",\"frames\":[" K_VD "," K_VD "]}";
    int rc = 0;
    for (int keys = KEYS_NONE; keys < KEYS_COUNT; keys++) {
        const capture_total got = play_to(k_json, OUT_STATIC_WAV, (key_setup)keys, NULL);
        rc |= expect_int("YSF after a forced algorithm: both frames play", got.frames, 2);
    }
    play_rig r;
    rig_open(&r);
    load_keys(r.state, KEYS_FORCED_RC4);
    rig_play(&r, k_json);
    dsd_call_snapshot call;
    rc |= expect_int("YSF after a forced algorithm: a call", dsd_call_state_get(r.state, 0U, &call), 1);
    rc |= expect_int("YSF after a forced algorithm: clear", call.crypto, DSD_CALL_CRYPTO_CLEAR);
    rc |= expect_int("YSF after a forced algorithm: no algorithm", call.algid, 0);
    rc |= expect_int("YSF after a forced algorithm: none in the decoder state", r.state->payload_algid, 0);
    rig_close(&r);
    return rc;
}

/* --- Identity --- */

/* The event line of the call on the slot, as history stages it. */
static const char*
staged_line(const play_rig* r) {
    return r->state->event_history_s[0].Event_History_Items[0].event_string;
}

static int
provoice_identity_case(const char* type, const char* ids, int ea_mode, dsd_call_kind kind, uint32_t target,
                       uint32_t source, unsigned flags, const char* line) {
    char json[1024];
    char tag[96];
    DSD_SNPRINTF(json, sizeof json,
                 "{\"protocol\":\"EDACS-PROVOICE-IMBE7100\",\"version\":2,\"call_type\":\"%s\",%s\"encrypted\":false,"
                 "\"frames\":[" K_PV_CLEAR "]}",
                 type, ids);
    DSD_SNPRINTF(tag, sizeof tag, "ProVoice %s, addressing %d", type, ea_mode);
    play_rig r;
    rig_open(&r);
    r.state->ea_mode = ea_mode;
    rig_play(&r, json);
    dsd_call_snapshot call;
    int rc = expect_int(tag, dsd_call_state_get(r.state, 0U, &call), 1);
    rc |= expect_int(tag, call.protocol, DSD_SYNC_PROVOICE_POS);
    rc |= expect_int(tag, call.kind, kind);
    rc |= expect_int(tag, (long long)call.ota_target_id, target);
    rc |= expect_int(tag, (long long)call.policy_target_id, target);
    rc |= expect_int(tag, (long long)call.ota_source_id, source);
    rc |= expect_int(tag, call.channel, 0);
    rc |= expect_int(tag, call.has_service_metadata, 1);
    rc |= expect_int(tag, call.service_options, flags);
    rc |= expect_int(tag, call.identity_unread, 0);
    /* The file names no site, channel or addressing, so neither does its line. */
    const Event_History* row = &r.state->event_history_s[0].Event_History_Items[0];
    rc |= expect_has(tag, row->event_string, line, 1);
    static const char* const k_absent[] = {"Analog", "AFS", "ite", "ITE", "LCN", "LID"};
    for (size_t i = 0; i < sizeof k_absent / sizeof k_absent[0]; i++) {
        rc |= expect_has(tag, row->event_string, k_absent[i], 0);
        rc |= expect_has(tag, row->sysid_string, k_absent[i], 0);
    }
    rc |= expect_str(tag, row->tgt_str, "");
    rc |= expect_str(tag, row->src_str, "");
    rc |= expect_int(tag, row->target_id, target);
    rc |= expect_int(tag, row->source_id, source);
    rig_close(&r);
    return rc;
}

static int
test_provoice_identity(void) {
    const unsigned group = EDACS_IS_VOICE | EDACS_IS_DIGITAL | EDACS_IS_GROUP;
    const unsigned individual = EDACS_IS_VOICE | EDACS_IS_DIGITAL | EDACS_IS_INDIVIDUAL;
    int rc = 0;
    /* No addressing set, standard, extended: the line is the same. */
    for (int ea_mode = -1; ea_mode <= 1; ea_mode++) {
        rc |= provoice_identity_case("GROUP", K_PV_TO, ea_mode, DSD_CALL_KIND_GROUP_VOICE, 1234U, 5678U, group,
                                     "TGT: 0001234; SRC: 0005678; Digital Group Voice Call;");
        rc |= provoice_identity_case("INDIVIDUAL", K_PV_TO, ea_mode, DSD_CALL_KIND_PRIVATE_VOICE, 1234U, 5678U,
                                     individual, "TGT: 0001234; SRC: 0005678; Digital I Voice Call;");
        /* SDRTrunk leaves out an ID it has not heard, and "0", the system all-call. */
        rc |= provoice_identity_case("GROUP", "", ea_mode, DSD_CALL_KIND_GROUP_VOICE, 0U, 0U, group,
                                     "TGT: 0000000; SRC: 0000000; Digital Group Voice Call;");
    }
    return rc;
}

/* A live ProVoice call's line, with its LCN, is as it was. */
static int
test_live_edacs_line_is_unchanged(void) {
    play_rig r;
    rig_open(&r);
    r.opts->playfiles = 0;
    r.state->ea_mode = 1;
    const dsd_call_observation live = {.protocol = DSD_SYNC_PROVOICE_POS,
                                       .kind = DSD_CALL_KIND_GROUP_VOICE,
                                       .ota_target_id = 1234U,
                                       .policy_target_id = 1234U,
                                       .ota_source_id = 5678U,
                                       .channel = 3U,
                                       .service_options = EDACS_IS_VOICE | EDACS_IS_DIGITAL | EDACS_IS_GROUP,
                                       .has_service_metadata = 1U};
    (void)dsd_call_state_observe(r.state, &live, DSD_CALL_BOUNDARY_BEGIN);
    dsd_event_sync_slot(r.opts, r.state, 0U);
    const int rc = expect_has("live EDACS line", staged_line(&r),
                              "TGT: 0001234; SRC: 0005678; LCN: 03; Digital Group Voice Call;", 1);
    rig_close(&r);
    return rc;
}

/* An encrypted call is shown encrypted, with no algorithm, key or vector; a flagged group in a clear one is not the
   call's encryption. */
static int
test_provoice_encryption_shown(void) {
    static const struct {
        const char* label;
        const char* json;
        int enc;
    } k_cases[] = {
        {"encrypted ProVoice", K_PV_HEAD("GROUP", K_PV_TO, "true") K_PV_FLAGGED "]}", 1},
        {"flagged group in a clear ProVoice call",
         K_PV_HEAD("GROUP", K_PV_TO, "false") K_PV_CLEAR "," K_PV_FLAGGED "]}", 0},
    };

    int rc = 0;
    for (size_t c = 0; c < sizeof k_cases / sizeof k_cases[0]; c++) {
        play_rig r;
        rig_open(&r);
        rig_play(&r, k_cases[c].json);
        dsd_call_snapshot call;
        rc |= expect_int(k_cases[c].label, dsd_call_state_get(r.state, 0U, &call), 1);
        rc |= expect_int(k_cases[c].label, call.crypto,
                         k_cases[c].enc ? DSD_CALL_CRYPTO_ENCRYPTED : DSD_CALL_CRYPTO_CLEAR);
        rc |= expect_int(k_cases[c].label, call.audio_permitted, k_cases[c].enc ? 0 : 1);
        rc |= expect_int(k_cases[c].label, call.algid, 0);
        rc |= expect_int(k_cases[c].label, call.kid, 0);
        rc |= expect_int(k_cases[c].label, (long long)call.mi, 0);
        rc |= expect_int(k_cases[c].label, r.state->event_history_s[0].Event_History_Items[0].enc, k_cases[c].enc);
        rig_close(&r);
    }
    return rc;
}

/* "from" and "to" are the call's text, digits included: the file says a callsign or a DG-ID, not which. */
static int
test_ysf_identity(void) {
    static const struct {
        const char* label;
        const char* ids;
        const char* source;
        const char* target;
    } k_cases[] = {
        {"callsigns", "\"from\":\"N0CALL\",\"to\":\"N0CALL/R\",", "N0CALL", "N0CALL/R"},
        {"numeric callsigns", "\"from\":\"12345\",\"to\":\"007\",", "12345", "007"},
        {"a DG-ID alone", "\"to\":\"21\",", "", "21"},
        {"no identity", "", "", ""},
    };

    int rc = 0;
    for (size_t c = 0; c < sizeof k_cases / sizeof k_cases[0]; c++) {
        for (int full = 0; full < 2; full++) {
            char json[512];
            DSD_SNPRINTF(json, sizeof json,
                         "{\"protocol\":\"YSF\",\"version\":2,\"call_type\":\"%s\",%s\"encrypted\":false,"
                         "\"frames\":[{\"hex\":\"%s\"}]}",
                         full ? "IMBE FULL RATE" : "AMBE+2 HALF RATE", k_cases[c].ids, full ? K_VW_FRAME : K_VD_FRAME);
            play_rig r;
            rig_open(&r);
            rig_play(&r, json);
            dsd_call_snapshot call;
            rc |= expect_int(k_cases[c].label, dsd_call_state_get(r.state, 0U, &call), 1);
            rc |= expect_int(k_cases[c].label, call.protocol, DSD_SYNC_YSF_POS);
            rc |= expect_int(k_cases[c].label, call.kind, DSD_CALL_KIND_VOICE);
            rc |= expect_str(k_cases[c].label, call.source_text, k_cases[c].source);
            rc |= expect_str(k_cases[c].label, call.target_text, k_cases[c].target);
            rc |= expect_int(k_cases[c].label,
                             (long long)(call.ota_source_id | call.ota_target_id | call.policy_target_id), 0);
            const Event_History* row = &r.state->event_history_s[0].Event_History_Items[0];
            rc |= expect_str(k_cases[c].label, row->src_str, k_cases[c].source);
            rc |= expect_str(k_cases[c].label, row->tgt_str, k_cases[c].target);
            rc |= expect_int(k_cases[c].label, row->target_id | row->source_id, 0);
            rc |= expect_int(k_cases[c].label, row->fallback_blocked, 1);
            rig_close(&r);
        }
    }
    return rc;
}

/* A YSF record's IDs are text wherever its "protocol" stands, and leave no number to the record after it. */
static int
test_ysf_identity_in_other_shapes(void) {
    play_rig r;
    rig_open(&r);
    rig_play(&r, "{\"from\":\"12345\",\"to\":\"21\",\"protocol\":\"YSF\",\"encrypted\":false,\"frames\":[" K_VD "]}");
    dsd_call_snapshot call;
    int rc = expect_int("YSF IDs before the protocol", dsd_call_state_get(r.state, 0U, &call), 1);
    rc |= expect_str("YSF IDs before the protocol: from", call.source_text, "12345");
    rc |= expect_str("YSF IDs before the protocol: to", call.target_text, "21");
    rc |=
        expect_int("YSF IDs before the protocol: no numbers", (long long)(call.ota_source_id | call.ota_target_id), 0);
    rig_close(&r);

    rig_open(&r);
    rig_play(&r, "{\"protocol\":\"YSF\",\"from\":\"12345\",\"to\":\"21\",\"encrypted\":false,\"frames\":[" K_VD "]}"
                 "{\"protocol\":\"DMR\",\"encrypted\":false,\"frames\":[{\"hex\":\"3ABF032D9ADEE4CB50\"}]}");
    rc |= expect_int("DMR after YSF", dsd_call_state_get(r.state, 0U, &call), 1);
    rc |= expect_int("DMR after YSF: its own protocol", DSD_SYNC_IS_DMR(call.protocol), 1);
    rc |= expect_int("DMR after YSF: no ID of the YSF call", (long long)(call.ota_source_id | call.ota_target_id), 0);
    rc |= expect_str("DMR after YSF: no text of the YSF call", call.source_text, "");
    rig_close(&r);
    return rc;
}

/* A YSF callsign field is printable ASCII: any other byte a file holds is not passed on. */
static int
test_ysf_text_is_printable(void) {
    play_rig r;
    rig_open(&r);
    rig_play(&r, "{\"protocol\":\"YSF\",\"from\":\"N0\xC3\x28\x1B[31m\",\"encrypted\":false,\"frames\":[" K_VD "]}");
    dsd_call_snapshot call;
    int rc = expect_int("YSF text", dsd_call_state_get(r.state, 0U, &call), 1);
    rc |= expect_str("YSF text: control and high bytes", call.source_text, "N0_(_[31m");
    rig_close(&r);
    return rc;
}

/* --- Rows, captures, refusals --- */

/* The last file's row pushed, as the run's end pushes it. */
static uint64_t
rows_after_end(play_rig* r) {
    dsd_mbe_file_end_replayed_call(r->opts, r->state);
    return r->state->event_history_s[0].push_seq;
}

/* A played YSF call with a voice frame keeps its history row whether or not the file names anyone; a live call on the
   same decoder that names no one and is ended by the receiver leaves none, as before. */
static int
test_ysf_row_is_kept(void) {
    play_rig r;
    rig_open(&r);
    rig_play(&r, K_YSF_HEAD("AMBE+2 HALF RATE", "") K_VD "]}");
    int rc = expect_int("anonymous YSF playback: its row", (long long)rows_after_end(&r), 1);
    const Event_History* row = &r.state->event_history_s[0].Event_History_Items[1];
    rc |= expect_int("anonymous YSF playback: a YSF row", DSD_SYNC_IS_YSF(row->systype), 1);
    rc |= expect_int("anonymous YSF playback: stamped by its frame", (long long)row->event_time, 1700000000LL);

    const dsd_call_observation live = {.protocol = DSD_SYNC_YSF_POS, .kind = DSD_CALL_KIND_VOICE};
    (void)dsd_call_state_observe(r.state, &live, DSD_CALL_BOUNDARY_BEGIN);
    (void)dsd_call_state_update_media(r.state, 0U, 1, 0.0);
    dsd_event_sync_slot(r.opts, r.state, 0U);
    rc |= expect_int("live anonymous YSF: no row", (long long)rows_after_end(&r), 1);
    rig_close(&r);

    /* Records of a file not in SDRTrunk's shape: a second one whose frames are all lost had no voice. */
    rig_open(&r);
    rig_play(&r, "{\"protocol\":\"YSF\",\"from\":\"N0CALL\",\"encrypted\":false,\"frames\":[" K_VD "]}"
                 "{\"protocol\":\"DMR\",\"encrypted\":false,\"frames\":[]}"
                 "{\"protocol\":\"YSF\",\"encrypted\":false,\"frames\":[{\"hex\":\"87D0\"}]}");
    (void)rows_after_end(&r);
    int ysf_rows = 0;
    for (int i = 1; i < 8; i++) {
        const Event_History* item = &r.state->event_history_s[0].Event_History_Items[i];
        ysf_rows += item->event_string[0] != '\0' && DSD_SYNC_IS_YSF(item->systype) ? 1 : 0;
    }
    rc |= expect_int("YSF record with no voice: only the first record's row", ysf_rows, 1);
    rig_close(&r);
    return rc;
}

/* Playback captures YSF frames without a FICH; the live capture still waits for a verified one, during and after. */
static int
test_live_fich_gate_stays(void) {
    static const char k_bits[49] = {0};
    play_rig r;
    rig_open(&r);
    DSD_SNPRINTF(r.opts->mbe_out_dir, sizeof r.opts->mbe_out_dir, "%s", r.dir);
    rig_play(&r, K_YSF_HEAD("AMBE+2 HALF RATE", "") K_VD "," K_VD "]}");
    capture_total total = {r.dir, 0, 0U, {0}};
    (void)dsd_dir_list(r.dir, count_capture, &total);
    int rc = expect_int("YSF playback capture", total.frames, 2);
    rc |= expect_int("YSF playback claims no FICH", r.state->ysf_fich_confirmed, 0);
    r.state->synctype = DSD_SYNC_YSF_POS;
    dsd_mbe_out_write(r.opts, r.state, 0, DSD_MBE_OUT_FORMAT_AMBE, k_bits);
    rc |= expect_int("live YSF frame with no FICH after a playback: not captured", r.opts->mbe_out_f == NULL, 1);
    r.state->ysf_fich_confirmed = 1;
    dsd_mbe_out_write(r.opts, r.state, 0, DSD_MBE_OUT_FORMAT_AMBE, k_bits);
    rc |= expect_int("live YSF frame with a FICH: captured", r.opts->mbe_out_f != NULL, 1);
    closeMbeOutFile(r.opts, r.state);
    rig_close(&r);
    return rc;
}

/* The ProVoice records say so, so -r of the capture plays them as ProVoice. */
static int
test_provoice_capture_is_marked(void) {
    play_rig r;
    rig_open(&r);
    DSD_SNPRINTF(r.opts->mbe_out_dir, sizeof r.opts->mbe_out_dir, "%s", r.dir);
    rig_play(&r, K_PV_HEAD("GROUP", K_PV_TO, "false") K_PV "]}");
    capture_total total = {r.dir, 0, 0U, {0}};
    (void)dsd_dir_list(r.dir, count_capture, &total);
    int rc = expect_int("ProVoice capture: one record", total.frames, 1);
    rc |= expect_int("ProVoice capture: marked ProVoice", total.last[12] & 0x20, 0x20);
    rig_close(&r);
    return rc;
}

static size_t g_stop_calls;

static void
stop_hook(size_t offset) {
    (void)offset;
    g_stop_calls++;
    dsd_exitflag_store(1);
}

/* A file with no frame to play, one refused and one stopped in its check each leave the earlier file's call as it was,
   and the refusals say why. */
static int
test_refused_files_change_nothing(void) {
    static const struct {
        const char* label;
        const char* json;
        int stop;
        dsd_mbe_file_outcome outcome;
        const char* said;
    } k_cases[] = {
        {"malformed ProVoice", K_PV_HEAD("GROUP", K_PV_TO, "false") K_HEX(K_PV_SHORT) "," K_HEX(K_VD_FRAME) "]}", 0,
         DSD_MBE_FILE_NO_CONTENT, "holds no voice frame this reader plays"},
        {"malformed YSF", K_YSF_HEAD("AMBE+2 HALF RATE", "") K_HEX("87D0") "," K_HEX(K_PV_FRAME) "]}", 0,
         DSD_MBE_FILE_NO_CONTENT, "holds no voice frame this reader plays"},
        {"ProVoice out of order",
         "{\"encrypted\":false,\"protocol\":\"EDACS-PROVOICE-IMBE7100\",\"version\":2,\"frames\":[" K_PV_CLEAR "]}", 0,
         DSD_MBE_FILE_NO_CONTENT, "ProVoice"},
        {"Stop in a ProVoice file's check", K_PV_HEAD("GROUP", K_PV_TO, "false") K_PV_CLEAR "]}", 1,
         DSD_MBE_FILE_STOPPED, ""},
        {"Stop in a YSF file's check", K_YSF_HEAD("IMBE FULL RATE", "") K_VW "]}", 1, DSD_MBE_FILE_STOPPED, ""},
        /* Only the whole name is a protocol's, and dPMR and D-STAR exports are not read. */
        {"a longer ProVoice name", "{\"protocol\":\"EDACS-PROVOICE-IMBE7100X\",\"frames\":[" K_PV "]}", 0,
         DSD_MBE_FILE_NO_CONTENT, "holds no voice frame this reader plays"},
        {"a longer YSF name", "{\"protocol\":\"YSF2\",\"frames\":[" K_VD "]}", 0, DSD_MBE_FILE_NO_CONTENT,
         "holds no voice frame this reader plays"},
        {"dPMR", "{\"protocol\":\"DPMR\",\"version\":2,\"encrypted\":false,\"frames\":[" K_VD "]}", 0,
         DSD_MBE_FILE_NO_CONTENT, "holds no voice frame this reader plays"},
        {"D-STAR", "{\"protocol\":\"DSTAR\",\"version\":2,\"encrypted\":false,\"frames\":[" K_VD "]}", 0,
         DSD_MBE_FILE_NO_CONTENT, "holds no voice frame this reader plays"},
    };

    int rc = 0;
    for (size_t c = 0; c < sizeof k_cases / sizeof k_cases[0]; c++) {
        const char* tag = k_cases[c].label;
        play_rig r;
        rig_open(&r);
        rig_play(&r, K_YSF_HEAD("AMBE+2 HALF RATE", "\"from\":\"N0CALL\",") K_VD "]}");
        dsd_call_snapshot before;
        rc |= expect_int(tag, dsd_call_state_get(r.state, 0U, &before), 1);
        g_last_log[0] = '\0';
        if (k_cases[c].stop) {
            g_stop_calls = 0U;
            dsd_sdrtrunk_test_set_check_hook(stop_hook);
        }
        rig_play(&r, k_cases[c].json);
        dsd_sdrtrunk_test_set_check_hook(NULL);
        dsd_exitflag_store(0);
        rc |= expect_int(tag, r.result.outcome, k_cases[c].outcome);
        rc |= expect_int(tag, (long long)r.result.frames_played, 0);
        rc |= expect_int(tag, k_cases[c].stop ? g_stop_calls > 0U : 1, 1);
        rc |= expect_has(tag, g_last_log, k_cases[c].said, 1);
        dsd_call_snapshot after;
        rc |= expect_int(tag, dsd_call_state_get(r.state, 0U, &after), 1);
        rc |= expect_int(tag, (long long)after.epoch, (long long)before.epoch);
        rc |= expect_int(tag, after.phase, DSD_CALL_PHASE_ACTIVE);
        rc |= expect_int(tag, r.state->synctype, DSD_SYNC_YSF_POS);
        rig_close(&r);
    }
    return rc;
}

/* A call not marked encrypted that has muted groups says how much of it, once for the file. */
static int
test_muted_groups_are_said(void) {
    play_rig r;
    rig_open(&r);
    rig_play(&r, K_PV_HEAD("GROUP", K_PV_TO, "false") K_PV_CLEAR "," K_PV_FLAGGED "," K_PV_CLEAR "]}");
    int rc = expect_has("flagged groups: said", g_last_log, "4 of 12", 1);
    rig_close(&r);
    rig_open(&r);
    rig_play(&r, K_PV_HEAD("GROUP", K_PV_TO, "false") K_PV_CLEAR "]}");
    rc |= expect_str("clear call: nothing said", g_last_log, "");
    rig_close(&r);
    return rc;
}

/* The check pass and the walk agree on the frame a file starts with, for each codec. */
static int
test_check_pass_agrees(void) {
    static const struct {
        const char* label;
        const char* json;
        dsd_sdrtrunk_proto_id protocol;
    } k_cases[] = {
        {"check ProVoice", K_PV_HEAD("GROUP", K_PV_TO, "false") K_HEX(K_VD_FRAME) "," K_PV "]}",
         DSD_SDRTRUNK_PROTO_PROVOICE},
        {"check YSF", K_YSF_HEAD("IMBE FULL RATE", "") K_HEX(K_PV_FRAME) "," K_VW "]}", DSD_SDRTRUNK_PROTO_YSF},
    };

    int rc = 0;
    for (size_t c = 0; c < sizeof k_cases / sizeof k_cases[0]; c++) {
        char text[1024];
        DSD_SNPRINTF(text, sizeof text, "%s", k_cases[c].json);
        const dsd_sdrtrunk_check_result check = dsd_sdrtrunk_json_check_text(text, strlen(text));
        play_rig r;
        rig_open(&r);
        rig_play(&r, k_cases[c].json);
        rc |= expect_int(k_cases[c].label, check.status, DSD_SDRTRUNK_CHECK_ELIGIBLE);
        rc |= expect_int(k_cases[c].label, check.protocol, k_cases[c].protocol);
        rc |= expect_int(k_cases[c].label, (long long)r.result.first_offset, (long long)check.offset);
        rc |= expect_int(k_cases[c].label, r.result.first_protocol, k_cases[c].protocol);
        rc |= expect_int(k_cases[c].label, (long long)r.result.frames_played, 1);
        rig_close(&r);
    }
    return rc;
}

int
main(void) {
    int rc = 0;
    dsd_neo_log_set_tap(log_tap, NULL);
    rc |= test_golden_parameters();
    rc |= test_outputs_take_only_clear_frames();
    rc |= test_which_vector_mutes();
    rc |= test_vector_mutes_its_own_frames();
    rc |= test_clear_call_plays_whole();
    rc |= test_forced_algorithm_before_the_protocol();
    rc |= test_provoice_identity();
    rc |= test_live_edacs_line_is_unchanged();
    rc |= test_provoice_encryption_shown();
    rc |= test_ysf_identity();
    rc |= test_ysf_identity_in_other_shapes();
    rc |= test_ysf_text_is_printable();
    rc |= test_ysf_row_is_kept();
    rc |= test_live_fich_gate_stays();
    rc |= test_provoice_capture_is_marked();
    rc |= test_refused_files_change_nothing();
    rc |= test_muted_groups_are_said();
    rc |= test_check_pass_agrees();
    return rc;
}
