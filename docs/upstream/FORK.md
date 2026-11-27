# Upstream fork record

- Upstream: https://github.com/ReynArts/ApexSenseBridge
- Branch: `stable` (default)
- Commit: `45258a2dc056c58805cb3ca2fbcda6a47aaa8a5b`
  ("chore(data): update DualSense games and Discord executables", committed 2026-11-26T13:36:05Z)
- Imported: 2026-11-26

## What was imported and how

The upstream working tree was copied into this repo root, except:

- `.git/` (history not imported).
- `README.md`: kept at `docs/upstream/README.md`; the root README belongs to this project.
- `.gitignore`: merged into the root `.gitignore` (upstream block kept verbatim, plus a small
  override section at the end).
- `tools/report-relay/` (upstream's issue-report Cloudflare worker): not imported; it is not a
  build or test input, and `tools/` is owned by this project.

`LICENSE` and `THIRD_PARTY_NOTICES.md` are upstream's, unchanged.

## License note

Upstream's `README.md` says MIT, but upstream's `LICENSE` file says GPL-3.0-or-later and
GitHub reports the license as "Other" (NOASSERTION). Resolve which license applies before
redistributing.
