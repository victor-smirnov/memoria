```writ
{
  id: "brokn",
  title: "TODO: the title",
  status: "done",
  reviewed: "yesterday",
  colour: "red",
  use_when: [],
  avoid_when: [],
  alternatives: [{ name: "LMDB", try_first_if: "always", fails_when: "never", cost: "low" }],
  anchors: {
    "demo.map.fnd": "0123456789abcdef",
    "demo.lone.thing": ""
  },
  docs: ["docs/none.md", "docs/guide.md#Nope", "docs/guide.md#Guide"],
  examples: ["src/a.cpp", "kb/examples/broken/none.cpp"],
  evidence: [
    { name: "e1", value: 1 },
    { name: "e1", value: 2, anchors: ["demo.map.gone"] }
  ],
  related: ["ghost"]
}
```

Cites [ev:e1] and [ev:nope].
