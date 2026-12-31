// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "backup_content.h"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/import_record.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <map>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "library_files.h"
#include "library_merge.h"
#include "library_references.h"
#include "stored_json.h"

namespace dsd_library {

/** Two references at one place of two records. */
struct SameContent::Pair {
    enum class To { File, System, Profile };

    To to = To::File;
    Text theirs;
    Text ours;
};

namespace {

/* ---- Imports ---- */

bool
same_recipe(const dsd_rr_recipe& a, const dsd_rr_recipe& b) {
    return !a.present || !b.present
           || (a.protocol == b.protocol && a.tune_hz == b.tune_hz && !a.trunking == !b.trunking
               && !a.scan_list == !b.scan_list && !a.simulcast == !b.simulcast && !a.esk == !b.esk);
}

/* All of them but the bytes. What else a record has is only shown, or follows from the bytes. */
bool
same_description(const ImportCopy& a, const ImportCopy& b) {
    const dsd_rr_provenance& x = a.record.rr;
    const dsd_rr_provenance& y = b.record.rr;
    return a.name == b.name && a.record.policy == b.record.policy && x.sid == y.sid && std::strcmp(x.kind, y.kind) == 0
           && std::strcmp(x.site_ids, y.site_ids) == 0 && same_recipe(x.recipe, y.recipe)
           && std::equal(a.companions.begin(), a.companions.end(), b.companions.begin(), b.companions.end(),
                         [](const Companion& c, const Companion& d) { return c.name == d.name; });
}

/* How the bytes of both files are the same; @p may_grow: whether @p ours may have more by what the decoder learned. */
SameContent::Match
match_bytes(const std::string& theirs, const std::string& ours, bool may_grow) {
    dsd_file_mark_t a = {};
    dsd_file_mark_t b = {};
    if (dsd_path_file_mark(theirs.c_str(), &a) != 0 || dsd_path_file_mark(ours.c_str(), &b) != 0
        || (a.identity.size != b.identity.size && !(may_grow && a.identity.size < b.identity.size))) {
        return SameContent::Match::No;
    }
    const FileText before = read_file(theirs, kMostImportBytes);
    const FileText now = before.state == FileText::State::Read ? read_file(ours, kMostImportBytes) : FileText();
    if (now.state != FileText::State::Read) {
        if (before.error == ENOMEM || now.error == ENOMEM) {
            throw std::bad_alloc(); /* else what is here would come in once more */
        }
        return SameContent::Match::No;
    }
    if (before.text == now.text) {
        return SameContent::Match::Equal;
    }
    const bool grew =
        may_grow
        && dsd_tg_policy_group_text_grew(before.text.data(), before.text.size(), now.text.data(), now.text.size()) == 1;
    return grew ? SameContent::Match::Grown : SameContent::Match::No;
}

/* ---- Records ---- */

/* A field of a decryption profile, as the profiles' own reader takes one that is there and one that is not. */
struct ProfileField {
    const char16_t* key;
    enum class Is { Text, Flag, Whole, List } is;
    const char16_t* missing;
};

constexpr ProfileField kProfileFields[] = {
    {u"protocol", ProfileField::Is::Text, u"mixed"}, {u"mode", ProfileField::Is::Text, u"automatic"},
    {u"force", ProfileField::Is::Whole, u"0"},       {u"schemaVersion", ProfileField::Is::Whole, u"1"},
    {u"directType", ProfileField::Is::Text, u""},    {u"directValue", ProfileField::Is::Text, u""},
    {u"legacy", ProfileField::Is::Flag, u""},        {u"legacyCsvPath", ProfileField::Is::Text, u""},
    {u"legacyCsvHex", ProfileField::Is::Flag, u""},  {u"mappingCsvPath", ProfileField::Is::Text, u""},
    {u"mappings", ProfileField::Is::List, u""},      {u"keys", ProfileField::Is::List, u""},
    {u"vendorType", ProfileField::Is::Text, u""},    {u"vendorValue", ProfileField::Is::Text, u""},
    {u"vendorCsvPath", ProfileField::Is::Text, u""}};

/* Writes what the profiles' reader takes for something it knows in one form, whether it is there or not. A number that
   is none stays as it is: no start takes it. @p guess: whether a source of the keys that is missing is told by the key
   file; between two profiles without one the file is compared by itself. */
void
put_profile_in_one_form(bool guess, Fields* fields) {
    if (guess && fields->count(u"keySource") == 0) {
        const bool file = !text_of(value_in(*fields, u"legacyCsvPath")).empty();
        (*fields)[u"keySource"] = text_json(file ? u"csv" : u"managed");
    }
    for (const ProfileField& field : kProfileFields) {
        const auto stored = fields->find(field.key);
        const bool there = stored != fields->end();
        const Value value = there ? value_of(stored->second) : Value();
        int number = 0;
        Json form;
        switch (field.is) {
            case ProfileField::Is::Text: form = text_json(there ? text_of(value) : Text(field.missing)); break;
            case ProfileField::Is::Flag: form = flag_json(flag_of(value)); break;
            case ProfileField::Is::List:
                form = list_json(there ? elements_of(stored->second) : std::vector<Json>());
                break;
            case ProfileField::Is::Whole:
            default:
                if (!there) {
                    form = whole_json(field.missing[0] - u'0');
                } else {
                    form = int_of(value, &number) ? whole_json(number) : stored->second;
                }
                break;
        }
        (*fields)[field.key] = std::move(form);
    }
}

/* @p fields without what is no part of a record's content. */
Fields
content_of(Store store, const Fields& fields) {
    static const std::vector<const char16_t*> kLeftOut[] = {
        {u"uid", u"lastHeard", u"filePath", u"addedBy"},
        {u"uid", u"lastHeard", u"addedBy"},
        {u"uid", u"addedBy", u"compiled", u"runtimeRef", u"pastRuntimeRefs"}};
    Fields out = fields;
    for (const char16_t* const key : kLeftOut[static_cast<std::size_t>(store)]) {
        out.erase(key);
    }
    return out;
}

/* The value of the reference @p key of @p fields, which has none afterwards. */
Text
take_reference(const Text& key, Fields* fields) {
    const Text out = text_of(value_in(*fields, key.c_str()));
    (*fields)[key] = text_json(Text());
    return out;
}

/* The entries of the scan list @p fields that are read; none when its targets are those of a file. */
std::vector<Json>
entries_of(const Fields& fields) {
    const auto stored = fields.find(u"entries");
    return stored == fields.end() || text_of(value_in(fields, u"targetSource")) == u"csv" ? std::vector<Json>()
                                                                                          : elements_of(stored->second);
}

} // namespace

ImportCopy
import_copy(const dsd_import_record& record, const std::string& name) {
    ImportCopy out;
    out.record = record;
    out.record.bundle[0] = '\0';
    if (out.record.policy == DSD_RR_TG_POLICY_LEGACY) {
        out.record.policy =
            out.record.rr.partial_enc_as_de != 0 ? DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL : DSD_RR_TG_EXCLUDE_FULL;
    }
    std::string text = name;
    std::replace_if(
        text.begin(), text.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20U || c == 0x7F; }, ' ');
    dsd_import_record_set_name(&out.record, text.c_str());
    out.name = out.record.name;
    out.record.name[0] = '\0';
    return out;
}

