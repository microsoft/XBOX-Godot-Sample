#ifndef GODOT_PLAYFAB_MULTIPLAYER_H
#define GODOT_PLAYFAB_MULTIPLAYER_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdint>
#include <map>
#include <vector>

#include <godot_cpp/classes/ref.hpp>
#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/string.hpp>

#include <XTaskQueue.h>
#include <playfab/multiplayer/PFMultiplayer.h>
#include <playfab/multiplayer/PFLobby.h>
#include <playfab/multiplayer/PFMatchmaking.h>

namespace godot {

class PlayFab;
class PlayFabPendingSignal;
class PlayFabResult;
class PlayFabRuntime;
class PlayFabUser;

class PlayFabMultiplayerConfig : public RefCounted {
    GDCLASS(PlayFabMultiplayerConfig, RefCounted);

protected:
    static void _bind_methods();
};

class PlayFabLobbyConfig : public RefCounted {
    GDCLASS(PlayFabLobbyConfig, RefCounted);

    int64_t m_max_players = 8;
    int64_t m_access_policy = ACCESS_POLICY_PRIVATE;
    int64_t m_owner_migration_policy = OWNER_MIGRATION_AUTOMATIC;
    Dictionary m_search_properties;
    Dictionary m_lobby_properties;
    Dictionary m_member_properties;
    bool m_restrict_invites_to_lobby_owner = false;

protected:
    static void _bind_methods();

public:
    enum AccessPolicy : int64_t {
        ACCESS_POLICY_PUBLIC = 0,
        ACCESS_POLICY_FRIENDS = 1,
        ACCESS_POLICY_PRIVATE = 2,
    };

    enum OwnerMigrationPolicy : int64_t {
        OWNER_MIGRATION_AUTOMATIC = 0,
        OWNER_MIGRATION_MANUAL = 1,
        OWNER_MIGRATION_NONE = 2,
    };

    int64_t get_max_players() const;
    void set_max_players(int64_t p_max_players);
    int64_t get_access_policy() const;
    void set_access_policy(int64_t p_access_policy);
    int64_t get_owner_migration_policy() const;
    void set_owner_migration_policy(int64_t p_owner_migration_policy);
    Dictionary get_search_properties() const;
    void set_search_properties(const Dictionary &p_properties);
    Dictionary get_lobby_properties() const;
    void set_lobby_properties(const Dictionary &p_properties);
    Dictionary get_member_properties() const;
    void set_member_properties(const Dictionary &p_properties);
    bool get_restrict_invites_to_lobby_owner() const;
    void set_restrict_invites_to_lobby_owner(bool p_restrict);
};

// Typed, presence-tracked update request for an existing lobby.
//
// Every field maps to an optional field of the native PFLobbyDataUpdate.
// Presence is explicit: a field is only submitted after its setter runs, so
// `false` and enum value zero remain legal requested values rather than being
// confused with "unchanged". clear_*() returns a field to the unset state.
class PlayFabLobbyUpdateConfig : public RefCounted {
    GDCLASS(PlayFabLobbyUpdateConfig, RefCounted);

    int64_t m_membership_lock = MEMBERSHIP_LOCK_UNLOCKED;
    bool m_has_membership_lock = false;
    int64_t m_access_policy = ACCESS_POLICY_PRIVATE;
    bool m_has_access_policy = false;
    int64_t m_max_member_count = 0;
    bool m_has_max_member_count = false;
    bool m_restrict_invites_to_lobby_owner = false;
    bool m_has_restrict_invites_to_lobby_owner = false;
    Dictionary m_new_owner_entity_key;
    bool m_has_new_owner_entity_key = false;
    Dictionary m_search_properties;
    bool m_has_search_properties = false;
    Dictionary m_lobby_properties;
    bool m_has_lobby_properties = false;

protected:
    static void _bind_methods();

public:
    // Values intentionally mirror PlayFabLobbyConfig so a title can pass the
    // same constant to creation and to updates.
    enum AccessPolicy : int64_t {
        ACCESS_POLICY_PUBLIC = 0,
        ACCESS_POLICY_FRIENDS = 1,
        ACCESS_POLICY_PRIVATE = 2,
    };

    enum MembershipLock : int64_t {
        MEMBERSHIP_LOCK_UNLOCKED = 0,
        MEMBERSHIP_LOCK_LOCKED = 1,
    };

    int64_t get_membership_lock() const;
    void set_membership_lock(int64_t p_membership_lock);
    bool has_membership_lock() const;
    void clear_membership_lock();

