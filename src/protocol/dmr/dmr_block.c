// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*-------------------------------------------------------------------------------
 * dmr_block.c
 * DMR Data Header and Data Block Assembly/Handling
 *
 * LWVMOBILE
 * 2022-12 DSD-FME Florida Man Edition
 *-----------------------------------------------------------------------------*/

#include <dsd-neo/core/bit_packing.h>

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/constants.h>
#include <dsd-neo/core/crc_provenance.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/gps.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/position.h>
#include <dsd-neo/core/position_attribution.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/utf16.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/dmr/dmr_utf8_text.h>
#include <dsd-neo/protocol/dmr/dmr_utils_api.h>
#include <dsd-neo/runtime/colors.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <dsd-neo/runtime/unicode.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "dmr_abs_params.h"
#include "dmr_address_layout.h"
#include "dmr_air_slot.h"
#include "dmr_ars.h"
#include "dmr_block_crypto.h"
#include "dmr_cach_assembly.h"
#include "dmr_crc_provenance.h"
#include "dmr_pdu_internal.h"
#include "dmr_slot_reset.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/platform/platform.h"

// Bounded string append helper (implemented later in file)
static inline void dsd_append(char* dst, size_t dstsz, const char* src);
static void dmr_block_assembler_start_udt(dsd_opts* opts, dsd_state* state, uint8_t dheader[]);

typedef struct {
    uint8_t a;
    uint8_t bf;
    uint8_t dd_format;
    uint8_t dpf;
    uint8_t f;
    uint8_t fsn;
    uint8_t gi;
    uint8_t is_xpt;
    uint8_t p_mfid;
    uint8_t p_sap;
    uint8_t poc;
    uint8_t r_class;
    uint8_t r_status;
    uint8_t r_type;
    uint8_t s;
    uint8_t s_ab_fin;
    uint8_t s_dest_port;
    uint8_t s_source_port;
    uint16_t s_status_precoded;
    uint8_t sap;
    uint8_t sd_bp;
    uint8_t sd_f;
    uint8_t sd_sarq;
    uint8_t tg_hash;
    uint8_t udt_emergency;
    uint8_t udt_option;
    uint8_t udt_format;
    uint8_t udt_op;
    uint8_t udt_padnib;
    uint8_t udt_pf;
    uint8_t udt_sf;
    uint8_t udt_uab;
    uint8_t ns;
    uint32_t source;
    uint32_t target;
    char mfid_string[20];
    char sap_string[32];
    char sddd_string[20];
    char udtf_string[20];
} dmr_dheader_fields;

static void
dmr_clear_superframe_slot(dsd_state* state, uint8_t slot) {
    for (int i = 0; i < 24 * 127; i++) {
        state->dmr_pdu_sf[slot][i] = 0;
    }
}

/* The kinds of proprietary header (DPF 15, P_HEAD) a packet admits (dsd_state::data_ext_kinds). */
enum {
    DMR_DATA_EXT_MNIS = 1U << 0U,     /* Motorola, SAP 1: the MNIS header, its ten octets the payload's first */
    DMR_DATA_EXT_MOTO_ENC = 1U << 1U, /* Motorola, another SAP: its data encryption header */
    DMR_DATA_EXT_VTX_ENC = 1U << 2U,  /* Vertex Standard, another SAP: its data encryption header */
    DMR_DATA_EXT_OTHER = 1U << 3U,    /* any other manufacturer's */
};

/* Ends the packet being assembled on slot @p slot: its buffer, its header's arming and everything the header and its
   proprietary headers set for it. */
static void
dmr_data_packet_drop(dsd_state* state, uint8_t slot) {
    dmr_clear_superframe_slot(state, slot);
    state->data_block_crc_valid[slot][0] = 0;
    state->data_block_counter[slot] = 1;
    state->data_header_format[slot] = 7;
    state->data_header_sap[slot] = 0;
    state->data_header_valid[slot] = 0;
    state->data_header_crc_invalid[slot] = 0;
    state->data_conf_data[slot] = 0;
    state->data_p_head[slot] = 0;
    state->data_block_poc[slot] = 0;
    state->data_header_dd_format[slot] = 0;
    state->data_header_bit_padding[slot] = 0;
    state->data_byte_ctr[slot] = 0;
    state->data_ks_start[slot] = 0;
    state->udt_uab_reserved[slot] = 0;
    state->data_block_type[slot] = 0;
    state->data_ext_count[slot] = 0;
    state->data_ext_kinds[slot] = 0;
    state->data_ext_pending[slot] = 0;
    state->dmr_mnis_header_seq[slot & 1U] = 0;
}

static const char*
dmr_dpf_string(uint8_t dpf) {
    switch (dpf) {
        case 0: return "Unified Data Transport (UDT) ";
        case 1: return "Response Packet ";
        case 2: return "Unconfirmed Delivery ";
        case 3: return "Confirmed Delivery ";
        case 13: return "Short Data: Defined ";
        case 14: return "Short Data: Raw or S/P ";
        case 15: return "Extended";
        default: return NULL;
    }
}

static const char*
dmr_sap_string(uint8_t sap, uint8_t p_mfid) {
    switch (sap) {
        case 0: return "UDT Data";
        case 2: return "TCP Comp";
        case 3: return "UDP Comp";
        case 4: return "IP Based";
        case 5: return "ARP Prot";
        case 9: return "Proprietary Packet data"; // ETSI TS 102 361-1 table 9.31
        case 10: return "Short DT";
        case 1: return (p_mfid == 0x10) ? "Moto NET" : "Reserved";
        default: return "Reserved";
    }
}

static const char*
dmr_mfid_string(uint8_t p_mfid) {
    switch (p_mfid) {
        case 0x10: return "Moto";
        case 0x77: return "Vertex";
        case 0x58: return "Tait";
        case 0x68:
        case 0x08: return "Hytera";
        case 0x06: return "Trid/Mot";
        case 0x00: return "Standard";
        default: return "Other";
    }
}

static const char*
dmr_udt_format_string(uint8_t udt_format) {
    static const char* const map[] = {"Binary",  "MS/TG Adr", "4-bit BCD", "ISO7 Char", "ISO8 Char", "NMEA LOCN",
                                      "IP Addr", "UTF-16",    "Manu Spec", "Manu Spec", "Mixed UTF", "LIP LOCN"};
    if (udt_format < (sizeof(map) / sizeof(map[0]))) {
        return map[udt_format];
    }
    return "Reserved";
}

static const char*
dmr_dd_format_string(uint8_t dd_format) {
    static const char* const map[] = {"Binary",      "BCD   ",      "7-bit Char",  "IEC 8859-1",  "IEC 8859-2",
                                      "IEC 8859-3",  "IEC 8859-4",  "IEC 8859-5",  "IEC 8859-6",  "IEC 8859-7",
                                      "IEC 8859-8",  "IEC 8859-9",  "IEC 8859-10", "IEC 8859-11", "IEC 8859-13",
                                      "IEC 8859-14", "IEC 8859-15", "IEC 8859-16", "UTF-8   ",    "UTF-16  ",
                                      "UTF-16BE",    "UTF-16LE",    "UTF-32  ",    "UTF-32BE",    "UTF-32LE"};
    if (dd_format < (sizeof(map) / sizeof(map[0]))) {
        return map[dd_format];
    }
    return "Reserved";
}

static void
dmr_dheader_parse_fields(const dsd_state* state, const uint8_t dheader_bits[], dmr_dheader_fields* f) {
    uint8_t mpoc = dheader_bits[3];
    uint8_t s_ab_msb = (uint8_t)convert_bits_into_output(&dheader_bits[2], 2);
    uint8_t s_ab_lsb = (uint8_t)convert_bits_into_output(&dheader_bits[12], 4);
    f->gi = dheader_bits[0];
    f->a = dheader_bits[1];
    f->dpf = (uint8_t)convert_bits_into_output(&dheader_bits[4], 4);
    f->sap = (uint8_t)convert_bits_into_output(&dheader_bits[8], 4);
    f->poc = (uint8_t)convert_bits_into_output(&dheader_bits[12], 4) + (mpoc << 4);
    f->target = (uint32_t)convert_bits_into_output(&dheader_bits[16], 24);
    f->source = (uint32_t)convert_bits_into_output(&dheader_bits[40], 24);
    // The carrier's checked trunking system selects the address layout (dmr_address_layout.h).
    const dmr_address_layout layout = dmr_address_layout_of(state);
    f->is_xpt = (uint8_t)(layout == DMR_ADDRESS_LAYOUT_XPT);
    if (f->is_xpt == 1) {
        f->target = (uint32_t)convert_bits_into_output(&dheader_bits[24], 16);
        f->source = (uint32_t)convert_bits_into_output(&dheader_bits[48], 16);
        if (f->gi == 0) {
            uint8_t target_hash[16];
            for (int i = 0; i < 16; i++) {
                target_hash[i] = dheader_bits[24 + i];
            }
            f->tg_hash = crc8(target_hash, 16);
        }
    }
    if (layout == DMR_ADDRESS_LAYOUT_CAP_PLUS) {
        if (f->gi == 0) {
            f->target = (uint32_t)convert_bits_into_output(&dheader_bits[24], 16);
        }
        f->source = (uint32_t)convert_bits_into_output(&dheader_bits[48], 16);
    }
    f->f = dheader_bits[64];
    f->bf = (uint8_t)convert_bits_into_output(&dheader_bits[65], 7);
    f->s = dheader_bits[72];
    f->ns = (uint8_t)convert_bits_into_output(&dheader_bits[73], 3);
    f->fsn = (uint8_t)convert_bits_into_output(&dheader_bits[76], 4);
    f->r_class = (uint8_t)convert_bits_into_output(&dheader_bits[72], 2);
    f->r_type = (uint8_t)convert_bits_into_output(&dheader_bits[74], 3);
    f->r_status = (uint8_t)convert_bits_into_output(&dheader_bits[77], 3);
    f->s_ab_fin = (uint8_t)((s_ab_msb << 4) | s_ab_lsb);
    f->s_source_port = (uint8_t)convert_bits_into_output(&dheader_bits[64], 3);
    f->s_dest_port = (uint8_t)convert_bits_into_output(&dheader_bits[67], 3);
    // Status/Precoded is 10 bits (TS 102 361-1 Table 9.17A).
    f->s_status_precoded = (uint16_t)convert_bits_into_output(&dheader_bits[70], 10);
    f->sd_sarq = dheader_bits[70];
    f->sd_f = dheader_bits[71];
    f->sd_bp = (uint8_t)convert_bits_into_output(&dheader_bits[72], 8);
    f->dd_format = (uint8_t)convert_bits_into_output(&dheader_bits[64], 6);
    // A UDT header's bits 2 and 3 are Emergency and UDT_Option_Flag (TS 102 361-4 Table 6.31), not the short data
    // header's appended-block MSBs.
    f->udt_emergency = dheader_bits[2];
    f->udt_option = dheader_bits[3];
    f->udt_format = (uint8_t)convert_bits_into_output(&dheader_bits[12], 4);
    f->udt_padnib = (uint8_t)convert_bits_into_output(&dheader_bits[64], 5);
    f->udt_uab = (uint8_t)convert_bits_into_output(&dheader_bits[70], 2);
    f->udt_sf = dheader_bits[72];
    f->udt_pf = dheader_bits[73];
    f->udt_op = (uint8_t)convert_bits_into_output(&dheader_bits[74], 6);
    f->udt_uab += 1;
    f->p_sap = (uint8_t)convert_bits_into_output(&dheader_bits[0], 4);
    f->p_mfid = (uint8_t)convert_bits_into_output(&dheader_bits[8], 8);
}

static void
dmr_dheader_init_strings(dmr_dheader_fields* f) {
    DSD_SNPRINTF(f->sap_string, sizeof f->sap_string, "%s", "");
    DSD_SNPRINTF(f->mfid_string, sizeof f->mfid_string, "%s", "");
    DSD_SNPRINTF(f->udtf_string, sizeof f->udtf_string, "%s", "");
    DSD_SNPRINTF(f->sddd_string, sizeof f->sddd_string, "%s", "");
}

static void
dmr_dheader_set_strings(dmr_dheader_fields* f) {
    if (f->dpf == 15) {
        f->sap = f->p_sap;
    }
    DSD_SNPRINTF(f->sap_string, sizeof f->sap_string, "%s", dmr_sap_string(f->sap, f->p_mfid));
    if (f->dpf == 15) {
        DSD_SNPRINTF(f->mfid_string, sizeof f->mfid_string, "%s", dmr_mfid_string(f->p_mfid));
    }
    if (f->dpf == 0) {
        DSD_SNPRINTF(f->udtf_string, sizeof f->udtf_string, "%s", dmr_udt_format_string(f->udt_format));
    }
    if (f->dpf == 13) {
        DSD_SNPRINTF(f->sddd_string, sizeof f->sddd_string, "%s", dmr_dd_format_string(f->dd_format));
    }
}

static void
dmr_dheader_set_udt_reserved(dsd_state* state, uint8_t slot, const dmr_dheader_fields* f) {
    state->udt_uab_reserved[slot] = 0;
    if (f->dpf == 0 && f->udt_format == 0x05 && f->udt_uab == 3) {
        state->udt_uab_reserved[slot] = 1;
    }
}

static void
dmr_dheader_print_banner(uint8_t slot, const dmr_dheader_fields* f) {
    char hdr[512];
    int off = 0;
    off += DSD_SNPRINTF(hdr + off, sizeof(hdr) - off, "%s \n Slot %d Data Header - ", KGRN, slot + 1);
    if (f->dpf != 15) {
        if (f->gi == 1) {
            off += DSD_SNPRINTF(hdr + off, sizeof(hdr) - off, "Group - ");
        } else if (f->gi == 0) {
            off += DSD_SNPRINTF(hdr + off, sizeof(hdr) - off, "Indiv - ");
        }
    }
    const char* dpf_str = dmr_dpf_string(f->dpf);
    if (dpf_str != NULL) {
        off += DSD_SNPRINTF(hdr + off, sizeof(hdr) - off, "%s", dpf_str);
    } else {
        off += DSD_SNPRINTF(hdr + off, sizeof(hdr) - off, "Reserved/Unknown DPF %X ", f->dpf);
    }
    if (f->a == 1 && f->dpf != 15) {
        off += DSD_SNPRINTF(hdr + off, sizeof(hdr) - off, "- Response Requested ");
    }
    if (f->dpf != 15) {
        off += DSD_SNPRINTF(hdr + off, sizeof(hdr) - off, "- Source: %d Target: %d ", f->source, f->target);
    }
    if (f->dpf != 15 && f->is_xpt == 1 && f->gi == 0) {
        (void)DSD_SNPRINTF(hdr + off, sizeof(hdr) - off, "Hash: %d ", f->tg_hash);
    }
    DSD_FPRINTF(stderr, "%s", hdr);
}

static void
dmr_dheader_handle_udt(dsd_opts* opts, dsd_state* state, uint8_t dheader[], uint8_t slot, const dmr_dheader_fields* f) {
    if (state->udt_uab_reserved[slot]) {
        DSD_FPRINTF(stderr,
                    "\n  SAP %02d [%s] - FMT %d [%s] - PDn %d - BLOCKS %d (reserved/unknown) SF %d - PF %d OP %02X",
                    f->sap, f->sap_string, f->udt_format, f->udtf_string, f->udt_padnib, f->udt_uab, f->udt_sf,
                    f->udt_pf, f->udt_op);
    } else {
        DSD_FPRINTF(stderr, "\n  SAP %02d [%s] - FMT %d [%s] - PDn %d - BLOCKS %d SF %d - PF %d OP %02X", f->sap,
                    f->sap_string, f->udt_format, f->udtf_string, f->udt_padnib, f->udt_uab, f->udt_sf, f->udt_pf,
                    f->udt_op);
    }
    DSD_FPRINTF(stderr, " - Option %d", f->udt_option);
    if (f->udt_emergency) {
        DSD_FPRINTF(stderr, " - Emergency");
    }
    state->data_header_blocks[slot] = f->udt_uab;
    state->data_header_valid[slot] = 1;
    state->data_block_counter[slot] = 0;
    dmr_block_assembler_start_udt(opts, state, dheader);
}

static void
dmr_dheader_format_response(char* summary, size_t summary_size, const dmr_dheader_fields* f) {
    char outcome[80];
    DSD_MEMSET(outcome, 0, sizeof(outcome));
    if (f->r_class == 0 && f->r_type == 1) {
        DSD_SNPRINTF(outcome, sizeof(outcome), "%s", "ACK - Success");
    } else if (f->r_class == 1 && f->r_type <= 6) {
        static const char* const nack_reasons[] = {
            "Illegal Format", "Packet CRC ERR", "Memory Full",  "FSN Out of Seq",
            "Undeliverable",  "PKT Out of Seq", "Invalid User",
        };
        DSD_SNPRINTF(outcome, sizeof(outcome), "NACK - %s", nack_reasons[f->r_type]);
    } else if (f->r_class == 2 && f->r_type == 0) {
        DSD_SNPRINTF(outcome, sizeof(outcome), "%s", "SACK - Retry");
    } else {
        DSD_SNPRINTF(outcome, sizeof(outcome), "UNKNOWN - Class %u Type %u", (unsigned)f->r_class, (unsigned)f->r_type);
    }
    DSD_SNPRINTF(summary, summary_size, "DATA RESP SAP: %02u [%s]; TGT: %u; SRC: %u; %s; STATUS: %u", (unsigned)f->sap,
                 f->sap_string, (unsigned)f->target, (unsigned)f->source, outcome, (unsigned)f->r_status);
}

static void
dmr_dheader_handle_response(dsd_opts* opts, dsd_state* state, uint8_t slot, const dmr_dheader_fields* f) {
    char summary[256];
    DSD_MEMSET(summary, 0, sizeof(summary));
    dmr_dheader_format_response(summary, sizeof(summary), f);
    state->dmr_lrrp_gps[slot][0] = '\0';
    // TS 102 361-1 table 9.13: a SACK appends Blocks To Follow C_RDATA blocks of retry flags.
    state->data_header_blocks[slot] = f->bf;
    DSD_FPRINTF(stderr, "\n %s", summary);
    const dsd_call_observation observation = dsd_call_observation_data(state->lastsynctype, slot, f->source, f->target);
    (void)dsd_event_emit_data_notice_classified(opts, state, slot, &observation, DSD_EVENT_CATEGORY_CONTROL, summary);
}

