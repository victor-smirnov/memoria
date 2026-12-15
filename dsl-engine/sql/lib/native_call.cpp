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

// Calls of C++ functions (docs/sql-functions-design.md, 5): the arguments as
// the registration takes them, STRICT's NULL, the result as the declared type.

#include "engine.hpp"

#include <memoria/sql/functions.hpp>

#include <algorithm>
#include <cctype>
#include <format>

namespace memoria::sql {

namespace {

class Context final: public FunctionContext {
    Ctx& ctx_;
    const Function& f_;
    const NativeFunction& n_;

public:
    Context(Ctx& ctx, const Function& f, const NativeFunction& n) noexcept: ctx_(ctx), f_(f), n_(n) {}

    void notice(std::string_view level, std::string_view text) override
    {
        if (!ctx_.notices) return;
        std::string sev(level);
        std::ranges::transform(sev, sev.begin(), [](unsigned char c) { return char(std::toupper(c)); });
        const std::string state = sev == "WARNING" ? "01000" : "00000";
        ctx_.notices->push_back(Notice{sev, state, std::string(text), {}});
    }

    Expected<std::vector<std::vector<Value>>> query(std::string_view sql, std::span<const Value> args) override
    {
        if (!ctx_.session) return sql_error("0A000", "a C++ function's query needs a session");
        LOGOS_TRY(auto stmt, ctx_.session->nested_prepare(sql));
        // A write: only from a VOLATILE function registered as writing (a
        // statement calling one is routed by its registration, F-L10; in
        // msqld a reading one runs where reads run). K-R9.
        if (const auto w = stmt->writes; !w.empty()) {
            if (f_.volatility != 'v') return sql_error("0A000", std::format("{} is not allowed in a non-volatile function", w));
            if (!(n_.options & uint8_t(FunctionOption::writes))) {
                return sql_error_detail_hint("0A000", std::format("{} is not allowed in C++ function \"{}\"", w, n_.name),
                                             "Its registration does not say it writes.",
                                             "Register it with sql::writes (docs/sql-functions-design.md, F-L10).");
            }
        }
        std::vector<SqlType> types;
        for (const auto& a: args) types.push_back(SqlType{a.type});
        LOGOS_TRY(auto r, ctx_.session->nested_run(*stmt, nullptr, types, args, ctx_, 0));
        std::vector<std::vector<Value>> out;
        out.reserve(r.rows.size());
        for (size_t i = 0; i < r.rows.size(); i++) {
            std::vector<Value> row;
            row.reserve(r.rows.arity());
            for (size_t c = 0; c < r.rows.arity(); c++) row.push_back(own(r.rows.cell(i, c), ctx_.pool));
            out.push_back(std::move(row));
        }
        return out;
    }

    Expected<void> check_interrupt() override { return ctx_.poll_interrupt(); }

    std::string_view keep(std::string_view bytes) override { return ctx_.pool.keep(std::string(bytes)); }
};

class Collect final: public fn_detail::RowsOut {
    const Function& f_;
    Ctx& ctx_;

public:
    std::vector<std::vector<Value>> rows;

    Collect(const Function& f, Ctx& ctx) noexcept: f_(f), ctx_(ctx) {}

    Expected<void> push(std::span<const Value> row) override
    {
        const bool record = f_.ret.id == TypeId::record && !f_.cols.empty();
        std::vector<Value> out;
        out.reserve(row.size());
        for (size_t c = 0; c < row.size(); c++) {
            const SqlType t = record ? f_.cols[c].second : f_.ret;
            const Value& v = row[c];
            if (v.null) out.push_back(Value::null_of(t.id));
            else if (v.type == t.id) out.push_back(own(v, ctx_.pool));
            else {
                LOGOS_TRY(auto x, cast(v, t, ctx_.pool, true));
                out.push_back(own(x, ctx_.pool));
            }
        }
        rows.push_back(std::move(out));
        if (ctx_.due()) [[unlikely]] {
            LOGOS_TRY_VOID(ctx_.poll_interrupt());
        }
        return {};
    }
};

Expected<const NativeFunction*> registration(const Function& f)
{
    if (f.native) return f.native;
    return sql_error_detail_hint("42883", std::format("could not find function \"{}\" among the server's C++ functions", f.body), "",
                                 "The server was built without it: a C++ function is linked into the server (docs/sql-functions-design.md, 5).");
}

// STRICT, or a parameter that cannot hold NULL given one: no call.
bool null_call(const Function& f, const NativeFunction& n, std::span<const Value> args) noexcept
{
    for (size_t i = 0; i < args.size(); i++) {
        if (args[i].null && (f.strict || (i < n.params.size() && !n.params[i].nullable))) return true;
    }
    return false;
}

}   // namespace

Expected<Value> native_call(const Function& f, std::span<const Value> args, Ctx& ctx)
{
    LOGOS_TRY(const NativeFunction* n, registration(f));
    if (null_call(f, *n, args)) return Value::null_of(f.ret.id);
    Context c(ctx, f, *n);
    LOGOS_TRY(Value v, n->invoke(c, args, nullptr));
    if (n->returns_void) return Value::of_text(TypeId::text, "");
    if (v.null) return Value::null_of(f.ret.id);
    if (v.type == f.ret.id) return v;
    if (v.type == TypeId::unknown) return sql_error("XX000", std::format("C++ function \"{}\" returned a value of no type", f.body));
    return cast(v, f.ret, ctx.pool, true);
}

Expected<std::vector<std::vector<Value>>> native_call_rows(const Function& f, std::span<const Value> args, Ctx& ctx)
{
    LOGOS_TRY(const NativeFunction* n, registration(f));
    if (null_call(f, *n, args)) return std::vector<std::vector<Value>>{};
    Context c(ctx, f, *n);
    Collect out(f, ctx);
    LOGOS_TRY_VOID(n->invoke(c, args, &out));
    return std::move(out.rows);
}

}   // namespace memoria::sql
