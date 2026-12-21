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

#include "line_editor.hpp"
#include "printer.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <fstream>

#include <fcntl.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

namespace memoria::msql {

namespace {

constexpr size_t MaxHistory = 2000;

// History entries in the file: one a line, a newline in an entry as "\n" and
// a backslash as "\\".
std::string escape(std::string_view s)
{
    std::string r;
    for (char c: s) {
        if (c == '\\') r += "\\\\";
        else if (c == '\n') r += "\\n";
        else r += c;
    }
    return r;
}

std::string unescape(std::string_view s)
{
    std::string r;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            r += s[i + 1] == 'n' ? '\n' : s[i + 1];
            i++;
        }
        else {
            r += s[i];
        }
    }
    return r;
}

bool is_word(char c) noexcept
{
    return std::isalnum(uint8_t(c)) || c == '_' || uint8_t(c) >= 0x80;
}

// The start of the UTF-8 character before `pos`, and the end of the one at it.
size_t prev_char(const std::string& s, size_t pos) noexcept
{
    if (pos == 0) return 0;
    pos--;
    while (pos > 0 && (uint8_t(s[pos]) & 0xC0) == 0x80) pos--;
    return pos;
}

size_t next_char(const std::string& s, size_t pos) noexcept
{
    if (pos >= s.size()) return s.size();
    pos++;
    while (pos < s.size() && (uint8_t(s[pos]) & 0xC0) == 0x80) pos++;
    return pos;
}

}

struct LineEditor::Saved {
    termios t{};
};

LineEditor::LineEditor(std::FILE* in, std::FILE* out, std::string history_file):
    in_(in), out_(out), history_file_(std::move(history_file))
{
    tty_ = ::isatty(::fileno(in_)) && ::isatty(::fileno(out_));
    saved_ = new Saved();
    if (!history_file_.empty()) {
        std::ifstream f(history_file_);
        for (std::string l; std::getline(f, l);) {
            if (!l.empty()) history_.push_back(unescape(l));
        }
        if (history_.size() > MaxHistory) history_.erase(history_.begin(), history_.end() - MaxHistory);
    }
}

LineEditor::~LineEditor()
{
    raw_off();
    delete saved_;
}

void LineEditor::add_history(std::string_view entry)
{
    if (entry.empty() || (!history_.empty() && history_.back() == entry)) return;
    history_.emplace_back(entry);
    if (history_.size() > MaxHistory) history_.erase(history_.begin());
    if (!history_file_.empty()) {
        // Readable by its owner only (it can hold passwords, as psql's), and
        // replaced whole: a second msql never sees half a file (M-R10).
        std::string text;
        for (const auto& h: history_) text += escape(h) + "\n";
        const std::string tmp = history_file_ + ".tmp." + std::to_string(::getpid());
        const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd >= 0) {
            bool ok = true;
            for (std::size_t at = 0; ok && at < text.size();) {
                const ssize_t n = ::write(fd, text.data() + at, text.size() - at);
                if (n > 0) at += std::size_t(n);
                else if (n < 0 && errno == EINTR) continue;
                else ok = false;
            }
            ok = ::close(fd) == 0 && ok;
            if (!ok || ::rename(tmp.c_str(), history_file_.c_str()) != 0) ::unlink(tmp.c_str());
        }
    }
}

