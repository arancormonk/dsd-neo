# Files of users of older versions

What a start on the shared library finds (`tests/cli/test_cli_first_start.py`). Each folder was written by the version
that it is named after, not by hand, so that a change of today's writers cannot change it. All names, ids and
frequencies are made up, and no key is in them. The tests work on copies, with the receiver's address replaced.

## v2.14.1

The config folder of somebody who uses the terminal program:

| Import | What it is |
|---|---|
| `Metro - North` | a DMR system (Capacity Plus) with its group list and its channel map, which are one import |
| `County - West` | a P25 simulcast system with both |
| `Harbor - 2 repeaters` | NXDN repeaters that are scanned |
| `Valley` | a P25 system with both, from before the record said how to receive it |

**config.ini** is what the program saved after `dsd-neo --config --interactive-setup` with these answers: `3` (rtl_tcp),
`192.0.2.10`, `1234`, `451.0125M`, gain `30`, ppm `2`, bandwidth `24`, squelch `0`, monitor gain `1`; `4` (DMR), not
trunked; no PulseAudio, muted, no terminal frontend. The address belongs to nobody. The session ends as no receiver
answers, and its end saves the file.

**imports/** was made by the version's own functions. Its wizard asks RadioReference, which has none of these systems.
The program below puts made-up answers in their place, and lets the version plan the import, make the text of each file
and write it. Only the name of a file is put together here, as `rr_import_compose_stem()` does it. It was compiled at
the tag with the include folders `include` and `src/core/file`, linked as `apps/dsd-cli` links `dsd-neo`, and run with
`HOME` and the XDG folders in an empty folder:

```c
// The imports of a terminal user, by the own code of v2.14.1: the plan of an import with its CSV texts, and the writers
// of the files. Only what RadioReference would have answered is made up. Usage: make_terminal <new folder>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    int sid;
    const char *name, *type, *flavor, *voice;
    dsd_rr_site sites[2];
    size_t site_count;
    dsd_rr_talkgroup groups[2];
    size_t group_count;
    int is_old; /* from before a record said how to receive the system */
} Import;

/* One file and its record, as rr_import_emit() in rr_wizard_core.c. */
static int
emit(const char* dir, const Import* from, const dsd_rr_import_plan* plan, const char* kind, const char* text,
     size_t len) {
    char path[1024];
    dsd_rr_provenance p = {0};
    if (text == NULL) {
        return 0;
    }
    snprintf(path, sizeof path, "%s/%s%s%s %s.csv", dir, from->name, from->is_old ? "" : " - ",
             from->is_old ? "" : plan->site_label, kind);
    snprintf(p.kind, sizeof p.kind, "%s", kind);
    snprintf(p.site_ids, sizeof p.site_ids, "%s", plan->site_ids);
    snprintf(p.system_name, sizeof p.system_name, "%s", from->name);
    snprintf(p.site_label, sizeof p.site_label, "%s", from->is_old ? "" : plan->site_label);
    p.sid = from->sid;
    p.partial_enc_as_de = plan->partial_enc_as_de;
    p.imported_at = 1790000000;
    if (!from->is_old) {
        dsd_rr_recipe_from_plan(plan, &p.recipe);
    }
    return dsd_app_import_write(path, text, len) != 0 || dsd_app_import_provenance_write(path, &p) != 0;
}

static int
import(const char* dir, const Import* from) {
    const size_t all[] = {0, 1};
    const dsd_rr_import_options options = {-1, -1, 1, DSD_RR_TG_POLICY_LEGACY};
    dsd_rr_system_info info;
    dsd_rr_import_plan plan = {0};
    memset(&info, 0, sizeof info);
    snprintf(info.name, sizeof info.name, "%s", from->name);
    snprintf(info.type_descr, sizeof info.type_descr, "%s", from->type);
    snprintf(info.flavor_descr, sizeof info.flavor_descr, "%s", from->flavor);
    snprintf(info.voice_descr, sizeof info.voice_descr, "%s", from->voice);
    info.protocol = dsd_rr_protocol_classify(from->type, from->flavor, from->voice);
    info.supported = info.protocol != DSD_RR_PROTO_UNSUPPORTED;
    info.conventional = dsd_rr_protocol_is_conventional(info.protocol);
    info.trunked = dsd_rr_protocol_is_trunked(info.protocol);
    int failed = dsd_rr_import_plan_build(&info, from->sites, from->site_count, all, from->site_count, from->groups,
                                          from->group_count, &options, &plan)
                     != 0
                 || !plan.ok;
    if (failed) {
        fprintf(stderr, "%s: %s\n", from->name, plan.blocked_reason);
    }
    failed = failed || emit(dir, from, &plan, "group", plan.group_csv_text, plan.group_csv_len)
             || emit(dir, from, &plan, "chan", plan.chan_csv_text, plan.chan_csv_len);
    dsd_rr_import_plan_free(&plan);
    return failed;
}

int
main(int argc, char** argv) {
    dsd_rr_site_freq metro[] = {{.freq_hz = 451012500, .lcn = 1}, {.freq_hz = 451037500, .lcn = 2}};
    dsd_rr_site_freq county[] = {{.freq_hz = 851012500, .lcn = -1, .is_control = 1, .use = "d"},
                                 {.freq_hz = 851037500, .lcn = -1}};
    dsd_rr_site_freq east[] = {{.freq_hz = 453112500, .lcn = -1}};
    dsd_rr_site_freq west[] = {{.freq_hz = 453137500, .lcn = -1}};
    dsd_rr_site_freq valley[] = {{.freq_hz = 852012500, .lcn = -1, .is_control = 1, .use = "d"}};
    const Import imports[] = {
        {7,
         "Metro",
         "DMR",
         "Motorola Capacity Plus (MOTOTRBO)",
         "",
         {{.site_db_id = 41, .site_number = 1, .descr = "North", .freqs = metro, .freq_count = 2}},
         1,
         {{.tg_dec = 1, .tg_dec_valid = 1, .alpha_tag = "One"},
          {.tg_dec = 2, .tg_dec_valid = 1, .alpha_tag = "Two", .enc = 2}},
         2,
         0},
        {8,
         "County",
         "Project 25",
         "Phase II",
         "",
         {{.site_db_id = 52,
           .site_number = 1,
           .descr = "West",
           .modulation = "CQPSK",
           .freqs = county,
           .freq_count = 2}},
         1,
         {{.tg_dec = 1001, .tg_dec_valid = 1, .alpha_tag = "Dispatch", .category = "Fire"}},
         1,
         0},
        {9,
         "Harbor",
         "NXDN",
         "Conventional Networked 4800",
         "",
         {{.site_db_id = 61, .site_number = 1, .descr = "East", .freqs = east, .freq_count = 1},
          {.site_db_id = 62, .site_number = 2, .descr = "West", .freqs = west, .freq_count = 1}},
         2,
         {{0}},
         0,
         0},
        {10,
         "Valley",
         "Project 25",
         "Phase I",
         "",
         {{.site_db_id = 71, .descr = "Mill", .freqs = valley, .freq_count = 1}},
         1,
         {{.tg_dec = 5, .tg_dec_valid = 1, .alpha_tag = "Five"}},
         1,
         1},
    };
    int failed = argc != 2;
    for (size_t i = 0; !failed && i < sizeof imports / sizeof *imports; i++) {
        failed = import(argv[1], &imports[i]);
    }
    return failed;
}
```
