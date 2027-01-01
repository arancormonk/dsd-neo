// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/** @file
 * @brief The numbered list of what can be started, as text, and what an answer to it means. Nothing here reads or
 * prints. */

#ifndef DSD_NEO_APPS_DSD_CLI_START_PROMPT_H_
#define DSD_NEO_APPS_DSD_CLI_START_PROMPT_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace dsd_library {
struct StartEntry;
}

namespace dsd_cli {

/** What to do after an answer. */
enum class Chosen {
    /** StartPrompt::page() has the reason or the new page, and the question comes again. */
    AskAgain,
    /** The entry at StartPrompt::choice(). */
    Entry,
    /** Something that is not in the list. */
    SomethingNew
};

/** @brief The character at @p at in the UTF-8 @p text, and @p at behind it. A byte that is part of none counts as
 * one. */
std::uint32_t next_character(const std::string& text, std::size_t* at);

class StartPrompt {
  public:
    /** How many lines of entries come at a time, unless the first one has more by itself. */
    static constexpr std::size_t kPage = 20;
    /** No line of an entry is wider, unless its reason alone is, or its number has more than four digits. */
    static constexpr int kWidth = 80;

    /** How many columns a character takes on the screen; 0 for one that joins the one before it. */
    using Columns = std::function<int(std::uint32_t scalar)>;

    /** @param entries Not empty, and there for as long as this is.
     *  @param now Seconds since 1970. */
    StartPrompt(const std::vector<dsd_library::StartEntry>& entries, std::int64_t now, Columns columns);

    /** @brief What to print before the question, in UTF-8: whole lines, without a control character but their ends. */
    const std::string&
    page() const {
        return m_text;
    }

    /** @brief Takes the line @p typed, in UTF-8. */
    Chosen answer(const std::string& typed);

    /** @brief The place in the entries that was chosen. */
    std::size_t
    choice() const {
        return m_choice;
    }

  private:
    /** Shows the lines from m_first on again, after the whole lines @p said. */
    void show_page(const std::string& said);
    Chosen choose(std::size_t place);
    std::string line_of(std::size_t place) const;
    std::string name_of(const dsd_library::StartEntry& entry, int width) const;
    std::string short_text(const std::string& text) const;
    std::size_t rows_of(const std::string& text) const;
    std::string fitted(const std::string& text, int width) const;
    int width_of(const std::string& text) const;

    const std::vector<dsd_library::StartEntry>& m_entries;
    std::int64_t m_now;
    Columns m_columns;
    int m_decimals = 4;
    /** The places that are listed now, where the page on the screen begins in them, and where it ends. */
    std::vector<std::size_t> m_listed;
    std::size_t m_first = 0;
    std::size_t m_shown = 0;
    std::size_t m_choice = 0;
    /** What an empty line is for. */
    std::size_t m_enter = 0;
    std::string m_search;
    std::string m_text;
};

} // namespace dsd_cli

#endif /* DSD_NEO_APPS_DSD_CLI_START_PROMPT_H_ */
