# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Lemon4ksan

"""Generate and validate docs/internals.md from source logbook annotations."""

from __future__ import annotations

import argparse
import os
import re
import sys
import textwrap
from collections.abc import Sequence
from dataclasses import dataclass
from pathlib import Path

SOURCE_EXTS = frozenset({".goose", ".c", ".h"})

DEFAULT_EXCLUDES = frozenset(
    {
        ".git",
        "vendor",
        "tests",
        "examples",
        "bench",
        "tools",
        "scripts",
        "scratch",
        "docs",
        ".lit",
        "build",
        "target",
        ".gemini",
    }
)

DIAGRAM_SCAN_LIMIT = 80
MIN_CLAUSE_LEN = 15
PROSE_WIDTH = 80

TAG_KINDS: tuple[str, ...] = ("Defense", "Invariant", "Quirk")

COMMENT_LINE_RE = re.compile(r"^\s*//(.*)$")
BARE_FENCE_RE = re.compile(r"^={3,}\s*$")
TITLED_FENCE_RE = re.compile(r"^={3,}\s+(.+?)\s+={3,}\s*$")
DIAGRAM_GLYPH_RE = re.compile(r"(?:\+--|┌|│|└|->|<->|==>)")
BOX_BORDER_RE = re.compile(r"[+|┌┐└┘│─]")

TAG_START_RE = re.compile(
    r"^\s*//\s*(Defense|Invariant|Quirk)\(([^)]*)\):(?:\s*(.*))?$"
)
COST_CLAUSE_RE = re.compile(
    r"\b(Cost|Without this|If removed|Removing):\s*", re.IGNORECASE
)
INCOMPLETE_MARKER_RE = re.compile(r"\b(TODO|FIXME|HACK|XXX)\b")
INCOMPLETE_PHRASE_RE = re.compile(
    r"\b(simplified for now|placeholder implementation)\b", re.IGNORECASE
)
BUZZWORD_RE = re.compile(
    r"\b(crucial|robust|seamless(?:ly)?|leverage|pivotal|testament|"
    r"meticulous(?:ly)?|intricate|vital role|does not panic|"
    r"will not panic|never panics|comprehensive|delve|game-changer|"
    r"plethora|tapestry)\b",
    re.IGNORECASE,
)
FILE_REF_RE = re.compile(r"^file:([^#]+?)(?:#L(\d+))?$")


@dataclass(frozen=True)
class Diagram:
    rel_path: str
    line: int
    title: str
    body: tuple[str, ...]


@dataclass(frozen=True)
class Tag:
    rel_path: str
    line: int
    kind: str
    arg: str
    text: str


@dataclass(frozen=True)
class Violation:
    rel_path: str
    line: int
    rule: str
    message: str

    def format(self) -> str:
        return f"{self.rel_path}:{self.line}: [LOGBOOK] {self.rule}: {self.message}"


def detect_repo_root(explicit_root: str | None) -> Path:
    if explicit_root:
        return Path(explicit_root).resolve()
    script_dir = Path(__file__).resolve().parent
    if script_dir.name == "tools":
        return script_dir.parent
    return Path.cwd().resolve()


def normalize_excludes(extra: Sequence[str]) -> tuple[set[str], tuple[str, ...]]:
    names = set(DEFAULT_EXCLUDES)
    prefixes: list[str] = []
    for raw in extra:
        cleaned = raw.replace("\\", "/").strip().strip("/")
        if not cleaned:
            continue
        if "/" in cleaned:
            prefixes.append(cleaned)
        else:
            names.add(cleaned)
    return names, tuple(sorted(set(prefixes)))


def is_excluded(
    rel_posix: str, excluded_names: set[str], excluded_prefixes: tuple[str, ...]
) -> bool:
    parts = rel_posix.split("/")[:-1]
    if any(part in excluded_names for part in parts):
        return True
    for prefix in excluded_prefixes:
        if rel_posix.startswith(prefix + "/"):
            return True
    return False


