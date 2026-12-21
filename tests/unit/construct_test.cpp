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

// Constructors that can fail: the error holder, make_*_init() and the
// MEMORIA_CTOR_TRY macros (core/construct.hpp, docs/error-model.md).

#include <memoria/core/construct.hpp>

#include "expected_checks.hpp"

#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <optional>
#include <string>

using namespace memoria;
using memoria::tests::require_ok;

namespace {

// Counts acquired and released resources, so a test sees what the destructor
// of a partly built object did.
struct Ledger {
    int acquired{};
    int released{};
    int destroyed{};
    int post_inits{};
    bool shared_in_post_init{};
};

// A resource with an empty state, like a file descriptor of -1.
class Resource {
    Ledger* ledger_{};
public:
    Resource() = default;
    explicit Resource(Ledger* ledger): ledger_(ledger) {++ledger_->acquired;}
    Resource(Resource&& other) noexcept: ledger_(std::exchange(other.ledger_, nullptr)) {}
    Resource& operator=(Resource&& other) noexcept {
        reset();
        ledger_ = std::exchange(other.ledger_, nullptr);
        return *this;
    }
    ~Resource() noexcept {reset();}

    bool empty() const noexcept {return ledger_ == nullptr;}

private:
    void reset() noexcept {
        if (ledger_) {
            ++ledger_->released;
            ledger_ = nullptr;
        }
    }
};

Expected<Resource> acquire(Ledger* ledger, bool fail, const char* what)
{
    if (fail) {
        return make_error(ErrorCode::IO, "can't acquire {}", what);
    }
    return Resource(ledger);
}

Expected<void> check(bool fail)
{
    if (fail) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "check failed");
    }
    return {};
}

struct Plan {
    bool fail_first{};
    bool fail_check{};
    bool fail_second{};
    bool fail_post_init{};
};

// Three steps; any of them can fail.
class Widget: public std::enable_shared_from_this<Widget> {
    friend struct memoria::Construct;

    Ledger* ledger_;
    Resource first_;
    Resource second_;
    int size_{};
    bool fail_post_init_;

    Widget(Error& err, Ledger* ledger, Plan plan):
        ledger_(ledger), fail_post_init_(plan.fail_post_init)
    {
        MEMORIA_CTOR_TRY(err, first_, acquire(ledger_, plan.fail_first, "first"));
        MEMORIA_CTOR_TRY_VOID(err, check(plan.fail_check));
        MEMORIA_CTOR_TRY(err, second_, acquire(ledger_, plan.fail_second, "second"));
        MEMORIA_CTOR_TRY(err, int size, Expected<int>(42));
        size_ = size;
    }

    ~Widget() noexcept {
        ++ledger_->destroyed;
    }

public:
    Expected<void> post_init()
    {
        ++ledger_->post_inits;
        if (fail_post_init_) {
            return make_error(ErrorCode::CONFLICT, "post_init failed");
        }
        ledger_->shared_in_post_init = !weak_from_this().expired();
        return {};
    }

    int size() const noexcept {return size_;}
    bool has_first() const noexcept {return !first_.empty();}
    bool has_second() const noexcept {return !second_.empty();}
};

// No post_init(): make_*_init() only checks the holder.
class Plain {
    friend struct memoria::Construct;
    int value_;

    Plain(Error& err, int value): value_(value)
    {
        if (value < 0) {
            err = make_error(ErrorCode::INVALID_ARGUMENT, "negative value {}", value);
        }
    }

public:
    int value() const noexcept {return value_;}
};

}


TEST_CASE("construct: make_unique_init builds the object and calls post_init", "[construct]")
{
    Ledger ledger;
    {
        auto widget = require_ok(make_unique_init<Widget>(&ledger, Plan{}));
        CHECK(widget->size() == 42);
        CHECK(widget->has_first());
        CHECK(widget->has_second());
        CHECK(ledger.post_inits == 1);
        CHECK(ledger.acquired == 2);
        CHECK(ledger.released == 0);
    }
    CHECK(ledger.destroyed == 1);
    CHECK(ledger.released == 2);
}

TEST_CASE("construct: a failed constructor runs the destructor on the partial state", "[construct]")
{
    SECTION("first step")
    {
        Ledger ledger;
        auto result = make_unique_init<Widget>(&ledger, Plan{.fail_first = true});
        REQUIRE_ERROR(result, ErrorCode::IO);
        CHECK(to_string(result.error()) == "can't acquire first");
        CHECK(ledger.acquired == 0);
        CHECK(ledger.destroyed == 1);
        CHECK(ledger.post_inits == 0);
    }

    SECTION("a void step in the middle")
    {
        Ledger ledger;
        auto result = make_shared_init<Widget>(&ledger, Plan{.fail_check = true});
        REQUIRE_ERROR(result, ErrorCode::INVALID_ARGUMENT);
        CHECK(ledger.acquired == 1);
        CHECK(ledger.released == 1);
        CHECK(ledger.destroyed == 1);
        CHECK(ledger.post_inits == 0);
    }

    SECTION("last step")
    {
        Ledger ledger;
        auto result = make_local_shared_init<Widget>(&ledger, Plan{.fail_second = true});
        REQUIRE_ERROR(result, ErrorCode::IO);
        CHECK(to_string(result.error()) == "can't acquire second");
        CHECK(ledger.acquired == 1);
        CHECK(ledger.released == 1);
        CHECK(ledger.destroyed == 1);
        CHECK(ledger.post_inits == 0);
    }
}

TEST_CASE("construct: a failed post_init releases the object", "[construct]")
{
    Ledger ledger;
    auto result = make_shared_init<Widget>(&ledger, Plan{.fail_post_init = true});
    REQUIRE_ERROR(result, ErrorCode::CONFLICT);
    CHECK(ledger.post_inits == 1);
    CHECK(ledger.acquired == 2);
    CHECK(ledger.released == 2);
    CHECK(ledger.destroyed == 1);
}

TEST_CASE("construct: post_init of make_shared_init sees the shared owner", "[construct]")
{
    Ledger shared;
    auto widget = require_ok(make_shared_init<Widget>(&shared, Plan{}));
    CHECK(shared.shared_in_post_init);
    CHECK(widget.use_count() == 1);

    Ledger unique;
    auto owned = require_ok(make_unique_init<Widget>(&unique, Plan{}));
    CHECK_FALSE(unique.shared_in_post_init);
}

TEST_CASE("construct: a class without post_init", "[construct]")
{
    auto ok = require_ok(make_unique_init<Plain>(5));
    CHECK(ok->value() == 5);

    auto shared = require_ok(make_shared_init<Plain>(6));
    CHECK(shared->value() == 6);

    REQUIRE_ERROR(make_unique_init<Plain>(-1), ErrorCode::INVALID_ARGUMENT);
    REQUIRE_ERROR(make_local_shared_init<Plain>(-2), ErrorCode::INVALID_ARGUMENT);
}
