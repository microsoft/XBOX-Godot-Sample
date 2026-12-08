# One Microsoft GDK per branch (`main` + `release/<YYMM>`)

Status: in progress. This spec is the source of truth for the restructure
across sessions. Read **Progress** first.

## Model

```
main:  2510 ─ 251001 ─ 251002 ─┬─ 2604 ─ 260401 ─ 260402 ─┬─ 2610 ─ 261001 ─┬─ 2704 ...
                               │                          │                 └─ release/2610
                               │                          └─ release/2604 ─ 260403 ...
                               └─ release/2510 ─ 251003 ...
```

- `main` supports exactly one Microsoft GDK family (`YYMM`): the newest.
- When a new GDK family ships, cut `release/<old YYMM>` from `main` at the last
  commit before the bump. Then bump `main` to the new family.
- Each branch accepts every update of its family. vcpkg and CI pin the latest
  update (for example `2604.5.7903` → edition `260405`). An installed GDK must
  be in the branch family; the build uses the newest installed update.
- A fix lands on `main` first. Then it is cherry-picked to each live release
  branch. Backport bug fixes, and features that the older GDK supports.
- A GDK family is supported for 18 months, the same as the Microsoft GDK
  lifecycle. After end of life, the branch stays, but it gets no more backports.
- There is no escape hatch to build a branch against a different family.

### Versions and tags

- Version: `<GDK YYMM>.<GDK update>.<our version>`, the same shape as the
  `ms-gdk` port version. Example: `2604.4.0`, `2604.4.1`, then `2604.5.0` after
  the next GDK update (`<our version>` resets to `0`).
- Tag: `v<version>`. Existing `v0.x` tags stay as they are. All new releases use
  the new schema.
- Breaking changes are called out in `CHANGELOG.md` only.
- First versions: `main` → `2604.5.0`, `release/2510` → `2510.2.0`.

### Branch manifest

`.github/release-branches.json` lists each release branch, its family, pinned
`ms-gdk` version, and end-of-life date. CI fan-out, the release watch, and
`tools\backport.ps1` read it. `main` is the only branch that owns this file.

## Rules for every phase

- Each phase ships its documentation in the same PR. A phase is not done while
  any doc in its **Docs** list still describes the old behavior.
- Do not leave dead code, compatibility fallbacks, or `_GRDK_EDITION` gates.
- Run the **Before Reporting Completion** checklist in
  `.github/copilot-instructions.md`.

## Plan

### Phase 0 — Policy doc

- New `docs/branching-and-gdk-support.md`: the model, how to cut a release
  branch, backport rules, live branches and end-of-life dates, versions and
  tags.
- **Docs:** link it from `README.md`, `docs/getting-started.md`, and
  `.github/copilot-instructions.md`.

### Phase 1 — Cut `release/2510`

- Branch from `main` just before the Phase 2 merge. It still has all 2510 code.
- PR into `release/2510` to make it single-family:
  `.github/gdk-versions.json` → one entry `2510.2.6247` / `251002`;
  `vcpkg.json` override → `2510.2.6247`; `plugin.cfg` → `2510.2.0`.
- Ruleset: same required `PR gates` check as `main`.
- **Docs:** `README.md` and `CHANGELOG.md` on the branch: "this branch supports
  the October 2025 GDK only"; link the policy doc on `main`.
- Decision Q1: `release/2510` also removes its 2604-only code. Use the Phase 2
  list in reverse: remove `gdk_edition.h` and `playfab_gdk_edition.h`, keep only
  the `XGameProtocol` / `XGameInvite` activation backend, remove the April 2026
  PlayFab lobby fields, but keep the `restrict_invites_to_lobby_owner` property
  exposed with a documented "not available on this GDK" error. It remains
  supported on `main` and future GDK families; the 2510-only error path is not
  carried forward. Use the same single-family CMake as Phase 2b, and
  `static_assert(_GRDK_EDITION / 100 == 2510)`.
  Cost: backports that touch activation or lobby code will conflict. Resolve
  them by hand on the branch.

### Phase 2 — Remove multi-GDK support from `main`

Goal: `main` builds against the 2604 family only. No edition gates, no
allowlist, no edition matrix, no 2510 fallbacks.

