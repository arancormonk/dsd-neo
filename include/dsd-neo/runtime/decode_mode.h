// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Shared decode preset helpers for CLI/config/snapshot paths.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_DECODE_MODE_H_
#define DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_DECODE_MODE_H_

#include <dsd-neo/platform/platform.h>

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/runtime/config.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Caller profile for decode preset application.
 *
 * Every profile selects the same decoders for a given mode. The profiles differ only in the
 * surrounding audio-layout bookkeeping that another layer already owns: the config path keeps
 * its own `dmr_mono`/output keys and applies `[mode] demod` after the preset, and the
 * interactive path carries the wizard's answers. See decode_mode_apply_auto(),
 * decode_mode_apply_nxdn48()/_nxdn96(), decode_mode_apply_x2tdma() and decode_mode_apply_ysf(),
 * the only presets that read the profile at all.
 */
typedef enum DSD_ATTR_PACKED {
    DSD_DECODE_PRESET_PROFILE_CONFIG = 0,
    DSD_DECODE_PRESET_PROFILE_CLI,
    DSD_DECODE_PRESET_PROFILE_INTERACTIVE
} dsdDecodePresetProfile;

/**
 * @brief Map a core `-f` CLI preset character to a user decode mode enum.
 *
 * Supports the shared subset used by config/CLI (`a,A,M,d,x,t,1,2,s,i,n,y,m,z`; `M` is AM, issue #524).
 *
 * @param preset Single-character CLI `-f` selector.
 * @param out_mode Output mode enum.
 * @return 0 on success, -1 if unsupported or invalid args.
 */
int dsd_decode_mode_from_cli_preset(char preset, dsdneoUserDecodeMode* out_mode);

/**
 * @brief Apply a decode preset to opts/state: dsd_stage_decode_mode_preset() and its commit at once.
 *
 * Every preset other than TETRA leaves the TETRA decoder (dsd_decode_mode_leave_tetra()).
 *
 * @param mode Decode mode preset.
 * @param profile Caller profile controlling preset semantics.
 * @param opts Decoder options.
 * @param state Decoder state.
 * @return 0 on success, -1 for invalid args or unsupported mode.
 */
/**
 * @brief Whether @p mode has a preset dsd_stage_decode_mode_preset() can apply: 0 for DSDCFG_MODE_UNSET and any value
 * outside the enum, which staging refuses with nothing changed.
 */
int dsd_decode_mode_has_preset(dsdneoUserDecodeMode mode);

int dsd_apply_decode_mode_preset(dsdneoUserDecodeMode mode, dsdDecodePresetProfile profile, dsd_opts* opts,
                                 dsd_state* state);

/**
 * @brief Leave the TETRA decoder: turn it off (dsd_opts::frame_tetra) and drop what it decoded, its state extension,
 * the burst the frame sync last captured for it and what it published for the frontends.
 *
 * Every preset other than TETRA leaves it as it applies (dsd_apply_decode_mode_preset()). A selector that sets the
 * decoder flags itself, as the CLI's -fp, -fh, -fH, -fe, -fE, -fZ, -fB, -fP and -fU do, leaves it here, so the last
 * selector replaces TETRA rather than running beside it. While a scan session holds the extension
 * (dsd_state::tetra_ext_scan_held, issue #890) the extension stays allocated for its next TETRA row, which starts it
 * cold; the rest is left as above. NULL arguments do nothing.
 */
void dsd_decode_mode_leave_tetra(dsd_opts* opts, dsd_state* state);

/**
 * @brief Stage a decode preset over opts/state, for a transition that may still be put back before it commits.
 *
 * Writes every setting dsd_apply_decode_mode_preset() does, the TETRA decoder flag (dsd_opts::frame_tetra) turned off
 * for a mode other than TETRA included, but leaves what the TETRA decoder holds, so that settings captured before and
 * put back after (a typed scan row staged for its tune, a mode change the front end refuses at once) bring a TETRA
 * session back whole. The transition's commit drops it when the settings in force run no TETRA decoder
 * (dsd_decode_mode_commit_tetra()).
 *
 * @return 0 on success, -1 for invalid args or a mode no preset implements (nothing changes then).
 */
int dsd_stage_decode_mode_preset(dsdneoUserDecodeMode mode, dsdDecodePresetProfile profile, dsd_opts* opts,
                                 dsd_state* state);