    int64_t get_access_policy() const;
    void set_access_policy(int64_t p_access_policy);
    bool has_access_policy() const;
    void clear_access_policy();

    int64_t get_max_member_count() const;
    void set_max_member_count(int64_t p_max_member_count);
    bool has_max_member_count() const;
    void clear_max_member_count();

    bool get_restrict_invites_to_lobby_owner() const;
    void set_restrict_invites_to_lobby_owner(bool p_restrict);
    bool has_restrict_invites_to_lobby_owner() const;
    void clear_restrict_invites_to_lobby_owner();

    Dictionary get_new_owner_entity_key() const;
    void set_new_owner_entity_key(const Dictionary &p_entity_key);
    bool has_new_owner_entity_key() const;
    void clear_new_owner_entity_key();

    Dictionary get_search_properties() const;
    void set_search_properties(const Dictionary &p_properties);
    bool has_search_properties() const;
    void clear_search_properties();

    Dictionary get_lobby_properties() const;
    void set_lobby_properties(const Dictionary &p_properties);
    bool has_lobby_properties() const;
    void clear_lobby_properties();

    bool is_empty() const;
};

// Join configuration shared by ordinary and arranged lobby joins.
//
// member_properties applies to every join. The four fields below are consumed
// only by join_arranged_lobby_async().
//
// Presence here does NOT mean what it means on PlayFabLobbyUpdateConfig. The
// three scalar native fields are mandatory, so presence selects between an
// explicit value and 8 / Private / Automatic. The invitation bool defaults to
// false; clear_*() restores the field's default and marks it unassigned.
class PlayFabLobbyJoinConfig : public RefCounted {
    GDCLASS(PlayFabLobbyJoinConfig, RefCounted);

    Dictionary m_member_properties;
    int64_t m_max_member_count = DEFAULT_MAX_MEMBER_COUNT;
    bool m_has_max_member_count = false;
    int64_t m_access_policy = PlayFabLobbyConfig::ACCESS_POLICY_PRIVATE;
    bool m_has_access_policy = false;
    int64_t m_owner_migration_policy = PlayFabLobbyConfig::OWNER_MIGRATION_AUTOMATIC;
    bool m_has_owner_migration_policy = false;
    bool m_restrict_invites_to_lobby_owner = false;
    bool m_has_restrict_invites_to_lobby_owner = false;

protected:
    static void _bind_methods();

public:
    // Arranged-lobby defaults applied when a field is unset or cleared. These
    // reproduce the values this addon hardcoded before the fields existed.
    static constexpr int64_t DEFAULT_MAX_MEMBER_COUNT = 8;
    static constexpr int64_t DEFAULT_ACCESS_POLICY = PlayFabLobbyConfig::ACCESS_POLICY_PRIVATE;
    static constexpr int64_t DEFAULT_OWNER_MIGRATION_POLICY = PlayFabLobbyConfig::OWNER_MIGRATION_AUTOMATIC;

    Dictionary get_member_properties() const;
    void set_member_properties(const Dictionary &p_properties);

    // Accepts PFLobbyMaxMemberCountLowerLimit..PFLobbyMaxMemberCountUpperLimit.
    int64_t get_max_member_count() const;
    void set_max_member_count(int64_t p_max_member_count);
    bool has_max_member_count() const;
    void clear_max_member_count();

    // Accepts PlayFabLobbyConfig.ACCESS_POLICY_*.
    int64_t get_access_policy() const;
    void set_access_policy(int64_t p_access_policy);
    bool has_access_policy() const;
    void clear_access_policy();

    // Accepts PlayFabLobbyConfig.OWNER_MIGRATION_*. The native Server policy is
    // not reachable from a client-arranged join and is intentionally unbound.
    int64_t get_owner_migration_policy() const;
    void set_owner_migration_policy(int64_t p_owner_migration_policy);
    bool has_owner_migration_policy() const;
    void clear_owner_migration_policy();

    bool get_restrict_invites_to_lobby_owner() const;
    void set_restrict_invites_to_lobby_owner(bool p_restrict);
    bool has_restrict_invites_to_lobby_owner() const;
    void clear_restrict_invites_to_lobby_owner();
};

// Mirrors PFLobbySearchFriendsFilter. When assigned to a search config, the
// search returns only lobbies owned by the searcher's friends. PlayFab friends
// are always included; the flags add friends from linked external accounts.
class PlayFabLobbySearchFriendsFilter : public RefCounted {
    GDCLASS(PlayFabLobbySearchFriendsFilter, RefCounted);

