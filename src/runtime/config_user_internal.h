// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Private helpers shared by runtime config implementation units.
 */

#ifndef DSD_NEO_RUNTIME_CONFIG_USER_INTERNAL_H
#define DSD_NEO_RUNTIME_CONFIG_USER_INTERNAL_H

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/config.h>
#include <stddef.h>
#include <stdio.h>

static constexpr int DSD_USER_CONFIG_MAX_INCLUDE_DEPTH = 3;
/* Inside the loader: a read error (DSD_USER_CONFIG_READ_ERROR) of a file already logged with its path, which every
   caller up to the public loader passes on unchanged. */
static constexpr int USER_CFG_READ_ERROR_SAID = -4;
/* A file's `version` that is no whole number (issue #1043): the root's is said and becomes the public
   DSD_USER_CONFIG_VERSION_UNSUPPORTED; an include with one is skipped, as with any other version. */
static constexpr int USER_CFG_VERSION_UNREADABLE = -9;

void user_cfg_reset(dsdneoUserConfig* cfg);
void user_config_strip_inline_comment(char* line);
/* user_config_parse_include_directive_line(): 1 an include whose path is in @p out_include_path, 0 no include line, -1 a
   section header (includes end there), USER_CONFIG_INCLUDE_PATH_TOO_LONG an include whose path does not fit
   @p out_include_path_size (issue #1027): an invalid include, skipped, never opened cut. */
static constexpr int USER_CONFIG_INCLUDE_PATH_TOO_LONG = -2;
/* The bytes an include path holds, NUL included, as written and once resolved (expanded, and joined to the including
   file's directory): the loader and --validate-config read an include through the same limit (issue #1027). */
static constexpr size_t USER_CONFIG_INCLUDE_PATH_SIZE = 1024U;
int user_config_parse_include_directive_line(char* line, char* out_include_path, size_t out_include_path_size);
/* The path @p inc_path, an include of the file at @p including_path (NULL for none), names: expanded, and joined to the
   including file's directory when relative, into @p out (USER_CONFIG_INCLUDE_PATH_SIZE bytes). 0, or -1 (errno set:
   ENAMETOOLONG for a path longer than that) when it does not resolve: the include is skipped, never opened cut. */
int user_config_resolve_include_path(const char* including_path, const char* inc_path, char* out, size_t out_size);
/* Why an include did not resolve, from user_config_resolve_include_path()'s errno: ENAMETOOLONG a path past the limit,
   ENOENT an empty expansion, EINVAL one that cannot be expanded. */
const char* user_config_include_unresolved_reason(int err);
/* The bytes a path key's value expands into (copy_path_expanded()), NUL included: a save checks a path's expansion in
   the same room the loader expands it in (issue #1027). */
static constexpr size_t USER_CONFIG_PATH_EXPAND_SIZE = 1024U;
int user_config_include_stack_contains_path(const char** include_stack, int include_stack_size, const char* path);
int user_config_parse_decode_mode_value(const char* val, dsdneoUserDecodeMode* out_mode);
int user_config_parse_bool_value(const char* val, int* out_value);
int user_config_parse_int_value(const char* val, int* out_value);
int user_config_parse_double_value(const char* val, double* out_value);
char* user_config_trim_ascii_whitespace(char* text);
/* One physical line of an INI stream into @p line, without its LF or CRLF: 1 while there is one, 0 at the end, -1 on a
   read error (ferror(), not the end: @p line is left empty, no part of a line kept). Every
   INI reader reads through it, so all read one rule (issue #931): bytes are counted as read, and a line of more than
   @p line_size - 1 bytes or holding a NUL is consumed to its end and is one invalid line, never read as a setting or
   quoted: with @p invalid_out, which is set, @p line keeps the part read before it turned invalid, for the loader to
   read the key of (a device key's line refuses the config, dropped_line_refuses_config()); without, @p line is
   empty. */
int user_config_read_line(FILE* stream, char* line, size_t line_size, int* invalid_out);

