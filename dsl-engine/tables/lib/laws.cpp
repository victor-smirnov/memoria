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

#include <memoria/tables/laws.hpp>
#include <memoria/tables/detail/writ_util.hpp>

#include <unordered_map>

namespace memoria::tables {

std::string LawReport::text() const
{
    std::string s;
    for (const auto& v: violations) {
        s += v;
        s += '\n';
    }
    return s;
}

namespace {

using RowSpan = std::span<const lw::AnyVal>;

std::string row_text(RowSpan row)
{
    std::string s = "(";
    for (size_t i = 0; i < row.size(); i++) {
        s += i ? ", " : "";
        s += value_text(row[i]);
    }
    return s + ")";
}

std::string bindings_text(const Schema& schema, const AccessPattern& p, const Bindings& b)
{
    std::string s = "{";
    for (auto c: b.eq_columns().indices()) {
        s += schema.columns[c].name + " = " + value_text(b.eq_value(c)) + " ";
    }
    if (p.range) {
        const auto& col = schema.columns[*p.range].name;
        if (b.lo()) {
            s += col + (b.lo()->inclusive ? " >= " : " > ") + value_text(b.lo()->value) + " ";
        }
        if (b.hi()) {
            s += col + (b.hi()->inclusive ? " <= " : " < ") + value_text(b.hi()->value) + " ";
        }
    }
    return s + "}";
}

uint64_t row_hash(RowSpan row, ColumnSet cols)
{
    uint64_t h = 0x9e3779b97f4a7c15ull;
    for (size_t i = 0; i < row.size(); i++) {
        if (cols.contains(uint32_t(i))) {
            h = (h ^ value_hash(row[i])) * 0x100000001b3ull;
        }
    }
    return h;
}

bool rows_equal(RowSpan a, RowSpan b, ColumnSet cols)
{
    for (size_t i = 0; i < a.size(); i++) {
        if (cols.contains(uint32_t(i)) && !value_equal(a[i], b[i])) {
            return false;
        }
    }
    return true;
}

ColumnSet all_columns(uint32_t arity)
{
    return ColumnSet::from_bits(arity >= 64 ? ~uint64_t{} : (uint64_t{1} << arity) - 1);
}

class Checker {
public:
    Checker(const Relation& r, const LawOptions& opt, LawReport& report):
        r_(r), schema_(r.schema()), opt_(opt), report_(report), all_(all_columns(schema_.arity()))
    {
        auto doc = lw::WritCtr::make(4096);
        if (!doc) {
            panic("law checker: {}", doc.error());
        }
        probes_doc_ = std::move(*doc);
    }

    void fail(std::string what) { report_.violations.push_back(r_.name() + ": " + std::move(what)); }

    // L0, L2: the two bags are equal; reports the first differences.
    void bag(const std::vector<RowSpan>& expected, const std::vector<RowSpan>& got, const std::string& where)
    {
        std::unordered_multimap<uint64_t, size_t> index;
        for (size_t i = 0; i < expected.size(); i++) {
            index.emplace(row_hash(expected[i], all_), i);
        }
        std::vector<bool> used(expected.size());
        size_t reports = 0;
        for (const auto& row: got) {
            auto [b, e] = index.equal_range(row_hash(row, all_));
            bool found = false;
            for (auto it = b; it != e; ++it) {
                if (!used[it->second] && rows_equal(expected[it->second], row, all_)) {
                    used[it->second] = true;
                    found = true;
                    break;
                }
            }
            if (!found && reports++ < opt_.max_reports) {
                fail(where + ": an extra row " + row_text(row));
            }
        }
        for (size_t i = 0; i < expected.size(); i++) {
            if (!used[i] && reports++ < opt_.max_reports) {
                fail(where + ": a missing row " + row_text(expected[i]));
            }
        }
    }

    // L1
    void types(const std::vector<RowSpan>& rows)
    {
        size_t reports = 0;
        for (const auto& row: rows) {
            for (uint32_t c = 0; c < schema_.arity(); c++) {
                const auto& col = schema_.columns[c];
                const bool bad_null = row[c].is_null() && !col.nullable;
                if ((bad_null || !holds(col.type, row[c], schema_.types.get())) && reports++ < opt_.max_reports) {
                    fail("L1: column '" + col.name + "' (" + col.type.to_string() +
                         (col.nullable ? "" : ", not null") + ") holds " + value_text(row[c]) +
                         " in row " + row_text(row));
                }
            }
        }
    }

