"""Create a Kbuild import table from the pinned release's public KMI.

The reference DDK supplies export types and namespaces only. Its symbol
versions belong to a different release and must not be used for this build.
"""
import hashlib
import re
import runpy
import sys
from pathlib import Path

stg, ref, dest = map(Path, sys.argv[1:])
data = stg.read_bytes()
if hashlib.sha256(data).hexdigest() != "34a7d252c3b7e636464b48312fa636eb757a7ad6b16c241e22ca6da70fbdfdf9":
    raise SystemExit("Unexpected release KMI digest")

symbols = {}
for block in re.findall(r"^elf_symbol \{([^{}]*)^\}", data.decode(), re.M):
    sym = re.search(r'^  name: "([^"]+)"$', block, re.M)
    crc = re.search(r"^  crc: (0x[\da-f]+)$", block, re.M)
    if sym and crc:
        key = sym.group(1)
        if key in symbols and symbols[key] != crc.group(1):
            raise SystemExit(f"Ambiguous KMI symbol: {key}")
        symbols[key] = crc.group(1)
if len(symbols) < 10000:
    raise SystemExit(f"Incomplete KMI table: {len(symbols)} symbols")

# Use the same arm64 list function and .ko suffix removal as common/BUILD.bazel.
source = stg.parents[2]
modules = runpy.run_path(str(source / "modules.bzl"))
protected = modules["get_gki_protected_modules_list"]("arm64")
if not protected or not all(m.endswith(".ko") for m in protected):
    raise SystemExit("Invalid protected modules list")
(source / "protected_module_names_list").write_text("".join(m[:-3] + "\n" for m in protected))
(source / "abi_symbollist.raw").write_text("".join(name + "\n" for name in sorted(symbols)))

with dest.open("w") as out:
    for line in ref.read_text().splitlines():
        fields = line.split("\t")
        if len(fields) != 5 or fields[2] != "vmlinux":
            continue
        name, export, namespace = fields[1], fields[3], fields[4]
        if name in symbols:
            print(symbols[name], name, "vmlinux", export, namespace, file=out, sep="\t")
print(f"Read {len(symbols)} CRCs from {stg}")
