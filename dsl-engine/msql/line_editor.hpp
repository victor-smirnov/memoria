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

// msql's line editor (docs/msql-design.md, M5): our own, as GNU readline is
// GPL. On a terminal: raw mode, a line scrolled horizontally when wider than
// the terminal, moves by character and word, Home/End, Ctrl-A/E/B/F/K/U/W/L/T,
// Delete/Backspace, history (Up/Down, Ctrl-P/N, Ctrl-R search), Ctrl-C drops
// the line, Ctrl-D on an empty line ends. Elsewhere it reads lines plainly.

#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::msql {

class LineEditor {
public:
    enum class Status { line, interrupted, eof };

    // `history_file` empty: no history kept across runs.
    LineEditor(std::FILE* in, std::FILE* out, std::string history_file);
    ~LineEditor();

    LineEditor(const LineEditor&) = delete;
    LineEditor& operator=(const LineEditor&) = delete;

    bool interactive() const noexcept { return tty_; }

    Status read(std::string_view prompt, std::string& line);

    // An entry of history (a statement, its lines joined); saved at once.
    void add_history(std::string_view entry);
    const std::vector<std::string>& history() const noexcept { return history_; }

    // The terminal's columns and rows (80 x 24 when they cannot be read).
    int columns() const;
    int rows() const;

private:
    Status edit(std::string_view prompt, std::string& line);
    bool raw_on();
    void raw_off();
    void refresh(std::string_view prompt, const std::string& buf, size_t pos);
    int read_byte();
    Status search(std::string& buf, size_t& pos);

    std::FILE* in_;
    std::FILE* out_;
    std::string history_file_;
    std::vector<std::string> history_;
    bool tty_{};
    bool raw_{};
    struct Saved;
    Saved* saved_{};
};

}