dsd_import_record
record_by_field(Store store, const Fields& fields, const Text& key) {
    const auto keys = [&fields](const char16_t* hex) { return flag_of(value_in(fields, hex)) ? "keysHex" : "keysDec"; };
    static const std::map<Text, const char*> kKinds = {{u"chanCsvPath", "chan"},       {u"p25BandplanCsvPath", "iden"},
                                                       {u"srcCsvPath", "src"},         {u"groupCsvPath", "group"},
                                                       {u"targetsCsvPath", "targets"}, {u"mappingCsvPath", "tgkeys"},
                                                       {u"vendorCsvPath", "vertex"}};
    const auto kind = kKinds.find(key);
    const char* const name = kind != kKinds.end()       ? kind->second
                             : store == Store::Profiles ? keys(u"legacyCsvHex")
                                                        : keys(u"keyCsvHex");
    dsd_import_record out = {};
    (void)DSD_SNPRINTF(out.rr.kind, sizeof out.rr.kind, "%s", name);
    out.rr.partial_enc_as_de = 1;
    out.policy = DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL;
    return out;
}

Text
title_of(Store store, const Fields& fields) {
    return text_of(value_in(fields, store == Store::Profiles ? u"label" : u"name"));
}

SameContent::Match
SameContent::imports(std::size_t theirs, std::size_t ours) {
    const ImportCopy& a = m_backup.imports[theirs];
    const ImportCopy& b = m_here.imports[ours];
    if (!same_description(a, b)) { /* as nearly all are: not noted */
        return Match::No;
    }
    const auto pair = std::make_pair(theirs, ours);
    const auto known = m_imports.find(pair);
    if (known != m_imports.end()) {
        return known->second;
    }
    Match match = match_bytes(a.file, b.file, std::strcmp(a.record.rr.kind, "group") == 0);
    if (match != Match::No
        && !std::equal(a.companions.begin(), a.companions.end(), b.companions.begin(), b.companions.end(),
                       [](const Companion& x, const Companion& y) {
                           return match_bytes(x.file, y.file, false) == Match::Equal;
                       })) {
        match = Match::No;
    }
    if (match != Match::No) {
        m_relied_on.insert(ours);
    }
    m_imports.emplace(pair, match);
    return match;
}

