
// Copyright 2017-2025 Victor Smirnov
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

#include <memoria/reactor/message/message.hpp>

#include <boost/smart_ptr/make_local_shared_object.hpp>

#include <concepts>
#include <exception>
#include <string>
#include <tuple>
#include <type_traits>

namespace memoria {
namespace reactor {

template <typename RtnType, typename Fn, typename... Args>
class LambdaMessage: public Message {

protected:    
    using Base = Message;
    
    using Base::return_;
    using Base::exception_;
    
    Fn fn_;
    std::tuple<Args...> args_;
    
    RtnType result_;
    
public:
    template <typename... CtrArgs>
    LambdaMessage(int cpu, bool one_way, Fn&& fn, CtrArgs&&... args): 
        Base(cpu, one_way),
        fn_(std::move(fn)), 
        args_(std::make_tuple(std::forward<CtrArgs>(args)...))
    {}
    
    virtual void process() noexcept
    {
        run_capturing(exception_, [&]{
            result_ = std::apply(fn_, args_);
        });
                
        return_ = true;
    }
    
    RtnType result() const 
    {
        if (exception_) {
            std::rethrow_exception(exception_);
        }
        
        return result_;    
    }
    
    virtual void finish() 
    {
        if (one_way_)
        {
            delete this;
        }
    }
    
    virtual std::string describe() {return std::string("LambdaMessage: ") + typeid(Fn).name() + ", return: " + (return_ ? "true" : "false");}
};


template <typename Fn, typename... Args>
class LambdaMessage<void, Fn, Args...>: public Message {
protected:    
    Fn fn_;
    std::tuple<Args...> args_;
    
public:
    template <typename... CtrArgs>
    LambdaMessage(int cpu, bool one_way, Fn&& fn, CtrArgs&&... args): 
        Message(cpu, one_way),
        fn_(std::move(fn)), 
        args_(std::make_tuple(std::forward<CtrArgs>(args)...))
    {
        run_in_fiber_ = true;
    }
    
    virtual void process() noexcept
    {
        run_capturing(exception_, [&]{
            std::apply(fn_, args_);
        });
        return_ = true;
    }
    
    virtual void finish() 
    {
        if (one_way_) {
            delete this;
        }
    }
    
    void result() const 
    {
        if (exception_) 
        {
            std::rethrow_exception(exception_);
        }
    }
    
    virtual std::string describe() {return std::string("LambdaMessage: ") + typeid(Fn).name() + ", return: " + (return_ ? "true" : "false");}
};

// A failure of a one-way message's function: printed to stderr, as a
// fire-and-forget shared-queue task's (M-R14: dropped without a word).
void report_one_way_failure(const std::string& what) noexcept;

// What an exception says, where exceptions are on (as run_capturing()).
template <typename = void>
std::string exception_text(std::exception_ptr ex) noexcept
{
#if __cpp_exceptions
    try {
        std::rethrow_exception(ex);
    }
    catch (const std::exception& e) {
        return e.what();
    }
    catch (...) {
    }
#else
    (void)ex;
#endif
    return "an exception";
}

template <typename RtnType, typename Fn, typename... Args>
class OneWayLambdaMessage: public LambdaMessage<RtnType, Fn, Args...> {
    
    using Base = LambdaMessage<RtnType, Fn, Args...>;
    
    using Base::exception_;
    
public:
    
    template <typename F, typename... CtrArgs>
    OneWayLambdaMessage(int cpu, F&& fn, CtrArgs&&... args):
        Base(cpu, true, Fn(std::forward<F>(fn)), std::forward<CtrArgs>(args)...)
    {}

    virtual void finish()
    {
    }

    virtual void dispose() noexcept {
        if (this->return_) {
            if (exception_) {
                report_one_way_failure(exception_text(exception_));
            }
            else if constexpr (!std::is_void_v<RtnType>) {
                if constexpr (requires (const RtnType& r) { { r.has_value() } -> std::convertible_to<bool>; to_string(r.error()); }) {
                    if (!this->result_.has_value()) {
                        report_one_way_failure(to_string(this->result_.error()));
                    }
                }
            }
        }
        delete this;
    }
};



template <typename Fn, typename... Args>
auto make_lambda_message(int cpu, Fn&& fn, Args&&... args) 
{
    using RtnType = std::invoke_result_t<std::decay_t< Fn >, std::decay_t< Args > ...>;
    
    using MsgType = LambdaMessage<RtnType, Fn, Args...>;
    
    return std::make_unique<MsgType>(cpu, std::forward<Fn>(fn), std::forward<Args>(args)...);
}


template <typename Fn, typename... Args>
auto make_one_way_lambda_message(int cpu, Fn&& fn, Args&&... args) 
{
    using RtnType = std::invoke_result_t<std::decay_t< Fn >, std::decay_t< Args > ...>;    
    // Copies: the sender does not wait (M-R14: a const lvalue functor was
    // kept as a reference to the caller's object).
    using MsgType = OneWayLambdaMessage<RtnType, std::decay_t<Fn>, std::decay_t<Args>...>;

    // A plain allocation on the sending CPU's heap; the receiving CPU
    // deletes the message after it runs (Message::dispose()), a remote free.
    // A pool per sending thread can't be given blocks back on another one.
    return new MsgType(cpu, std::forward<Fn>(fn), std::forward<Args>(args)...);
}

    
}}
