# The solutions knowledge base

Status: design, 2026-12-03. Decisions taken: the base lives in `kb/` in this repository;
entry headers are Writ text. Step 1 of the plan (section 8) is built: `tools/kb`.

docs/code-idea.md describes the code level: every question about the code is answered by
the machine. This document adds the level above it, **solutions**: how to use Memoria for a
practical problem, when to use it, and when to try something else first. The two levels must
agree, and the machine, not memory, finds where they do not: an entry refers to the code it
describes, the code can refer to the entries, and a change of the code that an entry
describes is reported to whoever makes it.

This adds a sixth question to docs/code-idea.md's five: **when is it the right tool?**

## 1. Requirements

1. An entry is organized by **problem**, not by component: "versioned data with branches",
   not "the memory CoW store".
2. An entry says **when not** to use Memoria, with the alternatives to try first and the sign
   that they stop being enough. "Use SQLite" is a valid answer. An agent choosing a tool must
   get the right answer from the base, not advertising. Memoria is in development; an entry
   never promises what the code does not do.
3. References between the levels are **checked**:
   - an entry's reference to code that does not exist is an error;
   - a code reference to an entry that does not exist is an error;
   - a change of code that an entry describes is reported until the entry is reviewed.
4. **One fact, one place.** The entry → code direction is written by hand; code → entry is
   generated (`kb who`), not maintained twice.
5. **Claims are executable where they can be.** An entry with status `works` has an example
   that compiles and runs in ctest. Numbers come from named probes, not typed in.
6. Entries are versioned with the code: an entry and the code it describes change in one
   commit, so agreement is a property of a commit.
7. The tool speaks to an agent (docs/code-idea.md, principle 2): a finding names the entry,
   the anchor, `file:line`, and the command that fixes it.

## 2. Layout

```
kb/
  INDEX.md                  generated: entries by problem, status, components (checked like a golden file)
  choosing.md               the entry point: Memoria or not, a decision tree over the entries
  <id>.md                   one entry
  examples/<id>/*.cpp       an entry's examples, built and run by ctest (label `kb`)
tools/kb/                   the `kb` tool (C++, Writ's text_parse, as tools/datascope)
```

An entry is Markdown: the header is the file's first fenced block with the language `writ`,
the body follows. Markdown keeps the entry readable anywhere (a browser, GitHub, `cat`); Writ
keeps the header canonical and parsed by the same parser as the rest of the project
(`logos::writ::text_parse`, used by `tools/datascope/lib/json.cpp`).

## 3. The entry header

````markdown
```writ
{
  id: "versioned-kv",
  title: "An ordered key-value map with snapshots and branches",
  status: "works",                    // works | partial | planned
  reviewed: "2026-12-03",

  problem: "Keep an ordered map whose every committed state stays readable, and branch it.",
  forces: ["reads of old states", "branches", "point reads and range scans", "one writer"],

  use_when: [
    "history and branches are part of the data model, not a backup feature",
    "the data fits the memory store, or the SWMR store's guarantees are enough"
  ],
  avoid_when: [
    { if: "a production system needs durability today",
      instead: "SQLite with a history table, or LMDB",
      because: "Memoria's stores are in development" },
    { if: "history is only for audit",
      instead: "an append-only log beside any KV store",
      because: "snapshots cost a CoW tree; a log costs a write" }
  ],
  alternatives: [
    { name: "LMDB", try_first_if: "one current state is enough",
      fails_when: "old states must stay readable after commits" }
  ],

  anchors: {                          // anchor → stamp: the hash of its code when reviewed
    "store.memory_cow.branch": "9c1e04a2f7d3b815",
    "ctr.map.find": "51aa0e6b3c92d470"
  },
  stamped_at: "5c35e198f",            // HEAD when the stamps were taken; `kb diff` starts here
  docs: ["docs/ctr-api-design.md#2. Layers"],
  examples: ["kb/examples/versioned-kv/branches.cpp"],

  evidence: [
    { name: "find-20k", probe: "map-find", args: ["20000"], metric: "instructions",
      value: 2026, unit: "instr/find", measured: "2026-12-03", anchors: ["ctr.map.find"] }
  ],
  related: ["embedded-ordered-store"]
}
```

# An ordered key-value map with snapshots and branches

The body: how to solve the problem, step by step, with the example's code. A number is
cited by name, [ev:find-20k], never typed in: `kb show` substitutes it.
````

