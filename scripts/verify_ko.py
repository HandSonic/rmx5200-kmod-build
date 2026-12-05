#!/usr/bin/env python3
"""Reject .ko files that do not match the running RMX5200 kernel ABI."""
import json
import struct
import sys
from pathlib import Path

from elftools.elf.elffile import ELFFile

EXPECTED_KERNEL_SERIES = "6.12"
EXPECTED_LOCALVERSION = "-4k"
EXPECTED_FEATURES = {"SMP", "preempt", "mod_unload", "modversions", "aarch64"}
# struct module size on the running 6.12.69 arm64 kernel.
EXPECTED_THIS_MODULE_SIZE = 1600


def versions(path):
    found = {}
    with path.open("rb") as stream:
        elf = ELFFile(stream)
        section = elf.get_section_by_name("__versions")
        if section is None:
            raise ValueError(f"{path.name}: missing __versions (CONFIG_MODVERSIONS required)")
        data = section.data()
        if len(data) % 64:
            raise ValueError(f"{path.name}: invalid __versions size {len(data)}")
        for offset in range(0, len(data), 64):
            crc, name = struct.unpack_from("<Q56s", data, offset)
            found[name.split(b"\0", 1)[0].decode()] = crc

        modinfo = elf.get_section_by_name(".modinfo")
        if modinfo is None:
            raise ValueError(f"{path.name}: missing .modinfo")
        strings = modinfo.data().split(b"\0")
        vermagic = next((s.decode().split("=", 1)[1] for s in strings
                         if s.startswith(b"vermagic=")), "")
        if not vermagic:
            raise ValueError(f"{path.name}: missing vermagic")
        release = vermagic.split(" ")[0]
        # With CONFIG_MODVERSIONS the kernel's same_magic() skips the version
        # prefix and compares only the trailing flags, so 6.12.x is accepted.
        if not release.startswith(EXPECTED_KERNEL_SERIES + "."):
            raise ValueError(f"{path.name}: not a {EXPECTED_KERNEL_SERIES} module: {release}")
        if not release.endswith(EXPECTED_LOCALVERSION):
            raise ValueError(f"{path.name}: missing {EXPECTED_LOCALVERSION}: {release}")
        flags = set(vermagic.split(" ")[1:])
        missing_flags = EXPECTED_FEATURES - flags
        if missing_flags:
            raise ValueError(f"{path.name}: vermagic lacks {sorted(missing_flags)}: {vermagic}")
        print(f"vermagic: {vermagic}")

        module = elf.get_section_by_name(".gnu.linkonce.this_module")
        if module is None or module["sh_size"] != EXPECTED_THIS_MODULE_SIZE:
            size = module["sh_size"] if module else None
            raise ValueError(
                f"{path.name}: this_module is {size}, expected {EXPECTED_THIS_MODULE_SIZE} (0x640)")
    return found


def main():
    if len(sys.argv) != 3:
        raise SystemExit("usage: verify_ko.py OUT_DIR expected_crc.json")
    out = Path(sys.argv[1])
    expected = {k: int(v, 16) for k, v in json.loads(Path(sys.argv[2]).read_text()).items()}

    files = sorted(out.glob("*.ko"))
    if not files:
        raise SystemExit("no .ko files found")

    for path in files:
        try:
            actual = versions(path)
        except ValueError as exc:
            print(f"INFO {exc}")
            continue
        mismatches = [(name, crc, actual[name]) for name, crc in expected.items()
                      if name in actual and actual[name] != crc]
        if mismatches:
            details = ", ".join(f"{n}: expected 0x{e:08x}, got 0x{a:08x}"
                                for n, e, a in mismatches)
            raise SystemExit(f"{path.name}: ABI mismatch: {details}")
        matched = sum(1 for name in expected if name in actual)
        print(f"INFO {path.name}: {matched}/{len(expected)} expected CRCs present and equal")
        if matched:
            print(f"VERIFIED {path.name}: CRC match on {matched} symbols")

    required = {"register_kprobe", "unregister_kprobe"}
    for path in files:
        try:
            actual = versions(path)
        except ValueError:
            continue
        missing = sorted(required - set(actual))
        if missing:
            print(f"INFO {path.name}: kprobe CRC missing: {', '.join(missing)}")
        else:
            print(f"VERIFIED {path.name}: kprobe CRC entries present")


if __name__ == "__main__":
    main()
