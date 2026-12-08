# PlayFab Lobby and Matchmaking GDExtension Spec

## Overview

This document defines the planned Godot-facing PlayFab Multiplayer lobby and matchmaking surface for the `godot_playfab` addon.

The design intentionally keeps PlayFab Multiplayer separate from PlayFab Party. `PlayFab.multiplayer` owns lobby discovery, lobby membership, lobby properties, matchmaking tickets, arranged-lobby joins, and PlayFab Multiplayer handle cleanup. Party transport remains owned by `PlayFab.party` / `PlayFabPartyPeer` as described in `spec\gdext-playfab-party.md`; title code composes the two by storing or reading title-owned lobby properties such as a Party descriptor.

## Design goals

1. **Single root singleton** - expose lobby and matchmaking through `PlayFab.multiplayer`, not a second engine singleton.
2. **Entity-handle APIs only** - public calls accept a signed-in `PlayFabUser`, and native calls use that user's internal `PFEntityHandle`. Do not rebuild operations from public entity-key snapshots or entity tokens.
3. **Separation from Party** - lobby and matchmaking APIs never create Party networks, Party peers, or Party chat controls.
4. **Passive matchmaking completion** - completed match tickets report match metadata and the arranged-lobby connection string; the addon must not auto-join the arranged lobby.
5. **Godot-native async and state** - one-shot requests return completion `Signal` values with `PlayFabResult`; ongoing lobby and ticket updates are connectable state signals on persistent wrapper objects.
6. **Stable snapshots** - wrapper getters return cached Godot-friendly snapshots that are updated before state-change signals are emitted.

## Scope

| Domain | Included | Notes |
| --- | --- | --- |
| PlayFab Multiplayer runtime | Yes | `PFMultiplayerInitialize`, dispatch registration, shutdown cleanup |
| Lobby create/join/search/leave | Yes | `PlayFabLobby` wrappers and stable snapshots |
| Lobby property/member updates | Yes | async updates with visible failures |
| Lobby invites | Yes | surfaced as `PlayFabLobbyInvite` and service-level notifications |
| Matchmaking tickets | Yes | create, status updates, cancel, completed match metadata |
| Arranged lobby join | Yes | explicit title-requested call using a connection string from a completed ticket |
| Party transport | No | see `spec\gdext-playfab-party.md` |
| Cross-service Party-lobby helpers | No | no `create_party_lobby_async()` or `join_party_lobby_async()` helper |
| Auto-join after match | No | completed ticket does not join or create the arranged lobby |

## Public API summary

### Root service

`PlayFab.multiplayer` returns a `PlayFabMultiplayer` service object under the existing `PlayFab` singleton.

```gdscript
class_name PlayFabMultiplayer
extends RefCounted

signal state_changed(change: PlayFabMultiplayerStateChange)
signal invite_received(invite: PlayFabLobbyInvite)
signal multiplayer_error(result: PlayFabResult)

func is_initialized() -> bool
func initialize_async(config: PlayFabMultiplayerConfig = null) -> Signal
func shutdown_async() -> Signal

func create_lobby_async(user: PlayFabUser, config: PlayFabLobbyConfig = null) -> Signal
func join_lobby_async(user: PlayFabUser, connection_string: String, config: PlayFabLobbyJoinConfig = null) -> Signal
func join_arranged_lobby_async(user: PlayFabUser, connection_string: String, config: PlayFabLobbyJoinConfig = null) -> Signal
func find_lobbies_async(user: PlayFabUser, search: PlayFabLobbySearchConfig = null) -> Signal

func create_match_ticket_async(user: PlayFabUser, config: PlayFabMatchmakingTicketConfig) -> Signal
func join_match_ticket_async(user: PlayFabUser, ticket_id: String, queue_name: String, local_members: Array = []) -> Signal

func get_lobbies() -> Array[PlayFabLobby]
func get_lobby(lobby_id: String) -> PlayFabLobby
func get_match_tickets() -> Array[PlayFabMatchTicket]
```

### Completion payloads

| Method | `PlayFabResult.data` |
| --- | --- |
| `initialize_async()` / `shutdown_async()` | `null` |
| `create_lobby_async()` / `join_lobby_async()` / `join_arranged_lobby_async()` | `PlayFabLobby` |
| `find_lobbies_async()` | `PlayFabLobbySearchResult` |
| `PlayFabLobby.set_properties_async()` / `PlayFabLobby.set_member_properties_async()` | `null`, unless implementation chooses to return a refreshed `PlayFabLobby` |
| `PlayFabLobby.post_update_async()` / `PlayFabLobby.set_search_properties_async()` / `PlayFabLobby.set_membership_lock_async()` | `null` |
| `create_match_ticket_async()` / `join_match_ticket_async()` / `PlayFabMatchTicket.refresh_async()` | `PlayFabMatchTicket` |
| `PlayFabMatchTicket.cancel_async()` | `null` on successful cancellation; the matched `PlayFabMatchTicket` for `match_ticket_cancel_lost_race`; the terminal ticket on forwarded native failure |

Immediate validation failures still return an already-completed `Signal` containing a failed `PlayFabResult`.

## Native API mapping

All user-owned calls validate `PlayFabUser::get_entity_handle()` and use the newer `PFEntityHandle` overloads. A missing entity handle is an invalid-user error; the implementation must not fall back to `PFEntityKey` plus entity-token overloads.