/* Two paths of which one or both lead to no import are never the same file. */
bool
SameContent::files(const Text& theirs, const Text& ours) {
    const auto a = m_backup.places.find(theirs);
    const auto b = m_here.places.find(ours);
    return a != m_backup.places.end() && b != m_here.places.end() && a->second.companion == b->second.companion
           && imports(a->second.import, b->second.import) != Match::No;
}

bool
SameContent::leads_to_same(const Pair& pair) {
    if (pair.theirs.empty() || pair.ours.empty()) {
        const bool not_carried = pair.to == Pair::To::File && m_here.elsewhere.count(pair.ours) != 0;
        return pair.theirs.empty() && (pair.ours.empty() || not_carried);
    }
    if (pair.to == Pair::To::File) {
        return files(pair.theirs, pair.ours);
    }
    const Store store = pair.to == Pair::To::System ? Store::Systems : Store::Profiles;
    const Row* const a = find_row(m_backup.of(store), store, pair.theirs);
    const Row* const b = find_row(m_here.of(store), store, pair.ours);
    return a != nullptr && b != nullptr ? records(store, *a, *b) : a == b;
}

/* Takes the references out of both, puts them into @p pairs, and compares what is left. */
bool
SameContent::same_but_for(Store store, const Row& theirs, const Row& ours, std::vector<Pair>* pairs) {
    Fields a = content_of(store, theirs.fields);
    Fields b = content_of(store, ours.fields);
    if (store == Store::Profiles) {
        const bool guess = a.count(u"keySource") != b.count(u"keySource");
        put_profile_in_one_form(guess, &a);
        put_profile_in_one_form(guess, &b);
    }
    const auto take = [pairs](Pair::To to, const Text& key, Fields* x, Fields* y) {
        const Text one = take_reference(key, x);
        pairs->push_back({to, one, take_reference(key, y)});
    };
    std::vector<NamedFile> named = files_of(store, a);
    const std::vector<NamedFile> more = files_of(store, b);
    named.insert(named.end(), more.begin(), more.end());
    for (const NamedFile& file : named) { /* the second time both are empty */
        take(Pair::To::File, file.key, &a, &b);
    }
    if (store == Store::Systems) {
        take(Pair::To::Profile, u"decryptionProfileUid", &a, &b);
    } else if (store == Store::ScanLists) {
        std::vector<Json> x = entries_of(a);
        std::vector<Json> y = entries_of(b);
        if (x.size() != y.size()) {
            return false;
        }
        for (std::size_t i = 0; i < x.size(); ++i) {
            Fields one = members_of(x[i]);
            Fields other = members_of(y[i]);
            one.erase(u"uid");
            other.erase(u"uid");
            take(Pair::To::System, u"systemUid", &one, &other);
            take(Pair::To::Profile, u"decryptionProfileUid", &one, &other);
            x[i] = object_json(one);
            y[i] = object_json(other);
        }
        a[u"entries"] = list_json(x);
        b[u"entries"] = list_json(y);
    }
    return differing_fields(store, a, b).empty();
}

bool
SameContent::records(Store store, const Row& theirs, const Row& ours) {
    std::vector<Pair> pairs;
    if (title_of(store, theirs.fields) != title_of(store, ours.fields)) {
        return false;
    }
    /* Where the references lead comes last: that reads files, which m_imports remembers. */
    return same_but_for(store, theirs, ours, &pairs)
           && std::all_of(pairs.begin(), pairs.end(), [this](const Pair& pair) { return leads_to_same(pair); });
}

} // namespace dsd_library
