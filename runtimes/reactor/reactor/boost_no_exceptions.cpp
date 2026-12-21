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

// The reactor is built with -fno-exceptions, so Boost (BOOST_NO_EXCEPTIONS)
// leaves boost::throw_exception() to the program. What Boost throws in the
// reactor's code is a programming error (bad_weak_ptr from
// shared_from_this() on an object no shared pointer owns, bad_any_cast of an
// option read with the wrong type): it terminates.

#include <memoria/core/error.hpp>

#include <boost/throw_exception.hpp>

#include <exception>

namespace boost {

void throw_exception(const std::exception& ex)
{
    memoria::panic("Boost raised an error: {}", ex.what());
}

void throw_exception(const std::exception& ex, const boost::source_location& loc)
{
    memoria::panic("Boost raised an error at {}:{}: {}", loc.file_name(), loc.line(), ex.what());
}

}
