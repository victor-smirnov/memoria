# A document read in place is read-only

Status: accepted 2026-12-10, option 1; done 2026-12-11: Logos 0.191.0 implements it
(`LOGOS_WRIT_BORROWED_READ_ONLY`), Memoria detects it (below); the test M-R16 runs.
Review item M-R16.

## The problem

`writ_find()` on a `Map<K, WritDoc>` returns a `logos::writ::WritCtr` made by
`WritCtr::over_bytes()` over the leaf's memory (`WritRead::IN_PLACE`, no copy). Logos documents
`over_bytes` as "borrowed read-only bytes", and growth appends chunks without writing into
them. Nothing enforces it, though:

- `WritCtr::set_root()` writes the header word in the borrowed image.
- `Object` only reads, but a `View` made from an `AnyVal` of the document (`MapView`,
  `ArrayView`, a `const_cast` inside) writes: `put()`, `set()`, `remove()`,
  `set_schema_type_code()`, and the containers' own setters (`ObjectMap::put`,
  `ObjectArray::set`, `TinyObjectMap::put` / `remove`).

So a caller that edits a document it found edits a store block:

- a committed block shared by copy-on-write, so other snapshots see the change;
- the block's Merkle seal is then wrong, and its next load fails S3;
- a store that maps its blocks read-only faults.

## Options

1. **Logos refuses writes to a borrowed chunk** (recommended). `MemHolder::over_bytes` marks
   the chunk read-only:
   - a mutator of an object in it fails (`expected` error), or terminates for the `void` ones
     (`set`, `set_root`, `remove`).

   Copying the document out on the first mutation does not work: Writ objects never move, and
   the `Object`s already handed out would still point into the borrowed bytes.

   The mark is already there: `Arena::over_bytes` makes a chunk with `Chunk::keep` set, and
   only a borrowed chunk has it. A mutator checks that its object's address is outside a
   borrowed chunk's `[data, data + capacity)`:
   - a `View` knows the holder;
   - `ObjectMap::put` gets the `Arena&`;
   - `WritCtr::set_root` knows the header.

   `Arena::seal()` does not help: it stops allocation, not writes in place. Memoria then needs
   no change, except tests. The cost is one compare per mutation, none on reads.
2. **A read-only object type in Logos** (an `ObjectView` with Object's readers only), and
   `WritCtr::root_view()`. `writ_find()` returns a read-only handle when it reads in place.
   This is an API split that every reader of a found document sees.
3. **Memoria copies.** `writ_find()` always returns a copy. In-place reading stays available
   only as `writ_image_root()` (an `AnyVal`, read by the SQL tables), still mutable through
   an `Object` made from it. This is safe for `writ_find` callers. Measured: a Map's document
   read costs a copy of up to a leaf.
4. **A Memoria wrapper** with Object's read API, around 60 methods mirrored. It would
   duplicate Logos, and every Logos addition would need mirroring. Rejected.

## Decision

Option 1, in Logos: it is where the borrowed bytes are made, and it keeps reads free. Logos
plans:

- `bool Arena::is_borrowed(const void*) const noexcept`;
- the `expected` mutators fail with `ErrCode::read_only`;
- `set` and `set_root` terminate on a borrowed object;
- the feature macro `LOGOS_WRIT_BORROWED_READ_ONLY` in `logos/writ/config.hpp`.

Memoria builds with every Logos from its minimum (cmake/LogosWrit.cmake), not with one
version only. `memoria::writ_borrowed_read_only` is true when the macro is defined, and:

- the test "M-R16: a document read in place refuses writes" runs only then (it is skipped
  before);
- with an older Logos a document found in place is read-only by convention: writ_find's
  comment and the kb entry (structured-documents) say not to modify it, and to copy it
  (`writ_load_image(writ_image_bytes(...))`) to edit it.

The minimum is not raised for this.
