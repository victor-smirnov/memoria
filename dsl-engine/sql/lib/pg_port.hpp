// The port of PostgreSQL's pg_trgm and full text search
// (docs/sql-fts-extensions-design.md): the engine's side of a call into the
// ported sources, without their headers' macros. pg_port_rt.cpp holds the
// port's runtime (PostgreSQL's names); the engine's functions over the sources
// (pg_trgm.cpp, ...) use this.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace memoria::sql::tsearch { class Objects; }

namespace memoria::sql::pg_port {

// An error or a notice the sources reported (ereport).
struct Report {
    int elevel{};   // PostgreSQL's: NOTICE 18, WARNING 19, ERROR 21
    std::string sqlstate;
    std::string message;
    std::string detail;
    std::string hint;
    std::string context;   // errcontext()'s lines
};

inline constexpr int Notice = 18, Warning = 19, Error = 21;

// What a call needs from the engine: the database's locale, the session's
// settings, where notices go.
struct Env {
    int ctype_kind{};             // pgre_raw::Ctype of the database's (0: C)
    uint16_t collation{};         // the engine's collation of the database's ctype (collate_case)
    std::function<std::optional<std::string> (std::string_view)> setting;       // a setting's value
    std::function<void (std::string_view, std::string_view)> set_setting;       // SetConfigOption
    std::function<std::string (float)> float4_out;                              // float4out
    // FTS2: a json's (jsonb's) values in order, as iterate_json(b)_values
    // gives them by its flags (jsonfuncs.h's JsonToIndex); a jsonb flag
    // array's elements (nullopt: not an array or a scalar; an element
    // nullopt: not a string); the value with its strings replaced in order.
    std::optional<std::vector<std::string>> (*json_values)(std::string_view image, bool jsonb, uint32_t flags) = nullptr;
    std::optional<std::vector<std::optional<std::string>>> (*jsonb_flag_items)(std::string_view image) = nullptr;
    std::optional<std::string> (*json_replace)(std::string_view image, bool jsonb, const std::vector<std::string>& strings) = nullptr;
    std::vector<Report>* notices{};
    // FTS3: the text search objects the statement sees (its database's and the
    // built-ins; null: the built-ins alone).
    const tsearch::Objects* ts_objects{};
};

// share/tsearch_data's file `name` (english.stop) built into the engine
// (lib/pg_tsearch_data.cpp); none: not one of them.
std::optional<std::string_view> builtin_tsearch_file(std::string_view name);
// FTS3b: the directory searched before the built-in files (Database::set_tsearch_data).
void set_tsearch_data_dir(std::string dir);
const std::string& tsearch_data_dir() noexcept;

// The running call's Env (none outside a Call).
const Env* current_env();

// The last soft error a call recorded (an ErrorSaveContext the engine passed).
const Report& soft_error();

// A call into the sources: its arena (palloc) freed at its end, its error
// (ereport ERROR) returned. Calls nest (a source's function calling back).
class Call {
public:
    explicit Call(const Env& env);
    ~Call();
    Call(const Call&) = delete;
    Call& operator=(const Call&) = delete;

    // fn(arg) in the sources' world: true, or false and error() set.
    bool run(void (*fn)(void*), void* arg);
    template <typename F>
    bool run(F&& f)
    {
        using G = std::remove_reference_t<F>;
        return run([](void* p) { (*static_cast<G*>(p))(); }, static_cast<void*>(&f));
    }
    const Report& error() const { return error_; }

private:
    const Env* prev_env_;
    void* prev_arena_;
    void* arena_;   // the call's memory context
    Report error_;
};

}
