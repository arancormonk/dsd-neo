// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_RUNTIME_SIGNAL_SEARCH_HOOKS_H
#define DSD_NEO_RUNTIME_SIGNAL_SEARCH_HOOKS_H
#include <dsd-neo/core/state_fwd.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/** What one site note says, by the message that carried it. */
typedef enum {
    /** P25 network status broadcast: wacn and sysid. */
    DSD_SEARCH_SITE_NOTE_P25_NETWORK = 1,
    /** P25 RFSS status broadcast: the sysid it advertises, rfss and site. */
    DSD_SEARCH_SITE_NOTE_P25_SITE,
    /** A DMR trunking system's identity, dmr_trunk naming which (issue #950): a Tier III site (CSBK Aloha or
     * C/P_SYS_PARMS short LC) in text, or a checked Capacity Plus, Connect Plus or Hytera XPT message with its site in
     * text, or with no text when the message names the system but no site. */
    DSD_SEARCH_SITE_NOTE_DMR,
    /** NXDN current-site location ID: nxdn_site and nxdn_sys. */
    DSD_SEARCH_SITE_NOTE_NXDN,
    /** TETRA (issue #748): what the visit's checked TETRA content shows, in tetra (see dsd_signal_search_tetra_note). */
    DSD_SEARCH_SITE_NOTE_TETRA,
    /** TETRA (issue #748): the visit's TETRA identity turned ambiguous (a second identity, the other mode's gate, or a
     * changed SYSINFO under the same seed): the hit's site and access are withdrawn for the rest of the visit. */
    DSD_SEARCH_SITE_NOTE_TETRA_WITHDRAW
} dsd_signal_search_site_note_kind;

/** dsd_signal_search_tetra_note.mode. */
enum { DSD_SEARCH_TETRA_TMO = 1, DSD_SEARCH_TETRA_DMO = 2 };

/** dsd_signal_search_tetra_note.main_state: what the SYSINFO says of the cell's conventional-access main carrier. */
enum {
    /** No SYSINFO shown: colour code 0, a withheld (shared) carrier, no SYSINFO yet, or a band with no base frequency. */
    DSD_SEARCH_TETRA_MAIN_NONE = 0,
    /** main_hz is the downlink frequency of the advertised main carrier (bands 1-9). */
    DSD_SEARCH_TETRA_MAIN_HZ = 1,
    /** Band 0 and carrier 0: the cell has no conventional-access main carrier (EN 300 392-2 table 21.65 note 3). */
    DSD_SEARCH_TETRA_MAIN_NO_CA = 2
};

/** dsd_signal_search_tetra_note.route (DMO): the SCH/S communication type of a checked DMAC-SYNC. */
enum {
    DSD_SEARCH_TETRA_ROUTE_NONE = 0,
    DSD_SEARCH_TETRA_ROUTE_DIRECT = 1,
    DSD_SEARCH_TETRA_ROUTE_REPEATER = 2,
    DSD_SEARCH_TETRA_ROUTE_GATEWAY = 3,
    DSD_SEARCH_TETRA_ROUTE_REPEATER_GATEWAY = 4
};

/** A TETRA site note (issue #748), built only from the visit's own checked bursts: for TMO the gate's BSCH identity and a
 * SYSINFO decoded under its seed; for DMO the route of a checked DMAC-SYNC or a presence-only confirmation. It carries no
 * call details, subscriber identity or DM colour code. */
typedef struct {
    uint8_t mode; /* DSD_SEARCH_TETRA_TMO or _DMO */
    uint16_t mcc; /* TMO: from the gate's BSCH */
    uint16_t mnc; /* TMO */
    uint16_t la;  /* TMO: SYSINFO location area, when la_valid */
    uint8_t la_valid;
    uint8_t main_state;    /* DSD_SEARCH_TETRA_MAIN_* */
    uint32_t main_hz;      /* DSD_SEARCH_TETRA_MAIN_HZ only */
    uint8_t route;         /* DMO: DSD_SEARCH_TETRA_ROUTE_* */
    uint8_t presence_only; /* DMO: confirmed by presence signals only */
} dsd_signal_search_tetra_note;