Required fields: `id` (the file name without `.md`), `title`, `status`, `reviewed`,
`problem`, `use_when`, `avoid_when` (not empty), `anchors` (not empty unless `planned`).
`works` requires at least one example. Unknown fields are errors: a misspelled field is a
silent hole otherwise.

## 4. Anchors in the code

An anchor is a **stable name** in a comment, never a line number. Line references rot (the
Logos spec's `*Evidence:* file#Lx-Ly` lines show it); a name moves with its code.

```cpp
// kb-anchor: ctr.map.find
Expected<Iterator> find(const KeyView& key) const { ... }
```

- `// kb-anchor: NAME` covers the **next declaration**: from the line after the comment to the
  end of the first balanced `{...}` block, or the first `;` at depth 0 if none comes first.
  The tool's scanner skips strings, character literals and comments when it counts braces.
- `// kb-anchor-file: NAME` covers the whole file.
- In Markdown documents, `<!-- kb-anchor: NAME -->` covers the section up to the next heading of
  the same or higher level, so a design decision can be an anchor too.
- Names are dotted, lower case: `<area>.<component>.<thing>` (`ctr.map.find`,
  `store.swmr.commit`, `bench.frames.get`). A name is defined once in the tree.
- A declaration ended by a macro (`virtual void f() MEMORIA_READ_ONLY_API`) has no `;` the
  scanner sees: the anchor runs on to the next `;`. Anchor such a declaration's neighbour, or
  the implementation.
- The scanner does not evaluate the preprocessor: it skips directive lines, but braces in
  a branch that is compiled out (`#if 0 ... }`) count. An anchor goes before code whose
  braces balance in every branch.
- `kb/kb.writ` names the directories scanned (`scan`), those left out (`exclude`) and the
  files of `kb/` that are not entries (`pages`).

The **stamp** of an anchor is the first 16 hex digits of SHA-256
(`core/include/memoria/core/tools/sha256.hpp`) of its covered text with comments removed and
runs of whitespace collapsed to one space, so reformatting and comment edits do not make an
entry stale, while a change of the code does.

**Code → entry.** A comment may name an entry: `// kb: versioned-kv`, the id alone on the
line (a comment that merely starts with "kb:" is prose, not a reference). It is checked for
existence only. It is for the rare place where a reader of the code must know the solution
it serves (a deliberate limit, a non-obvious choice). The general "which entries describe
this code" is a query (`kb who`), not a comment.

## 5. Checks

`kb check` runs in ctest as `kb.check` (label `kb`), in the full suite. Every finding is one
block: what, where, the command that fixes it.

| Code | Severity | Finding |
|---|---|---|
| K1 | error | an entry's header does not parse (position, the parser's message) or has an unknown or missing field |
| K2 | error | an entry names an anchor that is not defined; the nearest defined names are suggested |
| K3 | error | an anchor is defined twice (both places) |
| K4 | error | **stale**: an anchor's stamp differs from the entry's. Names the entry, the anchor, `file:line`, and `kb diff <id>` / `kb stamp <id>` |
| K5 | error | `// kb: ID` names no entry |
| K6 | error | an example of the entry is missing, or `works` has no example |
| K7 | error | a `docs` reference names no file or no heading |
| K8 | error | `[ev:NAME]` in the body names no evidence of the entry |
| K9 | error | `kb/INDEX.md` differs from what `kb index` writes |
| K10 | warning | an anchor no entry names |
| K11 | warning | evidence whose anchors changed since `measured`: the number is to be measured again |

K4 is the point of the design. An agent that changes `find()` runs the full suite and reads:

```
K4 stale: kb/versioned-kv.md describes ctr.map.find, which changed
  at containers/include/memoria/prototypes/bt/container/bt_c_find.hpp:288
  see:   kb diff versioned-kv          (git diff 5c35e198f.. of the anchored code)
  then:  review the entry; kb stamp versioned-kv
```

Reviewing means reading the entry against the change and editing what it says, or nothing,
then stamping. The stamp records that someone looked; the commit shows what they decided.

## 6. The tool