| GDScript API | Native ownership / calls | Completion gate |
| --- | --- | --- |
| `initialize_async(config)` | `PFMultiplayerInitialize(...)`; attach lobby/matchmaking state processing to PlayFab runtime dispatch | PlayFab Multiplayer initialized and ready to process state changes |
| `shutdown_async()` | Cancel tracked tickets, leave tracked lobbies, reject new Multiplayer work, release handles, `PFMultiplayerUninitialize(...)`, then free deferred async contexts | Tracked resources settle or shutdown generation closes |
| `create_lobby_async(user, config)` | `PFMultiplayerCreateAndJoinLobby(...)` entity-handle overload | create/join completed state; `PlayFabLobby` snapshot populated |
| `join_lobby_async(user, connection_string, config)` | `PFMultiplayerJoinLobbyWithEntityHandle(...)` using a lobby connection string | join completed state; `PlayFabLobby` snapshot populated |
| `join_arranged_lobby_async(user, connection_string, config)` | `PFMultiplayerJoinArrangedLobby(...)` entity-handle overload using caller-provided arranged-lobby connection string; `config` initializes `maxMemberCount`, `accessPolicy`, `ownerMigrationPolicy`, and edition-supported `restrictInvitesToLobbyOwner` | arranged-lobby join completed state; `PlayFabLobby` snapshot populated |
| `find_lobbies_async(user, search)` | `PFMultiplayerFindLobbies(...)` entity-handle overload | find completed state; stable search summaries populated |
| `PlayFabLobby.set_properties_async(properties)` | PFLobby update/post-update API for lobby properties | `PROPERTIES_UPDATED` completion state; cached lobby snapshot refreshed |
| `PlayFabLobby.post_update_async(update)` | `PFLobbyPostUpdateWithEntityHandle(...)` with a `PFLobbyDataUpdate` carrying only the assigned fields | `UPDATE_COMPLETED` completion state; cached lobby snapshot refreshed |
| `PlayFabLobby.set_search_properties_async(...)` / `set_membership_lock_async(...)` | Same as `post_update_async`, with a single field assigned | `SEARCH_PROPERTIES_UPDATED` / `CONFIGURATION_UPDATED` completion state; cached lobby snapshot refreshed |
| `PlayFabLobby.get_membership_lock()` / `get_access_policy()` / `get_owner_migration_policy()` / `get_restrict_invites_to_lobby_owner()` | `PFLobbyGetMembershipLock` / `PFLobbyGetAccessPolicy` / `PFLobbyGetOwnerMigrationPolicy` / `PFLobbyGetRestrictInvitesToLobbyOwner` during snapshot refresh | cached at every snapshot refresh; no async call |
| `PlayFabLobbyMember.get_connection_status()` | `PFLobbyGetMemberConnectionStatus(...)` during snapshot refresh | cached at every snapshot refresh; no async call |
| `PlayFabLobby.set_member_properties_async(properties)` | PFLobby update/post-update API for the local member associated with the lobby's entity handle | member update completed state; cached member snapshot refreshed |
| `create_match_ticket_async(user, config)` | `PFMultiplayerCreateMatchmakingTicketWithEntityHandles(...)` using local requester/configured entity handles plus `membersToMatchWith` remote entity keys | ordinary readiness requires a non-empty ticket id; terminal snapshots wait for `TicketCompleted`, which preserves native failure HRESULTs |
| `join_match_ticket_async(user, ticket_id, queue_name, local_members)` | `PFMultiplayerJoinMatchmakingTicketFromIdWithEntityHandles(...)` using the same local-member/attribute rules as create | ordinary readiness requires a non-empty id and an accepted waiting status; terminal snapshots wait for `TicketCompleted` |
| `PlayFabMatchTicket.refresh_async()` | `PFMatchmakingTicketGetStatus(...)` / `PFMatchmakingTicketGetMatch(...)` snapshot refresh | diagnostic refresh only; normal progress is push-driven |
| `PlayFabMatchTicket.cancel_async()` | `PFMatchmakingTicketCancel(...)` | coalesced cancellation settles from `TicketCompleted`; a terminal status/completion gap attaches without another native cancel |

Native handles returned synchronously by create/join/find/ticket calls are provisional implementation details. Public wrappers may be allocated for bookkeeping, but externally visible state remains creating, joining, searching, matching, or equivalent until the corresponding completed state change succeeds.

Shutdown is cancellation-first: pending lobby and ticket signals complete with cancelled `PlayFabResult`s from a stable snapshot, re-entrant handlers cannot start new Multiplayer SDK work, native teardown is deferred until any active Multiplayer state-change batch has unwound, and the native async context storage is not freed until after `PFMultiplayerUninitialize(...)` returns.

## Lobby model

`PlayFabLobby` wraps a `PFLobby` handle and exposes stable snapshots.

```gdscript
class_name PlayFabLobby
extends RefCounted

signal state_changed(change: PlayFabLobbyStateChange)

var lobby_id: String
var connection_string: String
var owner_entity_key: Dictionary
var max_member_count: int
var member_count: int
var properties: Dictionary
var search_properties: Dictionary
var members: Array[PlayFabLobbyMember]
var access_policy: int
var owner_migration_policy: int
var membership_lock: int
var restrict_invites_to_lobby_owner: bool
var disconnecting_reason: int

func get_lobby_id() -> String
func get_connection_string() -> String
func get_owner_entity_key() -> Dictionary
func get_members() -> Array[PlayFabLobbyMember]
func get_properties() -> Dictionary
func get_search_properties() -> Dictionary
func get_access_policy() -> int
func get_owner_migration_policy() -> int
func get_membership_lock() -> int
func get_restrict_invites_to_lobby_owner() -> bool
func get_disconnecting_reason() -> int
func is_owner(user: PlayFabUser) -> bool
func is_disconnected() -> bool
func find_member(entity_key: Dictionary) -> PlayFabLobbyMember
func set_properties_async(properties: Dictionary) -> Signal
func set_search_properties_async(search_properties: Dictionary) -> Signal
func set_membership_lock_async(membership_lock: int) -> Signal
func post_update_async(update: PlayFabLobbyUpdateConfig) -> Signal
func set_member_properties_async(properties: Dictionary) -> Signal
func force_remove_member_async(target_entity_key: Dictionary, prevent_rejoin: bool) -> Signal
func leave_async() -> Signal
```

