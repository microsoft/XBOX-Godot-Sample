# GDK branches and support

This repository supports one Microsoft GDK family on each branch.

## Choose a branch

- Use `main` for the newest supported GDK family.
- Use `release/<YYMM>` for an older GDK family. For example, use
  `release/2510` for the October 2025 family.
- Each branch supports updates from its family. The branch pins one update for
  vcpkg and CI. An installed-GDK build selects the newest installed update in
  that family.
- Do not build a branch with another GDK family. The build stops if the SDK
  family does not match the branch.

## Cut a release branch

When a new GDK family is ready:

1. Create `release/<old YYMM>` from the last `main` commit before the GDK
   family changes.
2. Keep the old family's latest update on that branch. Keep its tests and
   required `PR gates` check.
3. Update `main` to the new GDK family and its latest update.
4. Update the branch's addon versions and changelog.

Each GDK family has an 18-month support period, in line with Microsoft's
support lifecycle. Keep old branches after end of life, but do not backport
changes to them.

## Backport fixes

Make and review a fix on `main` first. Then cherry-pick it to each live release
branch. Backport bug fixes and features that the branch's GDK supports. Do not
backport a feature that needs a newer GDK.

Resolve cherry-pick conflicts on the release branch. Do not assume that a
change can apply without edits. Run that branch's `PR gates` before merging.

## Versions and tags

New addon versions use `<GDK YYMM>.<GDK update>.<project patch>`. Reset the
project patch to `0` when the GDK update changes. For example:
`2604.4.0`, `2604.4.1`, then `2604.5.0`.

Tag each new release as `v<version>`. Keep existing `v0.x` tags unchanged.
Record breaking changes in `CHANGELOG.md`.

## Report a problem

Include the addon version, branch, Godot version, and GDK edition in a bug
report. The branch identifies the GDK family that the project supports.
