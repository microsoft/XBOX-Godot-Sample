# PlayFab addon (`godot_playfab`)

This is the landing page for the `godot_playfab` docs set.

`godot_playfab` is the PlayFab-focused GDExtension addon in this repository. It implements a single abstract `PlayFab` root singleton, manual user sign-in keyed by an `XboxUser` object or title-defined custom id, PlayFab Game Saves wrappers, PlayFab leaderboard submission/query flows, client-safe PlayFab Services SDK wrappers, and an MLP PlayFab Multiplayer lobby/matchmaking surface. Access the engine singleton as `PlayFab` (or `Engine.get_singleton("PlayFab")`); do not call `PlayFab.new()`.

## Current implementation status

**Privacy disclosure:** successful unpackaged development initialization may
write a local ETW event when a local consumer enables it. Packaged and release
games are excluded. This implementation does not upload events or configure a
cloud destination. See Microsoft's
[Privacy Statement](https://privacy.microsoft.com/privacystatement).
Configured PFN/publisher metadata is derived with BCrypt from manifest identity;
the addon does not import Windows appmodel runtime APIs.

### Implemented now

- abstract root singleton registration through `PlayFab`
- shared PlayFab runtime lifecycle with a process-lifetime `XGameRuntimeInitialize` reference and re-armable `PFInitialize` / `PFServicesInitialize` cycles
- shared Game Saves runtime lifecycle through `PFGameSaveFilesInitialize` and `PFGameSaveFilesUninitializeAsync` (Game Saves init is best-effort: a failure on custom-ID / unpackaged sessions is non-fatal and leaves the rest of PlayFab usable)
- default auto-dispatch through `playfab/runtime/embed_dispatch`
- project-settings-backed PlayFab config through `playfab/runtime/title_id` and `playfab/runtime/endpoint`
- manual XBOX-backed PlayFab sign-in through `PlayFab.users.sign_in_with_xuser_async(...)`
- custom-ID PlayFab sign-in through `PlayFab.users.sign_in_with_custom_id_async(...)`
- token-based identity-provider sign-in through `PlayFab.users.sign_in_with_steam_async(...)`, `PlayFab.users.sign_in_with_open_id_connect_async(...)`, and `PlayFab.users.sign_in_with_battle_net_async(...)` (the title authenticates with the platform first and forwards the resulting token)
- cached `PlayFabUser` wrappers keyed by local XBOX user id, custom id, or PlayFab entity id
- Game Saves add/sync, upload, folder/quota queries, cloud connectivity queries, save description updates, and cloud reset through `PlayFab.game_saves`
- leaderboard submit, global query, around-user query, and source-selecting friends/social leaderboard query
- client-safe PlayFab service wrappers under `PlayFab.accounts`, `PlayFab.catalog`, `PlayFab.cloud_script`, `PlayFab.entity_data`, `PlayFab.experimentation`, `PlayFab.friends`, `PlayFab.groups`, `PlayFab.inventory`, `PlayFab.localization`, `PlayFab.player_data`, `PlayFab.statistics`, and `PlayFab.title_data`
- `PlayFab.events` as a reserved service namespace; the current Microsoft GDK PlayFab headers do not expose an active client event/telemetry operation in the client wrapper scope
- PlayFab Multiplayer initialization, lobby create/join/search (with an optional friends-only filter), lobby-owned leave, property updates, and owner force-remove of members, matchmaking ticket create/join for premade groups, match-ticket-owned cancel/status refresh, matched-ticket details (roster, teams, regions, server details), and explicit arranged-lobby joins
- PlayFab Party network host (`create_and_join_network_async`) and join (`join_network_async`) flows over the PartyManager runtime, with peer-id handshake (the host marks its endpoint with an immutable `pf.role=host` shared property so clients identify and target the host deterministically; host is peer id `1`), descriptor publishing, chat controls (voice/text/transcription) created explicitly per local user via `chat.create_local_chat_control_async` and reused across networks, mute, and permission management; the per-network peer object is a Godot `MultiplayerPeerExtension`
- PlayFab Party voice surface: polled chat indicators (`chat.get_local_chat_indicator()`, `chat.get_chat_indicator(entity_key)`, `chat.get_chat_indicators()` — Party raises no state change for indicators, so titles poll them), local mic mute for push-to-talk (`chat.set_audio_input_muted_async`), per-peer render volume, encoder bitrate, voice audio options, chat language, transcription/translation options, text-to-speech, and polled audio device state. `PlayFabPartyConfig.audio_device_default_mode` selects system or owning-user defaults at runtime, even in one shared desktop-built DLL. Explicit device ids keep per-direction manual selection. See [Party audio defaults](#party-audio-defaults).

- PlayFab Party diagnostics: `PlayFabPartyNetwork.get_statistics()` (the 16 native `NETWORK_STATISTIC_*` counters), `get_peer_statistics(peer_id)` (the 9 per-peer `ENDPOINT_STATISTIC_*` counters as a `PlayFabResult`, with explicit errors), and `get_device_connection_type(peer_id)` (relay vs. direct peer connection)
- GUT coverage under `tests\godot\playfab\tests\`
- idempotent extension registration so duplicated synced `.gdextension` files do not spam duplicate singleton/class registration

### Not implemented yet

- custom non-Windows Game Saves UI callback/response wrappers are not yet exposed as a public Godot surface
- server/admin/title-secret PlayFab APIs are intentionally excluded from the client wrapper set
- PlayFab-native credential sign-in (email + password, PlayFab username + password, register a PlayFab user) is **not wrappable** in this addon: those entry points are compiled out (`#if 0`) of the GDK flavor of the PlayFab Core C SDK. Other platform logins (Google, Apple, Facebook, PSN, Nintendo, Game Center, Twitch) are gated to non-GDK `HC_PLATFORM` targets and are likewise unavailable here. See the sign-in coverage matrix in `spec\gdext-playfab.md` for the full picture.

## Party audio defaults

Set the mode on the config passed to `create_local_chat_control_async`, not just
the network or initialization config. The addon does not infer a shared DLL's
runtime platform from its compile target:

```gdscript
var config := PlayFabPartyConfig.new()
config.audio_device_default_mode = (
    PlayFabPartyConfig.AUDIO_DEVICE_DEFAULT_PLATFORM_USER
    if OS.has_feature("scarlett")
    else PlayFabPartyConfig.AUDIO_DEVICE_DEFAULT_SYSTEM
)
var result = await PlayFab.party.chat.create_local_chat_control_async(user, config)
if not result.ok:
    push_error(result.message)
```

`AUDIO_DEVICE_DEFAULT_AUTO` (`0`, the default) preserves legacy behavior:
`PlatformUserDefault` in `_GAMING_XBOX` builds, otherwise `SystemDefault`.
`AUDIO_DEVICE_DEFAULT_SYSTEM` (`1`) uses `SystemDefault` with null context.
`AUDIO_DEVICE_DEFAULT_PLATFORM_USER` (`2`) uses `PlatformUserDefault` and resolves
the owning Xbox-backed `PlayFabUser`'s decimal XUID internally through GDK,
including in `_GAMING_DESKTOP` builds. No raw identity config field is needed.
Custom-ID-only sessions cannot provide this identity.

Nonempty `audio_input` or `audio_output` overrides the mode with `Manual` for that
direction; both nonempty means no Xbox identity is required. An unsupported mode
fails with `party_invalid_options`; missing or unresolvable required identity
fails with `party_chat_control_create_failed`. Diagnostics do not include identity
values. Async creation snapshots the config and retains device contexts for the
control's lifetime. Repeated creation reuses an existing control without applying
new device settings; destroy and recreate to change them. SDK audio setup remains
best-effort and reports failures separately: successful creation is not evidence
of working capture/playback on hardware.

The C# facade exposes writable `AudioDeviceDefaultMode` and constants
`AUDIODEVICEDEFAULTAUTO`, `AUDIODEVICEDEFAULTSYSTEM`, and
`AUDIODEVICEDEFAULTPLATFORMUSER` on `GodotPlayFab.Types.PlayFabPartyConfig`.

## Runtime configuration

> **Where do I get a PlayFab title id?** Sign up at the
> [PlayFab developer portal](https://developer.playfab.com/) and follow
> [PlayFab — Game Manager quickstart](https://learn.microsoft.com/en-us/gaming/playfab/gamemanager/quickstart)
> to create your account, studio, and first title. The Title ID lives in
> Game Manager under **your title → Settings → API features**. For the
> broader product tour see [Microsoft Learn — PlayFab](https://learn.microsoft.com/en-us/gaming/playfab/)
> and the [PlayFab — Get started](https://learn.microsoft.com/en-us/gaming/playfab/get-started/) hub.
>
> For the full per-tutorial walkthrough — sign-in mode selection, the
> Game Manager fixtures required by each tutorial (the "Allow client
> to post player stats" statistic toggle, statistic-backed leaderboard,
> the Lobby and Party feature switches, the `CloudSaves` block in
> `MicrosoftGame.config`), and the `configure_playfab_test_title.ps1`
> helper — see [PlayFab title prerequisites](prerequisites.md).

The addon registers these Project Settings. Only the first two are read by `PlayFabRuntime::initialize()`; the other settings are consumed by the plugin bootstrap, embedded dispatch callback, or Party service.

| Setting | Default | Consumer | Notes |
|---|---|---|---|
| `playfab/runtime/title_id` | `""` | `PlayFabRuntime::initialize()` | Required PlayFab title id. |
| `playfab/runtime/endpoint` | `""` | `PlayFabRuntime::initialize()` | Optional; leave blank to derive `https://<titleid>.playfabapi.com`. |
| `playfab/runtime/initialize_on_startup` | `false` | `PlayFabBootstrap` autoload | When `true`, the autoload calls `PlayFab.initialize()` during `_ready` (parallels `gdk/runtime/initialize_on_startup`). PlayFab sign-in is **not** auto-driven — it requires a per-player key (`XboxUser` or custom id) and stays in title code. |
| `playfab/runtime/embed_dispatch` | `true` | extension frame callback | Auto-pumps `PlayFab.dispatch()` each process frame while initialized; disable only when you pump manually. |
| `playfab/runtime/singleton_name` | `"PlayFab"` | extension registration | Name the extension registers its Engine singleton under. See [Renaming the singleton](#renaming-the-singleton). |
| `playfab/party/local_udp_socket_bind_port` | `-1` | `PlayFab.party` | Valid range `-1..65535`. Leave `-1` for the SDK default; use `0` in same-host dev/CI to request an ephemeral UDP port and avoid Party bind collisions; use `1..65535` to pin a port. |

The `GodotPlayFab` editor plugin installs the `PlayFabBootstrap` autoload at `res://addons/godot_playfab/runtime/playfab_bootstrap.gd` when enabled, mirroring the `XboxBootstrap` pattern. Disabling the plugin removes the autoload again.

### Renaming the singleton

`playfab/runtime/singleton_name` controls the name the extension registers its Engine singleton under, for titles that need to avoid a collision with an existing global or prefer a project-specific name.

The extension reads the setting **once, at load time**, before any project script runs — so it must already be in `project.godot` (or an `override.cfg`) when Godot starts. Changing it at runtime has no effect until the next launch.

A configured name is rejected, with a warning, when it is blank, is not a valid ASCII identifier, or collides with an already-registered singleton. In those cases the extension stays registered as `PlayFab` so the addon never becomes unreachable.

Once renamed, the `PlayFab` global no longer resolves in GDScript. Look the singleton up by name instead:

```gdscript
var singleton_name: String = ProjectSettings.get_setting(
        "playfab/runtime/singleton_name", "PlayFab")
var playfab: Object = Engine.get_singleton(singleton_name)
var result = playfab.initialize()
```

The bundled `PlayFabBootstrap` autoload, the C# `PlayFab` facade, and the shared GUT test base all resolve the singleton this way, so they keep working across a rename with no further changes. They also verify the resolved object is really a `PlayFab` instance, so a configured name that happens to match an unrelated engine singleton (`Input`, say) falls back to the real runtime instead of silently binding to the wrong object.

`PlayFab.initialize()` / `PlayFab.shutdown()` may be cycled when returning to a title screen or changing test fixtures: shutdown tears down PlayFab Core, Services, Game Save Files, the shared task queue, and cached users, then a later initialize recreates them. The underlying Microsoft GDK `XGameRuntimeInitialize` reference is process-lifetime state, so the first successful runtime initialization acquires it and extension teardown releases it once. This mirrors `godot_gdk` and lets both addons coexist safely; each addon owns exactly one matching Microsoft GDK runtime reference.

## Public GDScript surface

- `PlayFab`
- `PlayFab.users`
- `PlayFab.game_saves`
- `PlayFab.leaderboards`
- `PlayFab.multiplayer`
- `PlayFab.party`
- `PlayFab.accounts`
- `PlayFab.catalog`
- `PlayFab.cloud_script`
- `PlayFab.entity_data`
- `PlayFab.events`
- `PlayFab.experimentation`
- `PlayFab.friends`
- `PlayFab.groups`
- `PlayFab.inventory`
- `PlayFab.localization`
- `PlayFab.player_data`
- `PlayFab.statistics`
- `PlayFab.title_data`
- `PlayFabGameSaves`
- `PlayFabMultiplayer`
- `PlayFabLobby`
- `PlayFabMatchTicket`
- `PlayFabParty`
- `PlayFabPartyNetwork`
- `PlayFabPartyPeer`
- `PlayFabUser`
- `PlayFabResult`

All PlayFab one-shot async methods return completion signals that you await directly. Each completion fires at most once with a `PlayFabResult`; embedded dispatch or explicit `PlayFab.dispatch()` delivers queued completions on the main thread. See [PlayFab async system](async-system.md) for the full lifecycle contract. `PlayFab.users` is intentionally cache/result-driven and does not expose user lifecycle signals.

Service methods use the common shape `service.method_async(playfab_user, request := {})`. The `request` dictionary uses snake_case versions of the PlayFab C SDK request fields, and successful response payloads are converted to Godot dictionaries and arrays. Operations that need an `XUserHandle` accept a signed-in `XboxUser` object in `request.user`; raw local ids are not accepted. The service contract test in `tests\godot\playfab\tests\test_api_services.gd` is the source of truth for the expected Godot-facing method matrix.

## Async shutdown lifecycle

`PlayFab.party.shutdown_async()` and `PlayFab.multiplayer.shutdown_async()` retain native async contexts and settle cancelled Party/lobby/matchmaking requests only after successful `PartyManager::Cleanup()` / `PFMultiplayerUninitialize()`. Reentrant shutdown waits until the current SDK state-change batch finishes. New operations fail while cleanup owns the service. Cleanup failure returns `party_cleanup_failed` / `multiplayer_cleanup_failed`, retains pending contexts, and blocks new work until a successful scoped shutdown retry.

Before Party emits any shutdown peer/network notification or pending result, it invalidates all retained network, endpoint, and chat handles together and clears its local-user registries. Even the first peer callback sees other retained networks detached and peers disconnected. Local-user release is blocked with `party_shutting_down` during these callbacks and after failed cleanup. Failed Cleanup preserves native ownership and initialized state without false terminal notifications.

These scoped calls do not shut down the root runtime, signed-in accounts, or saves. Titles should attempt graceful leaves within their own shared cleanup deadline, then use scoped shutdown if pending operations (including hidden native creates) do not drain. After success, reinitialize multiplayer services and recreate retained chat controls before a manual retry. `PlayFab.shutdown()` remains the separate application/account lifecycle operation.

Party hosting serializes native create completion before connect. Host/guest establishment failures roll back partial networks through leave/destruction or cleanup before completing the public error signal; failed rollback may therefore remain pending until scoped shutdown. `get_networks()` does not expose partial sessions. The first failure's code/HRESULT is preserved, with native `stage`, `party_error`, and asynchronous `state_change_result` in `result.data`. A missing pre-created chat control permits transport-only operation, but attachment failure of an existing control rolls back the join. A guest handshake-request send failure enters rollback. A host handshake-reply send failure emits a host-local error without announcing that guest as connected. A handshake the host rejects (entity mismatch with its sender endpoint, or endpoint entity unavailable) likewise leaves the guest awaiting its title-owned deadline.

**Establishment deadlines belong to the title**, including the wait for a handshake reply. The addon has no handshake timer or automatic retry. A host-local reply failure cannot notify the waiting guest, so a bare `await join_network_async()` can remain pending. Track the operation against the game's deadline and use scoped `party.shutdown_async()` when an unreturned join must be cancelled; this resets all networks owned by that Party service. Keep the loading/recovery state until cleanup confirms success, and permit manual retry afterward. Do not tear down an established host session merely because one guest reply could not be sent.

Both Party state-pump start and finish failures request a scoped reset and emit `party_error`; successful cleanup detaches wrappers and emits terminal network destruction. The bound network event values are stable at 1 through 6 (`STATE`, `PEER_JOINED`, `PEER_LEFT`, `DESCRIPTOR_UPDATED`, `DESTROYED`, `ERROR`), independently of the network-state enum. Use the bound constants; an ERROR event is not automatically a destroyed network.

The required offline `test_party_failures.gd` suite intercepts SDK dispatch and injects actual native completion records into production handlers. It needs test hooks enabled and never makes live calls; missing hooks fail the suite.

## Sample usage

```gdscript
if not PlayFab.is_initialized():
    var init_result = PlayFab.initialize()
    if not init_result.ok:
        push_warning(init_result.message)
        return

var gdk_user = GDK.users.get_primary_user()
if gdk_user == null:
    var add_user_result = await GDK.users.add_user_with_ui_async()
    if not add_user_result.ok:
        push_warning(add_user_result.message)
        return
    gdk_user = add_user_result.data

var sign_in_result = await PlayFab.users.sign_in_with_xuser_async(gdk_user)
if not sign_in_result.ok:
    push_warning(sign_in_result.message)
    return

var playfab_user = sign_in_result.data

var game_saves_result = await PlayFab.game_saves.add_user_with_ui_async(playfab_user)
if not game_saves_result.ok:
    push_warning(game_saves_result.message)
    return
print(game_saves_result.data)

var stats_result = await PlayFab.statistics.update_statistics_async(playfab_user, {
    "statistics": [
        {"name": "pong_score", "scores": ["42"]},
    ],
})
if not stats_result.ok:
    push_warning(stats_result.message)
```

Game Saves still requires an XBOX-backed PlayFab session because the PlayFab Game Saves C API needs a local user handle. Acquire a real `XboxUser` object and pass it to `PlayFab.users.sign_in_with_xuser_async(...)`; custom-ID users return `xbox_user_required` from Game Saves methods.

## Sign-in methods

Besides the Xbox (`sign_in_with_xuser_async`) and custom-id (`sign_in_with_custom_id_async`) flows, `PlayFab.users` exposes three token-based identity providers. Each one requires the title to authenticate the player with that platform first and forward the resulting token; the addon does not bundle any third-party SDK. The returned `PlayFabUser` is keyed by its PlayFab entity id (`local_id == 0`, empty `custom_id`).

```gdscript
# Steam — steam_ticket is a hex-encoded Steamworks session ticket.
# Pass ticket_is_service_specific = true when minted via GetAuthTicketForWebAPI("AzurePlayFab").
var steam_result = await PlayFab.users.sign_in_with_steam_async(steam_ticket, true, false)
if steam_result.ok:
    print(steam_result.data.entity_key)

# OpenID Connect — connection_id names the OIDC connection in PlayFab Game Manager;
# id_token is the JWT returned by the identity provider.
var oidc_result = await PlayFab.users.sign_in_with_open_id_connect_async("my-oidc-connection", id_token)
if not oidc_result.ok:
    push_warning(oidc_result.message)

# Battle.net — identity_token is the JWT returned by the Battle.net OAuth flow.
var battle_net_result = await PlayFab.users.sign_in_with_battle_net_async(identity_token)
if not battle_net_result.ok:
    push_warning(battle_net_result.message)
```

Validation failures resolve immediately with an error code (`invalid_steam_ticket`, `invalid_connection_id`, `invalid_id_token`, `invalid_identity_token`, or `not_initialized`). A well-formed but invalid/placeholder token still runs the full async request and surfaces a service error (`playfab_steam_sign_in_failed`, `playfab_open_id_connect_sign_in_failed`, or `playfab_battle_net_sign_in_failed`). PlayFab-native credential sign-in (email/username/register) is not available in the GDK SDK build; see the sign-in coverage matrix in `spec\gdext-playfab.md`.

## Leaderboard write path

For Godot clients, prefer the statistic-backed leaderboard path: write scores with `PlayFab.statistics.update_statistics_async()` after enabling **Allow client to post player stats**, then query the linked leaderboard through `PlayFab.leaderboards`. `PlayFab.leaderboards.submit_score_async()` is the direct LeaderboardsV2 update path; for non-statistic-backed leaderboards, treat that as server/trusted-backend work that uses a PlayFab developer secret key outside the Godot client. Never ship a PlayFab developer secret in a Godot project.

## Friend leaderboard sources

`PlayFab.leaderboards` preserves the original bool-based friend API and adds an
explicit source-selecting API:

```gdscript
# Ordinary source flags can be combined; Xbox requires an Xbox-backed user.
var steam_and_xbox := (
        PlayFabLeaderboards.FRIEND_SOURCE_STEAM
        | PlayFabLeaderboards.FRIEND_SOURCE_XBOX)
var result = await PlayFab.leaderboards.get_friend_leaderboard_with_sources_async(
        xbox_backed_user, "high_score", steam_and_xbox)
```

The source constants are `FRIEND_SOURCE_NONE` (`0`),
`FRIEND_SOURCE_STEAM` (`1`), `FRIEND_SOURCE_FACEBOOK` (`2`),
`FRIEND_SOURCE_XBOX` (`4`), `FRIEND_SOURCE_PSN` (`8`), and
`FRIEND_SOURCE_ALL` (`16`). Accepted masks are `0..15` plus standalone `16`;
unknown bits and `ALL` combined with any ordinary source return
`invalid_friend_sources`.

The compatibility method maps `include_xbox_friends = false` to `NONE` and
`true` to `XBOX`. See the
[leaderboard tutorial](../tutorials/playfab/02-leaderboard.md) for the runnable
PlayFab-only flow and [PlayFab prerequisites](prerequisites.md) for provider
configuration.

Steam, Facebook, and PSN source selection assumes the title and account were
already configured or linked for that provider. The request has no per-call
credential field for those providers. Steam titles can use the existing
`sign_in_with_steam_async` or account-linking flow before querying. Xbox is
different: any selection containing `FRIEND_SOURCE_XBOX`, plus
`FRIEND_SOURCE_ALL`, acquires an Xbox token and therefore requires a
`PlayFabUser` created by `sign_in_with_xuser_async`. A custom-ID or other
non-Xbox session receives `friend_leaderboard_xuser_not_found` instead of a
partial result.

## Multiplayer and Party notes

Lobby and matchmaking calls use the signed-in user's native PlayFab entity handle. Match tickets do not auto-join arranged lobbies; title code decides whether to pass the reported connection string to `join_arranged_lobby_async`. Failed lobby create/join completions are removed from `PlayFab.multiplayer.get_lobbies()` before their failure result is surfaced. If the native Multiplayer or Party state-change finish call fails, the addon emits `multiplayer_error` or `party_error`, resets that service to an uninitialized state, and requires a fresh `initialize_async()` before more calls.

### Premade-group matchmaking tickets

`PlayFabMatchmakingTicketConfig.members` contains local signed-in users on this
device. `members_to_match_with` is separate: it contains remote premade-group
entity keys shaped as `{"id": ..., "type": ...}`. Remote keys must be complete,
unique, and disjoint from the local users. Leaving the array empty preserves
ordinary matchmaking.

Size the queue accordingly: PlayFab rejects a ticket whose members already fill
the queue's `MaxMatchSize`, because there would be nobody left to match against.
A premade group of N players therefore needs a queue whose `MaxMatchSize` is
greater than N — a pair needs a 3+ player queue, not a 2-player one.

```gdscript
var config := PlayFabMatchmakingTicketConfig.new()
config.queue_name = "squads"  # MaxMatchSize > the premade group's size
config.timeout_seconds = 120
config.members_to_match_with = [friend_entity_key]

var created = await PlayFab.multiplayer.create_match_ticket_async(user, config)
if not created.ok:
	push_warning(created.message)
	return

var ticket: PlayFabMatchTicket = created.data
ticket.state_changed.connect(_on_ticket_changed)
_handle_ticket_status(ticket, ticket.status) # reconcile immediately
```

The remote player joins that same ticket with
`join_match_ticket_async(user, ticket_id, queue_name, local_members)`. The
native request begins in `STATUS_JOINING`; the completion succeeds only after
the service accepts the local users into the ticket. Acceptance is not a match:
the returned ticket continues through the ordinary matchmaking statuses.

The canonical status/event and level-triggered contract is documented on
`PlayFabMatchTicket`. In title code, connect `state_changed`, then reconcile
`ticket.status` immediately and on every event kind; do not wait for a replayed
edge. `ticket.members` remains local users only.

### Match-ticket cancellation

`cancel_async()` settles from the native ticket-completion record. Concurrent
calls share one pending cancellation, and a terminal status that arrives before
completion is only a cached level update. Cancellation can therefore lose a
race to matching:

```gdscript
var result = await ticket.cancel_async()
if not result.ok and result.code == "match_ticket_cancel_lost_race":
	var matched_ticket: PlayFabMatchTicket = result.data
	_handle_ticket_status(matched_ticket, matched_ticket.status)
elif not result.ok:
	push_warning(result.message)
```

Successful cancellation keeps `result.data == null`; a lost race carries the
matched ticket. Queue rejection, oversized ticket groups, authentication errors,
and service outages are identified from the forwarded
[`PlayFabResult.hresult`](../../addons/godot_playfab/doc_classes/PlayFabResult.xml),
not from a generic failed status or message text. See the canonical
[`PlayFabMatchTicket`](../../addons/godot_playfab/doc_classes/PlayFabMatchTicket.xml)
contract for terminal ordering and retained snapshots.

### Arranged-lobby initialization

`join_arranged_lobby_async` initializes a newly created arranged lobby from
`PlayFabLobbyJoinConfig`: capacity, access policy, owner migration, and the
PlayFab Lobby owner-only invitation restriction. The invitation field is
compile-time edition-gated; see the canonical `PlayFabLobbyJoinConfig` class
documentation for its older-GDK `false`/`true` behavior. Ordinary
`join_lobby_async` ignores all four arranged-only fields.

```gdscript
var config := PlayFabLobbyJoinConfig.new()
config.max_member_count = 4                                          # this game mode holds 4
config.access_policy = PlayFabLobbyConfig.ACCESS_POLICY_PRIVATE
config.owner_migration_policy = PlayFabLobbyConfig.OWNER_MIGRATION_AUTOMATIC
config.restrict_invites_to_lobby_owner = false

var join_result = await PlayFab.multiplayer.join_arranged_lobby_async(user, connection_string, config)
if not join_result.ok:
	push_warning(join_result.message)
	return
```

Leave a field unset to keep its default and use its `clear_*()` method to return
to that default. `has_*()` reports assignment, including explicit zero or
`false`; it does not report whether the compiled GDK supports `true`.

Only the first successful joiner's values initialize a newly created arranged
lobby. Later joiners do not reconfigure it.

### Party chat-control reset

Leaving a Party network retains its reusable local chat control. A full reset uses one checked, awaited sequence: leave the network, destroy the local control, explicitly recreate it, then join the existing still-hosted network. Native destruction failures report `party_resource_not_ready`; shutdown cancellation reports `cancelled`. A timeout is not success.

```gdscript
var leave_result = await network.leave_async()
if not leave_result.ok:
	push_warning(leave_result.message)
	return

var destroy_result = await PlayFab.party.chat.destroy_local_chat_control_async(user)
if not destroy_result.ok:
	push_warning(destroy_result.message)
	return

var create_result = await PlayFab.party.chat.create_local_chat_control_async(user, config)
if not create_result.ok:
	push_warning(create_result.message)
	return

var join_result = await PlayFab.party.join_network_async(user, descriptor, config)
if not join_result.ok:
	push_warning(join_result.message)
	return
```

Lobby and member property update dictionaries use [String] or [StringName] values; on `PlayFabLobby.set_properties_async()` / `set_search_properties_async()` / `set_member_properties_async()`, a `null` value deletes that key through the SDK's native delete representation while omitted keys stay unchanged. Initial create/join property dictionaries accept [String]/[StringName] values only (null is rejected).

Lobby settings other than properties are changed through `PlayFabLobby.post_update_async(PlayFabLobbyUpdateConfig)`, which batches membership lock, access policy, member capacity, owner-only invites, ownership transfer, and both property buckets into a single service round trip. Fields on `PlayFabLobbyUpdateConfig` are presence-tracked, so assigning `false` or an enum value of `0` is still sent; `clear_<field>()` reverts a field to "unchanged". Unlike `create_lobby_async`, which clamps capacity, `post_update_async` rejects out-of-range or below-occupancy `max_member_count` with `invalid_update` rather than applying a different capacity than requested.

```gdscript
var mp_result = await PlayFab.multiplayer.initialize_async()
if not mp_result.ok:
    push_warning(mp_result.message)
    return

var lobby_config := PlayFabLobbyConfig.new()
lobby_config.access_policy = PlayFabLobbyConfig.ACCESS_POLICY_PUBLIC
lobby_config.search_properties = {"string_key1": "duos"}

var lobby_result = await PlayFab.multiplayer.create_lobby_async(playfab_user, lobby_config)
if lobby_result.ok:
    var lobby: PlayFabLobby = lobby_result.data
    print("Join with: ", lobby.get_connection_string())
    await lobby.set_properties_async({"score": "42", "round": "1"})
    await lobby.set_properties_async({"score": null}) # deletes score; round is unchanged

    # Seal the lobby and advertise the new state in one round trip.
    var update := PlayFabLobbyUpdateConfig.new()
    update.membership_lock = PlayFabLobbyUpdateConfig.MEMBERSHIP_LOCK_LOCKED
    update.max_member_count = lobby.member_count
    update.search_properties = {"string_key1": "in_progress"}
    var update_result = await lobby.post_update_async(update).completed
    if not update_result.ok:
        push_warning(update_result.message)
```

`PlayFabLobby.state_changed` reports each category of a native lobby update separately, so an update batch that changes ownership, member connectivity, and properties at once emits one change per category instead of collapsing to a single kind. `MEMBER_CONNECTION_CHANGED` is emitted in addition to `MEMBER_UPDATED`, and `SEARCH_PROPERTIES_UPDATED` / `CONFIGURATION_UPDATED` cover changes that were previously dropped. `PlayFabLobbyMember.connection_status` distinguishes an offline member from one who actually left, and `PlayFabLobbyStateChange.reason` carries the SDK's `MEMBER_REMOVED_*` / `DISCONNECTING_*` reason. `DISCONNECTED` is an OK result only for a normal end of session (`DISCONNECTING_NO_LOCAL_MEMBERS`); every other disconnect reason — including `REASON_NONE`, which means no `DISCONNECTING` was seen first — surfaces a failed result so a dropped connection is not mistaken for a clean `leave_async()`. An update completion reports the kind matching what was posted: `PROPERTIES_UPDATED`, `SEARCH_PROPERTIES_UPDATED`, `CONFIGURATION_UPDATED`, or `UPDATE_COMPLETED` for a batched `post_update_async`.

Use `tools\configure_playfab_test_title.ps1` with a PlayFab developer secret in `PLAYFAB_DEVELOPER_SECRET_KEY` to provision a sandbox title for live coverage. The script creates the custom-ID smoke account, Multiplayer worker accounts, a two-player matchmaking queue keyed by a `run_id` equality rule, leaderboard/statistic definitions, service fixture accounts, title/publisher/player data keys, a catalog draft item, and a title-data marker describing those resources.

## Testing this addon

`godot_playfab` is exercised by the `tests\godot\playfab\` host. The host covers the root singleton, class registration, runtime initialization, PlayFab user wrappers, Game Saves services, leaderboard services (including friend-source binding metadata, validation, and actual request snapshots), API service contracts, Multiplayer service contracts, Party public-surface contract, validation/error paths, and live custom-ID/Game Saves/leaderboard flows through files such as `tests\godot\playfab\tests\test_game_saves_live.gd`, `tests\godot\playfab\tests\test_leaderboards_live.gd`, `tests\godot\playfab\tests\test_api_services.gd`, `tests\godot\playfab\tests\test_multiplayer_contract.gd`, `tests\godot\playfab\tests\test_party.gd`, and `tests\godot\playfab\tests\test_validation_walk.gd`.

Default runs keep live prerequisites pending when a developer machine is not configured for PlayFab sign-in. The sandbox title currently used for repo live validation is `10D176`. Before the first live run against a title, configure the title with a developer secret key stored in an environment variable:

```powershell
$env:PLAYFAB_DEVELOPER_SECRET_KEY = "<developer-secret-key>"
pwsh -NoLogo -NoProfile -ExecutionPolicy Bypass -File .\tools\configure_playfab_test_title.ps1
```

The setup script defaults to title `10D176`, reads `PLAYFAB_DEVELOPER_SECRET_KEY` from the process, user, or machine environment without printing it, creates the `godot-gdk-ext-live-smoke` custom-ID account used by `create_account=false` live tests, creates the `godot-gdk-ext-live-smoke-multiplayer-host/client/observer` worker accounts used by multi-client Lobby tests, creates or validates the `godot_gdk_ext_live_smoke_queue` matchmaking queue with a `run_id` equality rule, creates or validates the `wave4_settle_smoke` leaderboard definition, prepares API-service fixture accounts, title/publisher/player data keys, statistics, and catalog draft items, and writes a title-data marker. Lobby search keys do not require title setup; the live Multiplayer runner uses PlayFab's reserved `string_key1`/`number_key1` search properties.

Live tests run with `-Live` and require a PlayFab title id plus a pre-existing custom id. You can provide them as runner parameters:

```powershell
pwsh -NoLogo -NoProfile -ExecutionPolicy Bypass -File .\tools\run_all_tests.ps1 -Hosts tests\godot\playfab -Live -PlayFabTitleId "10D176" -PlayFabCustomId "godot-gdk-ext-live-smoke" -PlayFabMatchmakingQueue "godot_gdk_ext_live_smoke_queue"
```

The runner forwards those values only to child processes as `PLAYFAB_TITLE_ID`, `PLAYFAB_CUSTOM_ID`, and `PLAYFAB_MULTIPLAYER_MATCH_QUEUE`; the PlayFab test base applies the title id to `playfab/runtime/title_id` and uses the custom id for `create_account=false` sign-in. The Multiplayer runner derives worker accounts from `PLAYFAB_CUSTOM_ID` as `<custom-id>-multiplayer-host/client/observer` unless `PLAYFAB_MULTIPLAYER_CUSTOM_ID_PREFIX` overrides the prefix. The developer secret key is only consumed by `tools\configure_playfab_test_title.ps1`, not by Godot test processes. Project settings (`playfab/runtime/title_id`, `playfab/tests/custom_id`) and the `PLAYFAB_CUSTOM_ID` environment variable remain supported for manual runs. Friend leaderboard reads run in the read-only `-Live` tier; optional provider fixtures use `PLAYFAB_TEST_FRIEND_SOURCES` and `PLAYFAB_TEST_FRIEND_ENTITY_IDS` and fail strictly once selected. Persistent writes, including leaderboard submissions and the PlayFab Multiplayer multi-client lobby smoke, remain behind `-AllowLiveWrites`, so run that tier only against a personal sandbox title. Once selected, leaderboard read-after-write checks poll up to `playfab/tests/leaderboard_settle_msec` and fail when the service does not converge within that budget. The live Multiplayer orchestration uses three worker processes and covers lobby creation, search isolation, private lobby discovery behavior, invalid joins, three-member snapshots, member/lobby property propagation, leave/rejoin behavior, owner migration, and cleanup; when `-PlayFabMatchmakingQueue` or `PLAYFAB_MULTIPLAYER_MATCH_QUEUE` is set it also covers match ticket create/cancel, two-player match completion, explicit arranged-lobby joins, and arranged-lobby cleanup.

The PlayFab host uses custom-ID sign-in for default coverage. By default, CMake also mirrors `godot_gdk` into `tests\godot\playfab` so optional XBOX-backed compatibility tests can call `ensure_gdk_primary_user_for_playfab()`. Configure with `-DGODOT_PLAYFAB_TEST_HOST_WITH_GDK=OFF` to omit that mirror; Microsoft GDK-backed helpers skip cleanly when the addon is not present.

Run the standard pipeline from the repository root:

```powershell
pwsh -NoLogo -NoProfile -ExecutionPolicy Bypass -File .\tools\run_all_tests.ps1
```

See [`gdk/sample-and-tests.md`](../gdk/sample-and-tests.md) for the orchestrator stages, env vars, live-test safety model, baselines, cleanup pointer, and troubleshooting links.

## Reference

- [`async-system.md`](async-system.md) — PlayFab completion, dispatch, and shutdown contract
- [`gdk/sample-and-tests.md`](../gdk/sample-and-tests.md) — repo-wide test pipeline
- [`troubleshooting.md#tests`](../troubleshooting.md#tests) — common test issues