#### 2a. One GDK record per branch

- `.github/gdk-versions.json` → one record, no `default` / `supported` list:
  `{ "family": "2604", "version": "2604.5.7903", "edition": "260405",
  "release": "April 2026 Update 5" }`.
- `vcpkg.json` override and `vcpkg-configuration.json` baseline stay on that
  version.

#### 2b. CMake — `cmake/GDKDependencies.cmake`, `CMakePresets.json`

- Remove `GDK_SUPPORTED_VERSIONS`, `GDK_VERSION`, `GDK_ALLOW_UNAPPROVED`,
  `_gdk_assert_version_value`, and the "oldest approved installed edition"
  selection.
- Add one non-cache family value (`2604`). Installed path: use the newest
  installed edition whose `YYMM` matches. If none matches, fail with a message
  that names the family and the `release/<YYMM>` branches. `GDK_INSTALL_DIR`
  stays, but it is checked against the family.
- vcpkg path: read `_GRDK_EDITION` from `grdk.h` at configure time and fail on
  a family mismatch.
- Remove the XSAPI v142 fallback in `_gdk_resolve_xsapi_lib` (2510 only).
- Remove `_gdk_backfill_vcpkg_playfab_gamesave` and its call (2510 ports only).
- Keep the `installed-gdk` presets; update their descriptions.

#### 2c. C++ — `godot_gdk`

- Remove `addons/godot_gdk/src/gdk_edition.h`.
- `xbox_activation.{h,cpp}`: keep only the `XGameActivation*` backend. Remove
  the `XGameProtocol` / `XGameInvite` fallback and its state.
- `xbox_multiplayer_activity.cpp`: remove the `GDK_EDITION_HAS_XGAME_ACTIVATION`
  gate.
- Add one compile-time family guard, for example
  `static_assert(_GRDK_EDITION / 100 == 2604, "... use release/<YYMM>")`.
- Keep `xbox_system.cpp`'s `XGameInvite` runtime feature entry. It is a
  feature query, not an edition gate.

#### 2d. C++ — `godot_playfab`

- Remove `addons/godot_playfab/src/api/playfab_gdk_edition.h` and its includes.
- `playfab_api_models.{h,cpp}`: remove the `PLAYFAB_GDK_HAS_APRIL_2026_FIELDS`
  gates; keep the April 2026 fields.
- `playfab_multiplayer.{h,cpp}`: remove the three `unsupported_on_gdk_edition`
  paths (create, arranged join, update), the other edition gates, and the test
  hook `_test_supports_restrict_invites_to_lobby_owner` (declaration,
  definition, bind).
- `restrict_invites_to_lobby_owner` is supported on 2604+; this is not a
  compatibility fallback. Only the 2510 branch keeps the property as an
  explicit unsupported-GDK error.
- The `unsupported_on_gdk_edition` error code leaves the public contract.

#### 2e. Tests

- `tests/godot/playfab/tests/test_multiplayer_lobby_live.gd`: remove the edition
  probe and the 2510 error branch. `restrict_invites_to_lobby_owner = true`
  must always work.
- `tests/godot/gdk/tests/test_activation.gd`: remove the `XGameProtocol.h`
  reference in the header comment.
- `tests/godot/gdk/tests/editortools/test_gdk_toolchain.gd`: use 2604 sample
  paths, and test the family-match selection from 2f.
- `addons/godot_gdk/editor/gdk_export_platform.gd`: select the newest installed
  GDK edition in this branch's family instead of an arbitrary latest install.
- `tests/csharp/FacadeParity.Tests`: must stay green. The removed hook is not in
  `doc_classes`.

#### 2f. CI and tools that iterate editions

- `.github/workflows/playfab-live-nightly.yml`: remove the edition matrix and the
  `gdk_version` input. Build once from the branch record.
- `.github/actions/build-addons/action.yml`,
  `.github/actions/run-offline-tier/action.yml`: remove the `gdk_version`
  input. Cache keys keep the edition, so a GDK update busts the cache.