static void
dmr_dheader_handle_unconfirmed_or_confirmed(dsd_state* state, uint8_t slot, const dmr_dheader_fields* f) {
    const char* final_text = f->f ? " (FINAL)" : "";
    if (f->dpf == 2) {
        DSD_FPRINTF(stderr, "\n  SAP %02d [%s] - FINAL %d%s - BLOCKS %02d - PAD %02d - FSN %d", f->sap, f->sap_string,
                    f->f, final_text, f->bf, f->poc, f->fsn);
    } else {
        DSD_FPRINTF(stderr, "\n  SAP %02d [%s] - FINAL %d%s - BLOCKS %02d - PAD %02d - S %d - NS %d - FSN %d", f->sap,
                    f->sap_string, f->f, final_text, f->bf, f->poc, f->s, f->ns, f->fsn);
    }
    state->data_header_blocks[slot] = f->bf;
    state->data_header_fsn[slot] = f->fsn;
    if (f->dpf == 3) {
        state->data_conf_data[slot] = 1;
        // A first try carries every block in DBSN order; a subsequent one (F 0) only some (TS 102 361-1 9.3.20). A
        // header with no blocks to follow arms no packet, so neither applies.
        if (f->bf != 0U) {
            state->data_dbsn_have[slot] = f->f;
            state->data_retry[slot] = (uint8_t)(f->f == 0U);
        }
        // TS 102 361-1 9.3.25 and table 9.38: only confirmed data is fragmented, and a confirmed whole message is the
        // single fragment 1000. Unconfirmed data has no fragments (its single fragment is 0000), so its FSN decides
        // nothing: a sender that sets it otherwise still sends one whole packet.
        state->data_fragment[slot] = (uint8_t)(f->fsn != 8U);
    }
}

static void
dmr_dheader_handle_short_data(dsd_state* state, uint8_t slot, const dmr_dheader_fields* f) {
    if (f->s_ab_fin) {
        state->data_header_blocks[slot] = f->s_ab_fin;
    }
    if (f->dpf == 13) {
        state->data_header_dd_format[slot] = f->dd_format;
        state->data_header_bit_padding[slot] = f->sd_bp;
        DSD_FPRINTF(stderr, "\n  SD:D [DD_HEAD] - SAP %02d [%s] - BLOCKS %02d - DD %02X - PADb %d - FMT %02X [%s]",
                    f->sap, f->sap_string, f->s_ab_fin, f->dd_format, f->sd_bp, f->dd_format, f->sddd_string);
    }
    if (f->dpf == 14) {
        if (f->s_ab_fin == 0) {
            DSD_FPRINTF(stderr, "\n  SD:S/P [SP_HEAD] - SAP %02d [%s] - SP %02d - DP %02d - S/P %u", f->sap,
                        f->sap_string, f->s_source_port, f->s_dest_port, (unsigned)f->s_status_precoded);
        } else {
            state->data_header_bit_padding[slot] = f->sd_bp;
            DSD_FPRINTF(stderr,
                        "\n  SD:RAW [R_HEAD] - SAP %02d [%s] - BLOCKS %02d - SP %02d - DP %02d - SARQ %d - FMF %d - "
                        "PDb %d",
                        f->sap, f->sap_string, f->s_ab_fin, f->s_source_port, f->s_dest_port, f->sd_sarq, f->sd_f,
                        f->sd_bp);
        }
    }
    if (f->a == 1) {
        state->data_conf_data[slot] = 1;
        // TS 102 361-3 table 6.5: F is 1 without SARQ and on SARQ's first attempt, 0 on its subsequent ones. Its octet
        // carries no FSN (bit padding), so short data is never a fragment. An SP_HEAD (no appended blocks) has no F:
        // those bits are its status value (TS 102 361-1 table 9.17A), and it is complete at its header.
        if (f->s_ab_fin != 0U) {
            state->data_dbsn_have[slot] = f->sd_f;
            state->data_retry[slot] = (uint8_t)(f->sd_f == 0U);
        }
        // A = 1 with SARQ 0 confirms only the whole message; with SARQ 1 block by block. A status/precoded header
        // carries no SARQ (its bits are the status code).
        if (f->dpf == 14 && f->s_ab_fin == 0) {
            DSD_FPRINTF(stderr, " - Confirmed Data");
        } else {
            DSD_FPRINTF(stderr, " - Confirmed Data (%s)", f->sd_sarq ? "SARQ, block by block" : "whole message");
        }
    }
}

/* An admitted MNIS header: its ten octets (the header less its CRC16) are the payload's first, ahead of any block. */
static void
dmr_dheader_store_mnis(dsd_state* state, uint8_t slot, const uint8_t dheader[], const uint8_t dheader_bits[]) {
    const size_t len = 10U;
    DSD_MEMCPY(state->dmr_pdu_sf[slot], dheader, len * sizeof(uint8_t));
    state->data_byte_ctr[slot] = (uint16_t)len;
    state->data_p_head[slot] = 1;
    uint8_t p_opcode = (uint8_t)convert_bits_into_output(&dheader_bits[16], 8);
    state->data_ks_start[slot] = (p_opcode == 0x02) ? 3 : 0;
}

static void
dmr_dheader_handle_vertex_enc(dsd_state* state, uint8_t slot, uint8_t p_mfid, const uint8_t dheader_bits[]) {
    uint8_t key_id = (uint8_t)convert_bits_into_output(&dheader_bits[16], 8);
    uint32_t mi32 = (uint32_t)convert_bits_into_output(&dheader_bits[48], 32);
    if (state->currentslot == 0) {
        state->dmr_so = 0x100;
        state->payload_keyid = key_id;
        state->payload_algid = 0x07;
        state->payload_mi = (unsigned long long int)mi32;
    } else {
        state->dmr_soR = 0x100;
        state->payload_keyidR = key_id;
        state->payload_algidR = 0x07;
        state->payload_miR = (unsigned long long int)mi32;
    }
    DSD_FPRINTF(stderr, "\n Vertex PDU ENC Header:");
    DSD_FPRINTF(stderr, " MFID: %02X;", p_mfid);
    DSD_FPRINTF(stderr, " Key ID: %02X;", key_id);
    DSD_FPRINTF(stderr, " ALG: 07; VTX STD;");
    if (mi32 != 0U) {
        DSD_FPRINTF(stderr, " MI(32): %08X", mi32);
    }
    state->data_ks_start[slot] = 0;
}

static void
dmr_dheader_print_alg_label(uint8_t alg) {
    if (alg == 0) {
        DSD_FPRINTF(stderr, " BP;");
    }
    if (alg == 1) {
        DSD_FPRINTF(stderr, " RC4;");
    }
    if (alg == 2) {
        DSD_FPRINTF(stderr, " DES56;");
    }
    if (alg == 4) {
        DSD_FPRINTF(stderr, " AES128;");
    }
    if (alg == 5) {
        DSD_FPRINTF(stderr, " AES256;");
    }
}

static void
dmr_dheader_handle_moto_enc(dsd_state* state, uint8_t slot, const uint8_t dheader_bits[]) {
    uint8_t enc = (uint8_t)convert_bits_into_output(&dheader_bits[20], 4);
    uint8_t key_id = (uint8_t)convert_bits_into_output(&dheader_bits[24], 8);
    uint8_t alg = (uint8_t)convert_bits_into_output(&dheader_bits[17], 3);
    uint32_t mi32 = (uint32_t)convert_bits_into_output(&dheader_bits[48], 32);
    if (enc == 1) {
        if (state->currentslot == 0) {
            state->dmr_so = 0x100;
        } else {
            state->dmr_soR = 0x100;
        }
    }
    DSD_FPRINTF(stderr, "\n PDU ENC Header:");
    DSD_FPRINTF(stderr, " MFID: %02X;", (uint8_t)convert_bits_into_output(&dheader_bits[8], 8));
    DSD_FPRINTF(stderr, " ENC: %X;", enc);
    if (state->currentslot == 0) {
        state->payload_keyid = key_id;
        state->payload_algid = alg;
        state->payload_mi = (unsigned long long int)mi32;
    } else {
        state->payload_keyidR = key_id;
        state->payload_algidR = alg;
        state->payload_miR = (unsigned long long int)mi32;
    }
    DSD_FPRINTF(stderr, " Key ID: %02X;", key_id);
    DSD_FPRINTF(stderr, " ALG: %02X;", alg);
    dmr_dheader_print_alg_label(alg);
    if (mi32 != 0) {
        DSD_FPRINTF(stderr, " MI(32): %08X", mi32);
    }
    state->data_ks_start[slot] = 0;
}

static void
dmr_dheader_print_unknown_ext(const uint8_t dheader_bits[]) {
    DSD_FPRINTF(stderr, "\n Unknown Extended Header: ");
    for (uint8_t i = 2; i < 10; i++) {
        DSD_FPRINTF(stderr, "%02X", (uint8_t)convert_bits_into_output(&dheader_bits[((size_t)i) * 8u], 8));
    }
}

/* The kind of proprietary header @p f is (DMR_DATA_EXT_*). */
static uint8_t
dmr_dheader_ext_kind(const dmr_dheader_fields* f) {
    if (f->p_mfid == 0x10) {
        return (f->p_sap == 1) ? DMR_DATA_EXT_MNIS : DMR_DATA_EXT_MOTO_ENC;
    }
    if (f->p_mfid == 0x77 && f->p_sap != 1) {
        return DMR_DATA_EXT_VTX_ENC;
    }
    return DMR_DATA_EXT_OTHER;
}

/* The vendor fields of a proprietary header of @p kind: an encryption header's go to the slot's data crypto. */
static void
dmr_dheader_ext_vendor_fields(dsd_state* state, uint8_t slot, const uint8_t dheader_bits[], const dmr_dheader_fields* f,
                              uint8_t kind) {
    if (kind == DMR_DATA_EXT_VTX_ENC) {
        dmr_dheader_handle_vertex_enc(state, slot, f->p_mfid, dheader_bits);
    } else if (kind == DMR_DATA_EXT_MOTO_ENC) {
        dmr_dheader_handle_moto_enc(state, slot, dheader_bits);
    } else if (kind == DMR_DATA_EXT_MNIS) {
        DSD_FPRINTF(stderr, "\n Motorola Network Interface Service Header (MNIS); ");
    } else {
        dmr_dheader_print_unknown_ext(dheader_bits);
    }
}

static void
dmr_dheader_reset_non_extended(dsd_state* state, uint8_t slot) {
    if (state->currentslot == 0) {
        state->payload_mi = 0;
        state->payload_algid = 0;
        state->payload_keyid = 0;
        state->dmr_so = 0;
    } else {
        state->payload_miR = 0;
        state->payload_algidR = 0;
        state->payload_keyidR = 0;
        state->dmr_soR = 0;
    }
    state->data_byte_ctr[slot] = 0;
}

static void
dmr_dheader_sanitize_blocks(dsd_state* state, uint8_t slot) {
    if (state->data_header_blocks[slot] > 127) {
        state->data_header_blocks[slot] = 127;
    }
    if (state->data_header_blocks[slot] < 1) {
        state->data_header_blocks[slot] = 1;
    }
}

static void
dmr_dheader_reset_irrecoverable(dsd_state* state, uint8_t slot) {
    state->data_header_valid[slot] = 0;
    state->data_header_crc_invalid[slot] = 0;
    state->dmr_mnis_header_seq[slot & 1U] = 0;
    DSD_SNPRINTF(state->dmr_lrrp_gps[slot], sizeof(state->dmr_lrrp_gps[slot]), "%s", "");
    state->data_p_head[slot] = 0;
    state->data_conf_data[slot] = 0;
    state->data_block_counter[slot] = 1;
    state->data_header_blocks[slot] = 1;
    state->data_header_format[slot] = 7;
    state->data_header_dd_format[slot] = 0;
    state->data_header_bit_padding[slot] = 0;
    state->data_block_type[slot] = 0;
    state->data_ext_count[slot] = 0;
    state->data_ext_kinds[slot] = 0;
    state->data_ext_pending[slot] = 0;
}

/* A data transmission, its proprietary extension included, is no Kirisun or Hytera Enhanced voice call: the slot's
   vendor late-entry mode was the previous call's (issue #657). */
static void
dmr_dheader_end_vendor_voice_mode(dsd_state* state) {
    state->dmr_le_vendor[state->currentslot == 0 ? 0 : 1] = DMR_LE_VENDOR_NONE;
}

static void
dmr_dheader_handle_by_format(dsd_opts* opts, dsd_state* state, uint8_t dheader[], uint8_t slot,
                             const dmr_dheader_fields* f) {
    dmr_dheader_end_vendor_voice_mode(state);
    switch (f->dpf) {
        case 0: dmr_dheader_handle_udt(opts, state, dheader, slot, f); break;
        case 1: dmr_dheader_handle_response(opts, state, slot, f); break;
        case 2:
        case 3: dmr_dheader_handle_unconfirmed_or_confirmed(state, slot, f); break;
        case 13:
        case 14: dmr_dheader_handle_short_data(state, slot, f); break;
        default: break;
    }
    dmr_dheader_reset_non_extended(state, slot);
}

/* Whether a standard header with SAP 9 (proprietary packet data, TS 102 361-1 table 9.31) announces a proprietary
   second header (TS 102 361-1 8.2.1.4; a response, TS 102 361-3 5.4.1 and table 6.4, uses its SAP the same way). A UDT
   has none. */
static uint8_t
dmr_dheader_announces_ext(const dmr_dheader_fields* f) {
    return (uint8_t)(f->dpf != 0 && f->sap == 9);
}

/* A response header (DPF 1) carries no C_RDATA unless it is a SACK: an ACK or NACK is complete at its header, or at the
   one proprietary header it announced (SAP 9, BF 1; TS 102 361-3 5.4.1), which it stays armed for so that header is
   counted as the response's and its fields applied to nothing (dmr_dheader_ext_admit()), the response finishing there.
   A SACK is followed by one or two C_RDATA PDUs of retry flags (TS 102 361-1 8.2.2.3, P1 table 9.14: one carries 64
   flags, two 127), counted after the proprietary header it announced. */
static uint8_t
dmr_dheader_response_arms(const dmr_dheader_fields* f) {
    const int announced = (int)dmr_dheader_announces_ext(f);
    const int rdata = (int)f->bf - announced;
    // The ACK and the NACK types dmr_dheader_format_response() names (TS 102 361-1 table 8.3); another class/type
    // pair is no defined response and arms nothing.
    if ((f->r_class == 0 && f->r_type == 1) || (f->r_class == 1 && f->r_type <= 6)) {
        return (uint8_t)(announced && f->bf == 1);
    }
    return (uint8_t)(f->r_class == 2 && f->r_type == 0 && rdata >= 1 && rdata <= 2);
}

/* One of the packet formats TS 102 361-1 table 9.30 defines with its addresses in the header: UDT 0, response 1,
   unconfirmed 2, confirmed 3, defined short data 13, raw or status short data 14. The reserved formats (4-12) are
   read by no decoder, so their target and source are no party's. */
static int
dmr_dheader_format_defined(uint8_t dpf) {
    return dpf <= 3U || dpf == 13U || dpf == 14U;
}

// A proprietary header (dpf 15) is a second header, and a response header with nothing to
// follow (an ACK or NACK) is complete in itself; arming the assembler for either would hand
// the next stray continuation block to a payload parser.
// Only formats whose blocks follow the header arm it (TS 102 361-1 table 9.30): DPF 4-12 are reserved,
// and an SP_HEAD carries its status in the header, its Appended Blocks "shall be set to 0" (table 9.17A).
static uint8_t
dmr_dheader_arms_assembler(const dmr_dheader_fields* f) {
    switch (f->dpf) {
        case 0: return 1;
        case 1: return dmr_dheader_response_arms(f);
        case 2:
        case 3: return (uint8_t)(f->bf != 0);
        case 13:
        case 14: return (uint8_t)(f->s_ab_fin != 0);
        default: return 0;
    }
}

/* The standard data header that armed the lane and the burst now on it are one transmission's (issue #800, fail
   closed): the reception the header was heard on still holds (dsd_position_origin_matches()), and the burst is the same
   sender kind on the same over-the-air slot (dsd_position_dmr_air_same()). Two bursts whose own checks passed are not
   one packet by their CRCs alone: the single-slot decoder carries both slots on one lane, and a direct-mode header is
   not the repeater-mode packet that follows it. */
static int
dmr_data_header_binds(const dsd_state* state, uint8_t slot) {
    return dsd_position_origin_matches(state, &state->dmr_data_origin[slot & 1U])
           && dsd_position_dmr_air_same(state->dmr_data_air[slot & 1U], dsd_position_dmr_air(state));
}

// A standard header starts a new packet: confirmed mode, its DBSN sequence, retry and fragment marks, its blocks' data
// type and its proprietary headers belong to the one they were signalled in, and an interrupted packet must not lend
// them to this one. The format handlers set them again; an admitted MNIS P_HEAD that follows sets data_p_head. An
// admitted proprietary header continues the standard one and keeps them all: it takes no data-block position.
static void
dmr_dheader_start_packet(dsd_state* state, uint8_t slot) {
    state->data_conf_data[slot] = 0;
    state->data_p_head[slot] = 0;
    state->data_block_type[slot] = 0;
    state->data_ext_count[slot] = 0;
    state->data_ext_kinds[slot] = 0;
    state->data_ext_pending[slot] = 0;
    state->data_dbsn_have[slot] = 0;
    state->data_dbsn_expected[slot] = 0;
    state->data_retry[slot] = 0;
    state->data_fragment[slot] = 0;
    state->data_header_fsn[slot] = 0;
}

// A header that does not arm the assembler disarms it, so a stray continuation after it cannot complete
// the packet it interrupted. One that arms it and announces a proprietary header waits for that header before any
// block (dmr_dheader_ext_admit()).
static void
dmr_dheader_set_armed(dsd_state* state, uint8_t slot, const dmr_dheader_fields* f) {
    state->data_header_valid[slot] = dmr_dheader_arms_assembler(f);
    state->data_ext_pending[slot] = (uint8_t)(state->data_header_valid[slot] && dmr_dheader_announces_ext(f));
}

