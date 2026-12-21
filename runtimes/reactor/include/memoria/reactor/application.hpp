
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

#pragma once

#include <memoria/core/memory/ptr_cast.hpp>
#include <memoria/core/tools/pimpl_base.hpp>
#include <memoria/core/tools/optional.hpp>

#include <memoria/fibers/fibers.hpp>

#include <memoria/core/tools/optional.hpp>
#include <memoria/reactor/reactor.hpp>
#include <memoria/reactor/process.hpp>
#include <memoria/reactor/timer.hpp>
#include <memoria/reactor/socket.hpp>

#include <memoria/reactor/linux/linux_smp.hpp>
#include <memoria/reactor/linux/linux_file.hpp>

#include <boost/program_options.hpp>

#include <functional>
#include <thread>
#include <vector>
#include <memory>
#include <functional>
#include <unordered_map>

namespace memoria {
namespace reactor {

class EnvironmentImpl;

class Environment : public PimplBase<EnvironmentImpl, std::shared_ptr> {
	using Base = PimplBase<EnvironmentImpl, std::shared_ptr>;
public:
    MMA_PIMPL_DECLARE_DEFAULT_FUNCTIONS(Environment)

    Optional<U8String> get(const U8String& name);
    // ErrorCode::INVALID_ARGUMENT for a name that setenv() refuses.
    [[nodiscard]] Expected<void> set(const U8String& name, const U8String& value);

	EnvironmentMap entries() const;
	EnvironmentList entries_list() const;

	static Environment create(const char* const* envp);
};


namespace detail {

    std::vector<U8String> arg_list_as_vector(const char* const* args);
    U8String get_image_name();

}

class ApplicationInit {
public:
	ApplicationInit();
	~ApplicationInit();
};

class Application final: protected ApplicationInit {
    
    using options_description   = boost::program_options::options_description;
    using variables_map         = boost::program_options::variables_map;
    
    variables_map options_;
    options_description descr_;
    
    std::shared_ptr<Smp> smp_;
    std::vector<std::shared_ptr<Reactor>> reactors_;
    
    std::function<void()> shutdown_hook_;
    
    static Application* application_;
    
    bool debug_{};

    std::vector<U8String> args_;
	Environment env_;

    uint64_t iopoll_timeout_{10}; // 10 ms
    // The idle time after which a reactor's event loop sleeps, in
    // microseconds; negative: never (docs/reactor-queues.md, "Idle sleep").
    int64_t idle_spin_{200};

    uint32_t threads_{1};

public:

    //Application(int argc, char** argv): Application(argc, argv, nullptr) {}
    //
    // The constructors that parse the command line, CommandLine and
    // default_options are templates so that the parser (which has try/catch)
    // is instantiated only in the callers. GCC rejects try/catch in a
    // -fno-exceptions TU even inside system headers; Clang lets it pass there.
    template <typename Descr = options_description>
    Application(int argc, char** argv, char** envp = nullptr):
        Application(Descr(), argc, argv, envp)
    {

    }
    
    // Parses the command line with `descr` and the default options. TEMPORARY:
    // boost::program_options throws for a malformed command line; the parsing
    // is in this header, so it runs in the caller's code (built with
    // exceptions), not in the reactor library, which is built without.
    template <typename Descr>
    Application(const Descr& descr, int argc, char** argv, char** envp = nullptr):
        Application(CommandLine(descr, argc, argv), argv, envp)
    {}

    // An application without a command line, for a library that runs its
    // reactors inside a host process (docs/session-store-design.md, SS6e:
    // the SQL engine's embedded entry points). One a process, as any.
    struct Settings {
        uint32_t threads{1};
        int64_t idle_spin_us{200};
        uint64_t iopoll_timeout_ms{20};
    };
    explicit Application(const Settings& settings);

private:
    struct CommandLine {
        options_description descr;
        variables_map options;

        template <typename Descr>
        CommandLine(const Descr& d, int argc, char** argv):
            descr(d)
        {
            default_options(descr);
            boost::program_options::store(
                boost::program_options::parse_command_line(argc, argv, descr),
                options
            );
            boost::program_options::notify(options);
        }
    };

