#!/usr/bin/env python3
# Copyright 2026 Ralph Montague
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# Where Memoria/C++ raises and catches exceptions (ADR 0063 C4a): one row per
# subsystem, one column per kind of site, counted by line over the tracked
# C++ sources. Run from the repository root:  scripts/throw_census.py [--md]
#
# Kinds:
#   generic  MEMORIA_MAKE_GENERIC_ERROR / make_*error ... .do_throw()
#   throw    a `throw` expression or MMA_THROW, rethrows too
#   assert   MEMORIA_ASSERT* / MEMORIA_V1_ASSERT* and assertion_failed() (they throw
#            inside an AssertionScope, or terminate)
#   unwrap   Result -> exception: get_or_throw, throw_if_error
#   catch    a `catch (` clause
#   result   Memoria's own Result<...> (spelled), the half-done earlier move off exceptions
#   adapter  TEMPORARY Expected <-> exception adapters of the transition
#            (core/error_adapters.hpp, core/tools/writ_bridge.hpp): value_or_throw,
#            throw_error, catch_as_error, error_from_exception, writ_ok, writ_failed;
#            and the container API boundary of the B-tree (bt_c_tools.hpp):
#            ctr_mutate, mutation_value_or_throw.
#            They throw or catch, so they count as raises; each goes away when
#            the layer around it is converted.
#   fatal    programming-error exits that are not asserts: panic(),
#            value_or_terminate(), terminate(); not counted as raises.
#
# The files that define these mechanisms (DEFINITIONS) are not counted.
import collections, re, subprocess, sys

KINDS = [
    ('generic', re.compile(r'\.do_throw\s*\(')),
    ('throw',   re.compile(r'(^|[^A-Za-z_])(throw\b(?!\s*\(\s*\))|MMA_THROW\b)')),
    ('assert',  re.compile(r'\bMEMORIA_(V1_)?ASSERT[A-Z_]*\s*\(|\bassertion_failed\s*\(')),
    ('unwrap',  re.compile(r'\b(get_or_throw|throw_if_error)\s*\(')),
    ('catch',   re.compile(r'\bcatch\s*\(')),
    ('result',  re.compile(r'\bResult<')),
    ('adapter', re.compile(r'\b(value_or_throw|throw_error|catch_as_error|error_from_exception|writ_ok|writ_failed|ctr_mutate|mutation_value_or_throw)\s*\(')),
    ('fatal',   re.compile(r'\b(panic|value_or_terminate|terminate)\s*\(')),
]
RAISES = ('generic', 'throw', 'assert', 'unwrap', 'adapter')
DEFINITIONS = {
    'core/include/memoria/core/tools/assert.hpp', 'core/lib/assert.cpp',
    'core/include/memoria/core/tools/generic_error.hpp', 'core/lib/generic_error.cpp',
    'core/include/memoria/core/error.hpp', 'core/lib/error.cpp',
    'core/include/memoria/core/error_adapters.hpp', 'core/lib/error_adapters.cpp',
    'core/include/memoria/core/tools/writ_bridge.hpp',
}

def subsystem(path):
    p = path.split('/')
    if p[0] == 'core':
        if p[1] == 'include' and len(p) > 4:
            return 'core/' + p[4].removesuffix('.hpp')
        return 'core/' + p[1]
    if p[0] == 'runtimes' and len(p) > 2 and p[1] != 'include':
        return 'runtimes/' + p[1]
    if p[0] in ('containers', 'containers-api', 'stores', 'stores-api') and len(p) > 3 and p[1] == 'include':
        return p[0] + '/' + (p[4] if len(p) > 5 else 'top')
    return p[0]

def strip(line):
    line = re.sub(r'"(\\.|[^"\\])*"', '""', line)   # strings
    return line.split('//', 1)[0]                   # line comments

files = subprocess.check_output(['git', 'ls-files', '*.cpp', '*.hpp', '*.h', '*.cc']).decode().split()
table = collections.defaultdict(collections.Counter)
for f in files:
    if f in DEFINITIONS:
        continue
    try:
        text = open(f, encoding='utf-8', errors='replace').read()
    except OSError:
        continue
    text = re.sub(r'/\*.*?\*/', '', text, flags=re.S)
    for line in text.splitlines():
        s = strip(line)
        for kind, rx in KINDS:
            if rx.search(s):
                table[subsystem(f)][kind] += 1

names = [k for k, _ in KINDS]
rows = sorted(table.items(), key=lambda kv: (-sum(kv[1][k] for k in RAISES), kv[0]))
total = collections.Counter()
for _, c in rows:
    total.update(c)
md = '--md' in sys.argv
if md:
    print('| subsystem | raises | ' + ' | '.join(names) + ' |')
    print('|---|---|' + '---|' * len(names))
for sub, c in rows + [('TOTAL', total)]:
    raises = sum(c[k] for k in RAISES)
    if md:
        print(f'| {sub} | {raises} | ' + ' | '.join(str(c[k]) for k in names) + ' |')
    else:
        print(f'{sub:40} {raises:5} ' + ' '.join(f'{k}={c[k]}' for k in names))
