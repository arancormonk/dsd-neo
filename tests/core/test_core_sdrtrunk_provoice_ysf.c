// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* -r of the two SDRTrunk exports that go through no key code: EDACS ProVoice (IMBE 7100x4400, 42 hex digits a frame)
 * and YSF (AMBE+2 half rate, 18, or IMBE full rate, 36). What each frame decodes to, which frames each output takes,
 * how the call is named, and which files are refused. Their recordings, journal and exports are in CORE_WAV_JOURNAL. */

#include <dsd-neo/app_control/call_view.h>
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/frontend_runtime.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/core/voice_chain.h>
#include <dsd-neo/fec/block_codes.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/control_pump.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/telemetry.h>
#include <mbelib-neo/mbelib.h>
#include <sndfile.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "core/audio/voice_chain_internal.h"
#include "core/file/mbe_file_internal.h"
#include "core/file/mbe_playlist_test_support.h"
#include "core/file/sdrtrunk_test_support.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/core/vocoder.h"
#include "radio_policy_test.h"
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

/* What a run wrote that could not be read back whole, which main() fails on: a count of nothing would else pass where
   nothing is expected. */
static int g_unread;

static void
expect_read(const char* what, int whole) {
    if (!whole) {
        DSD_FPRINTF(stderr, "%s: not read back whole\n", what);
        g_unread = 1;
    }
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

/* Set: the walk's malformed-frame warning raises Stop, as an operator's would come between two members. */
static int g_stop_at_malformed;

static void
log_tap(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)level;
    (void)ctx;
    if (g_stop_at_malformed && text != NULL && strstr(text, "Skipping malformed") != NULL) {
        dsd_exitflag_store(1);
    }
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
    /* The comfort noise of a frame past repair is the thread's: the same in every run, so runs compare. */
    mbe_setThreadRngSeed(1U);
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

/* The run's outputs open when the reader accepts a file (dsd_mbe_play_files_when_ready()): how often it asked. */
static int g_ready_calls;

static dsd_mbe_play_readiness
ready_hook(dsd_opts* opts, dsd_state* state, void* context) {
    (void)opts;
    (void)state;
    (void)context;
    g_ready_calls++;
    return DSD_MBE_PLAY_PROCEED;
}

/* Plays @p json on @p r as one file, the earlier file's call left on the slot as the reader finds it. */
static void
rig_play(play_rig* r, const char* json) {
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "dsdneo_pv_ysf_input");
    FILE* in = fd >= 0 ? dsd_test_fdopen(fd, "w+b") : NULL;
    const size_t len = strlen(json);
    if (in == NULL || fwrite(json, 1, len, in) != len || fseek(in, 0L, SEEK_SET) != 0) {
        DSD_FPRINTF(stderr, "rig: input failed\n");
        exit(2);
    }
    dsd_mbe_playlist list;
    dsd_mbe_playlist_start(&list, ready_hook, NULL);
    g_ready_calls = 0;
    r->opts->mbe_in_f = in;
    r->result = dsd_sdrtrunk_json_play(r->opts, r->state, in, "call.mbe", DSD_SDRTRUNK_CALLER_DIRECT, &list);
    r->opts->mbe_in_f = NULL;
    (void)fclose(in);
    (void)remove(path);
}

/* --- What a frontend sees, and the pace --- */

/* One publication, as the frontends read it through the shared call view, and the staged row beside it. */
typedef struct {
    dsd_app_slot_call line;
    int steps; /* how often the playlist had taken commands when it went out */
    int waits; /* the frames' waits before it */
    uint32_t row_target;
    uint32_t row_source;
    int row_enc;
    char row_line[256];
} seen;

enum { MAX_SEEN = 32 };

static seen g_seen[MAX_SEEN];
static int g_seen_n;
static int g_steps;     /* how often the playlist took commands: once for each frame from the first played on */
static int g_sleeps;    /* the pacer's waits, one for each frame */
static int g_stop_at;   /* the wait a Stop comes in; 0: none */
static int g_attach_at; /* the wait a frontend attaches in; 0: none */
static uint64_t g_ns;   /* what they came to */
static seen g_at_wait1; /* the state in the first frame's wait */

static void
look(const dsd_state* state, seen* s) {
    const Event_History* row = &state->event_history_s[0].Event_History_Items[0];
    dsd_app_slot_call_view(state, 0U, dsd_decode_now_mono_s(), &s->line);
    s->steps = g_steps;
    s->waits = g_sleeps;
    s->row_target = row->target_id;
    s->row_source = row->source_id;
    s->row_enc = row->enc;
    DSD_SNPRINTF(s->row_line, sizeof s->row_line, "%.255s", row->event_string);
}

static void
on_publish(const dsd_state* state) {
    if (g_seen_n < MAX_SEEN) {
        look(state, &g_seen[g_seen_n++]);
    }
}

static void
on_pump(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    g_steps++;
}

static const dsd_state* g_watched;

static uint64_t
watch_now_ns(void) {
    return 1000000000ULL + g_ns;
}

static void
watch_sleep_ns(uint64_t ns) {
    if (g_sleeps++ == 0) {
        look(g_watched, &g_at_wait1);
    }
    if (g_sleeps == g_attach_at) {
        dsd_telemetry_hooks_set((dsd_telemetry_hooks){.publish_snapshot = on_publish});
    }
    if (g_sleeps == g_stop_at) {
        dsd_exitflag_store(1);
    }
    g_ns += ns;
}

static uint64_t
watch_device_frames(void) {
    return 0U;
}

/* From here a frontend is attached, and a muted output that is written to no one keeps real time on any build. */
static void
watch_start(const play_rig* r) {
    g_seen_n = g_steps = g_stop_at = g_attach_at = g_sleeps = 0;
    g_watched = r->state;
    g_ns = 0U;
    DSD_MEMSET(g_seen, 0, sizeof g_seen);
    DSD_MEMSET(&g_at_wait1, 0, sizeof g_at_wait1);
    r->opts->audio_out_type = 8;
    dsd_telemetry_hooks_set((dsd_telemetry_hooks){.publish_snapshot = on_publish});
    dsd_runtime_set_control_pump(on_pump);
    dsd_mbe_playlist_test_set_clock((dsd_mbe_playlist_test_clock){watch_now_ns, watch_sleep_ns, watch_device_frames});
}