    bool m_include_steam_friends = false;
    bool m_include_facebook_friends = false;
    // Secret: never log, print, or serialize this value.
    String m_xbox_friends_token;

protected:
    static void _bind_methods();
    String _to_string() const;

public:
    bool get_include_steam_friends() const;
    void set_include_steam_friends(bool p_include);
    bool get_include_facebook_friends() const;
    void set_include_facebook_friends(bool p_include);
    String get_xbox_friends_token() const;
    void set_xbox_friends_token(const String &p_token);
};

class PlayFabLobbySearchConfig : public RefCounted {
    GDCLASS(PlayFabLobbySearchConfig, RefCounted);

    String m_filter;
    String m_order_by;
    int64_t m_max_results = 10;
    Ref<PlayFabLobbySearchFriendsFilter> m_friends_filter;

protected:
    static void _bind_methods();

public:
    String get_filter() const;
    void set_filter(const String &p_filter);
    String get_order_by() const;
    void set_order_by(const String &p_order_by);
    int64_t get_max_results() const;
    void set_max_results(int64_t p_max_results);
    Ref<PlayFabLobbySearchFriendsFilter> get_friends_filter() const;
    void set_friends_filter(const Ref<PlayFabLobbySearchFriendsFilter> &p_friends_filter);
};

class PlayFabMatchmakingMember : public RefCounted {
    GDCLASS(PlayFabMatchmakingMember, RefCounted);

    Ref<PlayFabUser> m_user;
    Dictionary m_attributes;

protected:
    static void _bind_methods();

public:
    Ref<PlayFabUser> get_user() const;
    void set_user(const Ref<PlayFabUser> &p_user);
    Dictionary get_attributes() const;
    void set_attributes(const Dictionary &p_attributes);
};

class PlayFabMatchmakingTicketConfig : public RefCounted {
    GDCLASS(PlayFabMatchmakingTicketConfig, RefCounted);

    String m_queue_name;
    int64_t m_timeout_seconds = 120;
    Array m_members;
    Array m_members_to_match_with;

protected:
    static void _bind_methods();

public:
    String get_queue_name() const;
    void set_queue_name(const String &p_queue_name);
    int64_t get_timeout_seconds() const;
    void set_timeout_seconds(int64_t p_timeout_seconds);
    Array get_members() const;
    void set_members(const Array &p_members);
    Array get_members_to_match_with() const;
    void set_members_to_match_with(const Array &p_members_to_match_with);
#ifdef GODOT_PLAYFAB_TEST_HOOKS
    Ref<PlayFabResult> _test_validate_members_to_match_with(const Array &p_local_entity_keys) const;
    Ref<PlayFabResult> _test_prepare_local_members(const Ref<PlayFabUser> &p_requester, const Array &p_members) const;
#endif
};

class PlayFabLobbyMember : public RefCounted {
    GDCLASS(PlayFabLobbyMember, RefCounted);

    String m_user_id;
    Dictionary m_entity_key;
    Dictionary m_properties;
    bool m_is_local = false;
    int64_t m_connection_status = CONNECTION_STATUS_NOT_CONNECTED;

protected:
    static void _bind_methods();

public:
    // Connection to the PlayFab Lobby *notification service* — not a
    // measurement of gameplay or Party connectivity.
    enum ConnectionStatus : int64_t {
        CONNECTION_STATUS_NOT_CONNECTED = 0,
        CONNECTION_STATUS_CONNECTED = 1,
    };

    void set_snapshot(const String &p_user_id, const Dictionary &p_entity_key, const Dictionary &p_properties, bool p_is_local, int64_t p_connection_status = CONNECTION_STATUS_NOT_CONNECTED);
    String get_user_id() const;
    Dictionary get_entity_key() const;
    Dictionary get_properties() const;
    bool is_local_member() const;
    int64_t get_connection_status() const;
};

class PlayFabLobbyInvite : public RefCounted {
    GDCLASS(PlayFabLobbyInvite, RefCounted);

    String m_lobby_id;
    String m_connection_string;
    String m_sender_user_id;
    Dictionary m_sender_entity_key;
    String m_invite_uri;
    Dictionary m_properties;

protected:
    static void _bind_methods();

public:
    void set_snapshot(const String &p_lobby_id, const String &p_connection_string, const Dictionary &p_sender_entity_key);
    String get_lobby_id() const;
    String get_connection_string() const;
    String get_sender_user_id() const;
    Dictionary get_sender_entity_key() const;
    String get_invite_uri() const;
    Dictionary get_properties() const;
};

class PlayFabLobbySummary : public RefCounted {
    GDCLASS(PlayFabLobbySummary, RefCounted);