/* A slot's next burst is one TDMA frame (two 144-symbol bursts) after its last (TS 102 361-1 §4.2). The grid's slips
   move a burst by a few symbols either way; a burst missed in between moves it a whole frame. */
#define DMR_SLOT_NEXT_BURST_SYMBOLS 288U
#define DMR_SLOT_POSITION_TOLERANCE 12U

/* 1 when the current burst is the slot's next one after the burst taken at @p clock, on the same carrier (@p carrier)
   and symbol timeline (@p epoch): no burst, decoded or not, was on the slot in between. */
static int
dmr_block_is_slot_next_burst(const dsd_state* state, uint64_t clock, uint32_t epoch, uint32_t carrier) {
    if (epoch != state->symbol_clock_epoch || carrier != state->carrier_seq) {
        return 0;
    }
    const uint64_t since = state->symbol_clock - clock;
    return since >= (uint64_t)(DMR_SLOT_NEXT_BURST_SYMBOLS - DMR_SLOT_POSITION_TOLERANCE)
           && since <= (uint64_t)(DMR_SLOT_NEXT_BURST_SYMBOLS + DMR_SLOT_POSITION_TOLERANCE);
}

/* The packet on slot @p slot took this burst (dsd_state::dmr_data_clock). */
static void
dmr_data_packet_stamp(dsd_state* state, uint8_t slot) {
    const uint8_t idx = slot & 1U;
    state->dmr_data_clock[idx] = state->symbol_clock;
    state->dmr_data_epoch[idx] = state->symbol_clock_epoch;
    state->dmr_data_carrier[idx] = state->carrier_seq;
    state->dmr_data_color_code[idx] = (uint8_t)state->color_code;
}

/* Why this burst cannot continue the packet on slot @p slot, NULL when it can: it must be the slot's next burst after the
   packet's last (dmr_block_is_slot_next_burst()), and carry the colour code that packet's header decoded. Before the
   colour code locks, an MS reader dispatches a burst of any colour code (dmr_data.c), so a burst at the right time can
   still be another system's. */
static const char*
dmr_data_packet_continuity_refusal(const dsd_state* state, uint8_t slot) {
    const uint8_t idx = slot & 1U;
    if (!dmr_block_is_slot_next_burst(state, state->dmr_data_clock[idx], state->dmr_data_epoch[idx],
                                      state->dmr_data_carrier[idx])) {
        return "not the next burst of its packet on its slot";
    }
    if (state->dmr_data_color_code[idx] != (uint8_t)state->color_code) {
        return "of another colour code than its packet's header";
    }
    return NULL;
}

/* Why a proprietary header may not open the extensions of the packet armed on its slot, NULL when it may: after a
   header that announced one (SAP 9, TS 102 361-1 8.2.1.4); after a standard header of IP based data (SAP 4) or short
   data (DPF 13/14), whose procedures allow an optional P_HEAD (TS 102 361-3 5.4.1 and table 6.4); and, Motorola's
   encrypted compressed UDP/IPv4, its encryption header after a SAP 3 header. A response admits one only when it
   announced it. */
static const char*
dmr_dheader_first_ext_refusal(const dsd_state* state, uint8_t slot, uint8_t kind) {
    const uint8_t fmt = state->data_header_format[slot];
    const uint8_t sap = state->data_header_sap[slot];
    if (state->data_ext_pending[slot]) {
        return NULL;
    }
    if (fmt == 1U) {
        return "after a response header that announced none";
    }
    if (sap == 4U || fmt == 13U || fmt == 14U || (sap == 3U && kind == DMR_DATA_EXT_MOTO_ENC)) {
        return NULL;
    }
    return "after a header that announced none";
}

/* Why a proprietary header may not join the packet armed on its slot, NULL when it may. It comes before any block and
   takes one of the header's Blocks to Follow entries (TS 102 361-1 9.3.21). A packet has one, except Motorola's
   encryption header followed by its MNIS header; the reverse order has no known sender and is refused, so the later
   header cannot steer the blocks to the encrypted or compressed-UDP path. */
static const char*
dmr_dheader_ext_refusal(const dsd_state* state, uint8_t slot, uint8_t kind) {
    const uint8_t fmt = state->data_header_format[slot];
    const uint8_t count = state->data_ext_count[slot];
    if (!dmr_data_header_binds(state, slot)) {
        return "not from its header's slot or reception";
    }
    const char* discontinuity = dmr_data_packet_continuity_refusal(state, slot);
    if (discontinuity != NULL) {
        return discontinuity;
    }
    if (fmt == 0U) {
        return "after a UDT header";
    }
    if (state->data_block_counter[slot] != 1 + (int)count) {
        return "after the packet's data blocks";
    }
    if (state->data_block_counter[slot] > state->data_header_blocks[slot]) {
        return "beyond the packet's Blocks to Follow";
    }
    if (count == 0U) {
        return dmr_dheader_first_ext_refusal(state, slot, kind);
    }
    if (count == 1U && fmt != 1U && state->data_ext_kinds[slot] == DMR_DATA_EXT_MOTO_ENC && kind == DMR_DATA_EXT_MNIS) {
        return NULL;
    }
    if ((state->data_ext_kinds[slot] & DMR_DATA_EXT_MNIS) != 0U
        && (kind == DMR_DATA_EXT_MOTO_ENC || kind == DMR_DATA_EXT_VTX_ENC)) {
        return "(encryption) after the MNIS header, an order not supported";
    }
    return "after another one";
}

/* An admitted proprietary header joins the packet: its check joins the packet's, it takes one Blocks to Follow entry,
   and its fields apply. The first header's format stays. A response's (DPF 1) is counted only: its octets are no retry
   flags and its encryption fields encrypt nothing of the response. With SAP 9 the first header named no service, and
   this header's SAP does. */
static void
dmr_dheader_ext_admit(dsd_state* state, uint8_t slot, const uint8_t dheader[], const uint8_t dheader_bits[],
                      uint8_t crc_flags, const dmr_dheader_fields* f, uint8_t kind) {
    state->data_header_crc_invalid[slot] |= crc_flags;
    state->data_block_crc_valid[slot][0] = (uint8_t)(state->data_header_crc_invalid[slot] == 0);
    if (state->data_header_format[slot] == 1U) {
        DSD_FPRINTF(stderr, "\n Proprietary header of a response; its fields are not the response's;");
    } else {
        if (kind == DMR_DATA_EXT_MNIS) {
            dmr_dheader_store_mnis(state, slot, dheader, dheader_bits);
        }
        dmr_dheader_ext_vendor_fields(state, slot, dheader_bits, f, kind);
        if (state->data_header_sap[slot] == 9U) {
            state->data_header_sap[slot] = f->p_sap;
        }
    }
    state->data_block_counter[slot]++;
    state->data_ext_count[slot]++;
    state->data_ext_kinds[slot] |= kind;
    state->data_ext_pending[slot] = 0;
    dmr_data_packet_stamp(state, slot);
    if (state->data_block_counter[slot] > state->data_header_blocks[slot]) {
        // It took the header's last Blocks to Follow entry: no block follows, so none may complete the packet.
        DSD_FPRINTF(stderr, "\n Slot %d - Proprietary header takes the packet's last block; nothing follows;",
                    slot + 1);
        dmr_data_packet_drop(state, slot);
    }
}

static void dmr_dheader_note_mnis_seq(dsd_state* state, uint8_t slot, const dmr_dheader_fields* f,
                                      const uint8_t dheader_bits[]);

/* A proprietary header (DPF 15) continues the packet armed on its slot only when that packet admits it
   (dmr_dheader_ext_refusal()); otherwise the packet ends there. Joining no packet (a standard header missed, or a
   refused one) it arms nothing, and an encryption header's fields still go to the slot's data crypto, as heard. It keeps
   the previous transmission's source and target, but that pair must not go on selecting a decryption key: the group
   qualifier is dropped so the --dmr-tg-key-csv lookup degrades to unmapped rather than to the wrong talkgroup. Its
   check is the packet's only once admitted. */
static void
dmr_dheader_proprietary(dsd_state* state, uint8_t slot, const uint8_t dheader[], const uint8_t dheader_bits[],
                        uint8_t crc_flags, dmr_dheader_fields* f) {
    dmr_dheader_end_vendor_voice_mode(state);
    state->dmr_data_target_is_group[slot] = 0;
    dmr_dheader_init_strings(f);
    dmr_dheader_print_banner(slot, f);
    dmr_dheader_set_strings(f);
    DSD_FPRINTF(stderr, " - SAP %02d [%s] - MFID %02X [%s]", f->p_sap, f->sap_string, f->p_mfid, f->mfid_string);
    const uint8_t kind = dmr_dheader_ext_kind(f);
    if (state->data_header_valid[slot] == 1U) {
        const char* refusal = dmr_dheader_ext_refusal(state, slot, kind);
        if (refusal == NULL) {
            dmr_dheader_ext_admit(state, slot, dheader, dheader_bits, crc_flags, f, kind);
            dmr_dheader_note_mnis_seq(state, slot, f, dheader_bits);
            return;
        }
        DSD_FPRINTF(stderr, "\n Slot %d - Proprietary header %s; packet dropped;", slot + 1, refusal);
        dmr_data_packet_drop(state, slot);
    }
    dmr_dheader_note_mnis_seq(state, slot, f, dheader_bits);
    dmr_dheader_ext_vendor_fields(state, slot, dheader_bits, f, kind);
}

/* The values of dsd_state::dmr_mnis_header_seq (dmr_dheader_note_mnis_seq()). */
enum {
    DMR_MNIS_SEQ_NONE = 0,      // no MNIS packet's headers on the slot
    DMR_MNIS_SEQ_HEADER = 1,    // its standard header
    DMR_MNIS_SEQ_CLEAR = 2,     // and its MNIS extension: complete, a clear packet
    DMR_MNIS_SEQ_BP_HEADER = 3, // its standard header and a Basic Privacy encryption header
    DMR_MNIS_SEQ_BP = 4,        // and its MNIS extension: complete, a packet BP must decrypt
};

/* Whether @p seq is a complete MNIS header sequence. */
static int
dmr_mnis_seq_complete(uint8_t seq) {
    return seq == DMR_MNIS_SEQ_CLEAR || seq == DMR_MNIS_SEQ_BP;
}

/* Sets the slot's MNIS header sequence to @p value. */
static void
dmr_mnis_seq_set(dsd_state* state, uint8_t slot, uint8_t value) {
    state->dmr_mnis_header_seq[slot & 1U] = value;
}

/* Whether a proprietary header is the Motorola encryption header of the captured MNIS LRRP packets (discussion #980):
   MFID 0x10, SAP 9, ENC 1 and ALG 0, Basic Privacy (the fields dmr_dheader_handle_moto_enc() reads). */
static int
dmr_dheader_is_moto_bp_header(const dmr_dheader_fields* f, const uint8_t dheader_bits[]) {
    const uint8_t enc = (uint8_t)convert_bits_into_output(&dheader_bits[20], 4);
    const uint8_t alg = (uint8_t)convert_bits_into_output(&dheader_bits[17], 3);
    return f->p_mfid == 0x10 && f->p_sap == 9 && enc == 1U && alg == 0U;
}

/* The MNIS header sequence after this header (dsd_state::dmr_mnis_header_seq): an armed standard header, unconfirmed
   (DPF 2) or confirmed (DPF 3), with SAP 9 (proprietary packet data, TS 102 361-1 table 9.31) starts it; exactly one
   Motorola MNIS extension (DPF 15, SAP 1, MFID 0x10) that kept the arming completes it, before any data block
   (dmr_block_assembler() ends it at a block before the extension). Between the two, one Motorola Basic Privacy
   encryption header (dmr_dheader_is_moto_bp_header()) that kept the arming may come, and the packet is then one BP
   must decrypt. Any other header ends it, a second extension of either kind, another encryption header or the reverse
   order included. Each header kept the arming only as the packet's next burst on its slot, and each block joins only as
   the next one after it (dmr_data_packet_continuity_refusal()), so any other burst there, decoded or missed, voice or
   signalling, drops the packet and the sequence with it (dmr_data_packet_drop()). These are the sequences of the
   captured MNIS packets (lwvmobile/dsd-fme#283; discussion #980). */
/* The addresses a standard header names for its packet. A reserved format names no party: it stores none, so a
   proprietary header after it inherits none. */
static void
dmr_dheader_store_identity(dsd_state* state, uint8_t slot, const dmr_dheader_fields* f, uint8_t crc_flags) {
    const int defined = dmr_dheader_format_defined(f->dpf);
    state->dmr_lrrp_source[slot] = defined ? f->source : 0U;
    state->dmr_lrrp_target[slot] = defined ? f->target : 0U;
    state->dmr_data_target_is_group[slot] = (uint8_t)(defined && f->gi == 1);
    // The qualifier is a checked one only when this header's own check passed (a RAS or failed header under -F
    // says nothing a position may rely on).
    state->dmr_data_checked_group[slot] = (uint8_t)(defined && crc_flags == 0U && f->gi == 1);
}

/* A header that carries a fresh identity: the slot's data call line and, when its check passed, conventional scan
   activity. */
static void
dmr_dheader_note_activity(const dsd_opts* opts, dsd_state* state, uint8_t slot, const dmr_dheader_fields* f,
                          uint8_t crc_flags) {
    // Data traffic keeps a parked conventional DMR scan target, the same way dmr_flco() reports voice. Only these
    // formats carry a fresh identity: a response header (dpf 1) is an ACK for an earlier PDU, a proprietary header
    // (dpf 15) deliberately inherits the previous transmission's addresses, and a reserved one (dpf 4-12) has no
    // party, so it also clears the summary an earlier transmission left on the slot.
    if (!dmr_dheader_format_defined(f->dpf)) {
        state->dmr_lrrp_gps[slot][0] = '\0';
        return;
    }
    if (f->dpf == 1) {
        return;
    }
    DSD_SNPRINTF(state->dmr_lrrp_gps[slot], sizeof(state->dmr_lrrp_gps[slot]), "Data Call - %s TGT: %d SRC: %d ",
                 f->sap_string, f->target, f->source);
    if (f->a == 1) {
        dsd_append(state->dmr_lrrp_gps[slot], sizeof state->dmr_lrrp_gps[slot], "- RSP REQ ");
    }
    // The explicit CRC test matters because the header gate also admits headers under the relaxed-CRC options, and an
    // unverified identity would park the coordinator on noise; the standard header carries no encryption field, so the
    // encrypted flag is 0 (the MFID-specific ENC bit lives in the dpf 15 header excluded here).
    if (crc_flags == 0U) {
        dsd_trunk_scan_hook_dmr_conventional_activity(opts, state, f->target, f->source, (f->gi == 0) ? 1 : 0, 0, 1);
    }
}

static void
dmr_dheader_note_mnis_seq(dsd_state* state, uint8_t slot, const dmr_dheader_fields* f, const uint8_t dheader_bits[]) {
    const uint8_t seq = state->dmr_mnis_header_seq[slot & 1U];
    const int armed = state->data_header_valid[slot] == 1U;
    if (f->dpf != 15) {
        const int starts = armed && (f->dpf == 2 || f->dpf == 3) && f->sap == 9;
        dmr_mnis_seq_set(state, slot, starts ? DMR_MNIS_SEQ_HEADER : DMR_MNIS_SEQ_NONE);
        return;
    }
    uint8_t next = DMR_MNIS_SEQ_NONE;
    if (armed && f->p_sap == 1 && f->p_mfid == 0x10) {
        if (seq == DMR_MNIS_SEQ_HEADER) {
            next = DMR_MNIS_SEQ_CLEAR;
        } else if (seq == DMR_MNIS_SEQ_BP_HEADER) {
            next = DMR_MNIS_SEQ_BP;
        }
    } else if (armed && seq == DMR_MNIS_SEQ_HEADER && dmr_dheader_is_moto_bp_header(f, dheader_bits)) {
        next = DMR_MNIS_SEQ_BP_HEADER;
    }
    dmr_mnis_seq_set(state, slot, next);
}

void
dmr_dheader(dsd_opts* opts, dsd_state* state, uint8_t dheader[], uint8_t dheader_bits[], uint32_t CRCCorrect,
            uint32_t IrrecoverableErrors) {
    dmr_dheader_classified(opts, state, dheader, dheader_bits, (uint8_t)(CRCCorrect == 1 ? 0U : DSD_CRC_FAILED),
                           IrrecoverableErrors);
}

