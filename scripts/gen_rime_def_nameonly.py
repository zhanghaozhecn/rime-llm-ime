#!/usr/bin/env python3
"""rime_exports.txt (dumpbin /exports) -> rime.def (EXPORTS, name-only).

Why name-only (2026-12-01): gen_rime_def.py emits `name @ordinal`, and
`lib /def:` on that form makes the client import by ORDINAL (objdump shows
Member-Name <none>).  rime.dll's export ordinals are NOT stable across
rebuilds (new __declspec(dllexport) symbols shift every later ordinal), so an
ordinal-bound client calls the wrong function after any rime.dll rebuild --
WeaselServer crashed at startup by calling luaopen_table (#741) in place of
rime_get_api.  Plain names -> import-by-name -> immune to ordinal shifts and
compatible with the official rime.lib.
"""
import re
import sys

src, dst = sys.argv[1], sys.argv[2]
lines = open(src, encoding="utf-8", errors="replace").read().splitlines()
names = []
for l in lines:
    # dumpbin 行：ordinal(十进制) hint(十六进制) RVA(十六进制) name[ = demangled]
    m = re.match(r"\s*(\d+)\s+([0-9A-Fa-f]+)\s+([0-9A-Fa-f]+)\s+(\S+)", l)
    if m:
        names.append((int(m.group(1)), m.group(4)))
names.sort()
with open(dst, "w", encoding="ascii", newline="\n") as f:
    f.write("LIBRARY rime\nEXPORTS\n")
    for _, n in names:
        f.write("    %s\n" % n)
print("exports:", len(names))
sys.exit(0 if names else 1)
