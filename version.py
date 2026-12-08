#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Gianluigi Tiesi <sherpya@gmail.com>
# SPDX-License-Identifier: MIT

"""Resolve the release label and its four Windows version components."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


def windows_version(label):
    legacy = re.fullmatch(r"r([0-9]+)([a-z]?)", label)
    if legacy:
        suffix = legacy[2]
        revision = ord(suffix) - ord("a") + 1 if suffix else 0
        parts = [0, 0, int(legacy[1]), revision]
    else:
        match = re.fullmatch(r"[vr]?([0-9]+(?:\.[0-9]+){0,3})(?:[-+][A-Za-z0-9.+_-]+)?", label)
        if not match:
            return None
        parts = [int(x) for x in match[1].split(".")]
        parts += [0] * (4 - len(parts))
    if max(parts) > 65535:
        raise ValueError(f"{label}: Windows version components must fit in 16 bits")
    return tuple(parts)


def resolve_version():
    root = Path(__file__).resolve().parent
    fallback = (root / "VERSION").read_text().strip()
    label = os.environ.get("NT4SF_TAG")
    if not label and (root / ".git").exists():
        try:
            label = subprocess.check_output(
                ["git", "describe", "--tags", "--exact-match", "HEAD"],
                cwd=root, stderr=subprocess.DEVNULL, text=True,
            ).strip()
        except (FileNotFoundError, subprocess.CalledProcessError):
            label = None
    label = label or fallback
    # Keep version strings safe in both the C resource and the ANSI NSIS script.
    label = re.sub(r"[^A-Za-z0-9._+/-]", "-", label)
    candidate = label.rsplit("/", 1)[-1]
    numbers = windows_version(candidate)
    if numbers is None:
        if re.match(r"[vr]?[0-9]", candidate):
            raise ValueError(f"{label}: expected up to four numeric components and an optional - or + suffix")
        numbers = windows_version(fallback)
        if numbers is None:
            raise ValueError("VERSION must contain a numeric release or a legacy r-number")
    return label, numbers


def write_header(path):
    label, numbers = resolve_version()
    quad = ".".join(map(str, numbers))
    content = (f'#define NT4SF_RELEASE "{label}"\n'
               f'#define NT4SF_FILE_VERSION "{quad}"\n'
               f'#define NT4SF_VERSION_WORDS {",".join(map(str, numbers))}\n')
    if path.exists() and path.read_text() == content:
        return
    with tempfile.NamedTemporaryFile("w", dir=path.parent, delete=False) as temp:
        temp.write(content)
    Path(temp.name).replace(path)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("header", type=Path)
    try:
        write_header(parser.parse_args().header)
    except ValueError as exc:
        parser.exit(1, f"version: {exc}\n")
