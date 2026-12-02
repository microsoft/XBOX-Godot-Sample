# Copilot Instructions - XBOX Godot Sample Repo

## Repository Overview

XBOX Godot Sample is a repository of Godot 4.x GDExtension addons for Windows gaming integrations around the **Microsoft public GDK**.

Current addon targets:

- `addons\godot_gdk` — GDK runtime and Xbox services integration
- `addons\godot_playfab` — PlayFab runtime, users, Game Saves, and leaderboards
- `addons\godot_gameinput` — GameInput integration
- `addons\godot_gdk_editortools` — GDScript editor tooling for PC packaging

Each addon owns its own `CMakeLists.txt`. The root `CMakeLists.txt` is a thin superproject that wires the addon-local targets together.

## Build Commands

```powershell
# Configure and build debug
cmake --preset default
cmake --build --preset debug

# Configure and build release (separate build tree - see below)
cmake --preset default-release
cmake --build --preset release

# Optional: build only the GameInput addon
cmake --preset gameinput-only
cmake --build --preset debug-gameinput
```

Debug and Release use **separate configure presets and binary directories**
because godot-cpp's `GODOTCPP_TARGET` is a configure-time cache variable. Every
configure preset has a `-release` sibling (`default-release`,
`gdk-only-release`, `playfab-only-release`, `gameinput-only-release`,
`addon-package-release`, `installed-gdk-release`). `cmake --build build --config
Release` is guarded and fails on purpose; see
`docs\troubleshooting.md` ("Release build linked the debug godot-cpp").

Output binaries land in each addon's `bin\` folder. Addon-local build logic may also sync files into `sample\addons\...\`.

## Repo-Wide Conventions