    String m_lobby_id;
    String m_connection_string;
    Dictionary m_owner_entity_key;
    int64_t m_max_member_count = 0;
    int64_t m_member_count = 0;
    Dictionary m_search_properties;
    Dictionary m_lobby_properties;
    Array m_friends;

protected:
    static void _bind_methods();

public:
    void set_friends(const Array &p_friends);
    Array get_friends() const;
    void set_snapshot(
            const String &p_lobby_id,
            const String &p_connection_string,
            const Dictionary &p_owner_entity_key,
            int64_t p_max_member_count,
            int64_t p_member_count,
            const Dictionary &p_search_properties,
            const Dictionary &p_lobby_properties);
    String get_lobby_id() const;
    String get_connection_string() const;
    Dictionary get_owner_entity_key() const;
    int64_t get_max_member_count() const;
    int64_t get_member_count() const;
    Dictionary get_search_properties() const;
    Dictionary get_lobby_properties() const;
};

class PlayFabLobbySearchResult : public RefCounted {
    GDCLASS(PlayFabLobbySearchResult, RefCounted);

    Array m_lobbies;
    String m_continuation_token;

protected:
    static void _bind_methods();

public:
    void set_lobbies(const Array &p_lobbies);
    Array get_lobbies() const;
    String get_continuation_token() const;
};

class PlayFabLobbyStateChange : public RefCounted {
    GDCLASS(PlayFabLobbyStateChange, RefCounted);

    int64_t m_kind = 0;
    Ref<RefCounted> m_lobby;
    Ref<PlayFabResult> m_result;
    Ref<PlayFabLobbyMember> m_member;
    Ref<PlayFabLobbyInvite> m_invite;
    Ref<PlayFabUser> m_user;
    Dictionary m_properties;
    int64_t m_reason = REASON_NONE;

protected:
    static void _bind_methods();

public:
    enum Reason : int64_t {
        REASON_NONE = -1,
    };

    void set_values(int64_t p_kind, const Ref<RefCounted> &p_lobby, const Ref<PlayFabResult> &p_result = Ref<PlayFabResult>());
    void set_member(const Ref<PlayFabLobbyMember> &p_member);
    void set_invite(const Ref<PlayFabLobbyInvite> &p_invite);
    void set_user(const Ref<PlayFabUser> &p_user);
    void set_properties(const Dictionary &p_properties);
    void set_reason(int64_t p_reason);
    int64_t get_kind() const;
    Ref<RefCounted> get_lobby() const;
    Ref<PlayFabResult> get_result() const;
    Ref<PlayFabLobbyMember> get_member() const;
    Ref<PlayFabLobbyInvite> get_invite() const;
    Ref<PlayFabUser> get_user() const;
    Dictionary get_properties() const;
    int64_t get_reason() const;
};

// Owned copy of PFMatchmakingMatchDetails. All native strings and arrays are
// copied, so the snapshot stays valid after the native ticket is destroyed.
class PlayFabMatchDetails : public RefCounted {
    GDCLASS(PlayFabMatchDetails, RefCounted);

    String m_match_id;
    String m_arranged_lobby_connection_string;
    Array m_members;
    PackedStringArray m_region_preferences;
    Dictionary m_server_details;
    bool m_has_server_details = false;

protected:
    static void _bind_methods();

public:
    enum Protocol : int64_t {
        PROTOCOL_TCP = 0,
        PROTOCOL_UDP = 1,
    };

    void copy_from_native(const PFMatchmakingMatchDetails &p_details);
    String get_match_id() const;
    String get_arranged_lobby_connection_string() const;
    Array get_members() const;
    PackedStringArray get_region_preferences() const;
    Dictionary get_server_details() const;
    bool has_server_details() const;
};

class PlayFabMatchTicketStateChange : public RefCounted {
    GDCLASS(PlayFabMatchTicketStateChange, RefCounted);

    int64_t m_kind = 0;
    Ref<RefCounted> m_ticket;
    Ref<PlayFabResult> m_result;
    int64_t m_status = 0;
    String m_match_id;
    String m_arranged_lobby_connection_string;

protected:
    static void _bind_methods();

public:
    void set_values(
            int64_t p_kind,
            const Ref<RefCounted> &p_ticket,
            const Ref<PlayFabResult> &p_result,
            int64_t p_status,
            const String &p_match_id,
            const String &p_arranged_lobby_connection_string);
    int64_t get_kind() const;
    Ref<RefCounted> get_ticket() const;
    Ref<PlayFabResult> get_result() const;
    int64_t get_status() const;
    String get_match_id() const;
    String get_arranged_lobby_connection_string() const;
};

class PlayFabMultiplayerStateChange : public RefCounted {
    GDCLASS(PlayFabMultiplayerStateChange, RefCounted);