Lobby updates are object-scoped. When a lobby state change arrives, the addon updates the cached snapshot before emitting `PlayFabLobby.state_changed(change)`. The MLP also emits `PlayFab.multiplayer.state_changed(change)` as an aggregate signal for titles that prefer one service-level subscription. `PlayFabLobby.set_member_properties_async()` is local-member-only; after a successful local write, the addon eagerly patches that local member's snapshot before settling the completion signal and emitting `MEMBER_UPDATED`, because the native SDK may only report remote member-property changes through SDK-driven update callbacks.

`post_update_async(update)` is the general lobby-update entry point; `set_properties_async`, `set_search_properties_async`, and `set_membership_lock_async` are thin single-field shims over it. Batching matters: a title that needs to lock membership, shrink capacity, and flip a search property at match start posts one `PlayFabLobbyUpdateConfig` so the lobby is never observable in a half-updated state.

Update validation is deliberately stricter than create validation. `create_lobby_async` clamps `max_players` into `[2, 128]`; `post_update_async` refuses out-of-range or below-occupancy capacity with `invalid_update` instead, because silently rewriting a shrink that would evict members is worse than failing. No client-side owner check is applied: the native SDK permits a non-owner to claim `new_owner_entity_key` under manual or disabled owner migration, so ownership is enforced by the service.

`force_remove_member_async(target_entity_key, prevent_rejoin)` maps to `PFMultiplayerForceRemoveMemberFromLobby`. The service enforces the owner-only rule; a rejected call completes with `lobby_force_remove_failed`. The addon fails the call immediately with `invalid_target` when the key is malformed or names the local user (use `leave_async()`), and with `invalid_lobby` when the lobby is detached. The service confirms the removal through the normal `MEMBER_REMOVED` state change. This removes Lobby membership only. It does not evict the member from a Party network and it is not a title-wide ban.

```gdscript
var result = await lobby.force_remove_member_async(member.entity_key, true)
if not result.ok:
    push_warning(result.code)
```

### Lobby configs

```gdscript
class_name PlayFabLobbyConfig
extends RefCounted

var max_players: int = 8
var access_policy: PlayFabLobbyConfig.AccessPolicy = PlayFabLobbyConfig.ACCESS_POLICY_PRIVATE
var owner_migration_policy: PlayFabLobbyConfig.OwnerMigrationPolicy = PlayFabLobbyConfig.OWNER_MIGRATION_AUTOMATIC
var search_properties: Dictionary = {}
var lobby_properties: Dictionary = {}
var member_properties: Dictionary = {}
```

```gdscript
class_name PlayFabLobbyUpdateConfig
extends RefCounted

var membership_lock: int = PlayFabLobbyUpdateConfig.MEMBERSHIP_LOCK_UNLOCKED
var access_policy: int = PlayFabLobbyUpdateConfig.ACCESS_POLICY_PRIVATE
var max_member_count: int = 0
var restrict_invites_to_lobby_owner: bool = false
var new_owner_entity_key: Dictionary = {}
var search_properties: Dictionary = {}
var lobby_properties: Dictionary = {}

func is_empty() -> bool
# Plus has_<field>() / clear_<field>() for every field above.
```

Every field is presence-tracked rather than value-tracked. Assigning a field marks it present; `clear_<field>()` returns it to "unchanged". This is required, not stylistic: `restrict_invites_to_lobby_owner = false` and `membership_lock = MEMBERSHIP_LOCK_UNLOCKED` are both legitimate values a title must be able to send, and a sentinel-value scheme cannot distinguish them from "leave alone". It also maps directly onto `PFLobbyDataUpdate`, whose optional fields are all pointers.

`restrict_invites_to_lobby_owner` requires the April 2026 GDK (`260400`+). On older editions, posting an update that assigns it fails with `unsupported_on_gdk_edition`.

```gdscript
class_name PlayFabLobbyJoinConfig
extends RefCounted

var member_properties: Dictionary = {}

# Arranged joins only. join_lobby_async() ignores these four.
var max_member_count: int = 8                                          # 2..128
var access_policy: int = PlayFabLobbyConfig.ACCESS_POLICY_PRIVATE
var owner_migration_policy: int = PlayFabLobbyConfig.OWNER_MIGRATION_AUTOMATIC
var restrict_invites_to_lobby_owner: bool = false

func has_max_member_count() -> bool
func clear_max_member_count() -> void
func has_access_policy() -> bool
func clear_access_policy() -> void
func has_owner_migration_policy() -> bool
func clear_owner_migration_policy() -> void
func has_restrict_invites_to_lobby_owner() -> bool
func clear_restrict_invites_to_lobby_owner() -> void
```

`join_arranged_lobby_async()` initializes a newly created lobby from these four
fields; later joiners do not reconfigure it. The three scalar fields always
resolve to a native value. The invitation bool defaults to `false`, and older
GDK builds reject only an explicit `true`. The canonical defaults, presence
contract, compile-time edition gate, and invitation-surface distinction live in
`addons/godot_playfab/doc_classes/PlayFabLobbyJoinConfig.xml`.