    // L4
    void keys(const std::vector<RowSpan>& rows)
    {
        for (const auto& key: schema_.keys) {
            std::unordered_multimap<uint64_t, size_t> seen;
            size_t reports = 0;
            for (size_t i = 0; i < rows.size(); i++) {
                const uint64_t h = row_hash(rows[i], key);
                auto [b, e] = seen.equal_range(h);
                for (auto it = b; it != e; ++it) {
                    if (rows_equal(rows[it->second], rows[i], key) && reports++ < opt_.max_reports) {
                        fail("L4: key " + std::to_string(key.bits()) + " repeats in rows " +
                             row_text(rows[it->second]) + " and " + row_text(rows[i]));
                        break;
                    }
                }
                seen.emplace(h, i);
            }
        }
    }

    // L3
    void order(const AccessPattern& p, const std::vector<RowSpan>& got, const std::string& where)
    {
        if (!p.order) {
            return;
        }
        const Order& order = schema_.orders[*p.order];
        for (size_t i = 1; i < got.size(); i++) {
            for (const auto& k: order) {
                auto o = value_order(schema_.columns[k.column].type, got[i - 1][k.column], got[i][k.column]);
                if (!o) {
                    fail(where + ": L3: column '" + schema_.columns[k.column].name + "' has no order");
                    return;
                }
                const int d = k.desc ? -*o : *o;
                if (d < 0) {
                    break;
                }
                if (d > 0) {
                    fail(where + ": L3: row " + row_text(got[i]) + " comes after " + row_text(got[i - 1]));
                    return;
                }
            }
        }
    }

    // A value next to v, if the type has one: an integer + 1, a string with a
    // byte appended (between v and the strings above it).
    std::optional<lw::AnyVal> neighbor(const ColType& t, lw::AnyVal v)
    {
        if (v.is_null() || !t.is_scalar()) {
            return std::nullopt;
        }
        const auto& dt = t.datatype();
        lw::Arena& ar = probes_doc_.arena();
        Expected<lw::AnyVal> r = lw::AnyVal{};
        if (dt.form == WritForm::INT) {
            auto i = detail::i64_of(v);
            if (!i || *i == INT64_MAX) {
                return std::nullopt;
            }
            r = memoria::detail::dt_make_int(ar, *i + 1);
        }
        else if (dt.form == WritForm::STRING) {
            auto s = detail::str_of(v);
            if (!s) {
                return std::nullopt;
            }
            r = memoria::detail::dt_make_str(ar, std::string(*s) + '\x01');
        }
        else {
            return std::nullopt;
        }
        if (!r || !dt_holds(dt, *r)) {
            return std::nullopt;
        }
        return *r;
    }

    // L2 and L3 for pattern p.
    void pattern(uint32_t pi, const std::vector<RowSpan>& rows)
    {
        const AccessPattern& p = r_.patterns()[pi];
        std::vector<Bindings> probes;

        const size_t n = rows.size();
        const size_t step = std::max<size_t>(1, n / std::max<size_t>(1, opt_.probes));
        std::vector<size_t> picks;
        for (size_t i = 0; i < n && picks.size() < opt_.probes; i += step) {
            picks.push_back(i);
        }
        if (n > 0 && picks.back() != n - 1) {
            picks.push_back(n - 1);
        }

        const auto eqs = p.eq.indices();
        auto with_eqs = [&](RowSpan row, bool shifted) -> std::optional<Bindings> {
            Bindings b;
            for (size_t k = 0; k < eqs.size(); k++) {
                const uint32_t c = eqs[k];
                // The last eq column shifted to a value next to the row's.
                if (shifted && k + 1 == eqs.size()) {
                    auto nb = neighbor(schema_.columns[c].type, row[c]);
                    if (!nb) {
                        return std::nullopt;
                    }
                    b.eq(c, *nb);
                }
                else {
                    b.eq(c, row[c]);
                }
            }
            return b;
        };

        if (eqs.empty() && !p.range) {
            probes.emplace_back();
        }
        for (size_t i: picks) {
            const RowSpan row = rows[i];
            if (!eqs.empty()) {
                for (bool shifted: {false, true}) {
                    auto b = with_eqs(row, shifted);
                    if (b && !p.range) {
                        probes.push_back(std::move(*b));
                    }
                }
            }
            if (p.range) {
                const uint32_t c = *p.range;
                const RowSpan other = rows[picks[(i * 7 + 3) % picks.size()]];
                lw::AnyVal a = row[c], z = other[c];
                auto o = value_order(schema_.columns[c].type, a, z);
                if (o && *o > 0) {
                    std::swap(a, z);
                }
                auto base = with_eqs(row, false);
                if (!base) {
                    continue;
                }
                auto add = [&](auto&& f) { Bindings b = *base; f(b); probes.push_back(std::move(b)); };
                add([&](Bindings& b) { b.lo(a, true); });
                add([&](Bindings& b) { b.lo(a, false); });
                add([&](Bindings& b) { b.hi(z, false); });
                add([&](Bindings& b) { b.hi(z, true); });
                add([&](Bindings& b) { b.lo(a, true).hi(z, true); });
                add([&](Bindings& b) { b.lo(a, false).hi(z, false); });
                add([&](Bindings& b) { b.lo(z, true).hi(a, false); });
                if (auto nb = neighbor(schema_.columns[c].type, a)) {
                    add([&](Bindings& b) { b.lo(*nb, true).hi(z, true); });
                }
            }
        }
        if (p.range && n == 0) {
            probes.emplace_back();
        }

        for (const auto& b: probes) {
            const std::string where = "pattern " + std::to_string(pi) + " " + bindings_text(schema_, p, b);
            std::vector<RowSpan> expected;
            for (const auto& row: rows) {
                if (b.accepts(schema_, p.range, row)) {
                    expected.push_back(row);
                }
            }
            const RowSet got_set = collect(r_, pi, b);
            std::vector<RowSpan> got;
            for (size_t i = 0; i < got_set.size(); i++) {
                got.push_back(got_set.row(i));
            }
            bag(expected, got, where + ": L2");
            order(p, got, where);
        }
    }

