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

// User-defined functions' definitions (docs/sql-functions-design.md, F1):
// CREATE FUNCTION's checks (PostgreSQL's functioncmds.c, pg_proc.c), the
// catalog's canonical text, the calls' resolution (parse_func.c, simplified).

#include "engine.hpp"

#include <memoria/sql/functions.hpp>
#include "plpgsql.hpp"

#include <memoria/sql/parser.hpp>
#include <memoria/sql/record.hpp>
#include <memoria/sql/types.hpp>

#include <algorithm>
#include <format>
#include <set>

namespace memoria::sql {

using namespace ast;

namespace {

std::string quoted(std::string_view name)
{
    std::string r = "\"";
    for (char c: name) {
        r += c;
        if (c == '"') r += c;
    }
    return r + "\"";
}

// A dollar quote's tag not in the body.
std::string dollar_quoted(std::string_view body, std::string_view word = "function")
{
    // ruleutils.c's: $function$ ($procedure$), x appended while the body has it.
    std::string tag = "$" + std::string(word);
    while (body.find(tag) != std::string_view::npos) tag += 'x';
    tag += '$';
    return tag + std::string(body) + tag;
}

struct Resolved {
    SqlType type;
    std::string name;      // format_type's
    uint64_t rowtype{};    // a table's row type: its RID
    uint64_t domain{};     // G3b: a domain's RID
    std::vector<std::pair<std::string, SqlType>> cols;   // its columns (a composite type's fields too)
};

// An argument's or a result's type: a type (a user type's by `scope`), or a
// table's row type (PostgreSQL's composite types; a schema's table found by `rows`).
Expected<Resolved> resolve_type(const TypeName& tn, const std::string& schema, const RowTypeLookup& rows, const TypeScope* scope)
{
    Resolved r;
    std::string name = tn.name;
    if (scope || (schema.empty() && name.find('.') == std::string::npos)) {
        TypeName q = tn;
        if (!schema.empty()) q.name = schema + "." + name;
        if (auto t = type_named(q, scope)) {
            // PostgreSQL's arguments and results have no modifiers (a user
            // type's description is its type, not a modifier).
            r.type = unmodified(*t);
            r.name = type_name(r.type);
            if (auto d = domain_named(q, scope)) {
                r.domain = d->oid;
                r.name = d->shown.empty() ? d->name : d->shown;
            }
            if (r.type.id == TypeId::record) {
                for (const auto& f: record_shape_fields(r.type.mod)) r.cols.emplace_back(f.name, f.type);
            }
            return r;
        }
        else if (sqlstate(t.error()) != "42704") {
            return Unexpected(std::move(t.error()));
        }
    }
    std::string sch = schema, rel = name;
    if (sch.empty()) {
        if (const auto dot = name.find('.'); dot != std::string::npos) {
            sch = name.substr(0, dot);
            rel = name.substr(dot + 1);
        }
    }
    const bool array = rel.ends_with("[]");
    if (!array && rows) {
        if (auto t = rows(sch, rel)) {
            std::vector<RecordField> fields;
            for (const auto& c: t->table->cols) {
                fields.push_back(RecordField{c.name, c.type});
                r.cols.emplace_back(c.name, c.type);
            }
            r.type = SqlType{TypeId::record, record_shape(fields)};
            r.rowtype = t->table->oid;
            r.name = quoted(t->schema_name) + "." + quoted(t->table->name);
            return r;
        }
    }
    // functioncmds.c's words: the name unquoted.
    return sql_error("42704", std::format("type {} does not exist", sch.empty() ? name : sch + "." + rel));
}

bool polymorphic(std::string_view n)
{
    return n.starts_with("any") && n != "any";
}

}   // namespace

// F7: a pseudo-type's code (Function::Arg::poly); 0: not one the engine takes.
char poly_code(std::string_view n)
{
    if (n == "anyelement") return 'e';
    if (n == "anyarray") return 'a';
    if (n == "anynonarray") return 'n';
    if (n == "anycompatible") return 'c';
    if (n == "anycompatiblearray") return 'A';
    if (n == "anycompatiblenonarray") return 'N';
    if (n == "any") return '*';
    // G14: the ranges' ('r', 'm' of family 1; 'R', 'M' of family 2).
    if (n == "anyrange") return 'r';
    if (n == "anymultirange") return 'm';
    if (n == "anycompatiblerange") return 'R';
    if (n == "anycompatiblemultirange") return 'M';
    return 0;
}

// F7: a polymorphic function made concrete for a call: family 1's type `elem`,
// family 2's `common` (docs/sql-functions-design.md 8.7).
std::shared_ptr<Function> specialize(const Function& f, SqlType elem, SqlType common, SqlType rng1, SqlType rng2)
{
    auto s = std::make_shared<Function>(f);
    auto concrete = [&](char pc) -> SqlType {
        switch (pc) {
            case 'e': case 'n': return elem;
            case 'a': return elem.id == TypeId::array ? elem : SqlType::array_of(elem);
            case 'c': case 'N': return common;
            case 'A': return common.id == TypeId::array ? common : SqlType::array_of(common);
            case 'r': return rng1;
            case 'm': return SqlType{TypeId::multirange, rng1.mod};
            case 'R': return rng2;
            case 'M': return SqlType{TypeId::multirange, rng2.mod};
            default: return SqlType{TypeId::unknown};
        }
    };
    for (auto& a: s->args) {
        if (a.poly && a.poly != '*') a.type = concrete(a.poly);
    }
    if (s->ret_poly) s->ret = concrete(s->ret_poly);
    // The record of OUT or TABLE arguments, of their types now.
    bool outs = false;
    for (const auto& a: s->args) outs |= a.poly && (a.mode == 'o' || a.mode == 'b' || a.mode == 't');
    if (outs && !s->cols.empty()) {
        std::vector<RecordField> fields;
        size_t k = 0;
        for (const auto& a: s->args) {
            if (s->returns_table ? a.mode != 't' : (a.mode != 'o' && a.mode != 'b')) continue;
            if (k < s->cols.size()) s->cols[k].second = a.type;
            fields.push_back(RecordField{s->cols[k].first, a.type});
            k++;
        }
        s->ret = SqlType{TypeId::record, record_shape(fields)};
    }
    s->poly_elem = elem;
    s->poly_common = common;
    s->poly_key = type_name(elem) + "|" + type_name(common);
    if (rng1.id == TypeId::range) s->poly_key += "|r" + std::to_string(rng1.mod);
    if (rng2.id == TypeId::range) s->poly_key += "|R" + std::to_string(rng2.mod);
    return s;
}

namespace {

// PostgreSQL's pseudo-types other than the polymorphic ones and record.
bool pseudo(std::string_view n)
{
    static constexpr std::string_view names[] = {"any", "cstring", "internal", "trigger", "event_trigger", "language_handler",
                                                  "fdw_handler", "table_am_handler", "index_am_handler", "tsm_handler",
                                                  "pg_ddl_command", "unknown", "opaque"};
    return std::ranges::find(names, n) != std::end(names);
}

std::string pseudo_shown(std::string_view n)
{
    return n == "any" ? "\"any\"" : std::string(n);
}

std::string mode_word(char m)
{
    switch (m) {
        case 'o': return "OUT ";
        case 'b': return "INOUT ";
        case 'v': return "VARIADIC ";
        default: return "";
    }
}

}

Expected<std::pair<SqlType, uint64_t>> function_arg_type(const TypeName& t, const RowTypeLookup& rows, const TypeScope* scope)
{
    LOGOS_TRY(auto r, resolve_type(t, "", rows, scope));
    return std::pair<SqlType, uint64_t>{r.type, r.rowtype};
}

Expected<std::shared_ptr<Function>> function_of_def(const Stmt& s, const RowTypeLookup& rows, const TypeScope* scope)
{
    const FnDef& d = *s.fn;
    auto f = std::make_shared<Function>();
    f->name = s.name;
    f->kind = d.kind;

    if (d.redundant) return sql_error_at("42601", "conflicting or redundant options", uint32_t(d.redundant_pos));

    // The arguments: their types; PostgreSQL's interpret_function_parameter_list.
    std::set<std::string> names;
    bool defaults = false;
    int outs = 0;
    const bool std_body = d.return_expr || d.has_atomic;
    const bool sql_lang = d.language.empty() || d.language == "sql";
    // The pseudo-types first (interpret_function_parameter_list's checks).
    const bool pl_lang = d.language == "plpgsql";
    auto check_type = [&](const TypeName& t, char mode) -> Expected<void> {
        std::string n = t.name;
        if (n.ends_with("[]")) n.resize(n.size() - 2);
        if (polymorphic(n)) {
            if (std_body) return sql_error("42P13", "SQL function with unquoted function body cannot have polymorphic arguments");
            if (!poly_code(t.name)) {
                return sql_error("0A000", std::format("type {} is not supported: the engine has no enums and no ranges (docs/sql-functions-design.md, F7)", n));
            }
        }
        if (t.name == "any" && pl_lang) return sql_error("0A000", "PL/pgSQL functions cannot accept type \"any\"");
        if (t.name == "any" && !sql_lang) {
            return sql_error("0A000", "type \"any\" is not supported yet (docs/sql-functions-design.md, F7)");
        }
        if (sql_lang && (pseudo(t.name) || (t.name == "record" && mode != 'o' && mode != 't'))) {
            return sql_error("42P13", std::format("SQL functions cannot have arguments of type {}", pseudo_shown(t.name)));
        }
        if (t.name == "void") return sql_error("42P13", "SQL functions cannot have arguments of type void");
        return {};
    };
    for (const auto& a: d.args) {
        LOGOS_TRY_VOID(check_type(a.type, a.mode));
    }
    for (const auto& c: d.table) {
        LOGOS_TRY_VOID(check_type(c.type, 't'));
    }
    if (d.has_returns && !d.returns_table) {
        if (polymorphic(d.ret.name)) {
            if (std_body) return sql_error("42P13", "SQL function with unquoted function body cannot have polymorphic arguments");
            if (!poly_code(d.ret.name)) {
                return sql_error("0A000", std::format("type {} is not supported: the engine has no enums and no ranges (docs/sql-functions-design.md, F7)",
                                                      d.ret.name));
            }
        }
        if (sql_lang && pseudo(d.ret.name)) {
            return sql_error("42P13", std::format("SQL functions cannot return type {}", pseudo_shown(d.ret.name)));
        }
    }
    bool after_variadic = false;
    for (const auto& a: d.args) {
        Function::Arg x;
        x.name = a.name;
        x.mode = a.mode;
        if (const char pc = a.type_schema.empty() ? poly_code(a.type.name) : 0) {
            // F7: a polymorphic argument, its type made at each call's specialization.
            x.poly = pc;
            x.type = SqlType{TypeId::unknown};
            x.type_name = a.type.name;
        }
        else {
            auto rt = resolve_type(a.type, a.type_schema, rows, scope);
            if (!rt) return Unexpected(with_position(std::move(rt.error()), uint32_t(a.type_pos)));
            auto t = std::move(*rt);
            x.type = t.type;
            x.type_name = t.name;
            x.rowtype = t.rowtype;
            x.domain = t.domain;
        }
        // F7: VARIADIC, the last input, of an array type (interpret_function_parameter_list's).
        if (a.mode != 'o' && after_variadic) return sql_error_at("42P13", "VARIADIC parameter must be the last input parameter", uint32_t(a.pos));
        if (a.mode == 'v') {
            after_variadic = true;
            const bool array = x.poly ? (x.poly == 'a' || x.poly == 'A' || x.poly == '*') : x.type.id == TypeId::array;
            if (!array) return sql_error_at("42P13", "VARIADIC parameter must be an array", uint32_t(a.pos));
        }
        if (!x.name.empty()) {
            // Input and output names apart: PostgreSQL's rule (an INOUT's is both).
            const std::string key = std::string(a.mode == 'o' ? "o:" : a.mode == 'b' ? "b:" : "i:") + x.name;
            const bool clash = names.contains(key) || (a.mode == 'b' && (names.contains("i:" + x.name) || names.contains("o:" + x.name)))
                            || (a.mode == 'i' && names.contains("b:" + x.name)) || (a.mode == 'o' && names.contains("b:" + x.name));
            if (clash) return sql_error_at("42P13", std::format("parameter name \"{}\" used more than once", x.name), uint32_t(a.pos));
            names.insert(key);
        }
        if (a.def) {
            if (a.mode == 'o') return sql_error_at("42P13", "only input parameters can have default values", uint32_t(a.pos));
            x.def_sql = a.def_text;
            defaults = true;
        }
        else if (defaults && a.mode != 'o') {
            return sql_error_at("42P13", "input parameters after one with a default value must also have defaults", uint32_t(a.pos));
        }
        else if (defaults && a.mode == 'o' && d.kind == 'p') {
            return sql_error_at("42P13", "procedure OUT parameters cannot appear after one with a default value", uint32_t(a.pos));
        }
        if (a.mode == 'o' || a.mode == 'b') outs++;
        f->args.push_back(std::move(x));
    }

    // The result.
    std::optional<Resolved> declared;
    if (d.has_returns) {
        if (d.kind == 'p') return sql_error("42P13", "procedures cannot have a RETURNS clause");
        if (d.returns_table) {
            for (const auto& c: d.table) {
                Function::Arg x;
                x.name = c.name;
                x.mode = 't';
                if (const char pc = c.type_schema.empty() ? poly_code(c.type.name) : 0) {
                    x.poly = pc;
                    x.type = SqlType{TypeId::unknown};
                    x.type_name = c.type.name;
                }
                else {
                    LOGOS_TRY(auto t, resolve_type(c.type, c.type_schema, rows, scope));
                    x.type = t.type;
                    x.type_name = t.name;
                    x.rowtype = t.rowtype;
                    x.domain = t.domain;
                }
                f->cols.emplace_back(c.name, x.type);
                f->args.push_back(std::move(x));
            }
            f->returns_table = true;
            f->setof = true;
        }
        else {
            f->setof = d.setof;
            if (d.ret.name == "trigger" && d.ret_schema.empty()) {
                // F5: called by its triggers only (their NEW, OLD, TG_*); its result a row of the table, or NULL.
                if (d.setof) return sql_error("42P13", "function result type cannot be a set of trigger");
                f->trigger = true;
                f->ret = SqlType{TypeId::record};
                f->ret_name = "trigger";
            }
            else if (d.ret.name == "void") {
                f->ret_void = true;
                f->ret_name = "void";
            }
            else if (const char pc = d.ret_schema.empty() ? poly_code(d.ret.name) : 0; pc && pc != '*') {
                Resolved r;
                r.type = SqlType{TypeId::unknown};
                r.name = d.ret.name;
                declared = std::move(r);
                f->ret_poly = pc;
            }
            else {
                auto rt = resolve_type(d.ret, d.ret_schema, rows, scope);
                if (!rt) return Unexpected(with_position(std::move(rt.error()), uint32_t(d.ret_pos)));
                declared = std::move(*rt);
            }
        }
    }
    if (outs > 0) {
        if (f->returns_table) return sql_error("42P13", "OUT and INOUT arguments aren't allowed in TABLE functions");
        std::vector<RecordField> fields;
        for (const auto& a: f->args) {
            if (a.mode == 'o' || a.mode == 'b') fields.push_back(RecordField{a.name.empty() ? std::format("column{}", fields.size() + 1) : a.name, a.type});
        }
        if (outs == 1 && d.kind != 'p') {
            const auto& o = fields[0];
            const Function::Arg* oa = nullptr;
            for (const auto& a: f->args) {
                if (a.mode == 'o' || a.mode == 'b') oa = &a;
            }
            const std::string on = oa->poly ? oa->type_name : type_name(o.type);
            const bool differs = declared && (oa->poly ? declared->name != oa->type_name : (f->ret_poly || !(declared->type == o.type)));
            if (differs) return sql_error("42P13", std::format("function result type must be {} because of OUT parameters", on));
            if (f->ret_void) return sql_error("42P13", std::format("function result type must be {} because of OUT parameters", on));
            f->ret = o.type;
            f->ret_name = on;
            f->ret_poly = oa->poly;
        }
        else {
            if (declared && !(declared->type.id == TypeId::record && !declared->rowtype)) {
                return sql_error("42P13", "function result type must be record because of OUT parameters");
            }
            if (f->ret_void) return sql_error("42P13", "function result type must be record because of OUT parameters");
            for (auto& x: fields) f->cols.emplace_back(x.name, x.type);
            f->ret = SqlType{TypeId::record, record_shape(fields)};
            f->ret_name = "record";
        }
    }
    else if (f->returns_table) {
        std::vector<RecordField> fields;
        for (const auto& [n, t]: f->cols) fields.push_back(RecordField{n, t});
        f->ret = SqlType{TypeId::record, record_shape(fields)};
        f->ret_name = "record";
    }
    else if (declared) {
        f->ret = declared->type;
        f->ret_name = declared->name;
        f->ret_rowtype = declared->rowtype;
        f->ret_domain = declared->domain;
        f->cols = declared->cols;
        // PB1 (docs/sql-pgboss-design.md): RETURNS [SETOF] record without OUT
        // parameters: its rows' columns a call's column definition list's.
        if (f->ret.id == TypeId::record && !f->ret_rowtype && !record_shape_name(f->ret.mod)) f->ret = SqlType{TypeId::record};
    }
    else if (f->trigger) {
    }
    else if (d.kind == 'p') {
        f->ret_void = true;
        f->ret_name = "void";
    }
    else if (!f->ret_void) {
        return sql_error("42P13", "function result type must be specified");
    }

    // F7: a polymorphic result needs an input of its family (check_valid_polymorphic_signature).
    {
        bool fam1 = false, fam2 = false, rng1 = false, rng2 = false;
        for (const auto* a: f->inputs()) {
            fam1 |= a->poly == 'e' || a->poly == 'a' || a->poly == 'n' || a->poly == 'r' || a->poly == 'm';
            fam2 |= a->poly == 'c' || a->poly == 'A' || a->poly == 'N' || a->poly == 'R' || a->poly == 'M';
            rng1 |= a->poly == 'r' || a->poly == 'm';
            rng2 |= a->poly == 'R' || a->poly == 'M';
        }
        auto check = [&](char pc, const std::string& n) -> Expected<void> {
            // G14: a range result needs a range's input (the subtype does not name its range).
            if ((pc == 'r' || pc == 'm') && !rng1) {
                return sql_error_detail("42P13", "cannot determine result data type",
                                        std::format("A result of type {} requires at least one input of type anyrange or anymultirange.", n));
            }
            if ((pc == 'R' || pc == 'M') && !rng2) {
                return sql_error_detail("42P13", "cannot determine result data type",
                                        std::format("A result of type {} requires at least one input of type anycompatiblerange or "
                                                    "anycompatiblemultirange.", n));
            }
            if (pc == 'e' || pc == 'a' || pc == 'n') {
                if (!fam1) {
                    return sql_error_detail("42P13", "cannot determine result data type",
                                            std::format("A result of type {} requires at least one input of type anyelement, anyarray, "
                                                        "anynonarray, anyenum, anyrange, or anymultirange.", n));
                }
            }
            else if (pc == 'c' || pc == 'A' || pc == 'N') {
                if (!fam2) {
                    return sql_error_detail("42P13", "cannot determine result data type",
                                            std::format("A result of type {} requires at least one input of type anycompatible, "
                                                        "anycompatiblearray, anycompatiblenonarray, anycompatiblerange, or "
                                                        "anycompatiblemultirange.", n));
                }
            }
            return {};
        };
        if (f->ret_poly) {
            LOGOS_TRY_VOID(check(f->ret_poly, f->ret_name));
        }
        for (const auto& a: f->args) {
            if (a.poly && (a.mode == 'o' || a.mode == 't')) {
                LOGOS_TRY_VOID(check(a.poly, a.type_name));
            }
        }
    }

    // The language and the body.
    f->language = d.language.empty() ? (std_body ? "sql" : "") : d.language;
    if (std_body && !d.as.empty()) return sql_error("42P13", "duplicate function body specified");
    if (f->language.empty()) return sql_error("42P13", "no language specified");
    const bool native = f->language == "internal" || f->language == "c";
    if (f->language != "sql" && f->language != "plpgsql" && !native) return sql_error("42704", std::format("language \"{}\" does not exist", f->language));
    if (std_body && f->language != "sql") return sql_error("42P13", "inline SQL function body only valid for language SQL");
    if (f->trigger) {
        // fmgr_sql_validator's, plpgsql_validator's (pl_handler.c).
        if (f->language == "sql") return sql_error("42P13", "SQL functions cannot return type trigger");
        if (native) return sql_error("0A000", "trigger functions in C++ are not supported yet (docs/sql-functions-design.md, F5)");
        if (!f->args.empty()) {
            auto e = sql_error_detail_hint("42P13", "trigger functions cannot have declared arguments", "",
                                           "The arguments of the trigger can be accessed through TG_NARGS and TG_ARGV instead.");
            return Unexpected(with_context(std::move(e.error()), std::format("compilation of PL/pgSQL function \"{}\" near line 1", f->name)));
        }
    }
    if (d.return_expr) {
        f->body_kind = 'r';
        f->body = d.return_text;
    }
    else if (d.has_atomic) {
        f->body_kind = 'a';
        f->body = d.atomic_text;
    }
    else {
        if (d.as.empty()) return sql_error("42P13", "no function body specified");
        if (native) {
            // AS 'name', or AS 'file', 'name' (PostgreSQL's library and symbol: no
            // library is loaded, the name is the registry's).
            if (d.as.size() > 2) return sql_error("42P13", std::format("only two AS items needed for language \"{}\"", f->language));
            f->body = d.as.back();
        }
        else {
            if (d.as.size() > 1) return sql_error("42P13", std::format("only one AS item needed for language \"{}\"", f->language));
            f->body = d.as[0];
        }
    }

    if (d.volatility) f->volatility = d.volatility;
    if (d.strict) f->strict = *d.strict;
    if (d.definer) f->definer = *d.definer;
    if (d.leakproof) f->leakproof = *d.leakproof;
    if (!d.parallel.empty()) {
        if (d.parallel != "safe" && d.parallel != "restricted" && d.parallel != "unsafe") {
            return sql_error("22023", "parameter \"parallel\" must be SAFE, RESTRICTED, or UNSAFE");
        }
        f->parallel = d.parallel[0];
    }
    if (d.cost) {
        if (*d.cost <= 0) return sql_error("22023", "COST must be positive");
        f->cost = *d.cost;
    }
    if (d.rows) {
        if (!f->setof) return sql_error("22023", "ROWS is not applicable when function does not return a set");
        if (*d.rows <= 0) return sql_error("22023", "ROWS must be positive");
        f->rows = *d.rows;
    }
    else if (f->setof) {
        f->rows = 1000;
    }
    f->window = d.window;
    if (!d.support.empty()) return sql_error("0A000", "support functions are not supported");
    for (const auto& [n, v]: d.set) {
        if (!v) continue;   // RESET in CREATE: nothing set
        if (*v == "\x01current") return sql_error("0A000", "SET ... FROM CURRENT is not supported yet");
        f->config.emplace_back(n, *v);
    }
    if (d.kind == 'p') {
        // compute_function_attributes': the first such option's place.
        std::optional<Pos> bad;
        for (const char* k: {"volatility", "strict", "leakproof", "parallel", "cost", "rows", "window", "support"}) {
            if (auto it = d.opt_pos.find(k); it != d.opt_pos.end() && (!bad || it->second < *bad)) bad = it->second;
        }
        if (bad) return sql_error_at("42P13", "invalid attribute in procedure definition", uint32_t(*bad));
        f->volatility = 'v';
    }
    f->sql = function_sql(*f, "");
    return f;
}

std::string function_sql(const Function& f, std::string_view schema_name)
{
    std::string r = f.kind == 'p' ? "CREATE PROCEDURE " : "CREATE FUNCTION ";
    if (!schema_name.empty()) r += quoted(schema_name) + ".";
    r += quoted(f.name) + "(";
    bool first = true;
    for (const auto& a: f.args) {
        if (a.mode == 't') continue;
        if (!first) r += ", ";
        first = false;
        r += mode_word(a.mode);
        if (!a.name.empty()) r += quoted(a.name) + " ";
        r += a.type_name;
        if (!a.def_sql.empty()) r += " DEFAULT " + a.def_sql;
    }
    r += ")";
    if (f.kind != 'p') {
        if (f.returns_table) {
            r += " RETURNS TABLE(";
            bool f1 = true;
            for (const auto& a: f.args) {
                if (a.mode != 't') continue;
                if (!f1) r += ", ";
                f1 = false;
                r += quoted(a.name) + " " + a.type_name;
            }
            r += ")";
        }
        else {
            r += std::string(" RETURNS ") + (f.setof ? "SETOF " : "") + f.ret_name;
        }
    }
    r += " LANGUAGE " + f.language;
    if (f.kind != 'p') {
        if (f.volatility == 'i') r += " IMMUTABLE";
        else if (f.volatility == 's') r += " STABLE";
        if (f.strict) r += " STRICT";
        if (f.leakproof) r += " LEAKPROOF";
        if (f.parallel == 's') r += " PARALLEL SAFE";
        else if (f.parallel == 'r') r += " PARALLEL RESTRICTED";
        if (f.cost != 100) r += std::format(" COST {}", f.cost);
        if (f.setof && f.rows != 1000) r += std::format(" ROWS {}", f.rows);
    }
    if (f.definer) r += " SECURITY DEFINER";
    for (const auto& [n, v]: f.config) {
        std::string q = "'";
        for (char c: v) {
            q += c;
            if (c == '\'') q += c;
        }
        r += " SET " + quoted(n) + " TO " + q + "'";
    }
    if (f.body_kind == 'r') r += " RETURN " + f.body;
    else if (f.body_kind == 'a') r += " BEGIN ATOMIC" + f.body + "END";
    else r += " AS " + dollar_quoted(f.body);
    return r;
}

// ruleutils.c's pg_get_functiondef.
std::string function_definition(const Function& f, std::string_view schema_name)
{
    std::string r = std::format("CREATE OR REPLACE {} {}.{}(", f.kind == 'p' ? "PROCEDURE" : "FUNCTION", sql_ident(schema_name), sql_ident(f.name));
    r += function_args_text(f, true, true, true) + ")\n";
    if (f.kind != 'p') {
        r += " RETURNS ";
        if (f.returns_table) {
            r += "TABLE(";
            bool first = true;
            for (const auto& a: f.args) {
                if (a.mode != 't') continue;
                r += std::string(first ? "" : ", ") + sql_ident(a.name) + " " + a.type_name;
                first = false;
            }
            r += ")";
        }
        else {
            std::string tn = f.ret_name;
            std::erase(tn, '"');
            if (tn.starts_with("public.")) tn = tn.substr(7);
            r += (f.setof ? "SETOF " : "") + tn;
        }
        r += "\n";
    }
    r += " LANGUAGE " + f.language + "\n";
    std::string opts;
    if (f.volatility == 'i') opts += " IMMUTABLE";
    else if (f.volatility == 's') opts += " STABLE";
    if (f.parallel == 's') opts += " PARALLEL SAFE";
    else if (f.parallel == 'r') opts += " PARALLEL RESTRICTED";
    if (f.strict) opts += " STRICT";
    if (f.definer) opts += " SECURITY DEFINER";
    if (f.leakproof) opts += " LEAKPROOF";
    const double dflt = f.language == "c" || f.language == "internal" ? 1 : 100;
    if (f.cost != dflt) opts += std::format(" COST {}", f.cost);
    if (f.rows > 0 && f.rows != 1000) opts += std::format(" ROWS {}", f.rows);
    if (!opts.empty()) r += opts + "\n";
    for (const auto& [n, v]: f.config) {
        std::string q = "'";
        for (char c: v) {
            q += c;
            if (c == '\'') q += c;
        }
        r += " SET " + sql_ident(n) + " TO " + q + "'\n";
    }
    if (f.body_kind == 'r' || f.body_kind == 'a') r += function_sqlbody(f);
    else r += "AS " + dollar_quoted(f.body, f.kind == 'p' ? "procedure" : "function");
    return r + "\n";
}

std::string function_sqlbody(const Function& f)
{
    std::string r;
    if (f.body_kind == 'r') {
        r += "RETURN " + f.body;
    }
    else if (f.body_kind == 'a') {
        // Its statements as written, one a line.
        r += "BEGIN ATOMIC\n";
        std::string_view b = f.body;
        size_t at = 0;
        while (at < b.size()) {
            size_t semi = b.find(';', at);
            std::string_view one = b.substr(at, semi == std::string_view::npos ? b.size() - at : semi - at);
            while (!one.empty() && std::isspace(uint8_t(one.front()))) one.remove_prefix(1);
            while (!one.empty() && std::isspace(uint8_t(one.back()))) one.remove_suffix(1);
            if (!one.empty()) r += " " + std::string(one) + ";\n";
            if (semi == std::string_view::npos) break;
            at = semi + 1;
        }
        r += "END";
    }
    return r;
}

Expected<std::shared_ptr<Function>> function_of_sql(std::string_view sql, const RowTypeLookup& rows, const TypeScope* scope)
{
    LOGOS_TRY(auto stmts, parse_sql(sql));
    if (stmts.size() != 1 || stmts[0]->kind != SK::create_function || !stmts[0]->fn) {
        return make_error(ErrorCode::CORRUPT_DATA, "a function's catalog object is not one CREATE FUNCTION: {}", sql);
    }
    auto f = function_of_def(*stmts[0], rows, scope);
    if (!f) return make_error(ErrorCode::CORRUPT_DATA, "a function's catalog object: {}: {}", sql, sql_message(f.error()));
    if (auto c = function_compile(**f); !c) {
        return make_error(ErrorCode::CORRUPT_DATA, "a function's catalog object: {}: {}", sql, sql_message(c.error()));
    }
    return f;
}

Expected<void> function_compile(Function& f)
{
    if (f.language == "c" || f.language == "internal") {
        f.native = find_native_function(f.body);
        return {};
    }
    if (f.language != "plpgsql") return {};
    LOGOS_TRY(f.pl, plpgsql::parse(f.body));
    return {};
}

namespace {

// A declared type the C++ type's SQL type takes (text: the string types).
bool native_accepts(TypeId mapped, SqlType declared)
{
    if (mapped == TypeId::unknown) return true;
    if (mapped == TypeId::text) {
        return declared.id == TypeId::text || declared.id == TypeId::varchar || declared.id == TypeId::bpchar || declared.id == TypeId::name;
    }
    return mapped == declared.id;
}

std::string native_type_text(const fn_detail::NativeType& t)
{
    if (t.type == TypeId::unknown) return std::format("any ({})", t.cxx);
    return std::format("{} ({})", type_name(SqlType{t.type}), t.cxx);
}

}   // namespace

// F-L8: CREATE's signature against the registry's.
Expected<void> native_check(const Function& f)
{
    const NativeFunction* n = find_native_function(f.body);
    if (!n) {
        return sql_error_detail_hint("42883", std::format("could not find function \"{}\" among the server's C++ functions", f.body), "",
                                     "A C++ function is linked into the server and registered by MEMORIA_SQL_FUNCTION (docs/sql-functions-design.md, 5).");
    }
    std::vector<SqlType> ins;
    for (const auto* a: f.inputs()) ins.push_back(a->type);
    std::string declared = "(";
    for (size_t i = 0; i < ins.size(); i++) declared += (i ? ", " : "") + type_name(ins[i]);
    declared += ")";
    std::string cxx = "(";
    for (size_t i = 0; i < n->params.size(); i++) cxx += (i ? ", " : "") + native_type_text(n->params[i]);
    cxx += ")";
    auto mismatch = [&](std::string what) {
        return sql_error_detail("42P13", std::format("function \"{}\" does not match its C++ function \"{}\": {}", f.name, f.body, what),
                                std::format("Declared {}; the C++ function takes {}.", declared, cxx));
    };
    if (ins.size() != n->params.size()) {
        return mismatch(std::format("it takes {} arguments, not {}", n->params.size(), ins.size()));
    }
    for (size_t i = 0; i < ins.size(); i++) {
        if (!native_accepts(n->params[i].type, ins[i])) {
            return mismatch(std::format("argument {} is {}, not {}", i + 1, native_type_text(n->params[i]), type_name(ins[i])));
        }
    }
    // The result.
    if (n->set) {
        if (!f.setof) return mismatch("the C++ function returns a set (a RowSink): declare RETURNS SETOF or RETURNS TABLE");
        const bool record = f.ret.id == TypeId::record && !f.cols.empty();
        const size_t ncols = record ? f.cols.size() : 1;
        if (ncols != n->cols.size()) return mismatch(std::format("its rows have {} columns, not {}", n->cols.size(), ncols));
        for (size_t c = 0; c < ncols; c++) {
            const SqlType t = record ? f.cols[c].second : f.ret;
            if (!native_accepts(n->cols[c].type, t)) {
                return mismatch(std::format("column {} of its rows is {}, not {}", c + 1, native_type_text(n->cols[c]), type_name(t)));
            }
        }
    }
    else {
        if (f.setof) return mismatch("the C++ function returns one value, not a set (a RowSink parameter makes a set)");
        if (n->returns_void) {
            if (!f.ret_void) return mismatch(std::format("it returns void, not {}", f.ret_name));
        }
        else {
            if (f.ret_void) return mismatch(std::format("it returns {}, not void", native_type_text(n->result)));
            if (f.ret.id == TypeId::record && !f.cols.empty()) {
                return mismatch("a C++ function's record result is a RowSink's row: declare RETURNS SETOF or RETURNS TABLE");
            }
            if (!native_accepts(n->result.type, f.ret)) {
                return mismatch(std::format("it returns {}, not {}", native_type_text(n->result), type_name(f.ret)));
            }
        }
    }
    // A parameter that cannot hold NULL: the function is STRICT.
    if (!f.strict) {
        for (size_t i = 0; i < n->params.size(); i++) {
            if (!n->params[i].nullable) {
                return sql_error_detail_hint("42P13",
                                             std::format("function \"{}\" must be STRICT: its C++ function's parameter {} ({}) cannot hold NULL",
                                                         f.name, i + 1, n->params[i].cxx),
                                             "", "Declare it STRICT, or make the C++ parameter std::optional.");
            }
        }
    }
    // Volatility against the registry's.
    if ((n->options & uint8_t(FunctionOption::writes)) && f.volatility != 'v') {
        return sql_error("42P13", std::format("function \"{}\" cannot be {}: its C++ function \"{}\" writes (sql::writes)", f.name,
                                              f.volatility == 'i' ? "IMMUTABLE" : "STABLE", f.body));
    }
    return {};
}

std::string function_identity(const Function& f)
{
    std::string r = f.name + "(";
    bool first = true;
    for (const auto* ap: f.inputs()) {
        const auto& a = *ap;
        if (!first) r += ",";
        first = false;
        if (a.poly) {
            r += "{" + a.type_name + "}";
            continue;
        }
        r += std::to_string(int(a.type.id));
        if (a.type.id == TypeId::array) r += "[" + std::to_string(int(a.type.elem)) + "]";
        if (a.type.id == TypeId::record) r += "{" + a.type_name + "}";
    }
    return r + ")";
}

std::string function_args_text(const Function& f, bool with_names, bool with_defaults, bool outs)
{
    std::string r;
    for (const auto& a: f.args) {
        if (a.mode == 't' || (!outs && a.mode == 'o' && f.kind != 'p')) continue;
        if (!r.empty()) r += ", ";
        // A procedure's every mode marked (ruleutils.c: DROP PROCEDURE's syntax unambiguous).
        if (a.mode != 'i') r += mode_word(a.mode);
        else if (f.kind == 'p' && with_names) r += "IN ";
        if (with_names && !a.name.empty()) r += sql_ident(a.name) + " ";
        std::string tn = a.type_name;
        if (tn.starts_with('"')) {
            // A row type: its name unquoted where it needs none (format_type's).
            std::string plain;
            bool in = false;
            for (size_t i = 0; i < tn.size(); i++) {
                if (tn[i] == '"') {
                    if (in && i + 1 < tn.size() && tn[i + 1] == '"') { plain += '"'; i++; continue; }
                    in = !in;
                    continue;
                }
                plain += tn[i];
            }
            tn = plain;
            if (const auto dot = tn.find('.'); dot != std::string::npos && tn.substr(0, dot) == "public") tn = tn.substr(dot + 1);
        }
        r += tn;
        if (with_defaults && !a.def_sql.empty()) r += " DEFAULT " + a.def_sql;
    }
    return r;
}

// PostgreSQL's implicit casts (pg_cast's castcontext 'i'), and the binary
// coercions among the string types.
bool implicit_cast(SqlType from, SqlType to) noexcept
{
    const TypeId a = from.id, b = to.id;
    if (a == TypeId::unknown) return true;
    if (a == b) {
        if (a == TypeId::array) return from.elem == to.elem;
        if (a == TypeId::record) return to.mod < 0 || from.mod == to.mod || from.mod < 0;
        return true;
    }
    auto rank = [](TypeId t) {
        switch (t) {
            case TypeId::int2: return 1;
            case TypeId::int4: return 2;
            case TypeId::int8: return 3;
            case TypeId::numeric: return 4;
            case TypeId::float4: return 5;
            case TypeId::float8: return 6;
            default: return 0;
        }
    };
    if (rank(a) && rank(b)) return rank(a) < rank(b);
    auto str = [](TypeId t) { return t == TypeId::text || t == TypeId::varchar || t == TypeId::bpchar || t == TypeId::name; };
    if (str(a) && str(b)) return true;
    if (a == TypeId::char_ && b == TypeId::text) return true;   // G9: "char" to text
    if (is_bitstring(a) && is_bitstring(b)) return true;        // PB3: bit <-> varbit (pg_cast's 'i')
    if (a == TypeId::date) return b == TypeId::timestamp || b == TypeId::timestamptz;
    if (a == TypeId::timestamp) return b == TypeId::timestamptz;
    if (a == TypeId::time) return b == TypeId::interval;
    if ((a == TypeId::int2 || a == TypeId::int4 || a == TypeId::int8) && (b == TypeId::oid || is_reg(b))) return true;
    if (a == TypeId::oid && is_reg(b)) return true;
    if (is_reg(a) && b == TypeId::oid) return true;
    return false;
}

// PostgreSQL's preferred types of the categories (float8 numeric's, text string's).
bool preferred_type(TypeId t) noexcept
{
    return t == TypeId::float8 || t == TypeId::text || t == TypeId::timestamptz || t == TypeId::interval || t == TypeId::oid
        || t == TypeId::boolean;
}


bool anonymous_record(const Function& f) noexcept
{
    return f.ret.id == TypeId::record && f.cols.empty() && !f.ret_rowtype && !f.trigger && !record_shape_name(f.ret.mod);
}

}