//hopefully a more simplified (or logical) version...once you get past all the variables
void
dmr_dheader_classified(dsd_opts* opts, dsd_state* state, uint8_t* dheader, uint8_t* dheader_bits, uint8_t crc_flags,
                       uint32_t IrrecoverableErrors) {
    uint8_t slot = state->currentslot;
    dmr_dheader_fields f;
    DSD_MEMSET(&f, 0, sizeof(f));
    if (IrrecoverableErrors != 0
        || !(crc_flags == 0U || opts->aggressive_framesync == 0 || opts->dmr_crc_relaxed_default)) {
        dmr_clear_superframe_slot(state, slot);
        state->data_block_poc[slot] = 0;
        dmr_dheader_reset_irrecoverable(state, slot);
        DSD_FPRINTF(stderr, "%s", KNRM);
        return;
    }

    dmr_dheader_parse_fields(state, dheader_bits, &f);
    if (f.dpf == 15) {
        // A proprietary header extends the packet before it (or nothing): its buffer, counters and fields stay.
        dmr_dheader_proprietary(state, slot, dheader, dheader_bits, crc_flags, &f);
        DSD_FPRINTF(stderr, "%s", KNRM);
        return;
    }

    dmr_clear_superframe_slot(state, slot);
    state->data_block_counter[slot] = 1;
    state->data_header_dd_format[slot] = 0;
    state->data_header_bit_padding[slot] = 0;
    state->data_block_poc[slot] = 0;
    // Acceptance under relaxed CRC must not turn the header into a verified one.
    state->data_header_crc_invalid[slot] = crc_flags;
    dmr_dheader_store_identity(state, slot, &f, crc_flags);
    // The assembly's first fragment: where a position report it carries was heard (spec 2.3 step 3), and the
    // burst its blocks must share (dmr_data_header_binds()).
    dsd_position_origin_capture(opts, state, &state->dmr_data_origin[slot & 1U]);
    state->dmr_data_air[slot & 1U] = dsd_position_dmr_air(state);
    // The packet's first burst: each later one joins as the slot's next (dmr_data_packet_continuity_refusal()).
    dmr_data_packet_stamp(state, slot);
    dmr_dheader_start_packet(state, slot);
    state->data_block_crc_valid[slot][0] = (uint8_t)(state->data_header_crc_invalid[slot] == 0);
    const uint8_t saved_crc_invalid = state->event_crc_invalid[slot];
    state->event_crc_invalid[slot] |= state->data_header_crc_invalid[slot];
    if (f.dpf == 2 || f.dpf == 3) {
        state->data_block_poc[slot] = f.poc;
    }

    state->data_header_format[slot] = f.dpf;
    // The SAP the handlers and the extension admission read (dmr_dheader_ext_refusal()).
    state->data_header_sap[slot] = f.sap;
    dmr_dheader_init_strings(&f);
    dmr_dheader_set_udt_reserved(state, slot, &f);
    dmr_dheader_print_banner(slot, &f);
    dmr_dheader_set_strings(&f);
    dmr_dheader_handle_by_format(opts, state, dheader, slot, &f);
    dmr_dheader_sanitize_blocks(state, slot);
    dmr_dheader_set_armed(state, slot, &f);
    dmr_dheader_note_mnis_seq(state, slot, &f, dheader_bits);
    dmr_dheader_note_activity(opts, state, slot, &f, crc_flags);
    state->event_crc_invalid[slot] = saved_crc_invalid;
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void dmr_udt_decoder(dsd_opts* opts, dsd_state* state, const uint8_t* block_bytes, uint8_t crc_flags);

typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    const uint8_t* block_bytes;
    uint8_t cs_bits[8 * 12 * 5];
    uint8_t add_ok;
    uint8_t add_res;
    uint8_t slot;
    uint8_t udt_format2;
    uint8_t udt_uab;
    uint32_t udt_source;
    uint32_t udt_target;
    uint8_t udt_group; /* the header's I/G bit: the destination is a talkgroup */
    int payload_bits;
    char udt_string[500];
} dmr_udt_ctx;

static int DSD_ATTR_USED
dmr_udt_payload_bits(dsd_state* state, uint8_t slot, uint8_t udt_padnib) {
    int app_blocks = state->data_block_counter[slot];
    if (app_blocks < 0) {
        app_blocks = 0;
    }
    if (app_blocks > 4) {
        app_blocks = 4;
    }
    int payload_bits_total = (app_blocks * 96) - 16;
    if (payload_bits_total < 0) {
        payload_bits_total = 0;
    }
    int pad_bits = (int)udt_padnib * 4;
    if (pad_bits > payload_bits_total) {
        pad_bits = payload_bits_total;
    }
    int payload_bits = payload_bits_total - pad_bits;
    if (payload_bits < 0) {
        payload_bits = 0;
    }
    return payload_bits;
}

static void DSD_ATTR_USED
dmr_udt_prepare_context(dmr_udt_ctx* ctx, dsd_opts* opts, dsd_state* state, const uint8_t* block_bytes) {
    uint8_t udt_ig;
    uint8_t udt_a;
    uint8_t udt_emergency;
    uint8_t udt_option;
    uint8_t udt_format1;
    uint8_t udt_sap;
    uint8_t udt_padnib;
    uint8_t udt_zero;
    uint8_t udt_sf;
    uint8_t udt_pf;
    uint8_t udt_op;
    DSD_MEMSET(ctx, 0, sizeof(*ctx));
    ctx->opts = opts;
    ctx->state = state;
    ctx->block_bytes = block_bytes;
    ctx->slot = state->currentslot;
    // Contract: a UDT block_bytes run spans at least 60 octets.
    dsd_unpack_bytes_to_bits(block_bytes, 60U, ctx->cs_bits, sizeof(ctx->cs_bits), 60U);
    udt_ig = ctx->cs_bits[0];
    ctx->udt_group = udt_ig;
    udt_a = ctx->cs_bits[1];
    udt_emergency = ctx->cs_bits[2]; // TS 102 361-4 Table 6.31
    udt_option = ctx->cs_bits[3];
    udt_format1 = (uint8_t)convert_bits_into_output(&ctx->cs_bits[4], 4);
    udt_sap = (uint8_t)convert_bits_into_output(&ctx->cs_bits[8], 4);
    ctx->udt_format2 = (uint8_t)convert_bits_into_output(&ctx->cs_bits[12], 4);
    ctx->udt_target = (uint32_t)convert_bits_into_output(&ctx->cs_bits[16], 24);
    ctx->udt_source = (uint32_t)convert_bits_into_output(&ctx->cs_bits[40], 24);
    udt_padnib = (uint8_t)convert_bits_into_output(&ctx->cs_bits[64], 5);
    udt_zero = ctx->cs_bits[69];
    ctx->udt_uab = (uint8_t)convert_bits_into_output(&ctx->cs_bits[70], 2) + 1;
    udt_sf = ctx->cs_bits[72];
    udt_pf = ctx->cs_bits[73];
    udt_op = (uint8_t)convert_bits_into_output(&ctx->cs_bits[74], 6);
    UNUSED3(udt_a, udt_option, udt_format1);
    UNUSED4(udt_sap, udt_zero, udt_sf, udt_pf);
    UNUSED(udt_op);
    ctx->payload_bits = dmr_udt_payload_bits(state, ctx->slot, udt_padnib);
    ctx->add_res = (uint8_t)convert_bits_into_output(&ctx->cs_bits[96], 7);
    ctx->add_ok = ctx->cs_bits[103];
    DSD_MEMSET(ctx->udt_string, 0, sizeof(ctx->udt_string));
    DSD_SNPRINTF(ctx->udt_string, sizeof(ctx->udt_string), "UDT SRC: %d; TGT: %d; ", ctx->udt_source, ctx->udt_target);
    DSD_FPRINTF(stderr, "%s", KCYN);
    DSD_FPRINTF(stderr, "\n ");
    DSD_FPRINTF(stderr, "Slot %d - SRC: %d; TGT: %d; UDT ", ctx->slot + 1, ctx->udt_source, ctx->udt_target);
    if (udt_emergency) {
        DSD_FPRINTF(stderr, "Emergency; ");
        dsd_append(ctx->udt_string, sizeof ctx->udt_string, "Emergency; ");
    }
}

static void DSD_ATTR_USED
dmr_udt_append_text_event(dsd_state* state, uint8_t slot, char c) {
    char tmp[2];
    tmp[0] = c;
    tmp[1] = 0;
    dsd_event_stage_text_append(state, slot, tmp);
}

static void
dmr_udt_set_text_event(dsd_state* state, uint8_t slot, const char* text) {
    dsd_event_stage_text(state, slot, text);
}

static void
dmr_udt_emit_scalar(dmr_udt_ctx* ctx, uint32_t scalar) {
    if (!dsd_unicode_scalar_is_control(scalar)) {
        dsd_unicode_fput_scalar(scalar, stderr);
        if (scalar < 0x7FU) {
            dmr_udt_append_text_event(ctx->state, ctx->slot, (char)scalar);
        }
    } else {
        DSD_FPRINTF(stderr, " ");
    }
}

// The units are UTF-16. Pairs are combined and unpaired halves shown as U+FFFD before anything
// reaches stderr, so the C runtime never sees a code unit it cannot encode (issue #358).
static void
dmr_udt_emit_utf16_text(dmr_udt_ctx* ctx, int bit_offset, int char_count) {
    dsd_utf16_decoder decoder;
    uint32_t scalars[DSD_UTF16_MAX_SCALARS_PER_UNIT];
    dsd_utf16_decoder_reset(&decoder);
    for (int i = 0; i < char_count; i++) {
        uint16_t unit = (uint16_t)convert_bits_into_output(&ctx->cs_bits[(i * 16) + bit_offset], 16);
        size_t n = dsd_utf16_decoder_push(&decoder, unit, scalars, DSD_UTF16_MAX_SCALARS_PER_UNIT);
        for (size_t k = 0; k < n; k++) {
            dmr_udt_emit_scalar(ctx, scalars[k]);
        }
    }
    if (dsd_utf16_decoder_finish(&decoder, scalars, 1U) > 0U) {
        dmr_udt_emit_scalar(ctx, scalars[0]);
    }
}

static void
dmr_udt_handle_binary(dmr_udt_ctx* ctx) {
    DSD_FPRINTF(stderr, "Binary Data;");
    dsd_append(ctx->udt_string, sizeof ctx->udt_string, "Binary Data; ");
    int bytes = ctx->payload_bits / 8;
    if (bytes <= 0) {
        return;
    }
    int offset = 96 / 8;
    if (offset + bytes > 60) {
        bytes = 60 - offset;
    }
    utf8_to_text(ctx->state, 0, (uint16_t)bytes, ctx->block_bytes + offset);
}

static void
dmr_udt_handle_appended_addressing(dmr_udt_ctx* ctx) {
    DSD_FPRINTF(stderr, "Appended Addressing;\n ");
    dsd_append(ctx->udt_string, sizeof ctx->udt_string, "Appended Addressing; ");
    int addr_bits = ctx->payload_bits - 8;
    if (addr_bits < 0) {
        addr_bits = 0;
    }
    int end = addr_bits / 24;
    if (ctx->add_res) {
        DSD_FPRINTF(stderr, "RES: %d; ", ctx->add_res);
    }
    DSD_FPRINTF(stderr, "OK: %d; ", ctx->add_ok);
    DSD_FPRINTF(stderr, "ADDR:");
    for (int i = 0; i < end; i++) {
        DSD_FPRINTF(stderr, " %d;", (uint32_t)convert_bits_into_output(&ctx->cs_bits[(i * 24) + 104], 24));
    }
}

static char
dmr_udt_bcd_char(int digit) {
    if (digit < 10) {
        return (char)(digit + 0x30);
    }
    if (digit == 10) {
        return (char)0x2A;
    }
    if (digit == 11) {
        return (char)0x23;
    }
    if (digit == 15) {
        return (char)0x20;
    }
    return (char)(digit + 0x38);
}

static void
dmr_udt_print_bcd_digit(int digit) {
    if (digit < 10) {
        DSD_FPRINTF(stderr, "%d", digit);
    } else if (digit == 10) {
        DSD_FPRINTF(stderr, "*");
    } else if (digit == 11) {
        DSD_FPRINTF(stderr, "#");
    } else if (digit == 15) {
        DSD_FPRINTF(stderr, " ");
    } else {
        DSD_FPRINTF(stderr, "R:%X", digit);
    }
}

static void
dmr_udt_handle_bcd(dmr_udt_ctx* ctx) {
    int end = ctx->payload_bits / 4;
    DSD_FPRINTF(stderr, "Dialer BCD: ");
    dsd_append(ctx->udt_string, sizeof ctx->udt_string, "Dialer Digits: ");
    for (int i = 0; i < end; i++) {
        int digit = (int)convert_bits_into_output(&ctx->cs_bits[(i * 4) + 96], 4);
        dmr_udt_print_bcd_digit(digit);
        dmr_udt_append_text_event(ctx->state, ctx->slot, dmr_udt_bcd_char(digit));
    }
}

static void
dmr_udt_handle_iso7(dmr_udt_ctx* ctx) {
    int end = ctx->payload_bits / 7;
    DSD_FPRINTF(stderr, "ISO7 Text: ");
    dsd_append(ctx->udt_string, sizeof ctx->udt_string, "ISO7 Text; ");
    dmr_udt_set_text_event(ctx->state, ctx->slot, " ");
    for (int i = 0; i < end; i++) {
        uint8_t iso7c = (uint8_t)convert_bits_into_output(&ctx->cs_bits[(i * 7) + 96], 7);
        if (iso7c >= 0x20 && iso7c <= 0x7E) {
            DSD_FPRINTF(stderr, "%c", iso7c);
            dmr_udt_append_text_event(ctx->state, ctx->slot, (char)iso7c);
        } else {
            DSD_FPRINTF(stderr, " ");
        }
    }
}

static void
dmr_udt_handle_iso8(dmr_udt_ctx* ctx) {
    int end = ctx->payload_bits / 8;
    DSD_FPRINTF(stderr, "ISO8 Text: ");
    dsd_append(ctx->udt_string, sizeof ctx->udt_string, "ISO8 Text; ");
    dmr_udt_set_text_event(ctx->state, ctx->slot, " ");
    for (int i = 0; i < end; i++) {
        uint8_t iso8c = (uint8_t)convert_bits_into_output(&ctx->cs_bits[(i * 8) + 96], 8);
        if (iso8c >= 0x20 && iso8c <= 0x7E) {
            DSD_FPRINTF(stderr, "%c", iso8c);
            dmr_udt_append_text_event(ctx->state, ctx->slot, (char)iso8c);
        } else {
            DSD_FPRINTF(stderr, " ");
        }
    }
}

static void
dmr_udt_handle_utf16(dmr_udt_ctx* ctx) {
    int end = ctx->payload_bits / 16;
    DSD_FPRINTF(stderr, "UTF16 Text: ");
    dsd_append(ctx->udt_string, sizeof ctx->udt_string, "UTF16 Text; ");
    dmr_udt_set_text_event(ctx->state, ctx->slot, " ");
    dmr_udt_emit_utf16_text(ctx, 96, end);
}

static void
dmr_udt_handle_ip(dmr_udt_ctx* ctx) {
    if (ctx->udt_uab == 1) {
        DSD_FPRINTF(stderr, "IP4: ");
        DSD_FPRINTF(stderr, "%d.", (uint8_t)convert_bits_into_output(&ctx->cs_bits[96 + 0], 8));
        DSD_FPRINTF(stderr, "%d.", (uint8_t)convert_bits_into_output(&ctx->cs_bits[96 + 8], 8));
        DSD_FPRINTF(stderr, "%d.", (uint8_t)convert_bits_into_output(&ctx->cs_bits[96 + 16], 8));
        DSD_FPRINTF(stderr, "%d", (uint8_t)convert_bits_into_output(&ctx->cs_bits[96 + 24], 8));
        dsd_append(ctx->udt_string, sizeof ctx->udt_string, "IP4; ");
    } else {
        DSD_FPRINTF(stderr, "IP6: ");
        DSD_FPRINTF(stderr, "%04X:", (uint16_t)convert_bits_into_output(&ctx->cs_bits[96 + 0], 16));
        DSD_FPRINTF(stderr, "%04X:", (uint16_t)convert_bits_into_output(&ctx->cs_bits[96 + 16], 16));
        DSD_FPRINTF(stderr, "%04X:", (uint16_t)convert_bits_into_output(&ctx->cs_bits[96 + 32], 16));
        DSD_FPRINTF(stderr, "%04X:", (uint16_t)convert_bits_into_output(&ctx->cs_bits[96 + 48], 16));
        DSD_FPRINTF(stderr, "%04X:", (uint16_t)convert_bits_into_output(&ctx->cs_bits[96 + 64], 16));
        DSD_FPRINTF(stderr, "%04X:", (uint16_t)convert_bits_into_output(&ctx->cs_bits[96 + 80], 16));
        DSD_FPRINTF(stderr, "%04X:", (uint16_t)convert_bits_into_output(&ctx->cs_bits[96 + 96], 16));
        DSD_FPRINTF(stderr, "%04X", (uint16_t)convert_bits_into_output(&ctx->cs_bits[96 + 112], 16));
        dsd_append(ctx->udt_string, sizeof ctx->udt_string, "IP6; ");
    }
}

static void
dmr_udt_handle_mixed_utf16(dmr_udt_ctx* ctx) {
    int text_bits = ctx->payload_bits - 32;
    if (text_bits < 0) {
        text_bits = 0;
    }
    int end = text_bits / 16;
    uint32_t address = (uint32_t)convert_bits_into_output(&ctx->cs_bits[96 + 8], 24);
    DSD_FPRINTF(stderr, "Address: %d; ", address);
    DSD_FPRINTF(stderr, "UTF16 Text: ");
    dsd_append(ctx->udt_string, sizeof ctx->udt_string, "Mixed Add/Text; ");
    char address_text[64];
    DSD_SNPRINTF(address_text, sizeof(address_text), "Address: %d;", address);
    dmr_udt_set_text_event(ctx->state, ctx->slot, address_text);
    dmr_udt_emit_utf16_text(ctx, 96 + 32, end);
}

/* The UDT header's addressing: a report it carries is from its source to its destination, under the header's CRC. */
static dsd_gps_address
dmr_udt_address(const dmr_udt_ctx* ctx) {
    const dsd_gps_address addr = {
        .source_id = ctx->udt_source,
        .target_id = ctx->udt_target,
        .target_group = ctx->udt_group,
    };
    return addr;
}

static void
dmr_udt_handle_nmea(dmr_udt_ctx* ctx) {
    DSD_FPRINTF(stderr, "NMEA");
    const dsd_gps_address addr = dmr_udt_address(ctx);
    dsd_append(ctx->udt_string, sizeof ctx->udt_string, "NMEA; ");
    if (ctx->cs_bits[96] == 1) {
        DSD_FPRINTF(stderr, " Encrypted Format :(");
    } else if (ctx->udt_uab == 1) {
        char previous_gps[sizeof(ctx->state->dmr_embedded_gps[ctx->slot])];
        DSD_SNPRINTF(previous_gps, sizeof(previous_gps), "%s", ctx->state->dmr_embedded_gps[ctx->slot]);
        ctx->state->dmr_embedded_gps[ctx->slot][0] = '\0';
        nmea_iec_61162_1(ctx->opts, ctx->state, ctx->cs_bits + 96, (size_t)ctx->payload_bits, &addr, 1);
        if (ctx->state->dmr_embedded_gps[ctx->slot][0] == '\0') {
            DSD_SNPRINTF(ctx->state->dmr_embedded_gps[ctx->slot], sizeof(ctx->state->dmr_embedded_gps[ctx->slot]), "%s",
                         previous_gps);
        }
    } else if (ctx->udt_uab == 2) {
        char previous_gps[sizeof(ctx->state->dmr_embedded_gps[ctx->slot])];
        DSD_SNPRINTF(previous_gps, sizeof(previous_gps), "%s", ctx->state->dmr_embedded_gps[ctx->slot]);
        ctx->state->dmr_embedded_gps[ctx->slot][0] = '\0';
        nmea_iec_61162_1(ctx->opts, ctx->state, ctx->cs_bits + 96, (size_t)ctx->payload_bits, &addr, 2);
        if (ctx->state->dmr_embedded_gps[ctx->slot][0] == '\0') {
            DSD_SNPRINTF(ctx->state->dmr_embedded_gps[ctx->slot], sizeof(ctx->state->dmr_embedded_gps[ctx->slot]), "%s",
                         previous_gps);
        }
    } else if (ctx->udt_uab == 3) {
        DSD_FPRINTF(stderr, " Unspecified MFID Format: %02X;",
                    (uint8_t)convert_bits_into_output(&ctx->cs_bits[184], 8));
    } else {
        DSD_FPRINTF(stderr, " Reserved Format; ");
    }
}

