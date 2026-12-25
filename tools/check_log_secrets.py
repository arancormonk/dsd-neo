#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
"""Refuse a log call in the Qt, Android and command-line code that is handed a key or a password.

tools/check_secret_redaction.sh matches printf-style calls with a numeric
conversion, one line at a time. The frontends log in other ways: Qt's message
functions and streams, logcat, Kotlin's Log and HostDiagnostics, the diagnostics
log, and LOG_* with a key held as text. This check reads each of those calls
whole, over as many lines as it takes, and refuses one when

- a value it is handed is named after a secret (key, keystream, password,
  passphrase, secret, token, credential), Kotlin's "$name" and "${...}" included, or
- its text puts such a word right before a value ("key: %s", "password=%1", "token: " + text).

A name that says something about a key and not the key itself passes: its ID, its
count, its file, whether there is one (NOT_THE_SECRET, PREDICATES). So does a value
that goes through dsd_secret_format_*(), and a labelled one whose own value does. With
Qt's %1 every .arg() must then, as this check does not work out which one fills it.

A limit: only names tell a secret here. One held in a variable called `text` is
not seen; DiagnosticsLog::redact() is what stands behind this check at run time.
"""

import argparse
import re
import sys
from pathlib import Path

C_SUFFIXES = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".java"}
KOTLIN_SUFFIXES = {".kt", ".kts"}

# The project's own wrappers around the diagnostics log are named with the APIs.
C_CALLS = re.compile(
    r"\b(?:__android_log_(?:print|write|vprint|assert|buf_print|buf_write)|LOG_[A-Z]+|DSD_(?:DIAG_)?FPRINTF"
    r"|f?printf|fputs|puts|\w*[dD]iagnostic|log_teardown|note(?:Attempt|SessionAttempt|Process))\s*(?=\()"
    r"|\b(?:instance\(\)|m_log|log)\s*(?:\.|->)\s*submit\s*(?=\()"
)
# These take what follows the call too: qWarning() << value, qInfo().noquote() << value.
C_STREAMS = re.compile(r"\b(?:qC?(?:Debug|Info|Warning|Critical|Fatal)\s*(?=\()|std::(?:cout|cerr|clog)\b)")
KOTLIN_CALLS = re.compile(
    r"\b(?:Log\.(?:v|d|i|w|e|wtf|println)|HostDiagnostics\.submit|\w*[dD]iagnostic|logStatus|failStart|print(?:ln)?)"
    r"\s*(?=\()"
)

SECRETS = {
    "key", "keys", "keystream", "keystreams", "ks", "apikey", "password", "passwords", "passwd", "pwd",
    "passphrase", "secret", "secrets", "token", "tokens", "credential", "credentials",
}  # fmt: skip
# After a secret's word, these make the name one of something else.
NOT_THE_SECRET = {
    "id", "ids", "index", "count", "kind", "type", "name", "label", "file", "path", "format", "code", "event",
    "size", "length", "slot", "loaded", "set", "present", "source", "mode", "epoch", "error", "status", "state",
}  # fmt: skip
PREDICATES = {"is", "has", "have", "no", "needs", "wants"}

IDENTIFIER = re.compile(r"[A-Za-z_]\w*")
WORD = re.compile(r"[A-Z]+(?![a-z])|[A-Z]?[a-z]+|\d+")
LABEL = re.compile(
    r"(?:\b|_|\bapi)(?:key|keystream|password|passphrase|secret|token)s?(?:[\"'\s:=(]*%(?!%)|\s*[:=][\"'\s]*(?:\$|\Z))",
    re.IGNORECASE,
)
FORMATTER = re.compile(r"\bdsd_secret_format_\w+\s*(?=\()")
# A printf conversion; its letter may come from a macro after the literal ("%" PRIx64). Not Qt's %1.
CONVERSION = re.compile(r"%(?:%|(?!\d+(?![\d.*]*[a-zA-Z]))[-#0 +]*(?:\*|\d+)?(?:\.(?:\*|\d+)?)?(?:hh?|ll?|[jztL])?(?:[a-zA-Z]|(?=\Z|[^a-zA-Z])))")
# What may stand between two literals the compiler joins: "%" PRIx64 " bits".
MACROS = re.compile(r"\s*(?:[A-Z]\w*\s*)*")
NUMBER = re.compile(r"\d(?:[\w.]|'(?=\w))*")
RAW_STRING = re.compile(r'R"([^\s()\\]{0,16})\((.*?)\)\1"', re.DOTALL)