    int64_t m_kind = 0;
    Ref<RefCounted> m_lobby;
    Ref<RefCounted> m_ticket;
    Ref<PlayFabResult> m_result;
    Dictionary m_properties;

protected:
    static void _bind_methods();

public:
    void set_values(int64_t p_kind, const Ref<RefCounted> &p_lobby, const Ref<RefCounted> &p_ticket, const Ref<PlayFabResult> &p_result);
    void set_properties(const Dictionary &p_properties);
    int64_t get_kind() const;
    Ref<RefCounted> get_lobby() const;
    Ref<RefCounted> get_ticket() const;
    Ref<PlayFabResult> get_result() const;
    Dictionary get_properties() const;
};

class PlayFabMultiplayer;

class PlayFabLobby : public RefCounted {
    GDCLASS(PlayFabLobby, RefCounted);

    PlayFabMultiplayer *m_owner = nullptr;
    PFLobbyHandle m_lobby_handle = nullptr;
    Ref<PlayFabUser> m_local_user;
    String m_lobby_id;
    String m_connection_string;
    Dictionary m_owner_entity_key;
    int64_t m_max_member_count = 0;
    int64_t m_member_count = 0;
    Dictionary m_properties;
    Dictionary m_search_properties;
    Array m_members;
    Dictionary m_local_member_properties;
    bool m_local_member_properties_known = false;
    bool m_disconnected = false;
    int64_t m_access_policy = PlayFabLobbyConfig::ACCESS_POLICY_PRIVATE;
    int64_t m_owner_migration_policy = PlayFabLobbyConfig::OWNER_MIGRATION_AUTOMATIC;
    int64_t m_membership_lock = MEMBERSHIP_LOCK_UNLOCKED;
    bool m_restrict_invites_to_lobby_owner = false;
    // Cached before the native handle is detached so the terminal DISCONNECTED
    // notification can still explain why the lobby went away.
    int64_t m_disconnecting_reason = PlayFabLobbyStateChange::REASON_NONE;

    bool _is_local_entity_key(const Dictionary &p_entity_key) const;
    Ref<PlayFabLobbyMember> _find_local_member() const;
    void _apply_local_member_properties_to_snapshot(bool p_allow_synthetic_create = true);

protected:
    static void _bind_methods();

public:
    enum StateChangeKind : int64_t {
        MEMBER_ADDED = 1,
        MEMBER_REMOVED = 2,
        MEMBER_UPDATED = 3,
        PROPERTIES_UPDATED = 4,
        OWNER_CHANGED = 5,
        DISCONNECTED = 6,
        MEMBER_CONNECTION_CHANGED = 7,
        SEARCH_PROPERTIES_UPDATED = 8,
        CONFIGURATION_UPDATED = 9,
        DISCONNECTING = 10,
        UPDATE_COMPLETED = 11,
    };

    enum MembershipLock : int64_t {
        MEMBERSHIP_LOCK_UNLOCKED = 0,
        MEMBERSHIP_LOCK_LOCKED = 1,
    };

    // Why a member left, mirroring PFLobbyMemberRemovedReason. Delivered on
    // MEMBER_REMOVED through PlayFabLobbyStateChange.reason.
    enum MemberRemovedReason : int64_t {
        MEMBER_REMOVED_LOCAL_USER_LEFT_LOBBY = 0,
        MEMBER_REMOVED_LOCAL_USER_FORCIBLY_REMOVED = 1,
        MEMBER_REMOVED_REMOTE_USER_LEFT_LOBBY = 2,
    };

    // Why the client lost access to the lobby, mirroring
    // PFLobbyDisconnectingReason. Delivered on DISCONNECTING and DISCONNECTED
    // through PlayFabLobbyStateChange.reason.
    enum DisconnectingReason : int64_t {
        DISCONNECTING_NO_LOCAL_MEMBERS = 0,
        DISCONNECTING_LOBBY_DELETED = 1,
        DISCONNECTING_CONNECTION_INTERRUPTION = 2,
        DISCONNECTING_LOBBY_SERVER_LEFT = 3,
    };

    void set_owner(PlayFabMultiplayer *p_owner);
    void adopt_handle(PFLobbyHandle p_lobby_handle, const Ref<PlayFabUser> &p_local_user);
    PFLobbyHandle get_native_handle() const;
    Ref<PlayFabUser> get_local_user() const;
    void mark_disconnected();
    bool is_disconnected() const;
    void set_disconnecting_reason(int64_t p_reason);
    HRESULT refresh_snapshot();
    void replace_local_member_properties(const Dictionary &p_properties);
    void apply_local_member_property_update(const Dictionary &p_update);