static void
dmr_udt_handle_lip(dmr_udt_ctx* ctx) {
    dsd_append(ctx->udt_string, sizeof ctx->udt_string, "LIP; ");
    DSD_FPRINTF(stderr, "\n");
    char previous_gps[sizeof(ctx->state->dmr_embedded_gps[ctx->slot])];
    DSD_SNPRINTF(previous_gps, sizeof(previous_gps), "%s", ctx->state->dmr_embedded_gps[ctx->slot]);
    ctx->state->dmr_embedded_gps[ctx->slot][0] = '\0';
    const dsd_gps_address addr = dmr_udt_address(ctx);
    lip_pdu_decoder(ctx->opts, ctx->state, ctx->cs_bits + 96, (size_t)ctx->payload_bits, &addr);
    if (ctx->state->dmr_embedded_gps[ctx->slot][0] == '\0') {
        DSD_SNPRINTF(ctx->state->dmr_embedded_gps[ctx->slot], sizeof(ctx->state->dmr_embedded_gps[ctx->slot]), "%s",
                     previous_gps);
    }
}

static void
dmr_udt_decode_format(dmr_udt_ctx* ctx) {
    switch (ctx->udt_format2) {
        case 0x00: dmr_udt_handle_binary(ctx); break;
        case 0x01: dmr_udt_handle_appended_addressing(ctx); break;
        case 0x02: dmr_udt_handle_bcd(ctx); break;
        case 0x03: dmr_udt_handle_iso7(ctx); break;
        case 0x04: dmr_udt_handle_iso8(ctx); break;
        case 0x05: dmr_udt_handle_nmea(ctx); break;
        case 0x06: dmr_udt_handle_ip(ctx); break;
        case 0x07: dmr_udt_handle_utf16(ctx); break;
        case 0x08:
        case 0x09:
            DSD_FPRINTF(stderr, "MFID SPEC %02X: ", ctx->udt_format2);
            dsd_append(ctx->udt_string, sizeof ctx->udt_string, "MFID Specific; ");
            break;
        case 0x0A: dmr_udt_handle_mixed_utf16(ctx); break;
        case 0x0B: dmr_udt_handle_lip(ctx); break;
        default:
            DSD_FPRINTF(stderr, "Reserved %02X: ", ctx->udt_format2);
            dsd_append(ctx->udt_string, sizeof ctx->udt_string, "Reserved; ");
            break;
    }
}

static void DSD_ATTR_USED
dmr_udt_finalize(dmr_udt_ctx* ctx) {
    DSD_FPRINTF(stderr, "%s", KNRM);
    const dsd_call_observation observation =
        dsd_call_observation_data(ctx->state->lastsynctype, ctx->slot, ctx->udt_source, ctx->udt_target);
    // A position report the UDT carried (LIP, binary NMEA) was staged with its text when admitted; the notice takes it.
    (void)dsd_event_emit_data_notice(ctx->opts, ctx->state, ctx->slot, &observation, ctx->udt_string);
}

static void DSD_ATTR_USED
dmr_udt_decoder(dsd_opts* opts, dsd_state* state, const uint8_t* block_bytes, uint8_t crc_flags) {
    dmr_udt_ctx ctx;
    if (crc_flags != 0U && opts->aggressive_framesync != 0 && !opts->dmr_crc_relaxed_default) {
        return;
    }
    const uint8_t slot = (uint8_t)(state->currentslot & 1);
    const uint8_t saved_crc_invalid = state->event_crc_invalid[slot];
    state->event_crc_invalid[slot] |= crc_flags;
    dmr_udt_prepare_context(&ctx, opts, state, block_bytes);
    dmr_udt_decode_format(&ctx);
    dmr_udt_finalize(&ctx);
    state->event_crc_invalid[slot] = saved_crc_invalid;
}

//assemble the blocks as they come in, shuffle them into the unified dmr_pdu_sf
typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    const uint8_t* block_bytes;
    uint8_t block_len;
    uint8_t type;
    uint8_t slot;
    uint8_t blockcounter;
    int blocks;
    uint8_t is_udt;
    uint8_t lb;
    uint8_t pf;
    uint32_t crc_correct;
    uint32_t crc_computed;
    uint32_t crc_extracted;
    uint32_t irrecoverable_errors;
    /* Type 1: the first octet the packet CRC32 covers in dmr_pdu_sf (dmr_block_type1_update_crc()): 3 for Motorola's
       compressed MNIS span, else 0. */
    uint16_t crc_start;
    /* Type 1: the end (exclusive) of the octets the packet CRC32 covers in dmr_pdu_sf (dmr_block_type1_update_crc()),
       0 when none was computed. No payload decoder reads past it (issue #800, fail closed). */
    uint16_t crc_end;
    /* Type 1: the CRC32 was computed over Motorola's compressed MNIS span (dmr_block_type1_update_crc()). */
    uint8_t mnis_span;
    /* Type 1: the packet is the one case whose LRRP position is admitted, anonymous, although a header of it was
       RAS-accepted (dmr_block_type1_ras_header_exception(), discussion #980). */
    uint8_t ras_header_exception;
    uint8_t dmr_pdu_sf_bits[8 * 24 * 129];
    uint8_t mbc_crc_good[2];
} dmr_block_assembler_ctx;

static void DSD_ATTR_USED
dmr_block_assembler_init_ctx(dmr_block_assembler_ctx* ctx, dsd_opts* opts, dsd_state* state, const uint8_t* block_bytes,
                             uint8_t block_len, uint8_t type) {
    DSD_MEMSET(ctx, 0, sizeof(*ctx));
    ctx->opts = opts;
    ctx->state = state;
    ctx->block_bytes = block_bytes;
    ctx->block_len = block_len;
    ctx->type = type;
    ctx->slot = (uint8_t)(state->currentslot & 1);
    ctx->blockcounter = state->data_block_counter[ctx->slot];
    ctx->blocks = 1;

    if (type == 1) {
        ctx->blocks = state->data_header_blocks[ctx->slot] - 1;
    } else if (type == 2) {
        ctx->blocks = state->data_block_counter[ctx->slot];
    } else if (type == 3) {
        ctx->blocks = state->data_header_blocks[ctx->slot];
        ctx->is_udt = 1;
        ctx->type = 2;
    }

    if (ctx->blocks < 1) {
        ctx->blocks = 1;
    }
    if (ctx->blocks > 127) {
        ctx->blocks = 127;
    }
    if (ctx->block_len == 0) {
        ctx->block_len = 18;
    }
    if (ctx->block_len > 24) {
        ctx->block_len = 24;
    }
}

// Octets the packet's data blocks carried, CRC32 and pad octets included: what was appended, not
// (blocks + 1) * block_len, which counted one block too many for a single-block packet and could wrap
// on a malformed block width. An encryption P_HEAD restarts the count; an MNIS P_HEAD's ten stored
// octets stay in it, as the MNIS payload offsets expect.
static uint16_t
dmr_block_type1_received_octets(const dmr_block_assembler_ctx* ctx) {
    const uint16_t cap = (uint16_t)sizeof(ctx->state->dmr_pdu_sf[ctx->slot]);
    const uint16_t received = ctx->state->data_byte_ctr[ctx->slot];
    return (received > cap) ? cap : received;
}

static uint8_t
dmr_block_type1_complete(const dmr_block_assembler_ctx* ctx) {
    return (uint8_t)(ctx->state->data_block_counter[ctx->slot] == ctx->state->data_header_blocks[ctx->slot]
                     && ctx->state->data_header_valid[ctx->slot] == 1);
}

static void
dmr_block_type1_append_bytes(dmr_block_assembler_ctx* ctx, uint16_t* ctr_out) {
    // data_byte_ctr only resets when a PDU completes, so a block counter that never reaches
    // data_header_blocks lets it run past the superframe. Saturate rather than walk off the end.
    const uint16_t cap = (uint16_t)sizeof(ctx->state->dmr_pdu_sf[ctx->slot]);
    uint16_t ctr = ctx->state->data_byte_ctr[ctx->slot];
    if (ctr > cap) {
        ctr = cap;
    }
    for (int i = 0; i < ctx->block_len && ctr < cap; i++) {
        ctx->state->dmr_pdu_sf[ctx->slot][ctr++] = ctx->block_bytes[i];
    }
    ctx->state->data_byte_ctr[ctx->slot] = ctr;
    *ctr_out = ctr;
}

static uint32_t DSD_ATTR_USED
dmr_block_type1_extract_crc32(const dsd_state* state, uint8_t slot_idx, uint16_t ctr) {
    if (ctr < 4) {
        return 0u;
    }
    return ((uint32_t)state->dmr_pdu_sf[slot_idx][ctr - 4] << 24U)
           | ((uint32_t)state->dmr_pdu_sf[slot_idx][ctr - 3] << 16U)
           | ((uint32_t)state->dmr_pdu_sf[slot_idx][ctr - 2] << 8U)
           | ((uint32_t)state->dmr_pdu_sf[slot_idx][ctr - 1] << 0U);
}

static void
dmr_block_type1_pack_crc_bits(const uint8_t* bytes, uint16_t count, uint8_t bits[]) {
    // Confirmed DBSN/CRC9 octets have already been removed by the burst decoder.
    // TS 102 361-1 B.3.9 processes the second octet of each word before the first.
    for (uint16_t i = 0; i < count; i += 2) {
        const uint8_t second = (i + 1U < count) ? bytes[i + 1U] : 0;
        for (unsigned bit = 0; bit < 8; bit++) {
            bits[(size_t)i * 8U + bit] = (uint8_t)((second >> (7U - bit)) & 1U);
            bits[(size_t)i * 8U + 8U + bit] = (uint8_t)((bytes[i] >> (7U - bit)) & 1U);
        }
    }
}

static void
dmr_block_type1_update_crc(dmr_block_assembler_ctx* ctx, uint16_t ctr) {
    uint8_t slot_idx = (ctx->slot >= 2) ? 1 : ctx->slot;

    // Bound the byte count by whichever is tighter: the stored superframe or the bit buffer.
    const uint16_t src_cap = (uint16_t)sizeof(ctx->state->dmr_pdu_sf[slot_idx]);
    const uint16_t bits_cap = (uint16_t)(sizeof(ctx->dmr_pdu_sf_bits) / 8U);
    const uint16_t cap = (src_cap < bits_cap) ? src_cap : bits_cap;
    if (ctr > cap) {
        ctr = cap;
    }

    const uint8_t* pdu = ctx->state->dmr_pdu_sf[slot_idx];
    // The span is selected by the admitted MNIS header (dmr_dheader_store_mnis()) and its opcode 0x02, whatever the
    // first header's format.
    const int mnis = ctx->state->data_p_head[slot_idx] == 1U && ctr >= 10U && pdu[1] == 0x10U && pdu[2] == 0x02U;
    // Motorola compressed data excludes the first three proprietary-header octets and the
    // octet immediately before the CRC32. The stored header already excludes its own CRC16.
    // This proprietary span is corroborated by node-dmr-lib DataBlock.getBuffer() and the
    // untouched LRRP packet in lwvmobile/dsd-fme#283 (wire CRC 0FE81D14). ETSI does not define
    // MNIS syntax; applying the ordinary span here was the reason for the old blanket bypass.
    ctx->mnis_span = (uint8_t)mnis;
    const uint16_t skip = mnis ? 3U : 0U;
    const uint16_t overhead = mnis ? 8U : 4U;
    if (ctr < overhead) {
        return;
    }
    const uint16_t crc_bytes = (uint16_t)(ctr - overhead);
    ctx->crc_start = skip;
    ctx->crc_end = (uint16_t)(skip + crc_bytes);
    ctx->crc_extracted = dmr_block_type1_extract_crc32(ctx->state, slot_idx, ctr);
    dmr_block_type1_pack_crc_bits(pdu + skip, crc_bytes, ctx->dmr_pdu_sf_bits);
    const uint32_t crc_bits = ((uint32_t)(crc_bytes + 1U) & ~1U) * 8U;
    ctx->crc_computed = ComputeCrc32Bit(ctx->dmr_pdu_sf_bits, crc_bits);
    ctx->crc_correct = (ctx->crc_computed == ctx->crc_extracted);
}

static uint8_t
dmr_block_type1_encryption_required(const dmr_block_assembler_ctx* ctx) {
    return (uint8_t)((ctx->slot == 0 && ctx->state->dmr_so == 0x100)
                     || (ctx->slot == 1 && ctx->state->dmr_soR == 0x100));
}

static void DSD_ATTR_USED
dmr_block_type1_handle_encrypted_notice(dmr_block_assembler_ctx* ctx) {
    uint8_t alg = (ctx->slot == 0) ? ctx->state->payload_algid : ctx->state->payload_algidR;
    uint8_t kid = (ctx->slot == 0) ? ctx->state->payload_keyid : ctx->state->payload_keyidR;
    char enc_str[200];

    DSD_FPRINTF(stderr, "%s", KRED);
    DSD_FPRINTF(stderr, "\n Slot %d - Encrypted PDU;", ctx->slot + 1);
    DSD_FPRINTF(stderr, "%s", KNRM);
    if (alg == 0x07) {
        DSD_FPRINTF(stderr, " Vertex Std data decrypt not implemented;");
    }

    DSD_MEMSET(enc_str, 0, sizeof(enc_str));
    DSD_SNPRINTF(enc_str, sizeof(enc_str), "DATA TGT: %lld; SRC: %lld; ENC PDU; ALG: %02X; KID: %02X;",
                 ctx->state->dmr_lrrp_target[ctx->slot], ctx->state->dmr_lrrp_source[ctx->slot], alg, kid);
    DSD_SNPRINTF(ctx->state->dmr_lrrp_gps[ctx->slot], sizeof(ctx->state->dmr_lrrp_gps[ctx->slot]), "%s", enc_str);
    const dsd_call_observation observation =
        dsd_call_observation_data(ctx->state->lastsynctype, ctx->slot, (uint64_t)ctx->state->dmr_lrrp_source[ctx->slot],
                                  (uint64_t)ctx->state->dmr_lrrp_target[ctx->slot]);
    (void)dsd_event_emit_data_notice(ctx->opts, ctx->state, ctx->slot, &observation, enc_str);
}

// DSD_CRC_* bits for the confirmed blocks' CRC9 verdicts: a failed or missing block is a failure, a block accepted as
// RAS is RAS. An unconfirmed packet has no per-block check.
static uint8_t DSD_ATTR_USED
dmr_block_type1_block_crc_flags(const dsd_state* state, uint8_t slot) {
    if (!state->data_conf_data[slot]) {
        return 0U;
    }

    // Block 0 is the header; each admitted proprietary header took the next entry.
    int start = 1 + (int)state->data_ext_count[slot];
    int end = state->data_header_blocks[slot];
    const int last = (int)sizeof(state->data_block_crc_valid[slot]) - 1;
    if (end > last) {
        end = last;
    }
    if (end < start) {
        return DSD_CRC_FAILED;
    }

    uint8_t flags = 0U;
    for (int bi = start; bi <= end; bi++) {
        const uint8_t verdict = state->data_block_crc_valid[slot][bi];
        if (verdict == DMR_DATA_BLOCK_CRC_RAS) {
            flags |= DSD_CRC_RAS_UNVERIFIED;
        } else if (verdict != 1U) {
            flags |= DSD_CRC_FAILED;
        }
    }
    return flags;
}

static void
dmr_block_type1_print_mnis_type(uint8_t mnis_type) {
    if (mnis_type == 0x01) {
        DSD_FPRINTF(stderr, "MNIS LOCN; ");
    } else if (mnis_type == 0x11) {
        DSD_FPRINTF(stderr, "MNIS LRRP; ");
    } else if (mnis_type == 0x33) {
        DSD_FPRINTF(stderr, "MNIS ARS;  ");
    } else if (mnis_type == 0x88) {
        DSD_FPRINTF(stderr, "MNIS XCMP; ");
    } else {
        DSD_FPRINTF(stderr, "Unknown MNIS Type: %02X; ", mnis_type);
    }
}

static dsd_event_category
dmr_block_type1_mnis_event_category(uint8_t mnis_type) {
    return (mnis_type == 0x33U || mnis_type == 0x88U) ? DSD_EVENT_CATEGORY_CONTROL : DSD_EVENT_CATEGORY_DATA;
}

/* The most of an MNIS LOCN report's text the console echoes; the decoder reads all of it. */
#define DMR_BLOCK_LOCN_TEXT_ECHO_MAX 150U

/* An MNIS LOCN report's own text, as utf8_to_text() shows text (a padding NUL as '_', another control byte as '-'),
 * under a label that names it: the text is a position report, whatever shape its fields take, so the diagnostics log
 * removes the line (issue #800, D10). */
static void
dmr_block_print_locn_text(const uint8_t* text, uint16_t len) {
    if (len > DMR_BLOCK_LOCN_TEXT_ECHO_MAX) {
        len = DMR_BLOCK_LOCN_TEXT_ECHO_MAX;
    }
    DSD_FPRINTF(stderr, "\n LOCN Text: ");
    for (uint16_t i = 0; i < len; i++) {
        if (text[i] >= 0x20U && text[i] < 0x7FU) {
            DSD_FPRINTF(stderr, "%c", text[i]);
        } else {
            DSD_FPRINTF(stderr, "%c", text[i] == 0U ? '_' : '-');
        }
    }
}