- `.github/workflows/pr-gates.yml`: read `.version` instead of `.default`.
- `tools/validate_pr_local.ps1`, `tools/ci/PrLocalValidation.psm1`,
  `tools/ci/tests/pr_local_validation.test.ps1`: remove `-GdkVersion` and
  edition selection. Still prove that the restored `ms-gdk` version and
  `_GRDK_EDITION` match the branch record.
- `tools/ci/gdk_release_watch.cjs` (+ tests): stop reading the allowlist and
  remove `MINIMUM_EDITION`. Phase 4 does the full redesign.
- `addons/godot_gdk_editortools/core/gdk_toolchain.gd`: when more than one GDK
  is installed, use the newest one in the branch family, not
  `GameDKCoreLatest`.

#### 2g. Docs (same PR)

| File | Change |
| --- | --- |
| `README.md` | Remove "also builds against October 2025 … `-DGDK_VERSION`". `main` = April 2026 GDK; older GDKs → `release/<YYMM>`; link the policy doc. |
| `docs/getting-started.md` | Remove the `GDK_VERSION` / allowlist table, "Switching GDK editions on the vcpkg path", and the 2510 PlayFab Game Save note. Add "Which branch do I use?". |
| `docs/troubleshooting.md` | Add a "GDK family mismatch" entry for the new CMake and `static_assert` messages. |
| `docs/gdk/build-and-loading.md` | `installed-gdk`: family match, newest installed update. |
| `docs/gdk/plugin.md`, `native-runtime.md`, `async-system.md`, `api-reference.md` | Remove the October 2025 `XGameProtocol` / `XGameInvite` wording. |
| `docs/gdk/migration-v0.3.md` | Historical. Add one note that GDK selection changed in `2604.5.0`. |
| `docs/ci/pr-gates.md` | Remove "GDK edition matrix" and "built once per GDK edition"; one GDK per branch. |
| `docs/ci/pr-local-validation.md`, `.github/skills/pr-local-validation/SKILL.md` | Remove `-GdkVersion`. |
| `docs/ci/gdk-release-watch.md` | Remove the allowlist and floor sections. |
| `spec/gdext-gdk.md` | Activation row and `XGameProtocol.h` / `XGameInvite.h` bullets: April 2026 only, no fallback. |
| `spec/gdext-playfab-lobby-matchmaking.md` | Remove the `unsupported_on_gdk_edition` sections. |
| `spec/gdext-gameinput.md` | `?view=gdk-2510` links → `gdk-2604`. |
| `addons/godot_gdk/doc_classes/XboxActivation.xml` | Remove the October 2025 fallback text. |
| `addons/godot_playfab/doc_classes/PlayFabLobby.xml`, `PlayFabLobbyConfig.xml`, `PlayFabLobbyJoinConfig.xml`, `PlayFabLobbyUpdateConfig.xml`, `PlayFabMultiplayer.xml` | Remove the edition gate and `unsupported_on_gdk_edition` text. |
| `.github/instructions/godot-gdk.instructions.md` | Remove the `gdk_edition.h` naming exception. Add "one GDK family per branch; no `_GRDK_EDITION` gates". |
| `.github/copilot-instructions.md` | Add the branch model, the backport rule, and "rebase onto the PR base branch". |
| `.github/ISSUE_TEMPLATE/bug_report.yml` | Add "Addon version / branch"; keep the GDK edition field. |
| `CHANGELOG.md` | `[2604.5.0]` BREAKING: October 2025 GDK removed from `main` (use `release/2510`); `unsupported_on_gdk_edition` removed; `GDK_VERSION` / `GDK_SUPPORTED_VERSIONS` / `GDK_ALLOW_UNAPPROVED` removed; new version scheme; `v0.x` tags stay. |
| `addons/*/plugin.cfg` | `version="2604.5.0"`. |

#### 2h. Exit check

- Scan `addons/` and `cmake/` for obsolete gates and fallbacks:
  `GDK_SUPPORTED_VERSIONS|GDK_ALLOW_UNAPPROVED|GDK_EDITION_HAS|PLAYFAB_GDK_HAS|unsupported_on_gdk_edition|MINIMUM_EDITION|supports_restrict_invites`.
  Historical references may remain in the changelog, migration notes, branch
  policy, this spec, and tests that check family mismatch behavior.