/**
 * @brief The commit of a decode-mode transition staged with dsd_stage_decode_mode_preset(): when the settings in force
 * run no TETRA decoder, leave it (dsd_decode_mode_leave_tetra()); a transition put back to TETRA keeps the session.
 * NULL arguments do nothing.
 */
void dsd_decode_mode_commit_tetra(dsd_opts* opts, dsd_state* state);

/**
 * @brief Rebuild preset symbol timing for a decode mode at a target PCM rate.
 *
 * Starts from the preset's canonical 48 kHz timing and rescales it to the
 * provided effective PCM rate. This is used when a mode preset is combined
 * with non-48 kHz file/socket input so the slicer starts with the correct SPS.
 * A mode no preset implements (DSDCFG_MODE_UNSET, which a config's [mode]
 * without a decode key carries) ran no preset, so it has no preset timing
 * either: the state is left as it is, and the caller keeps the session's own.
 *
 * @param mode Decode mode preset.
 * @param effective_input_rate_hz Effective PCM rate after any staged upsample.
 * @param state Decoder state receiving `samplesPerSymbol` and `symbolCenter`.
 * The state records @p effective_input_rate_hz as the rate its timing is at (dsd_state::symbol_timing_rate_hz).
 *
 * @return 0 when the timing was rebuilt; -1, changing nothing, for a NULL @p state or a mode no preset implements.
 */
int dsd_apply_decode_mode_symbol_timing(dsdneoUserDecodeMode mode, int effective_input_rate_hz, dsd_state* state);

/**
 * @brief Whether @p mode decodes at one symbol rate of its own.
 *
 * Every preset does except the ones that span several rates or none: AUTO, TDMA (P25 Phase 1, Phase 2 and DMR) and
 * the analog monitors.
 *
 * @return 1 for a preset with one symbol rate; 0 for a multi-rate or analog preset and for a mode no preset
 *         implements.
 */
int dsd_decode_mode_has_own_symbol_rate(dsdneoUserDecodeMode mode);

/**
 * @brief Give a preset applied before the input opens its starting symbol timing (issue #1027).
 *
 * For the command line, a config loaded at startup and the setup wizard, after dsd_apply_decode_mode_preset(), which
 * left @p opts with the preset's decoders:
 * - A preset with one symbol rate (dsd_decode_mode_has_own_symbol_rate()) sets its base timing, in 48 kHz units, also
 *   the presets whose own code writes none (DMR, P25 Phase 1, D-STAR, YSF, M17, X2-TDMA), so none starts on the timing
 *   of the selector before it. The timing is recorded as 48 kHz values (dsd_state::symbol_timing_rate_hz), which
 *   the input's open converts to the rate it runs at.
 * - AUTO and TDMA span several symbol rates and have no starting timing of their own. They keep the timing in force
 *   when one of the decoders they enable runs at it (`-f2 -fa -mq` starts the hunt on the 6000 profile), and take the
 *   4800 default (10/4) when none does (`-fi -ft`, `-fT -fa`: a modulation lock would hold the hunt to a timing no
 *   enabled decoder has). The timing in force is read at the rate it is recorded at, so a state an earlier session
 *   used is judged the same way.
 * - The analog presets have no symbol timing; nothing changes.
 *
 * @return 1 when the timing was set, else 0 (also for a NULL @p opts or @p state).
 */
int dsd_decode_mode_set_start_symbol_timing(dsdneoUserDecodeMode mode, const dsd_opts* opts, dsd_state* state);

/**
 * @brief The symbol profile a decode mode runs on.
 *
 * One answer for the three things that have to agree once a mode is live: the
 * symbol clock the slicer runs at, the number of levels the demodulator slices
 * to, and the frame-sync SPS profile the hunt searches from. Derived separately
 * they drift, and a mode ends up on one protocol's symbol clock with another
 * protocol's hunt profile and a third protocol's channel filter.
 *
 * This is the steady-state profile — what the SPS hunt will converge on — which
 * is not always where @c dsd_apply_decode_mode_symbol_timing() starts a mode off.
 */
typedef struct {
    int symbol_rate_hz;                                 /**< 2400, 4800, 6000, 9600 or 18000. */
    int levels;                                         /**< 2 or 4. */
    dsd_frame_sync_sps_profile_index sps_profile_index; /**< Hunt profile carrying this mode. */
} dsd_decode_mode_profile;