/* The user data octets from @p start that the packet's own CRC32 covered (issue #800, fail closed): the octets the
 * blocks carried less the CRC32 and the @p poc pad octets, and never past the CRC's span (ctx->crc_end), which for
 * Motorola's compressed MNIS data leaves out the octet just before the CRC32. A pad count the packet cannot hold (more
 * pad octets than the octets after @p start, a header CRC-valid or not) leaves no user data at all: the lengths
 * disagree, so no octet is known to be the sender's and nothing reaches a payload decoder. The header still prints. */
static uint16_t
dmr_block_type1_checked_len(const dmr_block_assembler_ctx* ctx, uint16_t start, uint8_t poc) {
    const uint16_t received = dmr_block_type1_received_octets(ctx);
    uint16_t end = (received >= 4U) ? (uint16_t)(received - 4U) : 0U;
    if (end < start || poc > (uint16_t)(end - start)) {
        return 0U;
    }
    end = (uint16_t)(end - poc);
    if (end > ctx->crc_end) {
        end = ctx->crc_end;
    }
    return (end > start) ? (uint16_t)(end - start) : 0U;
}

/* An MNIS LRRP report (service 0x11). Returns 1 when its position was admitted anonymous, so its notice must name no
   radio either (discussion #980). */
static uint8_t
dmr_block_type1_mnis_lrrp(dmr_block_assembler_ctx* ctx, uint16_t len, uint32_t msrc, uint32_t mdst) {
    const uint8_t pdu_crc_ok = (uint8_t)(ctx->state->event_crc_invalid[ctx->slot] == 0);
    // A clean packet's checks cover everything; the RAS-header exception covers the position only, read under the
    // strict layout, and never the header's radio IDs.
    const dmr_lrrp_checks checks = {
        .position_ok = (uint8_t)(pdu_crc_ok || ctx->ras_header_exception),
        .source_ok = pdu_crc_ok,
        .strict_layout = (uint8_t)(!pdu_crc_ok && ctx->ras_header_exception),
    };
    dsd_position_fix fix;
    dsd_position_fix_init(&fix);
    // A document too short to read leaves the slot string alone: start from none, so no earlier packet's summary (and
    // the radio it named) reaches this notice.
    ctx->state->dmr_lrrp_gps[ctx->slot][0] = '\0';
    const int admitted =
        dmr_lrrp_checked(ctx->opts, ctx->state, len, msrc, mdst, ctx->state->dmr_pdu_sf[ctx->slot] + 7, &checks, &fix);
    if (ctx->state->dmr_lrrp_gps[ctx->slot][0] == '\0') {
        DSD_SNPRINTF(ctx->state->dmr_lrrp_gps[ctx->slot], sizeof(ctx->state->dmr_lrrp_gps[ctx->slot]),
                     "MNIS SRC: %u; DST: %u; ", msrc, mdst);
    }
    return (uint8_t)(admitted && (fix.flags & (uint16_t)DSD_POS_FLAG_SOURCE_UNVERIFIED) != 0U);
}

static void
dmr_block_type1_handle_mnis_payload(dmr_block_assembler_ctx* ctx, uint16_t len, uint8_t mnis_type, uint32_t msrc,
                                    uint32_t mdst, uint16_t mnis_ip_id) {
    // Whether the notice must name no radio: an LRRP position admitted anonymous (discussion #980).
    uint8_t anonymous = 0U;
    if (mnis_type == 0x11) {
        anonymous = dmr_block_type1_mnis_lrrp(ctx, len, msrc, mdst);
    } else if (mnis_type == 0x33) {
        // ARS records are length prefixed; a fixed dump window would run past the record
        // into the block trailer and render it as random-looking text.
        dmr_ars_print_message(ctx->state, ctx->state->dmr_pdu_sf[ctx->slot] + 7, len);
        dmr_ars_note_activity(ctx->opts, ctx->state, ctx->slot, ctx->state->dmr_pdu_sf[ctx->slot] + 7, len, msrc);
    } else if (mnis_type == 0x01) {
        // `len` already counts only the octets available at +7, so nothing further comes off it.
        // Upstream subtracted the CRC32 bit-reordering loop's `offset` here, which is a constant
        // for locating confirmed-data DBSN octets and has no bearing on a text length; the
        // dmr_locn() call below passes the same pointer with the unadjusted length.
        // An admitted position is staged for this notice by dmr_locn() itself, never the text alone. The report's
        // text is a position in any form, so it prints only once its position was admitted (not for a failed check,
        // a refusal or a report with no position read), else only with -Z (issue #800, fail closed).
        const int admitted = dmr_locn(ctx->opts, ctx->state, len, ctx->state->dmr_pdu_sf[ctx->slot] + 7);
        if (admitted || ctx->opts->payload == 1) {
            dmr_block_print_locn_text(ctx->state->dmr_pdu_sf[ctx->slot] + 7, len);
        }
    }

    // LRRP/LOCN rewrite dmr_lrrp_gps with the decoded position and ARS appends its summary to it,
    // so emit that slot string and the decoded result reaches the history row, not just the live
    // slot pane. The remaining MNIS types decode nothing, so emit the bare endpoints instead.
    char mnis_str[200];
    const char* base = ctx->state->dmr_lrrp_gps[ctx->slot];
    if (mnis_type != 0x11 && mnis_type != 0x01 && mnis_type != 0x33) {
        DSD_MEMSET(mnis_str, 0, sizeof(mnis_str));
        DSD_SNPRINTF(mnis_str, sizeof(mnis_str), "MNIS TGT: %lld; SRC: %lld;", ctx->state->dmr_lrrp_target[ctx->slot],
                     ctx->state->dmr_lrrp_source[ctx->slot]);
        base = mnis_str;
    }
    // The service handlers overwrite or append to the slot string at will, so the IP ID is
    // attached here, at emission time, and every MNIS notice carries it: the event log is what
    // offline per-radio loss analysis reads (issue #342), and stderr was its only home before.
    char notice[256];
    DSD_SNPRINTF(notice, sizeof(notice), "%s", base);
    size_t notice_len = strlen(notice);
    while (notice_len > 0U && notice[notice_len - 1U] == ' ') {
        notice[--notice_len] = '\0';
    }
    DSD_SNPRINTF(notice + notice_len, sizeof(notice) - notice_len, " IP ID: %04X;", mnis_ip_id);
    // An anonymous report's notice names no radio either: its row, -J line and frame-log line carry the position only.
    const uint64_t obs_source = anonymous ? 0U : (uint64_t)ctx->state->dmr_lrrp_source[ctx->slot];
    const uint64_t obs_target = anonymous ? 0U : (uint64_t)ctx->state->dmr_lrrp_target[ctx->slot];
    const dsd_call_observation observation =
        dsd_call_observation_data(ctx->state->lastsynctype, ctx->slot, obs_source, obs_target);
    (void)dsd_event_emit_data_notice_classified(ctx->opts, ctx->state, ctx->slot, &observation,
                                                dmr_block_type1_mnis_event_category(mnis_type), notice);
    // The terminal's slot line prints the slot string beside the label of the radio its call names: an anonymous
    // position stays off it, in its notice alone.
    if (anonymous) {
        ctx->state->dmr_lrrp_gps[ctx->slot][0] = '\0';
    }
}

static void
dmr_block_type1_handle_mnis(dmr_block_assembler_ctx* ctx) {
    // The payload starts at octet 7 of the stored proprietary header and runs to the pad octets, within the span the
    // packet CRC32 covered: Motorola's compressed data leaves the octet before the CRC32 out of it, so that octet is
    // never payload (dmr_block_type1_checked_len()). The whole checked payload goes to the decoders; only the console
    // echo of a LOCN report's text is bounded.
    const uint16_t len = dmr_block_type1_checked_len(ctx, 7U, ctx->state->data_block_poc[ctx->slot]);
    uint32_t msrc = ctx->state->dmr_lrrp_source[ctx->slot];
    uint32_t mdst = ctx->state->dmr_lrrp_target[ctx->slot];
    uint8_t mnis_type = ctx->state->dmr_pdu_sf[ctx->slot][4];
    uint16_t mnis_ip_id;

    DSD_FPRINTF(stderr, "\n SRC(MNIS): %08d; ", msrc);
    DSD_FPRINTF(stderr, "\n DST(MNIS): %08d; ", mdst);
    dmr_block_type1_print_mnis_type(mnis_type);
    // Octets 5-6: IPv4 Identification of the tunneled datagram. Motorola does not publish this
    // header, but the ETSI-standard compressed UDP/IPv4 header sends exactly this field verbatim
    // because a decompressor cannot regenerate it (TS 102 361-3 5.6/7.2.3), independent MOTOTRBO
    // decoders rebuild valid datagrams reading these octets as the IP ID, and live captures show
    // the per-host once-per-datagram counter an IP stack puts there, shared by LRRP and ARS.
    mnis_ip_id = (ctx->state->dmr_pdu_sf[ctx->slot][5] << 8) | ctx->state->dmr_pdu_sf[ctx->slot][6];
    DSD_FPRINTF(stderr, " IP ID: %04X", mnis_ip_id);
    DSD_SNPRINTF(ctx->state->dmr_lrrp_gps[ctx->slot], sizeof(ctx->state->dmr_lrrp_gps[ctx->slot]),
                 "MNIS SRC: %d; DST: %d; ", msrc, mdst);
    dmr_block_type1_handle_mnis_payload(ctx, len, mnis_type, msrc, mdst, mnis_ip_id);
}

static void
dmr_block_type1_handle_unknown_pdu(dmr_block_assembler_ctx* ctx, const char* reason) {
    char unk_str[200];
    int safe_slot = (ctx->slot == 0 || ctx->slot == 1) ? ctx->slot : 0;
    unsigned long long source = 0;
    unsigned long long target = 0;
    if (ctx->slot == 0 || ctx->slot == 1) {
        source = ctx->state->dmr_lrrp_source[safe_slot];
        target = ctx->state->dmr_lrrp_target[safe_slot];
    }
    DSD_MEMSET(unk_str, 0, sizeof(unk_str));
    DSD_SNPRINTF(unk_str, sizeof(unk_str), "DATA TGT: %lld; SRC: %lld; %s", target, source, reason);
    const dsd_call_observation observation =
        dsd_call_observation_data(ctx->state->lastsynctype, (uint8_t)safe_slot, source, target);
    (void)dsd_event_emit_data_notice(ctx->opts, ctx->state, (uint8_t)safe_slot, &observation, unk_str);
}

/* The retry flags of a SACK's C_RDATA (TS 102 361-1 clause 8.2.2.3): figure 8.17 numbers them LSB first within each
   octet, one per DBSN; a cleared flag asks for that block again, and flags past the packet's last block are set. The
   SAP in the response header names the service being acknowledged, not the format of these blocks, so they never
   reach the SAP payload decoders (#450). */
static void
dmr_block_type1_publish_response(dmr_block_assembler_ctx* ctx, const uint8_t* flag_octets, unsigned flags) {
    char text[1024];
    unsigned long long source = ctx->state->dmr_lrrp_source[ctx->slot];
    unsigned long long target = ctx->state->dmr_lrrp_target[ctx->slot];
    DSD_SNPRINTF(text, sizeof(text), "Response Packet Data; TGT: %llu; SRC: %llu; ", target, source);
    unsigned retries = 0;
    for (unsigned n = 0; n < flags; n++) {
        if (((flag_octets[n / 8U] >> (n % 8U)) & 1U) != 0U) {
            continue;
        }
        char item[16];
        DSD_SNPRINTF(item, sizeof(item), "%s%u", (retries == 0) ? "Retry DBSN: " : ", ", n);
        dsd_append(text, sizeof(text), item);
        retries++;
    }
    dsd_append(text, sizeof(text), (retries == 0) ? "No Retry Requested;" : ";");
    DSD_FPRINTF(stderr, "\n %s", text);
    const dsd_call_observation observation =
        dsd_call_observation_data(ctx->state->lastsynctype, ctx->slot, source, target);
    (void)dsd_event_emit_data_notice_classified(ctx->opts, ctx->state, ctx->slot, &observation,
                                                DSD_EVENT_CATEGORY_CONTROL, text);
}

/* A SACK's C_RDATA (TS 102 361-1 table 9.14): each 12-octet block is a PDU of its own, 64 retry flags and the 32-bit
   CRC over them, so each is checked by itself and only the flag octets are joined. One PDU carries 64 flags, two carry
   127 (TS 102 361-1 8.2.2.3). A proprietary header the response admitted stored nothing here
   (dmr_dheader_ext_admit()). */
static void
dmr_block_type1_handle_response(dmr_block_assembler_ctx* ctx) {
    enum { RDATA_PDU_OCTETS = 12, RDATA_FLAG_OCTETS = 8, RDATA_MAX_PDUS = 2 };

    const uint8_t* pdu = ctx->state->dmr_pdu_sf[ctx->slot];
    const uint16_t received = dmr_block_type1_received_octets(ctx);
    const unsigned pdus = (unsigned)received / RDATA_PDU_OCTETS;
    uint8_t flag_octets[RDATA_FLAG_OCTETS * RDATA_MAX_PDUS];
    DSD_MEMSET(flag_octets, 0xFF, sizeof(flag_octets));
    ctx->crc_correct = (uint32_t)(pdus >= 1U && pdus <= RDATA_MAX_PDUS && received % RDATA_PDU_OCTETS == 0U);
    for (unsigned p = 0; p < pdus && p < RDATA_MAX_PDUS; p++) {
        const uint8_t* rdata = pdu + (size_t)p * RDATA_PDU_OCTETS;
        dmr_block_type1_pack_crc_bits(rdata, RDATA_FLAG_OCTETS, ctx->dmr_pdu_sf_bits);
        ctx->crc_computed = ComputeCrc32Bit(ctx->dmr_pdu_sf_bits, RDATA_FLAG_OCTETS * 8U);
        ctx->crc_extracted =
            dmr_block_type1_extract_crc32(ctx->state, ctx->slot, (uint16_t)((p + 1U) * (unsigned)RDATA_PDU_OCTETS));
        if (ctx->crc_computed != ctx->crc_extracted) {
            DSD_FPRINTF(stderr, "\n %sC_RDATA %u CRC32 ERR", dmr_air_slot_prefix(ctx->state, ctx->slot), p + 1U);
            ctx->crc_correct = 0;
        }
        DSD_MEMCPY(flag_octets + (size_t)p * RDATA_FLAG_OCTETS, rdata, RDATA_FLAG_OCTETS);
    }
    const uint8_t crc_invalid =
        (uint8_t)((ctx->crc_correct ? 0U : DSD_CRC_FAILED) | ctx->state->data_header_crc_invalid[ctx->slot]);
    if (crc_invalid != 0U && ctx->opts->aggressive_framesync != 0 && !ctx->opts->dmr_crc_relaxed_default) {
        return;
    }
    unsigned flags = (pdus > RDATA_MAX_PDUS ? RDATA_MAX_PDUS : pdus) * RDATA_FLAG_OCTETS * 8U;
    if (flags > 127U) {
        flags = 127U;
    }
    const uint8_t saved_crc_invalid = ctx->state->event_crc_invalid[ctx->slot];
    ctx->state->event_crc_invalid[ctx->slot] |= crc_invalid;
    dmr_block_type1_publish_response(ctx, flag_octets, flags);
    ctx->state->event_crc_invalid[ctx->slot] = saved_crc_invalid;
}

static void
dmr_block_type1_handle_sap(dmr_block_assembler_ctx* ctx) {
    if (ctx->slot > 1) {
        dmr_block_type1_handle_unknown_pdu(ctx, "Unknown PDU Format;");
        return;
    }
    // An admitted MNIS header put its octets first in the buffer: the payload is MNIS whatever the SAP. Without one,
    // nothing is (a SAP 1 packet's payload octet 1 being 0x10 proves no MNIS header).
    if (ctx->state->data_p_head[ctx->slot] == 1U) {
        dmr_block_type1_handle_mnis(ctx);
        return;
    }

    uint8_t sap = ctx->state->data_header_sap[ctx->slot];
    // TS 102 361-1 9.3.22: the user data is what the blocks carried less the CRC32 and the pad octets
    // (dmr_block_type1_checked_len()). SAP 3 has no length of its own (TS 102 361-3 table 7.2 derives the UDP
    // length from it).
    const uint16_t len = dmr_block_type1_checked_len(ctx, 0U, ctx->state->data_block_poc[ctx->slot]);

    if (sap == 4) {
        // The header the packet was assembled under, apart from the packet's own checks (the event_crc_invalid scope):
        // only it can corroborate the IPv4 source as the reporting radio (dmr_decode_ip_pdu()).
        const dmr_ip_bound_header header = {
            .source = (uint32_t)ctx->state->dmr_lrrp_source[ctx->slot],
            .checked = (uint8_t)(ctx->state->data_header_crc_invalid[ctx->slot] == 0U),
        };
        (void)dmr_decode_ip_pdu(ctx->opts, ctx->state, len, ctx->state->dmr_pdu_sf[ctx->slot], &header);
    } else if (sap == 10) {
        dmr_sd_pdu_process(ctx->opts, ctx->state, len, ctx->state->dmr_pdu_sf[ctx->slot],
                           (uint8_t)(ctx->crc_correct != 0U));
    } else if (sap == 3) {
        dmr_udp_comp_pdu(ctx->opts, ctx->state, len, ctx->state->dmr_pdu_sf[ctx->slot]);
    } else if (sap == 2) {
        // ETSI TS 102 361-1 table 9.31: SAP 0010 is TCP/IP header compression. TS 102 361-3 clause
        // 7.2 defines a compressed header for UDP/IPv4 only, so there is no layout to decode this
        // with; reading it as the UDP one produced index labels that meant nothing (#450).
        dmr_block_type1_handle_unknown_pdu(ctx, "TCP/IP header compression (SAP 2) not decoded;");
    } else {
        dmr_block_type1_handle_unknown_pdu(ctx, "Unknown PDU Format;");
    }
}

