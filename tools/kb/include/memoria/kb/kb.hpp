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

// The solutions knowledge base (docs/solutions-kb-design.md): entries in kb/,
// anchors in the code, the checks between them, and the commands of the kb tool.

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::kb {

namespace fs = std::filesystem;

enum class Severity { error, warning };

// One finding of a check: what, where (a path relative to the root, a line from
// 1, 0 for the whole file), and the lines that say how to fix it.
struct Finding {
    std::string code;       // "K1" .. "K11"
    Severity severity{Severity::error};
    std::string file;
    std::size_t line{};
    std::string message;
    std::vector<std::string> hints;
};

// The tree's configuration, kb/kb.writ: the directories scanned for anchors and
// references, those left out, and the pages of kb/ that are not entries.
struct Config {
    std::vector<std::string> scan;
    std::vector<std::string> exclude;
    std::vector<std::string> pages;
};

// An anchor defined in the tree: a name and the text it covers.
struct Anchor {
    std::string name;
    std::string file;
    std::size_t line{};         // the anchor's comment
    std::size_t begin_line{};   // the covered text, lines from 1, inclusive
    std::size_t end_line{};
    std::string stamp;          // 16 hex digits; empty when it covers nothing
};

// A reference from the code to an entry.
struct EntryRef {
    std::string id;
    std::string file;
    std::size_t line{};
};

// A key of a map in Writ text: where it is and where its value is (offsets).
struct KeySpan {
    std::string key;
    std::size_t key_pos{};
    std::size_t value_begin{};
    std::size_t value_end{};
};

struct NamedLine {
    std::string name;
    std::size_t line{};
};

// An entry, kb/<id>.md: its file, its header (the first fenced `writ` block) and
// the fields the checks read. `valid` is false when the header did not parse or
// broke the schema (its findings say how); the other fields are then partial.
struct Entry {
    std::string id;
    std::string file;
    std::string text;               // the whole file
    std::size_t header_begin{};     // offsets of the header's Writ text in `text`
    std::size_t header_end{};
    std::size_t header_line{};      // the line of the header's first character
    std::size_t body_line{};        // the first line after the header's fence
    bool valid{};

    std::string status;
    std::string reviewed;
    std::string stamped_at;
    struct AnchorRef { std::string name; std::string stamp; std::size_t line{}; };
    std::vector<AnchorRef> anchors;
    std::vector<NamedLine> docs;
    std::vector<NamedLine> examples;
    std::vector<NamedLine> related;
    struct Evidence {
        std::string name;
        std::size_t line{};
        std::string value;          // the value and unit as `kb show` prints them
        std::vector<std::string> anchors;
    };
    std::vector<Evidence> evidence;
};

// The loaded tree: the root, the configuration, every anchor, reference and
// entry, and what loading found wrong.
struct Tree {
    fs::path root;
    Config config;
    std::vector<Anchor> anchors;
    std::vector<EntryRef> refs;
    std::vector<Entry> entries;
    std::vector<Finding> findings;

    const Anchor* anchor(std::string_view name) const;
    const Entry* entry(std::string_view id) const;
};

// The root: `start` or its nearest parent holding kb/kb.writ.
std::optional<fs::path> find_root(const fs::path& start);

// Loads the tree under `root`. Problems become findings; nothing throws.
Tree load(const fs::path& root);

// Every check of docs/solutions-kb-design.md, section 5, over a loaded tree,
// with the findings of loading. Sorted by file and line.
std::vector<Finding> check(const Tree& tree);

// The findings as the tool prints them.
std::string format(const std::vector<Finding>& findings);
bool has_errors(const std::vector<Finding>& findings);

// --- The pieces, exposed for tests and for the commands ---------------------

// Code text with comments blanked to spaces (offsets kept) and string contents
// kept: what the brace scanner and the scan of a Writ map's entries read.
std::string blank_comments(std::string_view text, bool cpp);

// The stamp of a text: SHA-256 of its normalized form, first 16 hex digits.
std::string stamp_of(std::string_view normalized);

// Normalized code: comments removed, runs of whitespace one space, trimmed.
std::string normalize_code(std::string_view text);
// Normalized Markdown: HTML comments removed, whitespace collapsed, trimmed.
std::string normalize_markdown(std::string_view text);

// The extent of the declaration that starts at `offset` in C++ `text`: the
// offset one past its end, or `offset` when there is none.
std::size_t declaration_end(std::string_view text, std::size_t offset);

// The entries of the Writ map whose '{' is at `open` in `text` (comments blanked).
std::vector<KeySpan> map_entries(std::string_view text, std::size_t open);

std::size_t line_of(std::string_view text, std::size_t offset);

// --- Commands ----------------------------------------------------------------

struct CommandResult {
    int status{};
    std::string out;
    std::string err;
};

CommandResult cmd_check(const Tree& tree);
CommandResult cmd_anchors(const Tree& tree, std::string_view pattern);
CommandResult cmd_who(const Tree& tree, std::string_view what);
CommandResult cmd_show(const Tree& tree, std::string_view id);
CommandResult cmd_stamp(const Tree& tree, std::string_view id, const std::vector<std::string>& names,
                        std::string_view today, std::string_view head);
CommandResult cmd_diff(const Tree& tree, std::string_view id);
CommandResult cmd_new(const Tree& tree, std::string_view id, std::string_view today);

// Today as YYYY-MM-DD (UTC), and the short id of HEAD in the root's repository
// (empty outside one).
std::string today();
std::string git_head(const fs::path& root);

}