/**
 * @brief Return the symbol profile @p mode decodes on.
 *
 * Modes with no profile of their own — AUTO, analog monitor, and any mode set
 * that spans several symbol rates — answer with 4800/4, which is both the
 * commonest case and the hunt's own starting profile.
 *
 * @param mode Decode mode preset.
 * @return Symbol rate, level count and frame-sync profile index for @p mode.
 */
dsd_decode_mode_profile dsd_decode_mode_profile_for(dsdneoUserDecodeMode mode);

/**
 * @brief Return the RTL channel filter a symbol profile and modulation need.
 *
 * The one copy of this mapping. A modulation the operator picks and one the SPS
 * hunt lands on have to ask the front end for the same filter, or the two
 * disagree about what the front end is doing every time the hunt re-runs.
 * TETRA's 18000 sym/s profile gets its own filter on the CQPSK family
 * (@p rf_mod 1), which runs its receive chain, and WIDE on the FSK
 * discriminator.
 *
 * @param opts Decoder options, consulted for the wide-4800 profile override.
 * @param symbol_rate_hz Symbol rate in Hz.
 * @param levels Number of slicer levels (2 or 4).
 * @param rf_mod Modulation, as @c dsd_state::rf_mod (0 C4FM, 1 QPSK, 2 GFSK).
 * @return A channel-profile selector. The `RTL_STREAM_CHANNEL_PROFILE_*` and
 *         `DSD_RTL_STREAM_CHANNEL_PROFILE_*` enumerations share these values, so
 *         either spelling may be compared against the result.
 */
int dsd_rtl_channel_profile_for(const dsd_opts* opts, int symbol_rate_hz, int levels, int rf_mod);

/**
 * @brief Infer a user decode mode from active opts flags.
 *
 * Mirrors config snapshot classification behavior.
 *
 * @param opts Decoder options.
 * @return Inferred decode mode; `DSDCFG_MODE_AUTO` when no exact preset match.
 */
dsdneoUserDecodeMode dsd_infer_decode_mode_preset(const dsd_opts* opts);

/**
 * @brief Decode-mode preset that exactly reproduces @p opts' decoder set, if one does.
 *
 * Same answer as dsd_infer_decode_mode_preset() whenever a preset matches, but reports
 * DSDCFG_MODE_UNSET instead of falling back to AUTO for a decoder set no preset produces.
 * Persistence needs that distinction: writing `decode = "auto"` for an arbitrary set would
 * reload as *every* decoder. Callers that only label the current mode for a user should keep
 * using the AUTO-falling-back spelling.
 *
 * @param opts Options to inspect; NULL yields DSDCFG_MODE_UNSET.
 * @return The matching preset, or DSDCFG_MODE_UNSET when none reproduces the set.
 */
dsdneoUserDecodeMode dsd_infer_decode_mode_preset_exact(const dsd_opts* opts);

/**
 * @brief Human-readable name of a decode preset, for anything the operator reads.
 *
 * One table for every frontend that names a preset -- the picker, the label that
 * reads the current mode back, and the toast that confirms an applied mode -- so
 * they cannot drift apart. A second table is how "DMR" and "DMR (single slot)"
 * came to confirm themselves with the same word.
 *
 * @param mode Decode mode preset.
 * @return A static string such as "P25 Phase 1"; "Unset" for
 *         DSDCFG_MODE_UNSET; "Unknown" for any value outside the enum.
 */
const char* dsd_decode_mode_display_name(dsdneoUserDecodeMode mode);

/** @brief Why AM is refused on an input that delivers already demodulated audio (issue #524). */
#define DSD_DECODE_MODE_AM_NEEDS_IQ_TEXT                                                                               \
    "AM demodulation needs an I/Q radio input; monitor externally demodulated AM audio with -fA"

/** @brief Why TETRA is refused on an input that delivers already demodulated audio. */
#define DSD_DECODE_MODE_TETRA_NEEDS_IQ_TEXT                                                                            \
    "TETRA needs an I/Q radio input or a symbol capture: its pi/4-DQPSK symbols cannot be read from demodulated audio"