- `tools\run_all_tests.ps1` passes; live tests are skipped unless a verified
  sandbox title is selected; `tools\run_csharp_tests.ps1` passes;
  `tools\check_gd_scripts_headless.ps1` is clean; Debug and Release builds pass;
  actionlint, `node --test tools/ci/tests/*.test.cjs`, and
  `gh aw compile --strict` pass.

### Phase 3 — CI for live branches

- `pr-gates.yml` runs on `main` and `release/**` (pull request and push). The
  `csharp` gate stays on `main` and also runs on release branches.
- Scheduled workflows run only from the default branch. The nightly on `main`
  fans out to each live branch in `.github/release-branches.json`.
- **Docs:** `docs/ci/pr-gates.md` (triggers, nightly fan-out, ruleset for
  `release/**`).

### Phase 4 — Release watch per branch

- Sort each upstream release by family: same as `main` → issue for `main`;
  same as a live release branch → issue for that branch; newer than `main` →
  "cut branch + bump `main`" issue; older than every live branch → ignore.
- Supported = the branch's pinned edition is at or above the release edition.
- The assessor checks out the target branch, not `main`. The trusted-ref gate
  stays `main`.
- Update `gdk_release_watch.test.cjs`, `gdk_release_assess.test.cjs`, and
  recompile `gdk-release-assess.lock.yml`.
- **Docs:** `docs/ci/gdk-release-watch.md`, `.github/workflows/gdk-release-assess.md`.

### Phase 5 — Backport script

- `tools\backport.ps1`: cherry-pick a merged PR onto each live branch from
  `.github/release-branches.json` and open one PR per branch. Stop on conflict;
  do not guess. GitHub Actions does not open PRs in this repository.
- **Docs:** backport section in `docs/branching-and-gdk-support.md`;
  `.github/copilot-instructions.md`.

### Phase 6 — Final sweep

- Issue triage evaluates against the branch named in the bug report.
- **Docs:** `.github/skills/issue-triage/SKILL.md`, `docs/ci/issue-triage.md`.

## Risks

- Cherry-pick conflicts grow as `main` and the release branches diverge.
- The nightly fan-out adds one live job per live branch to the sandbox load.
- Open feature branches must rebase after Phase 2.

## Progress

- Phase 0: complete. Added the branch policy and linked it from the README,
  getting-started guide, and contributor instructions.
- Phase 1: `release/2510` cut from `main` at `2924e6c`. The fix-up that limits
  it to the October 2025 family (`2510.2.6247`) is in
  [#223](https://github.com/microsoft/XBOX-Godot-Sample/pull/223). It also pins
  `cpprestsdk` 2.10.19#6, because the vcpkg baseline removed that port and
  `ms-gdk` 2510 needs it.
- Phase 2: implementation complete on this worktree. The branch now has one
  GDK record, CMake and editor tooling enforce the branch family, GDK edition
  matrices and `-GdkVersion` selection are removed, and code, docs, samples,
  and tests are aligned. Debug and Release builds, the full test orchestrator,
  all 261 CI JavaScript tests, PR-local validation tests, C# facade parity, and
  actionlint passed. Live tests were skipped; no sandbox title was selected.
  `gh aw compile --strict` passed with no warnings.
- Phase 3 (part): `pr-gates.yml` triggers changed from
  `[main, experimental/dotnet]` to `[main, 'release/**']`; the C# gate remains
  enabled. The PR-gates docs were updated. Nightly fan-out across live release
  branches and ruleset configuration remain pending.
- Phase 4 (part): the release watcher and assessor now read one branch GDK
  record and no longer use the multi-edition allowlist. Per-release-branch
  targeting and fan-out remain pending.
- Phases 5 and 6: not started.
- `main` moved to April 2026 Update 5 (`2604.5.7903`); the vcpkg baseline moved
  to the commit that added it. `release/2510` moved to `2510.2.6247#1`, which
  exports `Xbox::PlayFabGameSave`, so its CMake backfill was removed.
- Deferred: vcpkg has `ms-gdk` 2610.0 (October 2026). `main` stays on the April
  2026 family until the branch model is stable; the 2610 move and the
  `release/2604` cut come after that.
