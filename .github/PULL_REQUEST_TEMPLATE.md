<!--
If you are using AI to make this PR, fill in the below fields.
If purely human authored, use model-id `human`, no effort/prompt needed.

NOTE: please use "frontier" LLMs at high effort only. If you don't you cause the
maintainers more work having to review/redo. Report an issue instead if you
don't have access to these.
-->

model-id: unspecified
effort: low
prompt: describe your task

## Description

Provide a concise summary of the change and target OS bridge behavior (Windows WinRT SMTC, Linux MPRIS2, or macOS MediaPlayer).

Fixes # (issue)

## Type of change

<!-- Remove unchecked -->

- [ ] Bug fix (non-breaking change which fixes an issue)
- [ ] New feature (non-breaking change which adds functionality)
- [ ] Breaking change (fix or feature that breaks backwards compatibility)
- [ ] Performance improvement
- [ ] Refactoring (no functional changes)
- [ ] Documentation update

## Checklist

- [ ] Diagnostics, Goose tests, and C11 ring tests pass (`just check`, `just test`, `just test-c`)
- [ ] Modified C11 shims compile cleanly with `-std=c11 -Wall -Wextra -Werror`
- [ ] Zero link-time OS SDK import library dependencies invariant is maintained
- [ ] Modified `.goose` files are formatted (`just fmt-check`) and report `Smells: 0` (`just sloc`)
- [ ] Commits follow Conventional Commits (`feat:`, `fix:`, `refactor:`, `perf:`, `chore:`) with a linear Git history
- [ ] SPDX Apache-2.0 and Copyright headers are present in all new files (`just license-check` and `just lint`)

## How has this been tested?

List the verification commands executed and their results:

```bash
just license-check
just fmt-check
just lint
just check
just test
just test-c
just sloc
```
