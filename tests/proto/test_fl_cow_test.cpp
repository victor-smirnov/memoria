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

// Copy on write of the prototype on TestFL (bt_cw_cow.hpp): the first
// change of a committed snapshot's node clones the path to it
// (ctr_cow_clone_path(), ctr_cow_clone_paths() for the two ends of a
// removal); a batch insert, a split, a merge, a new root and a shrunk root
// in a branch leave every committed snapshot's tree as it was, element for
// element, and checking clean.

#include "test_fl_support.hpp"

using namespace memoria;
using namespace memoria::proto;
using namespace memoria::proto::test;

namespace {

// Commits, branches, runs `change` on the branch, then compares the
// committed snapshot's container with the model before the change and the
// branch's with the model after it.
template <typename Fn>
void change_after_commit(Fl& f, Fn&& change)
{
    const Model before = f.model();
    auto committed = f.snapshot();
    f.commit_and_branch();

    change(f);
    f.verify();

    std::vector<Fl::RefPtr> keep;
    CHECK(Fl::contents(f.ctr_in(committed, keep)) == before);
}

}

TEST_CASE("cow: an insert into one leaf", "[proto][cow]")
{
    Fl f;
    f.grow(3);
    change_after_commit(f, [](Fl& g) { g.insert(g.size() / 2, make_elems(5, "kns")); });
}

TEST_CASE("cow: an insert that splits leaves and branches", "[proto][cow]")
{
    Fl f;
    f.grow(3);
    change_after_commit(f, [](Fl& g) { g.insert(g.size() / 3, make_elems(20000, "kns")); });
}

TEST_CASE("cow: an insert that grows a new root", "[proto][cow]")
{
    Fl f;
    f.grow(2);
    change_after_commit(f, [](Fl& g) {
        const size_t h = g.height();
        g.append(make_elems(40000, "kns"));
        CHECK(g.height() > h);
    });
}

TEST_CASE("cow: a removal inside one leaf", "[proto][cow]")
{
    Fl f;
    f.grow(3);
    change_after_commit(f, [](Fl& g) { g.remove_range(g.size() / 2, g.size() / 2 + 3); });
}

TEST_CASE("cow: a removal across subtrees with merges", "[proto][cow]")
{
    Fl f;
    f.grow(3);
    change_after_commit(f, [](Fl& g) { g.remove_range(g.size() / 5 + 1, g.size() * 4 / 5 - 1); });
}

TEST_CASE("cow: a removal that shrinks the root", "[proto][cow]")
{
    Fl f;
    f.grow(3);
    change_after_commit(f, [](Fl& g) {
        g.remove_range(1, g.size() - 1);
        CHECK(g.height() == 1);
    });
}

TEST_CASE("cow: a removal of everything", "[proto][cow]")
{
    Fl f;
    f.grow(3);
    change_after_commit(f, [](Fl& g) { g.remove_range(0, g.size()); });
}

TEST_CASE("cow: a failing producer in a branch", "[proto][cow][producer]")
{
    Fl f;
    f.grow(3);
    change_after_commit(f, [](Fl& g) {
        g.insert(g.size() / 2, make_elems(5000, "kns"), BatchPlan{.per_call = 1000, .fail_at_call = 4});
    });
}

TEST_CASE("cow: a chain of snapshots, each changed after the one before", "[proto][cow]")
{
    Fl f;
    f.grow(2);
    std::vector<std::pair<Fl::SnpPtr, Model>> history;
    for (int r = 0; r < 6; r++) {
        history.emplace_back(f.snapshot(), f.model());
        f.commit_and_branch();
        const size_t n = f.size();
        if (r % 2) {
            f.remove_range(n / 4, n / 4 + 400);
        }
        else {
            f.insert(n / 3, make_elems(1500, "knsns"));
        }
    }
    f.verify();
    std::vector<Fl::RefPtr> keep;
    for (size_t i = 0; i < history.size(); i++) {
        INFO("snapshot " << i);
        CHECK(Fl::contents(f.ctr_in(history[i].first, keep)) == history[i].second);
    }
}

TEST_CASE("cow: two changes in one branch clone a path once", "[proto][cow]")
{
    Fl f;
    f.grow(3);
    change_after_commit(f, [](Fl& g) {
        const size_t at = g.size() / 2;
        g.insert(at, make_elems(3, "kns"));
        g.insert(at + 1, make_elems(3, "kns"));
        g.remove_range(at, at + 2);
    });
}
