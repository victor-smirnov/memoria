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

// Where the statements of msql's input end (psql's lexer, the part a shell
// needs): a ';' outside strings ('...', E'...', "...", $tag$...$tag$),
// comments (--, nested /* */) and parentheses ends a statement.

#include <string>
#include <string_view>
#include <vector>

namespace memoria::msql {

class Scanner {
public:
    // Text appended (a line with its newline); the statements it completes,
    // each with its ';', taken out of the buffer.
    std::vector<std::string> feed(std::string_view text);

    // The text not yet a statement.
    const std::string& pending() const noexcept { return buf_; }
    bool empty() const noexcept;
    void reset();

    // psql's %R: '=' at a statement's start, '-' within one, the open
    // quote's char (' " $), '*' in a comment, '(' in parentheses.
    char state() const noexcept;

private:
    enum class In { none, quote, equote, ident, dollar, line_comment, block_comment };

    std::string buf_;
    size_t scanned_{};
    In in_{In::none};
    int depth_{};          // block comments' nesting
    int parens_{};
    std::string tag_;      // the dollar quote's
    bool content_{};       // a character not a space nor in a comment
};

}