def collect_source_files(
    repo_root: Path, excluded_names: set[str], excluded_prefixes: tuple[str, ...]
) -> list[tuple[str, Path]]:
    found: list[tuple[str, Path]] = []
    for dirpath, dirnames, filenames in os.walk(repo_root):
        dir_rel = Path(dirpath).relative_to(repo_root).as_posix()
        kept_dirs: list[str] = []
        for d in sorted(dirnames):
            if d in excluded_names:
                continue
            cand = d if dir_rel == "." else f"{dir_rel}/{d}"
            if any(cand == p or cand.startswith(p + "/") for p in excluded_prefixes):
                continue
            kept_dirs.append(d)
        dirnames[:] = kept_dirs

        for fn in sorted(filenames):
            abs_path = Path(dirpath) / fn
            if abs_path.suffix.lower() not in SOURCE_EXTS:
                continue
            rel_posix = abs_path.relative_to(repo_root).as_posix()
            if is_excluded(rel_posix, excluded_names, excluded_prefixes):
                continue
            found.append((rel_posix, abs_path))

    found.sort(key=lambda item: item[0])
    return found


def strip_comment(line: str) -> str | None:
    m = COMMENT_LINE_RE.match(line)
    if not m:
        return None
    body = m.group(1)
    body = body.removeprefix(" ")
    return body.rstrip()


def trim_block(block: list[str]) -> list[str]:
    end = len(block)
    while end > 0:
        stripped = block[end - 1].strip()
        if not stripped or BARE_FENCE_RE.match(stripped):
            end -= 1
        else:
            break
    start = 0
    while start < end and not block[start].strip():
        start += 1
    return block[start:end]


def parse_diagrams(rel_path: str, lines: Sequence[str]) -> list[Diagram]:
    diagrams: list[Diagram] = []
    scan_end = min(len(lines), DIAGRAM_SCAN_LIMIT)
    i = 0
    while i < scan_end:
        first = strip_comment(lines[i])
        if first is None:
            i += 1
            continue
        first_trimmed = first.strip()

        m_titled = TITLED_FENCE_RE.match(first_trimmed)
        if m_titled and any(ch not in "= " for ch in m_titled.group(1)):
            title = m_titled.group(1).strip()
            end = i + 1
            raw_body: list[str] = []
            while end < len(lines):
                body_line = strip_comment(lines[end])
                if body_line is None:
                    break
                raw_body.append(body_line)
                end += 1
            body = trim_block(raw_body)
            if body:
                diagrams.append(
                    Diagram(rel_path=rel_path, line=i + 1, title=title, body=tuple(body))
                )
            i = end
            continue

        if BARE_FENCE_RE.match(first_trimmed):
            end = i + 1
            raw_body = []
            while end < len(lines):
                body_line = strip_comment(lines[end])
                if body_line is None:
                    break
                raw_body.append(body_line)
                end += 1
            body = trim_block(raw_body)
            glyph_lines = sum(1 for ln in body if DIAGRAM_GLYPH_RE.search(ln))
            if glyph_lines >= 2:
                title = "Diagram"
                first_body = body[0].strip()
                if (
                    first_body
                    and not DIAGRAM_GLYPH_RE.search(first_body)
                    and not BOX_BORDER_RE.search(first_body)
                    and re.search(r"[A-Za-z0-9]", first_body)
                    and len(body) > 1
                ):
                    title = first_body
                    body = trim_block(body[1:])
                diagrams.append(
                    Diagram(rel_path=rel_path, line=i + 1, title=title, body=tuple(body))
                )
            i = end
            continue

        i += 1

    return diagrams


