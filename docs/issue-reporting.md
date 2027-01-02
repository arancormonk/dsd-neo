# Issue Reporting

Use GitHub Issues for public defect reports and enhancement requests:

https://github.com/arancormonk/dsd-neo/issues

Use GitHub Discussions for broader usage questions when an issue is not yet
actionable:

https://github.com/arancormonk/dsd-neo/discussions

## Defect Reports

Include:

- DSD-neo version, tag, or commit
- operating system and compiler
- CMake preset or build command
- input source, output sink, protocol mode, and hardware backend when relevant
- minimal reproduction steps
- expected behavior
- actual behavior
- logs, test output, config snippets, or synthesized sample data when useful

Never attach the folders `library`, `library.sessions` and `imports`, or a file
from them: they hold your saved systems with their radio keys, in plain text
([where they are](config-system.md#your-saved-lists)). When a saved system or a scan
list does not do what it should, describe its settings, without keys.

Do not attach private captures, credentials, radio keys, API keys, or
machine-specific configuration. Redact or synthesize test data before sharing it
publicly.

## Security Reports

Do not report suspected vulnerabilities through public issues. Use the private
process in `SECURITY.md`.