/**
 * @brief Why @p mode cannot run on an input that delivers demodulated audio: DSD_DECODE_MODE_AM_NEEDS_IQ_TEXT for AM,
 * DSD_DECODE_MODE_TETRA_NEEDS_IQ_TEXT for TETRA, NULL for every mode that runs on any input.
 */
const char* dsd_decode_mode_needs_iq_text(dsdneoUserDecodeMode mode);

/**
 * @brief Whether the open input delivers I/Q the radio front end demodulates.
 *
 * Once the engine has opened an input, or a live switch has changed it, the input type alone says what runs:
 * AUDIO_IN_RTL (RTL-SDR, rtl_tcp, SoapySDR, Airspy or an I/Q replay; dsd_opts_input_is_radio()). The spec string and
 * the startup `--iq-replay` request are not read: a live switch to TCP audio keeps the old device string, and a replay
 * session switched to Pulse keeps the request. PCM inputs (Pulse, WAV and other files, stdin, symbol files, TCP and UDP
 * audio) arrive demodulated.
 *
 * @param opts Decoder options; NULL reads as no I/Q.
 * @return 1 for an I/Q radio input, else 0.
 */
int dsd_decode_mode_input_is_iq(const dsd_opts* opts);

/**
 * @brief Whether the input @p opts name will deliver I/Q, before the engine opens it.
 *
 * For the CLI, a loaded config and the setup wizard: an input type already set to AUDIO_IN_RTL (`--iq-replay` sets
 * it while the options are parsed), or an input spec naming an I/Q source (`rtl`, `rtltcp`, `soapy`, `airspy`,
 * `iqreplay`). Everything else opens as PCM.
 *
 * @param opts Decoder options; NULL reads as no I/Q.
 * @return 1 for an I/Q radio input, else 0.
 */
int dsd_decode_mode_input_spec_is_iq(const dsd_opts* opts);

/**
 * @brief Whether @p mode can run on the open input @p opts name (dsd_decode_mode_input_is_iq()).
 *
 * AM needs an I/Q radio input. TETRA needs one too, or a symbol capture (a .bin, .raw or .sym file), which carries the
 * symbols an I/Q radio input's CQPSK demodulator recovered: discriminator audio has lost the phase steps its
 * pi/4-DQPSK carries. Every other preset runs on any input (the Analog preset monitors PCM audio as it arrives,
 * whatever demodulated it). Before the engine opens the input, ask dsd_decode_mode_runs_on_input_spec().
 *
 * @return 1 when it can, 0 when the caller must refuse it (or fall back) with dsd_decode_mode_needs_iq_text().
 */
int dsd_decode_mode_runs_on_input(dsdneoUserDecodeMode mode, const dsd_opts* opts);

/**
 * @brief dsd_decode_mode_runs_on_input() for the input @p opts name, before the engine opens it.
 *
 * I/Q is dsd_decode_mode_input_spec_is_iq(); a symbol capture is a file whose name ends in .bin, .raw or .sym, as
 * openAudioInDevice() dispatches it (dsd_audio_path_input_kind()).
 */
int dsd_decode_mode_runs_on_input_spec(dsdneoUserDecodeMode mode, const dsd_opts* opts);

/** @brief The log notice for dsd_decode_mode_keep_saved_am() turning autosave off, which its callers log. */
#define DSD_DECODE_MODE_KEEP_SAVED_AM_NOTICE "Autosave disabled for this session so the saved decode = am is kept"

/**
 * @brief Turn autosave off for a session whose loaded config's `[mode] decode = am` fell back to Analog on PCM input.
 *
 * The fallback holds for that session only and the saved setting stays as it is (issue #524), but autosave writes the
 * session's configuration back when it ends, which would replace `decode = am` with the Analog fallback. A start with
 * such a config and a runtime config apply of one both call this. Stopping autosave also stops every other change the
 * session makes from being saved, so it says so in a toast the frontends show, and the caller logs
 * DSD_DECODE_MODE_KEEP_SAVED_AM_NOTICE (this translation unit links no logger). Nothing happens when autosave is
 * already off (a profile load, or no config file).
 *
 * @param state Decoder state; NULL does nothing.
 * @return 1 when it turned autosave off, else 0.
 */
int dsd_decode_mode_keep_saved_am(dsd_state* state);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_DECODE_MODE_H_ */