def parse_tags(rel_path: str, lines: Sequence[str]) -> list[Tag]:
    tags: list[Tag] = []
    i = 0
    total = len(lines)
    while i < total:
        m = TAG_START_RE.match(lines[i])
        if not m:
            i += 1
            continue
        kind = m.group(1)
        arg = m.group(2).strip()
        parts: list[str] = []
        first_text = (m.group(3) or "").strip()
        if first_text:
            parts.append(first_text)

        j = i + 1
        while j < total:
            if TAG_START_RE.match(lines[j]):
                break
            cont = strip_comment(lines[j])
            if cont is None:
                break
            cont_trimmed = cont.strip()
            if not cont_trimmed:
                break
            if BARE_FENCE_RE.match(cont_trimmed) or TITLED_FENCE_RE.match(cont_trimmed):
                break
            parts.append(cont_trimmed)
            j += 1

        tags.append(
            Tag(
                rel_path=rel_path,
                line=i + 1,
                kind=kind,
                arg=arg,
                text=" ".join(parts),
            )
        )
        i = j

    return tags


def validate_file_ref(
    tag: Tag, repo_root: Path, line_count_cache: dict[Path, int]
) -> Violation | None:
    m = FILE_REF_RE.match(tag.arg)
    if not m:
        return Violation(
            tag.rel_path,
            tag.line,
            "broken-ref",
            f"invalid file reference '{tag.arg}' (expected file:<relpath>[#L<n>])",
        )
    target_rel = m.group(1).replace("\\", "/").strip()
    if target_rel.startswith("/") or re.match(r"^[A-Za-z]:", target_rel):
        return Violation(
            tag.rel_path,
            tag.line,
            "broken-ref",
            f"file reference '{target_rel}' must be relative to repository root",
        )
    target = (repo_root / target_rel).resolve()
    if not target.is_relative_to(repo_root):
        return Violation(
            tag.rel_path,
            tag.line,
            "broken-ref",
            f"file reference '{target_rel}' escapes repository root",
        )
    if not target.is_file():
        return Violation(
            tag.rel_path,
            tag.line,
            "broken-ref",
            f"referenced file '{target_rel}' does not exist",
        )
    line_str = m.group(2)
    if line_str is not None:
        line_no = int(line_str)
        if target not in line_count_cache:
            content = target.read_text(encoding="utf-8", errors="replace")
            line_count_cache[target] = len(content.splitlines())
        line_count = line_count_cache[target]
        if line_no < 1 or line_no > line_count:
            return Violation(
                tag.rel_path,
                tag.line,
                "broken-ref",
                f"line L{line_no} out of range for '{target_rel}' (1..{line_count})",
            )
    return None


def validate_tag(
    tag: Tag, repo_root: Path, line_count_cache: dict[Path, int]
) -> list[Violation]:
    issues: list[Violation] = []

    if not tag.arg:
        issues.append(
            Violation(
                tag.rel_path,
                tag.line,
                "empty-arg",
                f"{tag.kind}(...) requires a non-empty parameter",
            )
        )
    elif tag.kind == "Invariant" and tag.arg.startswith("file:"):
        ref_issue = validate_file_ref(tag, repo_root, line_count_cache)
        if ref_issue is not None:
            issues.append(ref_issue)

    for field_text in (tag.arg, tag.text):
        m_inc = INCOMPLETE_MARKER_RE.search(field_text)
        if m_inc:
            issues.append(
                Violation(
                    tag.rel_path,
                    tag.line,
                    "incomplete-marker",
                    f"marker '{m_inc.group(1)}' is not allowed in logbook tags",
                )
            )
            break

    m_phrase = INCOMPLETE_PHRASE_RE.search(tag.text)
    if m_phrase:
        issues.append(
            Violation(
                tag.rel_path,
                tag.line,
                "incomplete-marker",
                f"phrase '{m_phrase.group(1)}' is not allowed in logbook tags",
            )
        )

    m_buzz = BUZZWORD_RE.search(tag.text)
    if m_buzz:
        issues.append(
            Violation(
                tag.rel_path,
                tag.line,
                "buzzword",
                f"banned filler term '{m_buzz.group(0)}'",
            )
        )

    m_cost = COST_CLAUSE_RE.search(tag.text)
    if m_cost is None:
        if len(tag.text) < MIN_CLAUSE_LEN:
            issues.append(
                Violation(
                    tag.rel_path,
                    tag.line,
                    "short-reason",
                    f"reason text must be at least {MIN_CLAUSE_LEN} chars (got {len(tag.text)})",
                )
            )
        issues.append(
            Violation(
                tag.rel_path,
                tag.line,
                "missing-cost",
                "missing cost-of-removal clause ('Cost:', 'Without this:', 'If removed:', or 'Removing:')",
            )
        )
    else:
        reason = tag.text[: m_cost.start()].strip()
        cost = tag.text[m_cost.end() :].strip()
        if len(reason) < MIN_CLAUSE_LEN:
            issues.append(
                Violation(
                    tag.rel_path,
                    tag.line,
                    "short-reason",
                    f"reason text must be at least {MIN_CLAUSE_LEN} chars (got {len(reason)})",
                )
            )
        if len(cost) < MIN_CLAUSE_LEN:
            issues.append(
                Violation(
                    tag.rel_path,
                    tag.line,
                    "short-cost",
                    f"cost clause after '{m_cost.group(1)}:' must be at least {MIN_CLAUSE_LEN} chars (got {len(cost)})",
                )
            )

    return issues


