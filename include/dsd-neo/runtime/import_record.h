// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The record beside an imported file, "<file>.rr": what the file is, where it came from, and how to use it.
 *
 * It is the text that dsd_rr_provenance_write() has always written for a generated RadioReference file, one "key =
 * value" in a line, with a few keys more that a file of any kind can have. A record that needs none of those, and
 * whose list of site ids was not left out, has the same text, byte for byte. Only on Windows the files differ:
 * dsd_rr_provenance_write() ends its lines with CR LF there, and this text always has LF. Both readers take both, and
 * dsd_rr_provenance_read(), so an older program too, reads what it knows of a record that has more.
 *
 *     kind               group, chan, iden (P25 band plan), src (radio IDs), keysDec, keysHex, vertex (Vertex
 *                        keystreams), tgkeys (DMR talkgroup key map) or targets (scan targets)
 *     sid                above 0: from RadioReference; 0: the user's own file
 *     site_ids           at most 2047 bytes; left out when there are more, see dsd_import_record_set_sites()
 *     partial_enc_as_de, system_name, site_label, imported_at, and the seven of dsd_rr_recipe: as they were
 *     encryption_policy  only when partial_enc_as_de does not say it: see dsd_import_record::policy
 *     name               what the user called the file, only when that is not the name it has
 *     rows               "120 3": the usable and the malformed rows it had when it was imported
 *     bundle             the folder in imports/bundles that belongs to it; 1 to 63 ASCII letters, digits, "-", "_" and
 *                        ".", no "." in front or at the end, nor ".rr" there, nor a device's name; not with a system id
 *
 * A key that this program does not know, from a newer one, is counted and not kept: a record that is written anew has
 * only the keys above. It can be about the bytes that are being replaced, and would then say something wrong. So a new
 * key has to be one whose absence is right for every reader.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_IMPORT_RECORD_H_H
#define DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_IMPORT_RECORD_H_H

#include <dsd-neo/runtime/radioreference_import.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Room for the text of any record, terminator included. */
#define DSD_IMPORT_RECORD_TEXT_MAX 4096

/** A record. Zero-filled, but for its kind, it is that of a file of the user's own. */
typedef struct {
    dsd_rr_provenance rr; /**< the keys there have always been */
    /**
     * How encrypted talkgroups were written, a dsd_rr_encrypted_tg_policy. Read, it is 1, 2 or 3, or a number that only
     * a newer program knows, which is written as it was. 0 is for a writer: what rr.partial_enc_as_de says, 3 for 1 and
     * 2 for 0. A policy of 1 to 3 goes before that bit.
     *
     * A record that has neither key counts as 2: that is what the terminal program, the only one that wrote records,
     * takes it for. The desktop window's index takes a row without an answer for 3, so who makes a record of such a row
     * has to write 3.
     */
    int policy;
    int sites_left_out; /**< there is no "site_ids": there were more than fit, or nobody wrote them */
    int counted;        /**< "rows" is there: the two below */
    int usable;
    int malformed;
    char name[256];  /**< "": the file's own name */
    char bundle[64]; /**< "": it has none */
    int unknown;     /**< how many keys, and protocols, this program does not know; they are not written */
} dsd_import_record;

/**
 * @brief Read the record open as @p fp.
 *
 * A text that is too long is cut between two letters. A kind and a list of ids are never cut.
 * @return 0; -1 with @p out zero-filled when it is not understood: it cannot be read, has no kind or one that only a
 *         newer program knows, a key without a value it can have, a bundle and a system id, or more than 256 KiB. Only
 *         "rows" may be anything: it is taken as not there then.
 */
int dsd_import_record_read_stream(FILE* fp, dsd_import_record* out);

/**
 * @brief Write the text of @p record to @p out, for dsd_app_import_content::record.
 *
 * An rr.imported_at of 0 becomes the time it is now.
 * @return 0; -1 with "" when it does not fit in @p out_size, or cannot be written: no known kind, a number below 0, a
 *         recipe without a frequency or a known protocol, a bundle that no folder can have or beside a system id, or a
 *         RadioReference channel map whose sites were left out.
 */
int dsd_import_record_text(const dsd_import_record* record, char* out, size_t out_size);

/**
 * @brief Give @p record, whose rr.kind is set, the sites @p site_ids; none of them when they do not fit, 341 of five
 * digits do.
 * @return 0; -1 when they do not fit and it is a channel map, which cannot be made again without them: it must not be
 *         imported. A talkgroup list needs none.
 */
int dsd_import_record_set_sites(dsd_import_record* record, const char* site_ids);

/** @brief Give @p record the name @p name, cut to 255 bytes between two letters. Blanks at its ends are not kept. */
void dsd_import_record_set_name(dsd_import_record* record, const char* name);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_IMPORT_RECORD_H_H */
