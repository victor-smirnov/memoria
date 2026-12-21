# An entry not stamped yet and one stale: K4; stamping both; then clean.
check
stamp versioned-kv
stamp map-insert demo.map.insert
check
show versioned-kv
who demo.map.find
who src/map.hpp:9
# A path from the current directory form (M-R10: matched nothing).
who ./src/map.hpp:9
who src/map.hpp:15
who src/map.hpp:17
anchors demo.map
# Refusals: an anchor the entry does not name, a bad id, an existing entry.
stamp versioned-kv demo.map.insert
new Bad_Id
new versioned-kv
# A new entry's skeleton: check lists its TODOs.
new fresh-problem
check