    Application(CommandLine&& cmd_line, char** argv, char** envp);

    // memory::CpuOwnedPtr's sender: runs the task on `cpu`'s reactor as a
    // one-way message; false if that reactor's event loop is not running.
    static bool send_cpu_task(int cpu, void (*task)(void*) noexcept, void* arg) noexcept;

public:
    
    
    Application(const Application&) = delete;
    Application(Application&&) = delete;
    
    Application& operator=(const Application&) = delete;
    Application& operator=(Application&&) = delete;

    uint32_t threads() const {return threads_;}

    // The process's application, if one was made; nullptr otherwise.
    static Application* current() noexcept { return application_; }
    void set_threads(int threads) {
        threads_ = threads;
    }

    uint64_t iopoll_timeout() const {return iopoll_timeout_;}

    int64_t idle_spin() const {return idle_spin_;}
    // Before the reactors start.
    void set_idle_spin(int64_t us) {
        idle_spin_ = us;
    }
    void set_iopoll_timeout(uint64_t value_ms) {
        iopoll_timeout_ = value_ms;
    }

    // Starts the CPU heaps, one per thread, with the limits of --memory,
    // --memory-per-cpu and --memory-reserve (docs/memory-design.md,
    // "Configuration"). INVALID_ARGUMENT for a size that does not parse or
    // limits that do not fit together. run() calls it before the reactors
    // start; start_engines() calls it if nobody did.
    [[nodiscard]] Expected<void> start_memory();

    // Starts the reactors. With `main_own_thread`, reactor 0 has its own
    // thread too (a host process's main thread is the host's): run() is not
    // used then, and stop() ends them.
    void start_engines(bool main_own_thread = false);

    // The reactors started with main_own_thread stopped and joined; from a
    // thread that is not one of them.
    void stop();


    const std::vector<U8String>& args() const { return args_; }
	const Environment& env() const { return env_; }
	Environment& env() { return env_; }
    
    const variables_map& options() {return options_;}

    
    void set_shutdown_hook(const std::function<void()>& fn) {
        shutdown_hook_ = fn;
    }
    
    bool is_help() const {
        return options_.count("help") > 0;
    }
    
    bool is_debug() const {
        return debug_;
    }
    
    template<typename Fn, typename... Args> 
    auto run(Fn&& fn, Args&&... args) 
    {
        auto msg = make_special_one_way_lambda_message(0, std::forward<Fn>(fn), std::forward<Args>(args)...);
        smp_->submit_to(0, msg.get());
        
        reactors_[0]->event_loop(iopoll_timeout_);

        join();

        // Batches of remote frees sent to CPUs that stopped before taking
        // them.
        smp_->free_batches_left();

        return msg->result();
    }
    
    void print_options()
    {
        std::cout << descr_;
    }
    
    
    void join() const {
        for (auto& r: reactors_) 
        {
            r->join();
        }
    }
    
    friend Application& app();
    
    // Sends `message` to `cpu`. For threads that are not reactors;
    // a reactor's fibers use Reactor::send_message().
    void send_message(int cpu, Message* message) {
        smp_->submit_to(cpu, message);
    }

    // `cpu`'s busy fraction in permille (Reactor::busy()); any thread.
    uint32_t busy(int cpu) const;

    // True while `cpu`'s event loop runs and takes messages.
    bool accepting(int cpu) const {
        return reactors_[cpu]->accepting_.load(std::memory_order_acquire);
    }

    void shutdown() 
    {
        for (auto& r: reactors_) 
        {
            auto msg = new OneWayFunctionMessage(r->cpu(), shutdown_hook_);
            smp_->submit_to(r->cpu(), msg);
        }
    }
    
    int start_main_event_loop();
    