class Source:
    """A file with its comments and literals blanked out, and the literals beside it."""

    def __init__(self, text, kotlin):
        self.text = text
        self.kotlin = kotlin
        self.code = [c if c == "\n" else " " for c in text]
        self.literals = []
        self._scan(0, None)
        self.masked = "".join(self.code)

    def _keep(self, start, end):
        self.code[start:end] = self.text[start:end]

    def _comment(self, at):
        """The end of the comment that starts at `at`, or None."""
        text = self.text
        if text.startswith("//", at):
            end = text.find("\n", at)
            return len(text) if end < 0 else end
        if not text.startswith("/*", at):
            return None
        depth, at = 1, at + 2
        while at < len(text) and depth:
            if text.startswith("*/", at):
                depth, at = depth - 1, at + 2
            elif self.kotlin and text.startswith("/*", at):
                depth, at = depth + 1, at + 2
            else:
                at += 1
        return at

    def _scan(self, at, closer):
        """Reads code from `at` to `closer` (a Kotlin template's brace), or to the end."""
        text, depth = self.text, 0
        while at < len(text):
            char = text[at]
            comment = self._comment(at) if char == "/" else None
            if comment is not None:
                at = comment
                continue
            if closer and char == closer and depth == 0:
                return at
            if char in "{}":
                depth += 1 if char == "{" else -1
            token = IDENTIFIER.match(text, at) or NUMBER.match(text, at)
            raw = None if self.kotlin else RAW_STRING.match(text, at)
            if raw:
                self.literals.append((at, raw.end(), raw.group(2)))
                at = raw.end()
            elif char in "\"'":
                at = self._literal(at)
            else:
                end = token.end() if token else at + 1
                self._keep(at, end)
                at = end
        return at

    def _literal(self, start):
        """Reads the string or character literal at `start`; the index after it."""
        text = self.text
        quote = '"""' if self.kotlin and text.startswith('"""', start) else text[start]
        at, shown = start + len(quote), []
        while at < len(text) and not text.startswith(quote, at):
            if text[at] == "\\" and quote != '"""':
                shown.append(" ")
                at += 2
                continue
            if self.kotlin and quote != "'" and text[at] == "$":
                end = self._template(at)
                if end is not None:
                    shown.append("$")
                    at = end
                    continue
            if text[at] == "\n" and quote != '"""':
                break
            shown.append(text[at])
            at += 1
        end = at + len(quote) if text.startswith(quote, at) else at
        self.literals.append((start, end, "".join(shown)))
        return end

    def _template(self, at):
        """Keeps the expression of the Kotlin template at `at` as code; the index after it, or None for a bare $."""
        name = IDENTIFIER.match(self.text, at + 1)
        if name:
            self._keep(name.start(), name.end())
            return name.end()
        if not self.text.startswith("{", at + 1):
            return None
        return min(self._scan(at + 2, "}") + 1, len(self.text))


def closing(masked, at):
    """The index after the parenthesis that closes the one at `at`."""
    depth = 0
    for index in range(at, len(masked)):
        if masked[index] == "(":
            depth += 1
        elif masked[index] == ")":
            depth -= 1
            if depth == 0:
                return index + 1
    return len(masked)


def names_secret(identifier):
    """Whether the name is a secret's own, and not one of something about it."""
    words = [word.lower() for word in WORD.findall(identifier)]
    if not words or words[0] in PREDICATES:
        return False
    return any(
        word in SECRETS and (words[index + 1] if index + 1 < len(words) else "") not in NOT_THE_SECRET
        for index, word in enumerate(words)
    )


def calls(source):
    """Yields the (start, end) of the arguments of every log call."""
    masked = source.masked
    for match in (KOTLIN_CALLS if source.kotlin else C_CALLS).finditer(masked):
        yield match.end(), closing(masked, match.end())
    if source.kotlin:
        return
    for match in C_STREAMS.finditer(masked):
        end = masked.find(";", match.end())
        yield match.end(), len(masked) if end < 0 else end


def arguments(masked, start, end):
    """The (start, end) of each argument of the call whose parentheses are at `start` and before `end`."""
    depth, begin = 0, start + 1
    for index in range(start, end):
        char = masked[index]
        if char in "([{":
            depth += 1
        elif char in ")]}":
            depth -= 1
        if (char == "," and depth == 1) or (index == end - 1 and index > start):
            yield begin, index
            begin = index + 1