Titles should set capacity at join time instead of shrinking the lobby after
joining, which reopens a join race. Invalid input is rejected, never clamped:
out-of-range `max_member_count`, or a policy value outside the bound constants,
fails with `E_INVALIDARG` and `PlayFabResult.code = "invalid_arranged_lobby_config"`.
Validation runs before the values are narrowed or converted, because the
`to_lobby_*` converters map unrecognized input onto a default instead of
reporting it. The native server-owned migration policy is not a legal
client-arranged value and is intentionally not bound.

Only the first successful joiner's values initialize a newly created arranged
lobby. Later joiners' values do not update an existing lobby. All
participants in an arrangement should supply identical settings; the addon
forwards each local call and does not reconcile conflicts or reconfigure an
existing arranged lobby.

`join_lobby_async()` neither applies nor validates these four fields.

```gdscript
class_name PlayFabLobbySearchConfig
extends RefCounted

var filter: String = ""
var order_by: String = ""
var max_results: int = 10
var friends_filter: PlayFabLobbySearchFriendsFilter = null
```

```gdscript
class_name PlayFabLobbySearchFriendsFilter
extends RefCounted

var include_steam_friends: bool = false
var include_facebook_friends: bool = false
var xbox_friends_token: String = "" # secret: not saved, not logged
```

When `friends_filter` is set, the addon fills `PFLobbySearchFriendsFilter` and the search returns only lobbies owned by friends of the searching user. PlayFab friends are always included; the fields add external-platform friends. Each `PlayFabLobbySummary.friends` then lists the matching friends' entity keys. The Xbox token is a secret: it is not saved with the object and it is not written to logs, errors, or `to_string()` output.

### Lobby payload wrappers

```gdscript
class_name PlayFabLobbyMember
extends RefCounted

var user_id: String
var entity_key: Dictionary
var properties: Dictionary
var is_local: bool
var connection_status: int

func get_user_id() -> String
func get_entity_key() -> Dictionary
func get_properties() -> Dictionary
func is_local_member() -> bool
func get_connection_status() -> int
```

`connection_status` is `CONNECTION_STATUS_NOT_CONNECTED` or `CONNECTION_STATUS_CONNECTED`, mirroring `PFLobbyMemberConnectionStatus`. Membership and connectivity are distinct: a member who drops offline stays in `members` with a not-connected status until the service actually removes them, so titles must read this rather than inferring liveness from presence in the member list.

```gdscript
class_name PlayFabLobbyInvite
extends RefCounted

var lobby_id: String
var connection_string: String
var sender_user_id: String
var sender_entity_key: Dictionary
var invite_uri: String
var properties: Dictionary

func get_lobby_id() -> String
func get_connection_string() -> String
func get_sender_user_id() -> String
func get_sender_entity_key() -> Dictionary
func get_invite_uri() -> String
func get_properties() -> Dictionary
```

```gdscript
class_name PlayFabLobbySearchResult
extends RefCounted

var lobbies: Array[PlayFabLobbySummary]
var continuation_token: String

func get_lobbies() -> Array[PlayFabLobbySummary]
func get_continuation_token() -> String
```

```gdscript
class_name PlayFabLobbySummary
extends RefCounted

var lobby_id: String
var connection_string: String
var owner_entity_key: Dictionary
var max_member_count: int
var member_count: int
var search_properties: Dictionary
var lobby_properties: Dictionary
var friends: Array # entity keys; empty unless friends_filter was set

func get_lobby_id() -> String
func get_connection_string() -> String
func get_owner_entity_key() -> Dictionary
func get_search_properties() -> Dictionary
func get_lobby_properties() -> Dictionary
```

### Lobby state changes

```gdscript
class_name PlayFabLobbyStateChange
extends RefCounted

var kind: int
var lobby: PlayFabLobby
var result: PlayFabResult
var member: PlayFabLobbyMember
var invite: PlayFabLobbyInvite
var user: PlayFabUser
var properties: Dictionary
var reason: int
```

Recommended stable constants:

```gdscript
PlayFabLobby.MEMBER_ADDED                 # 1
PlayFabLobby.MEMBER_REMOVED               # 2
PlayFabLobby.MEMBER_UPDATED               # 3
PlayFabLobby.PROPERTIES_UPDATED           # 4
PlayFabLobby.OWNER_CHANGED                # 5
PlayFabLobby.DISCONNECTED                 # 6
PlayFabLobby.MEMBER_CONNECTION_CHANGED    # 7
PlayFabLobby.SEARCH_PROPERTIES_UPDATED    # 8
PlayFabLobby.CONFIGURATION_UPDATED        # 9
PlayFabLobby.DISCONNECTING                # 10
PlayFabLobby.UPDATE_COMPLETED             # 11
```

Values 1-6 are frozen; new kinds append from 7 so existing `match` statements in titles and samples keep working.

A native `PFLobbyUpdatedStateChange` batch can report several independent categories at once, so the dispatcher emits one change per category rather than picking a single winner. Owner, per-member, lobby-property, search-property, and configuration updates in the same batch each produce their own state change. `MEMBER_CONNECTION_CHANGED` is additive: a member whose connection status changed still emits `MEMBER_UPDATED` first, so listeners that only watch `MEMBER_UPDATED` are unaffected.

An update *completion* — the state change that carries the `PlayFabResult` for the posting client's own call — reports the kind that matches what was posted: `PROPERTIES_UPDATED` for `set_properties_async`, `SEARCH_PROPERTIES_UPDATED` for `set_search_properties_async`, `CONFIGURATION_UPDATED` for `set_membership_lock_async`, and `UPDATE_COMPLETED` for a batched `post_update_async` whose contents are not reducible to one category. Completions are never relabelled as `PROPERTIES_UPDATED` for updates that touched no lobby properties.

`reason` carries the "why" the native SDK provides and the addon previously discarded:

```gdscript
PlayFabLobbyStateChange.REASON_NONE                   # -1, no reason applies

# on MEMBER_REMOVED
PlayFabLobby.MEMBER_REMOVED_LOCAL_USER_LEFT_LOBBY         # 0
PlayFabLobby.MEMBER_REMOVED_LOCAL_USER_FORCIBLY_REMOVED   # 1
PlayFabLobby.MEMBER_REMOVED_REMOTE_USER_LEFT_LOBBY        # 2

# on DISCONNECTING and DISCONNECTED
PlayFabLobby.DISCONNECTING_NO_LOCAL_MEMBERS           # 0
PlayFabLobby.DISCONNECTING_LOBBY_DELETED              # 1
PlayFabLobby.DISCONNECTING_CONNECTION_INTERRUPTION    # 2
PlayFabLobby.DISCONNECTING_LOBBY_SERVER_LEFT          # 3
```

`PFLobbyDisconnectedStateChange` carries no reason of its own, so the reason is cached on the lobby when `DISCONNECTING` arrives (while the native handle is still live) and replayed on `DISCONNECTED`. `DISCONNECTED` reports an OK result only for `DISCONNECTING_NO_LOCAL_MEMBERS` — the normal end of a session — and a failed `PlayFabResult` for every other reason, so a dropped connection is not indistinguishable from a clean `leave_async()`. `REASON_NONE` is treated as a failure too: it means no `DISCONNECTING` was observed before the disconnect, which is exactly the case where a clean shutdown cannot be proven.

A completed `leave_async()` is terminal for that lobby: the wrapper is untracked at `LeaveLobbyCompleted`, so any `Disconnecting` / `Disconnected` the SDK raises afterwards no longer resolves and cannot duplicate or reorder the notification the title already received. To keep that suppression from swallowing a late `Disconnecting`, the handler synthesizes one with `DISCONNECTING_NO_LOCAL_MEMBERS` when none has been seen yet. Listeners therefore always observe `DISCONNECTING` followed by `DISCONNECTED`, exactly once, whichever order the SDK uses.

## Matchmaking model

`PlayFabMatchTicket` wraps a PlayFab matchmaking ticket and exposes cached ticket and completed-match metadata.

```gdscript
class_name PlayFabMatchTicket
extends RefCounted

signal state_changed(change: PlayFabMatchTicketStateChange)

var ticket_id: String
var queue_name: String
var status: int
var members: Array[PlayFabUser] # local users only
var match_id: String
var arranged_lobby_connection_string: String
var match_details: PlayFabMatchDetails # null until the ticket is matched
var properties: Dictionary

func get_ticket_id() -> String
func get_queue_name() -> String
func get_status() -> int
func get_members() -> Array[PlayFabUser]
func get_match_id() -> String
func get_arranged_lobby_connection_string() -> String
func get_properties() -> Dictionary
func is_complete() -> bool
func is_cancelled() -> bool
func refresh_async() -> Signal
func cancel_async() -> Signal
```

The `arranged_lobby_connection_string` is copied from native `PFMatchmakingMatchDetails.lobbyArrangementString`. It is reported to title code as optional follow-up data. The addon must not call `join_arranged_lobby_async(...)` from ticket-completion handling.

`match_details` is a deep copy of `PFMatchmakingTicketGetMatch` output, made when the ticket reaches `STATUS_MATCHED`. `PlayFabMatchTicket.members` stays the local-user list; the matched roster is `match_details.members`.

```gdscript
class_name PlayFabMatchDetails
extends RefCounted

const PROTOCOL_TCP = 0
const PROTOCOL_UDP = 1

var match_id: String
var arranged_lobby_connection_string: String
var members: Array # [{entity_key, team_id, attributes, attributes_json}]
var region_preferences: PackedStringArray
var server_details: Dictionary # {fqdn, ipv4_address, region, ports: [{name, num, protocol}]}; empty when no server

func has_server_details() -> bool
```

If the ticket is matched but the SDK returns no match details, completion fails with `match_details_unavailable` and the event kind is `FAILED`.

```gdscript
func _on_ticket_changed(change: PlayFabMatchTicketStateChange) -> void:
    if change.kind == PlayFabMatchTicket.COMPLETED:
        var details := change.ticket.match_details
        for member in details.members:
            print(member.entity_key.id, " team=", member.team_id)
        if details.has_server_details():
            print(details.server_details.ipv4_address)
```

`status` is the raw native value and remains an `int`. Use the prefix-separated
status constants:

```gdscript
PlayFabMatchTicket.STATUS_CREATING            # 0
PlayFabMatchTicket.STATUS_JOINING             # 1
PlayFabMatchTicket.STATUS_WAITING_FOR_PLAYERS # 2
PlayFabMatchTicket.STATUS_WAITING_FOR_MATCH   # 3
PlayFabMatchTicket.STATUS_MATCHED             # 4
PlayFabMatchTicket.STATUS_CANCELLED           # 5
PlayFabMatchTicket.STATUS_FAILED              # 6
```

These are distinct from the event kinds `CREATED=100`,
`STATUS_CHANGED=101`, `COMPLETED=102`, `CANCELLED=103`, and `FAILED=104`.
Despite its name, `STATUS_CHANGED` is an event kind and must never be compared
to `ticket.status`.

### Matchmaking configs

```gdscript
class_name PlayFabMatchmakingTicketConfig
extends RefCounted

var queue_name: String = ""
var timeout_seconds: int = 120
var members: Array[PlayFabMatchmakingMember] = []
var members_to_match_with: Array[Dictionary] = []
```

```gdscript
class_name PlayFabMatchmakingMember
extends RefCounted

var user: PlayFabUser
var attributes: Dictionary = {}
```

