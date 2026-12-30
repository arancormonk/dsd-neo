# JSON Scan Fuzz Corpus

Files in this corpus are seeds for `dsd_json_scan()`, which the target compares with `dsd_json_parse()`. All values are
made up.

- `records_bom.json`: records as a store holds them, after a UTF-8 byte order mark
- `names_and_escapes.json`: one name in two spellings, an escaped NUL and halves of surrogate pairs
- `numbers.json`: numbers of every form, two of which only the scan accepts
- `request.json`: a request of the control API, which both accept
- `deep.json`: 40 nested arrays, more than the parser takes
