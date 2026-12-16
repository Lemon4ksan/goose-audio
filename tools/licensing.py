# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Lemon4ksan

"""Automated Apache-2.0 SPDX license header checker and fixer for goose-audio."""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
from pathlib import Path

COMMENT_STYLES: dict[str, str] = {
    ".goose": "//",
    ".c": "//",
    ".cpp": "//",
    ".h": "//",
    ".hpp": "//",
    ".build": "//",
    ".py": "#",
    ".sh": "#",
    ".ps1": "#",
    ".bat": "::",
    ".cmd": "::",
}

HEADER_LINES = [
    "SPDX-License-Identifier: Apache-2.0",
    "Copyright (c) 2026 Lemon4ksan",
]

IGNORED_DIRS = {
    ".git",
    ".agents",
    "vendor",
    "scratch",
    "bin",
    "build",
    "web",
    ".gemini",
    ".superpowers",
    ".lit",
    "__pycache__",
}


def get_files(repo_root: Path) -> list[Path]:
    try:
        out = subprocess.check_output(
            ["git", "ls-files"],
            cwd=str(repo_root),
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        tracked = [repo_root / line.strip() for line in out.splitlines() if line.strip()]
        if tracked:
            return [
                p
                for p in tracked
                if p.is_file() and not any(part in IGNORED_DIRS for part in p.relative_to(repo_root).parts)
            ]
    except (subprocess.SubprocessError, OSError):
        tracked = []
    res: list[Path] = []
    for root, dirs, filenames in os.walk(repo_root):
        dirs[:] = [d for d in dirs if d not in IGNORED_DIRS]
        for fn in filenames:
            res.append(Path(root) / fn)
    return res


def has_header(text: str, prefix: str) -> bool:
    head = "\n".join(text.splitlines()[:8])
    return all(f"{prefix} {line}" in head for line in HEADER_LINES)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--check", action="store_true")
    ap.add_argument("--fix", action="store_true")
    args = ap.parse_args()

    repo_root = Path(__file__).resolve().parent.parent
    missing: list[Path] = []
    for path in get_files(repo_root):
        prefix = COMMENT_STYLES.get(path.suffix.lower())
        if not prefix:
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        if not has_header(text, prefix):
            missing.append(path)
            if args.fix:
                nl = "\r\n" if "\r\n" in text else "\n"
                hdr = nl.join(f"{prefix} {line}" for line in HEADER_LINES) + nl + nl
                if text.startswith("#!"):
                    first, rest = text.split("\n", 1)
                    path.write_text(first + "\n\n" + hdr + rest.lstrip("\r\n"), encoding="utf-8")
                else:
                    path.write_text(hdr + text, encoding="utf-8")

    if missing and not args.fix:
        for p in missing:
            print(f"MISSING SPDX HEADER: {p.relative_to(repo_root)}")
        return 1
    if missing and args.fix:
        print(f"Fixed SPDX headers in {len(missing)} file(s).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
