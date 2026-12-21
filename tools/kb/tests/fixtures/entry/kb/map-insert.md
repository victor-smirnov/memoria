```writ
{
  id: "map-insert",
  title: "Inserting into the map",
  status: "planned",
  reviewed: "2025-12-01",
  problem: "Insert keys one by one.",
  use_when: ["keys arrive one at a time"],
  avoid_when: [{ if: "keys arrive sorted in bulk", instead: "a bulk load", because: "it fills leaves once" }],
  anchors: {
    "demo.map.insert": "0000000000000000"
  },
  stamped_at: "1234567",
  related: ["versioned-kv"]
}
```

# Inserting into the map