`tools/kb`, a C++ program built in `build/dev` (it needs Writ's parser and the SHA-256 the
core has). Writ's C++ `text_parse` reads comments from Writ 0.171.1 on, which Memoria
requires; kb's own scan of a header's fields (for their lines and for `kb stamp`'s edits)
reads it with comments blanked to spaces, offsets kept. `kb stamp` rewrites the `anchors` map whole: comments
inside it are not kept. C++ because Writ's text parser exists for C++ today and nothing waits for
another dependency. Official Writ bindings for Python can be asked of Logos; they are
useful beyond this tool (scripts over stores, probes, notebooks). If they arrive, the
parts of `kb` that are glue (`measure`, `index`, `query`) may move to Python; the checks
stay where the format is parsed by the reference parser.

| Command | Does |
|---|---|
| `kb check` | section 5; exit status 1 on an error |
| `kb stamp ID [ANCHOR]` | writes the current stamps and `stamped_at` into the entry's header |
| `kb diff ID` | `git diff` from `stamped_at` restricted to the files of the entry's anchors |
| `kb who ANCHOR\|FILE[:LINE]` | the entries that name an anchor, or the anchors covering a place and their entries |
| `kb show ID` | the entry with `[ev:...]` substituted, its anchors resolved to `file:line` |
| `kb new ID` | an entry skeleton with every required field |
| `kb anchors [PATTERN]` | the anchors: name, covered lines, stamp |
| `kb index` | writes `kb/INDEX.md` (step 4) |
| `kb measure ID` | runs the entry's probes in `build/release` and writes the values (not in ctest: it needs a release build and minutes; step 3) |
| `kb query SQL` | the entries, anchors and evidence as SQLite tables, as datascope does for a store (step 4) |

Tests (label `kb`): `kb.check` checks this repository; `kb.fixture.<name>` copies
`tools/kb/tests/fixtures/<name>` to the build tree, runs the commands of
`tools/kb/tests/<name>.cmd` and compares the transcript with `<name>.expected`
(`run_fixture.cmake` with `-DUPDATE=1` rewrites it). `KB_TODAY` and `KB_HEAD` fix the date
and the commit a stamp records, for the fixtures.

Probes are named in `kb/probes.writ`: a name, the release target, its arguments, and how the
metric is read (callgrind instructions of a mode minus its baseline, as in
docs/packed-performance.md). A probe is code like any other and can carry anchors.

Later, `kb query` and `kb who` go behind an MCP endpoint, the way datascope's queries do, so
an agent asks the base directly.

## 7. Writing an entry

- Start from the problem as a user states it, then the forces.
- `avoid_when` first: what breaks the fit, what to use instead, why. The alternatives are
  named products and patterns, with the sign that they stop being enough.
- Anchor what the solution depends on: the API it calls, the store property it relies on,
  the probe its numbers come from. Not every function it touches.
- A claim the example can show, the example shows. A claim it cannot (a property under load,
  durability) names its evidence, or says it is not measured.
- `status` is the code's, not the plan's. `planned` entries are allowed: they record that a
  problem is in scope, and say what to use meanwhile.

`kb/choosing.md` is the entry point: the questions that decide between Memoria and the
alternatives (do you need history and branches, structured values with schemas, a per-CPU
runtime, production durability today), each leading to an entry or to "use X".

## 8. Plan

1. **The tool's core** (done, 2026-12-03): header parsing and validation (K1), anchors and
   stamps (K2–K5), examples and documents (K6, K7), cited evidence (K8), unnamed anchors
   (K10); `check`, `anchors`, `who`, `show`, `stamp`, `diff`, `new`; the fixture tests.
   K9 and K11 come with steps 3 and 4.
2. **The first entries** (done, 2026-12-04: `versioned-kv`, `embedded-ordered-store`,
   `store-introspection`, `choosing.md`; their examples are the tests `kb.example.*`), for problems with working code and numbers. Candidates, each
   checked against the code before it is written: versioned ordered KV with branches (memory
   CoW store); an embedded persistent ordered store (SWMR, `partial`); large structured
   values in a multimap (Writ in containers); inspecting a store's structure (datascope); an
   RPC service with channels (HRPC); and `choosing.md`.
3. **Evidence**: `probes.writ`, `kb measure`, K8, K11.
4. **Index and queries**: `INDEX.md` (K9), `kb query`; the MCP endpoint after.
5. docs/code-idea.md gets the sixth question, AGENTS.md the `kb` commands and the rule: a
   K4 finding is reviewed in the same commit as the change that caused it.

## 9. Open questions

- Anchors in generated code (MBT's instantiation files) are not supported: anchor the
  source the generator reads.
- An anchor covering a template specialization family: one anchor per primary template; a
  specialization that matters gets its own.
- Whether `kb check` also runs in the quick loop (`ctest -R`) or only in the full suite is a
  matter of its speed; it reads the source tree once, which should take well under a second.
