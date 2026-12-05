```writ
// The header may carry comments.
{
  id: "versioned-kv",
  title: "An ordered map with snapshots and branches",
  status: "works",
  reviewed: "2025-12-01",

  problem: "Keep an ordered map whose every committed state stays readable.",
  forces: ["reads of old states", "branches"],

  use_when: ["history and branches are part of the data model"],
  avoid_when: [
    { if: "history is only for audit", instead: "an append-only log", because: "a log costs one write" }
  ],
  alternatives: [
    { name: "LMDB", try_first_if: "one current state is enough", fails_when: "old states must stay readable" }
  ],

  anchors: {
    "demo.map.find": "",      // not stamped yet
    "demo.guide.branches": ""
  },
  docs: ["docs/guide.md#Branches"],
  examples: ["kb/examples/versioned-kv/main.cpp"],
  evidence: [
    { name: "find", probe: "map-find", metric: "instructions", value: 2026, unit: "instr/find",
      measured: "2025-12-01", anchors: ["demo.map.find"] }
  ],
  related: ["map-insert"]
}
```

# An ordered map with snapshots and branches

A find costs [ev:find].
