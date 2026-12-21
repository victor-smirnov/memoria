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

// TEMPORARY: see error_adapters.hpp.

#include <memoria/core/error_adapters.hpp>
#include <memoria/core/tools/generic_error.hpp>

#include <new>
#include <ostream>
#include <system_error>

namespace memoria {

ErrorException::ErrorException(Error&& error):
    error_(std::make_shared<Error>(std::move(error))),
    what_(to_string(*error_))
{}

const char* ErrorException::what() const noexcept {
    return what_.c_str();
}

std::string ErrorException::message() const noexcept {
    return error_->empty() ? what_ : describe(*error_);
}

void ErrorException::dump(std::ostream& out) const noexcept {
    out << message() << std::flush;
}

Error ErrorException::take_error() const noexcept
{
    if (!error_->empty()) {
        return std::move(*error_);
    }
    return make_error(ErrorCode::EXCEPTION, "{}", what_);
}

void throw_error(Error&& error) {
    throw ErrorException(std::move(error));
}

Error error_from_exception(std::exception_ptr ex)
{
    try {
        std::rethrow_exception(ex);
    }
    catch (const ErrorException& e) {
        return e.take_error();
    }
    catch (const std::bad_alloc&) {
        throw;
    }
    catch (const std::system_error& e) {
        return make_error(ErrorCode::IO, "{}", e.what());
    }
    catch (const MemoriaThrowable& e) {
        return make_error(ErrorCode::EXCEPTION, "{}", e.message());
    }
    catch (const std::exception& e) {
        return make_error(ErrorCode::EXCEPTION, "{}", e.what());
    }
    catch (...) {
        return make_error(ErrorCode::EXCEPTION, "unknown exception");
    }
}

}