/* The one packet whose LRRP position is admitted although a header of it was RAS-accepted (discussion #980): a Motorola
   MNIS packet opened by a complete header sequence (dsd_state::dmr_mnis_header_seq), whose CRC32 matched over the MNIS
   span by the standard computation, and whose only unverified checks are its headers' own RAS acceptances: the scope it
   was dispatched in (@p outer_scope) held nothing, and a confirmed packet's every block CRC-9 passed (a RAS-accepted or
   failed one keeps it out). A clear sequence needs a packet that was not encrypted (@p enc_check 0). A Basic Privacy
   sequence needs the packet decrypted, by BP (@p decrypted): BP XORs each octet with a two-octet pattern, so each octet
   the payload decoders read is its own CRC32-checked ciphertext octet. The CRC32 checks neither the key nor the
   plaintext: no wrong BP key turns an LRRP report or response into another under the MNIS service octet
   (DMR_EVENT_CRC walks the key table), and for a packet that was something else under its own key only
   dmr_lrrp_checked()'s strict layout keeps a wrong key's output from being read as a report (a decided limit). The
   headers' fields stay unverified, so the position is admitted anonymous. */
static uint8_t
dmr_block_type1_ras_header_exception(const dmr_block_assembler_ctx* ctx, uint8_t crc_invalid, uint8_t outer_scope,
                                     uint8_t enc_check, uint8_t decrypted) {
    const dsd_state* state = ctx->state;
    const uint8_t slot = ctx->slot;
    const uint8_t seq = state->dmr_mnis_header_seq[slot & 1U];
    const uint8_t alg = (slot == 0U) ? state->payload_algid : state->payload_algidR;
    const int clear = seq == DMR_MNIS_SEQ_CLEAR && enc_check == 0U;
    const int bp = seq == DMR_MNIS_SEQ_BP && enc_check == 1U && decrypted == 1U && alg == 0U;
    return (uint8_t)(outer_scope == 0U && (clear || bp) && ctx->crc_correct && ctx->mnis_span
                     && dmr_block_type1_block_crc_flags(state, slot) == 0U
                     && state->data_header_crc_invalid[slot] == DSD_CRC_RAS_UNVERIFIED
                     && crc_invalid == DSD_CRC_RAS_UNVERIFIED);
}

/* The first octet of the document the payload decoders read: an MNIS payload's starts after the MNIS header's seven
   octets, its service fields (octets 4-6) read before it (dmr_block_type1_handle_mnis()); any other SAP's starts at
   the first octet (dmr_block_type1_handle_sap()). */
static uint16_t
dmr_block_type1_document_start(const dmr_block_assembler_ctx* ctx) {
    return (ctx->state->data_p_head[ctx->slot] == 1U) ? 7U : 0U;
}

/* What a zero-MI AES (ECB) packet's checks cover, and how far its payload decoders read (dmr_block_crypto_ecb_cover):
   they read from the keystream start to the end of the checked document (dmr_block_type1_checked_len()), and the
   packet CRC32 covers its span (dmr_block_type1_update_crc()), which for Motorola's compressed MNIS data leaves out the
   octet just before the CRC32. In TS 102 361-1 a confirmed block's CRC-9 covers its data octets, and the last block's
   takes in the message CRC32, so a confirmed packet whose every block CRC-9 passed by the standard computation covers
   every octet its blocks carried as well; an MNIS header's ten octets come before them, inside the CRC32 span. A
   RAS-accepted or failed CRC-9 covers nothing, and an unconfirmed packet has none (dmr_block_type1_block_crc_flags()
   is 0 for it too). */
static void
dmr_block_type1_ecb_cover(const dmr_block_assembler_ctx* ctx, dmr_block_crypto_ecb_cover* cover) {
    const dsd_state* state = ctx->state;
    const uint8_t slot = ctx->slot;
    const uint16_t doc = dmr_block_type1_document_start(ctx);
    cover->read_end = (int)doc + (int)dmr_block_type1_checked_len(ctx, doc, state->data_block_poc[slot]);
    cover->crc32_start = ctx->crc_start;
    cover->crc32_end = ctx->crc_end;
    cover->crc9_start = 0;
    cover->crc9_end = 0;
    if (state->data_conf_data[slot] && dmr_block_type1_block_crc_flags(state, slot) == 0U) {
        cover->crc9_start = (state->data_p_head[slot] == 1U) ? 10 : 0;
        cover->crc9_end = (int)dmr_block_type1_received_octets(ctx);
    }
}

/* Decrypts the packet's payload in place: 1 when it was, 0 when it stays encrypted. An ECB packet decrypts only where
   its checks cover every octet read (dmr_block_type1_ecb_cover()); its cover is worked out for it alone. */
static uint8_t DSD_ATTR_USED
dmr_block_type1_decrypt_pdu(const dmr_block_assembler_ctx* ctx) {
    dmr_block_crypto_ctx crypto;
    const int show_keys = ctx->opts ? ctx->opts->show_keys : 0;

    dmr_block_crypto_load_ctx(ctx->state, ctx->slot, dmr_block_type1_received_octets(ctx), &crypto);
    if (dmr_block_crypto_is_ecb(&crypto)) {
        dmr_block_type1_ecb_cover(ctx, &crypto.ecb);
    }
    dmr_block_crypto_print_info(&crypto, show_keys);
    return dmr_block_crypto_decrypt_payload(ctx->state, ctx->slot, &crypto, show_keys);
}

static void
dmr_block_type1_process_payload(dmr_block_assembler_ctx* ctx) {
    const uint8_t crc_invalid =
        (uint8_t)((ctx->crc_correct ? 0U : DSD_CRC_FAILED) | ctx->state->data_header_crc_invalid[ctx->slot]
                  | dmr_block_type1_block_crc_flags(ctx->state, ctx->slot));
    if (crc_invalid != 0U && ctx->opts->aggressive_framesync != 0 && !ctx->opts->dmr_crc_relaxed_default) {
        return;
    }
    const uint8_t saved_crc_invalid = ctx->state->event_crc_invalid[ctx->slot];
    ctx->state->event_crc_invalid[ctx->slot] |= crc_invalid;
    uint8_t enc_check = dmr_block_type1_encryption_required(ctx);
    uint8_t decrypted_pdu = enc_check ? 0 : 1;

    if (enc_check) {
        decrypted_pdu = dmr_block_type1_decrypt_pdu(ctx);
    }
    // Decided after decryption, which it requires of a BP packet; the CRC32 verdict was taken before it, on what was
    // received.
    ctx->ras_header_exception =
        dmr_block_type1_ras_header_exception(ctx, crc_invalid, saved_crc_invalid, enc_check, decrypted_pdu);
    if (enc_check == 1 && decrypted_pdu == 0) {
        dmr_block_type1_handle_encrypted_notice(ctx);
    } else {
        dmr_block_type1_handle_sap(ctx);
    }
    ctx->state->event_crc_invalid[ctx->slot] = saved_crc_invalid;
}

static void
dmr_block_type1_log_payload(const dmr_block_assembler_ctx* ctx) {
    if (ctx->opts->payload == 1) {
        DSD_FPRINTF(stderr, "%s", KGRN);
        DSD_FPRINTF(stderr, "\n %sMulti Block PDU Message\n  ", dmr_air_slot_prefix(ctx->state, ctx->slot));
        const uint16_t received = dmr_block_type1_received_octets(ctx);
        for (uint16_t i = 0; i < received; i++) {
            if ((i != 0) && (i % 12 == 0)) {
                DSD_FPRINTF(stderr, "\n  ");
            }
            DSD_FPRINTF(stderr, "%02X", ctx->state->dmr_pdu_sf[ctx->slot][i]);
        }
        DSD_FPRINTF(stderr, "%s ", KNRM);
    }
}

static void DSD_ATTR_USED
dmr_block_type1_log_crc_and_payload(const dmr_block_assembler_ctx* ctx) {
    if (!ctx->crc_correct) {
        DSD_FPRINTF(stderr, "%s", KRED);
        DSD_FPRINTF(stderr, "\n %sMulti Block PDU Message CRC32 ERR", dmr_air_slot_prefix(ctx->state, ctx->slot));
        DSD_FPRINTF(stderr, "%s", KNRM);
    }
    dmr_block_type1_log_payload(ctx);
}

/* A packet the decoder holds but that is not a whole message is reported as @p what, under the same CRC gate as a
   decoded one: strict CRC publishes nothing a check failed, -F publishes it marked with @p crc_invalid. It never reaches
   a payload decoder. */
static void
dmr_block_type1_report_partial(dmr_block_assembler_ctx* ctx, uint8_t crc_invalid, const char* what) {
    DSD_FPRINTF(stderr, "%s\n %s%s%s", KYEL, dmr_air_slot_prefix(ctx->state, ctx->slot), what, KNRM);
    if (crc_invalid != 0U && ctx->opts->aggressive_framesync != 0 && !ctx->opts->dmr_crc_relaxed_default) {
        return;
    }
    const uint8_t saved_crc_invalid = ctx->state->event_crc_invalid[ctx->slot];
    ctx->state->event_crc_invalid[ctx->slot] |= crc_invalid;
    dmr_block_type1_handle_unknown_pdu(ctx, what);
    ctx->state->event_crc_invalid[ctx->slot] = saved_crc_invalid;
}

/* TS 102 361-3 5.4.1: a subsequent attempt (F 0) resends the blocks the receiver asked for, one, some or all of them.
   The decoder keeps no earlier attempt to merge them into, and cannot tell a whole resend from a partial one, so it is
   reported with its blocks' CRC9 verdicts, its completeness unknown, and not decoded. Its last block may end in user octets, so no packet CRC32
   is read: the report gives no packet verdict at all. */
static void
dmr_block_type1_report_retry(dmr_block_assembler_ctx* ctx) {
    const uint8_t blocks = dmr_block_type1_block_crc_flags(ctx->state, ctx->slot);
    const char* verdict = "OK";
    if ((blocks & DSD_CRC_FAILED) != 0U) {
        verdict = "ERR";
    } else if (blocks != 0U) {
        verdict = "RAS";
    }
    char what[96];
    DSD_SNPRINTF(what, sizeof what, "Confirmed Data Retry (F 0); Block CRC9 %s; completeness unknown; not decoded;",
                 verdict);
    dmr_block_type1_report_partial(ctx, (uint8_t)(ctx->state->data_header_crc_invalid[ctx->slot] | blocks), what);
    dmr_block_type1_log_payload(ctx);
}

/* TS 102 361-1 9.3.25: a packet whose FSN is not the single-fragment value is one fragment of a longer message. Its own
   packet CRC32 is checked and reported, but one fragment is no whole message for a payload decoder. */
static void
dmr_block_type1_report_fragment(dmr_block_assembler_ctx* ctx) {
    const uint8_t crc_invalid =
        (uint8_t)((ctx->crc_correct ? 0U : DSD_CRC_FAILED) | ctx->state->data_header_crc_invalid[ctx->slot]
                  | dmr_block_type1_block_crc_flags(ctx->state, ctx->slot));
    char what[96];
    DSD_SNPRINTF(what, sizeof what, "Fragment (FSN %u); one fragment of a longer message, not decoded;",
                 (unsigned)ctx->state->data_header_fsn[ctx->slot]);
    dmr_block_type1_report_partial(ctx, crc_invalid, what);
    dmr_block_type1_log_crc_and_payload(ctx);
}

static void
dmr_block_type1_clear_header_state(dmr_block_assembler_ctx* ctx) {
    ctx->state->data_header_format[ctx->slot] = 7;
    ctx->state->data_header_sap[ctx->slot] = 0;
    ctx->state->data_header_valid[ctx->slot] = 0;
    ctx->state->data_header_crc_invalid[ctx->slot] = 0;
    ctx->state->dmr_mnis_header_seq[ctx->slot & 1U] = 0;
    ctx->state->data_conf_data[ctx->slot] = 0;
    ctx->state->data_block_poc[ctx->slot] = 0;
    ctx->state->data_header_dd_format[ctx->slot] = 0;
    ctx->state->data_header_bit_padding[ctx->slot] = 0;
    ctx->state->data_byte_ctr[ctx->slot] = 0;
    ctx->state->data_ks_start[ctx->slot] = 0;
    ctx->state->data_block_type[ctx->slot] = 0;
    ctx->state->data_ext_count[ctx->slot] = 0;
    ctx->state->data_ext_kinds[ctx->slot] = 0;
    ctx->state->data_ext_pending[ctx->slot] = 0;
}

static void
dmr_block_assembler_handle_type1(dmr_block_assembler_ctx* ctx) {
    uint16_t ctr = 0;
    // A data block before the MNIS extension ends the MNIS header sequence (dmr_dheader_note_mnis_seq()); a block of an
    // armed packet got here only as the slot's next burst after the packet's last (dmr_block_joins_packet()).
    const uint8_t mnis_seq = ctx->state->dmr_mnis_header_seq[ctx->slot & 1U];
    if (mnis_seq != DMR_MNIS_SEQ_NONE) {
        const int keeps = dmr_mnis_seq_complete(mnis_seq) && ctx->state->data_header_valid[ctx->slot] == 1U;
        dmr_mnis_seq_set(ctx->state, ctx->slot, keeps ? mnis_seq : DMR_MNIS_SEQ_NONE);
    }
    dmr_block_type1_append_bytes(ctx, &ctr);
    if (!dmr_block_type1_complete(ctx)) {
        return;
    }
    // A response (DPF 1) is routed by its first header before any vendor payload handling: no decryption, no SAP.
    if (ctx->state->data_header_format[ctx->slot] == 1U) {
        dmr_block_type1_handle_response(ctx);
        dmr_block_type1_log_crc_and_payload(ctx);
    } else if (ctx->state->data_retry[ctx->slot]) {
        dmr_block_type1_report_retry(ctx);
    } else {
        dmr_block_type1_update_crc(ctx, ctr);
        if (ctx->state->data_fragment[ctx->slot]) {
            dmr_block_type1_report_fragment(ctx);
        } else {
            dmr_block_type1_process_payload(ctx);
            dmr_block_type1_log_crc_and_payload(ctx);
        }
    }
    dmr_block_type1_clear_header_state(ctx);
}

static uint32_t
dmr_block_extract_crc16(const uint8_t bits[], int total_bits) {
    uint32_t extracted = 0;
    for (int i = 0; i < 16; i++) {
        extracted = (extracted << 1) | (uint32_t)(bits[(total_bits - 16) + i] & 1);
    }
    return extracted;
}

static void
dmr_block_type2_set_lb_pf(dmr_block_assembler_ctx* ctx) {
    ctx->lb = ctx->block_bytes[0] >> 7;
    ctx->pf = (ctx->block_bytes[0] >> 6) & 1;
    if (!ctx->is_udt) {
        return;
    }

    ctx->pf = 0;
    if (ctx->state->udt_uab_reserved[ctx->slot]) {
        uint8_t mbc_block_bits[12 * 8 * 6];
        int msg_bytes = (1 + ctx->blockcounter) * ctx->block_len;
        int mbits = (int)(ctx->blockcounter * 96);
        ctx->lb = 0;
        if (mbits < 16) {
            return;
        }
        // blockcounter is a received count; mbc_block_bits only holds six blocks. Bound the
        // copy locally. The tail stays zeroed, so well-formed PDUs are unchanged.
        const int mbits_cap = (int)sizeof(mbc_block_bits);
        if (mbits > mbits_cap) {
            mbits = mbits_cap;
        }

        DSD_MEMSET(ctx->dmr_pdu_sf_bits, 0, sizeof(ctx->dmr_pdu_sf_bits));
        DSD_UNPACK_ARRAY_TO_BITS(ctx->state->dmr_pdu_sf[ctx->slot], ctx->dmr_pdu_sf_bits, msg_bytes);
        ctx->crc_extracted = dmr_block_extract_crc16(ctx->dmr_pdu_sf_bits, 96 * (1 + ctx->blockcounter));
        DSD_MEMSET(mbc_block_bits, 0, sizeof(mbc_block_bits));
        for (int i = 0; i < mbits; i++) {
            mbc_block_bits[i] = ctx->dmr_pdu_sf_bits[i + 96];
        }
        ctx->crc_computed = dsd_crc_ccitt16_bits(mbc_block_bits, (size_t)(mbits - 16));
        if (ctx->crc_computed == ctx->crc_extracted) {
            ctx->lb = 1;
            ctx->blocks = ctx->blockcounter;
        }
    } else {
        ctx->lb = 0;
        if (ctx->blocks == ctx->blockcounter) {
            ctx->lb = 1;
        }
    }
}

/* An MBC is a header and one to three continuations (TS 102 361-1 §7.4.0), counted as received (a header whose last
   block bit is set ends with none); a UDT has its own bound. Any other count is refused, and its assembly ends: a
   continuation after it joins nothing. */
static uint8_t DSD_ATTR_USED
dmr_block_type2_length_ok(dmr_block_assembler_ctx* ctx) {
    if (ctx->is_udt || (ctx->blockcounter >= 1 && ctx->blockcounter <= 3)) {
        return 1;
    }

    DSD_FPRINTF(stderr, "%s", KRED);
    DSD_FPRINTF(stderr, "\n Slot %d - MBC aggregate length out of bounds: %d", ctx->slot + 1, ctx->blockcounter);
    DSD_FPRINTF(stderr, "%s", KNRM);
    ctx->state->data_block_crc_valid[ctx->slot][0] = 0;
    ctx->state->dmr_mbc_armed[ctx->slot] = 0;
    return 0;
}

static void
dmr_block_type2_unpack_bits(dmr_block_assembler_ctx* ctx) {
    int total_bytes = (1 + ctx->blocks) * ctx->block_len;
    if (total_bytes > 12 * 5) {
        total_bytes = 12 * 5;
    }

    DSD_MEMSET(ctx->dmr_pdu_sf_bits, 0, sizeof(ctx->dmr_pdu_sf_bits));
    DSD_UNPACK_ARRAY_TO_BITS(ctx->state->dmr_pdu_sf[ctx->slot], ctx->dmr_pdu_sf_bits, total_bytes);
    if (ctx->is_udt) {
        ctx->pf = ctx->dmr_pdu_sf_bits[73];
    }
}

