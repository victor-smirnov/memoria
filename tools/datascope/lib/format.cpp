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

#include <memoria/datascope/format.hpp>
#include <memoria/datascope/json.hpp>

#include <cstdio>

namespace memoria::datascope {

using introspect::Value;
using introspect::ValueType;

std::optional<Format> parse_format(std::string_view name) {
    if (name == "table") return Format::table;
    if (name == "jsonl" || name == "json") return Format::jsonl;
    if (name == "csv") return Format::csv;
    return std::nullopt;
}

std::string_view to_string(Format f) noexcept {
    switch (f) {
        case Format::table: return "table";
        case Format::jsonl: return "jsonl";
        case Format::csv: return "csv";
    }
    return "";
}

namespace {

// Display width in code points (no East Asian width tables: one column each).
std::size_t width(std::string_view s) {
    std::size_t n = 0;
    for (unsigned char c: s)
        if ((c & 0xC0) != 0x80) n++;
    return n;
}

std::string table_cell(const Value& v) {
    auto s = v.to_display();
    std::string out;
    for (unsigned char c: s) {
        if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\x%02x", c);
            out += buf;
        }
        else out += static_cast<char>(c);
    }
    return out;
}

class TablePrinter final: public ResultPrinter {
public:
    explicit TablePrinter(std::ostream& out): out_(out) {}

    void columns(const std::vector<std::string>& names) override {
        names_ = names;
        rows_.clear();
        numeric_.assign(names.size(), true);
        has_number_.assign(names.size(), false);
        widths_.clear();
        for (auto& n: names) widths_.push_back(width(n));
    }

    void row(const std::vector<Value>& values) override {
        std::vector<std::string> cells;
        for (std::size_t i = 0; i < values.size(); i++) {
            cells.push_back(table_cell(values[i]));
            widths_[i] = std::max(widths_[i], width(cells.back()));
            auto t = values[i].type();
            if (t == ValueType::integer || t == ValueType::real) has_number_[i] = true;
            else if (t != ValueType::null) numeric_[i] = false;
        }
        rows_.push_back(std::move(cells));
    }

    void end() override {
        line(names_, false);
        for (std::size_t i = 0; i < names_.size(); i++) {
            if (i) out_ << "  ";
            out_ << std::string(widths_[i], '-');
        }
        out_ << '\n';
        for (auto& r: rows_) line(r, true);
        out_ << '(' << rows_.size() << (rows_.size() == 1 ? " row)\n" : " rows)\n");
        out_.flush();
    }

private:
    void line(const std::vector<std::string>& cells, bool align) {
        std::string s;
        for (std::size_t i = 0; i < cells.size(); i++) {
            if (i) s += "  ";
            auto pad = std::string(widths_[i] - width(cells[i]), ' ');
            if (align && numeric_[i] && has_number_[i]) s += pad + cells[i];
            else if (i + 1 < cells.size()) s += cells[i] + pad;
            else s += cells[i];
        }
        while (!s.empty() && s.back() == ' ') s.pop_back();
        out_ << s << '\n';
    }

    std::ostream& out_;
    std::vector<std::string> names_;
    std::vector<std::vector<std::string>> rows_;
    std::vector<std::size_t> widths_;
    std::vector<bool> numeric_;      // no cell is text or bytes
    std::vector<bool> has_number_;   // some cell is a number
};

class JsonlPrinter final: public ResultPrinter {
public:
    explicit JsonlPrinter(std::ostream& out): out_(out) {}

    void columns(const std::vector<std::string>& names) override {
        keys_.clear();
        for (std::size_t i = 0; i < names.size(); i++) {
            std::size_t same = 0;
            for (std::size_t j = 0; j < i; j++) same += names[j] == names[i];
            keys_.push_back(same ? names[i] + ":" + std::to_string(same + 1) : names[i]);
        }
    }

    void row(const std::vector<Value>& values) override {
        JsonWriter w;
        w.begin_object();
        for (std::size_t i = 0; i < values.size(); i++) w.key(keys_[i]).value(values[i]);
        w.end_object();
        out_ << w.str() << '\n';
    }

    void end() override { out_.flush(); }

private:
    std::ostream& out_;
    std::vector<std::string> keys_;
};

class CsvPrinter final: public ResultPrinter {
public:
    explicit CsvPrinter(std::ostream& out): out_(out) {}

    void columns(const std::vector<std::string>& names) override {
        for (std::size_t i = 0; i < names.size(); i++) {
            if (i) out_ << ',';
            field(names[i]);
        }
        out_ << "\r\n";
    }

    void row(const std::vector<Value>& values) override {
        for (std::size_t i = 0; i < values.size(); i++) {
            if (i) out_ << ',';
            if (!values[i].is_null()) field(values[i].to_display());
        }
        out_ << "\r\n";
    }

    void end() override { out_.flush(); }

private:
    void field(std::string_view s) {
        if (s.find_first_of(",\"\r\n") == std::string_view::npos) {
            out_ << s;
            return;
        }
        out_ << '"';
        for (char c: s) {
            if (c == '"') out_ << '"';
            out_ << c;
        }
        out_ << '"';
    }

    std::ostream& out_;
};

}

std::unique_ptr<ResultPrinter> make_printer(Format f, std::ostream& out) {
    switch (f) {
        case Format::table: return std::make_unique<TablePrinter>(out);
        case Format::jsonl: return std::make_unique<JsonlPrinter>(out);
        case Format::csv: return std::make_unique<CsvPrinter>(out);
    }
    return nullptr;
}

void describe(const introspect::Relation& r, std::ostream& out) {
    out << r.name() << ": " << r.doc() << '\n';
    std::size_t w = 0;
    for (auto& c: r.columns()) w = std::max(w, c.name.size());
    for (auto& c: r.columns()) {
        auto t = introspect::to_string(c.type);
        out << "  " << c.name << std::string(w - c.name.size() + 2, ' ') << t
            << std::string(12 - std::min<std::size_t>(t.size(), 11), ' ') << c.doc << '\n';
    }
    out << "  access patterns:\n";
    for (auto& p: r.access_patterns()) {
        out << "    {";
        bool first = true;
        for (auto i: p.bound.indices()) {
            if (!first) out << ", ";
            first = false;
            out << r.columns()[i].name;
        }
        out << "}  cost " << p.cost << ", rows " << p.rows << '\n';
    }
}

}
