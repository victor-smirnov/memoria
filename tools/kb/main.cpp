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

// kb: the solutions knowledge base's tool (docs/solutions-kb-design.md).

#include <memoria/kb/kb.hpp>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

constexpr const char* usage =
R"(usage: kb [--root DIR] COMMAND [ARGS]

  check                    check the entries against the code; exit status 1 on an error
  anchors [PATTERN]        the anchors (name, covered lines, stamp), names containing PATTERN
  who ANCHOR|FILE[:LINE]   the entries naming an anchor, or the anchors covering a place
  show ID                  an entry: its anchors' state, its evidence, its body
  stamp ID [ANCHOR..]      record the anchors' current code as reviewed (all, or those named)
  diff ID                  git diff of the entry's anchored files since it was stamped
  new ID                   write the skeleton of kb/ID.md

The root is DIR, or the nearest directory up from here with kb/kb.writ.
)";

int print(const memoria::kb::CommandResult& r) {
    std::fputs(r.out.c_str(), stdout);
    std::fputs(r.err.c_str(), stderr);
    return r.status;
}

}

int main(int argc, char** argv) {
    namespace kb = memoria::kb;
    std::vector<std::string> args(argv + 1, argv + argc);
    std::optional<kb::fs::path> root;
    if (args.size() >= 2 && args[0] == "--root") {
        root = kb::fs::path(args[1]);
        args.erase(args.begin(), args.begin() + 2);
    }
    if (args.empty() || args[0] == "help" || args[0] == "--help" || args[0] == "-h") {
        std::fputs(usage, args.empty() ? stderr : stdout);
        return args.empty() ? 2 : 0;
    }
    if (!root) root = kb::find_root(kb::fs::current_path());
    if (!root || !kb::fs::exists(*root / "kb" / "kb.writ")) {
        std::fputs("kb: no kb/kb.writ here or in a parent directory; run kb inside the repository or pass --root DIR\n", stderr);
        return 2;
    }

    const std::string cmd = args[0];
    const std::vector<std::string> rest(args.begin() + 1, args.end());
    auto need = [&](std::size_t n) {
        if (rest.size() >= n) return true;
        std::fprintf(stderr, "kb %s: missing argument\n\n%s", cmd.c_str(), usage);
        return false;
    };

    // KB_TODAY and KB_HEAD replace the date and the commit a stamp records (the
    // tests' fixtures; nothing else sets them).
    const char* env_today = std::getenv("KB_TODAY");
    const char* env_head = std::getenv("KB_HEAD");
    const std::string today = env_today ? env_today : kb::today();
    const std::string head = env_head ? env_head : kb::git_head(*root);

    const kb::Tree tree = kb::load(*root);
    if (cmd == "check") return print(kb::cmd_check(tree));
    if (cmd == "anchors") return print(kb::cmd_anchors(tree, rest.empty() ? "" : rest[0]));
    if (cmd == "who") return need(1) ? print(kb::cmd_who(tree, rest[0])) : 2;
    if (cmd == "show") return need(1) ? print(kb::cmd_show(tree, rest[0])) : 2;
    if (cmd == "diff") return need(1) ? print(kb::cmd_diff(tree, rest[0])) : 2;
    if (cmd == "new") return need(1) ? print(kb::cmd_new(tree, rest[0], today)) : 2;
    if (cmd == "stamp") {
        if (!need(1)) return 2;
        return print(kb::cmd_stamp(tree, rest[0], {rest.begin() + 1, rest.end()}, today, head));
    }
    std::fprintf(stderr, "kb: unknown command '%s'\n\n%s", cmd.c_str(), usage);
    return 2;
}
