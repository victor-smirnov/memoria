# The idea of Memoria's code

Status: accepted direction, 2026-12-03. The per-subsystem review (section 6) is a first cut.

Memoria's main programmer is an AI agent. Code of Memoria's complexity, written this way,
would not be used by people; its first user writes it with a model. The feedback that
Memoria's tools give is therefore *for the agent*. Logos has the same idea
(`README.md` there, "AI-first ergonomics"). Here it means optimizing for **writing correct
code**, the agent's loop of write, check, fix. It does not mean optimizing for a human
reader, and it does not mean less rigour: Boost.Hana stays the bar
(docs/ctr-api-design.md).

## 1. The idea

Boost.Hana has one idea: metaprogramming is ordinary programming over values. Memoria's is:

> **Knowledge about the code lives in the machine, not in a head.** Every question about
> Memoria has an answer the machine gives: an executable check or a query, short, in the
> terms of the declaration the agent wrote. Not a person, and not "read the code".

An agent does not remember, it asks. The code is built so that asking is always possible
and always cheap.

## 2. Why: what an agent is

| An agent | So |
|---|---|
| has no memory between sessions | decisions, status and numbers live in files (section 3, principle 8) |
| has a bounded context window | what a change needs must be reachable from the place of the change (principle 1) |
| writes plausible code with confidence | the wrong plausible thing must fail fast and loudly (principles 4, 5) |
| reads every byte of a diagnostic, and pays for it | diagnostics are short and in the agent's terms (principle 2) |
| does not see what costs time or memory | costs are numbers that a tool prints and a test compares (principle 6) |
| writes verbose code for free | explicit beats clever (principle 3) |
| runs tools tirelessly | every answer is a tool (section 4) |
| waits for every build and test | the feedback loop is fast and staged (principle 7) |

## 3. Principles

1. **The context window is the scarce resource.** A fact is stated in one place. A
   declaration beats a convention. An invariant that spans files is checked by code, not
   described in a comment. Measure: how many files a typical change has to read.
2. **A diagnostic is text for the agent.** It is short (a budget in lines), it names what
   the agent wrote (the profile, the datatype, the ride, the container), not the library's
   internal templates, and where it can, it names the next step. A 400-line template error
   is a defect of the library, not of its user. Tools: concepts with named requirements,
   `static_assert` with computed messages, `= delete("...")`, `Expected` errors with a code
   and context.
3. **Explicit beats clever.** Verbosity costs an agent nothing; implicit behaviour costs it
   a wrong guess. No implicit conversions where a named one will do, no ADL or macro
   tricks where a plain function will do. One canonical way to do a thing, with names
   that follow from the concept. Invalid states are unrepresentable.
4. **Laws are the oracle.** A concept has a minimal complete definition, laws, and an
   executable reference model; a generic test suite checks the laws on every model, and a
   new model gets the suite without asking. Correctness is established by running the
   laws, not by reasoning about the code. A failure reports a minimal counterexample
   against the model. A concept without its law suite is not finished.
5. **Guard against plausible code.** The mistakes an agent makes confidently are caught
   cheaply where they are made: assertions and packed checks in `dev`, debug epochs,
   borrow counters and generations in the packed allocator, the ASan and TSan
   presets, the fault-injection store (`tests/proto/test_store.hpp`).
6. **Make the invisible a number.** Performance, node layouts, type hashes on disk and
   generated code are invisible in a diff. They become numbers and text that a test
   compares: callgrind instruction counts rather than wall time on a shared machine
   (docs/packed-performance.md), golden snapshots (`tests/golden`). docs/packed-performance.md
   5.14 is the case for it: C++26 zeroing of locals cost 220 instructions a find and could
   not be seen in the source.
7. **The feedback loop is the agent's clock.** Builds stay local (explicit instantiation
   files from MBT, not a header-only rebuild of everything); tests come in levels, the
   change's own first, the rest after; a result is kept with its output so that it can be
   asked for again.
8. **State outside the head.** Every design is a document with a status, a date, the facts
   with file references and the numbers it rests on. `AGENTS.md` is the one entry point;
   everything else is a link from it.

## 4. The six questions

Every subsystem answers each question with a tool.