static void
watch_end(void) {
    dsd_telemetry_hooks_set((dsd_telemetry_hooks){0});
    dsd_runtime_set_control_pump(NULL);
    dsd_mbe_playlist_test_set_clock((dsd_mbe_playlist_test_clock){NULL, NULL, NULL});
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
    size_t n = 0U;
    if (f != NULL) {
        n = fread(out, 1, cap - 1U, f);
        out[n] = '\0';
        (void)fclose(f);
    }
    expect_read(path, n > 0U && n < cap - 1U);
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

enum { CAPTURE_FILES = 16, CAPTURE_KEPT = 16, CAPTURE_RECORD = 13, TAIL_FRAMES = 8 };

typedef struct {
    const char* dir;
    int frames;
    uint32_t sum;  /* of every byte of audio, or of capture_sum()'s files, so two runs' content compares */
    uint32_t tail; /* of the last TAIL_FRAMES frames of audio alone */
    int files;     /* capture files read, each with a sum of its own */
    uint32_t file_sums[CAPTURE_FILES];
    unsigned char kept[CAPTURE_KEPT][CAPTURE_RECORD]; /* the records of the file read last, in its order */
} capture_total;

static uint32_t
sum_bytes(uint32_t sum, const void* data, size_t n) {
    const unsigned char* bytes = (const unsigned char*)data;
    for (size_t i = 0; i < n; i++) {
        sum = (sum ^ bytes[i]) * 16777619U;
    }
    return sum;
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
    if (record == 0U) {
        return 0;
    }
    if (dsd_test_path_join(path, sizeof path, total->dir, name) == 0) {
        f = dsd_fopen_existing_regular_file(path, "rb");
    }
    expect_read(name, f != NULL);
    if (f == NULL) {
        return 0;
    }
    unsigned char bytes[CAPTURE_RECORD];
    int records = 0;
    uint32_t sum = sum_bytes(2166136261U, ext, 4U);
    expect_read(name, fread(bytes, 1, 4U, f) == 4U && memcmp(bytes, ext, 4U) == 0);
    size_t n = 0U;
    while ((n = fread(bytes, 1, record, f)) == record) {
        sum = sum_bytes(sum, bytes, record);
        if (records < CAPTURE_KEPT) {
            DSD_MEMCPY(total->kept[records], bytes, record);
        }
        records++;
    }
    expect_read(name, n == 0U && ferror(f) == 0); /* whole records to the end */
    (void)fclose(f);
    total->frames += records;
    if (total->files < CAPTURE_FILES) {
        total->file_sums[total->files++] = sum;
    }
    return 0;
}

static int
compare_sums(const void* a, const void* b) {
    const uint32_t x = *(const uint32_t*)a;
    const uint32_t y = *(const uint32_t*)b;
    return (x > y) - (x < y);
}

/* The captures in @p dir. Their names are random and a folder lists its files in an order of its own, so the files'
   sums are sorted before they make one. */
static void
read_captures(const char* dir, capture_total* total) {
    DSD_MEMSET(total, 0, sizeof *total);
    total->dir = dir;
    (void)dsd_dir_list(dir, count_capture, total);
    qsort(total->file_sums, (size_t)total->files, sizeof total->file_sums[0], compare_sums);
    total->sum = sum_bytes(2166136261U, total->file_sums, (size_t)total->files * sizeof total->file_sums[0]);
}

/* The sum of @p n bytes of audio's last TAIL_FRAMES frames of @p frame_bytes each. */
static uint32_t
sum_tail(const void* audio, size_t n, size_t frame_bytes) {
    const size_t tail = (size_t)TAIL_FRAMES * frame_bytes;
    const size_t from = n > tail ? n - tail : 0U;
    return sum_bytes(2166136261U, (const unsigned char*)audio + from, n - from);
}

/* Set while a test compares one run's last frames with another's: a fixed gain in place of the one the run learned from
   the frames before, the same noise in every frame, and the digital high-pass on. What still differs is the speech
   decoder's memory and the filter's. */
static int g_steady;

static void
steady_noise(void* ctx, int slot, const float* frame, const dsd_voice_frame_info* info) {
    (void)ctx;
    (void)slot;
    (void)frame;
    (void)info;
    mbe_setThreadRngSeed(1U); /* for the next frame's synthesis */
}

/* Settings a run plays with: none of them may change a ProVoice or YSF call. */
typedef enum {
    KEYS_NONE = 0,
    KEYS_LOADED,        /* a key list, whose entries only a recording's metadata picks */
    KEYS_FORCED_STREAM, /* and --dmr-force-algid, with a stream cipher's algorithm ID */
    KEYS_FORCED_BLOCK,  /* the same with a block cipher's */
    KEYS_BASIC_PRIVACY,
    KEYS_COUNT
} key_setup;

/* The key ID the loaded list and the marked frames share. */
#define K_KEY_ID "3"

static void
load_keys(dsd_state* state, key_setup keys) {
    if (keys == KEYS_NONE) {
        return;
    }
    /* The list, not the active key, which the reader clears as a file starts: each entry a scalar key (RC4, DES) and,
       with the three offsets after it, an AES key, at the frames' key ID and at the call's talkgroup, where a forced
       algorithm looks. */
    static const int k_segment[4] = {0x000, 0x101, 0x201, 0x301};
    static const int k_ids[2] = {3, 1234};
    state->keyloader = 1;
    for (size_t k = 0; k < 2U; k++) {
        for (size_t s = 0; s < 4U; s++) {
            const int index = k_ids[k] + k_segment[s];
            state->rkey_array[index] = 0xA1A2A3A4A5ULL + (0x0101010101ULL * s);
            state->rkey_array_loaded[index] = 1U;
        }
    }
    if (keys == KEYS_FORCED_STREAM) {
        state->M = 0x21;
    } else if (keys == KEYS_FORCED_BLOCK) {
        state->M = 0x25;
    } else if (keys == KEYS_BASIC_PRIVACY) {
        state->K = 42ULL;
        state->M = 1;
    }
}

/* Captures of a run, in the order they were made: a run set to them plays them (-r) in place of its export. */
typedef struct {
    int files;
    char path[CAPTURE_FILES][DSD_TEST_PATH_MAX * 2];
    char* argv[CAPTURE_FILES + 1];
} replay_list;

static replay_list* g_replay;

/* What a run is set up with beside its keys (talkgroup rows, options); NULL: nothing. */
static void (*g_run_policy)(play_rig* r);

/* @p json played with only @p out on: the 20 ms frames it took and their sum. Each run is a file of its own. */
static capture_total
play_to(const char* json, output_kind out, key_setup keys, dsd_mbe_file_outcome* outcome) {
    play_rig r;
    rig_open(&r);
    capture_total total;
    DSD_MEMSET(&total, 0, sizeof total);
    load_keys(r.state, keys);
    if (g_steady) {
        r.opts->audio_gain = 1.0f;
        r.opts->audio_gainR = 1.0f;
        r.opts->use_hpf_d = 1;
        dsd_voice_chain_set_observer_for_test(steady_noise, NULL);
    }
    if (g_run_policy != NULL) {
        g_run_policy(&r);
    }
    char path[DSD_TEST_PATH_MAX * 2];
    (void)dsd_test_path_join(path, sizeof path, r.dir, out == OUT_SPEAKER ? "speaker.raw" : "voice.wav");
    int fd = -1;
    if (out == OUT_SPEAKER) {
        char raw[DSD_TEST_PATH_MAX];
        fd = dsd_test_mkstemp(raw, sizeof raw, "dsdneo_pv_speaker");
        expect_read(raw, fd >= 0);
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
        expect_read(path, r.opts->wav_out_f != NULL);
    }
    if (g_replay != NULL) {
        r.state->optind = 1;
        expect_read("captures replayed", dsd_mbe_play_files(r.opts, r.state, g_replay->files + 1, g_replay->argv) == 0);
    } else {
        rig_play(&r, json);
    }
    dsd_voice_chain_set_observer_for_test(NULL, NULL);
    if (outcome != NULL) {
        *outcome = r.result.outcome;
    }
    if (out == OUT_SPEAKER) {
        r.opts->audio_out_fd = -1;
        (void)dsd_close(fd);
        static unsigned char bytes[1 << 16];
        FILE* f = dsd_fopen_existing_regular_file(path, "rb");
        const size_t n = f != NULL ? fread(bytes, 1, sizeof bytes, f) : 0U;
        expect_read(path, f != NULL && ferror(f) == 0 && n < sizeof bytes && n % (160U * sizeof(short)) == 0U);
        if (f != NULL) {
            (void)fclose(f);
        }
        (void)remove(path);
        total.frames = (int)(n / (160U * sizeof(short)));
        total.sum = sum_bytes(2166136261U, bytes, n);
        total.tail = sum_tail(bytes, n, 160U * sizeof(short));
    } else if (out == OUT_MBE) {
        read_captures(r.dir, &total);
    } else {
        (void)sf_close(r.opts->wav_out_f);
        r.opts->wav_out_f = NULL;
        SF_INFO info;
        DSD_MEMSET(&info, 0, sizeof info);
        SNDFILE* f = sf_open(path, SFM_READ, &info);
        static short pcm[1 << 16];
        const sf_count_t n = f != NULL ? sf_read_short(f, pcm, (sf_count_t)(sizeof pcm / sizeof pcm[0])) : 0;
        expect_read(path, f != NULL && n == info.frames * info.channels && n % ((sf_count_t)160 * info.channels) == 0);
        total.frames = info.channels > 0 ? (int)(n / info.channels / 160) : 0;
        total.sum = sum_bytes(2166136261U, pcm, (size_t)n * sizeof(short));
        total.tail = sum_tail(pcm, (size_t)n * sizeof(short), 160U * (size_t)info.channels * sizeof(short));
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
    int frames; /* the frames that reach each output */
} mute_case;

/* A frame with the metadata of an encrypted one whose key is loaded, and the rest of its message with a clear one. */
#define K_KEYED(alg, digits)                                                                                           \
    "{\"encryption_algorithm\":" alg ",\"encryption_key_id\":" K_KEY_ID ",\"encryption_mi\":\"" K_PV_MI                \
    "\",\"time\":1700000000000,\"hex\":\"" digits "\"}"
#define K_PV_REST K_PV "," K_PV "," K_PV "," K_PV_CLEAR

static const mute_case k_mute_cases[] = {
    {"clear call", K_PV_HEAD("GROUP", K_PV_TO, "false") K_PV_CLEAR "," K_PV_CLEAR "]}", 8},
    {"encrypted call", K_PV_HEAD("GROUP", K_PV_TO, "true") K_PV_FLAGGED "," K_PV_FLAGGED "]}", 0},
    {"encrypted call, first groups unmarked",
     K_PV_HEAD("GROUP", K_PV_TO, "true") K_PV_CLEAR "," K_PV_CLEAR "," K_PV_FLAGGED "]}", 0},
    {"flagged middle group", K_PV_HEAD("GROUP", K_PV_TO, "false") K_PV_CLEAR "," K_PV_FLAGGED "," K_PV_CLEAR "]}", 8},
    {"flagged first group", K_PV_HEAD("GROUP", K_PV_TO, "false") K_PV_FLAGGED "," K_PV_CLEAR "]}", 4},
    {"two flagged groups in a row",
     K_PV_HEAD("GROUP", K_PV_TO, "false") K_PV_CLEAR "," K_PV_FLAGGED "," K_PV_FLAGGED "," K_PV_CLEAR "]}", 8},
    /* A lost frame counts as one of its group's four: the group ends where it was sent to. */
    {"malformed frame in a flagged group",
     K_PV_HEAD("GROUP", K_PV_TO, "false") K_MI(K_PV_FRAME) "," K_HEX(K_PV_SHORT) "," K_PV "," K_PV "," K_PV_CLEAR "]}",
     4},
    {"malformed frame that marks its group",
     K_PV_HEAD("GROUP", K_PV_TO, "false") K_MI(K_PV_SHORT) "," K_PV "," K_PV "," K_PV "," K_PV_CLEAR "]}", 4},
    {"malformed frame in a clear group",
     K_PV_HEAD("GROUP", K_PV_TO, "false") K_PV "," K_HEX(K_PV_SHORT) "," K_PV "," K_PV "]}", 3},
    /* An algorithm marks the group as the vector does. */
    {"group marked by an algorithm",
     K_PV_HEAD("GROUP", K_PV_TO, "false") "{\"encryption_algorithm\":1,\"hex\":\"" K_PV_FRAME "\"}," K_PV "," K_PV
                                          "," K_PV "," K_PV_CLEAR "]}",
     4},
    /* A message whose algorithm, key ID and vector a loaded key would decrypt, were it another protocol's. */
    {"RC4 metadata of a loaded key", K_PV_HEAD("GROUP", K_PV_TO, "false") K_KEYED("33", K_PV_FRAME) "," K_PV_REST "]}",
     4},
    {"DES metadata of a loaded key", K_PV_HEAD("GROUP", K_PV_TO, "false") K_KEYED("129", K_PV_FRAME) "," K_PV_REST "]}",
     4},
    {"AES metadata of a loaded key", K_PV_HEAD("GROUP", K_PV_TO, "false") K_KEYED("132", K_PV_FRAME) "," K_PV_REST "]}",
     4},
    {"YSF with a loaded key's metadata",
     K_YSF_HEAD("AMBE+2 HALF RATE", "\"to\":\"1234\",") K_VD "," K_KEYED("33", K_VD_FRAME) "," K_VD "]}", 1},
    {"YSF half rate", K_YSF_HEAD("AMBE+2 HALF RATE", "") K_VD "," K_VD "," K_VD "]}", 3},
    {"YSF full rate", K_YSF_HEAD("IMBE FULL RATE", "") K_VW "," K_VW "]}", 2},
    {"YSF of both rates", K_YSF_HEAD("AMBE+2 HALF RATE", "") K_VD "," K_VW "," K_VD "," K_VW "]}", 4},
    {"YSF with a malformed frame", K_YSF_HEAD("AMBE+2 HALF RATE", "") K_VD "," K_HEX("87D0") "," K_VD "]}", 2},
    /* YSF has no encryption: a file that says its call is encrypted is taken at its word. */
    {"YSF marked encrypted",
     "{\"protocol\":\"YSF\",\"version\":2,\"call_type\":\"AMBE+2 HALF RATE\",\"encrypted\":true,\"frames\":[" K_VD
     "," K_VD "]}",
     0},
    {"YSF with a marked frame", K_YSF_HEAD("AMBE+2 HALF RATE", "") K_VD "," K_MI(K_VD_FRAME) "," K_VD "]}", 1},
};

/* Each case's frames through the speaker, -w, -P and -d, each alone; and the same audio and records whatever keys are
   loaded or algorithm is forced. */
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
            rc |= expect_int(tag, outcome, DSD_MBE_FILE_PLAYED);
            DSD_SNPRINTF(tag, sizeof tag, "%s: frames on %s", mc->label, k_output_names[out]);
            rc |= expect_int(tag, plain.frames, mc->frames);
            for (int keys = KEYS_LOADED; keys < KEYS_COUNT; keys++) {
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
    int frames; /* of the twelve, those each output takes */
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

/* The muted frames are the vector's own message's: the records left are the other eight frames', in order. */
static int
test_vector_mutes_its_own_frames(void) {
    static char json[4096];
    play_rig r;
    rig_open(&r);
    marked_group_json(json, sizeof json, "false", K_VECTOR("3C5A0FE1B2D47788"));
    DSD_SNPRINTF(r.opts->mbe_out_dir, sizeof r.opts->mbe_out_dir, "%s", r.dir);
    rig_play(&r, json);
    capture_total total;
    read_captures(r.dir, &total);
    /* Four frames before the message and four after it, where speech starts afresh: a capture each. */
    int rc = expect_int("random vector: a capture before it and one after it", total.files, 2);
    rc |= expect_int("random vector: eight records", total.frames, 8);
    /* The records of the file read last, whichever of the two it was. */
    char first[GOLDEN_PARAMS];
    for (size_t i = 0; i < 11U; i++) {
        DSD_SNPRINTF(first + (2U * i), sizeof first - (2U * i), "%02X", total.kept[0][i + 1U]);
    }
    const int from = strcmp(first, k_golden_provoice[0].params) == 0 ? 0 : 8;
    for (int k = 0; k < 4; k++) {
        const int frame = from + k;
        char tag[96];
        char got[GOLDEN_PARAMS];
        for (size_t i = 0; i < 11U; i++) {
            DSD_SNPRINTF(got + (2U * i), sizeof got - (2U * i), "%02X", total.kept[k][i + 1U]);
        }
        DSD_SNPRINTF(tag, sizeof tag, "random vector: record %d is frame %d", k, frame);
        rc |= expect_str(tag, got, k_golden_provoice[frame].params);
    }
    rig_close(&r);
    return rc;
}

/* A frame past correction: mbelib-neo repeats the frame before it. */
#define K_PV_DAMAGED "FFFFE0FFFFFFFFFFFEFFFFFEFFFE00FFFE00FFFFFE"

/* @p before clear frames, a group of four marked ones (@p group: golden frames from there on, or malformed ones when
   negative), @p damaged damaged frames and @p after clear ones. */
static void
resumed_json(char* out, size_t cap, int before, int group, int marked, int damaged, int after) {
    size_t len = (size_t)DSD_SNPRINTF(out, cap, "%s", K_PV_HEAD("GROUP", "", "false"));
    const int total = before + marked + damaged + after;
    for (int i = 0; i < total && len < cap; i++) {
        const int in_group = i >= before && i < before + marked;
        const char* hex = k_golden_provoice[i % GOLDEN_COUNT(k_golden_provoice)].hex;
        if (in_group) {
            hex = group < 0 ? K_PV_SHORT : k_golden_provoice[(group + i) % GOLDEN_COUNT(k_golden_provoice)].hex;
        } else if (i >= before + marked && i < before + marked + damaged) {
            hex = K_PV_DAMAGED;
        } else if (i >= before + marked) {
            hex = k_golden_provoice[i - before - marked - damaged].hex;
        }
        len += (size_t)DSD_SNPRINTF(out + len, cap - len, "%s{%s\"time\":1700000000000,\"hex\":\"%s\"}",
                                    i > 0 ? "," : "", in_group && i == before ? K_VECTOR(K_PV_MI) : "", hex);
    }
    if (len < cap) {
        (void)DSD_SNPRINTF(out + len, cap - len, "]}");
    }
}

/* Nothing of a muted frame is in the speech after it: with the same frames around them, two groups of different speech,
   and one of malformed frames, leave the same samples and records on every output, also when the first frame heard
   again is one the decoder conceals from what came before. And speech resumes as a new file's starts: a marked group
   ahead of a call leaves the call's own audio as it is without it. */
static int
test_muted_frames_shape_no_speech(void) {
    static const int k_groups[] = {5, 8, -1};
    static char json[4096];
    int rc = 0;
    for (int out = 0; out < OUT_COUNT; out++) {
        char tag[160];
        for (int damaged = 0; damaged <= 4; damaged += 4) {
            for (int before = 0; before <= 4; before += 4) {
                resumed_json(json, sizeof json, before, 0, 4, damaged, 8);
                const capture_total first = play_to(json, (output_kind)out, KEYS_NONE, NULL);
                DSD_SNPRINTF(tag, sizeof tag, "speech after a muted group on %s (%d before, %d damaged)",
                             k_output_names[out], before, damaged);
                rc |= expect_int(tag, first.frames, before + damaged + 8);
                for (size_t g = 0; g < sizeof k_groups / sizeof k_groups[0]; g++) {
                    resumed_json(json, sizeof json, before, k_groups[g], 4, damaged, 8);
                    const capture_total other = play_to(json, (output_kind)out, KEYS_NONE, NULL);
                    rc |= expect_int(tag, other.sum, first.sum);
                }
            }
            resumed_json(json, sizeof json, 0, 0, 4, damaged, 8);
            const capture_total after = play_to(json, (output_kind)out, KEYS_NONE, NULL);
            resumed_json(json, sizeof json, 0, 0, 0, damaged, 8);
            const capture_total alone = play_to(json, (output_kind)out, KEYS_NONE, NULL);
            DSD_SNPRINTF(tag, sizeof tag, "speech starts afresh on %s (%d damaged)", k_output_names[out], damaged);
            rc |= expect_int(tag, after.sum, alone.sum);
        }
    }
    return rc;
}

/* The last TAIL_FRAMES frames of @p json, after whatever comes before them, are those of @p alone, the same frames in a
   file of their own (@p same), or are not. */
static int
expect_tail(const char* label, const char* json, const char* alone, int same) {
    int rc = 0;
    g_steady = 1;
    for (int out = OUT_SPEAKER; out <= OUT_CALL_WAV; out++) {
        const capture_total got = play_to(json, (output_kind)out, KEYS_NONE, NULL);
        const capture_total want = play_to(alone, (output_kind)out, KEYS_NONE, NULL);
        char tag[160];
        DSD_SNPRINTF(tag, sizeof tag, "%s, on %s", label, k_output_names[out]);
        rc |= expect_int(tag, want.frames, TAIL_FRAMES);
        rc |= expect_int(tag, got.frames > TAIL_FRAMES, 1);
        rc |= expect_int(tag, got.tail == want.tail, same);
    }
    g_steady = 0;
    return rc;
}

/* The speech decoder starts afresh at the first frame heard after a muted message in the middle of a call: four clear
   frames, four marked ones, then a damaged frame and seven more, whose damaged frame is what a new file's is, not the
   last clear frame again. */
static int
test_speech_restarts_after_a_mute(void) {
    static char json[4096];
    static char alone[4096];
    resumed_json(json, sizeof json, 4, 5, 4, 1, TAIL_FRAMES - 1);
    resumed_json(alone, sizeof alone, 0, 0, 0, 1, TAIL_FRAMES - 1);
    int rc = expect_tail("damaged frame after a mid-call mute", json, alone, 1);
    /* With no message muted between, the damaged frame is concealed from the clear ones, as on air. */
    resumed_json(json, sizeof json, 4, 0, 0, 1, TAIL_FRAMES - 1);
    rc |= expect_tail("damaged frame in clear speech", json, alone, 0);
    return rc;
}

/* The damaged frame of each YSF rate: mbelib-neo conceals it from the frames before it, and many mute those after. */
#define K_VD_DAMAGED "0123456789ABCDEF01"
#define K_VW_DAMAGED "0123456789ABCDEF0123456789ABCDEF0123"

/* A YSF call of @p before frames of @p first, then TAIL_FRAMES more: @p lead (NULL: none), and @p rest's in turn. */
static void
two_rate_json(char* out, size_t cap, const char* first, int before, const char* lead, const golden_frame* rest,
              int count) {
    size_t len = (size_t)DSD_SNPRINTF(out, cap, "%s", K_YSF_HEAD("AMBE+2 HALF RATE", ""));
    for (int i = 0; i < before + TAIL_FRAMES && len < cap; i++) {
        const char* hex = i < before ? first : rest[(i - before) % count].hex;
        if (i == before && lead != NULL) {
            hex = lead;
        }
        len += (size_t)DSD_SNPRINTF(out + len, cap - len, "%s{\"hex\":\"%s\"}", i > 0 ? "," : "", hex);
    }
    if (len < cap) {
        (void)DSD_SNPRINTF(out + len, cap - len, "]}");
    }
}

/* Half and full rate share one speech decoder, and a frame of one says nothing of the other's: where a YSF call changes
   rate the decoder starts afresh, so frames of one rate neither mute nor stand in for the other's after them. */
static int
test_speech_restarts_at_a_rate_change(void) {
    static char json[8192];
    static char alone[8192];

    static const struct {
        const char* label;
        const char* first;
        const char* lead;
        const golden_frame* rest;
        int count;
        int same;
    } k_cases[] = {
        {"full rate after damaged half rate", K_VD_DAMAGED, NULL, k_golden_ysf_vw, GOLDEN_COUNT(k_golden_ysf_vw), 1},
        {"full rate after clear half rate", K_VD_FRAME, NULL, k_golden_ysf_vw, GOLDEN_COUNT(k_golden_ysf_vw), 1},
        {"damaged full rate after clear half rate", K_VD_FRAME, K_VW_DAMAGED, k_golden_ysf_vw,
         GOLDEN_COUNT(k_golden_ysf_vw), 1},
        {"half rate after damaged full rate", K_VW_DAMAGED, NULL, k_golden_ysf_vd2, GOLDEN_COUNT(k_golden_ysf_vd2), 1},
        {"half rate after clear full rate", K_VW_FRAME, NULL, k_golden_ysf_vd2, GOLDEN_COUNT(k_golden_ysf_vd2), 1},
        {"damaged half rate after clear full rate", K_VW_FRAME, K_VD_DAMAGED, k_golden_ysf_vd2,
         GOLDEN_COUNT(k_golden_ysf_vd2), 1},
        /* Frames of one rate go on from each other. */
        {"damaged half rate after clear half rate", K_VD_FRAME, K_VD_DAMAGED, k_golden_ysf_vd2,
         GOLDEN_COUNT(k_golden_ysf_vd2), 0},
        {"damaged full rate after clear full rate", K_VW_FRAME, K_VW_DAMAGED, k_golden_ysf_vw,
         GOLDEN_COUNT(k_golden_ysf_vw), 0},
    };

    int rc = 0;
    for (size_t c = 0; c < sizeof k_cases / sizeof k_cases[0]; c++) {
        two_rate_json(json, sizeof json, k_cases[c].first, 50, k_cases[c].lead, k_cases[c].rest, k_cases[c].count);
        two_rate_json(alone, sizeof alone, "", 0, k_cases[c].lead, k_cases[c].rest, k_cases[c].count);
        rc |= expect_tail(k_cases[c].label, json, alone, k_cases[c].same);
    }
    return rc;
}

/* The captures one run made. */
static replay_list g_made;

static int
add_made_capture(const char* name, void* user) {
    const size_t len = strlen(name);
    const char* ext = len > 4U ? name + len - 4U : "";
    if ((strcmp(ext, ".imc") != 0 && strcmp(ext, ".amb") != 0) || g_made.files >= CAPTURE_FILES) {
        return 0;
    }
    expect_read(name,
                dsd_test_path_join(g_made.path[g_made.files], sizeof g_made.path[0], (const char*)user, name) == 0);
    g_made.files++;
    return 0;
}

/* The bytes in @p path, which a test's captures are told apart by. */
static long
file_bytes(const char* path) {
    FILE* f = dsd_fopen_existing_regular_file(path, "rb");
    long n = -1;
    if (f != NULL) {
        n = fseek(f, 0L, SEEK_END) == 0 ? ftell(f) : -1;
        (void)fclose(f);
    }
    expect_read(path, n > 0);
    return n;
}

static int
compare_paths_by_size(const void* a, const void* b) {
    const long x = file_bytes((const char*)a);
    const long y = file_bytes((const char*)b);
    return (x > y) - (x < y);
}

/* @p json played, captured with -d, and its captures replayed in their order sound the same, sample for sample. Each
   segment of @p json is longer than the one before it, so their sizes give the order. */
static int
round_trip_case(const char* label, const char* json, int segments) {
    char tag[160];
    int rc = 0;
    g_steady = 1;
    const capture_total heard = play_to(json, OUT_SPEAKER, KEYS_NONE, NULL);
    play_rig r;
    rig_open(&r);
    r.opts->audio_gain = 1.0f;
    r.opts->use_hpf_d = 1;
    DSD_SNPRINTF(r.opts->mbe_out_dir, sizeof r.opts->mbe_out_dir, "%s", r.dir);
    dsd_voice_chain_set_observer_for_test(steady_noise, NULL);
    rig_play(&r, json);
    dsd_voice_chain_set_observer_for_test(NULL, NULL);
    DSD_MEMSET(&g_made, 0, sizeof g_made);
    (void)dsd_dir_list(r.dir, add_made_capture, r.dir);
    qsort(g_made.path, (size_t)g_made.files, sizeof g_made.path[0], compare_paths_by_size);
    static char program[] = "dsd-neo";
    g_made.argv[0] = program;
    for (int i = 0; i < g_made.files; i++) {
        g_made.argv[i + 1] = g_made.path[i];
    }
    DSD_SNPRINTF(tag, sizeof tag, "%s: captures", label);
    rc |= expect_int(tag, g_made.files, segments);
    g_replay = &g_made;
    const capture_total replayed = play_to(NULL, OUT_SPEAKER, KEYS_NONE, NULL);
    g_replay = NULL;
    g_steady = 0;
    rig_close(&r);
    DSD_SNPRINTF(tag, sizeof tag, "%s: frames replayed", label);
    rc |= expect_int(tag, replayed.frames, heard.frames);
    DSD_SNPRINTF(tag, sizeof tag, "%s: the same samples", label);
    rc |= expect_int(tag, replayed.sum, heard.sum);
    return rc;
}

/* A capture ends where speech starts afresh inside a file, after a muted message or at a change of rate, since -r
   starts each capture afresh: what is replayed is what was heard, a damaged frame first after the restart included. */
static int
test_captures_replay_as_heard(void) {
    static char json[8192];
    resumed_json(json, sizeof json, 4, 5, 4, 1, 7);
    int rc = round_trip_case("speech after a mute", json, 2);
    resumed_json(json, sizeof json, 4, 0, 0, 1, 7);
    rc |= round_trip_case("speech with no mute", json, 1);
    two_rate_json(json, sizeof json, K_VD_FRAME, 3, K_VW_DAMAGED, k_golden_ysf_vw, GOLDEN_COUNT(k_golden_ysf_vw));
    rc |= round_trip_case("a change of rate", json, 2);
    return rc;
}

/* --- A target the file leaves out, against the talkgroup policy --- */

static void
add_group_row(play_rig* r, const char* pattern, const char* mode, int record) {
    dsd_tg_policy_entry row;
    int rc = dsd_tg_policy_make_exact_entry(0U, mode, "ROW", DSD_TG_POLICY_SOURCE_IMPORTED, &row);
    row.record = record ? row.record : 0U;
    if (rc == 0 && pattern != NULL) {
        row.kind = DSD_TG_POLICY_ROW_PATTERN;
        DSD_SNPRINTF(row.pattern, sizeof row.pattern, "%s", pattern);
        rc = dsd_tg_policy_add_pattern_entry(r->state, &row);
    } else if (rc == 0) {
        rc = dsd_tg_policy_append_exact(r->state, &row);
    }
    expect_read("a policy row", rc == 0);
}

static void
zero_blocked(play_rig* r) {
    add_group_row(r, NULL, "B", 1);
}

static void
zero_not_recorded(play_rig* r) {
    add_group_row(r, NULL, "A", 0);
}

static void
one_digit_blocked(play_rig* r) {
    add_group_row(r, "x", "B", 1);
}

static void
others_blocked(play_rig* r) {
    add_group_row(r, "*", "B", 1);
}

static void
zero_listed_allow_list(play_rig* r) {
    add_group_row(r, NULL, "A", 1);
    r->opts->trunk_use_allow_list = 1;
}

static void
others_listed_allow_list(play_rig* r) {
    add_group_row(r, "*", "A", 1);
    r->opts->trunk_use_allow_list = 1;
}

static void
zero_listed_unknown_only(play_rig* r) {
    add_group_row(r, NULL, "A", 1);
    r->opts->record_unknown_only = 1;
}

static void
radio_blocked(play_rig* r) {
    expect_read("a radio row", dsd_test_install_radio_policy(r->state, 5678U, "B", 1, 1, 1) == 0);
}

/* A played call that names no target is of a talkgroup no row lists, never of group 0: a `0` row, or a pattern that
   takes 0 for its number, neither blocks, admits nor knows it; the `*` row, every other talkgroup's, does decide it,
   and so does the radio list, its source being known. A private call's callee is no talkgroup. */
static int
test_missing_target_against_the_policy(void) {
    static const struct {
        const char* label;
        void (*policy)(play_rig* r);
        int heard;
        int recorded;
    } k_rows[] = {
        {"0 blocked", zero_blocked, 1, 1},
        {"0 record=off", zero_not_recorded, 1, 1},
        {"x blocked", one_digit_blocked, 1, 1},
        {"* blocked", others_blocked, 0, 0},
        {"0 on the allow list", zero_listed_allow_list, 0, 0},
        {"* on the allow list", others_listed_allow_list, 1, 1},
        {"0 known, record unknown only", zero_listed_unknown_only, 1, 1},
        {"the radio blocked", radio_blocked, 0, 0},
    };

    static const struct {
        const char* label;
        const char* json;
        int priv;
    } k_calls[] = {
        {"group", K_PV_HEAD("GROUP", "\"from\":\"5678\",", "false") K_PV_CLEAR "]}", 0},
        {"private", K_PV_HEAD("INDIVIDUAL", "\"from\":\"5678\",", "false") K_PV_CLEAR "]}", 1},
        {"YSF", K_YSF_HEAD("AMBE+2 HALF RATE", "\"from\":\"N0CALL\",") K_VD "," K_VD "," K_VD "," K_VD "]}", 0},
    };

    int rc = 0;
    for (size_t p = 0; p < sizeof k_rows / sizeof k_rows[0]; p++) {
        g_run_policy = k_rows[p].policy;
        for (size_t c = 0; c < sizeof k_calls / sizeof k_calls[0]; c++) {
            const int by_radio = k_rows[p].policy == radio_blocked;
            int heard = k_rows[p].heard;
            int recorded = k_rows[p].recorded;
            if (by_radio && c == 2U) {
                heard = recorded = 1; /* a callsign is on no radio list */
            } else if (k_calls[c].priv && !by_radio) {
                /* Talkgroup patterns are not a private call's, and an allow list with neither radio refuses it. */
                heard = recorded =
                    k_rows[p].policy != zero_listed_allow_list && k_rows[p].policy != others_listed_allow_list;
            }
            for (int out = 0; out < OUT_COUNT; out++) {
                char tag[200];
                const capture_total got = play_to(k_calls[c].json, (output_kind)out, KEYS_NONE, NULL);
                DSD_SNPRINTF(tag, sizeof tag, "%s with no target, %s, on %s", k_calls[c].label, k_rows[p].label,
                             k_output_names[out]);
                rc |= expect_int(tag, got.frames, (out == OUT_SPEAKER ? heard : recorded) ? 4 : 0);
            }
            /* What the row's export verdict is judged on: the same call. */
            play_rig r;
            rig_open(&r);
            k_rows[p].policy(&r);
            rig_play(&r, k_calls[c].json);
            char tag[200];
            DSD_SNPRINTF(tag, sizeof tag, "%s with no target, %s: the export", k_calls[c].label, k_rows[p].label);
            rc |= expect_int(tag, r.state->event_history_s[0].Event_History_Items[0].stream_blocked, heard == 0);
            rig_close(&r);
        }
    }
    g_run_policy = NULL;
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

/* The keys load_keys() loads outlast the reader's start and are the metadata's: a P25 call marked with each algorithm
   is withheld without them and heard with them. */
static int
test_loaded_keys_are_usable(void) {
    static const char* const k_algorithms[] = {"170", "129", "132"}; /* RC4, DES, AES-256 */
    int rc = 0;
    for (size_t a = 0; a < sizeof k_algorithms / sizeof k_algorithms[0]; a++) {
        char json[512];
        DSD_SNPRINTF(json, sizeof json,
                     "{\"protocol\":\"APCO25-PHASE1\",\"version\":2,\"call_type\":\"GROUP\",\"to\":\"1234\","
                     "\"encrypted\":true,\"frames\":[{\"encryption_algorithm\":%s,\"encryption_key_id\":" K_KEY_ID
                     ",\"encryption_mi\":\"" K_PV_MI "\",\"hex\":\"" K_VW_FRAME "\"},{\"hex\":\"" K_VW_FRAME "\"}]}",
                     k_algorithms[a]);
        rc |= expect_int("P25 call, no key", play_to(json, OUT_STATIC_WAV, KEYS_NONE, NULL).frames, 0);
        rc |= expect_int("P25 call, its key loaded", play_to(json, OUT_STATIC_WAV, KEYS_LOADED, NULL).frames, 2);
    }
    return rc;
}

/* A forced algorithm and loaded keys leave nothing on the call or in the decoder's state. */
static int
test_keys_name_no_algorithm(void) {
    static const char* const k_json[] = {K_YSF_HEAD("AMBE+2 HALF RATE", "") K_VD "]}",
                                         K_PV_HEAD("GROUP", K_PV_TO, "false") K_PV "]}"};
    int rc = 0;
    for (size_t c = 0; c < sizeof k_json / sizeof k_json[0]; c++) {
        play_rig r;
        rig_open(&r);
        load_keys(r.state, KEYS_FORCED_STREAM);
        rig_play(&r, k_json[c]);
        dsd_call_snapshot call;
        rc |= expect_int("forced algorithm: a call", dsd_call_state_get(r.state, 0U, &call), 1);
        rc |= expect_int("forced algorithm: clear", call.crypto, DSD_CALL_CRYPTO_CLEAR);
        rc |= expect_int("forced algorithm: none on the call", call.algid, 0);
        rc |= expect_int("forced algorithm: none in the decoder state", r.state->payload_algid, 0);
        rig_close(&r);
    }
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
    /* One call, whose target is known only when the file gives it: a missing "to" is no group 0 and no all-call. */
    rc |= expect_int(tag, (long long)call.epoch, 1);
    rc |= expect_int(tag, dsd_call_snapshot_target_is_known(&call), target != 0U);
    rc |= expect_int(tag, dsd_call_snapshot_is_edacs_all_call(&call), 0);
    rc |= expect_str(tag, call.target_text, "");
    /* The file names no site, channel or addressing, so neither does its line. */
    const Event_History* row = &r.state->event_history_s[0].Event_History_Items[0];
    rc |= expect_has(tag, row->event_string, line, 1);
    static const char* const k_absent[] = {"Analog", "AFS", "ite", "ITE", "LCN", "LID", "All", "Group 0"};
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
    const unsigned options = EDACS_IS_VOICE | EDACS_IS_DIGITAL;
    int rc = 0;
    /* No addressing set, standard, extended: the line is the same. */
    for (int ea_mode = -1; ea_mode <= 1; ea_mode++) {
        rc |= provoice_identity_case("GROUP", K_PV_TO, ea_mode, DSD_CALL_KIND_GROUP_VOICE, 1234U, 5678U, options,
                                     "TGT: 0001234; SRC: 0005678; Digital Group Voice Call;");
        rc |= provoice_identity_case("INDIVIDUAL", K_PV_TO, ea_mode, DSD_CALL_KIND_PRIVATE_VOICE, 1234U, 5678U, options,
                                     "TGT: 0001234; SRC: 0005678; Digital I Voice Call;");
        /* SDRTrunk leaves out an ID it has not heard, and "0", the system all-call: the file does not say which. */
        rc |= provoice_identity_case("GROUP", "", ea_mode, DSD_CALL_KIND_GROUP_VOICE, 0U, 0U, options,
                                     "TGT: __UNK; SRC: __UNK; Digital Group Voice Call;");
        rc |= provoice_identity_case("GROUP", "\"from\":\"5678\",", ea_mode, DSD_CALL_KIND_GROUP_VOICE, 0U, 5678U,
                                     options, "TGT: __UNK; SRC: 0005678; Digital Group Voice Call;");
        rc |= provoice_identity_case("INDIVIDUAL", "\"to\":\"1234\",", ea_mode, DSD_CALL_KIND_PRIVATE_VOICE, 1234U, 0U,
                                     options, "TGT: 0001234; SRC: __UNK; Digital I Voice Call;");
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
   call's encryption. The event line says so as a live encrypted call's does. */
static int
test_encryption_shown(void) {
    static const struct {
        const char* label;
        const char* json;
        const char* line;
        int enc;
    } k_cases[] = {
        {"encrypted ProVoice", K_PV_HEAD("GROUP", K_PV_TO, "true") K_PV_FLAGGED "]}",
         "TGT: 0001234; SRC: 0005678; Digital Group Voice Call; ENC; ", 1},
        {"flagged group in a clear ProVoice call",
         K_PV_HEAD("GROUP", K_PV_TO, "false") K_PV_CLEAR "," K_PV_FLAGGED "]}",
         "TGT: 0001234; SRC: 0005678; Digital Group Voice Call; ", 0},
        {"YSF marked encrypted",
         "{\"protocol\":\"YSF\",\"version\":2,\"from\":\"N0CALL\",\"encrypted\":true,\"frames\":[" K_VD "]}", "N0CALL",
         1},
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
        rc |= expect_has(k_cases[c].label, staged_line(&r), k_cases[c].line, 1);
        rc |= expect_has(k_cases[c].label, staged_line(&r), "ENC;", k_cases[c].enc);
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
        /* What a radio sends as a quote or a backslash, SDRTrunk's JSON writer escapes. */
        {"a quote and a backslash", "\"from\":\"N0\\\"C\\\\L\",\"to\":\"\\\\\\\"\",", "N0\"C\\L", "\\\""},
        /* No callsign field holds a byte outside printable ASCII. */
        {"a letter outside ASCII", "\"from\":\"N0\xC3\xA9\",", "N0__", ""},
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

    /* A file stopped before its first voice frame, after one that had voice: the first file's mark is not the second's,
       and the second's call leaves no row. */
    rig_open(&r);
    rig_play(&r, K_YSF_HEAD("AMBE+2 HALF RATE", "") K_VD "]}");
    dsd_call_snapshot call;
    rc |= expect_int("YSF with voice: a call", dsd_call_state_get(r.state, 0U, &call), 1);
    rc |= expect_int("YSF with voice: vouched for", call.replay, DSD_CALL_REPLAY_PLAYED | DSD_CALL_REPLAY_VOICE);
    g_stop_at_malformed = 1;
    rig_play(&r, K_YSF_HEAD("AMBE+2 HALF RATE", "") K_HEX("87D0") "," K_VD "]}");
    g_stop_at_malformed = 0;
    dsd_exitflag_store(0);
    rc |= expect_int("YSF stopped before its voice", r.result.outcome, DSD_MBE_FILE_STOPPED);
    rc |= expect_int("YSF stopped before its voice: no frame", (long long)r.result.frames_played, 0);
    rc |= expect_int("YSF stopped before its voice: a call", dsd_call_state_get(r.state, 0U, &call), 1);
    rc |= expect_int("YSF stopped before its voice: not vouched for", call.replay, DSD_CALL_REPLAY_PLAYED);
    rc |= expect_int("YSF stopped before its voice: the first file's row alone", (long long)rows_after_end(&r), 1);
    rig_close(&r);
    return rc;
}

/* --- During playback --- */

/* Each frame of an export takes its 20 ms of a real-time output, whether it is heard, muted, of an encrypted call or
   lost. From the first that is not lost on, each is a step of the playlist too (commands, status), and what the
   frontends are shown is the file's call. */
static int
test_frames_take_their_time(void) {
    static const struct {
        const char* label;
        const char* json;
        int frames;
        int first; /* the first frame not lost, which the first publication goes out with */
        int enc;
        int nameless;
        uint32_t target; /* the row's */
        const char* line;
    } k_cases[] = {
        {"clear ProVoice", K_PV_HEAD("GROUP", K_PV_TO, "false") K_PV_CLEAR "]}", 4, 1, 0, 0, 1234U,
         "TGT: 0001234; SRC: 0005678; Digital Group Voice Call;"},
        {"a muted message, then a clear one", K_PV_HEAD("GROUP", K_PV_TO, "false") K_PV_FLAGGED "," K_PV_CLEAR "]}", 8,
         1, 0, 0, 1234U, "TGT: 0001234; SRC: 0005678; Digital Group Voice Call;"},
        {"encrypted ProVoice", K_PV_HEAD("INDIVIDUAL", K_PV_TO, "true") K_PV_CLEAR "]}", 4, 1, 1, 0, 1234U,
         "TGT: 0001234; SRC: 0005678; Digital I Voice Call; ENC;"},
        {"ProVoice with frames lost",
         K_PV_HEAD("GROUP", K_PV_TO, "false")
             K_HEX(K_PV_SHORT) "," K_HEX(K_VD_FRAME) "," K_PV "," K_HEX(K_PV_SHORT) "," K_PV "," K_HEX(K_PV_SHORT) "]}",
         6, 3, 0, 0, 1234U, "TGT: 0001234; SRC: 0005678; Digital Group Voice Call;"},
        {"encrypted ProVoice with frames lost",
         K_PV_HEAD("GROUP", K_PV_TO, "true") K_HEX(K_PV_SHORT) "," K_PV "," K_HEX(K_PV_SHORT) "]}", 3, 2, 1, 0, 1234U,
         "ENC;"},
        {"ProVoice that names no one", K_PV_HEAD("GROUP", "", "false") K_PV_CLEAR "]}", 4, 1, 0, 1, 0U,
         "TGT: __UNK; SRC: __UNK;"},
        {"YSF at both rates with a frame lost",
         K_YSF_HEAD("AMBE+2 HALF RATE", "\"from\":\"N0CALL\",") K_VD "," K_HEX("87D0") "," K_VW "]}", 3, 1, 0, 0, 0U,
         "SRC: N0CALL"},
        {"YSF that names no one", K_YSF_HEAD("AMBE+2 HALF RATE", "") K_HEX("87D0") "," K_VD "," K_VD "," K_VD "]}", 4,
         2, 0, 1, 0U, "YSF"},
        {"encrypted YSF",
         "{\"protocol\":\"YSF\",\"version\":2,\"from\":\"N0CALL\",\"encrypted\":true,\"frames\":[" K_VD "," K_VD "]}",
         2, 1, 1, 0, 0U, "ENC;"},
        {"encrypted YSF that names no one",
         "{\"protocol\":\"YSF\",\"version\":2,\"encrypted\":true,\"frames\":[" K_VD "," K_VD "]}", 2, 1, 1, 1, 0U,
         "ENC;"},
    };

    int rc = 0;
    for (size_t c = 0; c < sizeof k_cases / sizeof k_cases[0]; c++) {
        const char* tag = k_cases[c].label;
        play_rig r;
        rig_open(&r);
        watch_start(&r);
        rig_play(&r, k_cases[c].json);
        watch_end();
        rc |= expect_int(tag, r.result.outcome, DSD_MBE_FILE_PLAYED);
        rc |= expect_int(tag, g_steps, k_cases[c].frames - k_cases[c].first + 1);
        rc |= expect_int(tag, g_sleeps, k_cases[c].frames);
        rc |= expect_int(tag, (long long)(g_ns / 1000000U), k_cases[c].frames * 20LL);
        rc |= expect_int(tag, g_seen_n >= 2, 1); /* the first frame's and the file's end */
        rc |= expect_int(tag, g_seen[0].steps, 1);
        rc |= expect_int(tag, g_seen[0].waits, k_cases[c].first - 1);
        for (int i = 0; i < g_seen_n; i++) {
            rc |= expect_int(tag, g_seen[i].line.state, DSD_APP_CALL_LINE_ACTIVE);
            rc |= expect_int(tag, g_seen[i].line.enc, k_cases[c].enc);
            rc |= expect_int(tag, g_seen[i].line.identityless, k_cases[c].nameless);
            rc |= expect_int(tag, g_seen[i].line.alg_known | g_seen[i].line.kid_known, 0);
            rc |= expect_int(tag, (long long)g_seen[i].line.tg_id, k_cases[c].target);
        }
        /* The row is staged before the first frame: whole in the first wait, a lost frame's included. */
        rc |= expect_int(tag, g_at_wait1.row_target, k_cases[c].target);
        rc |= expect_int(tag, g_at_wait1.row_source, k_cases[c].target != 0U ? 5678 : 0);
        rc |= expect_int(tag, g_at_wait1.row_enc, k_cases[c].enc);
        rc |= expect_has(tag, g_at_wait1.row_line, k_cases[c].line, 1);
        rc |= expect_int(tag, (long long)rows_after_end(&r), 1);
        rig_close(&r);
    }
    return rc;
}

/* A Stop while the frames ahead of the first voice are lost: the call nothing played of was never shown, and an
   anonymous one leaves no row, encrypted or not; one that names a party keeps its. A frame played, muted or
   not, does. */
static int
test_stop_before_the_voice(void) {
    static const struct {
        const char* label;
        const char* json;
        int rows;
    } k_cases[] = {
        {"YSF", K_YSF_HEAD("AMBE+2 HALF RATE", "") K_HEX("87D0") "," K_HEX("87D0") "," K_VD "]}", 0},
        {"ProVoice", K_PV_HEAD("GROUP", "", "false") K_HEX(K_PV_SHORT) "," K_HEX(K_PV_SHORT) "," K_PV "]}", 0},
        {"private ProVoice", K_PV_HEAD("INDIVIDUAL", "", "false") K_HEX(K_PV_SHORT) "," K_HEX(K_PV_SHORT) "," K_PV "]}",
         0},
        {"encrypted ProVoice", K_PV_HEAD("GROUP", "", "true") K_HEX(K_PV_SHORT) "," K_HEX(K_PV_SHORT) "," K_PV "]}", 0},
        {"encrypted YSF",
         "{\"protocol\":\"YSF\",\"version\":2,\"encrypted\":true,\"frames\":[" K_HEX("87D0") "," K_HEX("87D0") "," K_VD
                                                                                                               "]}",
         0},
        {"ProVoice with a source",
         K_PV_HEAD("GROUP", "\"from\":\"5678\",", "false") K_HEX(K_PV_SHORT) "," K_HEX(K_PV_SHORT) "," K_PV "]}", 1},
        {"ProVoice after a frame", K_PV_HEAD("GROUP", "", "false") K_PV "," K_HEX(K_PV_SHORT) "," K_PV "]}", 1},
        {"encrypted ProVoice after a frame", K_PV_HEAD("GROUP", "", "true") K_PV "," K_HEX(K_PV_SHORT) "," K_PV "]}",
         1},
    };

    int rc = 0;
    for (size_t c = 0; c < sizeof k_cases / sizeof k_cases[0]; c++) {
        const char* tag = k_cases[c].label;
        const int played = strstr(tag, "after a frame") != NULL;
        play_rig r;
        rig_open(&r);
        watch_start(&r);
        g_stop_at = 2;
        rig_play(&r, k_cases[c].json);
        watch_end();
        dsd_exitflag_store(0);
        rc |= expect_int(tag, r.result.outcome, DSD_MBE_FILE_STOPPED);
        rc |= expect_int(tag, g_sleeps, 2);
        rc |= expect_int(tag, g_steps, played ? 2 : 0);
        rc |= expect_int(tag, g_seen_n > 0, played);
        rc |= expect_int(tag, (long long)rows_after_end(&r), k_cases[c].rows);
        rig_close(&r);
    }
    return rc;
}

/* Lost frames refresh the status as played ones do: due 50 ms after the last, so with the fourth and the seventh frame
   of 20 ms; and at once when a frontend attaches among them, though it was there for no played one. */
static int
test_lost_frames_refresh_the_status(void) {
    static const char* const k_json[] = {
        K_PV_HEAD("GROUP", K_PV_TO, "false") K_PV "," K_HEX(K_PV_SHORT) "," K_HEX(K_PV_SHORT) "," K_HEX(
            K_PV_SHORT) "," K_HEX(K_PV_SHORT) "," K_HEX(K_PV_SHORT) "," K_HEX(K_PV_SHORT) "]}",
        K_YSF_HEAD("AMBE+2 HALF RATE", "\"from\":\"N0CALL\",") K_VD "," K_HEX("87D0") "," K_HEX("87D0") "," K_HEX(
            "87D0") "," K_HEX("87D0") "," K_HEX("87D0") "," K_HEX("87D0") "]}",
    };
    static const int k_from_start[] = {0, 3, 6, 7}; /* the waits before each publication, the last the file's end */
    static const int k_attached[] = {2, 5, 7};

    int rc = 0;
    for (int late = 0; late < 2; late++) {
        const int* want = late ? k_attached : k_from_start;
        const int n = late ? 3 : 4;
        for (size_t c = 0; c < sizeof k_json / sizeof k_json[0]; c++) {
            play_rig r;
            rig_open(&r);
            watch_start(&r);
            if (late) {
                dsd_telemetry_hooks_set((dsd_telemetry_hooks){0});
                g_attach_at = 2;
            }
            rig_play(&r, k_json[c]);
            watch_end();
            rc |= expect_int("lost frames: publications", g_seen_n, n);
            for (int i = 0; i < n; i++) {
                rc |= expect_int("lost frames: waits before one", g_seen[i].waits, want[i]);
                rc |= expect_int("lost frames: the call", g_seen[i].line.state, DSD_APP_CALL_LINE_ACTIVE);
            }
            rig_close(&r);
        }
    }
    return rc;
}

/* The frontends' own queue, whose drain publishes after each command: a command sent before the file waits while the
   frames ahead of the first played one are lost, so a call stopped there is never shown, and runs with that one. */
static int
test_commands_wait_for_the_first_played_frame(void) {
    static const char* const k_json[] = {
        K_PV_HEAD("GROUP", K_PV_TO, "false") K_HEX(K_PV_SHORT) "," K_HEX(K_PV_SHORT) "," K_PV "]}",
        K_YSF_HEAD("AMBE+2 HALF RATE", "\"from\":\"N0CALL\",") K_HEX("87D0") "," K_HEX("87D0") "," K_VD "]}",
    };

    int rc = 0;
    for (int stop = 0; stop <= 2; stop++) {
        for (size_t c = 0; c < sizeof k_json / sizeof k_json[0]; c++) {
            play_rig r;
            rig_open(&r);
            watch_start(&r);
            dsd_app_frontend_runtime_start(r.opts, r.state);
            dsd_telemetry_hooks_set((dsd_telemetry_hooks){.publish_snapshot = on_publish});
            (void)dsd_app_command_submit(DSD_APP_CMD_TOGGLE_MUTE, NULL, 0);
            g_stop_at = stop;
            rig_play(&r, k_json[c]);
            const int unmuted = r.opts->audio_out == 1;
            dsd_app_frontend_runtime_stop();
            watch_end();
            dsd_exitflag_store(0);
            if (stop != 0) {
                rc |= expect_int("commands: stopped", r.result.outcome, DSD_MBE_FILE_STOPPED);
                rc |= expect_int("commands: no wait after the Stop", g_sleeps, stop);
                rc |= expect_int("commands: the call never shown", g_seen_n, 0);
                rc |= expect_int("commands: none taken", unmuted, 0);
            } else {
                rc |= expect_int("commands: played", r.result.outcome, DSD_MBE_FILE_PLAYED);
                rc |= expect_int("commands: taken with the first played frame", unmuted, 1);
                rc |= expect_int("commands: shown", g_seen_n >= 2, 1);
                rc |= expect_int("commands: not before that frame", g_seen[0].waits, 2);
            }
            rig_close(&r);
        }
    }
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
    capture_total total;
    read_captures(r.dir, &total);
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
    capture_total total;
    read_captures(r.dir, &total);
    int rc = expect_int("ProVoice capture: one record", total.frames, 1);
    rc |= expect_int("ProVoice capture: marked ProVoice", total.kept[0][12] & 0x20, 0x20);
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

#define K_DMR_RECORD                                                                                                   \
    "{\"protocol\":\"DMR\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"456\",\"to\":\"123\",\"encrypted\":false," \
    "\"frames\":[{\"hex\":\"3ABF032D9ADEE4CB50\"}]}"
#define K_YSF_RECORD K_YSF_HEAD("AMBE+2 HALF RATE", "\"from\":\"N0CALL\",") K_VD "]}"
#define K_PV_RECORD  K_PV_HEAD("GROUP", K_PV_TO, "false") K_PV_CLEAR "]}"
#define K_REFUSED    DSD_MBE_FILE_NO_CONTENT, "not in the shape SDRTrunk writes"

/* A file with no frame to play, one that names ProVoice or YSF but is not in SDRTrunk's shape, and one stopped in its
   check: none of it plays, nothing opens for it, the earlier file's call goes on as it was, and one line says why. */
static int
test_refused_files_change_nothing(void) {
    static const struct {
        const char* label;
        const char* json;
        int stop;
        dsd_mbe_file_outcome outcome;
        const char* said; /* NULL: nothing (a Stop) */
    } k_cases[] = {
        {"DMR, then ProVoice", K_DMR_RECORD K_PV_RECORD, 0, K_REFUSED},
        {"DMR, then YSF", K_DMR_RECORD "\n" K_YSF_RECORD, 0, K_REFUSED},
        {"ProVoice, then DMR", K_PV_RECORD K_DMR_RECORD, 0, K_REFUSED},
        {"YSF, then DMR with its IDs and encryption ahead of its protocol",
         K_YSF_RECORD "{\"from\":\"456\",\"to\":\"123\",\"encryption_algorithm\":36,\"encryption_key_id\":1,"
                      "\"protocol\":\"DMR\",\"frames\":[{\"hex\":\"3ABF032D9ADEE4CB50\"}]}",
         0, K_REFUSED},
        {"encrypted DMR, then YSF",
         "{\"protocol\":\"DMR\",\"encrypted\":true,\"frames\":[]}{\"protocol\":\"YSF\",\"frames\":[" K_VD "]}", 0,
         K_REFUSED},
        {"DMR, then a YSF record with no frames", K_DMR_RECORD "{\"protocol\":\"YSF\"}", 0, K_REFUSED},
        {"two ProVoice records", K_PV_RECORD K_PV_RECORD, 0, K_REFUSED},
        {"two YSF records", K_YSF_RECORD K_YSF_RECORD, 0, K_REFUSED},
        {"YSF in an array", "[" K_YSF_RECORD "]", 0, K_REFUSED},
        {"ProVoice cut off", K_PV_HEAD("GROUP", K_PV_TO, "false") K_PV_CLEAR, 0, K_REFUSED},
        {"YSF cut off in a frame", K_YSF_HEAD("AMBE+2 HALF RATE", "") K_VD ",{\"hex\":\"87D0", 0, K_REFUSED},
        {"ProVoice out of order",
         "{\"encrypted\":false,\"protocol\":\"EDACS-PROVOICE-IMBE7100\",\"version\":2,\"frames\":[" K_PV_CLEAR "]}", 0,
         K_REFUSED},
        {"ProVoice, encrypted after the frames",
         "{\"protocol\":\"EDACS-PROVOICE-IMBE7100\",\"version\":2,\"frames\":[" K_PV_CLEAR "],\"encrypted\":true}", 0,
         K_REFUSED},
        {"ProVoice, encrypted left out",
         "{\"protocol\":\"EDACS-PROVOICE-IMBE7100\",\"version\":2,\"frames\":[" K_PV_CLEAR "]}", 0, K_REFUSED},
        {"ProVoice, a vector after its hex",
         K_PV_HEAD("GROUP", K_PV_TO, "false") "{\"hex\":\"" K_PV_FRAME "\",\"encryption_mi\":\"" K_PV_MI "\"}]}", 0,
         K_REFUSED},
        {"YSF, IDs ahead of the protocol",
         "{\"from\":\"12345\",\"protocol\":\"YSF\",\"encrypted\":false,\"frames\":[" K_VD "]}", 0, K_REFUSED},
        {"YSF with an unknown member",
         "{\"protocol\":\"YSF\",\"version\":2,\"radio\":\"X\",\"encrypted\":false,\"frames\":[" K_VD "]}", 0,
         K_REFUSED},
        /* Only the two escapes SDRTrunk's writer makes of printable ASCII, and only in a YSF call's IDs. */
        {"YSF, a slash escape", K_YSF_HEAD("AMBE+2 HALF RATE", "\"from\":\"N0CALL\\/R\",") K_VD "]}", 0, K_REFUSED},
        {"YSF, a \\u escape", K_YSF_HEAD("AMBE+2 HALF RATE", "\"to\":\"\\u004e0CALL\",") K_VD "]}", 0, K_REFUSED},
        {"YSF, a control character", K_YSF_HEAD("AMBE+2 HALF RATE", "\"from\":\"N0\x1B[31m\",") K_VD "]}", 0,
         K_REFUSED},
        {"YSF, an escape in its call type", K_YSF_HEAD("AMBE+2 \\\"HALF\\\" RATE", "") K_VD "]}", 0, K_REFUSED},
        {"ProVoice, an escape in its source", K_PV_HEAD("GROUP", "\"from\":\"56\\\"78\",", "false") K_PV_CLEAR "]}", 0,
         K_REFUSED},
        {"malformed ProVoice", K_PV_HEAD("GROUP", K_PV_TO, "false") K_HEX(K_PV_SHORT) "," K_HEX(K_VD_FRAME) "]}", 0,
         DSD_MBE_FILE_NO_CONTENT, "holds no voice frame this reader plays"},
        {"malformed YSF", K_YSF_HEAD("AMBE+2 HALF RATE", "") K_HEX("87D0") "," K_HEX(K_PV_FRAME) "]}", 0,
         DSD_MBE_FILE_NO_CONTENT, "holds no voice frame this reader plays"},
        {"Stop in a ProVoice file's check", K_PV_HEAD("GROUP", K_PV_TO, "false") K_PV_CLEAR "]}", 1,
         DSD_MBE_FILE_STOPPED, NULL},
        {"Stop in a YSF file's check", K_YSF_HEAD("IMBE FULL RATE", "") K_VW "]}", 1, DSD_MBE_FILE_STOPPED, NULL},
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
        DSD_SNPRINTF(r.opts->mbe_out_dir, sizeof r.opts->mbe_out_dir, "%s", r.dir);
        if (k_cases[c].stop) {
            g_stop_calls = 0U;
            dsd_sdrtrunk_test_set_check_hook(stop_hook);
        }
        watch_start(&r);
        rig_play(&r, k_cases[c].json);
        watch_end();
        dsd_sdrtrunk_test_set_check_hook(NULL);
        dsd_exitflag_store(0);
        rc |= expect_int(tag, r.result.outcome, k_cases[c].outcome);
        rc |= expect_int(tag, (long long)r.result.frames_played, 0);
        rc |= expect_int(tag, k_cases[c].stop ? g_stop_calls > 0U : 1, 1);
        rc |= k_cases[c].stop ? expect_str(tag, g_last_log, "") : expect_has(tag, g_last_log, k_cases[c].said, 1);
        rc |= expect_int(tag, g_ready_calls, 0);                 /* no output was asked to open */
        rc |= expect_int(tag, g_seen_n + g_steps + g_sleeps, 0); /* and no frontend heard of it, nor did it take time */
        capture_total total;
        read_captures(r.dir, &total);
        rc |= expect_int(tag, total.files, 0);
        dsd_call_snapshot after;
        rc |= expect_int(tag, dsd_call_state_get(r.state, 0U, &after), 1);
        rc |= expect_int(tag, (long long)after.epoch, (long long)before.epoch);
        rc |= expect_int(tag, after.phase, DSD_CALL_PHASE_ACTIVE);
        rc |= expect_int(tag, r.state->synctype, DSD_SYNC_YSF_POS);
        rc |= expect_int(tag, (long long)rows_after_end(&r), 1);
        rc |= expect_str(tag, r.state->event_history_s[0].Event_History_Items[1].src_str, "N0CALL");
        rig_close(&r);
    }
    return rc;
}

/* The rule is for files that name ProVoice or YSF as a record's protocol: another file of no shape plays as it always
   has, also when the names stand elsewhere in it. */
static int
test_other_mixed_files_play(void) {
    static const char k_json[] = "{\"protocol\":\"DMR\",\"system\":\"YSF\",\"metadata\":{\"protocol\":\"YSF\"},"
                                 "\"frames\":[{\"hex\":\"3ABF032D9ADEE4CB50\"}]}{\"protocol\":\"APCO25-PHASE1\","
                                 "\"site\":\"EDACS-PROVOICE-IMBE7100\",\"frames\":[{\"hex\":\"" K_VW_FRAME "\"}]}";
    play_rig r;
    rig_open(&r);
    rig_play(&r, k_json);
    int rc = expect_int("DMR and P25 records", r.result.outcome, DSD_MBE_FILE_PLAYED_NONSTANDARD);
    rc |= expect_int("DMR and P25 records: both frames", (long long)r.result.frames_played, 2);
    rc |= expect_int("DMR and P25 records: the outputs open", g_ready_calls, 1);
    rig_close(&r);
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
    rc |= test_muted_frames_shape_no_speech();
    rc |= test_speech_restarts_after_a_mute();
    rc |= test_speech_restarts_at_a_rate_change();
    rc |= test_captures_replay_as_heard();
    rc |= test_missing_target_against_the_policy();
    rc |= test_clear_call_plays_whole();
    rc |= test_loaded_keys_are_usable();
    rc |= test_keys_name_no_algorithm();
    rc |= test_provoice_identity();
    rc |= test_live_edacs_line_is_unchanged();
    rc |= test_encryption_shown();
    rc |= test_ysf_identity();
    rc |= test_ysf_row_is_kept();
    rc |= test_frames_take_their_time();
    rc |= test_stop_before_the_voice();
    rc |= test_lost_frames_refresh_the_status();
    rc |= test_commands_wait_for_the_first_played_frame();
    rc |= test_live_fich_gate_stays();
    rc |= test_provoice_capture_is_marked();
    rc |= test_refused_files_change_nothing();
    rc |= test_other_mixed_files_play();
    rc |= test_muted_groups_are_said();
    rc |= test_check_pass_agrees();
    return rc | g_unread;
}
