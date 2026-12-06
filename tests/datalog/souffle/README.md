# Soufflé's evaluation tests

A subset of `tests/evaluation` of [Soufflé](https://github.com/souffle-lang/souffle),
2.5 (commit 5682a9f12e26), copied with the programs, the facts and the expected
outputs (`*.csv`). The license is the Universal Permissive License, `LICENSE` here.

Each directory is one CTest test, label `datalog`: `mdatalog <name>.dl -F <facts>
--expect <dir>` compares every output relation with its `.csv` as a set of lines
(docs/sql-engine-design.md, 5.2).

The subset is what the engine passes; what it leaves out and why is in the design
document, "State of Q2". A new feature brings its tests from Soufflé's corpus here.