`create_match_ticket_async(user, config)` uses the `user` argument as the local ticket owner/requester. If `config.members` is empty, the implementation creates a single local matchmaking member from that user's `PFEntityHandle` with empty attributes. If members are supplied, each local member supplies its own `PlayFabUser`, which is converted to its internal `PFEntityHandle`, plus per-member attributes. `members_to_match_with` is the remote premade group: each entry is an owned `{id, type}` entity-key Dictionary copied into `PFMatchmakingTicketConfiguration.membersToMatchWith`. Malformed, duplicate, or local-overlapping keys fail with `invalid_match_ticket_config`; empty sends count zero and a null pointer.

`join_match_ticket_async(user, ticket_id, queue_name, local_members)` uses the
same local-member conversion and requester auto-inclusion, but joins the
existing ticket through the entity-handle API. Blank identifiers fail with
`invalid_join_match_ticket`. The native call being queued is not acceptance.
The operation remains pending in `STATUS_JOINING`. Nonterminal readiness
succeeds at `STATUS_WAITING_FOR_PLAYERS` or `STATUS_WAITING_FOR_MATCH`.
Terminal snapshots wait for authoritative native completion; a successful
matched completion succeeds when `ticket_id` is non-empty.
Cancellation and failure complete with join-specific errors.

For ordinary nonterminal readiness, both create and join require a non-empty
`ticket_id`; until then, the provisional native handle stays internal. A
terminal native failure takes precedence over id/readiness checks and preserves
its HRESULT. Successful native cancellation returns `E_ABORT` with
`match_ticket_create_cancelled` or `match_ticket_join_cancelled`. Successful
matched completion can satisfy a still-pending factory only when the id is
non-empty. `PlayFabMatchTicket.members` always means this client's local users,
not `members_to_match_with` and not the completed match roster.

### Match ticket state changes

```gdscript
class_name PlayFabMatchTicketStateChange
extends RefCounted

var kind: int
var ticket: PlayFabMatchTicket
var result: PlayFabResult
var status: int
var match_id: String
var arranged_lobby_connection_string: String
```

Recommended stable constants:

```gdscript
PlayFabMatchTicket.CREATED
PlayFabMatchTicket.STATUS_CHANGED
PlayFabMatchTicket.COMPLETED
PlayFabMatchTicket.CANCELLED
PlayFabMatchTicket.FAILED
```

`addons/godot_playfab/doc_classes/PlayFabMatchTicket.xml` is the canonical
status/event, terminal lifecycle, cancellation, and level-triggered contract.
`TicketCompleted` settles create, then join, then cancel, emits the single
terminal notification, and permits destruction after the batch. A terminal
`TicketStatusChanged` only refreshes the cached level. A Canceled status wins
over the completion HRESULT because the SDK may complete requested cancellations
with `0x89236304`. The completion latch is checked before snapshot refresh, and
there is no watchdog; `PlayFabMultiplayer.shutdown_async()` (or a finish-failure
reset) is the fallback if the SDK never delivers completion.

## Example usage and Party composition

Lobby and matchmaking APIs should remain generic PlayFab Multiplayer surfaces. Title code can compose them with Party by storing a finalized Party descriptor in lobby properties, but the addon should not hide that composition behind a cross-service helper.

### Create a lobby and receive updates

```gdscript
func create_lobby(playfab_user: PlayFabUser) -> PlayFabLobby:
    var config := PlayFabLobbyConfig.new()
    config.max_players = 4
    config.access_policy = PlayFabLobbyConfig.ACCESS_POLICY_PUBLIC
    config.search_properties = {
        "string_key1": "duos"
    }
    config.lobby_properties = {
        "map": "arena"
    }
    config.member_properties = {
        "display_name": "Host"
    }

    var result = await PlayFab.multiplayer.create_lobby_async(playfab_user, config)
    if not result.ok:
        push_warning(result.message)
        return null

    var lobby: PlayFabLobby = result.data
    lobby.state_changed.connect(_on_lobby_state_changed)
    return lobby

func _on_lobby_state_changed(change: PlayFabLobbyStateChange) -> void:
    match change.kind:
        PlayFabLobby.MEMBER_ADDED:
            print("Member joined: ", change.member.get_entity_key().get_id())
        PlayFabLobby.MEMBER_REMOVED:
            match change.reason:
                PlayFabLobby.MEMBER_REMOVED_LOCAL_USER_FORCIBLY_REMOVED:
                    push_warning("You were removed from the lobby.")
                _:
                    print("Member left: ", change.member.get_entity_key().get_id())
        PlayFabLobby.MEMBER_CONNECTION_CHANGED:
            # Still a member, just offline. Hold the slot instead of dropping them.
            var connected := change.member.connection_status == PlayFabLobbyMember.CONNECTION_STATUS_CONNECTED
            print("%s is now %s" % [change.member.user_id, "online" if connected else "offline"])
        PlayFabLobby.PROPERTIES_UPDATED:
            print("Lobby properties: ", change.lobby.get_properties())
        PlayFabLobby.SEARCH_PROPERTIES_UPDATED:
            print("Search properties: ", change.lobby.get_search_properties())
        PlayFabLobby.CONFIGURATION_UPDATED:
            # change.properties carries only the fields that actually changed.
            print("Lobby configuration changed: ", change.properties)
        PlayFabLobby.DISCONNECTING:
            print("Lobby session ending, reason ", change.reason)
        PlayFabLobby.UPDATE_COMPLETED:
            # A batched post_update_async finished; change.result carries the outcome.
            print("Batched lobby update completed: ", change.result.ok)
        PlayFabLobby.DISCONNECTED:
            if not change.result.ok:
                push_warning("Lost the lobby: %s" % change.result.message)
```