    String get_lobby_id() const;
    String get_connection_string() const;
    Dictionary get_owner_entity_key() const;
    int64_t get_max_member_count() const;
    int64_t get_member_count() const;
    Array get_members() const;
    Dictionary get_properties() const;
    Dictionary get_search_properties() const;
    int64_t get_access_policy() const;
    int64_t get_owner_migration_policy() const;
    int64_t get_membership_lock() const;
    bool get_restrict_invites_to_lobby_owner() const;
    int64_t get_disconnecting_reason() const;
    Ref<PlayFabLobbyMember> find_member(const Dictionary &p_entity_key) const;
    bool is_owner(const Ref<PlayFabUser> &p_user) const;
    Signal set_properties_async(const Dictionary &p_properties);
    Signal set_search_properties_async(const Dictionary &p_properties);
    Signal set_member_properties_async(const Dictionary &p_properties);
    Signal set_membership_lock_async(int64_t p_membership_lock);
    Signal post_update_async(const Ref<PlayFabLobbyUpdateConfig> &p_update);
    Signal force_remove_member_async(const Dictionary &p_target_entity_key, bool p_prevent_rejoin);
    Signal leave_async();
#ifdef GODOT_PLAYFAB_TEST_HOOKS
    void _test_seed_local_member(const Dictionary &p_entity_key, const Dictionary &p_properties);
    void _test_apply_local_member_property_update(const Dictionary &p_update);
#endif
};

class PlayFabMatchTicket : public RefCounted {
    GDCLASS(PlayFabMatchTicket, RefCounted);

    friend class PlayFabMultiplayer;

    PlayFabMultiplayer *m_owner = nullptr;
    PFMatchmakingTicketHandle m_ticket_handle = nullptr;
    String m_ticket_id;
    String m_queue_name;
    int64_t m_status = 0;
    Array m_members;
    String m_match_id;
    String m_arranged_lobby_connection_string;
    Ref<PlayFabMatchDetails> m_match_details;
    HRESULT m_match_details_hresult = S_OK;
    Dictionary m_properties;
    bool m_destroyed = false;
    bool m_completion_received = false;
#ifdef GODOT_PLAYFAB_TEST_HOOKS
    bool m_test_match_ticket = false;
    uint8_t m_test_handle_storage = 0;
    Dictionary m_test_next_native_snapshot;
#endif

protected:
    static void _bind_methods();

public:
    enum StateChangeKind : int64_t {
        CREATED = 100,
        STATUS_CHANGED = 101,
        COMPLETED = 102,
        CANCELLED = 103,
        FAILED = 104,
    };

    enum Status : int64_t {
        STATUS_CREATING = 0,
        STATUS_JOINING = 1,
        STATUS_WAITING_FOR_PLAYERS = 2,
        STATUS_WAITING_FOR_MATCH = 3,
        STATUS_MATCHED = 4,
        STATUS_CANCELLED = 5,
        STATUS_FAILED = 6,
    };

    void set_owner(PlayFabMultiplayer *p_owner);
    void adopt_handle(PFMatchmakingTicketHandle p_ticket_handle, const String &p_queue_name, const Array &p_members);
    PFMatchmakingTicketHandle get_native_handle() const;
    void mark_destroyed();
    bool is_destroyed() const;
    HRESULT refresh_snapshot();
    void set_match_details(const String &p_match_id, const String &p_arranged_lobby_connection_string);
    void apply_native_match_details(HRESULT p_get_match_hresult, const PFMatchmakingMatchDetails *p_match);
    HRESULT get_match_details_hresult() const;

    String get_ticket_id() const;
    String get_queue_name() const;
    int64_t get_status() const;
    Array get_members() const;
    String get_match_id() const;
    String get_arranged_lobby_connection_string() const;
    Ref<PlayFabMatchDetails> get_match_details() const;
    Dictionary get_properties() const;
    bool is_complete() const;
    bool is_cancelled() const;
    Signal refresh_async();
    Signal cancel_async();
};

class PlayFabMultiplayer : public RefCounted {
    GDCLASS(PlayFabMultiplayer, RefCounted);

private:
    friend class PlayFabLobby;
    friend class PlayFabMatchTicket;

    struct PendingOperation;
    static constexpr int64_t PENDING_MATCH_TICKET_JOIN = -1000;

