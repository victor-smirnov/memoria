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

#pragma once

// Constructors that can fail (docs/error-model.md, "Constructors that can fail").
//
// An object with a long initialization takes an error holder as its first
// constructor argument. The constructor is private and memoria::Construct is
// its friend, so the object can only be made through make_unique_init(),
// make_shared_init() or make_local_shared_init(), which check the holder:
//
//   class Server {
//       friend struct memoria::Construct;
//       FileDescriptor fd_;            // empty state: fd = -1
//       Server(Error& err, uint16_t port) {
//           MEMORIA_CTOR_TRY(err, fd_, open_socket(port));
//           MEMORIA_CTOR_TRY_VOID(err, bind(fd_, port));
//       }
//   public:
//       Expected<void> post_init();    // optional: the part that needs `this` shared
//   };
//
//   LOGOS_TRY(auto server, make_shared_init<Server>(port));
//
// The constructor returns normally after a failure, so the object's destructor
// runs. It must accept any partial state: each resource is held by a member
// that has an empty state.
//
// Simple classes use a static create() that does the fallible work first and
// then calls a constructor that cannot fail; they need nothing from this file.

#include <memoria/core/error.hpp>

#include <boost/smart_ptr/local_shared_ptr.hpp>
#include <boost/smart_ptr/shared_ptr.hpp>

#include <concepts>
#include <memory>
#include <type_traits>
#include <utility>

namespace memoria {

// The friend of classes with error-holder constructors. Only the functions
// below use it.
struct Construct {
    template <typename T, typename... Args>
    static T* make(Error& err, Args&&... args) {
        return new T(err, std::forward<Args>(args)...);
    }

    template <typename T>
    static void destroy(T* ptr) noexcept {
        delete ptr;
    }

    template <typename T>
    static Expected<void> post_init(T& obj)
    {
        if constexpr (requires {{obj.post_init()} -> std::same_as<Expected<void>>;}) {
            return obj.post_init();
        }
        else {
            return {};
        }
    }

    // A deleter for the smart pointers, so a class can keep its destructor
    // private too.
    struct Deleter {
        template <typename T>
        void operator()(T* ptr) const noexcept {
            Construct::destroy(ptr);
        }
    };
};

namespace detail {

// Constructs T with an error holder. On failure the object is destroyed and
// the error returned; otherwise ownership goes to wrap(ptr).
template <typename T, typename Wrap, typename... Args>
auto construct_init(Wrap&& wrap, Args&&... args)
    -> Expected<decltype(wrap(static_cast<T*>(nullptr)))>
{
    Error err{};
    T* ptr = Construct::make<T>(err, std::forward<Args>(args)...);
    if (!err.empty()) [[unlikely]] {
        Construct::destroy(ptr);
        return std::unexpected(std::move(err));
    }

    auto owner = wrap(ptr);
    LOGOS_TRY_VOID(Construct::post_init(*owner));
    return owner;
}

}

template <typename T>
using InitUniquePtr = std::unique_ptr<T, Construct::Deleter>;

// T(err, args...), then T::post_init() if T has one.
template <typename T, typename... Args>
Expected<InitUniquePtr<T>> make_unique_init(Args&&... args)
{
    return detail::construct_init<T>([](T* ptr) {
        return InitUniquePtr<T>(ptr);
    }, std::forward<Args>(args)...);
}

// As make_unique_init(), owned by a std::shared_ptr. post_init() runs after
// the shared pointer owns the object, so it can use shared_from_this().
template <typename T, typename... Args>
Expected<std::shared_ptr<T>> make_shared_init(Args&&... args)
{
    return detail::construct_init<T>([](T* ptr) {
        return std::shared_ptr<T>(ptr, Construct::Deleter{});
    }, std::forward<Args>(args)...);
}

// As make_shared_init(), with boost::local_shared_ptr (memoria::LocalSharedPtr).
template <typename T, typename... Args>
Expected<boost::local_shared_ptr<T>> make_local_shared_init(Args&&... args)
{
    return detail::construct_init<T>([](T* ptr) {
        return boost::local_shared_ptr<T>(ptr, Construct::Deleter{});
    }, std::forward<Args>(args)...);
}

}


// In a constructor with an error holder: the value of `expr` into `decl`, or
// store the error in `err` and return from the constructor.
//   MEMORIA_CTOR_TRY(err, fd_, open_socket(port));
//   MEMORIA_CTOR_TRY(err, auto size, file_size(fd_));
// The same rules as LOGOS_TRY: one per line, braces around if/else bodies.
#define MEMORIA_CTOR_TRY(err, decl, expr)                                           \
    auto LOGOS_PP_CAT(_memoria_ctor_r_, __LINE__) = (expr);                         \
    if (!LOGOS_PP_CAT(_memoria_ctor_r_, __LINE__)) [[unlikely]] {                   \
        (err) = std::move(LOGOS_PP_CAT(_memoria_ctor_r_, __LINE__).error());        \
        return;                                                                     \
    }                                                                               \
    decl = std::move(*LOGOS_PP_CAT(_memoria_ctor_r_, __LINE__))

#define MEMORIA_CTOR_TRY_VOID(err, expr)                                            \
    auto LOGOS_PP_CAT(_memoria_ctor_rv_, __LINE__) = (expr);                        \
    if (!LOGOS_PP_CAT(_memoria_ctor_rv_, __LINE__)) [[unlikely]] {                  \
        (err) = std::move(LOGOS_PP_CAT(_memoria_ctor_rv_, __LINE__).error());       \
        return;                                                                     \
    }