/** The site identity decoded from one message that passed its protocol's CRC/FEC check, never a cached, user-set or
 * synthesized value. Only the fields its kind names are read. */
typedef struct {
    int kind;
    uint32_t wacn;
    uint16_t sysid;
    uint8_t rfss, site;
    char text[64];
    /** DMR: the trunking system the message names (a dsd_rxid_dmr_trunk value, never NONE). */
    uint8_t dmr_trunk;
    uint32_t nxdn_sys;
    uint16_t nxdn_site;
    dsd_signal_search_tetra_note tetra;
} dsd_signal_search_site_note;

/* The evidence: the reporting protocol's name, the synctype and slot its traffic is judged by (synctype < 0: the
   decoder's current ones), then the IDs and access text. */
typedef void (*dsd_signal_search_evidence_fn)(const dsd_state*, const char*, int, int, uint32_t, uint32_t, const char*);
typedef void (*dsd_signal_search_site_fn)(const dsd_state*, const dsd_signal_search_site_note*);
typedef void (*dsd_signal_search_call_fn)(const dsd_state*, uint8_t);
typedef int (*dsd_signal_search_active_fn)(const dsd_state*);

/** What an access note carries when the producer names the code itself (issue #748 B14): the sync type of the frame
 * whose check proved it and the code, as dsd_access_code_kind and its value. DSD_ACCESS_CODE_NONE: that frame proved
 * the carrier sends no code (a withdrawal). */
typedef struct {
    int sync;
    uint8_t kind;
    uint16_t value;
} dsd_signal_search_access_note;

/** The access hook: @p note is the code a producer carried (dsd_signal_search_note_access_code()), or NULL when the
 * decoder holds the code for the engine to read itself (dsd_signal_search_note_access()). */
typedef void (*dsd_signal_search_access_fn)(const dsd_state*, const dsd_signal_search_access_note*);
typedef void (*dsd_signal_search_activity_fn)(const dsd_state*);
/** Decoder-thread query: during a search session the symbol readers take a failed (bounded) live read as an
 * interruption, not the end of the stream. */
void dsd_signal_search_active_set(dsd_signal_search_active_fn fn);
int dsd_signal_search_is_running(const dsd_state* state);
/** Install at engine startup; protocol code reports only CRC/FEC-confirmed observations. */
void dsd_signal_search_evidence_set(dsd_signal_search_evidence_fn fn);
void dsd_signal_search_note_evidence(const dsd_state* state, const char* protocol, uint32_t target, uint32_t source,
                                     const char* access);
/** dsd_signal_search_note_evidence() for traffic of @p sync on @p slot rather than the decoder's current ones (a P25
 * Phase 2 SACCH announces the opposite voice slot, issue #637). */
void dsd_signal_search_note_evidence_at(const dsd_state* state, const char* protocol, int sync, int slot,
                                        uint32_t target, uint32_t source, const char* access);
/** Install at engine startup. Protocol code calls dsd_signal_search_note_site() once per decoded message, after the
 * message was dispatched, with the values of that message alone; the default is a no-op. */
void dsd_signal_search_site_set(dsd_signal_search_site_fn fn);
void dsd_signal_search_note_site(const dsd_state* state, const dsd_signal_search_site_note* note);
/** Install at engine startup. Protocol code calls dsd_signal_search_note_call() after it published a checked call
 * record on @p slot (its identity, or a checked crypto-only update of it); the engine reads that slot's canonical call
 * record itself. The default is a no-op. */
void dsd_signal_search_call_set(dsd_signal_search_call_fn fn);
void dsd_signal_search_note_call(const dsd_state* state, uint8_t slot);
/** Install at engine startup. Protocol code calls dsd_signal_search_note_access() whenever a checked proof gives the
 * access code dsd_access_code_current() reads for the decoder's current protocol a new value, from none included: a
 * proof that may come after the transmission's last evidence (a P25 Phase 2 NAC, issue #802). The engine reads the code
 * itself; the default is a no-op. */