def wrap_prose(text: str) -> str:
    return textwrap.fill(
        text,
        width=PROSE_WIDTH,
        break_long_words=False,
        break_on_hyphens=False,
    )


def inline_code(value: str) -> str:
    if "`" not in value:
        return f"`{value}`"
    longest = max(len(m.group(0)) for m in re.finditer(r"`+", value))
    fence = "`" * (longest + 1)
    padded = f" {value} " if value.startswith("`") or value.endswith("`") else value
    return f"{fence}{padded}{fence}"


def code_fence(body_lines: Sequence[str]) -> str:
    longest = 0
    for ln in body_lines:
        for m in re.finditer(r"`+", ln):
            longest = max(longest, len(m.group(0)))
    return "`" * max(3, longest + 1)


def relative_link(repo_root: Path, out_dir: Path, rel_path: str, line: int) -> str:
    target = repo_root / rel_path
    try:
        rel_from_out = Path(os.path.relpath(target, out_dir)).as_posix()
    except ValueError:
        rel_from_out = f"../{rel_path}"
    return f"{rel_from_out}#L{line}"


def render_tag_body(text: str) -> list[str]:
    m_cost = COST_CLAUSE_RE.search(text)
    if m_cost is None:
        return [wrap_prose(text)]
    reason = text[: m_cost.start()].strip()
    label = m_cost.group(1)
    cost = text[m_cost.end() :].strip()
    blocks: list[str] = []
    if reason:
        blocks.append(wrap_prose(reason))
    if cost:
        blocks.append(wrap_prose(f"{label}: {cost}"))
    return blocks


