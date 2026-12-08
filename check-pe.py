#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Gianluigi Tiesi <sherpya@gmail.com>
# SPDX-License-Identifier: MIT

"""Check the x86 NT 4 loader contract against the supplied NT 4 export tables."""
import argparse
from pathlib import Path

import pefile

from version import resolve_version


def check_version(pe, path, expected, driver):
    label, numbers = expected
    fixed = getattr(pe, "VS_FIXEDFILEINFO", [])
    if len(fixed) != 1:
        raise ValueError(f"{path}: missing or ambiguous VERSIONINFO")
    info = fixed[0]
    ms = numbers[0] << 16 | numbers[1]
    ls = numbers[2] << 16 | numbers[3]
    if (info.FileVersionMS, info.FileVersionLS, info.ProductVersionMS, info.ProductVersionLS) != (ms, ls, ms, ls):
        raise ValueError(f"{path}: incorrect fixed file or product version")
    if info.FileType != (3 if driver else 1):
        raise ValueError(f"{path}: incorrect version resource file type")
    numeric = ".".join(map(str, numbers))
    for block in pe.FileInfo:
        for item in block:
            for table in getattr(item, "StringTable", []):
                if (table.entries.get(b"FileVersion"), table.entries.get(b"ProductVersion")) == (
                    numeric.encode("ascii"), label.encode("ascii")
                ):
                    print(f"{path.name}: {label} ({numeric})")
                    return
    raise ValueError(f"{path}: missing or incorrect FileVersion or ProductVersion strings")


def check(path, reference, gui=False, expected=None):
    with pefile.PE(str(path)) as pe:
        driver = path.suffix.lower() == ".sys"
        if expected is not None:
            check_version(pe, path, expected, driver)
        opt = pe.OPTIONAL_HEADER
        if (pe.FILE_HEADER.Machine, opt.Magic, opt.Subsystem) != (0x14C, 0x10B, 1 if driver else (2 if gui else 3)):
            raise ValueError(f"{path}: unexpected machine, format or subsystem")
        if (opt.MajorSubsystemVersion, opt.MinorSubsystemVersion) != (4, 0):
            raise ValueError(f"{path}: unexpected subsystem version")
        if not opt.AddressOfEntryPoint or (driver and not getattr(pe, "DIRECTORY_ENTRY_BASERELOC", [])):
            raise ValueError(f"{path}: missing entry point or driver relocations")
        if getattr(pe, "DIRECTORY_ENTRY_DELAY_IMPORT", []):
            raise ValueError(f"{path}: unexpected delay imports")
        imports = getattr(pe, "DIRECTORY_ENTRY_IMPORT", [])
        if not imports:
            raise ValueError(f"{path}: missing import directory")
        for group in imports:
            dll = group.dll.decode("ascii").lower()
            baseline = reference / ("r0" if driver else "") / (dll + ".exports")
            exports = set(baseline.read_text().splitlines())
            for symbol in group.imports:
                if not symbol.name or symbol.name.decode("ascii") not in exports:
                    raise ValueError(f"{path}: missing NT 4 export {dll}!{symbol.name or symbol.ordinal}")
            print(f"{path.name}: {dll}, {len(group.imports)} verified imports")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check-version", action="store_true", help="verify the release version resource")
    parser.add_argument("--gui", action="store_true", help="check the graphical installer")
    parser.add_argument(
        "reference", type=Path, help="NT 4 export tables (bundled in vendor/virtualbox/tools/win.x86/exports/nt4)"
    )
    parser.add_argument("binaries", type=Path, nargs="+")
    args = parser.parse_args()
    expected = resolve_version() if args.check_version else None
    for binary in args.binaries:
        check(binary, args.reference, args.gui, expected)
