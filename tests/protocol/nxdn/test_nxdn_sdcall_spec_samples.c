// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The outbound short data call samples of NXDN TS 2-D Appendix 6.1 (4800 bps), read frame by frame through the whole
 * decoder: each frame is fed as the appendix prints it (FSW removed; LICH and CAC as on the air, scrambled; the
 * collision control and post fields it omits are zero). The four sets carry the same 52 user octets, clear, scrambled,
 * DES and AES encrypted under the key and Initialization Vector of Table 6.1-2. Each must decode to those octets and
 * pass its Message CRC: DES and AES only when the plaintext is XORed from the second OFB output on (TS 1-D 5.3.2.1
 * e-iv to e-vi).
 */

#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/gps.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/position.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/protocol/nxdn/nxdn.h>
#include <dsd-neo/protocol/nxdn/nxdn_convolution.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

/* The frame the dibit reader hands nxdn_frame(): 182 dibits after the FSW. */
static uint8_t g_frame[182];
static size_t g_frame_pos;

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
getDibitSoft(dsd_opts* opts, dsd_state* state, dsd_dibit_soft_t* out_soft) {
    (void)opts;
    (void)state;
    uint8_t dibit = 0U;
    if (g_frame_pos < sizeof(g_frame)) {
        dibit = g_frame[g_frame_pos++];
    }
    if (out_soft != NULL) {
        DSD_MEMSET(out_soft, 0, sizeof(*out_soft));
        out_soft->reliability = 255U;
    }
    return dibit;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
printFrameSync(const dsd_opts* opts, const dsd_state* state, const char* frametype, int offset,
               const char* modulation) {
    (void)opts;
    (void)state;
    (void)frametype;
    (void)offset;
    (void)modulation;
}

/* Position reports are not under test; the stubs keep the link free of their library. */
void
// NOLINTNEXTLINE(misc-use-internal-linkage)
nxdn_gps_report(const dsd_opts* opts, dsd_state* state, const uint8_t* input, size_t input_bits, uint32_t src,
                const dsd_position_origin* origin) {
    (void)opts;
    (void)state;
    (void)input;
    (void)input_bits;
    (void)src;
    (void)origin;
}

uint8_t
// NOLINTNEXTLINE(misc-use-internal-linkage)
nmea_sentence_checker(const dsd_opts* opts, dsd_state* state, const uint8_t* input, uint8_t slot, int len_bytes,
                      int packet_verified, const dsd_position_origin* origin) {
    (void)opts;
    (void)state;
    (void)input;
    (void)slot;
    (void)len_bytes;
    (void)packet_verified;
    (void)origin;
    return 0U;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
nmea_payload_framed(const uint8_t* input, int len_bytes) {
    (void)input;
    (void)len_bytes;
    return 0;
}

/* The frames of each set in order: SDCALL_REQ (Header), SDCALL_IV (DES and AES only), then four SDCALL_REQ (User
   Data) carrying octets 0x30-0x3D, 0x3E-0x4B, 0x4C-0x59 and 0x5A-0x63 with the Message CRC. */
/* TS 2-D 6.1.2. */
static const char* const k_clear_frames[] = {
    "5D774088A0AE8A8868EE20462E8894182A38A28235EB008E88B280D030A3893603DC0EAAC254283",
    "5D775DCA61232930269D9006BF42B7CD1D28731D3511E408AE11E6F1344101A1FB9A2406A1E2364",
    "5D7755A7112EDA6821011C2750E4975722281E60A942A744A39466E148321851439D597E46B93E7",
    "5D774BF011A54D50644BD4060AD6F67C5C0061AFBD45DC00ED4F84CBB35381C81BDC1E7EE7A6420",
    "5D774C85312A152822A578C6B9C88640590823C2A9280BCCF46185D43DA09ABFD21E6ADAA276A84",
};
/* TS 2-D 6.1.4. */
static const char* const k_scramble_frames[] = {
    "5D774088A12E8A8868E620E62688B41E2A10A28221EA808E88F287D070A1090602DC1EAA825C285",
    "5D775768D0A77D68E615B0E6AB46F7C53728F21D21514C84A4AE24E469A301286A1E303E8160A63",
    "5D77571191280CA022DD684666E8874B49385DE021430A86990B87F400D2118F2BD96F22047FC07",
    "5D774570C1A15D60A5C17087CBC69656D41004EEA147FC8EFFA042CECE130F458A1A5FBEE78E3E2",
    "5D77484420282D6062FFC4A61A70D6AA84387EA1A50F7A42DA2664C904F3926FB2DD887E431A125",
};
/* TS 2-D 6.1.6. */
static const char* const k_des_frames[] = {
    "5D774088A02E8A8828F620C62E88941E2A08A28229EA808A887285D030A18906039C0EAAC254283",
    "5D777148A1B1028869BC2082AA88D463AA3124823923208C990281FEE0A2992202986AAAE74A282",
    "5D77588BE0A3C0682727D0E7A5A887D5F3089F093D5EEC00A86880EA7F908CDE1BDB90BAE153702",
    "5D7752AED02C9F20E38F88A71DCEB7373A00A07DB52D6882B40164FACC731290529C155A46255C5",
    "5D7749B0C1A54830A61650673CA2E60CFB0036CBBD675A46F1FA86C8E0D3876B1ADE2D52C61F4C5",
    "5D774E5891A9E630A3DAB8E6AA32A6F6F918306AB9368F40D6B125C679729373421DF566A26DC62",
};
/* TS 2-D 6.1.8. */
static const char* const k_aes_frames[] = {
    "5D774088A12E8A8828F620C62688841A2A00A28225EB808E887284D070A18926035C1EAA025C285",
    "5D777148A1B1028869BC2082AA88D463AA3124823923208C990281FEE0A2992202986AAAE74A282",
    "5D77526240273158E78524A68CB4D74105303D1D312A7DCEAE5565F771A008873BDD23FAC0DB383",
    "5D7754FF40A8AB40E385F4C655BEC720FD28F148BD1C44CEB19666FD2FD11420E318322EC52D261",
    "5D7745DEA1A2605025F14086BD00F63FBF38142D3140B7CAD9D1A6D4DC018E66EA5FD22226F97C0",
    "5D7741FEA1AA5188226D34668526E64CE818800A31423544CB2425D9E0E39406EA9F05D221EF402",
};

/* What every set decodes to: the 52 user octets 0x30-0x63, then their Message CRC (CRC-32, TS 1-A 6.4.4). */
static const char k_user_data[] = "303132333435363738393A3B3C3D3E3F404142434445464748494A4B4C4D4E4F50515253545556575859"
                                  "5A5B5C5D5E5F6061626332FEB9B8";

enum { CIPHER_NONE = 0, CIPHER_SCRAMBLE = 1, CIPHER_DES = 2, CIPHER_AES = 3 };

static void
load_frame(const char* hex) {
    uint8_t bits[364];
    DSD_MEMSET(bits, 0, sizeof(bits));
    const size_t nbits = strlen(hex) * 4U;
    for (size_t i = 0; i < nbits && i < sizeof(bits); i++) {
        const char c = hex[i / 4U];
        const unsigned nibble = (c >= '0' && c <= '9') ? (unsigned)(c - '0') : (unsigned)(c - 'A' + 10);
        bits[i] = (uint8_t)((nibble >> (3U - (i % 4U))) & 1U);
    }
    for (size_t i = 0; i < sizeof(g_frame); i++) {
        g_frame[i] = (uint8_t)((bits[2U * i] << 1U) | bits[(2U * i) + 1U]);
    }
    g_frame_pos = 0U;
}

/* A fresh decoder holding the key of Table 6.1-2 for @p cipher (the direct key, no keyloader). */
static void
clear_state(dsd_opts* opts, dsd_state* state, int cipher) {
    dsd_state_ext_free_all(state);
    DSD_MEMSET(state, 0, sizeof(*state));
    DSD_MEMSET(opts, 0, sizeof(*opts));
    state->nxdn_last_ran = (unsigned int)-1;
    DSD_SNPRINTF(state->nxdn_location_category, sizeof(state->nxdn_location_category), "%s", " ");
    opts->frame_nxdn48 = 1;
    opts->payload = 1;
    state->synctype = DSD_SYNC_NXDN_POS;
    if (cipher == CIPHER_SCRAMBLE) {
        state->R = 1ULL;
        state->scalar_key_present[0] = 1;
    } else if (cipher == CIPHER_DES) {
        state->R = 0xABCDEF0123456789ULL;
        state->scalar_key_present[0] = 1;
    } else if (cipher == CIPHER_AES) {
        state->K1 = 0xABCDEF0123456789ULL;
        state->K2 = 0xCDEF0123456789ABULL;
        state->K3 = 0xEF0123456789ABCDULL;
        state->K4 = 0x0123456789ABCDEFULL;
    }
}

/* Read one sample set through nxdn_frame() and check the decoded packet: the user octets and a passing Message CRC. */
static int
check_sample_set(dsd_opts* opts, dsd_state* state, const char* label, const char* const* frames, size_t count,
                 int cipher) {
    static char out[65536];
    clear_state(opts, state, cipher);
    CNXDNConvolution_init();
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "dsdneo_nxdn_sdcall") != 0) {
        DSD_FPRINTF(stderr, "%s: stderr capture failed\n", label);
        return 1;
    }
    /* The frames sit 80 ms apart (4800 bps) on the test decode clock, so the data call header's lifetime runs on the
       samples' own time, not the host's. */
    for (size_t i = 0; i < count; i++) {
        load_frame(frames[i]);
        state->symbolcnt = (uint32_t)(1000U + (192U * i));
        dsd_decode_clock_test_set_ns(1000000000000ULL + ((uint64_t)i * 80000000ULL));
        (void)nxdn_frame(opts, state);
    }
    if (dsd_test_capture_stderr_end(&cap) != 0 || dsd_test_capture_stderr_read(&cap, out, sizeof(out)) != 0) {
        DSD_FPRINTF(stderr, "%s: stderr capture failed\n", label);
        return 1;
    }
    char want[160];
    DSD_SNPRINTF(want, sizeof(want), " DATA: %s", k_user_data);
    const char* data = strstr(out, " DATA: ");
    if (strstr(out, want) == NULL || strstr(out, "CRC ERR") != NULL) {
        DSD_FPRINTF(stderr, "%s: decoded packet differs from the sample's user data\n  want%s\n  got %.140s\n", label,
                    want, data != NULL ? data : "(no packet)");
        return 1;
    }
    return 0;
}

int
main(void) {
    static dsd_opts opts;
    static dsd_state state;
    int rc = 0;
    dsd_decode_clock_use_test(1000000000000ULL);
    rc |= check_sample_set(&opts, &state, "clear", k_clear_frames, sizeof(k_clear_frames) / sizeof(k_clear_frames[0]),
                           CIPHER_NONE);
    rc |= check_sample_set(&opts, &state, "scramble", k_scramble_frames,
                           sizeof(k_scramble_frames) / sizeof(k_scramble_frames[0]), CIPHER_SCRAMBLE);
    rc |= check_sample_set(&opts, &state, "des", k_des_frames, sizeof(k_des_frames) / sizeof(k_des_frames[0]),
                           CIPHER_DES);
    rc |= check_sample_set(&opts, &state, "aes", k_aes_frames, sizeof(k_aes_frames) / sizeof(k_aes_frames[0]),
                           CIPHER_AES);
    dsd_state_ext_free_all(&state);
    dsd_decode_clock_use_system();
    if (rc == 0) {
        printf("NXDN_SDCALL_SPEC_SAMPLES: OK\n");
    }
    return rc;
}
