# Initialization telemetry (`godot_gdk`, `godot_playfab`)

User-facing description: [`docs/initialization-telemetry.md`](../docs/initialization-telemetry.md).

## Goal

Measure use of the Godot GDK middleware during development, with one event per
successful `initialize()`. Shipped and packaged games must never send it. The
event uses the shared GDK-middleware contract
`Microsoft.Gaming.GDKMiddleware.SdkComponentInitialized`
(`xtech.data.events.schemaregistry`, `schemas/gdk-middleware`, version 1.0.0).

## Source layout

| Path | Role |
| --- | --- |
| `addons/initialization_telemetry/godot_telemetry.{h,cpp}` | Hooks that `register_types.cpp`, `xbox.cpp`, and `playfab.cpp` call: `initialize()`, `shutdown()`, `record_initialized(with_options, config_path, playfab_title_id)`. With `GODOT_ADDON_TELEMETRY=0` these are no-op functions. |
| `addons/initialization_telemetry/telemetry_event.{h,cpp}` | Pure logic without Godot: eligibility, process suppression, version checks, and the 1.0.0 JSON payload. The doctest suite in `tests/cpp/telemetry/` covers it. |
| `addons/initialization_telemetry/telemetry_transport.{h,cpp}` | Upload only (`GODOT_ADDON_TELEMETRY_UPLOAD=1`). Loads `Microsoft.Xbox.Telemetry.dll` at run time and calls it through the raw WinRT ABI on one lazy MTA worker thread. |
| `cmake/XboxTelemetry.cmake` | Options, package location, and `initialization_telemetry_configure()`. |
| `tools/fetch_xbox_telemetry.ps1` | Restores the packages from the internal feed into `build/packages`. |

## Rules

- **Development only.** Eligible contexts are the editor, a project run from
  the editor, and other development runs (debug feature or explicit game
  config). Packaged processes, release builds, conflicting evidence, and
  unavailable evidence are not eligible.
- **Opt-out.** Any nonempty `GODOT_ADDON_SUPPRESS_TELEMETRY` process
  environment value suppresses collection. If the environment cannot be read,
  collection is suppressed. The upload worker checks the value again.
- **No load-time work and no blocking.** Nothing happens at extension load.
  `record_initialized()` runs after a successful `initialize()`. The upload
  worker starts on the first event, and errors never change the result of
  `initialize()`.
- **No global singleton.** The code adds no engine singleton and no public
  GDScript API.
- **Component identity is a string** (`componentId` = `godot_gdk` /
  `godot_playfab`) so other products can use the schema without a shared
  enum. `componentKind` and `developmentContext` are the numeric values that
  the 1.0.0 schema defines.
- **`_GRDK_EDITION` is metadata only.** It fills `gdkBuildSdkVersion`. It is
  not a feature gate.
- **Title IDs are local only.** The addon collects the Xbox title ID and the
  PlayFab title ID, but 1.0.0 has no fields for them. The serializer never
  writes them, and logs show only whether each ID is present.
- **Console load safety.** The addon DLLs do not import the telemetry client or
  `combase.dll`. The transport resolves them at run time. A build with
  telemetry ON adds only OneCore API-set imports
  (`api-ms-win-core-processenvironment`, `api-ms-win-core-handle`).
- **No secrets in source.** The transport uses the default ingestion key that
  the client library supplies.

## Build switches

| Option | Default | Notes |
| --- | --- | --- |
| `GODOT_ADDON_TELEMETRY` | `OFF` | `ON` requires the packages under `GDK_MIDDLEWARE_XBOX_TELEMETRY_DIR`, or configure fails. No silent fallback. |
| `GODOT_ADDON_TELEMETRY_UPLOAD` | `OFF` | Requires `GODOT_ADDON_TELEMETRY=ON`. No preset sets it. |
| `GDK_MIDDLEWARE_XBOX_TELEMETRY_DIR` | `${CMAKE_SOURCE_DIR}/build/packages` | Must contain `Microsoft.Xbox.Telemetry/` and `Microsoft.VCRTForwarders.140/`. |

Presets: `official` / `official-release` (configure) and `debug-official` /
`release-official` (build) inherit `addon-package` / `addon-package-release`
and set `GODOT_ADDON_TELEMETRY=ON`.

## Plan

1. **Preview (this change).** Real implementation on public `main`, OFF by
   default, preview-only in the official presets, upload code compiled only
   with `GODOT_ADDON_TELEMETRY_UPLOAD=ON`.
2. **Schema update.** Add the Xbox title ID and the PlayFab title ID to a new
   `SdkComponentInitialized` schema version in
   `xtech.data.events.schemaregistry`, then serialize them.
3. **Enable upload.** Set `GODOT_ADDON_TELEMETRY_UPLOAD=ON` in the official
   pipeline.

## Progress

- Phase 1: in progress on public `main`.
- Phase 2: open. No schema PR yet.
- Phase 3: open.
