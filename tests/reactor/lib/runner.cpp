
// Copyright 2018 Victor Smirnov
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

#include <memoria/core/error_adapters.hpp>
#include <memoria/tests/runner.hpp>
#include <memoria/reactor/process.hpp>
#include <memoria/reactor/pipe_streams_reader.hpp>
#include <memoria/reactor/application.hpp>
#include <memoria/reactor/file_streams.hpp>
#include <filesystem>

#include <memoria/core/tools/random.hpp>
#include <memoria/core/tools/time.hpp>
#include <memoria/core/strings/format.hpp>

#include <memoria/core/tools/writ_message.hpp>

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iostream>
#include <random>
#include <sstream>
#include <stacktrace>
#include <thread>

#include <signal.h>
#include <unistd.h>

namespace memoria {
namespace tests {

using std::filesystem::path;
using namespace reactor;

void dump_exception(std::ostream& out, std::exception_ptr& ex)
{
    try {
        std::rethrow_exception(ex);
    }
    catch (MemoriaThrowable& th) {
        th.dump(out);
    }
    catch (std::exception& th) {
        out << "STD Exception: " << th.what() << std::endl;
    }
    catch (boost::exception& th)
    {
        out << boost::diagnostic_information(th);
        out << std::flush;
    }
    catch (...) {
        out << "Unknown exception" << std::endl;
    }
}

int64_t select_test_seed(const YAML::Node& config, const U8String& test_path)
{
    if (config && config.IsMap())
    {
        U8String suite_name;
        U8String test_name;
        std::tie(suite_name, test_name) = TestsRegistry::split_path(test_path);

        YAML::Node suite_node = config[suite_name.to_u8().to_std_string()];
        if (suite_node && suite_node.IsMap())
        {
            YAML::Node test_node = suite_node[test_name.to_u8().to_std_string()];
            if (test_node && test_node.IsMap() && test_node["seed"]) {
                return test_node["seed"].as<int64_t>();
            }
        }

        if (config["seed"]) {
            return config["seed"].as<int64_t>();
        }
    }

    std::random_device rd;
    uint64_t value = (static_cast<uint64_t>(rd()) << 32) | rd();
    return static_cast<int64_t>(value & 0x7FFF'FFFF'FFFF'FFFFull);
}

namespace {

void write_all(int fd, const char* data, size_t size) noexcept
{
    while (size > 0)
    {
        ssize_t written = ::write(fd, data, size);
        if (written <= 0) {
            if (written < 0 && errno == EINTR) {
                continue;
            }
            return;
        }
        data += written;
        size -= static_cast<size_t>(written);
    }
}

void write_str(int fd, const char* str) noexcept {
    write_all(fd, str, std::strlen(str));
}

// Prints the signal and a stack trace to stderr, then lets the default
// action terminate the process with the same signal, so the runner still
// sees the crash. Formatting the trace is not async-signal-safe; the process
// is lost at this point anyway and the trace is worth the risk.
void crash_signal_handler(int sig, siginfo_t* info, void*)
{
    char buf[160];
    const char* name = sigabbrev_np(sig);
    std::snprintf(
        buf, sizeof(buf),
        "\n[tests-rr] FATAL SIGNAL %d (SIG%s), fault address %p\n",
        sig, name ? name : "?", info ? info->si_addr : nullptr
    );
    write_str(2, buf);

    try {
        std::string trace = std::to_string(std::stacktrace::current());
        write_str(2, "[tests-rr] stack trace:\n");
        write_all(2, trace.data(), trace.size());
        write_str(2, "\n[tests-rr] end of stack trace\n");
    }
    catch (...) {
        write_str(2, "[tests-rr] stack trace is not available\n");
    }

    ::signal(sig, SIG_DFL);
    ::raise(sig);
}

}

#if defined(__has_feature)
#  if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
#    define MMA_TESTS_SANITIZER_SIGNALS 1
#  endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#  define MMA_TESTS_SANITIZER_SIGNALS 1
#endif

void install_crash_handler()
{
#ifndef MMA_TESTS_SANITIZER_SIGNALS
    static bool installed = false;
    if (installed) {
        return;
    }
    installed = true;

    // An alternate stack, so that a stack overflow still gets a report.
    static constexpr size_t ALT_STACK_SIZE = 256 * 1024;
    static char* alt_stack = new char[ALT_STACK_SIZE];

    stack_t ss{};
    ss.ss_sp    = alt_stack;
    ss.ss_size  = ALT_STACK_SIZE;
    ss.ss_flags = 0;
    ::sigaltstack(&ss, nullptr);

    struct sigaction sa{};
    sa.sa_sigaction = crash_signal_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESETHAND;
    sigemptyset(&sa.sa_mask);

    for (int sig: {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT}) {
        ::sigaction(sig, &sa, nullptr);
    }
#endif
}

namespace {

std::filesystem::path get_tests_config_path()
{
    auto& app = reactor::app();

    std::filesystem::path config_path;

    if (app.options().count("config") > 0)
    {
        config_path = app.options()["config"].as<std::string>();
    }
    else {
        auto program_path = value_or_throw(reactor::get_program_path());
        config_path = program_path.parent_path();
        config_path.append(value_or_throw(get_image_name()).string() + ".yaml");
    }

    return config_path;
}


std::filesystem::path get_tests_output_path()
{
    auto& app = reactor::app();

    std::filesystem::path output_path;

    if (app.options().count("output") > 0)
    {
        output_path = app.options()["output"].as<std::string>();
    }
    else {
        auto image_name = value_or_throw(get_image_name());
        output_path = image_name.string() + ".out";
    }

    return output_path;
}

U8String get_test_coverage_str()
{
    if (app().options().count("coverage") > 0) {
        return U8String(app().options()["coverage"].as<std::string>());
    }
    else {
        return "small";
    }
}

Optional<TestCoverage> get_test_coverage()
{
    if (app().options().count("coverage") > 0) {
        return coverage_from_string(get_test_coverage_str().to_u8());
    }
    else {
        return TestCoverage::SMALL;
    }
}

}



TestStatus run_single_test(const U8String& test_path, std::optional<int64_t> explicit_seed)
{
    install_crash_handler();

    auto test = tests_registry().find_test(test_path);
    if (test)
    {
        std::filesystem::path output_dir_base = get_tests_output_path();
        std::filesystem::path config_path     = get_tests_config_path();

        U8String suite_name;
        U8String test_name;

        std::tie(suite_name, test_name) = TestsRegistry::split_path(test_path);

        YAML::Node test_config;

        YAML::Node config;
        if (std::filesystem::is_regular_file(config_path))
        {
            FileInputStream<char> fi_stream(value_or_throw(open_buffered_file(config_path, FileFlags::RDONLY)));
            config = YAML::Load(fi_stream);

            YAML::Node suite_node = config[suite_name.to_u8().to_std_string()];
            if (suite_node)
            {
                test_config = suite_node[test_name.to_u8().to_std_string()];
            }
        }

        int64_t seed = explicit_seed ? *explicit_seed : select_test_seed(config, test_path);

        reactor::engine().coutln("seed = {}", seed);

        Seed(seed);
        SeedBI(seed);

        std::filesystem::path test_output_dir = output_dir_base;
        test_output_dir.append(suite_name.to_u8().to_std_string());
        test_output_dir.append(test_name.to_u8().to_std_string());

        std::filesystem::create_directories(test_output_dir);

        Optional<TestCoverage> coverage = get_test_coverage();

        DefaultTestContext ctx(
            test_config,
            config_path.parent_path(),
            std::filesystem::absolute(test_output_dir),
            coverage.value(),
            false,
            seed
        );

        int64_t start_time = getTimeInMillis();
        test->run(&ctx);
        int64_t end_time = getTimeInMillis();

        if (ctx.status() == TestStatus::PASSED)
        {
            reactor::engine().coutln("PASSED in {}s", FormatTime(end_time - start_time));
        }
        else {
            reactor::engine().coutln("FAILED in {}s", FormatTime(end_time - start_time));
            if (ctx.ex())
            {
                dump_exception(ctx.out(), ctx.ex());
            }
        }

        return ctx.status();
    }
    else {
        MMA_THROW(TestConfigurationException()) << format_ex("No test with path '{}' found", test_path);
    }
}


TestStatus replay_single_test(const U8String& test_path)
{
    auto test = tests_registry().find_test(test_path);
    if (test)
    {
        std::filesystem::path output_dir_base = get_tests_output_path();

        U8String suite_name;
        U8String test_name;

        std::tie(suite_name, test_name) = TestsRegistry::split_path(test_path);

        std::filesystem::path test_output_dir = output_dir_base;
        test_output_dir.append(suite_name.to_u8().to_std_string());
        test_output_dir.append(test_name.to_u8().to_std_string());

        std::filesystem::path config_path = test_output_dir;
        config_path.append("config.yaml");

        YAML::Node config;

        int64_t seed = getTimeInMillis();

        if (std::filesystem::is_regular_file(config_path))
        {
            reactor::FileInputStream<char> fi_config(value_or_throw(open_buffered_file(config_path, FileFlags::RDONLY)));
            config = YAML::Load(fi_config);

            if (config["seed"])
            {
                seed = config["seed"].as<int64_t>();
            }
        }

        reactor::engine().coutln("seed = {}", seed);
        Seed(seed);
        SeedBI(seed);

        Optional<TestCoverage> coverage = get_test_coverage();

        DefaultTestContext ctx(
            config,
            config_path.parent_path(),
            std::filesystem::absolute(test_output_dir),
            coverage.value(),
            true,
            seed
        );

        int64_t start_time = getTimeInMillis();
        test->run(&ctx);
        int64_t end_time = getTimeInMillis();

        if (ctx.status() == TestStatus::PASSED)
        {
            reactor::engine().coutln("PASSED in {}s", FormatTime(end_time - start_time));
        }
        else {
            reactor::engine().coutln("FAILED in {}s", FormatTime(end_time - start_time));
            if (ctx.ex())
            {
                dump_exception(ctx.out(), ctx.ex());
            }
        }

        return ctx.status();
    }
    else {
        MMA_THROW(TestConfigurationException()) << format_ex("No test with path '{}' found", test_path);
    }
}



template <typename T>
U8String to_string(const std::vector<T>& array)
{
    U8String data = "[";

    bool first = true;

    for (const auto& ee : array)
    {
        if (!first) {
            data += ", ";
        }
        else {
            first = false;
        }

        std::stringstream ss;
        ss << ee;

        data += U8String(ss.str());
    }

    data += "]";
    return data;
}

namespace  {

enum class EnablementType {DISABLED, ENABLED, DEFAULT};

EnablementType is_enabled(YAML::Node& node)
{
    if (node["enable"]) {
        return node["enable"].as<bool>() ? EnablementType::ENABLED : EnablementType::DISABLED;
    }

    return EnablementType::DEFAULT;
}

bool is_test_enabled(EnablementType global, EnablementType suite, EnablementType test)
{
    if (test == EnablementType::ENABLED) {
        return true;
    }
    else if (test == EnablementType::DISABLED) {
        return false;
    }
    else if (suite == EnablementType::ENABLED) {
        return true;
    }
    else if (suite == EnablementType::DISABLED) {
        return false;
    }
    else if (global == EnablementType::ENABLED) {
        return true;
    }
    else if (global == EnablementType::DISABLED) {
        return false;
    }
    else {
        return true; // enabled by default
    }
}


}

void run_tests()
{
    std::filesystem::path output_dir_base = get_tests_output_path();

    std::filesystem::path config_path    = get_tests_config_path();
    U8String config_file           = U8String(config_path.string());

    YAML::Node tests_config;

    if (std::filesystem::is_regular_file(config_path))
    {
        reactor::FileInputStream<char> config(value_or_throw(open_buffered_file(config_path, FileFlags::RDONLY)));
        tests_config = YAML::Load(config);
    }

    auto global_enabled = is_enabled(tests_config);
    const auto& suites  = tests_registry().suites();

    for (auto& suite: suites)
    {
        auto suite_node     = tests_config[suite.first.to_u8().data()];
        auto suite_enabled  = is_enabled(suite_node);

        std::vector<U8String> failed;
        std::vector<U8String> crashed;
		
        int32_t tests_run{};
        int32_t passed{};

        for (auto& test: suite.second->tests())
        {
            auto test_node     = suite_node[test.first.to_u8().data()];
            auto test_enabled  = is_enabled(test_node);

            if (is_test_enabled(global_enabled, suite_enabled, test_enabled))
            {
                tests_run++;

                std::filesystem::path test_output_dir = output_dir_base;
                test_output_dir.append(suite.first.to_u8().to_std_string());
                test_output_dir.append(test.first.to_u8().to_std_string());

                std::filesystem::create_directories(test_output_dir);

                U8String test_path = suite.first + "/" + test.first;

                std::vector<U8String> args;

                args.emplace_back("tests2");
                args.emplace_back("--test");
                args.emplace_back(test_path);

                if (!config_file.is_empty()) {
                    args.emplace_back("--config");
                    args.emplace_back(config_file);
                }

                if (test_node["threads"])
                {
                    args.emplace_back("-t");
                    args.emplace_back(test_node["threads"].as<std::string>());
                }
                else {
                    auto state = test.second->create_state();
                    args.emplace_back("-t");
                    args.emplace_back(std::to_string(state->threads()));
                }

                args.emplace_back("--output");
                args.emplace_back(U8String(output_dir_base.string()));

                args.emplace_back("--coverage");
                args.emplace_back(get_test_coverage_str());

                reactor::Process process = value_or_throw(reactor::ProcessBuilder::create(value_or_throw(reactor::get_program_path()))
                        .with_args(args)
                        .run());

                std::filesystem::path std_output = test_output_dir;
                std_output.append("stdout.txt");
                File out_file = value_or_throw(open_buffered_file(std_output, FileFlags::CREATE | FileFlags::RDWR | FileFlags::TRUNCATE));

                std::filesystem::path std_error = test_output_dir;
                std_error.append("stderr.txt");
                File err_file = value_or_throw(open_buffered_file(std_error, FileFlags::CREATE | FileFlags::RDWR | FileFlags::TRUNCATE));

                reactor::InputStreamReaderWriter out_reader(process.out_stream(), out_file.ostream());
                reactor::InputStreamReaderWriter err_reader(process.err_stream(), err_file.ostream());

                process.join();

                value_or_throw(out_reader.join());
                value_or_throw(err_reader.join());

                value_or_throw(out_file.close());
                value_or_throw(err_file.close());

                auto status = process.status();

                if (!(status == reactor::Process::Status::EXITED && process.exit_code() == 0))
                {
                    if (status == reactor::Process::Status::CRASHED)
                    {
                        crashed.push_back(test.first);
                    }
                    else {
                        failed.push_back(test.first);
                    }
                }
                else {
                    passed++;
                }
            }
        }

        if (tests_run > 0)
        {
            if (failed.size() == 0 && crashed.size() == 0)
            {
                reactor::engine().coutln("{}: PASSED ({})", suite.first, passed);
            }
            else if (failed.size() > 0 && crashed.size() > 0)
            {
                reactor::engine().coutln("{}: PASSED ({}); FAILED {}; CRASHED {}", suite.first, passed, to_string(failed), to_string(crashed));
            }
            else if (failed.size() > 0) {
                reactor::engine().coutln("{}: PASSED ({}); FAILED {}", suite.first, passed, to_string(failed));
            }
            else {
                reactor::engine().coutln("{}: PASSED ({}); CRASHED {}", suite.first, passed, to_string(crashed));
            }
        }
    }
}

namespace {

struct CrashState {
    TestContext* context{};
    TestState* state{};
    std::terminate_handler previous{};
    bool entered{};
};

CrashState crash_state_;

[[noreturn]] void terminate_with_state_dump() noexcept
{
    if (!crash_state_.entered && crash_state_.context && crash_state_.state)
    {
        crash_state_.entered = true;

        std::exception_ptr ex = std::current_exception();

        write_str(2, "\n[tests-rr] std::terminate() while the test is running\n");
        if (ex)
        {
            try {
                std::ostringstream ss;
                dump_exception(ss, ex);
                std::string str = ss.str();
                write_all(2, str.data(), str.size());
            }
            catch (...) {}
        }

        write_str(2, "[tests-rr] saving the test's state\n");
        crash_state_.context->failed(TestStatus::TEST_FAILED, ex, crash_state_.state);
        write_str(2, "[tests-rr] the test's state is saved\n");
    }

    std::abort();
}

class CrashStateHook {
public:
    CrashStateHook(TestContext* context, TestState* state) noexcept
    {
        crash_state_.context  = context;
        crash_state_.state    = state;
        crash_state_.entered  = false;
        crash_state_.previous = std::set_terminate(terminate_with_state_dump);
    }

    ~CrashStateHook() noexcept
    {
        std::set_terminate(crash_state_.previous);
        crash_state_ = CrashState{};
    }
};

}

void Test::run(TestContext *context) noexcept
{
    std::unique_ptr<TestState> state;

    try {
        state = create_state();
        state->set_seed(context->seed());
        state->set_replay(context->is_replay());

        state->working_directory_ = context->data_directory();

        state->pre_configure(context->coverage());
        state->add_field_handlers();
        state->add_indirect_field_handlers();
        state->post_configure(context->coverage());

        CommonConfigurationContext configuration_context(context->configurator()->config_base_path());

        state->internalize(context->configurator()->configuration(), &configuration_context);

        state->set_up();
    }
    catch (...) {
        context->failed(TestStatus::SETUP_FAILED, std::current_exception(), state.get());
        return;
    }

    // An exception that escapes through a noexcept frame ends in
    // std::terminate(), and the catch below never sees it. The hook saves the
    // test's state (the store included) the same way a caught failure does,
    // then lets the process abort, so the runner reports a crash with the
    // state on disk.
    CrashStateHook crash_hook(context, state.get());

    try {
        if (context->is_replay()) {
            replay_test(state.get());
        }
        else {
            test(state.get());
        }

        state->tear_down();
        context->passed();
    }
    catch (...) {
        context->failed(TestStatus::TEST_FAILED, std::current_exception(), state.get());
    }
}

void Test::replay_test(TestState* state) {
    MMA_THROW(TestException()) << WhatCInfo("No Replay method exists for the test requested");
}

void DefaultTestContext::failed(TestStatus detail, std::exception_ptr ex, TestState* state) noexcept
{
    status_ = detail;
    ex_ = ex;

    if (detail == TestStatus::TEST_FAILED && !state->is_replay())
    {
        state->on_test_failure();

        try {
            std::filesystem::path config_path = this->data_directory();
            config_path.append("config.yaml");

            CommonConfigurationContext configuration_context(data_directory());
            YAML::Node config;

            state->externalize(config, &configuration_context);

            FileOutputStream<char> stream(value_or_throw(open_buffered_file(config_path, FileFlags::RDWR | FileFlags::CREATE | FileFlags::TRUNCATE)));
            YAML::Emitter emitter(stream);

            emitter.SetIndent(4);
            emitter << config;

            stream.flush();
        }
        catch (...) {
            println("Can't externalize the test's state");
        }
    }
}



namespace {
std::string run_timestamp();
}

void MultiProcessRunner::start()
{
    socket_ = value_or_throw(ServerSocket::create(address_, port_));
    value_or_throw(socket_.listen());

    address_ = socket_.address();
    port_ = socket_.port();

    output_dir_  = get_tests_output_path();
    config_path_ = get_tests_config_path();
    coverage_    = get_test_coverage_str();
    run_stamp_   = run_timestamp();

    if (std::filesystem::is_regular_file(config_path_))
    {
        reactor::FileInputStream<char> config(value_or_throw(open_buffered_file(config_path_, FileFlags::RDONLY)));
        config_ = YAML::Load(config);
    }

    worker_processes_.resize(workers_num_);
    greeted_.assign(workers_num_, false);
    exited_.assign(workers_num_, false);

    for (size_t c = 0; c < workers_num_; c++) {
        worker_processes_[c] = create_worker(c);
    }

    for (size_t c = 0; c < workers_num_; c++) {
        fibers_.push_back(std::make_pair(format_u8("Process Watcher {}", c), worker_processes_[c]->start()));
    }

    handle_connections();
}

namespace {

std::string run_timestamp()
{
    std::time_t now = std::time(nullptr);
    std::tm tm{};
    ::localtime_r(&now, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tm);
    return buf;
}

std::string read_file(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void write_file(const std::filesystem::path& path, const std::string& data)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << data;
}

std::string begin_marker(const U8String& test_path, int64_t seed) {
    return format_u8("[tests-rr] BEGIN {} seed={}", test_path, seed).to_std_string();
}

std::string end_marker(const U8String& test_path) {
    return format_u8("[tests-rr] END {} ", test_path).to_std_string();
}

// The part of a worker's log that belongs to one test: from the test's BEGIN
// line to its END line, or to the end of the log if the worker died first.
std::string slice_log(const std::filesystem::path& path, const U8String& test_path, int64_t seed)
{
    std::string log = read_file(path);
    std::string begin = begin_marker(test_path, seed);

    size_t from = log.rfind(begin);
    if (from == std::string::npos) {
        return log;
    }

    size_t to = log.find(end_marker(test_path), from);
    if (to == std::string::npos) {
        return log.substr(from);
    }

    size_t eol = log.find('\n', to);
    return log.substr(from, eol == std::string::npos ? std::string::npos : eol + 1 - from);
}

std::string signal_name(int32_t sig)
{
    const char* name = sigabbrev_np(sig);
    return name ? std::string("SIG") + name : std::string("unknown");
}

}

std::shared_ptr<WorkerProcess> MultiProcessRunner::create_worker(size_t num)
{
    std::filesystem::path output_dir_base = worker_output_dir(num);
    std::filesystem::create_directories(output_dir_base);

    auto proc = std::make_shared<WorkerProcess>(address_, port_, output_dir_base, num);

    proc->set_status_listener([weak_self = weak_from_this(), num](auto status, auto exit_code, auto signal)
    {
        auto self = weak_self.lock();
        if (self) {
            self->on_worker_exit(num, status, exit_code, signal);
        }
    });

    return proc;
}

bool MultiProcessRunner::all_workers_settled() const
{
    for (size_t c = 0; c < greeted_.size(); c++) {
        if (!greeted_[c] && !exited_[c]) {
            return false;
        }
    }
    return true;
}

void MultiProcessRunner::wake_if_settled()
{
    if (tests_done_ && all_workers_settled()) {
        ping_socket();
    }
}

void MultiProcessRunner::on_worker_exit(size_t num, reactor::Process::Status status, int32_t exit_code, int32_t signal)
{
    bool abnormal = status != reactor::Process::Status::EXITED || exit_code != 0;

    if (abnormal)
    {
        auto ii = heads_.find(num);
        if (ii != heads_.end())
        {
            U8String detail;
            if (signal != 0) {
                detail = format_u8("killed by signal {} ({})", signal, signal_name(signal));
            }
            else {
                detail = format_u8("exited with code {}", exit_code);
            }

            TaskHead head = ii->second;
            heads_.erase(ii);
            crashes_++;

            println("CRASHED: {} :: worker {}, {}, seed {}", head.test_path, num, detail, head.seed);
            record_failure(num, head, "CRASHED", detail);
        }
    }
    else {
        heads_.erase(num);
    }

    // The worker's logs are complete now, and a respawned worker truncates them.
    collect_worker_artifacts(num);

    if (abnormal && respawn_workers_)
    {
        // The new process gets the listener too, so a second crash on the
        // same worker slot is also seen.
        worker_processes_[num] = create_worker(num);
        greeted_[num] = false;
        exited_[num] = false;
        fibers_.push_back(std::make_pair(format_u8("Process Watcher {}", num), worker_processes_[num]->start()));
    }
    else {
        exited_[num] = true;
        wake_if_settled();
    }
}

std::filesystem::path MultiProcessRunner::worker_output_dir(size_t num) const
{
    std::filesystem::path path = output_dir_;
    path.append(std::to_string(num));
    return path;
}

void MultiProcessRunner::record_failure(size_t worker, const TaskHead& head, const U8String& result, const U8String& detail)
{
    FailureRecord rec;
    rec.test_path = head.test_path;
    rec.seed      = head.seed;
    rec.worker    = worker;
    rec.result    = result;
    rec.detail    = detail;

    try {
        std::filesystem::path failures_dir = output_dir_;
        failures_dir.append("failures");

        std::string test_name = head.test_path.to_std_string();
        std::replace(test_name.begin(), test_name.end(), '/', '.');

        std::string base_name = run_stamp_ + "-" + test_name;
        std::filesystem::path dir = failures_dir / base_name;
        for (size_t c = 2; std::filesystem::exists(dir); c++) {
            dir = failures_dir / (base_name + "-" + std::to_string(c));
        }

        std::filesystem::create_directories(dir);
        rec.dir = std::filesystem::absolute(dir);

        // The run's configuration with the test's seed pinned: it reruns
        // this test as it ran here.
        YAML::Node config = YAML::Clone(config_);
        if (!config.IsMap()) {
            config = YAML::Node(YAML::NodeType::Map);
        }
        config["seed"] = head.seed;

        U8String suite_name;
        U8String test_name_only;
        std::tie(suite_name, test_name_only) = TestsRegistry::split_path(head.test_path);

        YAML::Node suite_node = config[suite_name.to_std_string()];
        if (suite_node && suite_node.IsMap())
        {
            YAML::Node test_node = suite_node[test_name_only.to_std_string()];
            if (test_node && test_node.IsMap() && test_node["seed"]) {
                test_node["seed"] = head.seed;
            }
        }

        {
            YAML::Emitter emitter;
            emitter.SetIndent(4);
            emitter << config;
            write_file(rec.dir / "config.yaml", std::string(emitter.c_str()) + "\n");
        }

        rec.rerun = format_u8(
            "{} --test {} --config {} --coverage {} --output {}",
            std::filesystem::absolute(value_or_throw(reactor::get_program_path())).string(),
            head.test_path,
            (rec.dir / "config.yaml").string(),
            coverage_,
            (rec.dir / "rerun").string()
        );
    }
    catch (...) {
        println("Can't create the failure directory for {}", head.test_path);
    }

    size_t idx = failure_records_.size();
    failure_records_.push_back(std::move(rec));
    pending_artifacts_[worker].push_back(idx);

    write_failure_info(failure_records_[idx]);
}

void MultiProcessRunner::write_failure_info(const FailureRecord& rec)
{
    if (rec.dir.empty()) {
        return;
    }

    try {
        YAML::Node info(YAML::NodeType::Map);
        info["test"]     = rec.test_path.to_std_string();
        info["result"]   = rec.result.to_std_string();
        info["detail"]   = rec.detail.to_std_string();
        info["seed"]     = rec.seed;
        info["coverage"] = coverage_.to_std_string();
        info["worker"]   = rec.worker;
        info["config"]   = config_path_.string();
        info["rerun"]    = rec.rerun.to_std_string();

        for (const auto& name: rec.artifacts) {
            info["artifacts"].push_back(name);
        }

        YAML::Emitter emitter;
        emitter.SetIndent(4);
        emitter << info;
        write_file(rec.dir / "failure.yaml", std::string(emitter.c_str()) + "\n");
    }
    catch (...) {
        println("Can't write failure.yaml for {}", rec.test_path);
    }
}

void MultiProcessRunner::collect_worker_artifacts(size_t worker)
{
    auto ii = pending_artifacts_.find(worker);
    if (ii == pending_artifacts_.end()) {
        return;
    }

    std::filesystem::path worker_dir = worker_output_dir(worker);

    for (size_t idx: ii->second)
    {
        FailureRecord& rec = failure_records_[idx];
        if (rec.dir.empty()) {
            continue;
        }

        try {
            for (const char* name: {"stdout.txt", "stderr.txt"})
            {
                std::filesystem::path src = worker_dir / name;
                if (std::filesystem::is_regular_file(src)) {
                    write_file(rec.dir / name, slice_log(src, rec.test_path, rec.seed));
                    rec.artifacts.push_back(name);
                }
            }

            // What the test saved about itself: config.yaml for --replay and
            // the memory store dump (*.mma1, datascope opens it).
            U8String suite_name;
            U8String test_name;
            std::tie(suite_name, test_name) = TestsRegistry::split_path(rec.test_path);

            std::filesystem::path data_dir = worker_dir / suite_name.to_std_string() / test_name.to_std_string();
            if (std::filesystem::is_directory(data_dir) && !std::filesystem::is_empty(data_dir))
            {
                std::filesystem::copy(
                    data_dir, rec.dir / "data",
                    std::filesystem::copy_options::recursive | std::filesystem::copy_options::overwrite_existing
                );

                for (const auto& entry: std::filesystem::recursive_directory_iterator(rec.dir / "data")) {
                    if (entry.is_regular_file()) {
                        rec.artifacts.push_back(std::filesystem::relative(entry.path(), rec.dir).string());
                    }
                }
            }
        }
        catch (const std::exception& ex) {
            println("Can't collect artifacts for {}: {}", rec.test_path, ex.what());
        }

        write_failure_info(rec);
    }

    pending_artifacts_.erase(ii);
}

void MultiProcessRunner::print_failure_summary()
{
    if (failure_records_.empty()) {
        return;
    }

    println("");
    println("{} test(s) failed or crashed:", failure_records_.size());

    for (const auto& rec: failure_records_)
    {
        println("{} {}: {}, seed {}", rec.result, rec.test_path, rec.detail, rec.seed);
        if (!rec.dir.empty()) {
            println("    artifacts: {}", rec.dir.string());
            println("    rerun: {}", rec.rerun);
        }
    }
}

void write_message(BinaryOutputStream output, const U8StringView& msg)
{
    uint64_t size = msg.size();
    value_or_throw(output.write(ptr_cast<const uint8_t>(&size), sizeof(size)));
    value_or_throw(output.write(ptr_cast<const uint8_t>(msg.data()), size));
    value_or_throw(output.flush());
}

WritMessage read_message(BinaryInputStream input)
{
    uint64_t size{0};
    if (value_or_throw(input.read(ptr_cast<uint8_t>(&size), sizeof(size))) < sizeof(size))
    {
        MEMORIA_MAKE_GENERIC_ERROR("Connection has been closed").do_throw();
    }

    U8String str(size, ' ');
    if (value_or_throw(input.read(ptr_cast<uint8_t>(str.data()), size)) < size) {
        MEMORIA_MAKE_GENERIC_ERROR("Connection has been closed").do_throw();
    }

    return value_or_throw(WritMessage::parse(std::string_view(str.data(), str.size())));
}



void MultiProcessRunner::handle_connections()
{
    const auto& suites  = tests_registry().suites();

    std::list<U8String> tests;


    // `enable: false|true` at the top level, per suite and per test selects
    // the tests to run, as in run_tests().
    YAML::Node config = YAML::Clone(config_);
    auto global_enabled = is_enabled(config);

    for (const auto& suite: suites)
    {
        if (!suite_selected(suite.first.to_u8().to_std_string())) {
            continue;
        }

        auto suite_node    = config[suite.first.to_u8().data()];
        auto suite_enabled = is_enabled(suite_node);

        for (const auto& test: suite.second->tests())
        {
            auto test_node    = suite_node[test.first.to_u8().data()];
            auto test_enabled = is_enabled(test_node);

            if (is_test_enabled(global_enabled, suite_enabled, test_enabled)) {
                U8String full_test_name = suite.first + "/" + test.first;
                tests.push_back(full_test_name);
            }
        }
    }

    size_t total_tests = tests.size();
    size_t processed{};
    size_t sent{};

    std::set<U8String> sent_tasks;
    std::set<U8String> processed_tasks;


    bool do_finish = false;

    while (processed + crashes_ < total_tests || !all_workers_settled())
    {
        fibers::fiber ff = reactor::in_fiber([&](SocketConnectionData&& conn_data) {

            std::shared_ptr<WorkerProcess> worker_process;
            size_t worker_num = -1ull;

            try {
                ServerSocketConnection conn = value_or_throw(ServerSocketConnection::create(std::move(conn_data)));
                BinaryInputStream input  = conn.input();
                BinaryOutputStream output = conn.output();

                // The first message is read whatever is left: a worker's greeting
                // (it is told to terminate below), or a ping's.
                while (worker_num == -1ull || tests.size() || heads_.count(worker_num) > 0)
                {
                    // FIXME: Handle exceptions here!
                    auto msg = read_message(input);
                    U8String code = value_or_throw(msg.str("code"));

                    if (code == "NONE") {
                        break;   // a ping: it only wakes the accept loop
                    }

                    if (code == "GREETING")
                    {
                        worker_num = value_or_throw(msg.i64("worker_id"));
                        worker_process = worker_processes_.at(worker_num);
                        greeted_.at(worker_num) = true;
                        wake_if_settled();
                    }
                    else if (code == "GET_TASK")
                    {
                        if (tests.size()) {
                            U8String new_test = tests.front();
                            tests.pop_front();

                            // The runner picks the seed, so it is known
                            // here even if the worker dies on this test.
                            int64_t seed = select_test_seed(config_, new_test);
                            heads_[worker_num] = TaskHead{new_test, seed};

                            sent_tasks.insert(new_test);
                            write_message(output, format_u8(
                                "{{\"code\": \"RUN_TASK\", \"test_path\": {}, \"seed\": {}}}",
                                sdn_quote(new_test), seed
                            ));
                            sent++;
                        }
                        else {
                            break;
                        }
                    }
                    else if (code == "TASK_RESULT")
                    {
                        processed++;

                        U8String test_path = value_or_throw(msg.str("test_path"));
                        int32_t status = static_cast<int32_t>(value_or_throw(msg.i64("status")));

                        TaskHead head{test_path, 0};
                        if (auto hh = heads_.find(worker_num); hh != heads_.end()) {
                            head = hh->second;
                            heads_.erase(hh);
                        }

                        processed_tasks.insert(test_path);

                        if (status > 0) {
                            failures_++;
                            println("*FAILED: {} :: {}({}) of {}, seed {}", test_path, processed + crashes_, crashes_, total_tests, head.seed);
                            record_failure(worker_num, head, "FAILED", format_u8("test status {}", status));
                        }
                        else {
                            println("PASSED: {} :: {}({}) of {}", test_path, processed + crashes_, crashes_, total_tests);
                        }
                    }
                }

                if (worker_num != -1ull) {
                    write_message(output, "{\"code\": \"TERMINATE\"}");
                }

                if (processed + crashes_ >= total_tests) {
                    tests_done_ = true;
                    if (!do_finish) {
                        do_finish = true;
                        for (size_t c = 0; c < 3; c++) {
                            //println("Ping {} of {}", c + 1, workers_num_);
                            ping_socket();
                        }
                    }
                }
            }
            catch (const std::runtime_error& ex)
            {
                if (worker_process) {
                    worker_process->terminate();
                    worker_process->join();
                }
            }
            catch (const MemoriaThrowable& ex)
            {
                if (worker_process) {
                    worker_process->terminate();
                    worker_process->join();
                }
            }
            catch (const std::exception& ex)
            {
                if (worker_process) {
                    worker_process->terminate();
                    worker_process->join();
                }
            }
            catch (...) {
                engine().println("Unknown exception, worker = {}", worker_num);
            }
        }, value_or_throw(socket_.accept()));

        fibers_.push_back(std::make_pair(format_u8("WorkerFacacde"), std::move(ff)));
    }

    respawn_workers_ = false;

    for (auto proc: worker_processes_) {
        proc->join();
    }

    for (auto& pair: fibers_)
    {
        if (pair.second.joinable()) {

            value_or_throw(pair.second.join());
        }
    }

    value_or_throw(socket_.close());

    print_failure_summary();
}


void MultiProcessRunner::ping_socket()
{
    reactor::ClientSocket c_socket = value_or_throw(reactor::ClientSocket::create(address_, port_));
    BinaryOutputStream output = c_socket.output();

    write_message(output, "{\"code\": \"NONE\"}");

    value_or_throw(output.close());
    value_or_throw(c_socket.close());
}


reactor::Process::Status WorkerProcess::status() const {
    if (process_) {
        return process_.status();
    }
    else {
        return reactor::Process::Status::TERMINATED;
    }
}

WorkerProcess::~WorkerProcess() noexcept {}

fibers::fiber WorkerProcess::start()
{
    std::filesystem::path output_dir_base(output_folder_);

    std::vector<U8String> args;

    args.emplace_back("tests2");
    args.emplace_back("--server");
    args.emplace_back(socket_addr_.to_string());
    args.emplace_back("--port");
    args.emplace_back(std::to_string(port_));

    args.emplace_back("--worker-num");
    args.emplace_back(std::to_string(worker_num_));

    args.emplace_back("--output");
    args.emplace_back(U8String(output_dir_base.string()));

    args.emplace_back("--coverage");
    args.emplace_back(get_test_coverage_str());

    if (reactor::app().options().count("keep-output") > 0) {
        args.emplace_back("--keep-output");
    }

    // The workers read the tests' parameters from the runner's config, the
    // one failure.yaml names and config.yaml copies.
    std::filesystem::path config_path = get_tests_config_path();
    if (std::filesystem::is_regular_file(config_path)) {
        args.emplace_back("--config");
        args.emplace_back(U8String(std::filesystem::absolute(config_path).string()));
    }

    process_ = value_or_throw(reactor::ProcessBuilder::create(value_or_throw(reactor::get_program_path()))
            .with_args(args)
            .run());

    std::filesystem::path std_output = output_dir_base;
    std_output.append("stdout.txt");
    out_file_ = value_or_throw(open_buffered_file(std_output, FileFlags::CREATE | FileFlags::RDWR | FileFlags::TRUNCATE));

    std::filesystem::path std_error = output_dir_base;
    std_error.append("stderr.txt");
    err_file_ = value_or_throw(open_buffered_file(std_error, FileFlags::CREATE | FileFlags::RDWR | FileFlags::TRUNCATE));

    out_reader_ = std::make_unique<reactor::InputStreamReaderWriter>(process_.out_stream(), out_file_.ostream());
    err_reader_ = std::make_unique<reactor::InputStreamReaderWriter>(process_.err_stream(), err_file_.ostream());

    return fibers::fiber([&]{
        auto holder = this->shared_from_this();

        process_.join();

        value_or_throw(out_reader_->join());
        value_or_throw(err_reader_->join());

        value_or_throw(out_file_.close());
        value_or_throw(err_file_.close());

        auto status = process_.status();

        int32_t code{-1};

        if (status == reactor::Process::Status::EXITED) {
            code = process_.exit_code();
        }

        if (status_listener_) {
            status_listener_(status, code, process_.term_signal());
        }
    });
}





void Worker::run()
{
    socket_ = value_or_throw(reactor::ClientSocket::create(server_address_, port_));

    BinaryInputStream input = socket_.input();
    BinaryOutputStream output = socket_.output();

    write_message(output, format_u8("{{\"code\": \"GREETING\", \"worker_id\": {}}}", worker_num_));

    while (true)
    {
        write_message(output, "{\"code\": \"GET_TASK\"}");

        auto msg = read_message(input);
        U8String code = value_or_throw(msg.str("code"));

        if (code == "RUN_TASK")
        {            
            U8String test_path = value_or_throw(msg.str("test_path"));

            int64_t seed = value_or_throw(msg.i64("seed"));

            // The runner cuts this test's part of the worker's logs at these
            // lines when it records a failure.
            std::string begin = begin_marker(test_path, seed);
            reactor::engine().coutln("{}", begin);
            std::cerr << begin << std::endl;

            TestStatus status = run_single_test(test_path, seed);

            // A passed test's files (stores of gigabytes, on a tmpfs by
            // default: see the top-level CMakeLists.txt) are not needed: a
            // test is reproduced from its seed. --keep-output keeps them.
            if (status == TestStatus::PASSED && reactor::app().options().count("keep-output") == 0) {
                U8String suite_name, test_name;
                std::tie(suite_name, test_name) = TestsRegistry::split_path(test_path);
                std::filesystem::path test_output_dir = get_tests_output_path();
                test_output_dir.append(suite_name.to_u8().to_std_string());
                test_output_dir.append(test_name.to_u8().to_std_string());
                std::error_code ec;
                std::filesystem::remove_all(test_output_dir, ec);
            }

            std::string end = format_u8("{}status={}", end_marker(test_path), (int)status).to_std_string();
            reactor::engine().coutln("{}", end);
            std::cerr << end << std::endl;

            write_message(output, format_u8(
R"({{
    "code": "TASK_RESULT",
    "test_path": {},
    "status": {}
}})", sdn_quote(test_path), (int)status));
        }
        else {
            value_or_throw(input.close());
            value_or_throw(output.close());
            value_or_throw(socket_.close());
            return;
        }
    }
}

namespace {
std::vector<std::string>& suite_groups() {
    static std::vector<std::string> groups;
    return groups;
}
}

void set_suite_groups(std::vector<std::string> groups) {
    suite_groups() = std::move(groups);
}

bool suite_selected(std::string_view suite_name)
{
    const auto& groups = suite_groups();
    if (groups.empty()) {
        return true;
    }

    std::string_view group = suite_name.substr(0, suite_name.find('.'));
    return std::find(groups.begin(), groups.end(), group) != groups.end();
}

size_t run_tests2(size_t threads)
{
    auto runner = std::make_shared<MultiProcessRunner>(threads);
    runner->start();
    return runner->failed_tests();
}

}}