    template <typename Descr>
    static void default_options(Descr& descr)
    {
        descr.add_options()
            ("help,h", "Prints command line switches")
            ("threads,t", boost::program_options::value<uint32_t>()->default_value(1), "Specifies number of threads to use")
            ("debug,d", boost::program_options::value<bool>()->default_value(false), "Enable debug output")
            ("io-timeout", boost::program_options::value<uint64_t>()->default_value(20), "Event poller timeout value, in milliseconds.")
            ("idle-spin", boost::program_options::value<int64_t>()->default_value(200),
                "Microseconds a reactor stays idle before it sleeps until it gets work; -1: never sleep")
            ("memory", boost::program_options::value<std::string>()->default_value(""),
                "The process memory limit, over all CPU heaps and the global heap: bytes, or a number with K, M, G or T. None by default")
            ("memory-per-cpu", boost::program_options::value<std::string>()->default_value(""),
                "The limit of each CPU heap. By default the process limit, less an eighth for the global heap, divided by the threads")
            ("memory-reserve", boost::program_options::value<std::string>()->default_value(""),
                "Address space reserved per CPU heap (default: 64G, or four times the per-CPU limit if that is more)");
    }
    
    template <typename Fn, typename... Args>
    static int run(int argc, char** argv, Fn&& fn, Args&&... args) noexcept
    {
        return run(
            boost::program_options::options_description(),
            argc, argv,
            std::forward<Fn>(fn), std::forward<Args>(args)...
        );
    }
    
	template <typename Fn, typename... Args>
	static int run_e(int argc, char** argv, char** envp, Fn&& fn, Args&&... args) noexcept
	{
		return run_e(
			boost::program_options::options_description(),
			argc, argv, envp,
			std::forward<Fn>(fn), std::forward<Args>(args)...
		);
	}


    template <typename Fn, typename... Args>
    static int run(
        boost::program_options::options_description options,
        int argc, char** argv, Fn&& fn, Args&&... args
    ) noexcept 
    {
        try {
            // CommandLine adds the default options; adding them here as well
            // registered --help twice ("option '--help' is ambiguous").
            Application app(options, argc, argv);

            if (app.threads() == 0) {
                std::cerr << "--threads must be greater than zero" << std::endl;
                return 1;
            }

            if (auto memory = app.start_memory(); !memory) {
                std::cerr << to_string(memory.error()) << std::endl;
                return 1;
            }

            app.start_engines();

            if (app.is_help()) {
                app.print_options();
                return 0;
            }
            else {
                return app.run(std::forward<Fn>(fn), std::forward<Args>(args)...);
            }
        }
        // TEMPORARY: the command line parser (boost::program_options) and the
        // application's function may throw.
        catch (MemoriaThrowable& ex) {
            ex.dump(std::cout);
        }
        catch (std::exception& ex) {
            std::cerr << "Exception cought main thread: " << ex.what() << std::endl;
        }
        catch (...) {
            std::cerr << "Unrecognized exception cought main thread" << std::endl;
        }
        
        return 1;
    }

	template <typename Fn, typename... Args>
	static int run_e(
		boost::program_options::options_description options,
		int argc, char** argv, char** envp, Fn&& fn, Args&&... args
	) noexcept
	{
		try {
            //default_options(options);
            Application app(options, argc, argv, envp);

            if (app.threads() == 0) {
                std::cerr << "--threads must be greater than zero" << std::endl;
                return 1;
            }

            if (auto memory = app.start_memory(); !memory) {
                std::cerr << to_string(memory.error()) << std::endl;
                return 1;
            }

            app.start_engines();

			if (app.is_help()) {
                app.print_options();
				return 0;
			}
			else {
				return app.run(std::forward<Fn>(fn), std::forward<Args>(args)...);
			}
		}
        // TEMPORARY: the command line parser (boost::program_options) and the
        // application's function may throw.
		catch (MemoriaThrowable& ex) {
			ex.dump(std::cout);
		}
		catch (std::exception& ex) {
			std::cerr << "Exception cought main thread: " << ex.what() << std::endl;
		}
		catch (...) {
			std::cerr << "Unrecognized exception cought main thread" << std::endl;
		}

		return 1;
	}
};



Application& app();

class ShutdownOnScopeExit {
public:
    ~ShutdownOnScopeExit() {
        engine().cout() << std::flush;
        engine().cerr() << std::flush;
        app().shutdown();
    }
};

}}