/* The bytes of the buffer each INI reader reads a line into (user_config_read_line()), NUL included. */
enum { USER_CONFIG_LINE_BYTES = 8192 };

/* An INI reader's line buffer, wiped on every exit from its scope, a refusal's early return included: a line can hold a
   credential (a RadioReference app key, an rdio-scanner key or URL). */
struct user_config_line_buffer {
    char text[USER_CONFIG_LINE_BYTES];

    user_config_line_buffer() : text{} {}

    ~user_config_line_buffer() { DSD_SECURE_ZERO(text, sizeof text); }

    user_config_line_buffer(const user_config_line_buffer&) = delete;
    user_config_line_buffer& operator=(const user_config_line_buffer&) = delete;
    user_config_line_buffer(user_config_line_buffer&&) = delete;
    user_config_line_buffer& operator=(user_config_line_buffer&&) = delete;
};

/** A section name's buffer: a name longer than 63 bytes (trimmed) names no section (issue #1042). */
enum { USER_CONFIG_SECTION_BYTES = 64 };

/**
 * @brief The section a header line names, as every reader takes it (loader, profile list, validator, save).
 *
 * @p line starts with '[' (leading white space already trimmed); the text up to the first ']' is the name, trimmed of
 * ASCII white space. A name longer than USER_CONFIG_SECTION_BYTES - 1 bytes is refused whole, never cut: the section is
 * ignored, its lines included.
 *
 * @param out [out] The trimmed name, lowercased in ASCII when @p fold; "" for a name too long; untouched for no
 *            header or a malformed one (may be NULL with @p out_size 0).
 * @return 1 for a section, 0 for no header line, -1 for a '[' without ']', -2 for a name that is too long.
 *         user_config_line_section_kind() calls a too-long one kept (1), as a profile is: the save keeps it, and
 *         refuses a rendered setting that would write one.
 */
int user_config_parse_section_header(const char* line, char* out, size_t out_size, int fold);

/**
 * @brief Whether this thread's loads warn about a section whose name is too long, and say a root config that does not
 * open or has another version (on by default).
 *
 * The validator composes the config once and again per profile; it reports such a section, and a file it cannot
 * open, once, as a diagnostic, and turns the loader's own warnings off for its passes. Returns the previous setting.
 */
int user_config_set_section_warnings(int on);

/* What the loader makes of @p line, one valid line as user_config_read_line() gives it (modified in place): 1 the
   header of a `[profile.NAME]` section, 0 the header of another section, -1 no header (a blank or comment line, a key,
   or a `[` without `]`, which leaves the section as it was). Shared with the config save (issue #1042). */
int user_config_line_section_kind(char* line);
void user_config_lowercase_ascii(char* text);
void user_config_strip_wrapping_quotes(char* val);
/* Every quoted text key the writer writes (pulse_source and pulse_sink, issue #947, which hold a device name literally,
   and the others of k_quoted_keys, issue #1027). Whether the line `<key> = "<name>"` the writer writes reads back as
   @p name exactly: no line break in it (an LF ends the physical line), and the loader's comment
   strip, trim and quote strip give @p name back (a '#' or ';' outside quotes on that line is cut there). Bytes the
   loader keeps inside the quotes (a tab, a CR, another control byte, spaces at either end) survive. 1 for an empty
   name; 0 for one with no terminator within its @p name_size bytes, which is read no further. */
int user_config_quoted_value_survives(const char* key, const char* name, size_t name_size);
size_t user_config_path_capacity(const char* section, const char* key);
/* The bytes the field of a text key the loader holds whole has (NUL included): a device name, or another text key whose
   value cut to fit would name another device, endpoint or account (issue #1027). A longer value refuses the whole
   config (DSD_USER_CONFIG_DEVICE_NAME_REFUSED); --validate-config reports it. 0 for any other key. @p key_lc in
   lowercase. */
size_t user_config_whole_text_capacity(const char* section, const char* key_lc);

#endif /* DSD_NEO_RUNTIME_CONFIG_USER_INTERNAL_H */