void dsd_signal_search_access_set(dsd_signal_search_access_fn fn);
void dsd_signal_search_note_access(const dsd_state* state);
/** Protocol code calls dsd_signal_search_note_access_code() with the access code a frame that passed its CRC/FEC check
 * carried, @p kind (dsd_access_code_kind) and @p value, read from that frame, when the decoder keeps no code
 * dsd_access_code_current() reads for @p sync afterwards: an M17 LSF of stream data type 0 names its CAN and opens no
 * call, whose service options are where the CAN is read from (issue #748 B14). The default is a no-op. */
void dsd_signal_search_note_access_code(const dsd_state* state, int sync, uint8_t kind, uint16_t value);

/** Install at engine startup. Protocol code calls dsd_signal_search_note_activity() for content of a transmission it
 * already reported as evidence that keeps the visit listening (issue #748: every qualifying TETRA burst), without a
 * publication: the engine only refreshes the visit's activity time (decode clock). The default is a no-op. */
void dsd_signal_search_activity_set(dsd_signal_search_activity_fn fn);
void dsd_signal_search_note_activity(const dsd_state* state);

/** Where a P25 Phase 2 scrambling code (WACN(20) << 24 | SYSID(12) << 12 | NAC(12)) a protocol reports came from
 * (issue #804). */
typedef enum {
    /** Recovered from the carrier's own scrambled signalling and confirmed there (p25p2_seed_recover.c). */
    DSD_P25P2_CODE_RECOVERED = 1,
    /** A Phase 2 MAC network status broadcast that passed its CRC. */
    DSD_P25P2_CODE_P2_NETWORK = 2,
    /** A Phase 1 network status that passed its CRC, with the NAC of the same frame's NID. */
    DSD_P25P2_CODE_P1_NETWORK = 3,
} dsd_p25p2_code_source;

typedef size_t (*dsd_signal_search_p25p2_codes_fn)(const dsd_state*, uint64_t*, size_t);
typedef void (*dsd_signal_search_p25p2_code_fn)(const dsd_state*, uint64_t, int);
/** Install at engine startup. Decoder-thread query: up to @p cap P25 Phase 2 scrambling codes the Signal search
 * session learned, most recently confirmed first, which code recovery tries on a carrier before it solves for one.
 * Returns how many it wrote to @p out (never more than @p cap); the default, and outside a receiving visit, is 0. */
void dsd_signal_search_p25p2_codes_set(dsd_signal_search_p25p2_codes_fn fn);
size_t dsd_signal_search_p25p2_codes(const dsd_state* state, uint64_t* out, size_t cap);
/** Install at engine startup. Protocol code calls dsd_signal_search_note_p25p2_code() with a complete scrambling code
 * that content which passed its CRC/FEC check gave it, and its dsd_p25p2_code_source; the default is a no-op. */
void dsd_signal_search_p25p2_code_set(dsd_signal_search_p25p2_code_fn fn);
void dsd_signal_search_note_p25p2_code(const dsd_state* state, uint64_t code, int source);
/** The Signal search visit on the air (issue #809), which the recorder reads at a publish to name the detection a
 * recording was received on. The engine sets it when a visit's tune lands and clears it right after the closing step
 * that ends the visit's reception; when the decoder session itself ends, it lasts through the session's final
 * recording closes and the engine clears it after them. Default clear. Any thread: a reader sees the tag clear or one
 * whole pair. A pair with a zero half names no detection and clears the tag. */
void dsd_signal_search_visit_set(uint64_t session_id, uint64_t hit_id);
void dsd_signal_search_visit_clear(void);
/** 1 with @p session_id and @p hit_id set while a visit is tagged, else 0 with both 0. Either output may be NULL. */
int dsd_signal_search_visit_get(uint64_t* session_id, uint64_t* hit_id);
#ifdef __cplusplus
}
#endif
#endif
