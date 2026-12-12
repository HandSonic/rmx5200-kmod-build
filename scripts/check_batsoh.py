"""Check batsoh.ko imports against the DDK and the device ABI reference."""
import json
import sys
from pathlib import Path

from elftools.elf.elffile import ELFFile
from verify_ko import versions

out = Path(sys.argv[1])
ko = out / "batsoh.ko"
symbols = {r[1]: int(r[0], 16) for r in
           (line.split() for line in (out / "Module.symvers").read_text().splitlines()) if r}
expected = {k: int(v, 16) for k, v in json.loads(Path(sys.argv[2]).read_text()).items()}
with ko.open("rb") as stream:
    elf = ELFFile(stream)
    if elf.header.e_machine != "EM_AARCH64":
        raise SystemExit("Expected arm64")
    imports = {s.name for s in elf.get_section_by_name(".symtab").iter_symbols()
               if s.name and s.entry.st_shndx == "SHN_UNDEF" and s.entry.st_info.bind != "STB_WEAK"}
imports.add("module_layout")
actual = versions(ko)
errors = []
for name in sorted(imports):
    if name not in actual or actual[name] != symbols.get(name):
        errors.append(f"{name}: missing or inconsistent DDK version")
    if name in expected and symbols.get(name) != expected[name]:
        errors.append(f"{name}: device and DDK disagree")
if errors:
    raise SystemExit("\n".join(errors))
print(f"PASS: {len(imports)} imports, {len(imports & expected.keys())} device checks")
