#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Gianluigi Tiesi <sherpya@gmail.com>
# SPDX-License-Identifier: MIT

"""Pack the VirtualBox sources used by the NT4SF drivers with their notices."""

import argparse
import shlex
import tempfile
from pathlib import Path
from zipfile import ZIP_DEFLATED, ZipFile


def pack(root, output, depfiles):
    root = root.resolve()
    sources = {Path("COPYING"), Path("COPYING.CDDL")}
    for depfile in depfiles:
        # GCC -MMD -MP writes one object rule, then empty rules for its headers.
        rule = depfile.read_text().replace("\\\n", " ").splitlines()[0]
        _, prerequisites = rule.split(":", 1)
        for name in shlex.split(prerequisites):
            source = Path(name).resolve()
            if root / "include" in source.parents or root / "src" in source.parents:
                sources.add(source.relative_to(root))

    client = Path("src/VBox/Additions/common/VBoxGuest/lib/VBoxGuestR0LibSharedFolders.c")
    if client not in sources or Path("include/iprt/time.h") not in sources:
        raise ValueError("Incomplete VirtualBox compiler dependencies")

    with tempfile.TemporaryDirectory(dir=output.parent) as directory:
        archive = Path(directory) / output.name
        with ZipFile(archive, "w", compression=ZIP_DEFLATED) as bundle:
            for name in sorted(sources):
                bundle.write(root / name, Path("virtualbox") / name)
            for name in ("LICENSE", "NOTICE.txt"):
                bundle.write(name)
        archive.replace(output)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("vbox_source", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("depfiles", nargs="+", type=Path)
    args = parser.parse_args()
    pack(args.vbox_source, args.output, args.depfiles)