- Keep addon-specific architecture, API, and workflow guidance in path-scoped instruction files under `.github\instructions\`.
- Do **not** assume `godot_gdk` conventions automatically apply to `godot_gameinput`, or vice versa.
- Treat `godot_gdk` and `godot_playfab` as **service/runtime addons**: prefer one root singleton with typed service and wrapper surfaces beneath it.
- Treat `godot_gameinput` as an **input integration addon**: optimize for compatibility with Godot's `Input` / `InputMap` flow and additive device functionality rather than forcing it into the same public API shape as the service/runtime addons.
- Treat `godot_gdk_editortools` as **editor tooling**, not as a runtime service addon.
- When behavior changes, update the related addon-local docs, sample content, and tooling that define or demonstrate that behavior.
- Prefer narrow, addon-local changes over repo-wide edits unless the task truly spans multiple addons.
- Each branch supports one Microsoft GDK family. Use the newest family on `main`
  and `release/<YYMM>` for older families; keep the branch pinned to its latest
  update. Backport fixes from `main` to live release branches, and rebase changes
  onto the intended PR base branch.
- This is `release/2510`: it supports only the October 2025 GDK family. Do not
  add April 2026 or newer GDK APIs here.
- See [`docs/branching-and-gdk-support.md`](https://github.com/microsoft/XBOX-Godot-Sample/blob/main/docs/branching-and-gdk-support.md)
  for branch, support, version, and backport rules.

## Path-Scoped Instructions

- `addons\godot_gdk\`, the GDK-owned sample files, `docs\gdk\`, `spec\gdext-gdk.md`, and `tools\setup_sample.ps1` are covered by `.github\instructions\godot-gdk.instructions.md`.
- `addons\godot_playfab\`, `tests\godot\playfab\`, the PlayFab-facing sample tracks (`sample\tutorial_playfab\` and `sample\tutorial_integrated\`), `docs\playfab\`, `docs\tutorials\playfab\`, and `spec\gdext-playfab.md` are covered by `.github\instructions\godot-playfab.instructions.md`.
- `addons\godot_gameinput\`, `tests\godot\gameinput\`, the GameInput-touching sample files (the pong logic scripts that pulse rumble or wire hot-plug), `docs\gameinput\`, and `spec\gdext-gameinput.md` are covered by `.github\instructions\godot-gameinput.instructions.md`.
- If future addon-specific guidance is needed, add another scoped instruction file instead of expanding this top-level file with rules that only apply to one addon.

## Workflow Quality Gates

- Review feedback is advisory, not a new requirement. Accept a must-fix only with a concrete,
  reachable failure against the agreed contract and supporting code or test evidence. Prefer a
  smaller contract over machinery defending unnecessary claims; preserve agreed safety rules.
  Severity labels or multi-reviewer agreement alone do not justify a fix. Obtain approval for
  scope-expanding designs, honor explicit deferrals, and stop after one remediation batch plus
  verification unless the user requests more review.
- Use repo-local skills when they match the task:
  - `adversarial-review` for risky or cross-cutting diffs that need pressure testing
  - `pr-feedback-loop` when the user mentions PR feedback, review comments, or check results
  - `gdextension-hygiene` for a finish pass that checks validation, documentation, sample/test sync, and build wiring
  - `pr-local-validation` when a PR needs real live-write evidence that hosted CI cannot produce (GDK bumps, PlayFab changes, engine bumps)
- When the task touches `.gd` files anywhere in the repo, run the repo-managed headless validator:

```powershell
pwsh -NoLogo -NoProfile -ExecutionPolicy Bypass -File .\tools\check_gd_scripts_headless.ps1
```

- Do not assume GitHub checks exercised the relevant local build, sample, or validation paths; run the matching local validation yourself.
- PR Gates are **scoped by changed paths**: `tools\ci\pr_gate_scope.cjs` decides which addons build and test, so a PlayFab-only PR never runs GDK gates, and a docs-only or workflow-only PR runs only lightweight checks. The single required check is the aggregate `PR gates`. When you add a new top-level path or addon area, add a routing rule (and a test in `tools\ci\tests\pr_gate_scope.test.cjs`). Unknown paths fall back to the full gate set. See `docs\ci\pr-gates.md` ("Scoped gate selection").
- Use the specific Godot project root when invoking Godot commands (a host under `tests\godot\`, or whichever project you are running against — the legacy `sample\gdk_demo`, `sample\gdk_launch_point`, `sample\multiplayer_pong`, and `sample\playfab_demo` projects have been removed and will be replaced by the tutorial-driven samples in PR 3).
- For end-to-end test coverage, run the repo-root orchestrator. It is the canonical way to validate "tests pass" across all addons:

```powershell
pwsh -NoLogo -NoProfile -ExecutionPolicy Bypass -File .\tools\run_all_tests.ps1
```

  The orchestrator runs (in order): the parse gate, `cmake --build --preset debug`, the C++ doctest exe (`gdk_unit_tests.exe`), GUT for each coverage host (`tests\godot\gdk`, `tests\godot\playfab`, `tests\godot\gameinput`), and the bootstrap mini-runners under each host's `tests\bootstrap\` directory. Per-stage results land in `build\test-results\run-summary.{json,md}`. Use `-Live` to opt in to live-service tests (`LIVE_TESTS=1`). Use `-Live -AllowLiveWrites` to also set `LIVE_WRITE_TESTS=1`; only do this against a verified sandbox PlayFab title. See `tests\godot\README.md` for the test-tier contract.
- New GUT suites live under each host's `tests\` directory as `test_*.gd` files (auto-discovered via `-gdir res://tests -ginclude_subdirs`) and should `extends` the appropriate shared base from `addons\godot_gdk_tests\` (`gdk_test_base.gd`, `playfab_test_base.gd`, or `gameinput_test_base.gd`). The bases live in `addons\godot_gdk\tests_support\bases\` and CMake mirrors them into each host. GUT is carried as **two** git submodules because GUT 9.6.0 hard-requires Godot 4.6+ (`required_godot_version = '4.6'`) but the repo also supports Godot 4.5.x: `third_party\Gut\` is pinned to upstream tag `v9.6.0` (the default, for Godot 4.6+), and `third_party\Gut-4.5\` is pinned to upstream commit `b366b70` (`v9.5.0` + the #778 `is_push_warning` fix, still `required_godot_version = '4.5'`, for Godot 4.5.x). CMake mirrors both into each host as `addons\gut\` (9.6.0) and `addons\gut-4.5\`; the 4.5.x test legs swap `gut-4.5` over `gut` (CI via `run-offline-tier`, local via `run_all_tests.ps1`'s `Select-GutForGodotVersion`). Both submodules' contents and the mirrored copies are intentionally untouched — never edit them. To refresh either GUT, bump that submodule's pin (`cd third_party\Gut` or `third_party\Gut-4.5`, `git fetch && git checkout <ref>` from the repo root, then commit the updated submodule pointer); do not vendor copies into the superproject.
- When public addon behavior changes, keep the corresponding docs, samples, tests, and path-scoped instructions aligned in the same change.

## Before Reporting Completion

A task is not done until the following are satisfied. Walk through this checklist explicitly before claiming completion or opening a PR:

