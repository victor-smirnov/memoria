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

#include "connection.hpp"

#include <memoria/sql/database.hpp>
#include <memoria/sql/embedded.hpp>
#include <memoria/sql/parser.hpp>
#include <memoria/sql/types.hpp>

#include <filesystem>

namespace memoria::msql {

namespace {

RunError error_of(const Error& e, std::string_view text = {}, size_t offset = 0)
{
    RunError r;
    r.sqlstate = sql::sqlstate(e);
    r.message = sql::sql_message(e);
    r.detail = sql::sql_detail(e);
    r.hint = sql::sql_hint(e);
    r.context = sql::sql_context(e);
    r.position = sql::pg_error_position(e, text, offset);
    if (r.position) r.query = std::string(text);
    return r;
}

// The database lives on its home reactor (docs/session-store-design.md,
// 7.3.7, SS6e, E5): its calls run there, the shell's thread waiting; the
// results, the COPY streams and the shell's output are the shell's thread's.
class Embedded final: public Connection {
public:
    // COPY's server files are the process's own: the user runs it
    // (docs/sql-copy-design.md).
    Embedded(int home, std::optional<sql::Database> db, std::string path): home_(home), db_(std::move(db)), path_(std::move(path))
    {
        db_->allow_server_files(true);
    }

    ~Embedded() override
    {
        on_home([&] { db_.reset(); return 0; });
    }

    std::optional<RunError> run(std::string_view text, const std::function<void (ResultSet&&)>& out) override
    {
        return on_home([&] { return run_here(text, out); });
    }

    std::optional<RunError> run_here(std::string_view text, const std::function<void (ResultSet&&)>& out)
    {
        auto& db_ = *this->db_;
        auto stmts = sql::parse_sql(text);
        if (!stmts) {
            failed_if_in_txn();
            return error_of(stmts.error(), text);
        }
        for (const auto& s: *stmts) {
            auto st = db_.prepare(s->text);
            if (st) {
                if (auto r = st->require_no_params(); !r) st = std::unexpected(std::move(r.error()));
            }
            if (!st) {
                failed_if_in_txn();
                return error_of(st.error(), text, s->pos);
            }
            if (st->copy_direction() == sql::CopyDir::in && copy_io.in) {
                auto chunk = std::make_shared<std::string>();
                st->copy_streams({.in = [this, chunk]() -> Expected<std::optional<std::string_view>> {
                    std::optional<std::string> c;
                    on_caller([&] { c = copy_io.in(); });
                    if (!c) return std::optional<std::string_view>();
                    *chunk = std::move(*c);
                    return std::optional<std::string_view>(*chunk);
                }, .out = {}});
            }
            if (st->copy_direction() == sql::CopyDir::out && copy_io.out) {
                st->copy_streams({.in = {}, .out = [this](std::string_view b) -> Expected<void> {
                    on_caller([&] { copy_io.out(b); });
                    return {};
                }});
            }
            ResultSet rs;
            rs.copy_out = st->copy_direction() == sql::CopyDir::out;
            bool described = false;
            size_t n = 0;
            // The columns after the first step: a DML statement's RETURNING
            // has them once it runs.
            auto describe = [&] {
                n = st->column_count();
                rs.has_rows = st->returns_rows();
                for (size_t c = 0; c < n; c++) {
                    rs.names.push_back(st->column_name(c));
                    rs.types.push_back(sql::pg_type_oid(st->column_type(c)));
                }
                described = true;
            };
            while (true) {
                auto more = st->step();
                if (!more) {
                    keep_notices(*st);
                    failed_if_in_txn();
                    return error_of(more.error(), text, s->pos);
                }
                if (!described) describe();
                if (!*more) break;
                auto& row = rs.rows.emplace_back(n);
                for (size_t c = 0; c < n; c++) {
                    const auto& v = st->column(c);
                    if (!v.null) row[c] = sql::format(v);
                }
            }
            rs.tag = st->tag();
            keep_notices(*st);
            const auto kind = s->kind;
            if (kind == sql::ast::SK::commit || kind == sql::ast::SK::rollback) failed_ = false;
            on_caller([&] { out(std::move(rs)); });
        }
        return std::nullopt;
    }

