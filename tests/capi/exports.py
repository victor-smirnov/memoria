# libmsql.so exports the C API only (docs/sql-capi-design.md, F-a: the version
# script msql.map): every defined dynamic symbol a program can bind to (GLOBAL,
# WEAK, UNIQUE) is msql_*. LOCAL entries of .dynsym are not exports.
#
#   exports.py LIBMSQL

import subprocess
import sys

out = subprocess.run(["readelf", "-W", "--dyn-syms", sys.argv[1]], capture_output=True, text=True, check=True).stdout
exported, stray = [], []
for line in out.splitlines():
    f = line.split()
    if len(f) < 8 or not f[0].endswith(":") or f[6] == "UND" or f[4] not in ("GLOBAL", "WEAK", "UNIQUE"):
        continue
    name = f[7].split("@")[0]
    (exported if name.startswith("msql_") else stray).append(name)
if stray or not exported:
    sys.stderr.write("libmsql.so exports beyond msql_*: %s (msql_*: %d)\n" % (stray[:20], len(exported)))
    sys.exit(1)
print("ok: %d msql_* exports" % len(exported))
