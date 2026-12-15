// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Async callback handlers for menu prompts.
 *
 * This header is internal to src/ui/terminal/ and should NOT be installed.
 */
#ifndef DSD_NEO_SRC_UI_TERMINAL_MENU_CALLBACKS_H_
#define DSD_NEO_SRC_UI_TERMINAL_MENU_CALLBACKS_H_

// ---- Simple path callbacks ----
void cb_event_log_set(void* v, const char* path);
void cb_static_wav(void* v, const char* path);
void cb_raw_wav(void* v, const char* path);
void cb_dsp_out(void* v, const char* name);
void cb_import_chan(void* v, const char* p);
void cb_import_group(void* v, const char* p);
void cb_import_src(void* v, const char* p);
void cb_import_p25_bandplan(void* v, const char* p);
void cb_export_p25_bandplan(void* v, const char* p);
void cb_keys_dec(void* v, const char* p);
void cb_keys_hex(void* v, const char* p);
void cb_rr_account_user(void* v, const char* text);
void cb_rr_account_key(void* v, const char* text);

// ---- Config callbacks ----
void cb_config_load(void* v, const char* path);
void cb_config_save_as(void* v, const char* path);
/* Owned by the profile chooser (issue #672, B8): the callback only answers; the dispose frees. */
void chooser_done_config_profile(void* u, int sel);
void config_profile_ctx_dispose(void* u);

// ---- Typed value callbacks ----
void cb_setmod_bw(void* v, int ok, int bw);
void cb_scan_voice_qualify(void* v, int ok, int ms);
void cb_scan_voice_hold(void* v, int ok, int ms);
void cb_analog_record_max_gap(void* v, int ok, int ms);
void cb_analog_record_preroll(void* v, int ok, int ms);
void cb_tg_hold(void* v, int ok, int tg);
void cb_hangtime(void* v, int ok, double s);
void cb_slot_pref(void* v, int ok, int p);

// ---- Keystream callbacks ----
/* The longest value each stream-key prompt sends, in characters (the API's limits, docs/api.md): Kenwood and Anytone
   take the short one. Their prompts (ui_prompt_open_secret_whole_async()) hold one byte more, for the NUL. */
enum {
    UI_STREAM_KEY_MAX = 255,
    UI_STREAM_KEY_SHORT_MAX = 127,
};

void cb_tyt_ap(void* v, const char* s);
void cb_retevis_rc2(void* v, const char* s);
void cb_tyt_ep(void* v, const char* s);
void cb_ken_scr(void* v, const char* s);
void cb_anytone_bp(void* v, const char* s);
void cb_xor_ks(void* v, const char* s);

// ---- Key entry callbacks ----
void cb_key_basic(void* v, int ok, int val);
void cb_key_scrambler(void* v, int ok, int val);
void cb_key_rc4des(void* v, const char* text);

// ---- Multi-step callbacks ----
void cb_hytera_step(void* u, const char* text);
void cb_aes_step(void* u, const char* text);
void cb_p2_step(void* u, const char* text);

// ---- IO callbacks ----
void cb_io_save_symbol_capture(void* v, const char* path);
void cb_udp_out_host(void* u, const char* host);
void cb_udp_out_port(void* u, int ok, int port);
void cb_tcp_host(void* u, const char* host);
void cb_tcp_port(void* u, int ok, int port);
void cb_udp_in_addr(void* u, const char* addr);
void cb_udp_in_port(void* u, int ok, int port);
void cb_rig_host(void* u, const char* host);
void cb_rig_port(void* u, int ok, int port);
void cb_switch_to_wav(void* v, const char* path);
void cb_switch_to_symbol(void* v, const char* path);

// ---- Gain callbacks ----
void cb_gain_dig(void* u, int ok, double g);
void cb_gain_ana(void* u, int ok, double g);
void cb_input_vol(void* u, int ok, int m);

// ---- RTL callbacks ----
/* The RTL-SDR as typed (dsd_rtl_device_field_parse()): an index (DSD_APP_CMD_RTL_SET_DEV) or a USB serial, explicit as
   serial=<sn> or not (DSD_APP_CMD_RTL_SET_DEV_SERIAL); a blank field cancels silently; anything else says what to enter
   on the status line and reopens the prompt with the text kept. */
void cb_rtl_dev_text(void* u, const char* text);
/* The frequency as typed (dsd_parse_freq_entry_hz(): MHz, or a unit): DSD_APP_CMD_RTL_SET_FREQ; a blank field cancels
   silently; a refusal puts the reason on the status line and reopens the prompt with the text kept. */
void cb_rtl_freq_text(void* u, const char* text);
void cb_rtl_gain(void* u, int ok, int g);
void cb_rtl_ppm(void* u, int ok, int p);
void cb_rtl_bw(void* u, int ok, int bw);
void cb_rtl_sql(void* u, int ok, double dB);
/* The squelch setting as typed (off, a level in dB, auto[+N], noise[+N]): DSD_APP_CMD_RTL_SET_SQL_SETTING, or the
   grammar's refusal on the status line (never the text). */
void cb_rtl_sql_text(void* u, const char* text);
void cb_rtl_vol(void* u, int ok, int m);

// ---- DSP/Env callbacks ----
void cb_input_warn(void* v, int ok, double thr);
void cb_set_p25_num(void* u, int ok, double val);
void cb_audio_lpf(void* v, int ok, int hz);
void cb_auto_ppm_snr(void* v, int ok, double d);
void cb_auto_ppm_pwr(void* v, int ok, double d);
void cb_auto_ppm_zeroppm(void* v, int ok, double p);
void cb_auto_ppm_zerohz(void* v, int ok, int h);
void cb_tcp_prebuf(void* v, int ok, int ms);
void cb_tcp_rcvbuf(void* v, int ok, int sz);
void cb_tcp_rcvtimeo(void* v, int ok, int ms);

// ---- LRRP callback ----
void cb_lr_custom(void* v, const char* path);

// ---- Env editor callbacks ----
/* The EnvEditCtx is owned by the name prompt, then handed to the value prompt (issue #672, B8). */
void cb_env_edit_name(void* u, const char* name);
void cb_env_edit_value(void* u, const char* val);
void env_edit_ctx_dispose(void* u);

// ---- M17 callback ----
void cb_m17_user_data(void* u, const char* text);

// ---- Chooser completion handlers (from menu_prompts.c) ----
/* The PulseSelCtx is owned by the device chooser (issue #672, B8). */
void chooser_done_pulse_out(void* u, int sel);
void chooser_done_pulse_in(void* u, int sel);
void pulse_sel_ctx_dispose(void* u);

#endif /* DSD_NEO_SRC_UI_TERMINAL_MENU_CALLBACKS_H_ */
