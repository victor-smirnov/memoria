
// Copyright 2017 Victor Smirnov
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

#include <memoria/reactor/application.hpp>

#include <memoria/core/memory/cpu_owned_ptr.hpp>
#include <memoria/core/memory/heaps.hpp>

#include <bit>
#include <optional>
#include <string_view>


#include "linux/linux_socket.hpp"


#include "posix/posix_application_impl.hpp"


namespace memoria {
namespace reactor {

namespace detail {
	std::vector<U8String> arg_list_as_vector(const char* const * args)
	{
		std::vector<U8String> v;

		while (args && *args){
			v.emplace_back(*args);
			++args;
		}

		return v;
	}
}

ApplicationInit::ApplicationInit() {
    InitSockets();
}

ApplicationInit::~ApplicationInit() {
    DestroySockets();
}

Application* Application::application_;
    
Application::Application(CommandLine&& cmd_line, char** argv, char** envp):
    options_(std::move(cmd_line.options)),
    descr_(std::move(cmd_line.descr)),
    smp_{},
    reactors_(),
    shutdown_hook_([](){engine().stop();}),
    args_(detail::arg_list_as_vector(argv)),
    env_(Environment::create(envp))
{

    debug_ = options_["debug"].as<bool>();
    
    application_ = this;
    iopoll_timeout_ = options_["io-timeout"].as<uint64_t>();
    if (options_.count("idle-spin")) {
        idle_spin_ = options_["idle-spin"].as<int64_t>();
    }

    threads_ = options_["threads"].as<uint32_t>();
}

Application::Application(const Settings& settings):
    options_(),
    descr_(),
    smp_{},
    reactors_(),
    shutdown_hook_([](){engine().stop();}),
    args_(),
    env_(Environment::create(nullptr))
{
    application_ = this;
    iopoll_timeout_ = settings.iopoll_timeout_ms;
    idle_spin_ = settings.idle_spin_us;
    threads_ = settings.threads;
}

void Application::stop()
{
    shutdown();
    join();
    smp_->free_batches_left();
}

namespace {

// "4096", "512K", "16M", "2G", "1T" (binary multiples); nullopt otherwise.
std::optional<size_t> parse_memory_size(std::string_view text)
{
    size_t digits = 0;
    while (digits < text.size() && text[digits] >= '0' && text[digits] <= '9') {
        digits++;
    }
    if (digits == 0) {
        return std::nullopt;
    }

    unsigned shift = 0;
    std::string_view suffix = text.substr(digits);
    if (suffix.size() > 1) {
        return std::nullopt;
    }
    if (suffix.size() == 1) {
        switch (suffix[0]) {
            case 'k': case 'K': shift = 10; break;
            case 'm': case 'M': shift = 20; break;
            case 'g': case 'G': shift = 30; break;
            case 't': case 'T': shift = 40; break;
            default: return std::nullopt;
        }
    }

    size_t value = 0;
    for (size_t c = 0; c < digits; c++) {
        if (__builtin_mul_overflow(value, size_t{10}, &value) ||
            __builtin_add_overflow(value, static_cast<size_t>(text[c] - '0'), &value))
        {
            return std::nullopt;
        }
    }
    if (shift && value > (SIZE_MAX >> shift)) {
        return std::nullopt;
    }
    return value << shift;
}

Expected<size_t> memory_option(const boost::program_options::variables_map& options, const char* name, size_t fallback)
{
    if (!options.count(name)) {
        return fallback;
    }
    const std::string& text = options[name].as<std::string>();
    if (text.empty()) {
        return fallback;
    }
    if (auto size = parse_memory_size(text)) {
        return *size;
    }
    return make_error(ErrorCode::INVALID_ARGUMENT,
                      "--{} {}: expected a number of bytes, or a number with K, M, G or T", name, text);
}

constexpr size_t DEFAULT_RESERVE_PER_CPU = size_t{64} << 30;
constexpr size_t MAX_RESERVE_PER_CPU = size_t{1} << 43;

// A CPU task (memory::CpuOwnedPtr's deletion) as a one-way message, run in
// the event loop of the target CPU and deleted there.
class CpuTaskMessage final: public Message {
    memory::CpuTask task_;
    void* arg_;
public:
    CpuTaskMessage(int cpu, memory::CpuTask task, void* arg):
        Message(cpu, true), task_(task), arg_(arg)
    {}

