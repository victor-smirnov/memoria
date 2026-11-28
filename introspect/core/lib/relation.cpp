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

#include <memoria/introspect/catalog.hpp>
#include <memoria/introspect/relation.hpp>

#include <memoria/core/tools/assert.hpp>

#include <stdexcept>

namespace memoria::introspect {

namespace {

struct EmptyCursor {
    bool next() { return false; }
    Value column(std::size_t) const { return {}; }
};

struct RowsCursor {
    std::vector<std::vector<Value>> rows;
    std::size_t pos = 0;
    bool started = false;

    bool next() {
        if (started) pos++;
        started = true;
        return pos < rows.size();
    }
    Value column(std::size_t i) const { return rows[pos][i]; }
};

// Filters an inner cursor on the bindings the inner pattern did not take.
class FilterCursor {
public:
    FilterCursor(std::unique_ptr<Cursor> inner, Bindings residual):
        inner_(std::move(inner)), residual_(std::move(residual)) {}

    bool next() {
        while (inner_->next()) {
            bool ok = true;
            for (auto& b: residual_.items())
                if (!residual_.accepts(b.column, inner_->column(b.column))) { ok = false; break; }
            if (ok) return true;
        }
        return false;
    }
    Value column(std::size_t i) const { return inner_->column(i); }

private:
    std::unique_ptr<Cursor> inner_;
    Bindings residual_;
};

// Runs every step of a relation's cursor inside an AssertionScope, so that a
// container assertion on corrupt data throws AssertionFailure, which the
// relation turns into an error value, instead of terminating the process.
class GuardedCursor final: public Cursor {
public:
    explicit GuardedCursor(std::unique_ptr<Cursor> inner): inner_(std::move(inner)) {}
    ~GuardedCursor() override {
        AssertionScope scope;
        inner_.reset();
    }
    bool next() override {
        AssertionScope scope;
        return inner_->next();
    }
    Value column(std::size_t i) const override {
        AssertionScope scope;
        return inner_->column(i);
    }

private:
    std::unique_ptr<Cursor> inner_;
};

}

std::unique_ptr<Cursor> empty_cursor() { return make_cursor(EmptyCursor{}); }

std::unique_ptr<Cursor> rows_cursor(std::vector<std::vector<Value>> rows) {
    return make_cursor(RowsCursor{std::move(rows)});
}

Relation::Relation(RelationInfo info, OpenFn open): info_(std::move(info)), open_(std::move(open)) {
    auto fail = [&](const std::string& msg) { throw std::invalid_argument("relation " + info_.name + ": " + msg); };
    if (info_.name.empty()) throw std::invalid_argument("relation without a name");
    if (info_.columns.size() > ColumnSet::max_columns) fail("more than 64 columns");
    if (!open_) fail("no open function");
    for (std::size_t i = 0; i < info_.columns.size(); i++) {
        if (info_.columns[i].name.empty()) fail("a column without a name");
        if (info_.columns[i].type == ValueType::null) fail("column " + info_.columns[i].name + " has type null");
        for (std::size_t j = 0; j < i; j++)
            if (info_.columns[i].name == info_.columns[j].name) fail("duplicate column " + info_.columns[i].name);
    }
    auto all = ColumnSet::from_bits(info_.columns.size() == 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << info_.columns.size()) - 1);
    for (auto& p: info_.access_patterns) {
        if (!p.bound.subset_of(all)) fail("an access pattern over a column that does not exist");
        if (!(p.cost >= 0)) fail("an access pattern with a negative cost");
    }
    if (info_.access_patterns.empty()) fail("no access patterns");
}

std::optional<std::size_t> Relation::column_index(std::string_view name) const noexcept {
    for (std::size_t i = 0; i < info_.columns.size(); i++)
        if (info_.columns[i].name == name) return i;
    return std::nullopt;
}

std::optional<std::size_t> Relation::pattern_for(ColumnSet bound) const noexcept {
    for (std::size_t i = 0; i < info_.access_patterns.size(); i++)
        if (info_.access_patterns[i].bound == bound) return i;
    return std::nullopt;
}

std::optional<std::size_t> Relation::best_pattern(ColumnSet available) const noexcept {
    std::optional<std::size_t> best;
    for (std::size_t i = 0; i < info_.access_patterns.size(); i++) {
        auto& p = info_.access_patterns[i];
        if (!p.bound.subset_of(available)) continue;
        if (!best || p.cost < info_.access_patterns[*best].cost) best = i;
    }
    return best;
}

std::unique_ptr<Cursor> Relation::open(const Bindings& b) const {
    if (!pattern_for(b.bound()))
        throw std::invalid_argument("relation " + info_.name + ": the bound columns match no access pattern");
    for (auto& x: b.items())
        if (x.column >= info_.columns.size())
            throw std::invalid_argument("relation " + info_.name + ": binding of a column that does not exist");
    AssertionScope scope;
    return std::make_unique<GuardedCursor>(open_(b));
}

std::unique_ptr<Cursor> Relation::open_filtered(const Bindings& b) const {
    auto p = best_pattern(b.bound());
    if (!p) throw std::invalid_argument("relation " + info_.name + ": no access pattern within the bound columns");
    auto take = info_.access_patterns[*p].bound;
    Bindings inner, residual;
    for (auto& x: b.items()) {
        if (take.contains(x.column) && !inner.bound().contains(x.column)) inner.bind(x.column, x.value, x.op);
        else residual.bind(x.column, x.value, x.op);
    }
    auto c = open(inner);
    if (residual.empty()) return c;
    return make_cursor(FilterCursor(std::move(c), std::move(residual)));
}

Catalog& Catalog::add(RelationPtr r) {
    if (!r) throw std::invalid_argument("Catalog::add: null relation");
    if (find(r->name())) throw std::invalid_argument("Catalog::add: duplicate relation " + r->name());
    relations_.push_back(std::move(r));
    return *this;
}

Catalog& Catalog::add_all(const Catalog& other) {
    for (auto& r: other.relations()) add(r);
    return *this;
}

const Relation* Catalog::find(std::string_view name) const noexcept {
    for (auto& r: relations_)
        if (r->name() == name) return r.get();
    return nullptr;
}

RelationPtr Catalog::get(std::string_view name) const noexcept {
    for (auto& r: relations_)
        if (r->name() == name) return r;
    return nullptr;
}

}
