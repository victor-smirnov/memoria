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

#include <memoria/core/error.hpp>
#include <memoria/core/config.hpp>
#include <memoria/core/types.hpp>

#include <logos/writ/config.hpp>

#include <cstring>

namespace memoria {

std::string_view to_string(ErrorCategory category) noexcept
{
    switch (category) {
        case ErrorCategory::INTERNAL:         return "INTERNAL";
        case ErrorCategory::IO:               return "IO";
        case ErrorCategory::CORRUPT_DATA:     return "CORRUPT_DATA";
        case ErrorCategory::OUT_OF_SPACE:     return "OUT_OF_SPACE";
        case ErrorCategory::INVALID_ARGUMENT: return "INVALID_ARGUMENT";
        case ErrorCategory::NOT_FOUND:        return "NOT_FOUND";
        case ErrorCategory::CONFLICT:         return "CONFLICT";
        case ErrorCategory::UNSUPPORTED:      return "UNSUPPORTED";
        case ErrorCategory::EXCEPTION:        return "EXCEPTION";
    }
    return "UNKNOWN_CATEGORY";
}

std::string_view to_string(ErrorCode code) noexcept
{
    switch (code) {
        case ErrorCode::INTERNAL:         return "INTERNAL";
        case ErrorCode::IO:               return "IO";
        case ErrorCode::END_OF_FILE:      return "END_OF_FILE";
        case ErrorCode::TLS:              return "TLS";
        case ErrorCode::CORRUPT_DATA:     return "CORRUPT_DATA";
        case ErrorCode::OUT_OF_SPACE:     return "OUT_OF_SPACE";
        case ErrorCode::INVALID_ARGUMENT: return "INVALID_ARGUMENT";
        case ErrorCode::PARSE_ERROR:      return "PARSE_ERROR";
        case ErrorCode::NOT_FOUND:        return "NOT_FOUND";
        case ErrorCode::CONFLICT:         return "CONFLICT";
        case ErrorCode::CLOSED:           return "CLOSED";
        case ErrorCode::REFUSED:          return "REFUSED";
        case ErrorCode::UNSUPPORTED:      return "UNSUPPORTED";
        case ErrorCode::EXCEPTION:        return "EXCEPTION";
    }
    return "UNKNOWN_CODE";
}


namespace {

// Writ/C++ scalar codes (logos/writ/config.hpp) by name and Memoria category.
struct WritCodeInfo {
    std::string_view name;
    ErrorCategory category;
};

const WritCodeInfo* writ_code_info(uint64_t code) noexcept
{
    using logos::writ::ErrCode;
    static const WritCodeInfo parse_error    {"writ::parse_error",    ErrorCategory::INVALID_ARGUMENT};
    static const WritCodeInfo template_error {"writ::template_error", ErrorCategory::INVALID_ARGUMENT};
    static const WritCodeInfo out_of_memory  {"writ::out_of_memory",  ErrorCategory::OUT_OF_SPACE};
    static const WritCodeInfo field_dropped  {"writ::field_dropped",  ErrorCategory::OUT_OF_SPACE};
    static const WritCodeInfo unencodable    {"writ::unencodable",    ErrorCategory::UNSUPPORTED};
    static const WritCodeInfo bad_image      {"writ::bad_image",      ErrorCategory::CORRUPT_DATA};
    static const WritCodeInfo too_deep       {"writ::too_deep",       ErrorCategory::UNSUPPORTED};
    static const WritCodeInfo unknown_type   {"writ::unknown_type",   ErrorCategory::NOT_FOUND};

    switch (static_cast<ErrCode>(code)) {
        case ErrCode::parse_error:    return &parse_error;
        case ErrCode::template_error: return &template_error;
        case ErrCode::out_of_memory:  return &out_of_memory;
        case ErrCode::field_dropped:  return &field_dropped;
        case ErrCode::unencodable:    return &unencodable;
        case ErrCode::bad_image:      return &bad_image;
        case ErrCode::too_deep:       return &too_deep;
        case ErrCode::unknown_type:   return &unknown_type;
    }
    return nullptr;
}

// The path relative to the Memoria source root, when it is under it.
std::string_view source_path(const char* file) noexcept
{
#ifdef MEMORIA_SRC
    static constexpr std::string_view root = MMA_TOSTRING(MEMORIA_SRC);
    std::string_view path(file);
    if (path.starts_with(root) && path.size() > root.size() && path[root.size()] == '/') {
        return path.substr(root.size() + 1);
    }
    return path;
#else
    return file;
#endif
}

void append_scalar(std::string& out, uint64_t code)
{
    if (is_memoria_code(code)) {
        out += to_string(static_cast<ErrorCode>(code));
    }
    else if (const WritCodeInfo* info = writ_code_info(code)) {
        out += info->name;
    }
    else {
        out += fmt::format("error code {:#x}", code);
    }
}

}


ErrorInfo::ErrorInfo(ErrorCode code, std::string message, const std::source_location& location, Error cause):
    code_(code),
    message_(std::move(message)),
    cause_(std::move(cause)),
    location_(location)
{
#ifndef NDEBUG
    stacktrace_ = std::stacktrace::current(1);
#endif
}

ErrorInfo::~ErrorInfo() noexcept = default;


Unexpected Unexpected::caused_by(Error&& cause) && noexcept
{
    if (error().is_heap()) {
        if (ErrorInfo* info = dynamic_cast<ErrorInfo*>(error().obj())) {
            info->set_cause(std::move(cause));
        }
    }
    return Unexpected(std::move(error()));
}


namespace detail {

Error new_error(ErrorCode code, std::string&& message, const std::source_location& location, Error&& cause) noexcept
{
    return Error::make<ErrorInfo>(code, std::move(message), location, std::move(cause));
}

Error new_context(Error&& cause, std::string&& message, const std::source_location& location) noexcept
{
    ErrorCode code = error_code(cause);
    return Error::make<ErrorInfo>(code, std::move(message), location, std::move(cause));
}

void panic(std::string&& message, const std::source_location& location)
{
    std::string text = fmt::format(
        "PANIC: {} at {}:{} ({})",
        message, source_path(location.file_name()), location.line(), location.function_name()
    );
    ::memoria::terminate(text.c_str());
}

std::string errno_text(int errno_value)
{
    char buf[256];
    // The GNU strerror_r: returns the text, in buf or a static string.
    const char* text = ::strerror_r(errno_value, buf, sizeof(buf));
    return fmt::format("{} (errno {})", text, errno_value);
}

}


const ErrorInfo* error_info(const Error& error) noexcept
{
    if (error.is_heap()) {
        return dynamic_cast<const ErrorInfo*>(error.obj());
    }
    return nullptr;
}

ErrorCode error_code(const Error& error) noexcept
{
    if (const ErrorInfo* info = error_info(error)) {
        return info->code();
    }
    if (error.is_scalar()) {
        uint64_t code = error.code();
        if (is_memoria_code(code)) {
            return static_cast<ErrorCode>(code);
        }
        if (const WritCodeInfo* info = writ_code_info(code)) {
            return static_cast<ErrorCode>(detail::error_code_of(info->category, 0));
        }
    }
    return ErrorCode::INTERNAL;
}

ErrorCategory error_category(const Error& error) noexcept {
    return category_of(error_code(error));
}

const Error* error_cause(const Error& error) noexcept
{
    if (const ErrorInfo* info = error_info(error)) {
        if (!info->cause().empty()) {
            return &info->cause();
        }
    }
    return nullptr;
}

const Error& root_cause(const Error& error) noexcept
{
    const Error* current = &error;
    while (const Error* next = error_cause(*current)) {
        current = next;
    }
    return *current;
}

bool has_error_code(const Error& error, ErrorCode code) noexcept
{
    for (const Error* current = &error; current; current = error_cause(*current)) {
        if (error_code(*current) == code) {
            return true;
        }
    }
    return false;
}


std::string to_string(const Error& error)
{
    std::string out;
    for (const Error* current = &error; current; current = error_cause(*current)) {
        if (current != &error) {
            out += ": ";
        }
        if (current->is_scalar()) {
            append_scalar(out, current->code());
        }
        else {
            out += current->message();
        }
    }
    return out;
}

std::string describe(const Error& error)
{
    std::string out;
    const std::stacktrace* trace = nullptr;

    for (const Error* current = &error; current; current = error_cause(*current))
    {
        out += current == &error ? "" : "  caused by ";
        if (current->is_scalar()) {
            append_scalar(out, current->code());
            out += "\n";
        }
        else if (const ErrorInfo* info = error_info(*current)) {
            fmt::format_to(std::back_inserter(out), "{}: {}\n    at {}:{} ({})\n",
                to_string(info->code()), info->message(),
                source_path(info->location().file_name()), info->location().line(),
                info->location().function_name()
            );
            if (!info->stacktrace().empty()) {
                trace = &info->stacktrace();
            }
        }
        else if (current->empty()) {
            out += "(no error)\n";
        }
        else {
            out += current->message();
            out += "\n";
        }
    }

    if (trace) {
        out += "  stack of the innermost error:\n";
        out += std::to_string(*trace);
        out += "\n";
    }

    return out;
}

}
