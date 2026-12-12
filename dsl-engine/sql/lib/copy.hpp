// Copyright 2026 Ralph Montague
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#pragma once

// COPY (docs/sql-copy-design.md): PostgreSQL's copy.c options and copyto.c's
// output, ported.

#include "engine.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::sql {

enum class CopyFormat: uint8_t { text, csv, binary, json };
enum class CopyOnError: uint8_t { stop, ignore, set_null };
enum class CopyVerbosity: uint8_t { silent, default_, verbose };

// CopyFormatOptions: what ProcessCopyOptions makes of a COPY's options.
struct CopyOptions {
    CopyFormat format{CopyFormat::text};
    bool freeze{};
    char delim{'\t'};
    std::string null_print{"\\N"};
    std::optional<std::string> default_print;
    int header{};                       // 0 none, 1 one line, n > 1 lines skipped (FROM), -1 MATCH
    char quote{'"'};
    char escape{'"'};
    bool force_quote_all{};
    std::vector<std::string> force_quote;
    bool force_notnull_all{};
    std::vector<std::string> force_notnull;
    bool force_null_all{};
    std::vector<std::string> force_null;
    bool force_array{};
    CopyOnError on_error{CopyOnError::stop};
    CopyVerbosity log_verbosity{CopyVerbosity::default_};
    int64_t reject_limit{};
};

inline constexpr int CopyHeaderMatch = -1;

// ProcessCopyOptions, its checks and errors (a misplaced option's at its position).
Expected<CopyOptions> copy_options(const ast::CopyDef& c, bool from);

// COPY FROM's reader (copyfromparse.c): lines from a stream of chunks, a
// line's fields in the text or CSV format.
class CopyReader {
public:
    using Source = std::function<Expected<std::optional<std::string_view>>()>;
    CopyReader(const CopyOptions& o, Source in): o_(o), in_(std::move(in)) {}

    // CopyReadLine: the next line, its end stripped, in `line`; true when the
    // data ended (the end-of-copy marker, or the stream's end: `line` may hold
    // a last line without its newline).
    Expected<bool> read_line();
    // CopyReadAttributesText or CopyReadAttributesCSV: the line's fields; with
    // `columns` 0 only an empty line is one.
    Expected<size_t> split(size_t columns);
    // A field: nullopt for NULL (the null string); `is_default` the DEFAULT marker.
    std::optional<std::string_view> field(size_t i) const;
    bool is_default(size_t i) const { return fields_[i].def; }
    // The rest of the stream read and dropped (after the end-of-copy marker).
    Expected<void> drain();
    // FORMAT binary: up to `n` bytes appended to `out`; fewer at the stream's end.
    Expected<size_t> read_raw(size_t n, std::string& out);

    std::string line;
    uint64_t lineno{};
    bool line_valid{};   // `line` is the current line (an error's CONTEXT quotes it)

private:
    Expected<bool> ensure(size_t n);   // n bytes from at_; false: the stream ended first

    const CopyOptions& o_;
    Source in_;
    std::string buf_;
    size_t at_{};
    bool eof_{};
    bool ended_{};                     // the end-of-copy marker seen
    enum class Eol: uint8_t { unknown, nl, cr, crnl } eol_{Eol::unknown};
    std::string attrs_;
    // A line's fields: their bytes in attrs_ (C5: one vector, not three).
    struct Field {
        size_t at, size;
        bool null, def;
    };
    std::vector<Field> fields_;
};

// CopyLimitPrintoutLength: a value or line for a CONTEXT, 100 bytes at most
// (a character not cut) and "...".
std::string copy_printout(std::string_view s);

// CopyAttributeOutText: a value in the text format, its specials escaped.
void copy_out_text(std::string& out, std::string_view s, char delim);
// CopyAttributeOutCSV: a value in CSV, quoted when it needs (or `force`).
void copy_out_csv(std::string& out, std::string_view s, const CopyOptions& o, bool force, bool single_column);

}