def texts(source, begin, stop):
    """The texts in one argument as (text, end, next): literals the compiler joins are one, with macros between them."""
    joined = []
    for start, end, text in sorted(source.literals):
        if not begin <= start < stop:
            continue
        if joined and MACROS.fullmatch(source.masked, joined[-1][1], start):
            joined[-1][0] += text
            joined[-1][1] = end
        else:
            if joined:
                joined[-1][2] = start
            joined.append([text, end, stop])
    return joined


def qt_arguments(source, begin, stop):
    """The (start, end) of what each .arg() in one argument is given."""
    for match in re.compile(r"\.\s*arg\s*(?=\()").finditer(source.masked, begin, stop):
        yield from arguments(source.masked, match.end(), min(closing(source.masked, match.end()), stop))


def first_operand(masked, begin, stop):
    """The (start, end) of the first value streamed or added after `begin`."""
    depth, first = 0, None
    for index in range(begin, stop):
        char = masked[index]
        if depth == 0 and (char == "+" or masked.startswith("<<", index)):
            if first is not None:
                return first, index
        elif first is None and not char.isspace() and char not in "<)":
            first = index
        # A bracket that closes here is the text's own wrapper, as in QStringLiteral("key: ").
        depth = max(depth + (char in "([{") - (char in ")]}"), 0)
    return (begin if first is None else first), stop


def unprotected_labels(source, start, end):
    """The labels in the call's text ("key: %s") whose own value does not come from a formatter."""

    def formatted(span):
        return FORMATTER.search(source.masked, *span) is not None

    spans = list(arguments(source.masked, start, end)) if source.masked[start:start + 1] == "(" else [(start, end)]
    for number, (begin, stop) in enumerate(spans):
        following = number + 1
        for text, text_end, text_next in texts(source, begin, stop):
            # The value of each conversion, by where it starts. A * takes an argument of its own first.
            values = {}
            for conversion in CONVERSION.finditer(text):
                if conversion.group(0) != "%%":
                    following += conversion.group(0).count("*")
                    values[conversion.start()] = following
                    following += 1
            for label in LABEL.finditer(text):
                last = label.end() - 1
                if text[last:label.end()] == "%" and last in values:
                    safe = values[last] < len(spans) and formatted(spans[values[last]])
                elif text[last:label.end()] == "%":
                    # Qt's %1: which .arg() fills it is not worked out, so each one must be safe.
                    given = list(qt_arguments(source, begin, stop))
                    safe = bool(given) and all(map(formatted, given))
                elif text[last:label.end()] == "$":
                    safe = False  # a Kotlin template, and Kotlin has no formatter
                else:
                    safe = formatted(first_operand(source.masked, text_end, text_next))  # a stream, or "key: " + text
                if not safe:
                    yield label.group(0).strip()


def findings(path, text):
    source = Source(text, path.suffix in KOTLIN_SUFFIXES)
    for start, end in calls(source):
        line = text.count("\n", 0, start) + 1
        code = list(source.masked[start:end])
        formatters = list(FORMATTER.finditer(source.masked, start, end))
        for formatter in formatters:
            stop = min(closing(source.masked, formatter.end()), end)
            code[formatter.start() - start : stop - start] = " " * (stop - formatter.start())
        for name in dict.fromkeys(IDENTIFIER.findall("".join(code))):
            if names_secret(name):
                yield line, f"the value '{name}' is named after a secret"
        for label in unprotected_labels(source, start, end):
            yield line, f"the text puts a value after '{label}'"


def sources(roots):
    for root in roots:
        for path in sorted(root.rglob("*")):
            if path.suffix in C_SUFFIXES | KOTLIN_SUFFIXES and "third_party" not in path.parts and path.is_file():
                yield path


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("roots", nargs="+", type=Path, help="source directories; third_party below them is skipped")
    args = parser.parse_args()
    missing = [str(root) for root in args.roots if not root.is_dir()]
    if missing:
        print(f"not a directory: {', '.join(missing)}", file=sys.stderr)
        return 2
    found = 0
    for path in sources(args.roots):
        for line, problem in findings(path, path.read_text(encoding="utf-8")):
            print(f"{path}:{line}: {problem}", file=sys.stderr)
            found += 1
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
