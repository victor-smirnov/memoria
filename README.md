# Overview
Memoria is an advanced data engineering Framework written in modern C++. It consists from the following parts:

*Memoria is still in development and is not meant to be used in practice. Functionality declared below may be incomplete, experimental or currently missing. All processes are optimized for development, not for production.*

![Architecture](https://raw.githubusercontent.com/victor-smirnov/memoria/refs/heads/master/docs/architecture.svg)

1. **Hermes** - arbitrarily structured object graphs allocated in relocatable contiguous memory segments, suitable for memory mapping and inter-process communication, with focus on data storage purposes. Hermes objects and containers are string-externalizable and may look like "Json with types". GRPC-style services and related tooling (IDL) is provided (HRPC).
2. Extensible and customizable set of **Data Containers**, internally based on B+Trees crafted from reusable building blocks by the metaprogramming framework. The spectrum of possible containers is from plain dynamic arrays and sets, via row-wise/column-wise tables, multitude of graphs, to compressed spatial indexes and beyond. Everything that maps well to B+Trees can be a first-class citizen of data containers framework. Containers and Hermes data objects are deeply integrated with each other.
3. Pluggable **Storage Engines** based on Copy-on-Write principles. Storage is completely separated from containers via simple but efficient contracts. Out of the box, OLTP-optimized and HTAP-optimized storage, as well as In-Memory storage options, are provided, supporting advanced features like serializable transactions and Git-like branching.
4. **DSL execution engine (DSL Engine)**. Lightweight embeddable VM with Hermes-backed code model (classes, byte-code, resources) natively supporting Hermes data types. Direct Interpreter and AOT compilation to optimized C++.
5. **Runtime Environments**. Single thread per CPU core, non-migrating fibers, high-performance IO on top of io-uring and hardware accelerators.
6. **Development Automation** tools. Clang-based build tools to extract metadata directly from C++ sources and generate boilerplate code.

The purpose of the project is to integrate all the aspects and components described above into a single vertical framework, starting from *bare silicon* up to networking and human-level interfaces. The framework may eventually grow up into a fully-featured metaprogramming platform.

Memoria does recognize and welcome generative AI, but without hype and fanaticism. The project will be actively exploring AI technics for code and data structure generation, as well as *turning itself into a dataset* for generative AI training. So future users may not even know that they are using algorithms, data structures programming patterns, idioms and philosophy originated in the Memoria Framework.

# OS & Platforms

Memoria supports only *Linux*. The reference environment is the latest Ubuntu LTS (currently 26.04).

# Build and Run

Memoria is written in C++23 and is built as C++26 with GCC 16.2 and its libstdc++. The other dependencies come from Ubuntu packages; the list is in [docker/ubuntu-packages.txt](docker/ubuntu-packages.txt):

```
sudo apt install $(cat docker/ubuntu-packages.txt)
```

## Toolchain

The presets build with GCC 16.2 from `~/opt/gcc-16.2` (the cache variable `MEMORIA_GCC_ROOT`; override it with `-DMEMORIA_GCC_ROOT=<prefix>`), with `-std=c++26 -freflection` (C++26 static reflection, `MEMORIA_REFLECTION`). The Ubuntu `g++-16` package is a snapshot that rejects some valid reflection code, so GCC 16.2 is built from source into that prefix. Configure stops with a message naming the missing file if the prefix has no `bin/gcc`, `bin/g++` or `lib64/libstdc++.so.6`.

Every executable and shared library gets an rpath (RUNPATH) to `$MEMORIA_GCC_ROOT/lib64`, so at run time it loads GCC 16.2's `libstdc++.so.6` and sanitizer runtimes, not the older system ones, from ctest, a shell or a debugger alike, without `LD_LIBRARY_PATH`. Libraries built by the system compilers (Writ/C++ from Logos, Boost, ICU, fmt) need only symbols that the newer libstdc++ also exports, so one process has one libstdc++.

MBT, the host tool that writes the container instantiation files, is built by the same GCC with `-freflection`: it reads the container registry (`containers-api/include/memoria/generator/registry.hpp`) by reflection. `mbt --explain <file>` (the binary is `build/<preset>/mbt-explicit/mbt`) prints how an instance came about. Profiles are switched off with `-DMEMORIA_DISABLED_PROFILES=<names>`.

Memoria takes Writ/C++ from a Logos build (see [cmake/LogosWrit.cmake](cmake/LogosWrit.cmake)): pass `-DLogosWrit_DIR=<logos-build>`, or put `logosc` on `PATH`. A Writ library built by clang links as is.

## Presets

Configure, build and test with the CMake presets:

```
cmake --preset dev -DLogosWrit_DIR=<logos-build>
cmake --build --preset dev
ctest --preset dev
```

| Preset | Compiler | Flags | Use |
|---|---|---|---|
| `dev` | GCC 16.2 | `-O2 -g`, assertions on, C++26 with reflection | everyday work and tests |
| `release` | GCC 16.2 | `-O3`, `NDEBUG` | benchmarks, packaging |
| `asan`, `tsan` | GCC 16.2 | `-O2 -g` with sanitizers (`asan` adds UBSan) | memory and thread checks |
| `debug` | GCC 16.2 | `-O0 -g` | stepping in a debugger only; the tests are too slow at `-O0` |

The build directory is `build/<preset>`. MBT is built automatically during configuration.

The ctest label `golden` compares the build with snapshots of type hashes, node layouts and MBT outputs ([tests/golden](tests/golden/README.md)).

[docker/](docker/) has a development image with the same packages: `docker/build-image.sh` builds it, and `docker/shell.sh` starts a shell in it with the source tree mounted at `/memoria`. The image does not have GCC 16.2 yet.

# Datascope

`datascope` (built at `build/dev/tools/datascope/datascope`) runs SQL over introspection relations and is also an MCP server for AI agents; the repository's `.mcp.json` starts it for Claude Code. Usage is in [tools/datascope/README.md](tools/datascope/README.md), the design in [docs/datascope-design.md](docs/datascope-design.md).

# IDE Instructions

See [QT Creator](https://memoria-framework.dev/docs/overview/qt_creator_instructions/) configuration instructions.