| Question | The kind of answer |
|---|---|
| **What is it?** | introspection as data: a Writ dump of any value, `describe()`, datascope (a store as SQL, also an MCP server), golden snapshots |
| **How do I write it?** | a concept with a minimal complete definition; the rest derived; one canonical way; an example that compiles and runs as a test |
| **Is it right?** | laws against a model; checks in `dev`; a minimal counterexample on failure |
| **Why is it so?** | `mbt --explain`; computed `static_assert` messages; the design document with its decisions |
| **What does it cost?** | deterministic counts (instructions, allocations, bytes), budgets in tests, a profile one command away |
| **When is it the right tool?** | the solutions knowledge base, `kb/` (docs/solutions-kb-design.md): entries by problem, with when not to use Memoria, checked against the code they name |

A subsystem is **finished** when it answers all six. "Not finished" is a list of the
questions it cannot answer yet, which is section 6.

## 5. What it changes in practice

- **Code review asks the six questions.** A new concept without laws, a diagnostic that
  names only internals, a cost without a number are review findings, like a bug.
- **Diagnostics are tested.** Each error path of a metaprogram or a concept has a test that
  checks its message (docs/metaprogramming-design.md already does this for the generator).
- **Examples are tests.** An example in a document either compiles and runs in ctest or is
  marked as a sketch.
- **Cost changes are visible in a commit.** A change on a hot path states the instruction
  counts before and after (as docs/packed-performance.md does), from the probe that the
  document names.
- **Prefer the tool to the paragraph.** When a document explains how to find something out,
  the better change is often a tool that answers it (`--explain`, `describe`, a datascope
  table).

## 6. Where the code stands (first cut)

| Subsystem | Answers today | Missing |
|---|---|---|
| Hermes / Writ | text form of any value; canonical datatype semantics in one catalog (`core/datatypes/catalog.hpp`) | — (Writ is Logos's; Memoria uses it) |
| Containers, API (docs/ctr-api-design.md) | model tests for Map, Multimap, AllocationMap, LMDB store (`tests/model`) | the L1–L5 concepts with law suites as designed; diagnostics in the client's terms (`= delete("...")` naming `K`, `Key`, the profile) |
| Containers, internals | the rides eDSL: walks as data, checked at compile time (`checked<layout>`), traced; golden `describe.txt`, `rides.txt` | a container is still a partial class over 23 part files (`prototypes/bt/container`): a change reads many of them (principle 1) |
| Packed structures | golden node layouts; `PkdRef` slot chains; packed checks in `dev` | the remaining packed-allocator safety measures (slot references, a borrow counter, generations, prepared equals consumed) and no design document for them; per-structure cost numbers beyond the probes of docs/packed-performance.md |
| Metaprogramming (docs/metaprogramming-design.md) | registry by reflection; `mbt --explain`; computed messages; golden MBT outputs | — for the generator; the factory's parts still produce long errors on a wrong part |
| Stores | simple contract; fault-injection store; datascope (SQL, MCP); kb entries for the memory and SWMR stores | throughput numbers for SWMR; no file format promised across versions |
| Errors (docs/error-model.md) | `Expected` with codes inside the containers | 292 throw sites remain in 49 files of `containers`, `core`, `stores`, `runtimes` (2026-12-03) |
| Runtime: reactor, fibers, HRPC, HTTP | explicit cross-CPU queues; protocol errors as values; spikes as tests (label `spike`) | wall-time benchmarks only; no instruction-count budgets |
| DSL engine | code model in Hermes | not reviewed yet |
| Build and tests | presets; labels (`unit`, `proto`, `golden`, `rides`, ...); golden snapshots | test levels (the change's own tests first) and a kept history of results, as Logos's `scripts/lt`; cost budgets as tests |

## 7. Relation to Logos

Logos can change the language for the agent: syntax, borrow checking, Writ literals.
Memoria is C++ and cannot, so it builds the same feedback out of a library and tools:
concepts, computed diagnostics, reflection, MBT, datascope. Writ is shared. Logos's
abstraction stack for Memoria (`docs/design/memoria-abstraction-stack.md` there: "many
data structures, few algorithms; each algorithm written once against the weakest concept
it needs") is the same Hana idea applied to data structures, and Memoria's concepts
should be the ones that stack names.
