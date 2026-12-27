// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/** @file The Signal search history in memory: shared immutable rows, found by detection, and the limits that decide
 * which of them are kept (#1052). Private to the store, which guards it. */
#ifndef DSD_NEO_APP_CONTROL_SIGNAL_SEARCH_HISTORY_H
#define DSD_NEO_APP_CONTROL_SIGNAL_SEARCH_HISTORY_H
#include <algorithm>
#include <cstddef>
#include <dsd-neo/runtime/signal_search.h>
#include <functional>
#include <iterator>
#include <list>
#include <memory>
#include <stdint.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace dsd_search_history {

/* A row never changes once made: an update is a new row in its place, so a copy of the history is a copy of pointers. */
using Row = std::shared_ptr<const dsd_signal_search_hit>;

/* The newest `rows` detections, none older than `days` days (0: any age). */
struct Limits {
    size_t rows = DSD_SEARCH_HISTORY_LIMIT;
    int days = 0;
};

inline bool
operator==(const Limits& a, const Limits& b) {
    return a.rows == b.rows && a.days == b.days;
}

/* Whether @p a can drop a row that @p b keeps. */
inline bool
stricter(const Limits& a, const Limits& b) {
    return a.rows < b.rows || (a.days != 0 && (b.days == 0 || a.days < b.days));
}

/* One age limit against one reading of the clock, for every row it judges. */
struct Age {
    int days = 0;
    uint64_t now_ms = 0;

    /* A detection with no start time, or one in the future (the clock was wrong), is kept. */
    bool
    expired(uint64_t started_ms) const {
        return days > 0 && started_ms != 0 && started_ms < now_ms
               && now_ms - started_ms > (uint64_t)days * UINT64_C(86400000);
    }
};

/* What names a detection: its session and its number there. */
using Key = std::pair<uint64_t, uint64_t>;

struct KeyHash {
    size_t
    operator()(const Key& key) const {
        return std::hash<uint64_t>()(key.first * UINT64_C(0x9E3779B97F4A7C15) ^ key.second);
    }
};

/* Each detection once, in the order they were last stored, as the journal holds them: an update takes its detection to
   the newest place, in memory as in the file, so both have their rows in one order. */
class Rows {
  public:
    Rows() = default;
    Rows(Rows&&) = default;
    Rows& operator=(Rows&&) = default;
    Rows(const Rows&) = delete; // the index names places in the list
    Rows& operator=(const Rows&) = delete;
    ~Rows() = default;

    size_t
    size() const {
        return at_.size();
    }

    bool
    empty() const {
        return at_.empty();
    }

    void
    clear() {
        slots_.clear();
        at_.clear();
        earliest_ = UINT64_MAX;
    }

    Row
    find(const dsd_signal_search_hit& hit) const {
        const auto found = at_.find(key_of(hit));
        return found == at_.end() ? Row() : found->second->row;
    }

    void
    put(const Row& row) {
        erase(*row);
        slots_.push_back(Slot{row, row->started_ms});
        at_.emplace(key_of(*row), std::prev(slots_.end()));
        if (row->started_ms != 0) {
            earliest_ = std::min(earliest_, row->started_ms);
        }
    }

    void
    erase(const dsd_signal_search_hit& hit) {
        const auto found = at_.find(key_of(hit));
        if (found != at_.end()) {
            (void)drop(found->second);
        }
    }

    /* Keeps what @p limits keep: none too old, then the newest. Returns the rows that went. */
    std::vector<Row>
    retain(const Limits& limits, uint64_t now_ms) {
        std::vector<Row> gone;
        const Age age{limits.days, now_ms};
        if (age.expired(earliest_)) {
            earliest_ = UINT64_MAX;
            for (auto at = slots_.begin(); at != slots_.end();) {
                if (age.expired(at->started_ms)) {
                    gone.push_back(at->row);
                    at = drop(at);
                } else {
                    earliest_ = std::min(earliest_, at->started_ms != 0 ? at->started_ms : UINT64_MAX);
                    ++at;
                }
            }
        }
        while (size() > limits.rows) {
            gone.push_back(slots_.front().row);
            (void)drop(slots_.begin());
        }
        return gone;
    }

    /* The rows retain() would keep, oldest first. */
    std::vector<Row>
    kept_by(const Limits& limits, uint64_t now_ms) const {
        const Age age{limits.days, now_ms};
        std::vector<Row> rows;
        for (auto at = slots_.rbegin(); at != slots_.rend() && rows.size() < limits.rows; ++at) {
            if (!age.expired(at->started_ms)) {
                rows.push_back(at->row);
            }
        }
        std::reverse(rows.begin(), rows.end());
        return rows;
    }

    /* Every row, oldest first. */
    std::vector<Row>
    all() const {
        return kept_by(Limits{size(), 0}, 0);
    }

    /* The newest @p most rows, newest first. */
    std::vector<Row>
    newest(size_t most) const {
        std::vector<Row> rows;
        rows.reserve(std::min(most, size()));
        for (auto at = slots_.rbegin(); at != slots_.rend() && rows.size() < most; ++at) {
            rows.push_back(at->row);
        }
        return rows;
    }

  private:
    /* The start time beside its row: judging ages reads no row. */
    struct Slot {
        Row row;
        uint64_t started_ms = 0;
    };

    using Slots = std::list<Slot>;

    static Key
    key_of(const dsd_signal_search_hit& hit) {
        return Key(hit.session_id, hit.hit_id);
    }

    Slots::iterator
    drop(Slots::iterator at) {
        at_.erase(key_of(*at->row));
        return slots_.erase(at);
    }

    Slots slots_;
    std::unordered_map<Key, Slots::iterator, KeyHash> at_;
    /* No dated row started before this: while it is not too old, no row is. */
    uint64_t earliest_ = UINT64_MAX;
};

} // namespace dsd_search_history
#endif