- **Parse gate ran.** If any `.gd` file was touched (anywhere in the repo, including synced sample copies under `sample\<host>\addons\`), run `tools\check_gd_scripts_headless.ps1` and confirm it exits clean. If no `.gd` was touched, say so out loud — do not skip silently.
- **Test orchestrator ran or was intentionally narrowed.** The canonical green bar is `tools\run_all_tests.ps1`. Running a narrower subset (single GUT host, single bootstrap script, `cmake --build` only) is allowed, but state which subset and why. Never report "tests pass" based on GitHub Actions output alone.
- **Live coverage decision is explicit.** State whether live tests were skipped (default) or run (`-Live`, with a sandbox title id named). For tests that write online state, state whether `-AllowLiveWrites` was used; only run it against a verified sandbox PlayFab title and call that out in the PR description. See `tests\godot\README.md` for the test-tier contract. To produce that evidence for a PR end to end — fresh checkout at the PR head, build, live-write suite on every supported Godot version, Release build, and an auto-posted result comment — run `tools\validate_pr_local.ps1 -PullRequest <n> -AllowLiveWrites` (same-repository PRs only; keep the shell non-elevated unless the machine still needs an Xbox sandbox switch). See `docs\ci\pr-local-validation.md`.
- **Public-API drift was reconciled in the same change.** When public addon behavior changed, the matching `doc_classes\*.xml`, `spec\gdext-*.md`, `docs\<addon>\*.md`, sample content, and tests were updated in this change — not deferred to follow-up.
- **PR description carries usage examples.** When public API was added or renamed, the PR description (or the change commit body if no PR yet) shows a short GDScript usage snippet for each new or renamed surface. Reviewers should not have to reverse-engineer the new API from the diff.

## Worktree Lifecycle

This repo regularly uses multiple worktrees for parallel feature branches (`.copilot-worktrees/<branch>` and `R:\repos\XBOX-Godot-Sample-<feature>` are both seen in practice). Treat each worktree as expendable:

- **Name the worktree after its feature branch.** `R:\repos\XBOX-Godot-Sample-<feature>` is preferred for human-driven work; `.copilot-worktrees/<branch>` is acceptable for agent-driven slices.
- **Rebase or merge `origin/main` before "make the PR".** A worktree that has drifted from main is not ready to be reviewed. Run `git fetch origin && git merge --ff-only origin/main` (or `git rebase origin/main`) before opening or refreshing a PR — do not ask the user to retry merges.
- **Delete the worktree after its PR merges.** Once the corresponding PR is merged into `origin/main` (or explicitly abandoned), remove the worktree with `git worktree remove --force <path>` and `git worktree prune`. Stale worktrees serve as a foothold for outdated `.github/copilot-instructions.md` content and confuse later sessions.
- **A standalone helper to list stale worktrees** (`tools\list_stale_worktrees.ps1`) is forthcoming in the companion tooling PR. Until it lands, run `git worktree list` manually and check whether each worktree's branch is fully merged into `origin/main` before pruning.

## Long-Lived Feature Plans

For multi-session work (multi-week features such as PlayFab Multiplayer, PlayFab Party, GDK packaging tooling), do **not** rely on `~\.copilot\session-state\<id>\plan.md` as the persistent plan — those files are scoped to a single session and the next session cannot find them.

Instead, extend the existing `spec\gdext-<feature>.md` with two checked-in sections:

- **`## Plan`** — the phased execution plan that survives across sessions. Each phase calls out the public API surface it lands, the test tier it targets, and any sample/doc updates it must carry.
- **`## Progress`** — the running ledger of what has shipped (`Phase 1: ✅ shipped in #109`), what is in-flight, and what is intentionally deferred. New sessions read this section first to know where to pick up.

Session-state `plan.md` remains the right place for one-off tasks (single PR scope, a few hours of work). It is **not** the right place for anything you expect to outlive the session.

Do not introduce a parallel `docs\plans\` tree. The spec is the single source of truth for both design and progress.

## Anti-Patterns

Recurring detours observed in past sessions. Recognize them early and steer back to the established conventions instead:

- **No code-generation or manifest pipelines for binding surfaces.** Hand-written C++ bindings and the GDScript test matrix (`tests\godot\<addon>\tests\test_api_services.gd` and siblings) are the source of truth. Do not introduce JSON manifests, generators, or "generated/" directories — past attempts have all been removed.
- **No new global engine singletons.** Each addon registers exactly one root singleton (`GDK`, `PlayFab`, `GameInput`). New feature areas attach as service namespaces under the existing singleton (`GDK.users`, `PlayFab.party`, …), not as new top-level names.
- **No `Ref<>` parameters across addon DLL boundaries.** `godot_playfab` cannot accept a `Ref<XboxUser>` directly because `godot_gdk` and `godot_playfab` are separate GDExtension DLLs. Use `Object *` and duck-type via `has_method` / `call`. Same rule for any future cross-addon API.
- **No silent "tests pass" claims after GitHub Actions runs.** Local validation must be run explicitly per the **Before Reporting Completion** checklist.
- **No raw local Xbox user ids in PlayFab sign-in.** `PlayFab.users.sign_in_with_xuser_async` accepts an `XboxUser` object only. Plumbing local handles through the higher-level API is a step backwards — keep Xbox-facing identity inside the GDK side.
