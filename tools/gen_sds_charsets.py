#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Print the 8-bit text coding tables of TETRA SDS text (ETSI TS 100 392-2 table 29.29) as the C source
src/protocol/tetra/tetra_sds_charsets.c carries.

Table 29.29 names, besides the GSM 7-bit alphabet (0), ISO/IEC 8859-1 (1) and UCS-2/UTF-16BE (26), these 8-bit
alphabets: ISO/IEC 8859-2 to -10, -13, -14 and -15 (2 to 13), PC code pages 437, 737, 850, 852, 855, 857, 860, 861,
863, 865, 866 and 869 (14 to 25), and VISCII, IETF RFC 1456 (27).

Every table is taken from two independent sources and printed only when they agree byte for byte:
  - Python's codecs (generated from the Unicode Consortium mapping files) and glibc's charmaps
    (/usr/share/i18n/charmaps) for schemes 2 to 25. Their lower halves (0x00 to 0x7F) are ASCII, which the script
    checks; only the upper halves are printed.
  - VISCII has no Python codec: glibc's charmap and GNU libiconv's lib/viscii.h (pass its path with --viscii-h), for
    all 256 bytes, since VISCII puts six letters in the C0 range.
A byte that a table leaves undefined prints as U+FFFD.

Not run by CI. Run it after a change to the list above, through clang-format (the repo's style packs the rows), and
replace the tracked file only once both steps succeeded (a failed check prints nothing); the command fails when either
step does:

    (set -e; tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
     python3 tools/gen_sds_charsets.py --viscii-h path/to/libiconv/lib/viscii.h > "$tmp/gen.c"
     clang-format --assume-filename=src/protocol/tetra/tetra_sds_charsets.c < "$tmp/gen.c" > "$tmp/fmt.c"
     cp "$tmp/fmt.c" src/protocol/tetra/tetra_sds_charsets.c)
"""

import argparse
import gzip
import re
import sys

CHARMAPS = "/usr/share/i18n/charmaps"
UNDEFINED = 0xFFFD

# Table 29.29 scheme -> (Python codec, glibc charmap, description).
SCHEMES = {
    2: ("iso8859_2", "ISO-8859-2", "ISO/IEC 8859-2 Latin 2"),
    3: ("iso8859_3", "ISO-8859-3", "ISO/IEC 8859-3 Latin 3"),
    4: ("iso8859_4", "ISO-8859-4", "ISO/IEC 8859-4 Latin 4"),
    5: ("iso8859_5", "ISO-8859-5", "ISO/IEC 8859-5 Latin/Cyrillic"),
    6: ("iso8859_6", "ISO-8859-6", "ISO/IEC 8859-6 Latin/Arabic"),
    7: ("iso8859_7", "ISO-8859-7", "ISO/IEC 8859-7 Latin/Greek"),
    8: ("iso8859_8", "ISO-8859-8", "ISO/IEC 8859-8 Latin/Hebrew"),
    9: ("iso8859_9", "ISO-8859-9", "ISO/IEC 8859-9 Latin 5"),
    10: ("iso8859_10", "ISO-8859-10", "ISO/IEC 8859-10 Latin 6"),
    11: ("iso8859_13", "ISO-8859-13", "ISO/IEC 8859-13 Latin 7"),
    12: ("iso8859_14", "ISO-8859-14", "ISO/IEC 8859-14 Latin 8"),
    13: ("iso8859_15", "ISO-8859-15", "ISO/IEC 8859-15 Latin 0"),
    14: ("cp437", "IBM437", "PC code page 437"),
    15: ("cp737", "CP737", "PC code page 737"),
    16: ("cp850", "IBM850", "PC code page 850"),
    17: ("cp852", "IBM852", "PC code page 852"),
    18: ("cp855", "IBM855", "PC code page 855"),
    19: ("cp857", "IBM857", "PC code page 857"),
    20: ("cp860", "IBM860", "PC code page 860"),
    21: ("cp861", "IBM861", "PC code page 861"),
    22: ("cp863", "IBM863", "PC code page 863"),
    23: ("cp865", "IBM865", "PC code page 865"),
    24: ("cp866", "IBM866", "PC code page 866"),
    25: ("cp869", "IBM869", "PC code page 869"),
}


def python_table(codec):
    out = []
    for byte in range(256):
        try:
            text = bytes([byte]).decode(codec)
        except UnicodeDecodeError:
            out.append(UNDEFINED)
            continue
        if len(text) != 1:
            sys.exit(f"{codec}: byte {byte:#04x} decodes to {len(text)} characters")
        out.append(ord(text))
    return out


def glibc_table(name):
    table = [UNDEFINED] * 256
    line_re = re.compile(r"^<U([0-9A-Fa-f]{4,8})>\s+/x([0-9a-fA-F]{2})\s")
    with gzip.open(f"{CHARMAPS}/{name}.gz", "rt", encoding="ascii", errors="replace") as f:
        in_map = False
        for line in f:
            if line.startswith("CHARMAP"):
                in_map = True
                continue
            if line.startswith("END CHARMAP"):
                break
            m = line_re.match(line) if in_map else None
            if m:
                byte = int(m.group(2), 16)
                if table[byte] != UNDEFINED:
                    sys.exit(f"{name}: byte {byte:#04x} mapped twice")
                table[byte] = int(m.group(1), 16)
    return table


def libiconv_viscii(path):
    with open(path, encoding="ascii") as f:
        text = f.read()

    def array(name, count):
        m = re.search(name + r"\[" + str(count) + r"\]\s*=\s*\{(.*?)\};", text, re.S)
        if not m:
            sys.exit(f"{path}: {name} not found")
        values = [int(v, 16) for v in re.findall(r"0x[0-9a-fA-F]+", re.sub(r"/\*.*?\*/", "", m.group(1)))]
        if len(values) != count:
            sys.exit(f"{path}: {name} has {len(values)} values")
        return values

    return array("viscii_2uni_1", 32) + list(range(0x20, 0x80)) + array("viscii_2uni_2", 128)


def c_rows(values, indent="    ", per_line=12):
    lines = []
    for i in range(0, len(values), per_line):
        lines.append(indent + ", ".join(f"0x{v:04X}" for v in values[i : i + per_line]) + ",")
    return "\n".join(lines)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--viscii-h", required=True, help="GNU libiconv lib/viscii.h, the second source for VISCII")
    args = ap.parse_args()

    uppers = []
    for scheme, (codec, charmap, _) in sorted(SCHEMES.items()):
        py = python_table(codec)
        gl = glibc_table(charmap)
        if py != gl:
            diff = [f"{b:#04x}: {py[b]:#06x} vs {gl[b]:#06x}" for b in range(256) if py[b] != gl[b]]
            sys.exit(f"scheme {scheme} ({codec} / {charmap}) sources disagree: " + "; ".join(diff[:8]))
        if py[:128] != list(range(128)):
            sys.exit(f"scheme {scheme}: lower half is not ASCII")
        if any(v > 0xFFFF for v in py):
            sys.exit(f"scheme {scheme}: a value does not fit 16 bits")
        uppers.append(py[128:])

    viscii = glibc_table("VISCII")
    if viscii != libiconv_viscii(args.viscii_h):
        sys.exit("VISCII: glibc and libiconv disagree")
    if viscii[0x02] != 0x1EB2 or viscii[0x1E] != 0x1EF4:
        sys.exit("VISCII: the C0 letters of RFC 1456 are missing")

    out = []
    out.append("// SPDX-License-Identifier: GPL-3.0-or-later")
    out.append("/**")
    out.append(" * @file")
    out.append(" * @brief The 8-bit text coding schemes of TETRA SDS text (ETSI TS 100 392-2 table 29.29) as Unicode.")
    out.append(" *")
    out.append(" * Printed by tools/gen_sds_charsets.py and clang-format; do not edit by hand. Each table is the one Python's")
    out.append(" * codecs and glibc's charmaps agree on (VISCII: glibc's charmap and GNU libiconv's viscii.h). U+FFFD marks")
    out.append(" * a byte the alphabet leaves undefined.")
    out.append(" */")
    out.append("")
    out.append('#include "tetra_sds_charsets.h"')
    out.append("")
    out.append("#include <stdint.h>")
    out.append("")
    out.append("#define FIRST_TABLED_SCHEME 2u")
    out.append(f"#define LAST_TABLED_SCHEME  {max(SCHEMES)}u")
    out.append("#define VISCII_SCHEME       27u")
    out.append("")
    out.append("/* Bytes 0x80 to 0xFF of schemes 2 to 25, in scheme order; 0x00 to 0x7F is ASCII in all of them. */")
    out.append(f"static const uint16_t k_upper_halves[{len(uppers)}][128] = {{")
    for scheme, upper in zip(sorted(SCHEMES), uppers, strict=True):
        out.append(f"    /* {scheme}: {SCHEMES[scheme][2]} */")
        out.append("    {")
        out.append(c_rows(upper, indent="        "))
        out.append("    },")
    out.append("};")
    out.append("")
    out.append("/* Scheme 27, VISCII (IETF RFC 1456): every byte, since it puts six letters in the C0 range. */")
    out.append("static const uint16_t k_viscii[256] = {")
    out.append(c_rows(viscii))
    out.append("};")
    out.append("")
    out.append("int")
    out.append("tetra_sds_charset_known(unsigned scheme) {")
    out.append("    return scheme == 1u || (scheme >= FIRST_TABLED_SCHEME && scheme <= LAST_TABLED_SCHEME)")
    out.append("           || scheme == VISCII_SCHEME;")
    out.append("}")
    out.append("")
    out.append("uint32_t")
    out.append("tetra_sds_charset_scalar(unsigned scheme, uint8_t byte) {")
    out.append("    if (scheme == VISCII_SCHEME) {")
    out.append("        return k_viscii[byte];")
    out.append("    }")
    out.append("    if (!tetra_sds_charset_known(scheme)) {")
    out.append("        return 0xFFFDu;")
    out.append("    }")
    out.append("    if (byte < 0x80u || scheme == 1u) {")
    out.append("        return byte; /* ASCII, and ISO/IEC 8859-1, whose bytes are the scalar values 0 to 255 */")
    out.append("    }")
    out.append("    return k_upper_halves[scheme - FIRST_TABLED_SCHEME][byte - 0x80u];")
    out.append("}")
    print("\n".join(out))


if __name__ == "__main__":
    main()
