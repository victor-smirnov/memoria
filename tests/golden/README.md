# Golden snapshots

What Memoria's metaprogramming produces today, kept as text so that the rework in
[docs/metaprogramming-design.md](../../docs/metaprogramming-design.md) can be checked
against it. Two ctest tests (label `golden`) compare the build with these files:

| Test | Files | What |
|---|---|---|
| `golden.types` | `typehash.txt` | every `TypeHash` value: scalars, datatypes, ID types, profiles, and per container and profile the container, metadata, node base and block (node) hashes; then the registry that `ctr_init` fills, per profile: each container's hash, signature and block hashes |
| | `ctrtf.txt` | per container and profile: the six `CtrTF` structures (`BranchStreamsStructList`, `LeafStreamsStructList`, `IteratorBranchNodeEntry`, `LeafRangeOffsetList`, `LeafRangeList`, `BranchNodeEntry`) as type names, `sizeof` of the block header, node base, metadata, nodes, and each packed struct of the branch and leaf streams |
| | `profiles.txt` | every profile and API profile description as the queries see it (`memoria::profiles::describe_registry()`): each slot's path, kind, whether it is derived, and its value; type names are GCC's `display_string_of` |
| | `layouts.txt` | the same structures field by field: every base and non-static data member (private ones too) with its offset and size, recursively; a type printed before is marked `(above)` |
| | `describe.txt` | what the container factory made of every container and profile (`bt::describe`, prototypes/bt/factory/assembly.hpp): the spec, the layout table, the node types, the read and write parts with where each came from and why it was selected, the interface adaptors; with reflection only |
| | `rides.txt` | the standard rides of `bt/rides/standard.hpp` on Map, Sequence, AllocationMap and Multimap for CowLiteProfile (`bt::rides::describe`): each description and its lowering per node level, which struct, which column, which primitive; with reflection only |
| `golden.mbt` | `mbt/outputs.txt` | every file of an MBT run with its text: the 52 instantiation files and `generated/instances.cmake`, the list CMake includes |
| | `mbt/explain.txt` | `mbt --explain` of a core instance and of an instance a profile's rule makes |

The first line of each file says which compiler produced it. Comment lines (`#`) are not
compared.

Type names are `typeid` names demangled by libstdc++, with `memoria::` removed. GCC and
clang mangle by the same ABI, so `typehash.txt` and `ctrtf.txt` do not depend on the
compiler. `layouts.txt` and `describe.txt` come from C++26 reflection (`std::meta::offset_of` over private
members), which the build always has (GCC 16). In MBT's outputs
absolute output paths become `@BUILD@`. Until step 4 of the design the files were MBT's
libclang outputs, hashed after removing `class`, `struct` and `union` and the space before
`>`; step 4 compared the new outputs with them that way and recorded what changed (the
design's "Step 4: done").

`golden_dump` also fails when the containers and blocks registered at run time differ from
its instance list (`golden_dump.hpp`), which must follow the container registry
(`containers-api/include/memoria/generator/registry.hpp` and the profiles' service-container
rules).

An intended change is recorded with

```
cmake --build --preset dev --target golden-update
```

and the diff of these files goes into the same commit.