    void process() noexcept override {
        task_(arg_);
    }

    void finish() override {}

    void dispose() noexcept override {
        delete this;
    }

    // The CPU stopped before it took the task (it was accepting when the
    // sender looked): the task runs here, as CpuOwnedPtr's does when the
    // send fails (M-R20, M-R14's open item: it was lost).
    void undelivered() noexcept override {
        task_(arg_);
        delete this;
    }

    std::string describe() override {
        return "CpuTaskMessage";
    }
};

}


Expected<void> Application::start_memory()
{
    if (memory::heaps_started()) {
        if (memory::heap_cpus() < threads_) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "the CPU heaps are started for {} CPUs, and {} threads are asked for",
                              memory::heap_cpus(), threads_);
        }
        return {};
    }

    LOGOS_TRY(size_t process_limit, memory_option(options_, "memory", memory::UNLIMITED));
    LOGOS_TRY(size_t per_cpu, memory_option(options_, "memory-per-cpu", 0));

    size_t derived = per_cpu;
    if (!derived && process_limit != memory::UNLIMITED) {
        derived = (process_limit - process_limit / 8) / threads_;
    }
    size_t reserve_default = DEFAULT_RESERVE_PER_CPU;
    if (derived > DEFAULT_RESERVE_PER_CPU / 4) {
        reserve_default = std::min(MAX_RESERVE_PER_CPU, std::bit_ceil(derived) * 4);
    }
    LOGOS_TRY(size_t reserve, memory_option(options_, "memory-reserve", reserve_default));

    if (reserve > MAX_RESERVE_PER_CPU) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "--memory-reserve {} is larger than {}", reserve, MAX_RESERVE_PER_CPU);
    }
    if (per_cpu && process_limit != memory::UNLIMITED && per_cpu > process_limit) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "--memory-per-cpu {} is larger than --memory {}", per_cpu, process_limit);
    }
    if (derived > reserve) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "the limit per CPU, {} bytes, is larger than the reserve, {}",
                          derived, reserve);
    }

    memory::HeapConfig config;
    config.cpus = threads_;
    config.reserve_per_cpu = reserve;
    config.limit_per_cpu = per_cpu;
    config.process_limit = process_limit;
    memory::start_heaps(config);
    return {};
}


bool Application::send_cpu_task(int cpu, memory::CpuTask task, void* arg) noexcept
{
    Application* app = application_;
    if (!app || !app->smp_ || cpu < 0 || cpu >= app->smp_->cpu_num() || !app->accepting(cpu)) {
        return false;
    }

    // On a reactor thread in its event loop the send never waits (a full
    // ring puts the message on the reactor's overflow list); a thread-pool
    // worker, another thread, or a reactor whose event loop has ended uses
    // the CPU's queue for other threads and waits while it is at its limit.
    app->smp_->submit_to(cpu, new CpuTaskMessage(cpu, task, arg));
    return true;
}


void Application::start_engines(bool main_own_thread) {

    if (!memory::heaps_started()) {
        if (auto memory = start_memory(); !memory) {
            panic("can't start the CPU heaps: {}", memory.error());
        }
    }

    smp_ = std::make_shared<Smp>(threads_);

    for (int c = 0; c < smp_->cpu_num(); c++)
    {
        reactors_.push_back(std::make_shared<Reactor>(smp_, c, c > 0 || main_own_thread));
    }

    memory::set_cpu_task_sender(&Application::send_cpu_task);

    for (int c = 0; c < smp_->cpu_num(); c++)
    {
        reactors_[c]->start();
    }
}


int Application::start_main_event_loop()
{
    reactors_[0]->event_loop(iopoll_timeout_);
    return reactors_[0]->exit_status();
}


Application& app() {
    return *Application::application_;
}


Optional<U8String> Environment::get(const U8String& name) {
	return ptr_->get(name);
}

Expected<void> Environment::set(const U8String& name, const U8String& value) {
	return ptr_->set(name, value);
}

EnvironmentMap Environment::entries() const {
	return ptr_->entries();
}

EnvironmentList Environment::entries_list() const {
	return ptr_->entries_list();
}

Environment Environment::create(const char* const* envp) {
    return Environment(std::make_shared<EnvironmentImpl>(envp));
}
uint32_t Application::busy(int cpu) const
{
    return reactors_[size_t(cpu)]->busy();
}

}}