### Update a lobby at match start

```gdscript
func lock_lobby_for_match(lobby: PlayFabLobby) -> void:
    # One post keeps the lobby from being observable half-updated: members never
    # see the search property flip before the lobby is actually sealed.
    var update := PlayFabLobbyUpdateConfig.new()
    update.membership_lock = PlayFabLobbyUpdateConfig.MEMBERSHIP_LOCK_LOCKED
    update.max_member_count = lobby.member_count
    update.search_properties = {"string_key1": "in_progress"}

    var result = await lobby.post_update_async(update).completed
    if not result.ok:
        push_warning("Could not lock the lobby: %s" % result.message)

func reopen_lobby(lobby: PlayFabLobby) -> void:
    var result = await lobby.set_membership_lock_async(PlayFabLobby.MEMBERSHIP_LOCK_UNLOCKED).completed
    if not result.ok:
        push_warning(result.message)

func hand_off_ownership(lobby: PlayFabLobby, new_owner: PlayFabLobbyMember) -> void:
    var update := PlayFabLobbyUpdateConfig.new()
    update.new_owner_entity_key = new_owner.entity_key
    var result = await lobby.post_update_async(update).completed
    if not result.ok:
        push_warning(result.message)
```

### Search and join a lobby

```gdscript
func find_and_join_lobby(playfab_user: PlayFabUser) -> PlayFabLobby:
    var search := PlayFabLobbySearchConfig.new()
    search.filter = "string_key1 eq 'duos'"
    search.max_results = 10

    var search_result = await PlayFab.multiplayer.find_lobbies_async(playfab_user, search)
    if not search_result.ok:
        push_warning(search_result.message)
        return null

    var summaries = search_result.data.get_lobbies()
    if summaries.is_empty():
        push_warning("No matching lobbies found.")
        return null

    var join_result = await PlayFab.multiplayer.join_lobby_async(
        playfab_user,
        summaries[0].get_connection_string()
    )
    if not join_result.ok:
        push_warning(join_result.message)
        return null

    var lobby: PlayFabLobby = join_result.data
    lobby.state_changed.connect(_on_lobby_state_changed)
    return lobby
```

### Start matchmaking and receive updates

```gdscript
func start_matchmaking(playfab_user: PlayFabUser) -> PlayFabMatchTicket:
    var config := PlayFabMatchmakingTicketConfig.new()
    config.queue_name = "default"
    config.timeout_seconds = 120

    var member := PlayFabMatchmakingMember.new()
    member.user = playfab_user
    member.attributes = {
        "skill": 12,
        "region": "westus"
    }
    config.members = [member]
    config.members_to_match_with = [
        {"id": friend_entity_id, "type": "title_player_account"},
    ]

    var result = await PlayFab.multiplayer.create_match_ticket_async(playfab_user, config)
    if not result.ok:
        push_warning(result.message)
        return null

    var ticket: PlayFabMatchTicket = result.data
    ticket.state_changed.connect(_on_match_ticket_state_changed)
    _handle_ticket_status(ticket, ticket.status)
    return ticket
```

```gdscript
func join_premade_ticket(
        playfab_user: PlayFabUser,
        ticket_id: String,
        queue_name: String) -> PlayFabMatchTicket:
    var result = await PlayFab.multiplayer.join_match_ticket_async(
        playfab_user,
        ticket_id,
        queue_name)
    if not result.ok:
        push_warning(result.message)
        return null

    var ticket: PlayFabMatchTicket = result.data
    ticket.state_changed.connect(_on_match_ticket_state_changed)
    _handle_ticket_status(ticket, ticket.status)
    return ticket
```

Recommended conventional title-owned lobby property keys:

```gdscript
"party_descriptor"
"party_protocol"
"party_host_entity"
```

### Host with lobby discovery

```gdscript
func create_party_lobby(playfab_user: PlayFabUser) -> PlayFabLobby:
    var party_result = await PlayFab.party.create_and_join_network_async(playfab_user)
    if not party_result.ok:
        push_warning(party_result.message)
        return null

    var network: PlayFabPartyNetwork = party_result.data
    var descriptor := network.get_descriptor()
    if descriptor.is_empty():
        push_warning("Party descriptor is not ready yet.")
        return null

    var lobby_config = PlayFabLobbyConfig.new()
    lobby_config.max_players = 4
    lobby_config.access_policy = PlayFabLobbyConfig.ACCESS_POLICY_PUBLIC
    lobby_config.lobby_properties["party_descriptor"] = descriptor
    lobby_config.lobby_properties["party_protocol"] = "playfab_party_v1"
    lobby_config.member_properties["display_name"] = "Host"

    var result = await PlayFab.multiplayer.create_lobby_async(playfab_user, lobby_config)
    if not result.ok:
        push_warning(result.message)
        return null

    var lobby: PlayFabLobby = result.data
    lobby.state_changed.connect(_on_lobby_state_changed)
    return lobby
```

### Join lobby, then explicitly join Party

```gdscript
func join_lobby_party(playfab_user: PlayFabUser, connection_string: String) -> void:
    var lobby_result = await PlayFab.multiplayer.join_lobby_async(playfab_user, connection_string)
    if not lobby_result.ok:
        push_warning(lobby_result.message)
        return

    var lobby: PlayFabLobby = lobby_result.data
    var descriptor: String = lobby.get_properties().get("party_descriptor", "")
    if descriptor.is_empty():
        push_warning("Lobby did not include a Party descriptor.")
        return

    var party_result = await PlayFab.party.join_network_async(playfab_user, descriptor)
    if not party_result.ok:
        push_warning(party_result.message)
        return

    var network: PlayFabPartyNetwork = party_result.data
    multiplayer.multiplayer_peer = network.get_local_peer()
```