    std::vector<Notice> notices() override { return std::exchange(notices_, {}); }
    std::vector<Notification> notifications() override
    {
        return on_home([&] {
            std::vector<Notification> r;
            for (auto& n: db_->take_notifications()) r.push_back(Notification{n.pid, std::move(n.channel), std::move(n.payload)});
            return r;
        });
    }

    char status() const override
    {
        if (!db_->in_transaction()) return 'I';
        return failed_ ? 'E' : 'T';
    }

    std::string name() const override
    {
        if (path_.empty()) return "memory";
        return std::filesystem::path(path_).stem().string();
    }

    std::string info() const override
    {
        if (path_.empty()) return "You are connected to an in-memory database (embedded; gone at exit).";
        return "You are connected to the database file \"" + path_ + "\" (embedded; written at \\checkpoint and at exit).";
    }

    std::optional<RunError> checkpoint() override
    {
        if (path_.empty()) {
            return RunError{"ERROR", "0A000", "this database is in memory: it has no file to write", {}, {}};
        }
        return on_home([&]() -> std::optional<RunError> {
            if (auto r = db_->checkpoint(); !r) return error_of(r.error());
            return std::nullopt;
        });
    }

    std::optional<RunError> finish() override
    {
        return on_home([&]() -> std::optional<RunError> {
            if (auto r = db_->close(); !r) return error_of(r.error());
            return std::nullopt;
        });
    }

private:
    // `fn` on the home, the session's writers its fiber's (W3); in place
    // where the reactors are gone (at exit).
    template <typename Fn>
    auto on_home(Fn&& fn) -> decltype(fn())
    {
        std::optional<decltype(fn())> r;
        const bool ran = sql::embedded::run(home_, [&](sql::embedded::Call& c) {
            call_ = &c;
            if (db_) db_->adopt();
            r.emplace(fn());
            call_ = nullptr;
        });
        if (!ran) r.emplace(fn());
        return std::move(*r);
    }
    // From a call on the home: `fn` on the shell's thread.
    void on_caller(std::function_ref<void()> fn)
    {
        if (call_) call_->on_caller(fn);
        else fn();
    }

    void failed_if_in_txn()
    {
        failed_ = db_->in_transaction();
        db_->fail_transaction();
    }
    // The statement's notices (docs/sql-session-messages-design.md, S2), as a
    // server's would come.
    void keep_notices(const sql::Statement& st)
    {
        if (st.notices().empty()) return;
        // client_min_messages, as a server's: warning hides NOTICEs, error both.
        auto level = db_->show("client_min_messages");
        const std::string l = level ? *level : std::string("notice");
        for (const auto& n: st.notices()) {
            if (l == "error" || (l == "warning" && n.severity != "WARNING")) continue;
            notices_.push_back(Notice{n.severity, n.message, n.detail});
        }
    }
    std::vector<Notice> notices_;

    int home_;
    std::optional<sql::Database> db_;
    std::string path_;
    bool failed_{};
    sql::embedded::Call* call_{};
};

}

std::unique_ptr<Connection> open_embedded(const std::string& path, std::optional<RunError>& err)
{
    const int home = sql::embedded::place();
    std::optional<sql::Database> db;
    auto open = [&] {
        auto d = path.empty() ? sql::Database::open() : sql::Database::open(path);
        if (!d) err = error_of(d.error());
        else db.emplace(std::move(*d));
    };
    if (home < 0 || !sql::embedded::run(home, [&](auto&) { open(); })) open();
    if (!db) return nullptr;
    return std::make_unique<Embedded>(home, std::move(db), path);
}

}