    PlayFab *m_owner = nullptr;
    PFMultiplayerHandle m_handle = nullptr;
    XTaskQueueHandle m_multiplayer_queue = nullptr;
    bool m_initialized = false;
    bool m_processing_state_changes = false;
    bool m_shutting_down = false;
    uint64_t m_dispatch_generation = 0;
    bool m_shutdown_deferred_until_dispatch_complete = false;
    bool m_shutdown_running = false;
    std::vector<Ref<PlayFabLobby>> m_lobbies;
    std::vector<Ref<PlayFabMatchTicket>> m_tickets;
    std::vector<PendingOperation *> m_pending_operations;
    std::vector<PendingOperation *> m_pending_operations_deferred_delete;
    std::vector<Ref<PlayFabPendingSignal>> m_shutdown_pending_signals;

    PlayFabRuntime *_get_runtime() const;
    Ref<PlayFabPendingSignal> _make_pending_signal();
    Signal _make_error_signal(HRESULT p_hresult, const String &p_code, const String &p_message, const Variant &p_data = Variant());
    PendingOperation *_create_pending_operation(int64_t p_kind, const Ref<PlayFabPendingSignal> &p_pending_signal);
    void _cancel_active_pending_operations(const String &p_cancel_message);
    void _defer_pending_delete(PendingOperation *p_operation);
    void _delete_deferred_pending_operations();
    void _complete_shutdown_pending_signals(const Ref<PlayFabResult> &p_result);
    void _complete_pending_operation(PendingOperation *p_operation, const Ref<PlayFabResult> &p_result);
    void _release_pending_operation(PendingOperation *p_operation);
    PendingOperation *_find_pending_ticket_operation(const Ref<PlayFabMatchTicket> &p_ticket, int64_t p_kind) const;
    Ref<PlayFabLobby> _find_lobby(PFLobbyHandle p_lobby_handle) const;
    Ref<PlayFabMatchTicket> _find_ticket(PFMatchmakingTicketHandle p_ticket_handle) const;
    void _track_lobby(const Ref<PlayFabLobby> &p_lobby);
    void _untrack_lobby(const Ref<PlayFabLobby> &p_lobby);
    void _track_ticket(const Ref<PlayFabMatchTicket> &p_ticket);
    void _complete_match_ticket_create_if_ready(
            const Ref<PlayFabMatchTicket> &p_ticket,
            bool p_defer_completion = false);
    void _complete_match_ticket_join_if_ready(
            const Ref<PlayFabMatchTicket> &p_ticket,
            bool p_defer_completion = false);
    void _process_matchmaking_state_change(
            const PFMatchmakingStateChange *p_change,
            std::vector<Ref<PlayFabMatchTicket>> &r_terminal_tickets);
    void _finish_matchmaking_batch(
            HRESULT p_finish_hresult,
            const std::vector<Ref<PlayFabMatchTicket>> &p_terminal_tickets);
    void _complete_terminal_match_ticket_operations(
            const Ref<PlayFabMatchTicket> &p_ticket,
            const Ref<PlayFabResult> &p_terminal_result);
    HRESULT _start_match_ticket_cancel(const Ref<PlayFabMatchTicket> &p_ticket);
    void _destroy_match_ticket(const Ref<PlayFabMatchTicket> &p_ticket);
    void _terminate_multiplayer_queue();
    HRESULT _uninitialize_native();
    void _reset_after_state_change_finish_failure(const Ref<PlayFabResult> &p_result);
    int _dispatch_lobby_state_changes();
    int _dispatch_matchmaking_state_changes();
    void _emit_lobby_change(
            int64_t p_kind,
            const Ref<PlayFabLobby> &p_lobby,
            const Ref<PlayFabResult> &p_result = Ref<PlayFabResult>(),
            const Ref<PlayFabLobbyMember> &p_member = Ref<PlayFabLobbyMember>(),
            const Dictionary &p_properties = Dictionary(),
            int64_t p_reason = PlayFabLobbyStateChange::REASON_NONE);
    void _process_lobby_member_removed(const PFLobbyMemberRemovedStateChange *p_change);
    void _process_force_remove_member_completed(const PFLobbyForceRemoveMemberCompletedStateChange *p_change);
#ifdef GODOT_PLAYFAB_TEST_HOOKS
    bool m_test_cleanup_failure = false;
    bool m_test_force_remove_fixture = false;
    HRESULT m_test_force_remove_start_hresult = S_OK;
    int64_t m_test_force_remove_starts = 0;
    bool m_test_force_remove_prevent_rejoin = false;
    uint8_t m_test_force_remove_lobby_handle_storage = 0;
    std::vector<Ref<PlayFabPendingSignal>> m_test_force_remove_signals;
    bool m_test_matchmaking_fixture = false;
    HRESULT m_test_match_ticket_cancel_result = S_OK;
    int64_t m_test_match_ticket_cancel_starts = 0;
    int64_t m_test_match_ticket_destroys = 0;
    void _test_set_cleanup_failure(bool p_fail);
    Ref<PlayFabLobby> _test_begin_force_remove_fixture(const Dictionary &p_local_entity_key);
    void _test_set_force_remove_start_hresult(int64_t p_hresult);
    Dictionary _test_force_remove_snapshot() const;
    void _test_force_remove_member_removed(const Ref<PlayFabLobby> &p_lobby, const Dictionary &p_entity_key);
    void _test_force_remove_member_completed(const Ref<PlayFabLobby> &p_lobby, int64_t p_hresult);
    Signal _test_enqueue_shutdown_pending();
    int64_t _test_pending_operation_count() const;
    int64_t _test_join_match_ticket_readiness(int64_t p_status) const;
    Dictionary _test_begin_match_ticket(const String &p_operation, const Dictionary &p_snapshot);
    void _test_matchmaking_batch(const Array &p_changes, int64_t p_finish_hresult = 0);
    void _test_set_match_ticket_cancel_result(int64_t p_hresult);
    Dictionary _test_matchmaking_snapshot(const Ref<PlayFabMatchTicket> &p_ticket) const;
#endif

