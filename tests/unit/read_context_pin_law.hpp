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

// X2 (docs/sql-fts-extensions-design.md 8): the law of a pinned point opened
// by another thread's read context, for an OLTP store and a store of
// branches (oltp_read_context_test.cpp, swmr_read_context_test.cpp).
//
// An exporter's context opens heads and pins them (OLTPReaderHub::pin); an
// importer's context on another thread, at heads later than them, opens the
// pinned points (IOLTPReadContext::open_at) while the writer commits, frees
// and reuses blocks: each reads its commit's values whole, a snapshot it keeps
// reads them after the pin is gone, its next open() is the head again.

#pragma once

#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/store/swmr/common/oltp_reader_hub.hpp>

#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace memoria::test {

// A thread that runs the tasks it is given, one at a time, each to its end
// (a read context is its thread's).
class ContextThread {
    std::mutex m_;
    std::condition_variable cv_;
    std::function<void()> task_;
    bool stop_{false};
    std::string failure_;
    std::thread t_;

public:
    ContextThread(): t_([this] { loop(); }) {}
    ~ContextThread()
    {
        {
            std::lock_guard lk(m_);
            stop_ = true;
        }
        cv_.notify_all();
        t_.join();
    }

    // `f` run on the thread; its exception's message, or empty.
    std::string run(std::function<void()> f)
    {
        std::unique_lock lk(m_);
        task_ = std::move(f);
        failure_.clear();
        cv_.notify_all();
        cv_.wait(lk, [&] { return !task_; });
        return failure_;
    }

private:
    void loop()
    {
        std::unique_lock lk(m_);
        for (;;) {
            cv_.wait(lk, [&] { return stop_ || task_; });
            if (task_) {
                auto f = std::move(task_);
                lk.unlock();
                std::string failure;
                try {
                    f();
                }
                catch (const std::exception& e) {
                    failure = e.what();
                }
                lk.lock();
                failure_ = std::move(failure);
                task_ = nullptr;
                cv_.notify_all();
            }
            else if (stop_) {
                return;
            }
        }
    }
};

using PinSnapshot = SharedPtr<ISWMRStoreReadOnlySnapshot<CoreApiProfile>>;
using PinContext = SharedPtr<IOLTPReadContext<CoreApiProfile>>;

// `commit(version, cp)`: the writer's; `open(ctx)`: a context's head;
// `version_of(snapshot)`: its commit's version (throws if not whole);
// `published()`: the version of the last consistency point. The failures
// as a message, empty when the law holds.
template <typename Commit, typename Open, typename VersionOf>
std::string pinned_point_law(const std::shared_ptr<OLTPReaderHub>& hub, Commit&& commit, Open&& open, VersionOf&& version_of,
                             uint64_t seed, int steps = 120)
{
    ContextThread exporter, importer;
    PinContext ex, im;
    std::string f = exporter.run([&] { ex = open_oltp_read_context(hub, SWMRParams(64)); });
    if (f.empty()) f = importer.run([&] { im = open_oltp_read_context(hub, SWMRParams(64)); });
    if (!f.empty()) return f;

    struct Export {
        OLTPPoint point;
        std::shared_ptr<OLTPReaderHub::Slot> pin;
        int64_t version{};
        PinSnapshot kept;   // the exporter's thread's
    };
    struct Kept {
        PinSnapshot snp;    // the importer's thread's
        int64_t version{};
    };
    std::vector<Export> exports;
    std::vector<Kept> kept;
    std::mt19937_64 g(seed);
    auto rnd = [&](int n) { return int(std::uniform_int_distribution<int>(0, n - 1)(g)); };
    int64_t written = 0, published = 0;
    int imports = 0, older = 0;   // older: a point before the head's

    for (int step = 0; step < steps && f.empty(); step++) {
        const std::string at = " (step " + std::to_string(step) + ")";
        switch (rnd(5)) {
            case 0: case 1: {
                const bool cp = rnd(3) != 0;
                commit(++written, cp);
                if (cp) published = written;
                break;
            }
            case 2: {
                Export e;
                f = exporter.run([&] {
                    e.kept = open(ex);
                    e.version = version_of(e.kept);
                    e.point = ex->opened();
                    if (e.version != published) throw std::runtime_error("the exporter's head is not the last point" + at);
                    e.pin = hub->pin(e.point.sequence);
                });
                exports.push_back(std::move(e));
                break;
            }
            case 3:
                if (!exports.empty()) {
                    const size_t i = size_t(rnd(int(exports.size())));
                    f = exporter.run([&] {
                        exports[i].kept = {};
                        ex->release();
                    });
                    exports.erase(exports.begin() + ptrdiff_t(i));
                }
                break;
            default:
                if (!exports.empty()) {
                    const Export& e = exports[size_t(rnd(int(exports.size())))];
                    const bool keep = rnd(2);
                    f = importer.run([&] {
                        // Ahead of the point first: a later head read.
                        if (version_of(open(im)) != published) throw std::runtime_error("the importer's head" + at);
                        auto s = im->open_at(e.point);
                        if (version_of(s) != e.version) throw std::runtime_error("the pinned point read another commit" + at);
                        if (keep) kept.push_back({s, e.version});
                        s = {};
                        if (version_of(open(im)) != published) throw std::runtime_error("not the head after the point" + at);
                        im->release();
                    });
                    imports++;
                    if (e.version < published) older++;
                }
                break;
        }
        // The importer's kept snapshots read their points still.
        if (f.empty()) {
            f = importer.run([&] {
                for (auto& k: kept) {
                    if (version_of(k.snp) != k.version) throw std::runtime_error("a kept import changed" + at);
                }
                if (!kept.empty() && rnd(4) == 0) kept.erase(kept.begin() + rnd(int(kept.size())));
                im->release();
            });
        }
    }
    const std::string ended = exporter.run([&] {
        exports.clear();
        ex = {};
    });
    const std::string ended2 = importer.run([&] {
        kept.clear();
        im = {};
    });
    if (f.empty() && older == 0) f = "no import of a point older than the head";
    return !f.empty() ? f : !ended.empty() ? ended : ended2;
}

}