### Match completion, then explicit title choice

```gdscript
func _on_match_ticket_state_changed(change: PlayFabMatchTicketStateChange) -> void:
    _handle_ticket_status(change.ticket, change.ticket.status)
    match change.kind:
        PlayFabMatchTicket.COMPLETED:
            print("Matched: ", change.match_id)
            print("Arranged lobby connection: ", change.arranged_lobby_connection_string)
            _show_match_ready_ui(change.ticket, change.arranged_lobby_connection_string)
        PlayFabMatchTicket.CANCELLED:
            print("Matchmaking cancelled.")
        PlayFabMatchTicket.FAILED:
            push_warning(change.result.message)
```

The handler reconciles the cached level on every event; see the canonical
`PlayFabMatchTicket` class documentation for why.

```gdscript
func join_arranged_match_when_title_decides(playfab_user: PlayFabUser, ticket: PlayFabMatchTicket) -> void:
    var connection_string := ticket.get_arranged_lobby_connection_string()
    if connection_string.is_empty():
        push_warning("Match completed without an arranged lobby connection string.")
        return

    # Initialize the arranged lobby for this game mode at join time. Shrinking
    # capacity after joining would reopen a join race.
    var config := PlayFabLobbyJoinConfig.new()
    config.max_member_count = 4

    var join_result = await PlayFab.multiplayer.join_arranged_lobby_async(playfab_user, connection_string, config)
    if not join_result.ok:
        push_warning(join_result.message)
        return

    var lobby: PlayFabLobby = join_result.data
    var descriptor: String = lobby.get_properties().get("party_descriptor", "")
    if not descriptor.is_empty():
        var party_result = await PlayFab.party.join_network_async(playfab_user, descriptor)
        if party_result.ok:
            var network: PlayFabPartyNetwork = party_result.data
            multiplayer.multiplayer_peer = network.get_local_peer()
```

## Error/result conventions

Use stable error codes so GDScript callers can branch:

```gdscript
"not_initialized"
"invalid_user"
"invalid_connection_string"
"invalid_arranged_lobby_connection_string"
"invalid_arranged_lobby_config"
"invalid_properties"
"invalid_search"
"invalid_lobby"
"invalid_update"
"invalid_match_ticket_config"
"invalid_match_ticket_member"
"invalid_join_match_ticket"
"invalid_match_ticket"
"lobby_create_failed"
"lobby_join_failed"
"arranged_lobby_join_failed"
"lobby_search_failed"
"lobby_update_failed"
"lobby_update_start_failed"
"lobby_disconnected"
"unsupported_on_gdk_edition"
"match_ticket_completed_failed"
"match_ticket_cancel_lost_race"
"match_ticket_create_failed"
"match_ticket_create_cancelled"
"match_ticket_join_start_failed"
"match_ticket_join_cancelled"
"match_ticket_join_failed"
```

`invalid_arranged_lobby_config` means the arranged join's capacity, access
policy, or owner migration policy failed local validation before native
allocation or narrowing; the result carries `E_INVALIDARG`.

`unsupported_on_gdk_edition` with `E_NOTIMPL` means an arranged join requested
owner-only PlayFab Lobby invitations from an addon compiled against a
pre-April-2026 GDK.

All validation failures must return an already-completed `Signal` with a failed `PlayFabResult`.

## Testing expectations

Add GUT coverage under `tests\godot\playfab\tests\` for:

- public class and service registration;
- invalid or missing `PlayFabUser` entity handles;
- exact `PlayFabLobbyJoinConfig` property names/types, method exposure, defaults,
  independent assignment/clear presence, zero-valued policy presence, reused
  `PlayFabLobbyConfig` constants, and member-property round trips;
- initialized-user arranged-join validation for capacity boundaries,
  overflow-before-narrowing, access/migration values, exact messages,
  `E_INVALIDARG`, edition-gated owner-only invitations, and member-property
  validation precedence;
- invalid lobby configs, join identifiers, arranged-lobby connection strings, searches, and ticket configs;
- local/remote matchmaking-member separation, remote premade validation, and join-ticket argument ordering;
- raw `STATUS_*` values, stable event kinds, and level-triggered ticket reconciliation;
- result shapes for immediate failures and completed async operations;
- lobby snapshot update ordering before `PlayFabLobby.state_changed`;
- lobby/member property update validation;
- ticket status, completed, cancelled, and failed state-change wrappers;
- the offline production-dispatch regression suite in
  `test_matchmaking_completion.gd`: status/completion ordering, exact native
  HRESULT forwarding, cancellation lost races and coalescing, duplicate
  completion suppression, terminal-gap cancellation, shutdown/reset fallback,
  and unchanged nonterminal factory readiness;
- completed tickets reporting `arranged_lobby_connection_string` without automatically joining an arranged lobby;
- shutdown cleanup for tracked lobbies and tickets.

Live PlayFab Multiplayer tests must stay opt-in behind the repository's
`LIVE_TESTS=1` / `-Live` path and use a sandbox PlayFab title. The live runner
covers multi-client lobby flows and, when a configured matchmaking queue is
supplied, match ticket create/cancel, two-player match completion, and three
arranged-lobby scenarios: combined omitted/unset defaults, explicit
4 / Private / Automatic initialization, and explicit 16 / Public / Manual
initialization. Each scenario asserts the first snapshots before convergence,
and the runner also covers arranged-lobby cleanup. The ordinary
connection-string join scenario sends invalid arranged-only overrides and must
still succeed while preserving the host-created configuration and guest member
properties.