def render_markdown(
    repo_root: Path,
    out_path: Path,
    file_count: int,
    diagrams: Sequence[Diagram],
    tags: Sequence[Tag],
) -> str:
    out_dir = out_path.resolve().parent
    counts = {kind: 0 for kind in TAG_KINDS}
    for tag in tags:
        counts[tag.kind] += 1

    out: list[str] = [
        "# Codebase internals",
        "",
        "Generated by `tools/logbook.py`. Do not edit by hand.",
        "",
        f"Files scanned: {file_count}",
        f"Diagrams: {len(diagrams)}",
        f"Defense tags: {counts['Defense']}",
        f"Invariant tags: {counts['Invariant']}",
        f"Quirk tags: {counts['Quirk']}",
        "",
        "## Diagrams",
        "",
    ]

    if not diagrams:
        out.extend(["None.", ""])
    else:
        by_file: dict[str, list[Diagram]] = {}
        for diag in diagrams:
            by_file.setdefault(diag.rel_path, []).append(diag)
        for rel_path in sorted(by_file):
            out.extend([f"### {inline_code(rel_path)}", ""])
            for diag in by_file[rel_path]:
                href = relative_link(repo_root, out_dir, rel_path, diag.line)
                label = f"{rel_path}:{diag.line}"
                fence = code_fence(diag.body)
                out.append(f"{diag.title} ([{inline_code(label)}]({href}))")
                out.append("")
                out.append(f"{fence}text")
                out.extend(diag.body)
                out.append(fence)
                out.append("")

    for kind in TAG_KINDS:
        out.extend([f"## {kind}", ""])
        kind_tags = [t for t in tags if t.kind == kind]
        if not kind_tags:
            out.extend(["None.", ""])
            continue
        by_file_tags: dict[str, list[Tag]] = {}
        for tag in kind_tags:
            by_file_tags.setdefault(tag.rel_path, []).append(tag)
        for rel_path in sorted(by_file_tags):
            out.extend([f"### {inline_code(rel_path)}", ""])
            for tag in by_file_tags[rel_path]:
                href = relative_link(repo_root, out_dir, rel_path, tag.line)
                label = f"{rel_path}:{tag.line}"
                out.append(
                    f"[{inline_code(label)}]({href}) ({inline_code(tag.arg)})"
                )
                out.append("")
                for para in render_tag_body(tag.text):
                    out.append(para)
                    out.append("")

    while out and out[-1] == "":
        out.pop()
    return "\n".join(out) + "\n"


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Generate and validate docs/internals.md from source logbook annotations."
    )
    parser.add_argument(
        "--root",
        default=None,
        help="Repository root directory (default: parent of tools/ or current directory).",
    )
    parser.add_argument(
        "--out",
        default="docs/internals.md",
        help="Output Markdown path relative to --root or absolute (default: docs/internals.md).",
    )
    parser.add_argument(
        "--exclude",
        action="append",
        default=[],
        help="Additional directory name or relative path to exclude (repeatable).",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="Validate annotations and verify output matches generated bytes without writing.",
    )
    args = parser.parse_args(argv)

    repo_root = detect_repo_root(args.root)
    if not repo_root.is_dir():
        print(
            f"{repo_root}:0: [LOGBOOK] bad-root: repository root does not exist",
            file=sys.stderr,
        )
        return 1

    out_path = Path(args.out)
    if not out_path.is_absolute():
        out_path = repo_root / out_path
    out_path = out_path.resolve()

    excluded_names, excluded_prefixes = normalize_excludes(args.exclude)
    files = collect_source_files(repo_root, excluded_names, excluded_prefixes)

    diagrams: list[Diagram] = []
    tags: list[Tag] = []
    violations: list[Violation] = []
    line_count_cache: dict[Path, int] = {}

    for rel_path, abs_path in files:
        content = abs_path.read_text(encoding="utf-8", errors="replace")
        lines = content.splitlines()
        diagrams.extend(parse_diagrams(rel_path, lines))
        file_tags = parse_tags(rel_path, lines)
        for tag in file_tags:
            violations.extend(validate_tag(tag, repo_root, line_count_cache))
        tags.extend(file_tags)

    if violations:
        for issue in violations:
            print(issue.format(), file=sys.stderr)
        return 1

    expected_text = render_markdown(repo_root, out_path, len(files), diagrams, tags)
    expected_bytes = expected_text.encode("utf-8")

    if args.check:
        try:
            out_rel = out_path.relative_to(repo_root).as_posix()
        except ValueError:
            out_rel = out_path.as_posix()
        if not out_path.is_file():
            print(
                f"{out_rel}:1: [LOGBOOK] missing-output: file does not exist; run without --check",
                file=sys.stderr,
            )
            return 1
        actual_bytes = out_path.read_bytes()
        if actual_bytes != expected_bytes:
            print(
                f"{out_rel}:1: [LOGBOOK] drift: file differs from generated output; run without --check",
                file=sys.stderr,
            )
            return 1
        return 0

    out_path.parent.mkdir(parents=True, exist_ok=True)
    with open(out_path, "wb") as fp:
        fp.write(expected_bytes)
    return 0


if __name__ == "__main__":
    sys.exit(main())
