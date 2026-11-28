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

Memoria is written in C++23 and builds with Clang 21 and libstdc++. All dependencies come from Ubuntu packages; the list is in [docker/ubuntu-packages.txt](docker/ubuntu-packages.txt):

```
sudo apt install $(cat docker/ubuntu-packages.txt)
```

Memoria takes Writ/C++ from a Logos build (see [cmake/LogosWrit.cmake](cmake/LogosWrit.cmake)): pass `-DLogosWrit_DIR=<logos-build>`, or put `logosc` on `PATH`.

Configure, build and test with the CMake presets:

```
cmake --preset dev -DLogosWrit_DIR=<logos-build>
cmake --build --preset dev
ctest --preset dev
```

| Preset | Flags | Use |
|---|---|---|
| `dev` | `-O2 -g`, assertions on | everyday work and tests |
| `release` | `-O3`, `NDEBUG` | benchmarks, packaging |
| `asan`, `tsan` | `-O2 -g` with sanitizers | memory and thread checks |
| `debug` | `-O0 -g` | stepping in a debugger only; the tests are too slow at `-O0` |

The build directory is `build/<preset>`. The Memoria Build Tool (MBT), which generates container sources with libclang, is built automatically during configuration.

[docker/](docker/) has a development image with the same packages: `docker/build-image.sh` builds it, and `docker/shell.sh` starts a shell in it with the source tree mounted at `/memoria`.

# Datascope

`datascope` (built at `build/dev/tools/datascope/datascope`) runs SQL over introspection relations and is also an MCP server for AI agents; the repository's `.mcp.json` starts it for Claude Code. Usage is in [tools/datascope/README.md](tools/datascope/README.md), the design in [docs/datascope-design.md](docs/datascope-design.md).

# IDE Instructions

See [QT Creator](https://memoria-framework.dev/docs/overview/qt_creator_instructions/) configuration instructions.
