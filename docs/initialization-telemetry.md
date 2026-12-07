# Initialization telemetry

`godot_gdk` and `godot_playfab` contain code that can record an
initialization event when a developer uses the addon during development. This
page tells you what the event contains, when the addon records it, how to stop
it, and how the build controls it.

> **Status.** The event is
> `Microsoft.Gaming.GDKMiddleware.SdkComponentInitialized` 1.0.0. No build that
> this repository defines uploads the event. Upload is a separate build switch
> (`GODOT_ADDON_TELEMETRY_UPLOAD`) that is OFF in all presets.

## Which builds contain telemetry code

| Build | Telemetry behavior |
| --- | --- |
| Source build with the default presets (`default`, `default-release`, `addon-package`, and the other non-official presets) | None. `GODOT_ADDON_TELEMETRY` is OFF. The addons compile no-op functions and do not require the telemetry package. |
| Official presets (`official`, `official-release`) | `GODOT_ADDON_TELEMETRY=ON`. The addon builds the event and writes a local preview to the verbose log. It does not upload the event. |
| `GODOT_ADDON_TELEMETRY_UPLOAD=ON` (not set by any preset) | The addon sends the event through the Microsoft Xbox telemetry client. |

## When the addon records the event

The addon records the event each time `GDK.initialize()` or
`PlayFab.initialize()` completes with success. It records the event only when
all of these conditions are true:

1. The `GODOT_ADDON_SUPPRESS_TELEMETRY` environment variable is not set.
2. The process is not a packaged game (`XPackageIsPackagedProcess()` is false).
3. Godot reports a development context:
   - the editor (`Engine.is_editor_hint()` and the `editor` feature), or
   - a project run from the editor (the `editor` feature), or
   - a debug build (the `debug` feature), or an initialization with an
     explicit game config.
4. Godot does not report a `release` build. If Godot reports `release` and
   also reports development evidence, the addon does not record the event.

Exported release games and packaged games never record the event.

The addon does not record the event at load time, and it does not block
initialization. When upload is ON, a background thread sends the event. A
failure is silent; it does not change the result of `initialize()`.

## Data in the event

| Field | Value |
| --- | --- |
| `componentId` | `godot_gdk` or `godot_playfab` |
| `componentVersion` | The addon version from `plugin.cfg`, for example `2604.5.0` |
| `componentKind` | `3` (engine middleware) |
| `developmentContext` | `1` editor, `2` project run from the editor, `3` other development run |
| `engineName` | `Godot` |
| `engineVersion` | The Godot version, for example `4.6.2` |
| `gamingRuntimeVersion` | The Gaming Runtime version from `XSystemGetRuntimeInfo()`, if available |
| `gdkBuildSdkVersion` | The GDK edition that the addon was compiled against, for example `260405` |

The event does not contain user identities, device identifiers, file paths,
project names, or game content.

The addon also reads the Xbox title ID (`XGameGetXboxTitleId()`) and the
PlayFab title ID. Schema 1.0.0 does not contain these fields, so the addon does
**not** put them in the event. The verbose preview shows only whether each ID
is present.

## How to stop telemetry

Set the `GODOT_ADDON_SUPPRESS_TELEMETRY` environment variable to any value
that is not empty, before Godot starts:

```powershell
$env:GODOT_ADDON_SUPPRESS_TELEMETRY = "1"
```

Every value that is not empty stops the event, including `0` and `false`. An
empty value has no effect. The addon reads the variable from the process
environment again before it sends the event.

You can also build the addons from source with the default presets. These
builds contain no telemetry code.

## Build contract

`cmake/XboxTelemetry.cmake` defines the switches:

| Option | Default | Effect |
| --- | --- | --- |
| `GODOT_ADDON_TELEMETRY` | `OFF` | `ON` compiles the event code and copies the telemetry client DLLs into the addon `bin` folders. |
| `GODOT_ADDON_TELEMETRY_UPLOAD` | `OFF` | `ON` compiles the upload transport. It requires `GODOT_ADDON_TELEMETRY=ON`. |
| `GDK_MIDDLEWARE_XBOX_TELEMETRY_DIR` | `build/packages` | The folder that contains the restored `Microsoft.Xbox.Telemetry` and `Microsoft.VCRTForwarders.140` packages. |

The telemetry package comes from an internal feed. To restore it, run:

```powershell
pwsh -NoLogo -NoProfile -File .\tools\fetch_xbox_telemetry.ps1
```

When `GODOT_ADDON_TELEMETRY=ON` and a package file is missing, configure fails
with an error. The build never falls back to the no-op code without an error.

The addon DLLs do not import the telemetry client. With upload ON, the
transport loads `Microsoft.Xbox.Telemetry.dll` at run time from the addon
folder or the application folder. If the DLL is not present, the addon does not
send the event and continues to work. This keeps the addon DLLs loadable on
platforms where the client is not available.

See [`spec/gdext-telemetry.md`](../spec/gdext-telemetry.md) for the design and
open items.
