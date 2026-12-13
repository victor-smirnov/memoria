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

// A sequence's definition (docs/sql-sequences-design.md, SQ1): CREATE and
// ALTER SEQUENCE's options as PostgreSQL's init_params (sequence.c) applies
// them, and the catalog object's SQL.

#include "engine.hpp"

#include <charconv>
#include <format>
#include <limits>

namespace memoria::sql {

std::string_view sequence_type_name(TypeId t) noexcept
{
    switch (t) {
        case TypeId::int2: return "smallint";
        case TypeId::int4: return "integer";
        default: return "bigint";
    }
}

namespace {

std::pair<int64_t, int64_t> type_range(TypeId t) noexcept
{
    switch (t) {
        case TypeId::int2: return {std::numeric_limits<int16_t>::min(), std::numeric_limits<int16_t>::max()};
        case TypeId::int4: return {std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::max()};
        default: return {std::numeric_limits<int64_t>::min(), std::numeric_limits<int64_t>::max()};
    }
}

// PostgreSQL's defGetInt64: an option's number as int8in reads it.
Expected<int64_t> int64_of(const ast::SeqOpt& o)
{
    int64_t v = 0;
    const auto& t = o.value;
    auto [p, ec] = std::from_chars(t.data(), t.data() + t.size(), v);
    if (ec == std::errc::result_out_of_range) {
        return sql_error("22003", std::format("value \"{}\" is out of range for type bigint", t));
    }
    if (ec != std::errc{} || p != t.data() + t.size()) {
        return sql_error("22P02", std::format("invalid input syntax for type bigint: \"{}\"", t));
    }
    return v;
}

}

Expected<Sequence> sequence_of(std::span<const ast::SeqOpt> opts, const Sequence* base,
                               std::optional<int64_t> current, std::optional<int64_t>* restart)
{
    const bool init = base == nullptr;
    Sequence s = base ? *base : Sequence{};
    const ast::SeqOpt *as = nullptr, *increment = nullptr, *maxv = nullptr, *minv = nullptr, *start = nullptr,
                      *restart_opt = nullptr, *cache = nullptr, *cycle = nullptr;
    for (const auto& o: opts) {
        const ast::SeqOpt** slot = nullptr;
        if (o.name == "as") slot = &as;
        else if (o.name == "increment") slot = &increment;
        else if (o.name == "maxvalue") slot = &maxv;
        else if (o.name == "minvalue") slot = &minv;
        else if (o.name == "start") slot = &start;
        else if (o.name == "restart") slot = &restart_opt;
        else if (o.name == "cache") slot = &cache;
        else if (o.name == "cycle") slot = &cycle;
        else continue;   // OWNED BY: the caller's
        if (*slot) return sql_error_at("42601", "conflicting or redundant options", o.pos);
        *slot = &o;
    }

    bool reset_max = false, reset_min = false;
    if (as) {
        LOGOS_TRY(auto t, type_named(as->type));
        if (t.id != TypeId::int2 && t.id != TypeId::int4 && t.id != TypeId::int8) {
            return sql_error("22023", "sequence type must be smallint, integer, or bigint");
        }
        if (!init) {
            // The bounds that were the old type's own go with the type.
            const auto [omin, omax] = type_range(s.type);
            reset_max = s.max == omax;
            reset_min = s.min == omin;
        }
        s.type = t.id;
    }
    else if (init) {
        s.type = TypeId::int8;
    }
    const auto [tmin, tmax] = type_range(s.type);
    const auto type_name = sequence_type_name(s.type);

    if (increment) {
        LOGOS_TRY(s.increment, int64_of(*increment));
        if (s.increment == 0) return sql_error("22023", "INCREMENT must not be zero");
    }
    else if (init) {
        s.increment = 1;
    }
    if (cycle) s.cycle = !cycle->no;
    else if (init) s.cycle = false;

    if (maxv && !maxv->no) {
        LOGOS_TRY(s.max, int64_of(*maxv));
    }
    else if (init || maxv || reset_max) {
        s.max = s.increment > 0 || reset_max ? tmax : -1;
    }
    if (s.max < tmin || s.max > tmax) {
        return sql_error("22023", std::format("MAXVALUE ({}) is out of range for sequence data type {}", s.max, type_name));
    }
    if (minv && !minv->no) {
        LOGOS_TRY(s.min, int64_of(*minv));
    }
    else if (init || minv || reset_min) {
        s.min = s.increment < 0 || reset_min ? tmin : 1;
    }
    if (s.min < tmin || s.min > tmax) {
        return sql_error("22023", std::format("MINVALUE ({}) is out of range for sequence data type {}", s.min, type_name));
    }
    if (s.min >= s.max) {
        return sql_error("22023", std::format("MINVALUE ({}) must be less than MAXVALUE ({})", s.min, s.max));
    }

    if (start) {
        LOGOS_TRY(s.start, int64_of(*start));
    }
    else if (init) {
        s.start = s.increment > 0 ? s.min : s.max;
    }
    if (s.start < s.min) {
        return sql_error("22023", std::format("START value ({}) cannot be less than MINVALUE ({})", s.start, s.min));
    }
    if (s.start > s.max) {
        return sql_error("22023", std::format("START value ({}) cannot be greater than MAXVALUE ({})", s.start, s.max));
    }

    // RESTART, or the state now: within the new bounds.
    std::optional<int64_t> last = init ? std::optional<int64_t>(s.start) : current;
    if (restart_opt) {
        int64_t v = s.start;
        if (restart_opt->has_value) {
            LOGOS_TRY(v, int64_of(*restart_opt));
        }
        last = v;
        if (restart) *restart = v;
    }
    if (last && *last < s.min) {
        return sql_error("22023", std::format("RESTART value ({}) cannot be less than MINVALUE ({})", *last, s.min));
    }
    if (last && *last > s.max) {
        return sql_error("22023", std::format("RESTART value ({}) cannot be greater than MAXVALUE ({})", *last, s.max));
    }

    if (cache) {
        LOGOS_TRY(s.cache, int64_of(*cache));
        if (s.cache <= 0) return sql_error("22023", std::format("CACHE ({}) must be greater than zero", s.cache));
    }
    else if (init) {
        s.cache = 1;
    }
    return s;
}

ast::ExprP nextval_default(std::string_view shown)
{
    auto lit = std::make_shared<ast::Expr>();
    lit->kind = ast::EK::literal;
    lit->lit = ast::Lit::string;
    lit->text = std::string(shown);
    auto cast = std::make_shared<ast::Expr>();
    cast->kind = ast::EK::cast;
    cast->type = ast::TypeName{"regclass"};
    cast->args.push_back(std::move(lit));
    auto call = std::make_shared<ast::Expr>();
    call->kind = ast::EK::func;
    call->op = "nextval";
    call->args.push_back(std::move(cast));
    return call;
}

std::optional<TypeId> serial_type(std::string_view name) noexcept
{
    if (name == "serial" || name == "serial4") return TypeId::int4;
    if (name == "bigserial" || name == "serial8") return TypeId::int8;
    if (name == "smallserial" || name == "serial2") return TypeId::int2;
    return std::nullopt;
}

std::string sequence_sql(const Sequence& s, std::string_view schema)
{
    return std::format("CREATE SEQUENCE {}.{} AS {} {}", sql_ident(schema), sql_ident(s.name), sequence_type_name(s.type),
                       sequence_options(s));
}

std::string sequence_options(const Sequence& s)
{
    return std::format("INCREMENT BY {} MINVALUE {} MAXVALUE {} START WITH {} CACHE {} {}", s.increment, s.min, s.max,
                       s.start, s.cache, s.cycle ? "CYCLE" : "NO CYCLE");
}

std::string seq_opt_text(const ast::SeqOpt& o)
{
    if (o.name == "sequence_name") {
        std::string r = "SEQUENCE NAME ";
        for (size_t i = 0; i < o.names.size(); i++) r += (i ? "." : "") + sql_ident(o.names[i]);
        return r;
    }
    if (o.name == "owned_by") {
        std::string r = "OWNED BY ";
        for (size_t i = 0; i < o.names.size(); i++) r += (i ? "." : "") + sql_ident(o.names[i]);
        return r;
    }
    std::string word = o.name;
    for (auto& c: word) c = char(std::toupper(static_cast<unsigned char>(c)));
    if (o.no) return "NO " + word;
    if (o.name == "as") return "AS " + o.type.name;
    if (o.name == "increment") word = "INCREMENT BY";
    else if (o.name == "start" || o.name == "restart") word += o.has_value ? " WITH" : "";
    return o.has_value ? word + " " + o.value : word;
}

}