int LineEditor::columns() const
{
    winsize ws{};
    if (::ioctl(::fileno(out_), TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) return ws.ws_col;
    return 80;
}

int LineEditor::rows() const
{
    winsize ws{};
    if (::ioctl(::fileno(out_), TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0) return ws.ws_row;
    return 24;
}

bool LineEditor::raw_on()
{
    if (raw_) return true;
    if (::tcgetattr(::fileno(in_), &saved_->t) != 0) return false;
    termios raw = saved_->t;
    raw.c_iflag &= ~(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    raw.c_cflag |= CS8;
    raw.c_lflag &= ~(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (::tcsetattr(::fileno(in_), TCSAFLUSH, &raw) != 0) return false;
    raw_ = true;
    return true;
}

void LineEditor::raw_off()
{
    if (!raw_) return;
    ::tcsetattr(::fileno(in_), TCSAFLUSH, &saved_->t);
    raw_ = false;
}

int LineEditor::read_byte()
{
    unsigned char c;
    while (true) {
        const ssize_t n = ::read(::fileno(in_), &c, 1);
        if (n == 1) return c;
        if (n == 0) return -1;
        if (errno != EINTR) return -1;
    }
}

LineEditor::Status LineEditor::read(std::string_view prompt, std::string& line)
{
    line.clear();
    if (!tty_) {
        // Plainly: no prompt (psql prints none when its input is not a terminal).
        int c;
        bool any = false;
        while ((c = std::fgetc(in_)) != EOF) {
            any = true;
            if (c == '\n') return Status::line;
            line += char(c);
        }
        return any ? Status::line : Status::eof;
    }
    if (!raw_on()) {
        std::fputs(std::string(prompt).c_str(), out_);
        std::fflush(out_);
        char buf[4096];
        if (!std::fgets(buf, sizeof buf, in_)) return Status::eof;
        line = buf;
        if (!line.empty() && line.back() == '\n') line.pop_back();
        return Status::line;
    }
    const Status s = edit(prompt, line);
    raw_off();
    return s;
}

void LineEditor::refresh(std::string_view prompt, const std::string& buf, size_t pos)
{
    const size_t cols = size_t(columns());
    const size_t pw = display_width(prompt);
    // A window of the line around the cursor when it is wider than the terminal.
    size_t from = 0;
    auto width = [&](size_t a, size_t b) { return display_width(std::string_view(buf).substr(a, b - a)); };
    while (from < pos && pw + width(from, pos) >= cols) from = next_char(buf, from);
    size_t to = buf.size();
    while (to > pos && pw + width(from, to) >= cols) to = prev_char(buf, to);
    std::string s = "\r";
    s += prompt;
    s.append(buf, from, to - from);
    s += "\x1b[0K\r";
    const size_t at = pw + width(from, pos);
    if (at) s += "\x1b[" + std::to_string(at) + "C";
    std::fwrite(s.data(), 1, s.size(), out_);
    std::fflush(out_);
}

LineEditor::Status LineEditor::search(std::string& buf, size_t& pos)
{
    std::string q;
    size_t at = history_.size();   // the entry found
    auto find = [&](size_t before) -> size_t {
        for (size_t i = before; i-- > 0;) {
            if (history_[i].find(q) != std::string::npos) return i;
        }
        return history_.size();
    };
    while (true) {
        const std::string shown = at < history_.size() ? history_[at] : std::string();
        std::string flat = shown;
        std::replace(flat.begin(), flat.end(), '\n', ' ');
        const std::string prompt = "(reverse-i-search)`" + q + "': ";
        refresh(prompt, flat, flat.size());
        const int c = read_byte();
        if (c == -1) return Status::eof;
        if (c == 18) {   // Ctrl-R: the one before
            const size_t f = find(at);
            if (f < history_.size()) at = f;
            continue;
        }
        if (c == 127 || c == 8) {
            if (!q.empty()) q.pop_back();
            at = find(history_.size());
            continue;
        }
        if (c == 3 || c == 7) {   // Ctrl-C, Ctrl-G: back, unchanged
            return Status::line;
        }
        if (c >= 32 && c != 127) {
            q += char(c);
            at = find(at < history_.size() ? at + 1 : history_.size());
            continue;
        }
        // Any other key takes the entry found and acts on it.
        if (at < history_.size()) {
            buf = flat;
            pos = buf.size();
        }
        if (c == 13) return Status::interrupted;   // Enter: the caller submits (a marker)
        return Status::line;
    }
}

LineEditor::Status LineEditor::edit(std::string_view prompt, std::string& buf)
{
    size_t pos = 0;
    size_t hist = history_.size();
    std::string draft;
    refresh(prompt, buf, pos);
    auto newline = [&] { std::fputs("\r\n", out_); std::fflush(out_); };
    // Up and down the history; the line being written kept as the draft.
    auto move_history = [&](int dir) {
        if (dir < 0 && hist > 0) {
            if (hist == history_.size()) draft = buf;
            hist--;
        }
        else if (dir > 0 && hist < history_.size()) {
            hist++;
        }
        else {
            return;
        }
        buf = hist == history_.size() ? draft : history_[hist];
        std::replace(buf.begin(), buf.end(), '\n', ' ');
        pos = buf.size();
    };
    while (true) {
        const int c = read_byte();
        if (c == -1) {
            newline();
            return buf.empty() ? Status::eof : Status::line;
        }
        switch (c) {
            case 13: case 10:
                refresh(prompt, buf, buf.size());
                newline();
                return Status::line;
            case 3:   // Ctrl-C
                std::fputs("^C", out_);
                newline();
                buf.clear();
                return Status::interrupted;
            case 4:   // Ctrl-D: end on an empty line, else delete
                if (buf.empty()) {
                    newline();
                    return Status::eof;
                }
                if (pos < buf.size()) buf.erase(pos, next_char(buf, pos) - pos);
                break;
            case 127: case 8:
                if (pos > 0) {
                    const size_t p = prev_char(buf, pos);
                    buf.erase(p, pos - p);
                    pos = p;
                }
                break;
            case 1: pos = 0; break;            // Ctrl-A
            case 5: pos = buf.size(); break;   // Ctrl-E
            case 2: pos = prev_char(buf, pos); break;   // Ctrl-B
            case 6: pos = next_char(buf, pos); break;   // Ctrl-F
            case 11: buf.erase(pos); break;    // Ctrl-K
            case 21: buf.erase(0, pos); pos = 0; break;   // Ctrl-U
            case 23: {   // Ctrl-W: the word before
                size_t p = pos;
                while (p > 0 && buf[p - 1] == ' ') p--;
                while (p > 0 && buf[p - 1] != ' ') p--;
                buf.erase(p, pos - p);
                pos = p;
                break;
            }
            case 20:   // Ctrl-T: swap
                if (pos > 0 && buf.size() > 1) {
                    if (pos == buf.size()) pos--;
                    std::swap(buf[pos - 1], buf[pos]);
                    pos++;
                }
                break;
            case 12:   // Ctrl-L
                std::fputs("\x1b[H\x1b[2J", out_);
                break;
            case 16: move_history(-1); break;   // Ctrl-P
            case 14: move_history(1); break;    // Ctrl-N
            case 18: {   // Ctrl-R
                const Status s = search(buf, pos);
                if (s == Status::eof) return s;
                if (s == Status::interrupted) {   // Enter in the search
                    refresh(prompt, buf, buf.size());
                    newline();
                    return Status::line;
                }
                break;
            }
            case 9:   // Tab: spaces
                buf.insert(pos, "    ");
                pos += 4;
                break;
            case 27: {   // escape sequences
                const int a = read_byte();
                if (a == 'b' || a == 'f') {   // Alt-B, Alt-F: words
                    if (a == 'b') {
                        while (pos > 0 && !is_word(buf[pos - 1])) pos--;
                        while (pos > 0 && is_word(buf[pos - 1])) pos--;
                    }
                    else {
                        while (pos < buf.size() && !is_word(buf[pos])) pos++;
                        while (pos < buf.size() && is_word(buf[pos])) pos++;
                    }
                    break;
                }
                if (a != '[' && a != 'O') break;
                const int b = read_byte();
                int dir = 0;
                if (b >= '0' && b <= '9') {
                    std::string num(1, char(b));
                    int t;
                    while ((t = read_byte()) != -1 && ((t >= '0' && t <= '9') || t == ';')) num += char(t);
                    if (t == '~') {
                        if (num == "3" && pos < buf.size()) buf.erase(pos, next_char(buf, pos) - pos);
                        else if (num == "1" || num == "7") pos = 0;
                        else if (num == "4" || num == "8") pos = buf.size();
                    }
                    else if (num == "1;5" || num == "1;3") {   // Ctrl/Alt-arrows: words
                        if (t == 'D') {
                            while (pos > 0 && !is_word(buf[pos - 1])) pos--;
                            while (pos > 0 && is_word(buf[pos - 1])) pos--;
                        }
                        else if (t == 'C') {
                            while (pos < buf.size() && !is_word(buf[pos])) pos++;
                            while (pos < buf.size() && is_word(buf[pos])) pos++;
                        }
                    }
                    break;
                }
                switch (b) {
                    case 'A': dir = -1; break;
                    case 'B': dir = 1; break;
                    case 'C': pos = next_char(buf, pos); break;
                    case 'D': pos = prev_char(buf, pos); break;
                    case 'H': pos = 0; break;
                    case 'F': pos = buf.size(); break;
                    default: break;
                }
                if (dir) move_history(dir);
                break;
            }
            default:
                if (c >= 32) {
                    buf.insert(buf.begin() + std::ptrdiff_t(pos), char(c));
                    pos++;
                }
                break;
        }
        refresh(prompt, buf, pos);
    }
}

}