    void _emit_ticket_change(
            int64_t p_kind,
            const Ref<PlayFabMatchTicket> &p_ticket,
            const Ref<PlayFabResult> &p_result,
            int64_t p_status,
            const String &p_match_id,
            const String &p_arranged_lobby_connection_string);
    Signal _set_lobby_properties_async(const Ref<PlayFabLobby> &p_lobby, const Dictionary &p_properties);
    Signal _post_lobby_update_async(const Ref<PlayFabLobby> &p_lobby, const Ref<PlayFabLobbyUpdateConfig> &p_update,
            int64_t p_completion_kind = PlayFabLobby::UPDATE_COMPLETED);
    Signal _set_member_properties_async(const Ref<PlayFabLobby> &p_lobby, const Dictionary &p_properties);
    Signal _leave_lobby_async(const Ref<PlayFabLobby> &p_lobby);
    Signal _force_remove_lobby_member_async(const Ref<PlayFabLobby> &p_lobby, const Dictionary &p_target_entity_key, bool p_prevent_rejoin);
    Signal _refresh_match_ticket_async(const Ref<PlayFabMatchTicket> &p_ticket);
    Signal _cancel_match_ticket_async(const Ref<PlayFabMatchTicket> &p_ticket);

protected:
    static void _bind_methods();

public:
    ~PlayFabMultiplayer();

    void set_owner(PlayFab *p_owner);
    bool is_initialized() const;
    bool has_deferred_shutdown() const;
    Signal initialize_async(const Ref<PlayFabMultiplayerConfig> &p_config = Ref<PlayFabMultiplayerConfig>());
    Signal shutdown_async();
    void shutdown();
    int dispatch();

    Signal create_lobby_async(const Ref<PlayFabUser> &p_user, const Ref<PlayFabLobbyConfig> &p_config = Ref<PlayFabLobbyConfig>());
    Signal join_lobby_async(const Ref<PlayFabUser> &p_user, const String &p_connection_string, const Ref<PlayFabLobbyJoinConfig> &p_config = Ref<PlayFabLobbyJoinConfig>());
    Signal join_arranged_lobby_async(const Ref<PlayFabUser> &p_user, const String &p_connection_string, const Ref<PlayFabLobbyJoinConfig> &p_config = Ref<PlayFabLobbyJoinConfig>());
    Signal find_lobbies_async(const Ref<PlayFabUser> &p_user, const Ref<PlayFabLobbySearchConfig> &p_search = Ref<PlayFabLobbySearchConfig>());

    Signal create_match_ticket_async(const Ref<PlayFabUser> &p_user, const Ref<PlayFabMatchmakingTicketConfig> &p_config);
    Signal join_match_ticket_async(
            const Ref<PlayFabUser> &p_user,
            const String &p_ticket_id,
            const String &p_queue_name,
            const Array &p_local_members = Array());

    Array get_lobbies() const;
    Ref<PlayFabLobby> get_lobby(const String &p_lobby_id) const;
    Array get_match_tickets() const;
};

} // namespace godot

#endif // GODOT_PLAYFAB_MULTIPLAYER_H