    void run(const RowSet* model)
    {
        const auto scan = r_.scan_pattern();
        std::optional<RowSet> scanned;
        if (scan) {
            scanned.emplace(collect(r_, *scan));
        }
        else if (!model) {
            fail("no scan pattern and no model");
            return;
        }
        const RowSet& base = model ? *model : *scanned;
        std::vector<RowSpan> rows;
        for (size_t i = 0; i < base.size(); i++) {
            rows.push_back(base.row(i));
        }
        if (model && scanned) {
            std::vector<RowSpan> got;
            for (size_t i = 0; i < scanned->size(); i++) {
                got.push_back(scanned->row(i));
            }
            bag(rows, got, "L0: the scan against the model");
        }
        types(rows);
        keys(rows);
        for (uint32_t pi = 0; pi < r_.patterns().size(); pi++) {
            pattern(pi, rows);
        }
    }

private:
    const Relation& r_;
    const Schema& schema_;
    const LawOptions& opt_;
    LawReport& report_;
    ColumnSet all_;
    lw::WritCtr probes_doc_;
};

// L5 comparisons.
void compare(LawReport& rep, const std::string& where, const RowType& a, const RowType& b)
{
    if (a.name() != b.name() || a.next_id() != b.next_id() || a.columns().size() != b.columns().size()) {
        rep.violations.push_back("L5: " + where + ": name, next_id or column count differ");
        return;
    }
    for (size_t i = 0; i < a.columns().size(); i++) {
        const auto& x = a.columns()[i];
        const auto& y = b.columns()[i];
        if (x.id != y.id || x.name != y.name || !(x.type == y.type) || x.nullable != y.nullable ||
            x.live != y.live || !value_equal(x.default_value(), y.default_value())) {
            rep.violations.push_back("L5: " + where + ": column '" + x.name + "' differs");
        }
    }
}

}

LawReport check_relation(const Relation& r, const LawOptions& opt)
{
    LawReport rep;
    Checker(r, opt, rep).run(nullptr);
    return rep;
}

LawReport check_relation(const Relation& r, const RowSet& model, const LawOptions& opt)
{
    LawReport rep;
    Checker(r, opt, rep).run(&model);
    return rep;
}

LawReport check_header(const TableHeader& h)
{
    LawReport rep;
    auto doc = encode(h);
    if (!doc) {
        rep.violations.push_back("L5: encode: " + to_string(doc.error()));
        return rep;
    }
    auto back = decode(*doc);
    if (!back) {
        rep.violations.push_back("L5: decode: " + to_string(back.error()));
        return rep;
    }
    compare(rep, "the table's row type", h.row(), back->row());
    if (h.types().size() != back->types().size()) {
        rep.violations.push_back("L5: row type count differs");
    }
    else {
        for (size_t i = 0; i < h.types().size(); i++) {
            compare(rep, "row type " + std::to_string(i), h.type(uint32_t(i)), back->type(uint32_t(i)));
        }
    }
    if (h.primary_key != back->primary_key || h.unique_keys != back->unique_keys || h.orders != back->orders ||
        h.row_count != back->row_count || h.version != back->version) {
        rep.violations.push_back("L5: keys, orders or facts differ");
    }
    return rep;
}

}
