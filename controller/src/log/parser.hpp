// SPDX-License-Identifier: Apache-2.0 AND MIT
// SPDX-FileCopyrightText: 2026 Victor Zhang
// SPDX-FileCopyrightText: 2019 assetto-corsa-web (accweb contributors)
//
// Streaming parser for ACC dedicated-server log lines.
//
// Origin: ported from accweb's Go log parser
// (internal/pkg/server_manager/events/logparser/logparser.go) — accweb is
// MIT-licensed; the full permission notice rides along in /NOTICE. This
// file is jointly Apache-2.0 (new code) and MIT (the derived regex set).
//
// Threading: Parser is *immutable after construction* — all regex objects are
// built in the constructor and never mutated again. Multiple threads may call
// `parseLine()` on the same Parser concurrently. The std::regex itself is
// thread-safe for `regex_search` per the standard (subject to libstdc++'s
// guarantee on the embedded NFA, which holds).
//
// Encoding: callers must hand us UTF-8. The accweb Go pipeline runs
// helper.NormalizeEncoding() upstream of its log parser; the equivalent
// belongs in the I/O layer of this project (file reader / pty bridge), *not*
// inside the regex engine. See README in this directory for the contract.

#pragma once

#include "events.hpp"

#include <istream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace acc::log {

class Parser {
public:
    Parser();
    ~Parser();

    Parser(const Parser&)            = delete;
    Parser& operator=(const Parser&) = delete;
    Parser(Parser&&) noexcept;
    Parser& operator=(Parser&&) noexcept;

    // Attempt to parse a single line. Returns nullopt if no matcher applied.
    //
    // The input is treated as a single line — trailing "\r" / "\n" are
    // trimmed for the caller's convenience, but embedded newlines mid-line
    // will cause non-matches (callers should split by '\n' first).
    [[nodiscard]] std::optional<LogEvent> parseLine(std::string_view line) const;

    // Batch convenience: parse every line in `lines`, dropping non-matches.
    [[nodiscard]] std::vector<LogEvent> parseLines(
        const std::vector<std::string>& lines) const;

    // Drain an istream: read line-by-line, returning every matched event in
    // order. Stops at EOF or stream failure.
    [[nodiscard]] std::vector<LogEvent> parseStream(std::istream& in) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace acc::log