static void DSD_ATTR_USED
dmr_block_type2_update_crc(dmr_block_assembler_ctx* ctx) {
    uint8_t mbc_block_bits[12 * 8 * 6];
    // mbc_block_bits is sized for six blocks. ctx->blocks comes from the received data
    // header and init_ctx only caps it at 127, so a malformed UDT header would drive the
    // copy below - and the CRC read after it - well past the buffer. Bound both locally.
    const int cap = (int)sizeof(mbc_block_bits);
    // Every block after the header, and no more: the last block's CRC covers them all (TS 102 361-1 §7.4.0).
    int limit = 12 * 8 * ctx->blocks;
    if (limit > cap) {
        limit = cap;
    }

    ctx->mbc_crc_good[0] = ctx->state->data_block_crc_valid[ctx->slot][0];
    ctx->crc_extracted = dmr_block_extract_crc16(ctx->dmr_pdu_sf_bits, 96 * (1 + ctx->blocks));
    DSD_MEMSET(mbc_block_bits, 0, sizeof(mbc_block_bits));
    for (int i = 0; i < limit; i++) {
        mbc_block_bits[i] = ctx->dmr_pdu_sf_bits[i + 96];
    }

    // The tail past `limit` is zeroed, so clamping at the buffer rather than at `limit`
    // keeps well-formed PDUs (blocks <= 6) bit-identical to before.
    size_t crc_bits = (size_t)ctx->blocks * 96U;
    crc_bits = (crc_bits > 16U) ? (crc_bits - 16U) : 0U;
    if (crc_bits > sizeof(mbc_block_bits)) {
        crc_bits = sizeof(mbc_block_bits);
    }
    ctx->crc_computed = dsd_crc_ccitt16_bits(mbc_block_bits, crc_bits);
    if (ctx->crc_computed == ctx->crc_extracted) {
        ctx->mbc_crc_good[1] = 1;
    }

    ctx->crc_correct = 0;
    ctx->irrecoverable_errors = 1;
    if (ctx->mbc_crc_good[0] == 1 && ctx->mbc_crc_good[1] == 1) {
        ctx->crc_correct = 1;
        ctx->irrecoverable_errors = 0;
    } else {
        DSD_FPRINTF(stderr, "%s", KRED);
        if (!ctx->mbc_crc_good[0]) {
            DSD_FPRINTF(stderr, "\n Slot %d - MBC/UDT Header CRC16 ERR", ctx->slot + 1);
        }
        if (!ctx->mbc_crc_good[1]) {
            DSD_FPRINTF(stderr, "\n Slot %d - Multi Block Control Message CRC16 ERR", ctx->slot + 1);
            DSD_FPRINTF(stderr, " %X - %X", ctx->crc_extracted, ctx->crc_computed);
        }
        DSD_FPRINTF(stderr, "%s", KNRM);
    }
}

// DSD_CRC_* bits for an assembled MBC/UDT: the continuation's CRC16, plus the header's own provenance when its CRC
// did not check (a RAS-accepted header stays RAS rather than turning into a failure here).
static uint8_t
dmr_block_type2_crc_flags(const dmr_block_assembler_ctx* ctx) {
    uint8_t flags = ctx->mbc_crc_good[1] ? 0U : DSD_CRC_FAILED;
    if (!ctx->mbc_crc_good[0]) {
        const uint8_t header = ctx->state->data_header_crc_invalid[ctx->slot];
        flags |= header != 0U ? header : DSD_CRC_FAILED;
    }
    return flags;
}

static void
dmr_block_type2_dispatch(dmr_block_assembler_ctx* ctx) {
    const uint8_t crc_flags = dmr_block_type2_crc_flags(ctx);
    if (!ctx->is_udt && !ctx->pf) {
        // A RAS-accepted MBC header may still be followed by a checked continuation. Keep
        // that existing decode path without promoting its stored header CRC to a match.
        const uint32_t accepted = ctx->crc_correct
                                  || (ctx->opts->aggressive_framesync == 0 && ctx->mbc_crc_good[1]
                                      && ctx->state->data_header_valid[ctx->slot]);
        // The header and its first continuation, so the PDU's handlers can tell what it was assembled from.
        const uint8_t* const sf = ctx->state->dmr_pdu_sf[ctx->slot];
        const dmr_cspdu_shape shape = {
            .is_mbc = 1U,
            .continuations = ctx->blockcounter,
            .header_csbko = (uint8_t)(sf[0] & 0x3FU),
            .cont_csbko = (uint8_t)(sf[ctx->block_len] & 0x3FU),
            .cont_lb = (uint8_t)(sf[ctx->block_len] >> 7),
            .proves_content = (uint8_t)(accepted && ctx->state->dmr_mbc_header_proven[ctx->slot]),
        };
        const uint8_t saved_crc_invalid = ctx->state->event_crc_invalid[ctx->slot];
        ctx->state->event_crc_invalid[ctx->slot] |= crc_flags;
        dmr_cspdu_ex(ctx->opts, ctx->state, ctx->dmr_pdu_sf_bits, ctx->state->dmr_pdu_sf[ctx->slot], accepted,
                     accepted ? 0U : ctx->irrecoverable_errors, &shape);
        ctx->state->event_crc_invalid[ctx->slot] = saved_crc_invalid;
    }
    if (ctx->is_udt && !ctx->pf) {
        dmr_udt_decoder(ctx->opts, ctx->state, ctx->state->dmr_pdu_sf[ctx->slot], crc_flags);
    }
}

static void DSD_ATTR_USED
dmr_block_type2_log_payload(dmr_block_assembler_ctx* ctx) {
    if (ctx->opts->payload != 1) {
        return;
    }

    DSD_FPRINTF(stderr, "%s", KGRN);
    DSD_FPRINTF(stderr, "\n Slot %d - Multi Block Control Message\n  ", ctx->slot + 1);
    for (int i = 0; i < ((ctx->blocks + 1) * ctx->block_len); i++) {
        DSD_FPRINTF(stderr, "%02X", ctx->state->dmr_pdu_sf[ctx->slot][i]);
        if (i == 11 || i == 23 || i == 35 || i == 47 || i == 59 || i == 71 || i == 83 || i == 95) {
            DSD_FPRINTF(stderr, "\n  ");
        }
    }
    DSD_FPRINTF(stderr, "%s", KRED);
    if (ctx->mbc_crc_good[0] == 0) {
        DSD_FPRINTF(stderr, "MBC/UDT Header CRC ERR ");
    }
    if (ctx->mbc_crc_good[1] == 0) {
        DSD_FPRINTF(stderr, "MBC/UDT Blocks CRC ERR ");
    }
    if (ctx->pf) {
        DSD_FPRINTF(stderr, "MBC/UDT Header/Blocks Protected ");
    }
    DSD_FPRINTF(stderr, "%s ", KNRM);
}

static uint8_t
dmr_block_assembler_handle_type2(dmr_block_assembler_ctx* ctx) {
    if (ctx->state->data_block_counter[ctx->slot] > 4) {
        ctx->state->data_block_counter[ctx->slot] = 4;
    }
    // ctx->blockcounter was captured in init_ctx, before the clamp above, and it scales the
    // store offset. A received counter of up to 255 blocks would walk past the superframe
    // row, so bound the store here rather than trusting the clamp to have covered it.
    const size_t row_cap = sizeof(ctx->state->dmr_pdu_sf[ctx->slot]);
    const size_t base = (size_t)ctx->blockcounter * (size_t)ctx->block_len;
    for (int i = 0; i < ctx->block_len && (base + (size_t)i) < row_cap; i++) {
        ctx->state->dmr_pdu_sf[ctx->slot][base + (size_t)i] = ctx->block_bytes[i];
    }

    dmr_block_type2_set_lb_pf(ctx);
    if (ctx->lb != 1 || ctx->state->data_header_valid[ctx->slot] != 1) {
        return 1;
    }
    if (!dmr_block_type2_length_ok(ctx)) {
        return 0;
    }

    dmr_block_type2_unpack_bits(ctx);
    dmr_block_type2_update_crc(ctx);
    dmr_block_type2_dispatch(ctx);
    dmr_block_type2_log_payload(ctx);
    return 1;
}

static void
dmr_block_assembler_reset_type1(dmr_block_assembler_ctx* ctx) {
    dmr_data_packet_drop(ctx->state, ctx->slot);
}

static void
dmr_block_assembler_reset_type2(dmr_block_assembler_ctx* ctx) {
    dmr_clear_superframe_slot(ctx->state, ctx->slot);
    ctx->state->data_block_crc_valid[ctx->slot][0] = 0;
    ctx->state->data_block_counter[ctx->slot] = 1;
    ctx->state->data_header_format[ctx->slot] = 7;
    ctx->state->data_header_sap[ctx->slot] = 0;
    ctx->state->data_header_valid[ctx->slot] = 0;
    ctx->state->data_header_crc_invalid[ctx->slot] = 0;
    ctx->state->dmr_mnis_header_seq[ctx->slot & 1U] = 0;
    ctx->state->data_conf_data[ctx->slot] = 0;
    ctx->state->data_p_head[ctx->slot] = 0;
    ctx->state->data_header_dd_format[ctx->slot] = 0;
    ctx->state->data_header_bit_padding[ctx->slot] = 0;
    ctx->state->udt_uab_reserved[ctx->slot] = 0;
    ctx->state->data_block_type[ctx->slot] = 0;
    ctx->state->data_ext_count[ctx->slot] = 0;
    ctx->state->data_ext_kinds[ctx->slot] = 0;
    ctx->state->data_ext_pending[ctx->slot] = 0;
    ctx->state->dmr_mbc_armed[ctx->slot] = 0;
}

static void
dmr_block_assembler_finalize(dmr_block_assembler_ctx* ctx) {
    if (ctx->type == 1 && ctx->state->data_block_counter[ctx->slot] == ctx->state->data_header_blocks[ctx->slot]) {
        dmr_block_assembler_reset_type1(ctx);
    } else if (ctx->type == 2 && ctx->lb == 1) {
        dmr_block_assembler_reset_type2(ctx);
    } else {
        ctx->state->data_block_counter[ctx->slot]++;
    }
}

static void
dmr_block_mbc_arm(dsd_state* state, uint8_t slot) {
    state->dmr_mbc_armed[slot] = 1;
    state->dmr_mbc_clock[slot] = state->symbol_clock;
    state->dmr_mbc_epoch[slot] = state->symbol_clock_epoch;
    state->dmr_mbc_carrier[slot] = state->carrier_seq;
}

/* 1 when the slot is armed and this burst is the slot's next one after the MBC's last block, on the same carrier and
   symbol timeline. */
static int
dmr_block_mbc_is_next_burst(const dsd_state* state, uint8_t slot) {
    return state->dmr_mbc_armed[slot]
           && dmr_block_is_slot_next_burst(state, state->dmr_mbc_clock[slot], state->dmr_mbc_epoch[slot],
                                           state->dmr_mbc_carrier[slot]);
}

/* An MBC is consecutive bursts on one slot of one carrier (TS 102 361-1 §7.4.0): its header (data type 4) arms the
   slot, and a continuation (data type 5) joins it only while armed and only as the slot's next burst after the MBC's
   last block. The burst handler disarms the slot on any other burst there, as do the voice readers, a sync loss and a
   retune (dmr_reset_blocks()); a burst the decoder never saw is caught by its position. Returns 0 for a continuation
   that joins nothing, which is dropped and ends the assembly. */
static int
dmr_block_mbc_continuity(dsd_state* state, uint8_t slot, uint8_t databurst) {
    if (databurst == 0x04) {
        dmr_block_mbc_arm(state, slot);
        return 1;
    }
    if (databurst != 0x05) {
        return 1;
    }
    if (dmr_block_mbc_is_next_burst(state, slot)) {
        dmr_block_mbc_arm(state, slot);
        return 1;
    }
    DSD_FPRINTF(stderr, "\n Slot %d - MBC continuation not the next burst after its header on this slot; dropped;",
                slot + 1);
    state->dmr_mbc_armed[slot] = 0;
    return 0;
}

/* One data type per packet (TS 102 361-3 5.3.1, 5.4.1: "the Data Type of all data blocks shall be the same"): the
   packet's first block sets it, and a UDT (TS 102 361-1 8.2.2.5) or a confirmed response's C_RDATA (TS 102 361-3
   5.4.1.3) is rate 1/2 from its first block. A block of another data type is another transmission's (its own header
   missed): 0, and the packet ends there before the block can reach its buffer. */
static int
dmr_block_data_type_fits(const dsd_state* state, uint8_t slot, uint8_t databurst) {
    // Only a data block's data type (rate 1/2, 3/4 or 1) is one; any other code joins no packet.
    if (databurst != 0x07U && databurst != 0x08U && databurst != 0x0AU) {
        return 0;
    }
    uint8_t want = state->data_block_type[slot];
    if (state->data_header_format[slot] == 0U || state->data_header_format[slot] == 1U) {
        want = 0x07U;
    }
    return want == 0U || databurst == want;
}

/* dmr_block_data_type_fits(), and a packet's first block sets its data type. */
static int
dmr_block_data_type_joins(dsd_state* state, uint8_t slot, uint8_t databurst) {
    if (!dmr_block_data_type_fits(state, slot, databurst)) {
        return 0;
    }
    if (state->data_block_type[slot] == 0U && state->data_header_format[slot] != 0U
        && state->data_header_format[slot] != 1U) {
        state->data_block_type[slot] = databurst;
    }
    return 1;
}

int
dmr_confirmed_packet_armed(const dsd_state* state, uint8_t slot, uint8_t databurst) {
    const uint8_t lane = slot & 1U;
    // A block the packet would refuse (dmr_block_joins_packet(): another reception, not the slot's next burst, a block
    // before an announced proprietary header, another data type) has no position in it, whatever its DBSN says: the
    // assembler drops the packet for it, and nothing here may reset the slot first.
    return state->data_header_valid[lane] == 1U && state->data_conf_data[lane] == 1U
           && state->data_dbsn_have[lane] != 0U && dmr_data_header_binds(state, lane)
           && dmr_data_packet_continuity_refusal(state, lane) == NULL && state->data_ext_pending[lane] == 0U
           && dmr_block_data_type_fits(state, lane, databurst);
}

/* Whether a data block (type 1) or a UDT block may join the packet armed on its lane; 0 drops the packet, the block with
   it. */
static int
dmr_block_joins_packet(dmr_block_assembler_ctx* ctx, uint8_t databurst) {
    dsd_state* state = ctx->state;
    if (state->data_header_valid[ctx->slot] != 1) {
        return 1;
    }
    if (!dmr_data_header_binds(state, ctx->slot)) {
        // A block from another slot, sender or reception than the header that armed the lane is not this packet's:
        // the packet is dropped, and the block with it (its own header was missed).
        DSD_FPRINTF(stderr, "\n Slot %d - Data block not from its header's slot or reception; packet dropped;",
                    ctx->slot + 1);
        return 0;
    }
    const char* discontinuity = dmr_data_packet_continuity_refusal(state, ctx->slot);
    if (discontinuity != NULL) {
        // A burst between the packet's last and this one (decoded or missed, on the slot), or another system's burst:
        // this block is another transmission's, or the packet lost one.
        DSD_FPRINTF(stderr, "\n Slot %d - Data block %s; packet dropped;", ctx->slot + 1, discontinuity);
        return 0;
    }
    if (state->data_ext_pending[ctx->slot]) {
        // TS 102 361-1 8.2.1.4: the header announced a proprietary second header, and a block came first.
        DSD_FPRINTF(stderr,
                    "\n Slot %d - Data block before the proprietary header its header announced; packet dropped;",
                    ctx->slot + 1);
        return 0;
    }
    if (!dmr_block_data_type_joins(state, ctx->slot, databurst)) {
        DSD_FPRINTF(stderr, "\n Slot %d - Data block of data type %X in a packet of data type %X; packet dropped;",
                    ctx->slot + 1, databurst,
                    state->data_header_format[ctx->slot] <= 1U ? 0x07U : state->data_block_type[ctx->slot]);
        return 0;
    }
    dmr_data_packet_stamp(state, ctx->slot);
    return 1;
}

void
dmr_block_assembler(dsd_opts* opts, dsd_state* state, uint8_t block_bytes[], uint8_t block_len, uint8_t databurst,
                    uint8_t type) {
    dmr_block_assembler_ctx ctx;

    dmr_block_assembler_init_ctx(&ctx, opts, state, block_bytes, block_len, type);
    if (ctx.type == 2 && !ctx.is_udt && !dmr_block_mbc_continuity(state, ctx.slot, databurst)) {
        return;
    }
    if ((ctx.type == 1 || ctx.is_udt) && !dmr_block_joins_packet(&ctx, databurst)) {
        dmr_block_assembler_reset_type1(&ctx);
        return;
    }
    if (ctx.type == 1) {
        dmr_block_assembler_handle_type1(&ctx);
    } else if (ctx.type == 2) {
        if (!dmr_block_assembler_handle_type2(&ctx)) {
            dmr_block_assembler_reset_type2(&ctx); // a rejected MBC disarms the assembly
            return;
        }
    }
    dmr_block_assembler_finalize(&ctx);
}

/* A UDT header (TS 102 361-4 6.5.0) is its packet's first block: dmr_dheader_handle_udt() stores it at block 0 here. It
   is the packet's start, not a block that joins one, so neither the data type nor the position check applies. */
static void
dmr_block_assembler_start_udt(dsd_opts* opts, dsd_state* state, uint8_t dheader[]) {
    dmr_block_assembler_ctx ctx;
    dmr_block_assembler_init_ctx(&ctx, opts, state, dheader, 12, 3);
    (void)dmr_block_assembler_handle_type2(&ctx);
    dmr_block_assembler_finalize(&ctx);
}

//failsafe to clear old data header, block info, cach, in case of tact/emb/slottype failures
//or tuning away and we can no longer verify accurate data block reporting
void
dmr_reset_blocks(dsd_opts* opts, dsd_state* state) {
    UNUSED(opts);
    dmr_slot_reset_blocks(state, 0U);
    dmr_slot_reset_blocks(state, 1U);
    dmr_cach_assembler_reset(state);
    DSD_MEMSET(state->cap_plus_csbk_bits, 0, sizeof(state->cap_plus_csbk_bits));
    DSD_MEMSET(state->cap_plus_block_num, 0, sizeof(state->cap_plus_block_num));
    DSD_MEMSET(state->cap_plus_csbk_crc_invalid, 0, sizeof(state->cap_plus_csbk_crc_invalid));
    //resetting the call string here causes random blink on ncurses terminal (cap+)
}

// Safe append helper for bounded concatenation
static inline void
dsd_append(char* dst, size_t dstsz, const char* src) {
    if (!dst || !src || dstsz == 0) {
        return;
    }
    size_t len = strlen(dst);
    if (len >= dstsz) {
        return;
    }
    DSD_SNPRINTF(dst + len, dstsz - len, "%s", src);
}
