#include "playfab_multiplayer.h"

#include <algorithm>
#include <atomic>
#include <deque>
#include <set>
#include <string>
#include <vector>

#include <godot_cpp/classes/json.hpp>

#include "playfab.h"
#include "playfab_pending_signal.h"
#include "playfab_result.h"
#include "playfab_runtime.h"
#include "playfab_user.h"

namespace godot {

namespace {

String pf_string(const char *p_value) {
    return p_value != nullptr ? String::utf8(p_value) : String();
}

Dictionary entity_key_to_dictionary(const PFEntityKey *p_entity_key) {
    Dictionary entity_key;
    entity_key["id"] = p_entity_key != nullptr && p_entity_key->id != nullptr ? String::utf8(p_entity_key->id) : String();
    entity_key["type"] = p_entity_key != nullptr && p_entity_key->type != nullptr ? String::utf8(p_entity_key->type) : String();
    return entity_key;
}

bool entity_key_equals_dictionary(const PFEntityKey *p_entity_key, const Dictionary &p_dictionary) {
    if (p_entity_key == nullptr) {
        return false;
    }
    return String(p_dictionary.get("id", String())) == pf_string(p_entity_key->id) &&
            String(p_dictionary.get("type", String())) == pf_string(p_entity_key->type);
}

bool entity_key_equals_user(const PFEntityKey *p_entity_key, const Ref<PlayFabUser> &p_user) {
    return p_user.is_valid() && entity_key_equals_dictionary(p_entity_key, p_user->get_entity_key());
}

Dictionary copy_dictionary(const Dictionary &p_dictionary) {
    Dictionary copy;
    Array keys = p_dictionary.keys();
    for (int64_t i = 0; i < keys.size(); ++i) {
        const Variant key = keys[i];
        copy[key] = p_dictionary[key];
    }
    return copy;
}

Dictionary normalize_property_dictionary(const Dictionary &p_properties) {
    Dictionary normalized;
    Array keys = p_properties.keys();
    for (int64_t i = 0; i < keys.size(); ++i) {
        const Variant key_variant = keys[i];
        const Variant value_variant = p_properties[key_variant];
        if (value_variant.get_type() == Variant::NIL) {
            continue;
        }
        normalized[String(key_variant)] = String(value_variant);
    }
    return normalized;
}

void apply_property_update(Dictionary &r_properties, const Dictionary &p_update) {
    Array keys = p_update.keys();
    for (int64_t i = 0; i < keys.size(); ++i) {
        const Variant key_variant = keys[i];
        const Variant value_variant = p_update[key_variant];
        const String key = String(key_variant);
        if (value_variant.get_type() == Variant::NIL) {
            r_properties.erase(key);
        } else {
            r_properties[key] = String(value_variant);
        }
    }
}

String multiplayer_error_message(HRESULT p_hresult, const String &p_fallback) {
    const char *message = PFMultiplayerGetErrorMessage(p_hresult);
    if (message != nullptr && message[0] != '\0') {
        return String::utf8(message);
    }
    return p_fallback;
}

Ref<PlayFabResult> multiplayer_hresult_error(HRESULT p_hresult, const String &p_action, const String &p_code, const Variant &p_data = Variant()) {
    return PlayFabResult::error_result(
            p_hresult,
            p_code.is_empty() ? PlayFabResult::format_hresult(p_hresult) : p_code,
            p_action + String(" ") + multiplayer_error_message(p_hresult, PlayFabResult::format_hresult(p_hresult)),
            p_data);
}

struct MultiplayerQueueTerminateContext {
    std::atomic<bool> terminated{false};
};

void CALLBACK multiplayer_queue_terminated(void *p_context) {
    auto *ctx = static_cast<MultiplayerQueueTerminateContext *>(p_context);
    if (ctx != nullptr) {
        ctx->terminated.store(true, std::memory_order_release);
    }
}

Signal detached_error_signal(HRESULT p_hresult, const String &p_code, const String &p_message) {
    Ref<PlayFabPendingSignal> pending_signal;
    pending_signal.instantiate();
    pending_signal->complete_deferred(PlayFabResult::error_result(p_hresult, p_code, p_message));
    return pending_signal->get_completed_signal();
}

class StringPairList {
    std::vector<std::string> m_key_strings;
    std::vector<std::string> m_value_strings;
    std::vector<bool> m_value_is_null;
    std::vector<const char *> m_key_ptrs;
    std::vector<const char *> m_value_ptrs;

public:
    // Builds parallel key/value char* arrays for the PlayFab Multiplayer SDK.
    //
    // Update calls can opt into null-as-delete. In the public GDK headers this
    // is represented by the SDK's documented nullptr property value in
    // PFLobbyDataUpdate / PFLobbyMemberDataUpdate.
    bool assign(const Dictionary &p_dictionary, bool p_allow_null_delete, String *r_error_message) {
        m_key_strings.clear();
        m_value_strings.clear();
        m_value_is_null.clear();
        m_key_ptrs.clear();
        m_value_ptrs.clear();

        Array keys = p_dictionary.keys();
        for (int64_t i = 0; i < keys.size(); ++i) {
            const Variant key_variant = keys[i];
            if (key_variant.get_type() != Variant::STRING && key_variant.get_type() != Variant::STRING_NAME) {
                if (r_error_message != nullptr) {
                    *r_error_message = "PlayFab Multiplayer property dictionaries require String or StringName keys.";
                }
                return false;
            }

            const Variant value_variant = p_dictionary[key_variant];
            const Variant::Type value_type = value_variant.get_type();
            const bool value_is_null = value_type == Variant::NIL;
            if (value_is_null && !p_allow_null_delete) {
                if (r_error_message != nullptr) {
                    *r_error_message = "PlayFab Multiplayer property dictionaries require String or StringName values.";
                }
                return false;
            }
            if (!value_is_null && value_type != Variant::STRING && value_type != Variant::STRING_NAME) {
                if (r_error_message != nullptr) {
                    *r_error_message = p_allow_null_delete ?
                            "PlayFab Multiplayer property dictionaries require String or StringName values (or null to delete the entry)." :
                            "PlayFab Multiplayer property dictionaries require String or StringName values.";
                }
                return false;
            }

            m_key_strings.push_back(String(key_variant).utf8().get_data());
            m_value_strings.push_back(value_is_null ? std::string() : std::string(String(value_variant).utf8().get_data()));
            m_value_is_null.push_back(value_is_null);
        }

        for (const std::string &key : m_key_strings) {
            m_key_ptrs.push_back(key.c_str());
        }
        for (size_t i = 0; i < m_value_strings.size(); ++i) {
            m_value_ptrs.push_back(m_value_is_null[i] ? nullptr : m_value_strings[i].c_str());
        }
        return true;
    }

    uint32_t count() const {
        return static_cast<uint32_t>(m_key_ptrs.size());
    }

    const char *const *keys() const {
        return m_key_ptrs.empty() ? nullptr : m_key_ptrs.data();
    }

    const char *const *values() const {
        return m_value_ptrs.empty() ? nullptr : m_value_ptrs.data();
    }
};

Dictionary get_property_dictionary(
        PFLobbyHandle p_lobby,
        HRESULT (*p_keys_fn)(PFLobbyHandle, uint32_t *, const char *const **),
        HRESULT (*p_value_fn)(PFLobbyHandle, const char *, const char **)) {
    Dictionary properties;
    if (p_lobby == nullptr || p_keys_fn == nullptr || p_value_fn == nullptr) {
        return properties;
    }

    uint32_t property_count = 0;
    const char *const *keys = nullptr;
    if (FAILED(p_keys_fn(p_lobby, &property_count, &keys)) || keys == nullptr) {
        return properties;
    }

    for (uint32_t i = 0; i < property_count; ++i) {
        const char *key = keys[i];
        if (key == nullptr) {
            continue;
        }

        const char *value = nullptr;
        if (SUCCEEDED(p_value_fn(p_lobby, key, &value)) && value != nullptr) {
            properties[String::utf8(key)] = String::utf8(value);
        }
    }

    return properties;
}

Dictionary get_member_property_dictionary(PFLobbyHandle p_lobby, const PFEntityKey *p_member) {
    Dictionary properties;
    if (p_lobby == nullptr || p_member == nullptr) {
        return properties;
    }

    uint32_t property_count = 0;
    const char *const *keys = nullptr;
    if (FAILED(PFLobbyGetMemberPropertyKeys(p_lobby, p_member, &property_count, &keys)) || keys == nullptr) {
        return properties;
    }

    for (uint32_t i = 0; i < property_count; ++i) {
        const char *key = keys[i];
        if (key == nullptr) {
            continue;
        }

        const char *value = nullptr;
        if (SUCCEEDED(PFLobbyGetMemberProperty(p_lobby, p_member, key, &value)) && value != nullptr) {
            properties[String::utf8(key)] = String::utf8(value);
        }
    }

    return properties;
}

bool validate_user_entity_handle(const Ref<PlayFabUser> &p_user, String *r_error_message) {
    if (!p_user.is_valid() || p_user->get_entity_handle() == nullptr) {
        if (r_error_message != nullptr) {
            *r_error_message = "PlayFab Multiplayer operations require a signed-in PlayFabUser with a valid entity handle.";
        }
        return false;
    }
    return true;
}

class MatchmakingLocalMemberStorage {
    std::vector<PFEntityHandle> m_local_users;
    std::vector<std::string> m_attribute_strings;
    std::vector<const char *> m_attribute_ptrs;
    Array m_user_members;

public:
    bool assign(
            const Ref<PlayFabUser> &p_requester,
            const Array &p_members,
            String *r_error_message,
            bool p_validate_handles = true) {
        m_local_users.clear();
        m_attribute_strings.clear();
        m_attribute_ptrs.clear();
        m_user_members.clear();

        bool requester_in_members = false;
        m_local_users.reserve(static_cast<size_t>(p_members.size() + 1));
        m_attribute_strings.reserve(static_cast<size_t>(p_members.size() + 1));
        for (int64_t i = 0; i < p_members.size(); ++i) {
            Ref<PlayFabUser> member_user;
            Dictionary attributes;

            if (p_members[i].get_type() == Variant::OBJECT) {
                Object *object = p_members[i].operator Object *();
                if (auto *matchmaking_member = Object::cast_to<PlayFabMatchmakingMember>(object)) {
                    member_user = matchmaking_member->get_user();
                    attributes = matchmaking_member->get_attributes();
                } else if (auto *playfab_user = Object::cast_to<PlayFabUser>(object)) {
                    member_user = Ref<PlayFabUser>(playfab_user);
                }
            }

            if (!member_user.is_valid() || (p_validate_handles && !validate_user_entity_handle(member_user, r_error_message))) {
                if (!member_user.is_valid() && r_error_message != nullptr) {
                    *r_error_message = "PlayFab Multiplayer operations require a signed-in PlayFabUser with a valid entity handle.";
                }
                return false;
            }

            if (member_user == p_requester) {
                requester_in_members = true;
            }
            m_local_users.push_back(member_user->get_entity_handle());
            m_attribute_strings.push_back(attributes.is_empty() ? std::string() : std::string(JSON::stringify(attributes).utf8().get_data()));
            m_user_members.push_back(member_user);
        }

        if (!requester_in_members) {
            if (!p_requester.is_valid() || (p_validate_handles && !validate_user_entity_handle(p_requester, r_error_message))) {
                if (!p_requester.is_valid() && r_error_message != nullptr) {
                    *r_error_message = "PlayFab Multiplayer operations require a signed-in PlayFabUser with a valid entity handle.";
                }
                return false;
            }
            m_local_users.push_back(p_requester->get_entity_handle());
            m_attribute_strings.push_back(std::string());
            m_user_members.push_back(p_requester);
        }

        m_attribute_ptrs.reserve(m_attribute_strings.size());
        for (const std::string &attributes : m_attribute_strings) {
            m_attribute_ptrs.push_back(attributes.c_str());
        }
        return true;
    }

    uint32_t count() const {
        return static_cast<uint32_t>(m_local_users.size());
    }

    const PFEntityHandle *users() const {
        return m_local_users.empty() ? nullptr : m_local_users.data();
    }

    const char *const *attributes() const {
        return m_attribute_ptrs.empty() ? nullptr : m_attribute_ptrs.data();
    }

    Array user_members() const {
        return m_user_members;
    }

    Array entity_keys() const {
        Array keys;
        for (int64_t i = 0; i < m_user_members.size(); ++i) {
            Object *object = m_user_members[i].operator Object *();
            if (auto *user = Object::cast_to<PlayFabUser>(object)) {
                keys.push_back(user->get_entity_key());
            }
        }
        return keys;
    }
};

class MatchmakingEntityKeyStorage {
    std::vector<std::string> m_ids;
    std::vector<std::string> m_types;
    std::vector<PFEntityKey> m_entity_keys;

public:
    bool assign(const Array &p_members_to_match_with, const Array &p_local_entity_keys, String *r_error_message) {
        m_ids.clear();
        m_types.clear();
        m_entity_keys.clear();

        std::set<std::pair<std::string, std::string>> local_keys;
        for (int64_t i = 0; i < p_local_entity_keys.size(); ++i) {
            if (p_local_entity_keys[i].get_type() != Variant::DICTIONARY) {
                continue;
            }
            const Dictionary key = p_local_entity_keys[i];
            const String id = String(key.get("id", String())).strip_edges();
            const String type = String(key.get("type", String())).strip_edges();
            if (!id.is_empty() && !type.is_empty()) {
                local_keys.emplace(std::string(id.utf8().get_data()), std::string(type.utf8().get_data()));
            }
        }

        std::set<std::pair<std::string, std::string>> remote_keys;
        m_ids.reserve(static_cast<size_t>(p_members_to_match_with.size()));
        m_types.reserve(static_cast<size_t>(p_members_to_match_with.size()));
        for (int64_t i = 0; i < p_members_to_match_with.size(); ++i) {
            if (p_members_to_match_with[i].get_type() != Variant::DICTIONARY) {
                if (r_error_message != nullptr) {
                    *r_error_message = "PlayFabMatchmakingTicketConfig.members_to_match_with entries must be Dictionaries.";
                }
                return false;
            }

            const Dictionary key = p_members_to_match_with[i];
            const Variant id_variant = key.get("id", Variant());
            const Variant type_variant = key.get("type", Variant());
            if ((id_variant.get_type() != Variant::STRING && id_variant.get_type() != Variant::STRING_NAME) ||
                    (type_variant.get_type() != Variant::STRING && type_variant.get_type() != Variant::STRING_NAME)) {
                if (r_error_message != nullptr) {
                    *r_error_message = "PlayFabMatchmakingTicketConfig.members_to_match_with id and type values must be String or StringName.";
                }
                return false;
            }

            const String id = String(id_variant).strip_edges();
            const String type = String(type_variant).strip_edges();
            if (id.is_empty() || type.is_empty()) {
                if (r_error_message != nullptr) {
                    *r_error_message = "PlayFabMatchmakingTicketConfig.members_to_match_with entries require non-empty id and type values.";
                }
                return false;
            }

            const std::pair<std::string, std::string> value(
                    std::string(id.utf8().get_data()),
                    std::string(type.utf8().get_data()));
            if (!remote_keys.insert(value).second) {
                if (r_error_message != nullptr) {
                    *r_error_message = "PlayFabMatchmakingTicketConfig.members_to_match_with cannot contain duplicate entity keys.";
                }
                return false;
            }
            if (local_keys.find(value) != local_keys.end()) {
                if (r_error_message != nullptr) {
                    *r_error_message = "PlayFabMatchmakingTicketConfig.members_to_match_with cannot contain a local ticket member.";
                }
                return false;
            }

            m_ids.push_back(value.first);
            m_types.push_back(value.second);
        }

        m_entity_keys.reserve(m_ids.size());
        for (size_t i = 0; i < m_ids.size(); ++i) {
            PFEntityKey key = {};
            key.id = m_ids[i].c_str();
            key.type = m_types[i].c_str();
            m_entity_keys.push_back(key);
        }
        return true;
    }

    uint32_t count() const {
        return static_cast<uint32_t>(m_entity_keys.size());
    }

    const PFEntityKey *values() const {
        return m_entity_keys.empty() ? nullptr : m_entity_keys.data();
    }

    Array copied_values() const {
        Array values;
        for (size_t i = 0; i < m_entity_keys.size(); ++i) {
            Dictionary key;
            key["id"] = m_entity_keys[i].id != nullptr ? String::utf8(m_entity_keys[i].id) : String();
            key["type"] = m_entity_keys[i].type != nullptr ? String::utf8(m_entity_keys[i].type) : String();
            values.push_back(key);
        }
        return values;
    }
};

PFLobbyAccessPolicy to_lobby_access_policy(int64_t p_value) {
    switch (p_value) {
        case PlayFabLobbyConfig::ACCESS_POLICY_PUBLIC:
            return PFLobbyAccessPolicy::Public;
        case PlayFabLobbyConfig::ACCESS_POLICY_FRIENDS:
            return PFLobbyAccessPolicy::Friends;
        case PlayFabLobbyConfig::ACCESS_POLICY_PRIVATE:
        default:
            return PFLobbyAccessPolicy::Private;
    }
}

PFLobbyOwnerMigrationPolicy to_lobby_owner_migration_policy(int64_t p_value) {
    switch (p_value) {
        case PlayFabLobbyConfig::OWNER_MIGRATION_MANUAL:
            return PFLobbyOwnerMigrationPolicy::Manual;
        case PlayFabLobbyConfig::OWNER_MIGRATION_NONE:
            return PFLobbyOwnerMigrationPolicy::None;
        case PlayFabLobbyConfig::OWNER_MIGRATION_AUTOMATIC:
        default:
            return PFLobbyOwnerMigrationPolicy::Automatic;
    }
}

int64_t from_lobby_access_policy(PFLobbyAccessPolicy p_value) {
    switch (p_value) {
        case PFLobbyAccessPolicy::Public:
            return PlayFabLobbyConfig::ACCESS_POLICY_PUBLIC;
        case PFLobbyAccessPolicy::Friends:
            return PlayFabLobbyConfig::ACCESS_POLICY_FRIENDS;
        case PFLobbyAccessPolicy::Private:
        default:
            return PlayFabLobbyConfig::ACCESS_POLICY_PRIVATE;
    }
}

int64_t from_lobby_owner_migration_policy(PFLobbyOwnerMigrationPolicy p_value) {
    switch (p_value) {
        case PFLobbyOwnerMigrationPolicy::Manual:
            return PlayFabLobbyConfig::OWNER_MIGRATION_MANUAL;
        case PFLobbyOwnerMigrationPolicy::None:
            return PlayFabLobbyConfig::OWNER_MIGRATION_NONE;
        case PFLobbyOwnerMigrationPolicy::Automatic:
        default:
            return PlayFabLobbyConfig::OWNER_MIGRATION_AUTOMATIC;
    }
}

int64_t from_lobby_membership_lock(PFLobbyMembershipLock p_value) {
    return p_value == PFLobbyMembershipLock::Locked ? PlayFabLobby::MEMBERSHIP_LOCK_LOCKED : PlayFabLobby::MEMBERSHIP_LOCK_UNLOCKED;
}

int64_t from_member_connection_status(PFLobbyMemberConnectionStatus p_value) {
    return p_value == PFLobbyMemberConnectionStatus::Connected ? PlayFabLobbyMember::CONNECTION_STATUS_CONNECTED : PlayFabLobbyMember::CONNECTION_STATUS_NOT_CONNECTED;
}

int64_t from_member_removed_reason(PFLobbyMemberRemovedReason p_value) {
    switch (p_value) {
        case PFLobbyMemberRemovedReason::LocalUserForciblyRemoved:
            return PlayFabLobby::MEMBER_REMOVED_LOCAL_USER_FORCIBLY_REMOVED;
        case PFLobbyMemberRemovedReason::RemoteUserLeftLobby:
            return PlayFabLobby::MEMBER_REMOVED_REMOTE_USER_LEFT_LOBBY;
        case PFLobbyMemberRemovedReason::LocalUserLeftLobby:
        default:
            return PlayFabLobby::MEMBER_REMOVED_LOCAL_USER_LEFT_LOBBY;
    }
}

int64_t from_disconnecting_reason(PFLobbyDisconnectingReason p_value) {
    switch (p_value) {
        case PFLobbyDisconnectingReason::LobbyDeleted:
            return PlayFabLobby::DISCONNECTING_LOBBY_DELETED;
        case PFLobbyDisconnectingReason::ConnectionInterruption:
            return PlayFabLobby::DISCONNECTING_CONNECTION_INTERRUPTION;
        case PFLobbyDisconnectingReason::LobbyServerLeft:
            return PlayFabLobby::DISCONNECTING_LOBBY_SERVER_LEFT;
        case PFLobbyDisconnectingReason::NoLocalMembers:
        default:
            return PlayFabLobby::DISCONNECTING_NO_LOCAL_MEMBERS;
    }
}

// Only NoLocalMembers is an ordinary end-of-session; every other reason means
// the title lost the lobby without asking. Callers must be able to tell those
// apart from a normal leave_async() completion.
//
// REASON_NONE means no Disconnecting state change preceded the Disconnected
// one, so the runtime cannot prove the disconnect was intentional. Treat that
// as a failure: DISCONNECTED is only reported OK for
// DISCONNECTING_NO_LOCAL_MEMBERS.
bool disconnecting_reason_is_failure(int64_t p_reason) {
    return p_reason != PlayFabLobby::DISCONNECTING_NO_LOCAL_MEMBERS;
}

String disconnecting_reason_message(int64_t p_reason) {
    switch (p_reason) {
        case PlayFabLobby::DISCONNECTING_LOBBY_DELETED:
            return "The PlayFab lobby was deleted by its server owner or expired due to inactivity.";
        case PlayFabLobby::DISCONNECTING_CONNECTION_INTERRUPTION:
            return "The client lost its connection to the PlayFab Lobby notification service.";
        case PlayFabLobby::DISCONNECTING_LOBBY_SERVER_LEFT:
            return "The PlayFab lobby's server owner left the lobby.";
        case PlayFabLobbyStateChange::REASON_NONE:
            return "The client was disconnected from the PlayFab lobby without a preceding DISCONNECTING notification, so the reason is unknown.";
        default:
            return "The client is no longer connected to the PlayFab lobby.";
    }
}

// Backing storage for the optional (pointer-typed) fields of
// PFLobbyDataUpdate. The instance must outlive the
// PFLobbyPostUpdateWithEntityHandle call that reads through those pointers.
struct LobbyDataUpdateStorage {
    uint32_t max_member_count = 0;
    PFLobbyAccessPolicy access_policy = PFLobbyAccessPolicy::Private;
    PFLobbyMembershipLock membership_lock = PFLobbyMembershipLock::Unlocked;
    bool restrict_invites_to_lobby_owner = false;
    CharString new_owner_id;
    CharString new_owner_type;
    PFEntityKey new_owner = {};
};

String ticket_status_to_string(PFMatchmakingTicketStatus p_status) {
    switch (p_status) {
        case PFMatchmakingTicketStatus::Creating:
            return "creating";
        case PFMatchmakingTicketStatus::Joining:
            return "joining";
        case PFMatchmakingTicketStatus::WaitingForPlayers:
            return "waiting_for_players";
        case PFMatchmakingTicketStatus::WaitingForMatch:
            return "waiting_for_match";
        case PFMatchmakingTicketStatus::Matched:
            return "matched";
        case PFMatchmakingTicketStatus::Canceled:
            return "cancelled";
        case PFMatchmakingTicketStatus::Failed:
            return "failed";
    }
    return "unknown";
}

enum MatchTicketJoinReadiness : int64_t {
    MATCH_TICKET_JOIN_PENDING = 0,
    MATCH_TICKET_JOIN_ACCEPTED = 1,
    MATCH_TICKET_JOIN_CANCELLED = 2,
    MATCH_TICKET_JOIN_FAILED = 3,
};

MatchTicketJoinReadiness match_ticket_join_readiness(int64_t p_status) {
    switch (p_status) {
        case PlayFabMatchTicket::STATUS_WAITING_FOR_PLAYERS:
        case PlayFabMatchTicket::STATUS_WAITING_FOR_MATCH:
        case PlayFabMatchTicket::STATUS_MATCHED:
            return MATCH_TICKET_JOIN_ACCEPTED;
        case PlayFabMatchTicket::STATUS_CANCELLED:
            return MATCH_TICKET_JOIN_CANCELLED;
        case PlayFabMatchTicket::STATUS_FAILED:
            return MATCH_TICKET_JOIN_FAILED;
        case PlayFabMatchTicket::STATUS_CREATING:
        case PlayFabMatchTicket::STATUS_JOINING:
        default:
            return MATCH_TICKET_JOIN_PENDING;
    }
}

Ref<PlayFabResult> match_ticket_join_completion_result(
        const Ref<PlayFabMatchTicket> &p_ticket,
        const Ref<PlayFabResult> &p_terminal_result = Ref<PlayFabResult>()) {
    if (p_terminal_result.is_null()) {
        if (p_ticket->is_complete() || p_ticket->get_ticket_id().is_empty()) {
            return Ref<PlayFabResult>();
        }
        return match_ticket_join_readiness(p_ticket->get_status()) == MATCH_TICKET_JOIN_ACCEPTED ?
                PlayFabResult::ok_result(p_ticket) :
                Ref<PlayFabResult>();
    }

    if (!p_terminal_result->is_ok()) {
        const HRESULT hresult = static_cast<HRESULT>(p_terminal_result->get_hresult());
        return PlayFabResult::error_result(
                FAILED(hresult) ? hresult : E_FAIL,
                "match_ticket_join_failed",
                "The PlayFab matchmaking ticket rejected the join. " + p_terminal_result->get_message(),
                p_ticket);
    }

    if (p_ticket->is_cancelled()) {
        return PlayFabResult::error_result(
                E_ABORT,
                "match_ticket_join_cancelled",
                "The PlayFab matchmaking ticket join was cancelled before the service accepted it.",
                p_ticket);
    }

    if (p_ticket->get_ticket_id().is_empty()) {
        return PlayFabResult::error_result(
                E_FAIL,
                "match_ticket_join_failed",
                "The PlayFab matchmaking ticket completed before a ticket_id was assigned.",
                p_ticket);
    }

    return PlayFabResult::ok_result(p_ticket);
}

Ref<PlayFabResult> match_ticket_create_completion_result(
        const Ref<PlayFabMatchTicket> &p_ticket,
        const Ref<PlayFabResult> &p_terminal_result = Ref<PlayFabResult>()) {
    if (p_terminal_result.is_null()) {
        if (p_ticket->is_complete() || p_ticket->get_ticket_id().is_empty()) {
            return Ref<PlayFabResult>();
        }
        return PlayFabResult::ok_result(p_ticket);
    }

    if (!p_terminal_result->is_ok()) {
        const HRESULT hresult = static_cast<HRESULT>(p_terminal_result->get_hresult());
        return PlayFabResult::error_result(
                FAILED(hresult) ? hresult : E_FAIL,
                "match_ticket_create_failed",
                "The PlayFab matchmaking ticket failed before creation completed. " + p_terminal_result->get_message(),
                p_ticket->get_properties());
    }

    if (p_ticket->is_cancelled()) {
        return PlayFabResult::error_result(
                E_ABORT,
                "match_ticket_create_cancelled",
                "The PlayFab matchmaking ticket was cancelled before creation completed.",
                p_ticket->get_properties());
    }

    if (p_ticket->get_ticket_id().is_empty()) {
        return PlayFabResult::error_result(
                E_FAIL,
                "match_ticket_create_failed",
                "The PlayFab matchmaking ticket completed before a ticket_id was assigned.",
                p_ticket->get_properties());
    }

    return PlayFabResult::ok_result(p_ticket);
}

} // namespace

struct PlayFabMultiplayer::PendingOperation {
    int64_t kind = 0;
    Ref<PlayFabPendingSignal> pending_signal;
    Ref<PlayFabLobby> lobby;
    Ref<PlayFabMatchTicket> ticket;
    Ref<PlayFabUser> user;
    Dictionary local_member_property_update;
    bool has_local_member_property_update = false;
    bool replace_local_member_properties = false;
    // Owned copy of the force-remove target so the native key stays valid for
    // the whole call.
    std::string target_entity_id;
    std::string target_entity_type;
    Ref<PlayFabResult> shutdown_result;
};

void PlayFabMultiplayerConfig::_bind_methods() {}

void PlayFabLobbyConfig::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_max_players"), &PlayFabLobbyConfig::get_max_players);
    ClassDB::bind_method(D_METHOD("set_max_players", "max_players"), &PlayFabLobbyConfig::set_max_players);
    ClassDB::bind_method(D_METHOD("get_access_policy"), &PlayFabLobbyConfig::get_access_policy);
    ClassDB::bind_method(D_METHOD("set_access_policy", "access_policy"), &PlayFabLobbyConfig::set_access_policy);
    ClassDB::bind_method(D_METHOD("get_owner_migration_policy"), &PlayFabLobbyConfig::get_owner_migration_policy);
    ClassDB::bind_method(D_METHOD("set_owner_migration_policy", "owner_migration_policy"), &PlayFabLobbyConfig::set_owner_migration_policy);
    ClassDB::bind_method(D_METHOD("get_search_properties"), &PlayFabLobbyConfig::get_search_properties);
    ClassDB::bind_method(D_METHOD("set_search_properties", "search_properties"), &PlayFabLobbyConfig::set_search_properties);
    ClassDB::bind_method(D_METHOD("get_lobby_properties"), &PlayFabLobbyConfig::get_lobby_properties);
    ClassDB::bind_method(D_METHOD("set_lobby_properties", "lobby_properties"), &PlayFabLobbyConfig::set_lobby_properties);
    ClassDB::bind_method(D_METHOD("get_member_properties"), &PlayFabLobbyConfig::get_member_properties);
    ClassDB::bind_method(D_METHOD("set_member_properties", "member_properties"), &PlayFabLobbyConfig::set_member_properties);
    ClassDB::bind_method(D_METHOD("get_restrict_invites_to_lobby_owner"), &PlayFabLobbyConfig::get_restrict_invites_to_lobby_owner);
    ClassDB::bind_method(D_METHOD("set_restrict_invites_to_lobby_owner", "restrict"), &PlayFabLobbyConfig::set_restrict_invites_to_lobby_owner);

    ADD_PROPERTY(PropertyInfo(Variant::INT, "max_players"), "set_max_players", "get_max_players");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "access_policy"), "set_access_policy", "get_access_policy");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "owner_migration_policy"), "set_owner_migration_policy", "get_owner_migration_policy");
    ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "search_properties"), "set_search_properties", "get_search_properties");
    ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "lobby_properties"), "set_lobby_properties", "get_lobby_properties");
    ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "member_properties"), "set_member_properties", "get_member_properties");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "restrict_invites_to_lobby_owner"), "set_restrict_invites_to_lobby_owner", "get_restrict_invites_to_lobby_owner");

    BIND_CONSTANT(ACCESS_POLICY_PUBLIC);
    BIND_CONSTANT(ACCESS_POLICY_FRIENDS);
    BIND_CONSTANT(ACCESS_POLICY_PRIVATE);
    BIND_CONSTANT(OWNER_MIGRATION_AUTOMATIC);
    BIND_CONSTANT(OWNER_MIGRATION_MANUAL);
    BIND_CONSTANT(OWNER_MIGRATION_NONE);
}

int64_t PlayFabLobbyConfig::get_max_players() const { return m_max_players; }
void PlayFabLobbyConfig::set_max_players(int64_t p_max_players) { m_max_players = p_max_players; }
int64_t PlayFabLobbyConfig::get_access_policy() const { return m_access_policy; }
void PlayFabLobbyConfig::set_access_policy(int64_t p_access_policy) { m_access_policy = p_access_policy; }
int64_t PlayFabLobbyConfig::get_owner_migration_policy() const { return m_owner_migration_policy; }
void PlayFabLobbyConfig::set_owner_migration_policy(int64_t p_owner_migration_policy) { m_owner_migration_policy = p_owner_migration_policy; }
Dictionary PlayFabLobbyConfig::get_search_properties() const { return m_search_properties; }
void PlayFabLobbyConfig::set_search_properties(const Dictionary &p_properties) { m_search_properties = p_properties; }
Dictionary PlayFabLobbyConfig::get_lobby_properties() const { return m_lobby_properties; }
void PlayFabLobbyConfig::set_lobby_properties(const Dictionary &p_properties) { m_lobby_properties = p_properties; }
Dictionary PlayFabLobbyConfig::get_member_properties() const { return m_member_properties; }
void PlayFabLobbyConfig::set_member_properties(const Dictionary &p_properties) { m_member_properties = p_properties; }
bool PlayFabLobbyConfig::get_restrict_invites_to_lobby_owner() const { return m_restrict_invites_to_lobby_owner; }
void PlayFabLobbyConfig::set_restrict_invites_to_lobby_owner(bool p_restrict) { m_restrict_invites_to_lobby_owner = p_restrict; }

void PlayFabLobbyUpdateConfig::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_membership_lock"), &PlayFabLobbyUpdateConfig::get_membership_lock);
    ClassDB::bind_method(D_METHOD("set_membership_lock", "membership_lock"), &PlayFabLobbyUpdateConfig::set_membership_lock);
    ClassDB::bind_method(D_METHOD("has_membership_lock"), &PlayFabLobbyUpdateConfig::has_membership_lock);
    ClassDB::bind_method(D_METHOD("clear_membership_lock"), &PlayFabLobbyUpdateConfig::clear_membership_lock);
    ClassDB::bind_method(D_METHOD("get_access_policy"), &PlayFabLobbyUpdateConfig::get_access_policy);
    ClassDB::bind_method(D_METHOD("set_access_policy", "access_policy"), &PlayFabLobbyUpdateConfig::set_access_policy);
    ClassDB::bind_method(D_METHOD("has_access_policy"), &PlayFabLobbyUpdateConfig::has_access_policy);
    ClassDB::bind_method(D_METHOD("clear_access_policy"), &PlayFabLobbyUpdateConfig::clear_access_policy);
    ClassDB::bind_method(D_METHOD("get_max_member_count"), &PlayFabLobbyUpdateConfig::get_max_member_count);
    ClassDB::bind_method(D_METHOD("set_max_member_count", "max_member_count"), &PlayFabLobbyUpdateConfig::set_max_member_count);
    ClassDB::bind_method(D_METHOD("has_max_member_count"), &PlayFabLobbyUpdateConfig::has_max_member_count);
    ClassDB::bind_method(D_METHOD("clear_max_member_count"), &PlayFabLobbyUpdateConfig::clear_max_member_count);
    ClassDB::bind_method(D_METHOD("get_restrict_invites_to_lobby_owner"), &PlayFabLobbyUpdateConfig::get_restrict_invites_to_lobby_owner);
    ClassDB::bind_method(D_METHOD("set_restrict_invites_to_lobby_owner", "restrict"), &PlayFabLobbyUpdateConfig::set_restrict_invites_to_lobby_owner);
    ClassDB::bind_method(D_METHOD("has_restrict_invites_to_lobby_owner"), &PlayFabLobbyUpdateConfig::has_restrict_invites_to_lobby_owner);
    ClassDB::bind_method(D_METHOD("clear_restrict_invites_to_lobby_owner"), &PlayFabLobbyUpdateConfig::clear_restrict_invites_to_lobby_owner);
    ClassDB::bind_method(D_METHOD("get_new_owner_entity_key"), &PlayFabLobbyUpdateConfig::get_new_owner_entity_key);
    ClassDB::bind_method(D_METHOD("set_new_owner_entity_key", "entity_key"), &PlayFabLobbyUpdateConfig::set_new_owner_entity_key);
    ClassDB::bind_method(D_METHOD("has_new_owner_entity_key"), &PlayFabLobbyUpdateConfig::has_new_owner_entity_key);
    ClassDB::bind_method(D_METHOD("clear_new_owner_entity_key"), &PlayFabLobbyUpdateConfig::clear_new_owner_entity_key);
    ClassDB::bind_method(D_METHOD("get_search_properties"), &PlayFabLobbyUpdateConfig::get_search_properties);
    ClassDB::bind_method(D_METHOD("set_search_properties", "search_properties"), &PlayFabLobbyUpdateConfig::set_search_properties);
    ClassDB::bind_method(D_METHOD("has_search_properties"), &PlayFabLobbyUpdateConfig::has_search_properties);
    ClassDB::bind_method(D_METHOD("clear_search_properties"), &PlayFabLobbyUpdateConfig::clear_search_properties);
    ClassDB::bind_method(D_METHOD("get_lobby_properties"), &PlayFabLobbyUpdateConfig::get_lobby_properties);
    ClassDB::bind_method(D_METHOD("set_lobby_properties", "lobby_properties"), &PlayFabLobbyUpdateConfig::set_lobby_properties);
    ClassDB::bind_method(D_METHOD("has_lobby_properties"), &PlayFabLobbyUpdateConfig::has_lobby_properties);
    ClassDB::bind_method(D_METHOD("clear_lobby_properties"), &PlayFabLobbyUpdateConfig::clear_lobby_properties);
    ClassDB::bind_method(D_METHOD("is_empty"), &PlayFabLobbyUpdateConfig::is_empty);

    // Assigning any property marks that field present; use the matching
    // clear_*() to return it to "unchanged".
    ADD_PROPERTY(PropertyInfo(Variant::INT, "membership_lock"), "set_membership_lock", "get_membership_lock");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "access_policy"), "set_access_policy", "get_access_policy");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "max_member_count"), "set_max_member_count", "get_max_member_count");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "restrict_invites_to_lobby_owner"), "set_restrict_invites_to_lobby_owner", "get_restrict_invites_to_lobby_owner");
    ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "new_owner_entity_key"), "set_new_owner_entity_key", "get_new_owner_entity_key");
    ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "search_properties"), "set_search_properties", "get_search_properties");
    ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "lobby_properties"), "set_lobby_properties", "get_lobby_properties");

    BIND_CONSTANT(ACCESS_POLICY_PUBLIC);
    BIND_CONSTANT(ACCESS_POLICY_FRIENDS);
    BIND_CONSTANT(ACCESS_POLICY_PRIVATE);
    BIND_CONSTANT(MEMBERSHIP_LOCK_UNLOCKED);
    BIND_CONSTANT(MEMBERSHIP_LOCK_LOCKED);
}

int64_t PlayFabLobbyUpdateConfig::get_membership_lock() const { return m_membership_lock; }
void PlayFabLobbyUpdateConfig::set_membership_lock(int64_t p_membership_lock) {
    m_membership_lock = p_membership_lock;
    m_has_membership_lock = true;
}
bool PlayFabLobbyUpdateConfig::has_membership_lock() const { return m_has_membership_lock; }
void PlayFabLobbyUpdateConfig::clear_membership_lock() {
    m_membership_lock = MEMBERSHIP_LOCK_UNLOCKED;
    m_has_membership_lock = false;
}

int64_t PlayFabLobbyUpdateConfig::get_access_policy() const { return m_access_policy; }
void PlayFabLobbyUpdateConfig::set_access_policy(int64_t p_access_policy) {
    m_access_policy = p_access_policy;
    m_has_access_policy = true;
}
bool PlayFabLobbyUpdateConfig::has_access_policy() const { return m_has_access_policy; }
void PlayFabLobbyUpdateConfig::clear_access_policy() {
    m_access_policy = ACCESS_POLICY_PRIVATE;
    m_has_access_policy = false;
}

int64_t PlayFabLobbyUpdateConfig::get_max_member_count() const { return m_max_member_count; }
void PlayFabLobbyUpdateConfig::set_max_member_count(int64_t p_max_member_count) {
    m_max_member_count = p_max_member_count;
    m_has_max_member_count = true;
}
bool PlayFabLobbyUpdateConfig::has_max_member_count() const { return m_has_max_member_count; }
void PlayFabLobbyUpdateConfig::clear_max_member_count() {
    m_max_member_count = 0;
    m_has_max_member_count = false;
}

bool PlayFabLobbyUpdateConfig::get_restrict_invites_to_lobby_owner() const { return m_restrict_invites_to_lobby_owner; }
void PlayFabLobbyUpdateConfig::set_restrict_invites_to_lobby_owner(bool p_restrict) {
    m_restrict_invites_to_lobby_owner = p_restrict;
    m_has_restrict_invites_to_lobby_owner = true;
}
bool PlayFabLobbyUpdateConfig::has_restrict_invites_to_lobby_owner() const { return m_has_restrict_invites_to_lobby_owner; }
void PlayFabLobbyUpdateConfig::clear_restrict_invites_to_lobby_owner() {
    m_restrict_invites_to_lobby_owner = false;
    m_has_restrict_invites_to_lobby_owner = false;
}

Dictionary PlayFabLobbyUpdateConfig::get_new_owner_entity_key() const { return m_new_owner_entity_key; }
void PlayFabLobbyUpdateConfig::set_new_owner_entity_key(const Dictionary &p_entity_key) {
    m_new_owner_entity_key = p_entity_key;
    m_has_new_owner_entity_key = true;
}
bool PlayFabLobbyUpdateConfig::has_new_owner_entity_key() const { return m_has_new_owner_entity_key; }
void PlayFabLobbyUpdateConfig::clear_new_owner_entity_key() {
    m_new_owner_entity_key = Dictionary();
    m_has_new_owner_entity_key = false;
}

Dictionary PlayFabLobbyUpdateConfig::get_search_properties() const { return m_search_properties; }
void PlayFabLobbyUpdateConfig::set_search_properties(const Dictionary &p_properties) {
    m_search_properties = p_properties;
    m_has_search_properties = true;
}
bool PlayFabLobbyUpdateConfig::has_search_properties() const { return m_has_search_properties; }
void PlayFabLobbyUpdateConfig::clear_search_properties() {
    m_search_properties = Dictionary();
    m_has_search_properties = false;
}

Dictionary PlayFabLobbyUpdateConfig::get_lobby_properties() const { return m_lobby_properties; }
void PlayFabLobbyUpdateConfig::set_lobby_properties(const Dictionary &p_properties) {
    m_lobby_properties = p_properties;
    m_has_lobby_properties = true;
}
bool PlayFabLobbyUpdateConfig::has_lobby_properties() const { return m_has_lobby_properties; }
void PlayFabLobbyUpdateConfig::clear_lobby_properties() {
    m_lobby_properties = Dictionary();
    m_has_lobby_properties = false;
}

bool PlayFabLobbyUpdateConfig::is_empty() const {
    return !m_has_membership_lock && !m_has_access_policy && !m_has_max_member_count &&
            !m_has_restrict_invites_to_lobby_owner && !m_has_new_owner_entity_key &&
            !m_has_search_properties && !m_has_lobby_properties;
}

void PlayFabLobbyJoinConfig::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_member_properties"), &PlayFabLobbyJoinConfig::get_member_properties);
    ClassDB::bind_method(D_METHOD("set_member_properties", "member_properties"), &PlayFabLobbyJoinConfig::set_member_properties);

    ClassDB::bind_method(D_METHOD("get_max_member_count"), &PlayFabLobbyJoinConfig::get_max_member_count);
    ClassDB::bind_method(D_METHOD("set_max_member_count", "max_member_count"), &PlayFabLobbyJoinConfig::set_max_member_count);
    ClassDB::bind_method(D_METHOD("has_max_member_count"), &PlayFabLobbyJoinConfig::has_max_member_count);
    ClassDB::bind_method(D_METHOD("clear_max_member_count"), &PlayFabLobbyJoinConfig::clear_max_member_count);

    ClassDB::bind_method(D_METHOD("get_access_policy"), &PlayFabLobbyJoinConfig::get_access_policy);
    ClassDB::bind_method(D_METHOD("set_access_policy", "access_policy"), &PlayFabLobbyJoinConfig::set_access_policy);
    ClassDB::bind_method(D_METHOD("has_access_policy"), &PlayFabLobbyJoinConfig::has_access_policy);
    ClassDB::bind_method(D_METHOD("clear_access_policy"), &PlayFabLobbyJoinConfig::clear_access_policy);

    ClassDB::bind_method(D_METHOD("get_owner_migration_policy"), &PlayFabLobbyJoinConfig::get_owner_migration_policy);
    ClassDB::bind_method(D_METHOD("set_owner_migration_policy", "owner_migration_policy"), &PlayFabLobbyJoinConfig::set_owner_migration_policy);
    ClassDB::bind_method(D_METHOD("has_owner_migration_policy"), &PlayFabLobbyJoinConfig::has_owner_migration_policy);
    ClassDB::bind_method(D_METHOD("clear_owner_migration_policy"), &PlayFabLobbyJoinConfig::clear_owner_migration_policy);

    ClassDB::bind_method(D_METHOD("get_restrict_invites_to_lobby_owner"), &PlayFabLobbyJoinConfig::get_restrict_invites_to_lobby_owner);
    ClassDB::bind_method(D_METHOD("set_restrict_invites_to_lobby_owner", "restrict"), &PlayFabLobbyJoinConfig::set_restrict_invites_to_lobby_owner);
    ClassDB::bind_method(D_METHOD("has_restrict_invites_to_lobby_owner"), &PlayFabLobbyJoinConfig::has_restrict_invites_to_lobby_owner);
    ClassDB::bind_method(D_METHOD("clear_restrict_invites_to_lobby_owner"), &PlayFabLobbyJoinConfig::clear_restrict_invites_to_lobby_owner);
    ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "member_properties"), "set_member_properties", "get_member_properties");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "max_member_count"), "set_max_member_count", "get_max_member_count");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "access_policy"), "set_access_policy", "get_access_policy");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "owner_migration_policy"), "set_owner_migration_policy", "get_owner_migration_policy");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "restrict_invites_to_lobby_owner"), "set_restrict_invites_to_lobby_owner", "get_restrict_invites_to_lobby_owner");
}

Dictionary PlayFabLobbyJoinConfig::get_member_properties() const { return m_member_properties; }
void PlayFabLobbyJoinConfig::set_member_properties(const Dictionary &p_properties) { m_member_properties = p_properties; }

int64_t PlayFabLobbyJoinConfig::get_max_member_count() const { return m_max_member_count; }
void PlayFabLobbyJoinConfig::set_max_member_count(int64_t p_max_member_count) {
    m_max_member_count = p_max_member_count;
    m_has_max_member_count = true;
}
bool PlayFabLobbyJoinConfig::has_max_member_count() const { return m_has_max_member_count; }
void PlayFabLobbyJoinConfig::clear_max_member_count() {
    m_max_member_count = DEFAULT_MAX_MEMBER_COUNT;
    m_has_max_member_count = false;
}

int64_t PlayFabLobbyJoinConfig::get_access_policy() const { return m_access_policy; }
void PlayFabLobbyJoinConfig::set_access_policy(int64_t p_access_policy) {
    m_access_policy = p_access_policy;
    m_has_access_policy = true;
}
bool PlayFabLobbyJoinConfig::has_access_policy() const { return m_has_access_policy; }
void PlayFabLobbyJoinConfig::clear_access_policy() {
    m_access_policy = DEFAULT_ACCESS_POLICY;
    m_has_access_policy = false;
}

int64_t PlayFabLobbyJoinConfig::get_owner_migration_policy() const { return m_owner_migration_policy; }
void PlayFabLobbyJoinConfig::set_owner_migration_policy(int64_t p_owner_migration_policy) {
    m_owner_migration_policy = p_owner_migration_policy;
    m_has_owner_migration_policy = true;
}
bool PlayFabLobbyJoinConfig::has_owner_migration_policy() const { return m_has_owner_migration_policy; }
void PlayFabLobbyJoinConfig::clear_owner_migration_policy() {
    m_owner_migration_policy = DEFAULT_OWNER_MIGRATION_POLICY;
    m_has_owner_migration_policy = false;
}

bool PlayFabLobbyJoinConfig::get_restrict_invites_to_lobby_owner() const { return m_restrict_invites_to_lobby_owner; }
void PlayFabLobbyJoinConfig::set_restrict_invites_to_lobby_owner(bool p_restrict) {
    m_restrict_invites_to_lobby_owner = p_restrict;
    m_has_restrict_invites_to_lobby_owner = true;
}
bool PlayFabLobbyJoinConfig::has_restrict_invites_to_lobby_owner() const { return m_has_restrict_invites_to_lobby_owner; }
void PlayFabLobbyJoinConfig::clear_restrict_invites_to_lobby_owner() {
    m_restrict_invites_to_lobby_owner = false;
    m_has_restrict_invites_to_lobby_owner = false;
}
void PlayFabLobbySearchFriendsFilter::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_include_steam_friends"), &PlayFabLobbySearchFriendsFilter::get_include_steam_friends);
    ClassDB::bind_method(D_METHOD("set_include_steam_friends", "include"), &PlayFabLobbySearchFriendsFilter::set_include_steam_friends);
    ClassDB::bind_method(D_METHOD("get_include_facebook_friends"), &PlayFabLobbySearchFriendsFilter::get_include_facebook_friends);
    ClassDB::bind_method(D_METHOD("set_include_facebook_friends", "include"), &PlayFabLobbySearchFriendsFilter::set_include_facebook_friends);
    ClassDB::bind_method(D_METHOD("get_xbox_friends_token"), &PlayFabLobbySearchFriendsFilter::get_xbox_friends_token);
    ClassDB::bind_method(D_METHOD("set_xbox_friends_token", "token"), &PlayFabLobbySearchFriendsFilter::set_xbox_friends_token);
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "include_steam_friends"), "set_include_steam_friends", "get_include_steam_friends");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "include_facebook_friends"), "set_include_facebook_friends", "get_include_facebook_friends");
    // PROPERTY_USAGE_NONE keeps the secret token out of inspectors and
    // serialization while it stays readable from script.
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "xbox_friends_token", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_NONE), "set_xbox_friends_token", "get_xbox_friends_token");
}

String PlayFabLobbySearchFriendsFilter::_to_string() const {
    return vformat("<PlayFabLobbySearchFriendsFilter steam=%s facebook=%s xbox_token=%s>",
            m_include_steam_friends ? "true" : "false",
            m_include_facebook_friends ? "true" : "false",
            m_xbox_friends_token.is_empty() ? "unset" : "set");
}

bool PlayFabLobbySearchFriendsFilter::get_include_steam_friends() const { return m_include_steam_friends; }
void PlayFabLobbySearchFriendsFilter::set_include_steam_friends(bool p_include) { m_include_steam_friends = p_include; }
bool PlayFabLobbySearchFriendsFilter::get_include_facebook_friends() const { return m_include_facebook_friends; }
void PlayFabLobbySearchFriendsFilter::set_include_facebook_friends(bool p_include) { m_include_facebook_friends = p_include; }
String PlayFabLobbySearchFriendsFilter::get_xbox_friends_token() const { return m_xbox_friends_token; }
void PlayFabLobbySearchFriendsFilter::set_xbox_friends_token(const String &p_token) { m_xbox_friends_token = p_token; }

void PlayFabLobbySearchConfig::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_filter"), &PlayFabLobbySearchConfig::get_filter);
    ClassDB::bind_method(D_METHOD("set_filter", "filter"), &PlayFabLobbySearchConfig::set_filter);
    ClassDB::bind_method(D_METHOD("get_order_by"), &PlayFabLobbySearchConfig::get_order_by);
    ClassDB::bind_method(D_METHOD("set_order_by", "order_by"), &PlayFabLobbySearchConfig::set_order_by);
    ClassDB::bind_method(D_METHOD("get_max_results"), &PlayFabLobbySearchConfig::get_max_results);
    ClassDB::bind_method(D_METHOD("set_max_results", "max_results"), &PlayFabLobbySearchConfig::set_max_results);
    ClassDB::bind_method(D_METHOD("get_friends_filter"), &PlayFabLobbySearchConfig::get_friends_filter);
    ClassDB::bind_method(D_METHOD("set_friends_filter", "friends_filter"), &PlayFabLobbySearchConfig::set_friends_filter);
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "filter"), "set_filter", "get_filter");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "order_by"), "set_order_by", "get_order_by");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "max_results"), "set_max_results", "get_max_results");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "friends_filter", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_DEFAULT, "PlayFabLobbySearchFriendsFilter"), "set_friends_filter", "get_friends_filter");
}

String PlayFabLobbySearchConfig::get_filter() const { return m_filter; }
void PlayFabLobbySearchConfig::set_filter(const String &p_filter) { m_filter = p_filter; }
String PlayFabLobbySearchConfig::get_order_by() const { return m_order_by; }
void PlayFabLobbySearchConfig::set_order_by(const String &p_order_by) { m_order_by = p_order_by; }
int64_t PlayFabLobbySearchConfig::get_max_results() const { return m_max_results; }
void PlayFabLobbySearchConfig::set_max_results(int64_t p_max_results) { m_max_results = p_max_results; }
Ref<PlayFabLobbySearchFriendsFilter> PlayFabLobbySearchConfig::get_friends_filter() const { return m_friends_filter; }
void PlayFabLobbySearchConfig::set_friends_filter(const Ref<PlayFabLobbySearchFriendsFilter> &p_friends_filter) { m_friends_filter = p_friends_filter; }

void PlayFabMatchmakingMember::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_user"), &PlayFabMatchmakingMember::get_user);
    ClassDB::bind_method(D_METHOD("set_user", "user"), &PlayFabMatchmakingMember::set_user);
    ClassDB::bind_method(D_METHOD("get_attributes"), &PlayFabMatchmakingMember::get_attributes);
    ClassDB::bind_method(D_METHOD("set_attributes", "attributes"), &PlayFabMatchmakingMember::set_attributes);
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "user", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_DEFAULT, "PlayFabUser"), "set_user", "get_user");
    ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "attributes"), "set_attributes", "get_attributes");
}

Ref<PlayFabUser> PlayFabMatchmakingMember::get_user() const { return m_user; }
void PlayFabMatchmakingMember::set_user(const Ref<PlayFabUser> &p_user) { m_user = p_user; }
Dictionary PlayFabMatchmakingMember::get_attributes() const { return m_attributes; }
void PlayFabMatchmakingMember::set_attributes(const Dictionary &p_attributes) { m_attributes = p_attributes; }

void PlayFabMatchmakingTicketConfig::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_queue_name"), &PlayFabMatchmakingTicketConfig::get_queue_name);
    ClassDB::bind_method(D_METHOD("set_queue_name", "queue_name"), &PlayFabMatchmakingTicketConfig::set_queue_name);
    ClassDB::bind_method(D_METHOD("get_timeout_seconds"), &PlayFabMatchmakingTicketConfig::get_timeout_seconds);
    ClassDB::bind_method(D_METHOD("set_timeout_seconds", "timeout_seconds"), &PlayFabMatchmakingTicketConfig::set_timeout_seconds);
    ClassDB::bind_method(D_METHOD("get_members"), &PlayFabMatchmakingTicketConfig::get_members);
    ClassDB::bind_method(D_METHOD("set_members", "members"), &PlayFabMatchmakingTicketConfig::set_members);
    ClassDB::bind_method(D_METHOD("get_members_to_match_with"), &PlayFabMatchmakingTicketConfig::get_members_to_match_with);
    ClassDB::bind_method(D_METHOD("set_members_to_match_with", "members_to_match_with"), &PlayFabMatchmakingTicketConfig::set_members_to_match_with);
#ifdef GODOT_PLAYFAB_TEST_HOOKS
    ClassDB::bind_method(D_METHOD("_test_validate_members_to_match_with", "local_entity_keys"), &PlayFabMatchmakingTicketConfig::_test_validate_members_to_match_with);
    ClassDB::bind_method(D_METHOD("_test_prepare_local_members", "requester", "members"), &PlayFabMatchmakingTicketConfig::_test_prepare_local_members);
#endif
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "queue_name"), "set_queue_name", "get_queue_name");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "timeout_seconds"), "set_timeout_seconds", "get_timeout_seconds");
    ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "members"), "set_members", "get_members");
    ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "members_to_match_with"), "set_members_to_match_with", "get_members_to_match_with");
}

String PlayFabMatchmakingTicketConfig::get_queue_name() const { return m_queue_name; }
void PlayFabMatchmakingTicketConfig::set_queue_name(const String &p_queue_name) { m_queue_name = p_queue_name; }
int64_t PlayFabMatchmakingTicketConfig::get_timeout_seconds() const { return m_timeout_seconds; }
void PlayFabMatchmakingTicketConfig::set_timeout_seconds(int64_t p_timeout_seconds) { m_timeout_seconds = p_timeout_seconds; }
Array PlayFabMatchmakingTicketConfig::get_members() const { return m_members; }
void PlayFabMatchmakingTicketConfig::set_members(const Array &p_members) { m_members = p_members; }
Array PlayFabMatchmakingTicketConfig::get_members_to_match_with() const { return m_members_to_match_with; }
void PlayFabMatchmakingTicketConfig::set_members_to_match_with(const Array &p_members_to_match_with) { m_members_to_match_with = p_members_to_match_with; }
#ifdef GODOT_PLAYFAB_TEST_HOOKS
Ref<PlayFabResult> PlayFabMatchmakingTicketConfig::_test_validate_members_to_match_with(const Array &p_local_entity_keys) const {
    String error_message;
    MatchmakingEntityKeyStorage storage;
    if (!storage.assign(m_members_to_match_with, p_local_entity_keys, &error_message)) {
        return PlayFabResult::error_result(E_INVALIDARG, "invalid_match_ticket_config", error_message);
    }
    Dictionary data;
    data["count"] = static_cast<int64_t>(storage.count());
    data["values"] = storage.copied_values();
    data["pointer_is_null"] = storage.values() == nullptr;
    return PlayFabResult::ok_result(data);
}

Ref<PlayFabResult> PlayFabMatchmakingTicketConfig::_test_prepare_local_members(
        const Ref<PlayFabUser> &p_requester,
        const Array &p_members) const {
    String error_message;
    MatchmakingLocalMemberStorage storage;
    if (!storage.assign(p_requester, p_members, &error_message, false)) {
        return PlayFabResult::error_result(E_INVALIDARG, "invalid_match_ticket_member", error_message);
    }
    Dictionary data;
    data["input_count"] = p_members.size();
    data["output_count"] = static_cast<int64_t>(storage.count());
    data["members"] = storage.user_members();
    return PlayFabResult::ok_result(data);
}
#endif

void PlayFabLobbyMember::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_user_id"), &PlayFabLobbyMember::get_user_id);
    ClassDB::bind_method(D_METHOD("get_entity_key"), &PlayFabLobbyMember::get_entity_key);
    ClassDB::bind_method(D_METHOD("get_properties"), &PlayFabLobbyMember::get_properties);
    ClassDB::bind_method(D_METHOD("is_local_member"), &PlayFabLobbyMember::is_local_member);
    ClassDB::bind_method(D_METHOD("get_connection_status"), &PlayFabLobbyMember::get_connection_status);
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "user_id"), "", "get_user_id");
    ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "entity_key"), "", "get_entity_key");
    ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "properties"), "", "get_properties");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "is_local"), "", "is_local_member");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "connection_status"), "", "get_connection_status");

    BIND_CONSTANT(CONNECTION_STATUS_NOT_CONNECTED);
    BIND_CONSTANT(CONNECTION_STATUS_CONNECTED);
}

void PlayFabLobbyMember::set_snapshot(const String &p_user_id, const Dictionary &p_entity_key, const Dictionary &p_properties, bool p_is_local, int64_t p_connection_status) {
    m_user_id = p_user_id;
    m_entity_key = p_entity_key;
    m_properties = p_properties;
    m_is_local = p_is_local;
    m_connection_status = p_connection_status;
}
String PlayFabLobbyMember::get_user_id() const { return m_user_id; }
Dictionary PlayFabLobbyMember::get_entity_key() const { return m_entity_key; }
Dictionary PlayFabLobbyMember::get_properties() const { return m_properties; }
bool PlayFabLobbyMember::is_local_member() const { return m_is_local; }
int64_t PlayFabLobbyMember::get_connection_status() const { return m_connection_status; }

void PlayFabLobbyInvite::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_lobby_id"), &PlayFabLobbyInvite::get_lobby_id);
    ClassDB::bind_method(D_METHOD("get_connection_string"), &PlayFabLobbyInvite::get_connection_string);
    ClassDB::bind_method(D_METHOD("get_sender_user_id"), &PlayFabLobbyInvite::get_sender_user_id);
    ClassDB::bind_method(D_METHOD("get_sender_entity_key"), &PlayFabLobbyInvite::get_sender_entity_key);
    ClassDB::bind_method(D_METHOD("get_invite_uri"), &PlayFabLobbyInvite::get_invite_uri);
    ClassDB::bind_method(D_METHOD("get_properties"), &PlayFabLobbyInvite::get_properties);
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "lobby_id"), "", "get_lobby_id");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "connection_string"), "", "get_connection_string");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "sender_user_id"), "", "get_sender_user_id");
    ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "sender_entity_key"), "", "get_sender_entity_key");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "invite_uri"), "", "get_invite_uri");
    ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "properties"), "", "get_properties");
}

void PlayFabLobbyInvite::set_snapshot(const String &p_lobby_id, const String &p_connection_string, const Dictionary &p_sender_entity_key) {
    m_lobby_id = p_lobby_id;
    m_connection_string = p_connection_string;
    m_sender_entity_key = p_sender_entity_key;
    m_sender_user_id = String(p_sender_entity_key.get("id", String()));
}
String PlayFabLobbyInvite::get_lobby_id() const { return m_lobby_id; }
String PlayFabLobbyInvite::get_connection_string() const { return m_connection_string; }
String PlayFabLobbyInvite::get_sender_user_id() const { return m_sender_user_id; }
Dictionary PlayFabLobbyInvite::get_sender_entity_key() const { return m_sender_entity_key; }
String PlayFabLobbyInvite::get_invite_uri() const { return m_invite_uri; }
Dictionary PlayFabLobbyInvite::get_properties() const { return m_properties; }

void PlayFabLobbySummary::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_lobby_id"), &PlayFabLobbySummary::get_lobby_id);
    ClassDB::bind_method(D_METHOD("get_connection_string"), &PlayFabLobbySummary::get_connection_string);
    ClassDB::bind_method(D_METHOD("get_owner_entity_key"), &PlayFabLobbySummary::get_owner_entity_key);
    ClassDB::bind_method(D_METHOD("get_max_member_count"), &PlayFabLobbySummary::get_max_member_count);
    ClassDB::bind_method(D_METHOD("get_member_count"), &PlayFabLobbySummary::get_member_count);
    ClassDB::bind_method(D_METHOD("get_search_properties"), &PlayFabLobbySummary::get_search_properties);
    ClassDB::bind_method(D_METHOD("get_lobby_properties"), &PlayFabLobbySummary::get_lobby_properties);
    ClassDB::bind_method(D_METHOD("get_friends"), &PlayFabLobbySummary::get_friends);
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "lobby_id"), "", "get_lobby_id");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "connection_string"), "", "get_connection_string");
    ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "owner_entity_key"), "", "get_owner_entity_key");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "max_member_count"), "", "get_max_member_count");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "member_count"), "", "get_member_count");
    ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "search_properties"), "", "get_search_properties");
    ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "lobby_properties"), "", "get_lobby_properties");
    ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "friends"), "", "get_friends");
}

void PlayFabLobbySummary::set_friends(const Array &p_friends) { m_friends = p_friends; }
Array PlayFabLobbySummary::get_friends() const { return m_friends; }

void PlayFabLobbySummary::set_snapshot(
        const String &p_lobby_id,
        const String &p_connection_string,
        const Dictionary &p_owner_entity_key,
        int64_t p_max_member_count,
        int64_t p_member_count,
        const Dictionary &p_search_properties,
        const Dictionary &p_lobby_properties) {
    m_lobby_id = p_lobby_id;
    m_connection_string = p_connection_string;
    m_owner_entity_key = p_owner_entity_key;
    m_max_member_count = p_max_member_count;
    m_member_count = p_member_count;
    m_search_properties = p_search_properties;
    m_lobby_properties = p_lobby_properties;
}
String PlayFabLobbySummary::get_lobby_id() const { return m_lobby_id; }
String PlayFabLobbySummary::get_connection_string() const { return m_connection_string; }
Dictionary PlayFabLobbySummary::get_owner_entity_key() const { return m_owner_entity_key; }
int64_t PlayFabLobbySummary::get_max_member_count() const { return m_max_member_count; }
int64_t PlayFabLobbySummary::get_member_count() const { return m_member_count; }
Dictionary PlayFabLobbySummary::get_search_properties() const { return m_search_properties; }
Dictionary PlayFabLobbySummary::get_lobby_properties() const { return m_lobby_properties; }

void PlayFabLobbySearchResult::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_lobbies"), &PlayFabLobbySearchResult::get_lobbies);
    ClassDB::bind_method(D_METHOD("get_continuation_token"), &PlayFabLobbySearchResult::get_continuation_token);
    ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "lobbies"), "", "get_lobbies");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "continuation_token"), "", "get_continuation_token");
}
void PlayFabLobbySearchResult::set_lobbies(const Array &p_lobbies) { m_lobbies = p_lobbies; }
Array PlayFabLobbySearchResult::get_lobbies() const { return m_lobbies; }
String PlayFabLobbySearchResult::get_continuation_token() const { return m_continuation_token; }

void PlayFabLobbyStateChange::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_kind"), &PlayFabLobbyStateChange::get_kind);
    ClassDB::bind_method(D_METHOD("get_lobby"), &PlayFabLobbyStateChange::get_lobby);
    ClassDB::bind_method(D_METHOD("get_result"), &PlayFabLobbyStateChange::get_result);
    ClassDB::bind_method(D_METHOD("get_member"), &PlayFabLobbyStateChange::get_member);
    ClassDB::bind_method(D_METHOD("get_invite"), &PlayFabLobbyStateChange::get_invite);
    ClassDB::bind_method(D_METHOD("get_user"), &PlayFabLobbyStateChange::get_user);
    ClassDB::bind_method(D_METHOD("get_properties"), &PlayFabLobbyStateChange::get_properties);
    ClassDB::bind_method(D_METHOD("get_reason"), &PlayFabLobbyStateChange::get_reason);
    ADD_PROPERTY(PropertyInfo(Variant::INT, "kind"), "", "get_kind");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "lobby", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_DEFAULT, "PlayFabLobby"), "", "get_lobby");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "result", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_DEFAULT, "PlayFabResult"), "", "get_result");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "member", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_DEFAULT, "PlayFabLobbyMember"), "", "get_member");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "invite", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_DEFAULT, "PlayFabLobbyInvite"), "", "get_invite");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "user", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_DEFAULT, "PlayFabUser"), "", "get_user");
    ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "properties"), "", "get_properties");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "reason"), "", "get_reason");

    BIND_CONSTANT(REASON_NONE);
}

void PlayFabLobbyStateChange::set_values(int64_t p_kind, const Ref<RefCounted> &p_lobby, const Ref<PlayFabResult> &p_result) {
    m_kind = p_kind;
    m_lobby = p_lobby;
    m_result = p_result;
}
void PlayFabLobbyStateChange::set_member(const Ref<PlayFabLobbyMember> &p_member) { m_member = p_member; }
void PlayFabLobbyStateChange::set_invite(const Ref<PlayFabLobbyInvite> &p_invite) { m_invite = p_invite; }
void PlayFabLobbyStateChange::set_user(const Ref<PlayFabUser> &p_user) { m_user = p_user; }
void PlayFabLobbyStateChange::set_properties(const Dictionary &p_properties) { m_properties = p_properties; }
void PlayFabLobbyStateChange::set_reason(int64_t p_reason) { m_reason = p_reason; }
int64_t PlayFabLobbyStateChange::get_kind() const { return m_kind; }
Ref<RefCounted> PlayFabLobbyStateChange::get_lobby() const { return m_lobby; }
Ref<PlayFabResult> PlayFabLobbyStateChange::get_result() const { return m_result; }
Ref<PlayFabLobbyMember> PlayFabLobbyStateChange::get_member() const { return m_member; }
Ref<PlayFabLobbyInvite> PlayFabLobbyStateChange::get_invite() const { return m_invite; }
Ref<PlayFabUser> PlayFabLobbyStateChange::get_user() const { return m_user; }
Dictionary PlayFabLobbyStateChange::get_properties() const { return m_properties; }
int64_t PlayFabLobbyStateChange::get_reason() const { return m_reason; }

void PlayFabMatchTicketStateChange::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_kind"), &PlayFabMatchTicketStateChange::get_kind);
    ClassDB::bind_method(D_METHOD("get_ticket"), &PlayFabMatchTicketStateChange::get_ticket);
    ClassDB::bind_method(D_METHOD("get_result"), &PlayFabMatchTicketStateChange::get_result);
    ClassDB::bind_method(D_METHOD("get_status"), &PlayFabMatchTicketStateChange::get_status);
    ClassDB::bind_method(D_METHOD("get_match_id"), &PlayFabMatchTicketStateChange::get_match_id);
    ClassDB::bind_method(D_METHOD("get_arranged_lobby_connection_string"), &PlayFabMatchTicketStateChange::get_arranged_lobby_connection_string);
    ADD_PROPERTY(PropertyInfo(Variant::INT, "kind"), "", "get_kind");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "ticket", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_DEFAULT, "PlayFabMatchTicket"), "", "get_ticket");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "result", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_DEFAULT, "PlayFabResult"), "", "get_result");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "status"), "", "get_status");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "match_id"), "", "get_match_id");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "arranged_lobby_connection_string"), "", "get_arranged_lobby_connection_string");
}
void PlayFabMatchTicketStateChange::set_values(
        int64_t p_kind,
        const Ref<RefCounted> &p_ticket,
        const Ref<PlayFabResult> &p_result,
        int64_t p_status,
        const String &p_match_id,
        const String &p_arranged_lobby_connection_string) {
    m_kind = p_kind;
    m_ticket = p_ticket;
    m_result = p_result;
    m_status = p_status;
    m_match_id = p_match_id;
    m_arranged_lobby_connection_string = p_arranged_lobby_connection_string;
}
int64_t PlayFabMatchTicketStateChange::get_kind() const { return m_kind; }
Ref<RefCounted> PlayFabMatchTicketStateChange::get_ticket() const { return m_ticket; }
Ref<PlayFabResult> PlayFabMatchTicketStateChange::get_result() const { return m_result; }
int64_t PlayFabMatchTicketStateChange::get_status() const { return m_status; }
String PlayFabMatchTicketStateChange::get_match_id() const { return m_match_id; }
String PlayFabMatchTicketStateChange::get_arranged_lobby_connection_string() const { return m_arranged_lobby_connection_string; }

void PlayFabMultiplayerStateChange::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_kind"), &PlayFabMultiplayerStateChange::get_kind);
    ClassDB::bind_method(D_METHOD("get_lobby"), &PlayFabMultiplayerStateChange::get_lobby);
    ClassDB::bind_method(D_METHOD("get_ticket"), &PlayFabMultiplayerStateChange::get_ticket);
    ClassDB::bind_method(D_METHOD("get_result"), &PlayFabMultiplayerStateChange::get_result);
    ClassDB::bind_method(D_METHOD("get_properties"), &PlayFabMultiplayerStateChange::get_properties);
    ADD_PROPERTY(PropertyInfo(Variant::INT, "kind"), "", "get_kind");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "lobby", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_DEFAULT, "PlayFabLobby"), "", "get_lobby");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "ticket", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_DEFAULT, "PlayFabMatchTicket"), "", "get_ticket");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "result", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_DEFAULT, "PlayFabResult"), "", "get_result");
    ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "properties"), "", "get_properties");
}
void PlayFabMultiplayerStateChange::set_values(int64_t p_kind, const Ref<RefCounted> &p_lobby, const Ref<RefCounted> &p_ticket, const Ref<PlayFabResult> &p_result) {
    m_kind = p_kind;
    m_lobby = p_lobby;
    m_ticket = p_ticket;
    m_result = p_result;
}
void PlayFabMultiplayerStateChange::set_properties(const Dictionary &p_properties) { m_properties = p_properties; }
int64_t PlayFabMultiplayerStateChange::get_kind() const { return m_kind; }
Ref<RefCounted> PlayFabMultiplayerStateChange::get_lobby() const { return m_lobby; }
Ref<RefCounted> PlayFabMultiplayerStateChange::get_ticket() const { return m_ticket; }
Ref<PlayFabResult> PlayFabMultiplayerStateChange::get_result() const { return m_result; }
Dictionary PlayFabMultiplayerStateChange::get_properties() const { return m_properties; }

void PlayFabLobby::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_lobby_id"), &PlayFabLobby::get_lobby_id);
    ClassDB::bind_method(D_METHOD("get_connection_string"), &PlayFabLobby::get_connection_string);
    ClassDB::bind_method(D_METHOD("get_owner_entity_key"), &PlayFabLobby::get_owner_entity_key);
    ClassDB::bind_method(D_METHOD("get_max_member_count"), &PlayFabLobby::get_max_member_count);
    ClassDB::bind_method(D_METHOD("get_member_count"), &PlayFabLobby::get_member_count);
    ClassDB::bind_method(D_METHOD("get_members"), &PlayFabLobby::get_members);
    ClassDB::bind_method(D_METHOD("get_properties"), &PlayFabLobby::get_properties);
    ClassDB::bind_method(D_METHOD("get_search_properties"), &PlayFabLobby::get_search_properties);
    ClassDB::bind_method(D_METHOD("get_access_policy"), &PlayFabLobby::get_access_policy);
    ClassDB::bind_method(D_METHOD("get_owner_migration_policy"), &PlayFabLobby::get_owner_migration_policy);
    ClassDB::bind_method(D_METHOD("get_membership_lock"), &PlayFabLobby::get_membership_lock);
    ClassDB::bind_method(D_METHOD("get_restrict_invites_to_lobby_owner"), &PlayFabLobby::get_restrict_invites_to_lobby_owner);
    ClassDB::bind_method(D_METHOD("get_disconnecting_reason"), &PlayFabLobby::get_disconnecting_reason);
    ClassDB::bind_method(D_METHOD("is_disconnected"), &PlayFabLobby::is_disconnected);
    ClassDB::bind_method(D_METHOD("find_member", "entity_key"), &PlayFabLobby::find_member);
    ClassDB::bind_method(D_METHOD("is_owner", "user"), &PlayFabLobby::is_owner);
    ClassDB::bind_method(D_METHOD("set_properties_async", "properties"), &PlayFabLobby::set_properties_async);
    ClassDB::bind_method(D_METHOD("set_search_properties_async", "properties"), &PlayFabLobby::set_search_properties_async);
    ClassDB::bind_method(D_METHOD("set_member_properties_async", "properties"), &PlayFabLobby::set_member_properties_async);
    ClassDB::bind_method(D_METHOD("set_membership_lock_async", "membership_lock"), &PlayFabLobby::set_membership_lock_async);
    ClassDB::bind_method(D_METHOD("post_update_async", "update"), &PlayFabLobby::post_update_async);
    ClassDB::bind_method(D_METHOD("force_remove_member_async", "target_entity_key", "prevent_rejoin"), &PlayFabLobby::force_remove_member_async);
    ClassDB::bind_method(D_METHOD("leave_async"), &PlayFabLobby::leave_async);
#ifdef GODOT_PLAYFAB_TEST_HOOKS
    ClassDB::bind_method(D_METHOD("_test_seed_local_member", "entity_key", "properties"), &PlayFabLobby::_test_seed_local_member);
    ClassDB::bind_method(D_METHOD("_test_apply_local_member_property_update", "properties"), &PlayFabLobby::_test_apply_local_member_property_update);
#endif
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "lobby_id"), "", "get_lobby_id");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "connection_string"), "", "get_connection_string");
    ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "owner_entity_key"), "", "get_owner_entity_key");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "max_member_count"), "", "get_max_member_count");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "member_count"), "", "get_member_count");
    ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "members"), "", "get_members");
    ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "properties"), "", "get_properties");
    ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "search_properties"), "", "get_search_properties");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "access_policy"), "", "get_access_policy");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "owner_migration_policy"), "", "get_owner_migration_policy");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "membership_lock"), "", "get_membership_lock");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "restrict_invites_to_lobby_owner"), "", "get_restrict_invites_to_lobby_owner");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "disconnecting_reason"), "", "get_disconnecting_reason");
    ADD_SIGNAL(MethodInfo("state_changed", PropertyInfo(Variant::OBJECT, "change", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_DEFAULT, "PlayFabLobbyStateChange")));

    BIND_CONSTANT(MEMBER_ADDED);
    BIND_CONSTANT(MEMBER_REMOVED);
    BIND_CONSTANT(MEMBER_UPDATED);
    BIND_CONSTANT(PROPERTIES_UPDATED);
    BIND_CONSTANT(OWNER_CHANGED);
    BIND_CONSTANT(DISCONNECTED);
    BIND_CONSTANT(MEMBER_CONNECTION_CHANGED);
    BIND_CONSTANT(SEARCH_PROPERTIES_UPDATED);
    BIND_CONSTANT(CONFIGURATION_UPDATED);
    BIND_CONSTANT(DISCONNECTING);
    BIND_CONSTANT(UPDATE_COMPLETED);

    BIND_CONSTANT(MEMBERSHIP_LOCK_UNLOCKED);
    BIND_CONSTANT(MEMBERSHIP_LOCK_LOCKED);

    BIND_CONSTANT(MEMBER_REMOVED_LOCAL_USER_LEFT_LOBBY);
    BIND_CONSTANT(MEMBER_REMOVED_LOCAL_USER_FORCIBLY_REMOVED);
    BIND_CONSTANT(MEMBER_REMOVED_REMOTE_USER_LEFT_LOBBY);

    BIND_CONSTANT(DISCONNECTING_NO_LOCAL_MEMBERS);
    BIND_CONSTANT(DISCONNECTING_LOBBY_DELETED);
    BIND_CONSTANT(DISCONNECTING_CONNECTION_INTERRUPTION);
    BIND_CONSTANT(DISCONNECTING_LOBBY_SERVER_LEFT);
}

void PlayFabLobby::set_owner(PlayFabMultiplayer *p_owner) { m_owner = p_owner; }
void PlayFabLobby::adopt_handle(PFLobbyHandle p_lobby_handle, const Ref<PlayFabUser> &p_local_user) {
    m_lobby_handle = p_lobby_handle;
    m_local_user = p_local_user;
}
PFLobbyHandle PlayFabLobby::get_native_handle() const { return m_lobby_handle; }
Ref<PlayFabUser> PlayFabLobby::get_local_user() const { return m_local_user; }
void PlayFabLobby::mark_disconnected() { m_disconnected = true; m_lobby_handle = nullptr; }
bool PlayFabLobby::is_disconnected() const { return m_disconnected; }
void PlayFabLobby::set_disconnecting_reason(int64_t p_reason) { m_disconnecting_reason = p_reason; }

bool PlayFabLobby::_is_local_entity_key(const Dictionary &p_entity_key) const {
    if (!m_local_user.is_valid()) {
        return false;
    }

    const Dictionary local_key = m_local_user->get_entity_key();
    const String local_id = String(local_key.get("id", String()));
    const String member_id = String(p_entity_key.get("id", String()));
    if (local_id.is_empty() || member_id != local_id) {
        return false;
    }

    const String local_type = String(local_key.get("type", String()));
    const String member_type = String(p_entity_key.get("type", String()));
    return local_type.is_empty() || member_type.is_empty() || member_type == local_type;
}

Ref<PlayFabLobbyMember> PlayFabLobby::_find_local_member() const {
    for (int i = 0; i < m_members.size(); ++i) {
        Ref<PlayFabLobbyMember> member = m_members[i];
        if (!member.is_valid()) {
            continue;
        }
        if (member->is_local_member() || _is_local_entity_key(member->get_entity_key())) {
            return member;
        }
    }
    return Ref<PlayFabLobbyMember>();
}

void PlayFabLobby::_apply_local_member_properties_to_snapshot(bool p_allow_synthetic_create) {
    if (!m_local_member_properties_known) {
        return;
    }

    Ref<PlayFabLobbyMember> local_member = _find_local_member();
    if (local_member.is_valid()) {
        const Dictionary entity_key = local_member->get_entity_key();
        local_member->set_snapshot(
                String(entity_key.get("id", String())),
                entity_key,
                copy_dictionary(m_local_member_properties),
                true,
                local_member->get_connection_status());
        return;
    }

    // Update path (apply_local_member_property_update): when the SDK snapshot
    // no longer contains the local user — for example during the local
    // MemberRemoved state change that precedes LeaveLobbyCompleted, or after
    // _refresh_snapshot drops a leaving user — do NOT synthesize a stale
    // local member. The leave/remove flow expects the refreshed snapshot to
    // be authoritative.
    if (!p_allow_synthetic_create) {
        return;
    }

    if (!m_local_user.is_valid()) {
        return;
    }

    const Dictionary entity_key = m_local_user->get_entity_key();
    Ref<PlayFabLobbyMember> member;
    member.instantiate();
    // This path only runs right after a successful create/join, so the local
    // user is connected to the Lobby notification service by definition. The
    // next refresh_snapshot() replaces this with the SDK-reported status.
    member->set_snapshot(
            String(entity_key.get("id", String())),
            entity_key,
            copy_dictionary(m_local_member_properties),
            true,
            PlayFabLobbyMember::CONNECTION_STATUS_CONNECTED);
    m_members.push_back(member);
    m_member_count = std::max<int64_t>(m_member_count, static_cast<int64_t>(m_members.size()));
}

void PlayFabLobby::replace_local_member_properties(const Dictionary &p_properties) {
    m_local_member_properties = normalize_property_dictionary(p_properties);
    m_local_member_properties_known = true;
    // Create/join seeding: the SDK has not necessarily emitted a MemberAdded
    // callback for the local user yet, so allow the synthetic-create
    // fallback to seed the snapshot.
    _apply_local_member_properties_to_snapshot(true);
}

void PlayFabLobby::apply_local_member_property_update(const Dictionary &p_update) {
    if (!m_local_member_properties_known) {
        Ref<PlayFabLobbyMember> local_member = _find_local_member();
        m_local_member_properties = local_member.is_valid() ? copy_dictionary(local_member->get_properties()) : Dictionary();
        m_local_member_properties_known = true;
    }

    apply_property_update(m_local_member_properties, p_update);
    // Update path: do NOT synthesize a stale local member if the SDK
    // snapshot has already dropped the local user (mid-leave/remove).
    _apply_local_member_properties_to_snapshot(false);
}

#ifdef GODOT_PLAYFAB_TEST_HOOKS
void PlayFabLobby::_test_seed_local_member(const Dictionary &p_entity_key, const Dictionary &p_properties) {
    Ref<PlayFabLobbyMember> member;
    member.instantiate();
    member->set_snapshot(
            String(p_entity_key.get("id", String())),
            p_entity_key,
            normalize_property_dictionary(p_properties),
            true);
    m_members.clear();
    m_members.push_back(member);
    m_member_count = 1;
    replace_local_member_properties(p_properties);
}

void PlayFabLobby::_test_apply_local_member_property_update(const Dictionary &p_update) {
    apply_local_member_property_update(p_update);
}
#endif

HRESULT PlayFabLobby::refresh_snapshot() {
    if (m_lobby_handle == nullptr) {
        return E_HANDLE;
    }

    const char *lobby_id = nullptr;
    if (SUCCEEDED(PFLobbyGetLobbyId(m_lobby_handle, &lobby_id))) {
        m_lobby_id = pf_string(lobby_id);
    }

    const char *connection_string = nullptr;
    if (SUCCEEDED(PFLobbyGetConnectionString(m_lobby_handle, &connection_string))) {
        m_connection_string = pf_string(connection_string);
    }

    uint32_t max_member_count = 0;
    if (SUCCEEDED(PFLobbyGetMaxMemberCount(m_lobby_handle, &max_member_count))) {
        m_max_member_count = static_cast<int64_t>(max_member_count);
    }

    const PFEntityKey *owner = nullptr;
    if (SUCCEEDED(PFLobbyGetOwner(m_lobby_handle, &owner))) {
        m_owner_entity_key = entity_key_to_dictionary(owner);
    }

    m_properties = get_property_dictionary(m_lobby_handle, PFLobbyGetLobbyPropertyKeys, PFLobbyGetLobbyProperty);
    m_search_properties = get_property_dictionary(m_lobby_handle, PFLobbyGetSearchPropertyKeys, PFLobbyGetSearchProperty);

    PFLobbyAccessPolicy access_policy = PFLobbyAccessPolicy::Private;
    if (SUCCEEDED(PFLobbyGetAccessPolicy(m_lobby_handle, &access_policy))) {
        m_access_policy = from_lobby_access_policy(access_policy);
    }

    PFLobbyOwnerMigrationPolicy owner_migration_policy = PFLobbyOwnerMigrationPolicy::Automatic;
    if (SUCCEEDED(PFLobbyGetOwnerMigrationPolicy(m_lobby_handle, &owner_migration_policy))) {
        m_owner_migration_policy = from_lobby_owner_migration_policy(owner_migration_policy);
    }

    PFLobbyMembershipLock membership_lock = PFLobbyMembershipLock::Unlocked;
    if (SUCCEEDED(PFLobbyGetMembershipLock(m_lobby_handle, &membership_lock))) {
        m_membership_lock = from_lobby_membership_lock(membership_lock);
    }

    bool restrict_invites = false;
    if (SUCCEEDED(PFLobbyGetRestrictInvitesToLobbyOwner(m_lobby_handle, &restrict_invites))) {
        m_restrict_invites_to_lobby_owner = restrict_invites;
    }

    uint32_t member_count = 0;
    const PFEntityKey *members = nullptr;
    if (SUCCEEDED(PFLobbyGetMembers(m_lobby_handle, &member_count, &members))) {
        m_member_count = static_cast<int64_t>(member_count);
        Array member_wrappers;
        for (uint32_t i = 0; i < member_count; ++i) {
            const PFEntityKey *member_key = &members[i];
            Ref<PlayFabLobbyMember> member;
            member.instantiate();
            const Dictionary entity_key = entity_key_to_dictionary(member_key);
            const bool is_local = entity_key_equals_user(member_key, m_local_user) || _is_local_entity_key(entity_key);
            Dictionary member_properties = get_member_property_dictionary(m_lobby_handle, member_key);
            if (is_local) {
                if (m_local_member_properties_known) {
                    member_properties = copy_dictionary(m_local_member_properties);
                } else {
                    m_local_member_properties = copy_dictionary(member_properties);
                    m_local_member_properties_known = true;
                }
            }
            PFLobbyMemberConnectionStatus connection_status = PFLobbyMemberConnectionStatus::NotConnected;
            const int64_t member_connection_status = SUCCEEDED(PFLobbyGetMemberConnectionStatus(m_lobby_handle, member_key, &connection_status)) ?
                    from_member_connection_status(connection_status) :
                    PlayFabLobbyMember::CONNECTION_STATUS_NOT_CONNECTED;
            member->set_snapshot(
                    String(entity_key.get("id", String())),
                    entity_key,
                    member_properties,
                    is_local,
                    member_connection_status);
            member_wrappers.push_back(member);
        }
        m_members = member_wrappers;
        // refresh_snapshot is authoritative: if the SDK has dropped the local
        // user (mid-leave / MemberRemoved), do NOT synthesize a stale local
        // member here. Callers that want to seed the local snapshot from a
        // pending operation (CreateAndJoinLobbyCompleted /
        // JoinLobbyCompleted / JoinArrangedLobbyCompleted) follow this call
        // with replace_local_member_properties(), which is allowed to
        // synthesize because the local user has just joined.
        _apply_local_member_properties_to_snapshot(false);
    }

    return S_OK;
}

String PlayFabLobby::get_lobby_id() const { return m_lobby_id; }
String PlayFabLobby::get_connection_string() const { return m_connection_string; }
Dictionary PlayFabLobby::get_owner_entity_key() const { return m_owner_entity_key; }
int64_t PlayFabLobby::get_max_member_count() const { return m_max_member_count; }
int64_t PlayFabLobby::get_member_count() const { return m_member_count; }
Array PlayFabLobby::get_members() const { return m_members; }
Dictionary PlayFabLobby::get_properties() const { return m_properties; }
Dictionary PlayFabLobby::get_search_properties() const { return m_search_properties; }
int64_t PlayFabLobby::get_access_policy() const { return m_access_policy; }
int64_t PlayFabLobby::get_owner_migration_policy() const { return m_owner_migration_policy; }
int64_t PlayFabLobby::get_membership_lock() const { return m_membership_lock; }
bool PlayFabLobby::get_restrict_invites_to_lobby_owner() const { return m_restrict_invites_to_lobby_owner; }
int64_t PlayFabLobby::get_disconnecting_reason() const { return m_disconnecting_reason; }
Ref<PlayFabLobbyMember> PlayFabLobby::find_member(const Dictionary &p_entity_key) const {
    const String id = p_entity_key.get("id", String());
    const String type = p_entity_key.get("type", String());
    if (id.is_empty() && type.is_empty()) {
        return Ref<PlayFabLobbyMember>();
    }
    for (int i = 0; i < m_members.size(); ++i) {
        Ref<PlayFabLobbyMember> member = m_members[i];
        if (!member.is_valid()) {
            continue;
        }
        const Dictionary mk = member->get_entity_key();
        const String member_id = String(mk.get("id", String()));
        const String member_type = String(mk.get("type", String()));
        if (member_id == id && (member_type == type || member_type.is_empty() || type.is_empty())) {
            return member;
        }
    }
    return Ref<PlayFabLobbyMember>();
}
bool PlayFabLobby::is_owner(const Ref<PlayFabUser> &p_user) const {
    return p_user.is_valid() && String(m_owner_entity_key.get("id", String())) == String(p_user->get_entity_key().get("id", String())) &&
            String(m_owner_entity_key.get("type", String())) == String(p_user->get_entity_key().get("type", String()));
}
Signal PlayFabLobby::set_properties_async(const Dictionary &p_properties) {
    if (m_owner == nullptr) {
        return detached_error_signal(E_INVALIDARG, "invalid_lobby", "set_properties_async requires a PlayFabLobby created or joined through PlayFab.multiplayer.");
    }
    return m_owner->_set_lobby_properties_async(Ref<PlayFabLobby>(this), p_properties);
}
Signal PlayFabLobby::set_search_properties_async(const Dictionary &p_properties) {
    if (m_owner == nullptr) {
        return detached_error_signal(E_INVALIDARG, "invalid_lobby", "set_search_properties_async requires a PlayFabLobby created or joined through PlayFab.multiplayer.");
    }
    Ref<PlayFabLobbyUpdateConfig> update;
    update.instantiate();
    update->set_search_properties(p_properties);
    return m_owner->_post_lobby_update_async(Ref<PlayFabLobby>(this), update, PlayFabLobby::SEARCH_PROPERTIES_UPDATED);
}
Signal PlayFabLobby::set_membership_lock_async(int64_t p_membership_lock) {
    if (m_owner == nullptr) {
        return detached_error_signal(E_INVALIDARG, "invalid_lobby", "set_membership_lock_async requires a PlayFabLobby created or joined through PlayFab.multiplayer.");
    }
    Ref<PlayFabLobbyUpdateConfig> update;
    update.instantiate();
    update->set_membership_lock(p_membership_lock);
    return m_owner->_post_lobby_update_async(Ref<PlayFabLobby>(this), update, PlayFabLobby::CONFIGURATION_UPDATED);
}
Signal PlayFabLobby::post_update_async(const Ref<PlayFabLobbyUpdateConfig> &p_update) {
    if (m_owner == nullptr) {
        return detached_error_signal(E_INVALIDARG, "invalid_lobby", "post_update_async requires a PlayFabLobby created or joined through PlayFab.multiplayer.");
    }
    return m_owner->_post_lobby_update_async(Ref<PlayFabLobby>(this), p_update);
}
Signal PlayFabLobby::set_member_properties_async(const Dictionary &p_properties) {
    if (m_owner == nullptr) {
        return detached_error_signal(E_INVALIDARG, "invalid_lobby", "set_member_properties_async requires a PlayFabLobby created or joined through PlayFab.multiplayer.");
    }
    return m_owner->_set_member_properties_async(Ref<PlayFabLobby>(this), p_properties);
}
Signal PlayFabLobby::force_remove_member_async(const Dictionary &p_target_entity_key, bool p_prevent_rejoin) {
    if (m_owner == nullptr) {
        return detached_error_signal(E_INVALIDARG, "invalid_lobby", "force_remove_member_async requires a PlayFabLobby created or joined through PlayFab.multiplayer.");
    }
    return m_owner->_force_remove_lobby_member_async(Ref<PlayFabLobby>(this), p_target_entity_key, p_prevent_rejoin);
}
Signal PlayFabLobby::leave_async() {
    if (m_owner == nullptr) {
        return detached_error_signal(E_INVALIDARG, "invalid_lobby", "leave_async requires a PlayFabLobby created or joined through PlayFab.multiplayer.");
    }
    return m_owner->_leave_lobby_async(Ref<PlayFabLobby>(this));
}

void PlayFabMatchDetails::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_match_id"), &PlayFabMatchDetails::get_match_id);
    ClassDB::bind_method(D_METHOD("get_arranged_lobby_connection_string"), &PlayFabMatchDetails::get_arranged_lobby_connection_string);
    ClassDB::bind_method(D_METHOD("get_members"), &PlayFabMatchDetails::get_members);
    ClassDB::bind_method(D_METHOD("get_region_preferences"), &PlayFabMatchDetails::get_region_preferences);
    ClassDB::bind_method(D_METHOD("get_server_details"), &PlayFabMatchDetails::get_server_details);
    ClassDB::bind_method(D_METHOD("has_server_details"), &PlayFabMatchDetails::has_server_details);
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "match_id"), "", "get_match_id");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "arranged_lobby_connection_string"), "", "get_arranged_lobby_connection_string");
    ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "members"), "", "get_members");
    ADD_PROPERTY(PropertyInfo(Variant::PACKED_STRING_ARRAY, "region_preferences"), "", "get_region_preferences");
    ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "server_details"), "", "get_server_details");

    BIND_CONSTANT(PROTOCOL_TCP);
    BIND_CONSTANT(PROTOCOL_UDP);
}

void PlayFabMatchDetails::copy_from_native(const PFMatchmakingMatchDetails &p_details) {
    m_match_id = pf_string(p_details.matchId);
    m_arranged_lobby_connection_string = pf_string(p_details.lobbyArrangementString);

    m_members.clear();
    if (p_details.members != nullptr) {
        for (uint32_t i = 0; i < p_details.memberCount; ++i) {
            const PFMatchmakingMatchMember &native_member = p_details.members[i];
            Dictionary member;
            member["entity_key"] = entity_key_to_dictionary(&native_member.entityKey);
            member["team_id"] = pf_string(native_member.teamId);
            const String attributes_json = pf_string(native_member.attributes);
            Dictionary attributes;
            if (!attributes_json.is_empty()) {
                Ref<JSON> parser;
                parser.instantiate();
                if (parser->parse(attributes_json) == OK && parser->get_data().get_type() == Variant::DICTIONARY) {
                    attributes = parser->get_data();
                }
            }
            member["attributes"] = attributes;
            member["attributes_json"] = attributes_json;
            m_members.push_back(member);
        }
    }

    m_region_preferences.clear();
    if (p_details.regionPreferences != nullptr) {
        for (uint32_t i = 0; i < p_details.regionPreferenceCount; ++i) {
            m_region_preferences.push_back(pf_string(p_details.regionPreferences[i]));
        }
    }

    m_server_details.clear();
    m_has_server_details = p_details.serverDetails != nullptr;
    if (m_has_server_details) {
        const PFMultiplayerServerDetails &server = *p_details.serverDetails;
        m_server_details["fqdn"] = pf_string(server.fqdn);
        m_server_details["ipv4_address"] = pf_string(server.ipv4Address);
        m_server_details["region"] = pf_string(server.region);
        Array ports;
        if (server.ports != nullptr) {
            for (uint32_t i = 0; i < server.portCount; ++i) {
                Dictionary port;
                port["name"] = pf_string(server.ports[i].name);
                port["num"] = static_cast<int64_t>(server.ports[i].num);
                port["protocol"] = static_cast<int64_t>(server.ports[i].protocol);
                ports.push_back(port);
            }
        }
        m_server_details["ports"] = ports;
    }
}

String PlayFabMatchDetails::get_match_id() const { return m_match_id; }
String PlayFabMatchDetails::get_arranged_lobby_connection_string() const { return m_arranged_lobby_connection_string; }
Array PlayFabMatchDetails::get_members() const { return m_members.duplicate(true); }
PackedStringArray PlayFabMatchDetails::get_region_preferences() const { return m_region_preferences; }
Dictionary PlayFabMatchDetails::get_server_details() const { return m_server_details.duplicate(true); }
bool PlayFabMatchDetails::has_server_details() const { return m_has_server_details; }

void PlayFabMatchTicket::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_ticket_id"), &PlayFabMatchTicket::get_ticket_id);
    ClassDB::bind_method(D_METHOD("get_queue_name"), &PlayFabMatchTicket::get_queue_name);
    ClassDB::bind_method(D_METHOD("get_status"), &PlayFabMatchTicket::get_status);
    ClassDB::bind_method(D_METHOD("get_members"), &PlayFabMatchTicket::get_members);
    ClassDB::bind_method(D_METHOD("get_match_id"), &PlayFabMatchTicket::get_match_id);
    ClassDB::bind_method(D_METHOD("get_arranged_lobby_connection_string"), &PlayFabMatchTicket::get_arranged_lobby_connection_string);
    ClassDB::bind_method(D_METHOD("get_match_details"), &PlayFabMatchTicket::get_match_details);
    ClassDB::bind_method(D_METHOD("get_properties"), &PlayFabMatchTicket::get_properties);
    ClassDB::bind_method(D_METHOD("is_complete"), &PlayFabMatchTicket::is_complete);
    ClassDB::bind_method(D_METHOD("is_cancelled"), &PlayFabMatchTicket::is_cancelled);
    ClassDB::bind_method(D_METHOD("refresh_async"), &PlayFabMatchTicket::refresh_async);
    ClassDB::bind_method(D_METHOD("cancel_async"), &PlayFabMatchTicket::cancel_async);
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "ticket_id"), "", "get_ticket_id");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "queue_name"), "", "get_queue_name");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "status"), "", "get_status");
    ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "members"), "", "get_members");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "match_id"), "", "get_match_id");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "arranged_lobby_connection_string"), "", "get_arranged_lobby_connection_string");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "match_details", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_DEFAULT, "PlayFabMatchDetails"), "", "get_match_details");
    ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "properties"), "", "get_properties");
    ADD_SIGNAL(MethodInfo("state_changed", PropertyInfo(Variant::OBJECT, "change", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_DEFAULT, "PlayFabMatchTicketStateChange")));

    BIND_CONSTANT(CREATED);
    BIND_CONSTANT(STATUS_CHANGED);
    BIND_CONSTANT(COMPLETED);
    BIND_CONSTANT(CANCELLED);
    BIND_CONSTANT(FAILED);
    BIND_CONSTANT(STATUS_CREATING);
    BIND_CONSTANT(STATUS_JOINING);
    BIND_CONSTANT(STATUS_WAITING_FOR_PLAYERS);
    BIND_CONSTANT(STATUS_WAITING_FOR_MATCH);
    BIND_CONSTANT(STATUS_MATCHED);
    BIND_CONSTANT(STATUS_CANCELLED);
    BIND_CONSTANT(STATUS_FAILED);
}

void PlayFabMatchTicket::set_owner(PlayFabMultiplayer *p_owner) { m_owner = p_owner; }
void PlayFabMatchTicket::adopt_handle(PFMatchmakingTicketHandle p_ticket_handle, const String &p_queue_name, const Array &p_members) {
    m_ticket_handle = p_ticket_handle;
    m_queue_name = p_queue_name;
    m_members = p_members;
}
PFMatchmakingTicketHandle PlayFabMatchTicket::get_native_handle() const { return m_ticket_handle; }
void PlayFabMatchTicket::mark_destroyed() {
    m_destroyed = true;
    m_ticket_handle = nullptr;
}
bool PlayFabMatchTicket::is_destroyed() const { return m_destroyed; }

HRESULT PlayFabMatchTicket::refresh_snapshot() {
#ifdef GODOT_PLAYFAB_TEST_HOOKS
    if (m_test_match_ticket) {
        if (!m_test_next_native_snapshot.has("status") || !m_test_next_native_snapshot.has("ticket_id")) {
            return E_INVALIDARG;
        }

        m_ticket_id = String(m_test_next_native_snapshot.get("ticket_id", String()));
        const auto status = static_cast<PFMatchmakingTicketStatus>(
                int64_t(m_test_next_native_snapshot.get("status", 0)));
        m_status = static_cast<int64_t>(status);
        m_properties["status_name"] = ticket_status_to_string(status);
        set_match_details(
                String(m_test_next_native_snapshot.get("match_id", String())),
                String(m_test_next_native_snapshot.get("arranged_lobby_connection_string", String())));
        if (m_test_next_native_snapshot.has("match_details_hresult")) {
            apply_native_match_details(
                    static_cast<HRESULT>(static_cast<uint32_t>(int64_t(m_test_next_native_snapshot["match_details_hresult"]))),
                    nullptr);
        } else if (status == PFMatchmakingTicketStatus::Matched || m_test_next_native_snapshot.has("match_details")) {
            // Build a short-lived native struct so the fixture exercises the
            // same deep copy as the SDK path. The storage is released before
            // the snapshot is read.
            const Dictionary details = m_test_next_native_snapshot.get("match_details", Dictionary());
            std::deque<std::string> strings;
            auto keep = [&strings](const Variant &p_value) -> const char * {
                strings.emplace_back(String(p_value).utf8().get_data());
                return strings.back().c_str();
            };
            const Array members = details.get("members", Array());
            std::vector<PFMatchmakingMatchMember> native_members(members.size());
            for (int64_t i = 0; i < members.size(); ++i) {
                const Dictionary member = members[i];
                const Dictionary entity_key = member.get("entity_key", Dictionary());
                native_members[i].entityKey.id = keep(entity_key.get("id", String()));
                native_members[i].entityKey.type = keep(entity_key.get("type", String()));
                native_members[i].teamId = member.has("team_id") ? keep(member["team_id"]) : nullptr;
                native_members[i].attributes = member.has("attributes_json") ? keep(member["attributes_json"]) : nullptr;
            }
            const PackedStringArray regions = details.get("region_preferences", PackedStringArray());
            std::vector<const char *> native_regions;
            for (int64_t i = 0; i < regions.size(); ++i) {
                native_regions.push_back(keep(regions[i]));
            }
            PFMultiplayerServerDetails native_server = {};
            std::vector<PFMultiplayerPort> native_ports;
            if (details.has("server_details")) {
                const Dictionary server = details["server_details"];
                native_server.fqdn = keep(server.get("fqdn", String()));
                native_server.ipv4Address = keep(server.get("ipv4_address", String()));
                native_server.region = keep(server.get("region", String()));
                const Array ports = server.get("ports", Array());
                for (int64_t i = 0; i < ports.size(); ++i) {
                    const Dictionary port = ports[i];
                    PFMultiplayerPort native_port = {};
                    native_port.name = keep(port.get("name", String()));
                    native_port.num = static_cast<uint32_t>(int64_t(port.get("num", 0)));
                    native_port.protocol = static_cast<PFMultiplayerProtocolType>(int64_t(port.get("protocol", 0)));
                    native_ports.push_back(native_port);
                }
                native_server.ports = native_ports.empty() ? nullptr : native_ports.data();
                native_server.portCount = static_cast<uint32_t>(native_ports.size());
            }
            PFMatchmakingMatchDetails native_details = {};
            native_details.matchId = keep(details.get("match_id", m_test_next_native_snapshot.get("match_id", String())));
            native_details.lobbyArrangementString = keep(details.get(
                    "arranged_lobby_connection_string",
                    m_test_next_native_snapshot.get("arranged_lobby_connection_string", String())));
            native_details.members = native_members.empty() ? nullptr : native_members.data();
            native_details.memberCount = static_cast<uint32_t>(native_members.size());
            native_details.regionPreferences = native_regions.empty() ? nullptr : native_regions.data();
            native_details.regionPreferenceCount = static_cast<uint32_t>(native_regions.size());
            native_details.serverDetails = details.has("server_details") ? &native_server : nullptr;
            apply_native_match_details(S_OK, &native_details);
        }
        if (status == PFMatchmakingTicketStatus::Matched && m_match_details.is_null()) {
            return m_match_details_hresult;
        }
        return S_OK;
    }
#endif

    if (m_ticket_handle == nullptr) {
        return E_HANDLE;
    }

    const char *ticket_id = nullptr;
    if (SUCCEEDED(PFMatchmakingTicketGetTicketId(m_ticket_handle, &ticket_id))) {
        m_ticket_id = pf_string(ticket_id);
    }

    PFMatchmakingTicketStatus status = PFMatchmakingTicketStatus::Creating;
    if (SUCCEEDED(PFMatchmakingTicketGetStatus(m_ticket_handle, &status))) {
        m_status = static_cast<int64_t>(status);
        m_properties["status_name"] = ticket_status_to_string(status);
    }

    const PFMatchmakingMatchDetails *match = nullptr;
    const HRESULT match_hr = PFMatchmakingTicketGetMatch(m_ticket_handle, &match);
    apply_native_match_details(match_hr, match);
    if (status == PFMatchmakingTicketStatus::Matched && m_match_details.is_null()) {
        return m_match_details_hresult;
    }

    return S_OK;
}

void PlayFabMatchTicket::apply_native_match_details(HRESULT p_get_match_hresult, const PFMatchmakingMatchDetails *p_match) {
    if (SUCCEEDED(p_get_match_hresult) && p_match != nullptr) {
        Ref<PlayFabMatchDetails> details;
        details.instantiate();
        details->copy_from_native(*p_match);
        m_match_details = details;
        m_match_details_hresult = S_OK;
        set_match_details(details->get_match_id(), details->get_arranged_lobby_connection_string());
        return;
    }
    // GetMatch is expected to fail before the ticket is matched. Keep the
    // failure only when the ticket is matched and no snapshot was copied.
    if (m_status == static_cast<int64_t>(PFMatchmakingTicketStatus::Matched) && m_match_details.is_null()) {
        m_match_details_hresult = FAILED(p_get_match_hresult) ? p_get_match_hresult : E_UNEXPECTED;
    }
}

HRESULT PlayFabMatchTicket::get_match_details_hresult() const { return m_match_details_hresult; }
Ref<PlayFabMatchDetails> PlayFabMatchTicket::get_match_details() const { return m_match_details; }

void PlayFabMatchTicket::set_match_details(const String &p_match_id, const String &p_arranged_lobby_connection_string) {
    m_match_id = p_match_id;
    m_arranged_lobby_connection_string = p_arranged_lobby_connection_string;
}

String PlayFabMatchTicket::get_ticket_id() const { return m_ticket_id; }
String PlayFabMatchTicket::get_queue_name() const { return m_queue_name; }
int64_t PlayFabMatchTicket::get_status() const { return m_status; }
Array PlayFabMatchTicket::get_members() const { return m_members; }
String PlayFabMatchTicket::get_match_id() const { return m_match_id; }
String PlayFabMatchTicket::get_arranged_lobby_connection_string() const { return m_arranged_lobby_connection_string; }
Dictionary PlayFabMatchTicket::get_properties() const { return m_properties; }
bool PlayFabMatchTicket::is_complete() const {
    return m_status == static_cast<int64_t>(PFMatchmakingTicketStatus::Matched) ||
            m_status == static_cast<int64_t>(PFMatchmakingTicketStatus::Canceled) ||
            m_status == static_cast<int64_t>(PFMatchmakingTicketStatus::Failed);
}
bool PlayFabMatchTicket::is_cancelled() const {
    return m_status == static_cast<int64_t>(PFMatchmakingTicketStatus::Canceled);
}
Signal PlayFabMatchTicket::refresh_async() {
    if (m_owner == nullptr) {
        return detached_error_signal(E_INVALIDARG, "invalid_match_ticket", "refresh_async requires a PlayFabMatchTicket created through PlayFab.multiplayer.");
    }
    return m_owner->_refresh_match_ticket_async(Ref<PlayFabMatchTicket>(this));
}
Signal PlayFabMatchTicket::cancel_async() {
    if (m_owner == nullptr) {
        return detached_error_signal(E_INVALIDARG, "invalid_match_ticket", "cancel_async requires a PlayFabMatchTicket created through PlayFab.multiplayer.");
    }
    return m_owner->_cancel_match_ticket_async(Ref<PlayFabMatchTicket>(this));
}

PlayFabMultiplayer::~PlayFabMultiplayer() {
    shutdown();
}

void PlayFabMultiplayer::_bind_methods() {
    ClassDB::bind_method(D_METHOD("is_initialized"), &PlayFabMultiplayer::is_initialized);
    ClassDB::bind_method(D_METHOD("initialize_async", "config"), &PlayFabMultiplayer::initialize_async, DEFVAL(Ref<PlayFabMultiplayerConfig>()));
    ClassDB::bind_method(D_METHOD("shutdown_async"), &PlayFabMultiplayer::shutdown_async);
    ClassDB::bind_method(D_METHOD("create_lobby_async", "user", "config"), &PlayFabMultiplayer::create_lobby_async, DEFVAL(Ref<PlayFabLobbyConfig>()));
    ClassDB::bind_method(D_METHOD("join_lobby_async", "user", "connection_string", "config"), &PlayFabMultiplayer::join_lobby_async, DEFVAL(Ref<PlayFabLobbyJoinConfig>()));
    ClassDB::bind_method(D_METHOD("join_arranged_lobby_async", "user", "connection_string", "config"), &PlayFabMultiplayer::join_arranged_lobby_async, DEFVAL(Ref<PlayFabLobbyJoinConfig>()));
    ClassDB::bind_method(D_METHOD("find_lobbies_async", "user", "search"), &PlayFabMultiplayer::find_lobbies_async, DEFVAL(Ref<PlayFabLobbySearchConfig>()));
    ClassDB::bind_method(D_METHOD("create_match_ticket_async", "user", "config"), &PlayFabMultiplayer::create_match_ticket_async);
    ClassDB::bind_method(
            D_METHOD("join_match_ticket_async", "user", "ticket_id", "queue_name", "local_members"),
            &PlayFabMultiplayer::join_match_ticket_async,
            DEFVAL(Array()));
    ClassDB::bind_method(D_METHOD("get_lobbies"), &PlayFabMultiplayer::get_lobbies);
    ClassDB::bind_method(D_METHOD("get_lobby", "lobby_id"), &PlayFabMultiplayer::get_lobby);
    ClassDB::bind_method(D_METHOD("get_match_tickets"), &PlayFabMultiplayer::get_match_tickets);
#ifdef GODOT_PLAYFAB_TEST_HOOKS
    ClassDB::bind_method(D_METHOD("_test_begin_force_remove_fixture", "local_entity_key"), &PlayFabMultiplayer::_test_begin_force_remove_fixture);
    ClassDB::bind_method(D_METHOD("_test_set_force_remove_start_hresult", "hresult"), &PlayFabMultiplayer::_test_set_force_remove_start_hresult);
    ClassDB::bind_method(D_METHOD("_test_force_remove_snapshot"), &PlayFabMultiplayer::_test_force_remove_snapshot);
    ClassDB::bind_method(D_METHOD("_test_force_remove_member_removed", "lobby", "entity_key"), &PlayFabMultiplayer::_test_force_remove_member_removed);
    ClassDB::bind_method(D_METHOD("_test_force_remove_member_completed", "lobby", "hresult"), &PlayFabMultiplayer::_test_force_remove_member_completed);
    ClassDB::bind_method(D_METHOD("_test_enqueue_shutdown_pending"), &PlayFabMultiplayer::_test_enqueue_shutdown_pending);
    ClassDB::bind_method(D_METHOD("_test_set_cleanup_failure", "fail"), &PlayFabMultiplayer::_test_set_cleanup_failure);
    ClassDB::bind_method(D_METHOD("_test_pending_operation_count"), &PlayFabMultiplayer::_test_pending_operation_count);
    ClassDB::bind_method(D_METHOD("_test_join_match_ticket_readiness", "status"), &PlayFabMultiplayer::_test_join_match_ticket_readiness);
    ClassDB::bind_method(D_METHOD("_test_begin_match_ticket", "operation", "snapshot"), &PlayFabMultiplayer::_test_begin_match_ticket);
    ClassDB::bind_method(D_METHOD("_test_matchmaking_batch", "changes", "finish_hresult"), &PlayFabMultiplayer::_test_matchmaking_batch, DEFVAL(0));
    ClassDB::bind_method(D_METHOD("_test_set_match_ticket_cancel_result", "hresult"), &PlayFabMultiplayer::_test_set_match_ticket_cancel_result);
    ClassDB::bind_method(D_METHOD("_test_matchmaking_snapshot", "ticket"), &PlayFabMultiplayer::_test_matchmaking_snapshot);
#endif

    ADD_SIGNAL(MethodInfo("state_changed", PropertyInfo(Variant::OBJECT, "change", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_DEFAULT, "PlayFabMultiplayerStateChange")));
    ADD_SIGNAL(MethodInfo("invite_received", PropertyInfo(Variant::OBJECT, "invite", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_DEFAULT, "PlayFabLobbyInvite")));
    ADD_SIGNAL(MethodInfo("multiplayer_error", PropertyInfo(Variant::OBJECT, "result", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_DEFAULT, "PlayFabResult")));
}

void PlayFabMultiplayer::set_owner(PlayFab *p_owner) { m_owner = p_owner; }
bool PlayFabMultiplayer::is_initialized() const { return m_initialized; }
bool PlayFabMultiplayer::has_deferred_shutdown() const { return m_shutdown_deferred_until_dispatch_complete || m_shutting_down; }

PlayFabRuntime *PlayFabMultiplayer::_get_runtime() const {
    return m_owner != nullptr ? m_owner->get_runtime() : nullptr;
}

Ref<PlayFabPendingSignal> PlayFabMultiplayer::_make_pending_signal() {
    PlayFabRuntime *runtime = _get_runtime();
    if (runtime != nullptr) {
        return runtime->make_pending_signal();
    }
    Ref<PlayFabPendingSignal> pending_signal;
    pending_signal.instantiate();
    return pending_signal;
}

Signal PlayFabMultiplayer::_make_error_signal(HRESULT p_hresult, const String &p_code, const String &p_message, const Variant &p_data) {
    PlayFabRuntime *runtime = _get_runtime();
    if (runtime != nullptr) {
        return runtime->make_error_signal(p_hresult, p_code, p_message, p_data);
    }

    Ref<PlayFabPendingSignal> pending_signal;
    pending_signal.instantiate();
    pending_signal->complete_deferred(PlayFabResult::error_result(p_hresult, p_code, p_message, p_data));
    return pending_signal->get_completed_signal();
}

PlayFabMultiplayer::PendingOperation *PlayFabMultiplayer::_create_pending_operation(int64_t p_kind, const Ref<PlayFabPendingSignal> &p_pending_signal) {
    PendingOperation *operation = new PendingOperation;
    operation->kind = p_kind;
    operation->pending_signal = p_pending_signal;
    m_pending_operations.push_back(operation);
    return operation;
}

void PlayFabMultiplayer::_cancel_active_pending_operations(const String &p_cancel_message) {
    while (!m_pending_operations.empty()) {
        std::vector<PendingOperation *> pending_operations;
        pending_operations.swap(m_pending_operations);
        for (PendingOperation *operation : pending_operations) {
            if (operation->shutdown_result.is_null()) {
                operation->shutdown_result = PlayFabResult::cancelled(p_cancel_message);
            }
            _defer_pending_delete(operation);
        }
    }
}

void PlayFabMultiplayer::_defer_pending_delete(PendingOperation *p_operation) {
    if (p_operation == nullptr) {
        return;
    }
    m_pending_operations.erase(std::remove(m_pending_operations.begin(), m_pending_operations.end(), p_operation), m_pending_operations.end());
    if (std::find(m_pending_operations_deferred_delete.begin(), m_pending_operations_deferred_delete.end(), p_operation) == m_pending_operations_deferred_delete.end()) {
        m_pending_operations_deferred_delete.push_back(p_operation);
    }
}

void PlayFabMultiplayer::_delete_deferred_pending_operations() {
    while (!m_pending_operations.empty() || !m_pending_operations_deferred_delete.empty()) {
        _cancel_active_pending_operations("PlayFab Multiplayer is shutting down.");
        PendingOperation *operation = m_pending_operations_deferred_delete.back();
        m_pending_operations_deferred_delete.pop_back();
        Ref<PlayFabPendingSignal> signal = operation->pending_signal;
        Ref<PlayFabResult> result = operation->shutdown_result;
        delete operation;
        if (signal.is_valid()) {
            signal->complete(result.is_valid() ? result : PlayFabResult::cancelled("PlayFab Multiplayer is shutting down."));
        }
    }
}

void PlayFabMultiplayer::_complete_shutdown_pending_signals(const Ref<PlayFabResult> &p_result) {
    std::vector<Ref<PlayFabPendingSignal>> pending_signals;
    pending_signals.swap(m_shutdown_pending_signals);
    for (const Ref<PlayFabPendingSignal> &pending_signal : pending_signals) {
        if (pending_signal.is_valid()) {
            pending_signal->complete_deferred(p_result);
        }
    }
}

void PlayFabMultiplayer::_complete_pending_operation(PendingOperation *p_operation, const Ref<PlayFabResult> &p_result) {
    if (p_operation == nullptr) {
        return;
    }
    if (m_shutting_down) {
        _defer_pending_delete(p_operation);
        return;
    }
    m_pending_operations.erase(std::remove(m_pending_operations.begin(), m_pending_operations.end(), p_operation), m_pending_operations.end());
    Ref<PlayFabPendingSignal> signal = p_operation->pending_signal;
    Ref<PlayFabResult> result = p_result;
    delete p_operation;
    if (signal.is_valid()) {
        signal->complete(result);
    }
}

void PlayFabMultiplayer::_release_pending_operation(PendingOperation *p_operation) {
    m_pending_operations.erase(std::remove(m_pending_operations.begin(), m_pending_operations.end(), p_operation), m_pending_operations.end());
    if (m_shutting_down) {
        _defer_pending_delete(p_operation);
        return;
    }
    delete p_operation;
}

PlayFabMultiplayer::PendingOperation *PlayFabMultiplayer::_find_pending_ticket_operation(const Ref<PlayFabMatchTicket> &p_ticket, int64_t p_kind) const {
    if (p_ticket.is_null()) {
        return nullptr;
    }
    for (PendingOperation *operation : m_pending_operations) {
        if (operation != nullptr && operation->kind == p_kind && operation->ticket == p_ticket) {
            return operation;
        }
    }
    return nullptr;
}

Ref<PlayFabLobby> PlayFabMultiplayer::_find_lobby(PFLobbyHandle p_lobby_handle) const {
    for (const Ref<PlayFabLobby> &lobby : m_lobbies) {
        if (lobby.is_valid() && lobby->get_native_handle() == p_lobby_handle) {
            return lobby;
        }
    }
    return Ref<PlayFabLobby>();
}

Ref<PlayFabMatchTicket> PlayFabMultiplayer::_find_ticket(PFMatchmakingTicketHandle p_ticket_handle) const {
    for (const Ref<PlayFabMatchTicket> &ticket : m_tickets) {
        if (ticket.is_valid() && ticket->get_native_handle() == p_ticket_handle) {
            return ticket;
        }
    }
    return Ref<PlayFabMatchTicket>();
}

void PlayFabMultiplayer::_track_lobby(const Ref<PlayFabLobby> &p_lobby) {
    if (!p_lobby.is_valid() || !p_lobby->get_native_handle()) {
        return;
    }
    if (_find_lobby(p_lobby->get_native_handle()).is_null()) {
        m_lobbies.push_back(p_lobby);
    }
}

void PlayFabMultiplayer::_untrack_lobby(const Ref<PlayFabLobby> &p_lobby) {
    if (!p_lobby.is_valid()) {
        return;
    }
    m_lobbies.erase(std::remove(m_lobbies.begin(), m_lobbies.end(), p_lobby), m_lobbies.end());
}

void PlayFabMultiplayer::_track_ticket(const Ref<PlayFabMatchTicket> &p_ticket) {
    if (!p_ticket.is_valid() || !p_ticket->get_native_handle()) {
        return;
    }
    if (_find_ticket(p_ticket->get_native_handle()).is_null()) {
        m_tickets.push_back(p_ticket);
    }
}

void PlayFabMultiplayer::_complete_match_ticket_create_if_ready(
        const Ref<PlayFabMatchTicket> &p_ticket,
        bool p_defer_completion) {
    PendingOperation *operation = _find_pending_ticket_operation(p_ticket, PlayFabMatchTicket::CREATED);
    if (operation == nullptr || p_ticket.is_null()) {
        return;
    }

    Ref<PlayFabResult> result = match_ticket_create_completion_result(p_ticket);
    if (result.is_null()) {
        return;
    }

    if (p_defer_completion) {
        Ref<PlayFabPendingSignal> pending_signal = operation->pending_signal;
        _release_pending_operation(operation);
        if (pending_signal.is_valid()) {
            pending_signal->complete_deferred(result);
        }
    } else {
        _complete_pending_operation(operation, result);
    }

    if (result->is_ok()) {
        _emit_ticket_change(PlayFabMatchTicket::CREATED, p_ticket, result, p_ticket->get_status(), p_ticket->get_match_id(), p_ticket->get_arranged_lobby_connection_string());
    }
}

void PlayFabMultiplayer::_complete_match_ticket_join_if_ready(
        const Ref<PlayFabMatchTicket> &p_ticket,
        bool p_defer_completion) {
    PendingOperation *operation = _find_pending_ticket_operation(p_ticket, PENDING_MATCH_TICKET_JOIN);
    if (operation == nullptr || p_ticket.is_null()) {
        return;
    }

    Ref<PlayFabResult> result = match_ticket_join_completion_result(p_ticket);
    if (result.is_null()) {
        return;
    }

    if (p_defer_completion) {
        Ref<PlayFabPendingSignal> pending_signal = operation->pending_signal;
        _release_pending_operation(operation);
        if (pending_signal.is_valid()) {
            pending_signal->complete_deferred(result);
        }
    } else {
        _complete_pending_operation(operation, result);
    }

    if (result->is_ok()) {
        _emit_ticket_change(
                PlayFabMatchTicket::CREATED,
                p_ticket,
                result,
                p_ticket->get_status(),
                p_ticket->get_match_id(),
                p_ticket->get_arranged_lobby_connection_string());
    }
}

void PlayFabMultiplayer::_complete_terminal_match_ticket_operations(
        const Ref<PlayFabMatchTicket> &p_ticket,
        const Ref<PlayFabResult> &p_terminal_result) {
    PendingOperation *create_operation = _find_pending_ticket_operation(p_ticket, PlayFabMatchTicket::CREATED);
    if (create_operation != nullptr) {
        Ref<PlayFabResult> result = match_ticket_create_completion_result(p_ticket, p_terminal_result);
        _complete_pending_operation(create_operation, result);
        if (result.is_valid() && result->is_ok()) {
            _emit_ticket_change(
                    PlayFabMatchTicket::CREATED,
                    p_ticket,
                    result,
                    p_ticket->get_status(),
                    p_ticket->get_match_id(),
                    p_ticket->get_arranged_lobby_connection_string());
        }
    }

    PendingOperation *join_operation = _find_pending_ticket_operation(p_ticket, PENDING_MATCH_TICKET_JOIN);
    if (join_operation != nullptr) {
        Ref<PlayFabResult> result = match_ticket_join_completion_result(p_ticket, p_terminal_result);
        _complete_pending_operation(join_operation, result);
        if (result.is_valid() && result->is_ok()) {
            _emit_ticket_change(
                    PlayFabMatchTicket::CREATED,
                    p_ticket,
                    result,
                    p_ticket->get_status(),
                    p_ticket->get_match_id(),
                    p_ticket->get_arranged_lobby_connection_string());
        }
    }

    PendingOperation *cancel_operation = _find_pending_ticket_operation(p_ticket, PlayFabMatchTicket::CANCELLED);
    if (cancel_operation != nullptr) {
        Ref<PlayFabResult> result;
        if (!p_terminal_result->is_ok()) {
            result = p_terminal_result;
        } else if (p_ticket->is_cancelled()) {
            result = PlayFabResult::ok_result();
        } else {
            result = PlayFabResult::error_result(
                    E_ABORT,
                    "match_ticket_cancel_lost_race",
                    "The PlayFab matchmaking ticket matched before cancellation completed.",
                    p_ticket);
        }
        _complete_pending_operation(cancel_operation, result);
    }
}

HRESULT PlayFabMultiplayer::_start_match_ticket_cancel(const Ref<PlayFabMatchTicket> &p_ticket) {
#ifdef GODOT_PLAYFAB_TEST_HOOKS
    if (p_ticket.is_valid() && p_ticket->m_test_match_ticket) {
        ++m_test_match_ticket_cancel_starts;
        return m_test_match_ticket_cancel_result;
    }
#endif
    return PFMatchmakingTicketCancel(p_ticket->get_native_handle());
}

void PlayFabMultiplayer::_destroy_match_ticket(const Ref<PlayFabMatchTicket> &p_ticket) {
    if (p_ticket.is_null() || p_ticket->get_native_handle() == nullptr) {
        return;
    }

#ifdef GODOT_PLAYFAB_TEST_HOOKS
    if (p_ticket->m_test_match_ticket) {
        ++m_test_match_ticket_destroys;
        p_ticket->mark_destroyed();
        return;
    }
#endif

    if (m_handle != nullptr) {
        PFMultiplayerDestroyMatchmakingTicket(m_handle, p_ticket->get_native_handle());
    }
    p_ticket->mark_destroyed();
}

void PlayFabMultiplayer::_terminate_multiplayer_queue() {
    if (m_multiplayer_queue == nullptr) {
        return;
    }

    // Heap-allocate the terminate context so we can safely give up the wait
    // without risking a use-after-free if the SDK callback fires later. The
    // context is freed by us if termination completes within the deadline,
    // otherwise it is intentionally leaked to let the eventual callback land
    // on valid memory.
    auto *ctx = new MultiplayerQueueTerminateContext();
    const HRESULT terminate_hr = XTaskQueueTerminate(m_multiplayer_queue, false, ctx, multiplayer_queue_terminated);
    if (SUCCEEDED(terminate_hr)) {
        constexpr int kMaxDispatchIterations = 500; // ~5 seconds at 10ms per dispatch
        int iterations = 0;
        while (!ctx->terminated.load(std::memory_order_acquire) && iterations < kMaxDispatchIterations) {
            XTaskQueueDispatch(m_multiplayer_queue, XTaskQueuePort::Completion, 10);
            ++iterations;
        }
        if (ctx->terminated.load(std::memory_order_acquire)) {
            delete ctx;
        } else {
            WARN_PRINT("PlayFabMultiplayer: XTaskQueueTerminate did not complete within 5s; leaking terminate context to avoid UAF if the SDK callback fires later.");
            // ctx intentionally leaked.
        }
    } else {
        WARN_PRINT(vformat("PlayFabMultiplayer: XTaskQueueTerminate failed during shutdown/reset: %s", PlayFabResult::format_hresult(terminate_hr)));
        delete ctx;
    }
    XTaskQueueCloseHandle(m_multiplayer_queue);
    m_multiplayer_queue = nullptr;
}

void PlayFabMultiplayer::_reset_after_state_change_finish_failure(const Ref<PlayFabResult> &p_result) {
    Ref<PlayFabResult> result = p_result;
    if (result.is_null()) {
        result = PlayFabResult::error_result(E_FAIL, "state_changes_finish_failed", "PlayFab Multiplayer failed to finish state change processing.");
    }

    m_shutting_down = true;
    ++m_dispatch_generation;
    for (PendingOperation *operation : m_pending_operations) {
        operation->shutdown_result = result;
    }
    _cancel_active_pending_operations("PlayFab Multiplayer state processing failed.");
    HRESULT cleanup_hr = _uninitialize_native();
    if (FAILED(cleanup_hr)) {
        Ref<PlayFabResult> cleanup_result = multiplayer_hresult_error(cleanup_hr, "Failed to reset PlayFab Multiplayer.", "multiplayer_cleanup_failed");
        emit_signal("multiplayer_error", cleanup_result);
        _complete_shutdown_pending_signals(cleanup_result);
        return;
    }
    m_initialized = false;
    _terminate_multiplayer_queue();

    for (const Ref<PlayFabLobby> &lobby : m_lobbies) {
        if (lobby.is_valid()) {
            lobby->mark_disconnected();
        }
    }
    m_lobbies.clear();

    for (const Ref<PlayFabMatchTicket> &ticket : m_tickets) {
        _destroy_match_ticket(ticket);
    }
    m_tickets.clear();

    ERR_PRINT(vformat(
            "PlayFabMultiplayer: FinishStateChanges failed with %s; Multiplayer was reset. Call PlayFab.multiplayer.initialize_async() before using it again.",
            PlayFabResult::format_hresult(static_cast<HRESULT>(result->get_hresult()))));
    emit_signal("multiplayer_error", result);

    _delete_deferred_pending_operations();
    m_shutting_down = false;
    m_shutdown_deferred_until_dispatch_complete = false;
    _complete_shutdown_pending_signals(PlayFabResult::ok_result());
    if (m_owner != nullptr) {
        m_owner->finish_deferred_shutdown_if_ready();
    }
}

HRESULT PlayFabMultiplayer::_uninitialize_native() {
#ifdef GODOT_PLAYFAB_TEST_HOOKS
    if (m_test_cleanup_failure) {
        return E_FAIL;
    }
#endif
    if (m_handle == nullptr) {
        return S_OK;
    }
    const HRESULT hr = PFMultiplayerUninitialize(m_handle);
    if (SUCCEEDED(hr)) {
        m_handle = nullptr;
    }
    return hr;
}

Signal PlayFabMultiplayer::initialize_async(const Ref<PlayFabMultiplayerConfig> &p_config) {
    (void)p_config;
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, "shutting_down", "PlayFab Multiplayer cannot initialize while shutdown is in progress.");
    }
    PlayFabRuntime *runtime = _get_runtime();
    if (runtime == nullptr || !runtime->is_initialized()) {
        return _make_error_signal(E_FAIL, "not_initialized", "PlayFab must be initialized before PlayFab Multiplayer.");
    }
    if (m_initialized) {
        return _make_error_signal(E_FAIL, "already_initialized", "PlayFab Multiplayer is already initialized.");
    }

    Ref<PlayFabPendingSignal> pending_signal = _make_pending_signal();

    HRESULT hr = XTaskQueueCreate(XTaskQueueDispatchMode::ThreadPool, XTaskQueueDispatchMode::Manual, &m_multiplayer_queue);
    if (FAILED(hr)) {
        Ref<PlayFabResult> result = PlayFabResult::hresult_error(hr, "Failed to create the PlayFab Multiplayer task queue.", "multiplayer_queue_create_failed");
        pending_signal->complete_deferred(result);
        return pending_signal->get_completed_signal();
    }

    const CharString title_id_utf8 = runtime->get_title_id().utf8();
    MultiplayerInitializationConfiguration init_config = {};
    init_config.titleId = title_id_utf8.get_data();
    init_config.multiplayerTaskQueue = m_multiplayer_queue;

    hr = PFMultiplayerInitialize(&init_config, &m_handle);
    if (FAILED(hr)) {
        XTaskQueueCloseHandle(m_multiplayer_queue);
        m_multiplayer_queue = nullptr;
        Ref<PlayFabResult> result = multiplayer_hresult_error(hr, "Failed to initialize PlayFab Multiplayer.", "multiplayer_initialize_failed");
        pending_signal->complete_deferred(result);
        return pending_signal->get_completed_signal();
    }

    m_initialized = true;
    m_shutting_down = false;
    ++m_dispatch_generation;
    pending_signal->complete_deferred(PlayFabResult::ok_result());
    return pending_signal->get_completed_signal();
}

Signal PlayFabMultiplayer::shutdown_async() {
    Ref<PlayFabPendingSignal> pending_signal = _make_pending_signal();
    m_shutdown_pending_signals.push_back(pending_signal);
    shutdown();
    return pending_signal->get_completed_signal();
}

void PlayFabMultiplayer::shutdown() {
    if (m_processing_state_changes) {
        m_shutdown_deferred_until_dispatch_complete = true;
        if (!m_shutting_down) {
            m_shutting_down = true;
            _cancel_active_pending_operations("PlayFab Multiplayer is shutting down.");
        }
        return;
    }
    if (m_shutdown_running) {
        return;
    }
    if (!m_initialized && m_handle == nullptr && m_pending_operations.empty() && m_pending_operations_deferred_delete.empty() && m_lobbies.empty() && m_tickets.empty()) {
        _complete_shutdown_pending_signals(PlayFabResult::ok_result());
        return;
    }

    m_shutdown_running = true;
    m_shutdown_deferred_until_dispatch_complete = false;
    m_shutting_down = true;

    _cancel_active_pending_operations("PlayFab Multiplayer is shutting down.");

    std::vector<Ref<PlayFabMatchTicket>> tickets_to_destroy = m_tickets;
    for (const Ref<PlayFabMatchTicket> &ticket : tickets_to_destroy) {
        _destroy_match_ticket(ticket);
    }

    std::vector<PFLobbyHandle> leave_requested;
    auto request_lobby_leaves = [&]() {
        std::vector<Ref<PlayFabLobby>> lobbies_snapshot = m_lobbies;
#ifdef GODOT_PLAYFAB_TEST_HOOKS
        if (m_test_force_remove_fixture) {
            for (const Ref<PlayFabLobby> &lobby : lobbies_snapshot) {
                if (lobby.is_valid()) {
                    lobby->mark_disconnected();
                }
            }
            return;
        }
#endif
        for (const Ref<PlayFabLobby> &lobby : lobbies_snapshot) {
            if (!lobby.is_valid() || lobby->is_disconnected() || lobby->get_native_handle() == nullptr) {
                continue;
            }
            PFLobbyHandle lobby_handle = lobby->get_native_handle();
            if (std::find(leave_requested.begin(), leave_requested.end(), lobby_handle) != leave_requested.end()) {
                continue;
            }
            PFEntityHandle local_user_handle = lobby->get_local_user().is_valid() ? lobby->get_local_user()->get_entity_handle() : nullptr;
            HRESULT leave_hr = PFLobbyLeaveWithEntityHandle(lobby_handle, local_user_handle, nullptr);
            if (SUCCEEDED(leave_hr)) {
                leave_requested.push_back(lobby_handle);
            } else {
                lobby->mark_disconnected();
            }
        }
    };

    for (int attempt = 0; attempt < 200; ++attempt) {
        request_lobby_leaves();
        bool all_lobbies_disconnected = true;
        std::vector<Ref<PlayFabLobby>> lobbies_snapshot = m_lobbies;
        for (const Ref<PlayFabLobby> &lobby : lobbies_snapshot) {
            if (lobby.is_valid() && !lobby->is_disconnected() && lobby->get_native_handle() != nullptr) {
                all_lobbies_disconnected = false;
                break;
            }
        }
        if (all_lobbies_disconnected && m_pending_operations.empty()) {
            break;
        }
        dispatch();
        _cancel_active_pending_operations("PlayFab Multiplayer is shutting down.");
        Sleep(10);
    }

    _cancel_active_pending_operations("PlayFab Multiplayer is shutting down.");

    {
        const HRESULT hr = _uninitialize_native();
        if (FAILED(hr)) {
            Ref<PlayFabResult> result = multiplayer_hresult_error(hr, "Failed to shut down PlayFab Multiplayer.", "multiplayer_cleanup_failed");
            emit_signal("multiplayer_error", result);
            _complete_shutdown_pending_signals(result);
            m_shutdown_running = false;
            return;
        }
    }

    _terminate_multiplayer_queue();

    std::vector<Ref<PlayFabLobby>> lobbies_to_mark = m_lobbies;
    for (const Ref<PlayFabLobby> &lobby : lobbies_to_mark) {
        if (lobby.is_valid()) {
            lobby->mark_disconnected();
        }
    }
    m_lobbies.clear();
    m_tickets.clear();

    _delete_deferred_pending_operations();

    m_initialized = false;
    m_processing_state_changes = false;
    m_shutting_down = false;
    m_shutdown_running = false;
    ++m_dispatch_generation;
    _complete_shutdown_pending_signals(PlayFabResult::ok_result());
    if (m_owner != nullptr) {
        m_owner->finish_deferred_shutdown_if_ready();
    }
}

int PlayFabMultiplayer::dispatch() {
    if (!m_initialized || m_handle == nullptr || m_processing_state_changes || (m_shutting_down && !m_shutdown_running)) {
        return 0;
    }

    int dispatched = 0;
    if (m_multiplayer_queue != nullptr) {
        while (XTaskQueueDispatch(m_multiplayer_queue, XTaskQueuePort::Completion, 0)) {
            ++dispatched;
        }
    }

    const uint64_t dispatch_generation = m_dispatch_generation;
    m_processing_state_changes = true;
    dispatched += _dispatch_lobby_state_changes();
    if (!m_shutdown_deferred_until_dispatch_complete && m_dispatch_generation == dispatch_generation && m_initialized && m_handle != nullptr) {
        dispatched += _dispatch_matchmaking_state_changes();
    }
    m_processing_state_changes = false;
    if (m_shutdown_deferred_until_dispatch_complete) {
        shutdown();
    }
    return dispatched;
}

Signal PlayFabMultiplayer::create_lobby_async(const Ref<PlayFabUser> &p_user, const Ref<PlayFabLobbyConfig> &p_config) {
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, "shutting_down", "PlayFab Multiplayer operations cannot start while shutdown is in progress.");
    }
    if (!m_initialized || m_handle == nullptr) {
        return _make_error_signal(E_FAIL, "not_initialized", "PlayFab Multiplayer is not initialized. Call PlayFab.multiplayer.initialize_async() first.");
    }

    String error_message;
    if (!validate_user_entity_handle(p_user, &error_message)) {
        return _make_error_signal(E_INVALIDARG, "invalid_user", error_message);
    }

    Ref<PlayFabLobbyConfig> config = p_config;
    if (config.is_null()) {
        config.instantiate();
    }

    StringPairList search_properties;
    StringPairList lobby_properties;
    StringPairList member_properties;
    if (!search_properties.assign(config->get_search_properties(), false, &error_message) ||
            !lobby_properties.assign(config->get_lobby_properties(), false, &error_message) ||
            !member_properties.assign(config->get_member_properties(), false, &error_message)) {
        return _make_error_signal(E_INVALIDARG, "invalid_properties", error_message);
    }

    if (config->get_max_players() < 0 || config->get_max_players() > static_cast<int64_t>(UINT32_MAX)) {
        return _make_error_signal(E_INVALIDARG, "invalid_max_players",
                "PlayFabLobbyConfig.max_players must be between 0 and 4294967295.");
    }

    PFLobbyCreateConfiguration create_config = {};
    create_config.maxMemberCount = static_cast<uint32_t>(config->get_max_players());
    create_config.accessPolicy = to_lobby_access_policy(config->get_access_policy());
    create_config.ownerMigrationPolicy = to_lobby_owner_migration_policy(config->get_owner_migration_policy());
    create_config.searchPropertyCount = search_properties.count();
    create_config.searchPropertyKeys = search_properties.keys();
    create_config.searchPropertyValues = search_properties.values();
    create_config.lobbyPropertyCount = lobby_properties.count();
    create_config.lobbyPropertyKeys = lobby_properties.keys();
    create_config.lobbyPropertyValues = lobby_properties.values();
    create_config.restrictInvitesToLobbyOwner = config->get_restrict_invites_to_lobby_owner();

    PFLobbyJoinConfiguration join_config = {};
    join_config.memberPropertyCount = member_properties.count();
    join_config.memberPropertyKeys = member_properties.keys();
    join_config.memberPropertyValues = member_properties.values();

    Ref<PlayFabPendingSignal> pending_signal = _make_pending_signal();
    PendingOperation *operation = _create_pending_operation(PlayFabLobby::PROPERTIES_UPDATED, pending_signal);

    Ref<PlayFabLobby> lobby;
    lobby.instantiate();
    lobby->set_owner(this);
    operation->lobby = lobby;
    operation->user = p_user;
    operation->local_member_property_update = config->get_member_properties();
    operation->has_local_member_property_update = true;
    operation->replace_local_member_properties = true;

    PFLobbyHandle lobby_handle = nullptr;
    HRESULT hr = PFMultiplayerCreateAndJoinLobbyWithEntityHandle(
            m_handle,
            p_user->get_entity_handle(),
            &create_config,
            &join_config,
            operation,
            &lobby_handle);
    if (FAILED(hr)) {
        _release_pending_operation(operation);
        Ref<PlayFabResult> result = multiplayer_hresult_error(hr, "Failed to start creating the PlayFab lobby.", "lobby_create_start_failed");
        pending_signal->complete_deferred(result);
        return pending_signal->get_completed_signal();
    }

    if (lobby_handle != nullptr) {
        lobby->adopt_handle(lobby_handle, p_user);
        _track_lobby(lobby);
    }

    return pending_signal->get_completed_signal();
}

Signal PlayFabMultiplayer::join_lobby_async(const Ref<PlayFabUser> &p_user, const String &p_connection_string, const Ref<PlayFabLobbyJoinConfig> &p_config) {
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, "shutting_down", "PlayFab Multiplayer operations cannot start while shutdown is in progress.");
    }
    if (!m_initialized || m_handle == nullptr) {
        return _make_error_signal(E_FAIL, "not_initialized", "PlayFab Multiplayer is not initialized. Call PlayFab.multiplayer.initialize_async() first.");
    }
    if (p_connection_string.strip_edges().is_empty()) {
        return _make_error_signal(E_INVALIDARG, "invalid_connection_string", "Joining a PlayFab lobby requires a non-empty connection string.");
    }

    String error_message;
    if (!validate_user_entity_handle(p_user, &error_message)) {
        return _make_error_signal(E_INVALIDARG, "invalid_user", error_message);
    }

    Ref<PlayFabLobbyJoinConfig> config = p_config;
    if (config.is_null()) {
        config.instantiate();
    }

    StringPairList member_properties;
    if (!member_properties.assign(config->get_member_properties(), false, &error_message)) {
        return _make_error_signal(E_INVALIDARG, "invalid_properties", error_message);
    }

    PFLobbyJoinConfiguration join_config = {};
    join_config.memberPropertyCount = member_properties.count();
    join_config.memberPropertyKeys = member_properties.keys();
    join_config.memberPropertyValues = member_properties.values();

    Ref<PlayFabPendingSignal> pending_signal = _make_pending_signal();
    PendingOperation *operation = _create_pending_operation(PlayFabLobby::PROPERTIES_UPDATED, pending_signal);

    Ref<PlayFabLobby> lobby;
    lobby.instantiate();
    lobby->set_owner(this);
    operation->lobby = lobby;
    operation->user = p_user;
    operation->local_member_property_update = config->get_member_properties();
    operation->has_local_member_property_update = true;
    operation->replace_local_member_properties = true;

    const CharString connection_string_utf8 = p_connection_string.strip_edges().utf8();
    PFLobbyHandle lobby_handle = nullptr;
    HRESULT hr = PFMultiplayerJoinLobbyWithEntityHandle(
            m_handle,
            p_user->get_entity_handle(),
            connection_string_utf8.get_data(),
            &join_config,
            operation,
            &lobby_handle);
    if (FAILED(hr)) {
        _release_pending_operation(operation);
        Ref<PlayFabResult> result = multiplayer_hresult_error(hr, "Failed to start joining the PlayFab lobby.", "lobby_join_start_failed");
        pending_signal->complete_deferred(result);
        return pending_signal->get_completed_signal();
    }

    if (lobby_handle != nullptr) {
        lobby->adopt_handle(lobby_handle, p_user);
        _track_lobby(lobby);
    }

    return pending_signal->get_completed_signal();
}

Signal PlayFabMultiplayer::join_arranged_lobby_async(const Ref<PlayFabUser> &p_user, const String &p_connection_string, const Ref<PlayFabLobbyJoinConfig> &p_config) {
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, "shutting_down", "PlayFab Multiplayer operations cannot start while shutdown is in progress.");
    }
    if (!m_initialized || m_handle == nullptr) {
        return _make_error_signal(E_FAIL, "not_initialized", "PlayFab Multiplayer is not initialized. Call PlayFab.multiplayer.initialize_async() first.");
    }
    if (p_connection_string.strip_edges().is_empty()) {
        return _make_error_signal(E_INVALIDARG, "invalid_arranged_lobby_connection_string", "Joining an arranged PlayFab lobby requires a non-empty arranged lobby connection string.");
    }

    String error_message;
    if (!validate_user_entity_handle(p_user, &error_message)) {
        return _make_error_signal(E_INVALIDARG, "invalid_user", error_message);
    }

    Ref<PlayFabLobbyJoinConfig> config = p_config;
    if (config.is_null()) {
        config.instantiate();
    }

    StringPairList member_properties;
    if (!member_properties.assign(config->get_member_properties(), false, &error_message)) {
        return _make_error_signal(E_INVALIDARG, "invalid_properties", error_message);
    }

    // An arranged join must always populate these three scalar native fields, so an
    // unset or cleared config resolves to the legacy default rather than
    // omitting anything. Validate the signed values here, before narrowing to
    // uint32_t and before to_lobby_access_policy / to_lobby_owner_migration_policy,
    // because those converters map anything unrecognised onto a default instead
    // of reporting it. Reject out-of-range input; never clamp it.
    const int64_t requested_max_member_count = config->has_max_member_count()
            ? config->get_max_member_count()
            : PlayFabLobbyJoinConfig::DEFAULT_MAX_MEMBER_COUNT;
    if (requested_max_member_count < static_cast<int64_t>(PFLobbyMaxMemberCountLowerLimit) ||
            requested_max_member_count > static_cast<int64_t>(PFLobbyMaxMemberCountUpperLimit)) {
        return _make_error_signal(E_INVALIDARG, "invalid_arranged_lobby_config",
                vformat("PlayFabLobbyJoinConfig.max_member_count must be between %d and %d.",
                        static_cast<int64_t>(PFLobbyMaxMemberCountLowerLimit),
                        static_cast<int64_t>(PFLobbyMaxMemberCountUpperLimit)));
    }

    const int64_t requested_access_policy = config->has_access_policy()
            ? config->get_access_policy()
            : PlayFabLobbyJoinConfig::DEFAULT_ACCESS_POLICY;
    if (requested_access_policy != PlayFabLobbyConfig::ACCESS_POLICY_PUBLIC &&
            requested_access_policy != PlayFabLobbyConfig::ACCESS_POLICY_FRIENDS &&
            requested_access_policy != PlayFabLobbyConfig::ACCESS_POLICY_PRIVATE) {
        return _make_error_signal(E_INVALIDARG, "invalid_arranged_lobby_config",
                "PlayFabLobbyJoinConfig.access_policy must be ACCESS_POLICY_PUBLIC, ACCESS_POLICY_FRIENDS, or ACCESS_POLICY_PRIVATE.");
    }

    // PFLobbyOwnerMigrationPolicy::Server is rejected here: it is not a legal
    // client-arranged policy and is deliberately not bound as a constant.
    const int64_t requested_owner_migration_policy = config->has_owner_migration_policy()
            ? config->get_owner_migration_policy()
            : PlayFabLobbyJoinConfig::DEFAULT_OWNER_MIGRATION_POLICY;
    if (requested_owner_migration_policy != PlayFabLobbyConfig::OWNER_MIGRATION_AUTOMATIC &&
            requested_owner_migration_policy != PlayFabLobbyConfig::OWNER_MIGRATION_MANUAL &&
            requested_owner_migration_policy != PlayFabLobbyConfig::OWNER_MIGRATION_NONE) {
        return _make_error_signal(E_INVALIDARG, "invalid_arranged_lobby_config",
                "PlayFabLobbyJoinConfig.owner_migration_policy must be OWNER_MIGRATION_AUTOMATIC, OWNER_MIGRATION_MANUAL, or OWNER_MIGRATION_NONE.");
    }

    const bool requested_restrict_invites_to_lobby_owner =
            config->has_restrict_invites_to_lobby_owner() ?
            config->get_restrict_invites_to_lobby_owner() :
            false;
    PFLobbyArrangedJoinConfiguration join_config = {};
    join_config.maxMemberCount = static_cast<uint32_t>(requested_max_member_count);
    join_config.ownerMigrationPolicy = to_lobby_owner_migration_policy(requested_owner_migration_policy);
    join_config.accessPolicy = to_lobby_access_policy(requested_access_policy);
    join_config.memberPropertyCount = member_properties.count();
    join_config.memberPropertyKeys = member_properties.keys();
    join_config.memberPropertyValues = member_properties.values();
    join_config.restrictInvitesToLobbyOwner = requested_restrict_invites_to_lobby_owner;

    Ref<PlayFabPendingSignal> pending_signal = _make_pending_signal();
    PendingOperation *operation = _create_pending_operation(PlayFabLobby::PROPERTIES_UPDATED, pending_signal);

    Ref<PlayFabLobby> lobby;
    lobby.instantiate();
    lobby->set_owner(this);
    operation->lobby = lobby;
    operation->user = p_user;
    operation->local_member_property_update = config->get_member_properties();
    operation->has_local_member_property_update = true;
    operation->replace_local_member_properties = true;

    const CharString connection_string_utf8 = p_connection_string.strip_edges().utf8();
    PFLobbyHandle lobby_handle = nullptr;
    HRESULT hr = PFMultiplayerJoinArrangedLobbyWithEntityHandle(
            m_handle,
            p_user->get_entity_handle(),
            connection_string_utf8.get_data(),
            &join_config,
            operation,
            &lobby_handle);
    if (FAILED(hr)) {
        _release_pending_operation(operation);
        Ref<PlayFabResult> result = multiplayer_hresult_error(hr, "Failed to start joining the arranged PlayFab lobby.", "arranged_lobby_join_start_failed");
        pending_signal->complete_deferred(result);
        return pending_signal->get_completed_signal();
    }

    if (lobby_handle != nullptr) {
        lobby->adopt_handle(lobby_handle, p_user);
        _track_lobby(lobby);
    }

    return pending_signal->get_completed_signal();
}

Signal PlayFabMultiplayer::find_lobbies_async(const Ref<PlayFabUser> &p_user, const Ref<PlayFabLobbySearchConfig> &p_search) {
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, "shutting_down", "PlayFab Multiplayer operations cannot start while shutdown is in progress.");
    }
    if (!m_initialized || m_handle == nullptr) {
        return _make_error_signal(E_FAIL, "not_initialized", "PlayFab Multiplayer is not initialized. Call PlayFab.multiplayer.initialize_async() first.");
    }

    String error_message;
    if (!validate_user_entity_handle(p_user, &error_message)) {
        return _make_error_signal(E_INVALIDARG, "invalid_user", error_message);
    }

    Ref<PlayFabLobbySearchConfig> search = p_search;
    if (search.is_null()) {
        search.instantiate();
    }

    const int64_t requested_count = search->get_max_results();
    if (requested_count < 1 || requested_count > PFLobbyClientRequestedSearchResultCountUpperLimit) {
        return _make_error_signal(E_INVALIDARG, "invalid_search", "PlayFab lobby searches require max_results from 1 to 50.");
    }

    const CharString filter_utf8 = search->get_filter().strip_edges().utf8();
    const CharString sort_utf8 = search->get_order_by().strip_edges().utf8();
    uint32_t max_results = static_cast<uint32_t>(requested_count);
    PFLobbySearchConfiguration search_config = {};
    search_config.filterString = search->get_filter().strip_edges().is_empty() ? nullptr : filter_utf8.get_data();
    search_config.sortString = search->get_order_by().strip_edges().is_empty() ? nullptr : sort_utf8.get_data();
    search_config.clientSearchResultCount = &max_results;

    // The token is a secret: keep it out of every error message and log.
    PFLobbySearchFriendsFilter friends_filter = {};
    CharString xbox_token_utf8;
    const Ref<PlayFabLobbySearchFriendsFilter> requested_friends_filter = search->get_friends_filter();
    if (requested_friends_filter.is_valid()) {
        friends_filter.includeSteamFriends = requested_friends_filter->get_include_steam_friends();
        friends_filter.includeFacebookFriends = requested_friends_filter->get_include_facebook_friends();
        const String xbox_token = requested_friends_filter->get_xbox_friends_token().strip_edges();
        if (!xbox_token.is_empty()) {
            xbox_token_utf8 = xbox_token.utf8();
            friends_filter.includeXboxFriendsToken = xbox_token_utf8.get_data();
        }
        search_config.friendsFilter = &friends_filter;
    }
    Ref<PlayFabPendingSignal> pending_signal = _make_pending_signal();
    PendingOperation *operation = _create_pending_operation(0, pending_signal);

    HRESULT hr = PFMultiplayerFindLobbiesWithEntityHandle(
            m_handle,
            p_user->get_entity_handle(),
            &search_config,
            operation);
    if (FAILED(hr)) {
        _release_pending_operation(operation);
        Ref<PlayFabResult> result = multiplayer_hresult_error(hr, "Failed to start finding PlayFab lobbies.", "lobby_search_start_failed");
        pending_signal->complete_deferred(result);
    }

    return pending_signal->get_completed_signal();
}

Signal PlayFabMultiplayer::_set_lobby_properties_async(const Ref<PlayFabLobby> &p_lobby, const Dictionary &p_properties) {
    Ref<PlayFabLobbyUpdateConfig> update;
    update.instantiate();
    update->set_lobby_properties(p_properties);
    return _post_lobby_update_async(p_lobby, update, PlayFabLobby::PROPERTIES_UPDATED);
}

Signal PlayFabMultiplayer::_post_lobby_update_async(const Ref<PlayFabLobby> &p_lobby, const Ref<PlayFabLobbyUpdateConfig> &p_update,
        int64_t p_completion_kind) {
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, "shutting_down", "PlayFab Multiplayer operations cannot start while shutdown is in progress.");
    }
    if (!m_initialized || m_handle == nullptr) {
        return _make_error_signal(E_FAIL, "not_initialized", "PlayFab Multiplayer is not initialized. Call PlayFab.multiplayer.initialize_async() first.");
    }
    if (!p_lobby.is_valid() || p_lobby->get_native_handle() == nullptr || !p_lobby->get_local_user().is_valid()) {
        return _make_error_signal(E_INVALIDARG, "invalid_lobby", "PlayFabLobby.post_update_async requires a tracked PlayFabLobby with a local user.");
    }
    if (p_update.is_null()) {
        return _make_error_signal(E_INVALIDARG, "invalid_update", "PlayFabLobby.post_update_async requires a PlayFabLobbyUpdateConfig.");
    }
    if (p_update->is_empty()) {
        return _make_error_signal(E_INVALIDARG, "invalid_update", "PlayFabLobbyUpdateConfig has no fields set; set at least one field before posting an update.");
    }

    String error_message;
    StringPairList search_properties;
    StringPairList lobby_properties;
    if (p_update->has_search_properties() && !search_properties.assign(p_update->get_search_properties(), true, &error_message)) {
        return _make_error_signal(E_INVALIDARG, "invalid_properties", error_message);
    }
    if (p_update->has_lobby_properties() && !lobby_properties.assign(p_update->get_lobby_properties(), true, &error_message)) {
        return _make_error_signal(E_INVALIDARG, "invalid_properties", error_message);
    }

    LobbyDataUpdateStorage storage;
    PFLobbyDataUpdate lobby_update = {};

    if (p_update->has_membership_lock()) {
        const int64_t membership_lock = p_update->get_membership_lock();
        if (membership_lock != PlayFabLobby::MEMBERSHIP_LOCK_UNLOCKED && membership_lock != PlayFabLobby::MEMBERSHIP_LOCK_LOCKED) {
            return _make_error_signal(E_INVALIDARG, "invalid_update", "PlayFabLobbyUpdateConfig.membership_lock must be MEMBERSHIP_LOCK_UNLOCKED or MEMBERSHIP_LOCK_LOCKED.");
        }
        storage.membership_lock = membership_lock == PlayFabLobby::MEMBERSHIP_LOCK_LOCKED ? PFLobbyMembershipLock::Locked : PFLobbyMembershipLock::Unlocked;
        lobby_update.membershipLock = &storage.membership_lock;
    }

    if (p_update->has_access_policy()) {
        const int64_t access_policy = p_update->get_access_policy();
        if (access_policy != PlayFabLobbyConfig::ACCESS_POLICY_PUBLIC && access_policy != PlayFabLobbyConfig::ACCESS_POLICY_FRIENDS &&
                access_policy != PlayFabLobbyConfig::ACCESS_POLICY_PRIVATE) {
            return _make_error_signal(E_INVALIDARG, "invalid_update", "PlayFabLobbyUpdateConfig.access_policy must be ACCESS_POLICY_PUBLIC, ACCESS_POLICY_FRIENDS, or ACCESS_POLICY_PRIVATE.");
        }
        storage.access_policy = to_lobby_access_policy(access_policy);
        lobby_update.accessPolicy = &storage.access_policy;
    }

    if (p_update->has_max_member_count()) {
        // An out-of-range or below-occupancy capacity is a caller error, and
        // sending a shrink that would evict members would be worse than failing.
        const int64_t max_member_count = p_update->get_max_member_count();
        if (max_member_count < static_cast<int64_t>(PFLobbyMaxMemberCountLowerLimit) ||
                max_member_count > static_cast<int64_t>(PFLobbyMaxMemberCountUpperLimit)) {
            return _make_error_signal(E_INVALIDARG, "invalid_update",
                    vformat("PlayFabLobbyUpdateConfig.max_member_count must be between %d and %d.",
                            static_cast<int64_t>(PFLobbyMaxMemberCountLowerLimit),
                            static_cast<int64_t>(PFLobbyMaxMemberCountUpperLimit)));
        }
        if (max_member_count < p_lobby->get_member_count()) {
            return _make_error_signal(E_INVALIDARG, "invalid_update",
                    vformat("PlayFabLobbyUpdateConfig.max_member_count (%d) is below the lobby's current occupancy (%d).",
                            max_member_count, p_lobby->get_member_count()));
        }
        storage.max_member_count = static_cast<uint32_t>(max_member_count);
        lobby_update.maxMemberCount = &storage.max_member_count;
    }

    if (p_update->has_new_owner_entity_key()) {
        const Dictionary new_owner = p_update->get_new_owner_entity_key();
        const String new_owner_id = String(new_owner.get("id", String()));
        const String new_owner_type = String(new_owner.get("type", String()));
        if (new_owner_id.is_empty() || new_owner_type.is_empty()) {
            return _make_error_signal(E_INVALIDARG, "invalid_update", "PlayFabLobbyUpdateConfig.new_owner_entity_key requires non-empty \"id\" and \"type\" entries.");
        }
        storage.new_owner_id = new_owner_id.utf8();
        storage.new_owner_type = new_owner_type.utf8();
        storage.new_owner.id = storage.new_owner_id.get_data();
        storage.new_owner.type = storage.new_owner_type.get_data();
        lobby_update.newOwner = &storage.new_owner;
    }

    if (p_update->has_restrict_invites_to_lobby_owner()) {
        storage.restrict_invites_to_lobby_owner = p_update->get_restrict_invites_to_lobby_owner();
        lobby_update.restrictInvitesToLobbyOwner = &storage.restrict_invites_to_lobby_owner;
    }

    if (p_update->has_search_properties()) {
        lobby_update.searchPropertyCount = search_properties.count();
        lobby_update.searchPropertyKeys = search_properties.keys();
        lobby_update.searchPropertyValues = search_properties.values();
    }
    if (p_update->has_lobby_properties()) {
        lobby_update.lobbyPropertyCount = lobby_properties.count();
        lobby_update.lobbyPropertyKeys = lobby_properties.keys();
        lobby_update.lobbyPropertyValues = lobby_properties.values();
    }

    // No client-side owner precheck: most fields are owner-only, but the SDK
    // also permits a non-owner to claim `newOwner` depending on the lobby's
    // owner-migration policy. Let the service decide and surface its failure.
    Ref<PlayFabPendingSignal> pending_signal = _make_pending_signal();
    PendingOperation *operation = _create_pending_operation(p_completion_kind, pending_signal);
    operation->lobby = p_lobby;

    HRESULT hr = PFLobbyPostUpdateWithEntityHandle(
            p_lobby->get_native_handle(),
            p_lobby->get_local_user()->get_entity_handle(),
            &lobby_update,
            nullptr,
            operation);
    if (FAILED(hr)) {
        _release_pending_operation(operation);
        Ref<PlayFabResult> result = multiplayer_hresult_error(hr, "Failed to start updating the PlayFab lobby.", "lobby_update_start_failed");
        pending_signal->complete_deferred(result);
    }

    return pending_signal->get_completed_signal();
}

Signal PlayFabMultiplayer::_set_member_properties_async(const Ref<PlayFabLobby> &p_lobby, const Dictionary &p_properties) {
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, "shutting_down", "PlayFab Multiplayer operations cannot start while shutdown is in progress.");
    }
    if (!m_initialized || m_handle == nullptr) {
        return _make_error_signal(E_FAIL, "not_initialized", "PlayFab Multiplayer is not initialized. Call PlayFab.multiplayer.initialize_async() first.");
    }
    if (!p_lobby.is_valid() || p_lobby->get_native_handle() == nullptr || !p_lobby->get_local_user().is_valid()) {
        return _make_error_signal(E_INVALIDARG, "invalid_lobby", "PlayFabLobby.set_member_properties_async requires a tracked PlayFabLobby with a local user.");
    }

    String error_message;
    StringPairList member_properties;
    if (!member_properties.assign(p_properties, true, &error_message)) {
        return _make_error_signal(E_INVALIDARG, "invalid_properties", error_message);
    }

    PFLobbyMemberDataUpdate member_update = {};
    member_update.memberPropertyCount = member_properties.count();
    member_update.memberPropertyKeys = member_properties.keys();
    member_update.memberPropertyValues = member_properties.values();

    Ref<PlayFabPendingSignal> pending_signal = _make_pending_signal();
    PendingOperation *operation = _create_pending_operation(PlayFabLobby::MEMBER_UPDATED, pending_signal);
    operation->lobby = p_lobby;
    operation->local_member_property_update = p_properties;
    operation->has_local_member_property_update = true;

    HRESULT hr = PFLobbyPostUpdateWithEntityHandle(
            p_lobby->get_native_handle(),
            p_lobby->get_local_user()->get_entity_handle(),
            nullptr,
            &member_update,
            operation);
    if (FAILED(hr)) {
        _release_pending_operation(operation);
        Ref<PlayFabResult> result = multiplayer_hresult_error(hr, "Failed to start updating PlayFab lobby member properties.", "member_update_start_failed");
        pending_signal->complete_deferred(result);
    }

    return pending_signal->get_completed_signal();
}

Signal PlayFabMultiplayer::_leave_lobby_async(const Ref<PlayFabLobby> &p_lobby) {
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, "shutting_down", "PlayFab Multiplayer operations cannot start while shutdown is in progress.");
    }
    if (!m_initialized || m_handle == nullptr) {
        return _make_error_signal(E_FAIL, "not_initialized", "PlayFab Multiplayer is not initialized. Call PlayFab.multiplayer.initialize_async() first.");
    }
    if (!p_lobby.is_valid() || p_lobby->get_native_handle() == nullptr) {
        return _make_error_signal(E_INVALIDARG, "invalid_lobby", "PlayFabLobby.leave_async requires a tracked PlayFabLobby.");
    }

    Ref<PlayFabPendingSignal> pending_signal = _make_pending_signal();
#ifdef GODOT_PLAYFAB_TEST_HOOKS
    if (m_test_force_remove_fixture) {
        m_test_force_remove_signals.push_back(pending_signal);
    }
#endif
    PendingOperation *operation = _create_pending_operation(PlayFabLobby::MEMBER_REMOVED, pending_signal);
    operation->lobby = p_lobby;

    PFEntityHandle local_user_handle = p_lobby->get_local_user().is_valid() ? p_lobby->get_local_user()->get_entity_handle() : nullptr;
    HRESULT hr = PFLobbyLeaveWithEntityHandle(p_lobby->get_native_handle(), local_user_handle, operation);
    if (FAILED(hr)) {
        _release_pending_operation(operation);
        Ref<PlayFabResult> result = multiplayer_hresult_error(hr, "Failed to start leaving the PlayFab lobby.", "lobby_leave_start_failed");
        pending_signal->complete_deferred(result);
    }

    return pending_signal->get_completed_signal();
}

Signal PlayFabMultiplayer::_force_remove_lobby_member_async(const Ref<PlayFabLobby> &p_lobby, const Dictionary &p_target_entity_key, bool p_prevent_rejoin) {
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, "shutting_down", "PlayFab Multiplayer operations cannot start while shutdown is in progress.");
    }
    if (!m_initialized) {
        return _make_error_signal(E_FAIL, "not_initialized", "PlayFab Multiplayer is not initialized. Call PlayFab.multiplayer.initialize_async() first.");
    }
#ifdef GODOT_PLAYFAB_TEST_HOOKS
    if (m_handle == nullptr && !m_test_force_remove_fixture) {
        return _make_error_signal(E_FAIL, "not_initialized", "PlayFab Multiplayer is not initialized. Call PlayFab.multiplayer.initialize_async() first.");
    }
#else
    if (m_handle == nullptr) {
        return _make_error_signal(E_FAIL, "not_initialized", "PlayFab Multiplayer is not initialized. Call PlayFab.multiplayer.initialize_async() first.");
    }
#endif
    if (!p_lobby.is_valid() || p_lobby->get_native_handle() == nullptr) {
        return _make_error_signal(E_INVALIDARG, "invalid_lobby", "PlayFabLobby.force_remove_member_async requires a tracked PlayFabLobby.");
    }

    const Variant id_variant = p_target_entity_key.get("id", Variant());
    const Variant type_variant = p_target_entity_key.get("type", Variant());
    const bool id_is_string = id_variant.get_type() == Variant::STRING || id_variant.get_type() == Variant::STRING_NAME;
    const bool type_is_string = type_variant.get_type() == Variant::STRING || type_variant.get_type() == Variant::STRING_NAME;
    const String target_id = id_is_string ? String(id_variant).strip_edges() : String();
    const String target_type = type_is_string ? String(type_variant).strip_edges() : String();
    if (target_id.is_empty() || target_type.is_empty()) {
        return _make_error_signal(E_INVALIDARG, "invalid_target", "force_remove_member_async requires a target entity key with non-empty String id and type values.");
    }
    const Ref<PlayFabUser> local_user = p_lobby->get_local_user();
    if (local_user.is_valid()) {
        const Dictionary local_key = local_user->get_entity_key();
        if (String(local_key.get("id", String())) == target_id && String(local_key.get("type", String())) == target_type) {
            return _make_error_signal(E_INVALIDARG, "invalid_target", "force_remove_member_async cannot remove the local member. Use leave_async() instead.");
        }
    }

    Ref<PlayFabPendingSignal> pending_signal = _make_pending_signal();
    PendingOperation *operation = _create_pending_operation(PlayFabLobby::MEMBER_REMOVED, pending_signal);
    operation->lobby = p_lobby;
    operation->target_entity_id = std::string(target_id.utf8().get_data());
    operation->target_entity_type = std::string(target_type.utf8().get_data());

    PFEntityKey target_key = {};
    target_key.id = operation->target_entity_id.c_str();
    target_key.type = operation->target_entity_type.c_str();
    // No client-side owner check: ownership can change while the request is
    // in flight, so the service decides and the completion reports the result.
    HRESULT hr = S_OK;
#ifdef GODOT_PLAYFAB_TEST_HOOKS
    if (m_test_force_remove_fixture) {
        ++m_test_force_remove_starts;
        m_test_force_remove_prevent_rejoin = p_prevent_rejoin;
        hr = m_test_force_remove_start_hresult;
    } else
#endif
    {
        hr = PFLobbyForceRemoveMember(p_lobby->get_native_handle(), &target_key, p_prevent_rejoin, operation);
    }
    if (FAILED(hr)) {
        _release_pending_operation(operation);
        Ref<PlayFabResult> result = multiplayer_hresult_error(hr, "Failed to start removing the PlayFab lobby member.", "lobby_force_remove_start_failed");
        pending_signal->complete_deferred(result);
    }

    return pending_signal->get_completed_signal();
}

Signal PlayFabMultiplayer::create_match_ticket_async(const Ref<PlayFabUser> &p_user, const Ref<PlayFabMatchmakingTicketConfig> &p_config) {
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, "shutting_down", "PlayFab Multiplayer operations cannot start while shutdown is in progress.");
    }
    if (!m_initialized || m_handle == nullptr) {
        return _make_error_signal(E_FAIL, "not_initialized", "PlayFab Multiplayer is not initialized. Call PlayFab.multiplayer.initialize_async() first.");
    }
    if (p_config.is_null()) {
        return _make_error_signal(E_INVALIDARG, "invalid_match_ticket_config", "create_match_ticket_async requires a PlayFabMatchmakingTicketConfig.");
    }
    if (p_config->get_queue_name().strip_edges().is_empty()) {
        return _make_error_signal(E_INVALIDARG, "invalid_match_ticket_config", "Matchmaking ticket configs require a non-empty queue_name.");
    }
    if (p_config->get_timeout_seconds() <= 0) {
        return _make_error_signal(E_INVALIDARG, "invalid_match_ticket_config", "Matchmaking ticket configs require timeout_seconds greater than zero.");
    }

    String error_message;
    if (!validate_user_entity_handle(p_user, &error_message)) {
        return _make_error_signal(E_INVALIDARG, "invalid_user", error_message);
    }

    MatchmakingLocalMemberStorage local_members;
    if (!local_members.assign(p_user, p_config->get_members(), &error_message)) {
        return _make_error_signal(E_INVALIDARG, "invalid_match_ticket_member", error_message);
    }

    MatchmakingEntityKeyStorage members_to_match_with;
    if (!members_to_match_with.assign(p_config->get_members_to_match_with(), local_members.entity_keys(), &error_message)) {
        return _make_error_signal(E_INVALIDARG, "invalid_match_ticket_config", error_message);
    }

    const CharString queue_name_utf8 = p_config->get_queue_name().strip_edges().utf8();
    PFMatchmakingTicketConfiguration ticket_config = {};
    ticket_config.queueName = queue_name_utf8.get_data();
    ticket_config.timeoutInSeconds = static_cast<uint32_t>(p_config->get_timeout_seconds());
    ticket_config.membersToMatchWithCount = members_to_match_with.count();
    ticket_config.membersToMatchWith = members_to_match_with.values();

    PFMatchmakingTicketHandle ticket_handle = nullptr;
    HRESULT hr = PFMultiplayerCreateMatchmakingTicketWithEntityHandles(
            m_handle,
            local_members.count(),
            local_members.users(),
            local_members.attributes(),
            &ticket_config,
            nullptr,
            &ticket_handle);
    if (FAILED(hr)) {
        Ref<PlayFabResult> result = multiplayer_hresult_error(hr, "Failed to start creating the PlayFab matchmaking ticket.", "match_ticket_create_start_failed");
        Ref<PlayFabPendingSignal> pending_signal = _make_pending_signal();
        pending_signal->complete_deferred(result);
        return pending_signal->get_completed_signal();
    }

    Ref<PlayFabMatchTicket> ticket;
    ticket.instantiate();
    ticket->set_owner(this);
    ticket->adopt_handle(ticket_handle, p_config->get_queue_name().strip_edges(), local_members.user_members());
    ticket->refresh_snapshot();
    _track_ticket(ticket);

    Ref<PlayFabPendingSignal> pending_signal = _make_pending_signal();
    PendingOperation *operation = _create_pending_operation(PlayFabMatchTicket::CREATED, pending_signal);
    operation->ticket = ticket;
    _complete_match_ticket_create_if_ready(ticket, true);
    return pending_signal->get_completed_signal();
}

Signal PlayFabMultiplayer::join_match_ticket_async(
        const Ref<PlayFabUser> &p_user,
        const String &p_ticket_id,
        const String &p_queue_name,
        const Array &p_local_members) {
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, "shutting_down", "PlayFab Multiplayer operations cannot start while shutdown is in progress.");
    }
    if (!m_initialized || m_handle == nullptr) {
        return _make_error_signal(E_FAIL, "not_initialized", "PlayFab Multiplayer is not initialized. Call PlayFab.multiplayer.initialize_async() first.");
    }
    if (p_ticket_id.strip_edges().is_empty()) {
        return _make_error_signal(E_INVALIDARG, "invalid_join_match_ticket", "join_match_ticket_async requires a non-empty ticket_id.");
    }
    if (p_queue_name.strip_edges().is_empty()) {
        return _make_error_signal(E_INVALIDARG, "invalid_join_match_ticket", "join_match_ticket_async requires a non-empty queue_name.");
    }

    String error_message;
    if (!validate_user_entity_handle(p_user, &error_message)) {
        return _make_error_signal(E_INVALIDARG, "invalid_user", error_message);
    }

    MatchmakingLocalMemberStorage local_members;
    if (!local_members.assign(p_user, p_local_members, &error_message)) {
        return _make_error_signal(E_INVALIDARG, "invalid_match_ticket_member", error_message);
    }

    const CharString ticket_id_utf8 = p_ticket_id.strip_edges().utf8();
    const CharString queue_name_utf8 = p_queue_name.strip_edges().utf8();
    PFMatchmakingTicketHandle ticket_handle = nullptr;
    HRESULT hr = PFMultiplayerJoinMatchmakingTicketFromIdWithEntityHandles(
            m_handle,
            local_members.count(),
            local_members.users(),
            local_members.attributes(),
            ticket_id_utf8.get_data(),
            queue_name_utf8.get_data(),
            nullptr,
            &ticket_handle);
    if (FAILED(hr)) {
        Ref<PlayFabResult> result = multiplayer_hresult_error(hr, "Failed to start joining the PlayFab matchmaking ticket.", "match_ticket_join_start_failed");
        Ref<PlayFabPendingSignal> pending_signal = _make_pending_signal();
        pending_signal->complete_deferred(result);
        return pending_signal->get_completed_signal();
    }

    Ref<PlayFabMatchTicket> ticket;
    ticket.instantiate();
    ticket->set_owner(this);
    ticket->adopt_handle(ticket_handle, p_queue_name.strip_edges(), local_members.user_members());
    ticket->refresh_snapshot();
    _track_ticket(ticket);

    Ref<PlayFabPendingSignal> pending_signal = _make_pending_signal();
    PendingOperation *operation = _create_pending_operation(PENDING_MATCH_TICKET_JOIN, pending_signal);
    operation->ticket = ticket;
    _complete_match_ticket_join_if_ready(ticket, true);
    return pending_signal->get_completed_signal();
}

Signal PlayFabMultiplayer::_cancel_match_ticket_async(const Ref<PlayFabMatchTicket> &p_ticket) {
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, "shutting_down", "PlayFab Multiplayer operations cannot start while shutdown is in progress.");
    }
    bool test_fixture = false;
#ifdef GODOT_PLAYFAB_TEST_HOOKS
    test_fixture = m_test_matchmaking_fixture;
#endif
    if (!m_initialized || (m_handle == nullptr && !test_fixture)) {
        return _make_error_signal(E_FAIL, "not_initialized", "PlayFab Multiplayer is not initialized. Call PlayFab.multiplayer.initialize_async() first.");
    }
    if (!p_ticket.is_valid() || p_ticket->get_native_handle() == nullptr ||
            p_ticket->m_completion_received) {
        return _make_error_signal(E_INVALIDARG, "invalid_match_ticket", "PlayFabMatchTicket.cancel_async requires a tracked PlayFabMatchTicket.");
    }

    PendingOperation *existing_operation = _find_pending_ticket_operation(p_ticket, PlayFabMatchTicket::CANCELLED);
    if (existing_operation != nullptr) {
        return existing_operation->pending_signal->get_completed_signal();
    }

    Ref<PlayFabPendingSignal> pending_signal = _make_pending_signal();
    if (!p_ticket->is_complete()) {
        HRESULT hr = _start_match_ticket_cancel(p_ticket);
        if (FAILED(hr)) {
            Ref<PlayFabResult> result = multiplayer_hresult_error(hr, "Failed to start cancelling the PlayFab matchmaking ticket.", "match_ticket_cancel_start_failed");
            pending_signal->complete_deferred(result);
            return pending_signal->get_completed_signal();
        }
    }

    PendingOperation *operation = _create_pending_operation(PlayFabMatchTicket::CANCELLED, pending_signal);
    operation->ticket = p_ticket;
    return pending_signal->get_completed_signal();
}

Signal PlayFabMultiplayer::_refresh_match_ticket_async(const Ref<PlayFabMatchTicket> &p_ticket) {
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, "shutting_down", "PlayFab Multiplayer operations cannot start while shutdown is in progress.");
    }
    if (!m_initialized || m_handle == nullptr) {
        return _make_error_signal(E_FAIL, "not_initialized", "PlayFab Multiplayer is not initialized. Call PlayFab.multiplayer.initialize_async() first.");
    }
    if (!p_ticket.is_valid() || p_ticket->get_native_handle() == nullptr) {
        return _make_error_signal(E_INVALIDARG, "invalid_match_ticket", "PlayFabMatchTicket.refresh_async requires a tracked PlayFabMatchTicket.");
    }

    Ref<PlayFabPendingSignal> pending_signal = _make_pending_signal();
    HRESULT hr = p_ticket->refresh_snapshot();
    if (FAILED(hr)) {
        Ref<PlayFabResult> result = multiplayer_hresult_error(hr, "Failed to refresh the PlayFab matchmaking ticket.", "match_ticket_refresh_failed");
        pending_signal->complete_deferred(result);
    } else {
        pending_signal->complete_deferred(PlayFabResult::ok_result(p_ticket));
    }
    return pending_signal->get_completed_signal();
}

Array PlayFabMultiplayer::get_lobbies() const {
    Array lobbies;
    for (const Ref<PlayFabLobby> &lobby : m_lobbies) {
        if (lobby.is_valid() && !lobby->is_disconnected()) {
            lobbies.push_back(lobby);
        }
    }
    return lobbies;
}

Ref<PlayFabLobby> PlayFabMultiplayer::get_lobby(const String &p_lobby_id) const {
    for (const Ref<PlayFabLobby> &lobby : m_lobbies) {
        if (lobby.is_valid() && lobby->get_lobby_id() == p_lobby_id) {
            return lobby;
        }
    }
    return Ref<PlayFabLobby>();
}

Array PlayFabMultiplayer::get_match_tickets() const {
    Array tickets;
    for (const Ref<PlayFabMatchTicket> &ticket : m_tickets) {
        if (ticket.is_valid() && !ticket->is_destroyed() && !ticket->get_ticket_id().is_empty()) {
            tickets.push_back(ticket);
        }
    }
    return tickets;
}

#ifdef GODOT_PLAYFAB_TEST_HOOKS
void PlayFabMultiplayer::_test_set_cleanup_failure(bool p_fail) {
    ERR_FAIL_COND(m_owner != nullptr || m_handle != nullptr);
    m_test_cleanup_failure = p_fail;
}

Ref<PlayFabLobby> PlayFabMultiplayer::_test_begin_force_remove_fixture(const Dictionary &p_local_entity_key) {
    ERR_FAIL_COND_V_MSG(
            m_owner != nullptr || m_handle != nullptr || m_initialized || m_processing_state_changes ||
                    !m_lobbies.empty() || !m_pending_operations.empty() || !m_pending_operations_deferred_delete.empty(),
            Ref<PlayFabLobby>(),
            "Force-remove fixtures require an idle, detached PlayFabMultiplayer service.");
    ERR_FAIL_COND_V_MSG(
            String(p_local_entity_key.get("id", String())).is_empty() ||
                    String(p_local_entity_key.get("type", String())).is_empty(),
            Ref<PlayFabLobby>(),
            "Force-remove fixtures require a local entity key.");

    m_test_force_remove_fixture = true;
    m_test_force_remove_start_hresult = S_OK;
    m_test_force_remove_starts = 0;
    m_test_force_remove_prevent_rejoin = false;
    m_initialized = true;
    m_shutting_down = false;
    ++m_dispatch_generation;

    Ref<PlayFabUser> local_user;
    local_user.instantiate();
    local_user->_test_set_entity_key(p_local_entity_key);

    Ref<PlayFabLobby> lobby;
    lobby.instantiate();
    lobby->set_owner(this);
    lobby->adopt_handle(
            reinterpret_cast<PFLobbyHandle>(&m_test_force_remove_lobby_handle_storage),
            local_user);
    Dictionary remote_entity_key;
    remote_entity_key["id"] = "remote-member";
    remote_entity_key["type"] = "title_player_account";
    lobby->_test_seed_local_member(remote_entity_key, Dictionary());
    _track_lobby(lobby);
    return lobby;
}

void PlayFabMultiplayer::_test_set_force_remove_start_hresult(int64_t p_hresult) {
    ERR_FAIL_COND(!m_test_force_remove_fixture);
    m_test_force_remove_start_hresult = static_cast<HRESULT>(static_cast<uint32_t>(p_hresult));
}

Dictionary PlayFabMultiplayer::_test_force_remove_snapshot() const {
    Dictionary result;
    result["starts"] = m_test_force_remove_starts;
    result["prevent_rejoin"] = m_test_force_remove_prevent_rejoin;
    result["pending"] = _test_pending_operation_count();
    return result;
}

void PlayFabMultiplayer::_test_force_remove_member_removed(
        const Ref<PlayFabLobby> &p_lobby,
        const Dictionary &p_entity_key) {
    ERR_FAIL_COND_MSG(!m_test_force_remove_fixture, "Force-remove state changes require an active fixture.");
    ERR_FAIL_COND_MSG(p_lobby.is_null() || p_lobby->get_native_handle() == nullptr,
            "Force-remove state changes require a live fixture lobby.");

    const std::string entity_id = String(p_entity_key.get("id", String())).utf8().get_data();
    const std::string entity_type = String(p_entity_key.get("type", String())).utf8().get_data();
    PFLobbyMemberRemovedStateChange change = {};
    change.stateChangeType = PFLobbyStateChangeType::MemberRemoved;
    change.lobby = p_lobby->get_native_handle();
    change.member.id = entity_id.c_str();
    change.member.type = entity_type.c_str();
    _process_lobby_member_removed(&change);
}

void PlayFabMultiplayer::_test_force_remove_member_completed(
        const Ref<PlayFabLobby> &p_lobby,
        int64_t p_hresult) {
    ERR_FAIL_COND_MSG(!m_test_force_remove_fixture, "Force-remove state changes require an active fixture.");
    ERR_FAIL_COND_MSG(p_lobby.is_null() || p_lobby->get_native_handle() == nullptr,
            "Force-remove state changes require a live fixture lobby.");

    PendingOperation *operation = nullptr;
    for (PendingOperation *candidate : m_pending_operations) {
        if (candidate != nullptr && candidate->kind == PlayFabLobby::MEMBER_REMOVED &&
                candidate->lobby == p_lobby) {
            operation = candidate;
            break;
        }
    }
    ERR_FAIL_COND_MSG(operation == nullptr, "Force-remove completion requires a pending operation.");

    PFLobbyForceRemoveMemberCompletedStateChange change = {};
    change.stateChangeType = PFLobbyStateChangeType::ForceRemoveMemberCompleted;
    change.lobby = p_lobby->get_native_handle();
    change.result = static_cast<HRESULT>(static_cast<uint32_t>(p_hresult));
    change.targetMember.id = operation->target_entity_id.c_str();
    change.targetMember.type = operation->target_entity_type.c_str();
    change.asyncContext = operation;
    _process_force_remove_member_completed(&change);
}

Signal PlayFabMultiplayer::_test_enqueue_shutdown_pending() {
    Ref<PlayFabPendingSignal> pending_signal = _make_pending_signal();
    _create_pending_operation(0, pending_signal);
    return pending_signal->get_completed_signal();
}

int64_t PlayFabMultiplayer::_test_pending_operation_count() const {
    return static_cast<int64_t>(m_pending_operations.size() + m_pending_operations_deferred_delete.size());
}

int64_t PlayFabMultiplayer::_test_join_match_ticket_readiness(int64_t p_status) const {
    return static_cast<int64_t>(match_ticket_join_readiness(p_status));
}

Dictionary PlayFabMultiplayer::_test_begin_match_ticket(const String &p_operation, const Dictionary &p_snapshot) {
    ERR_FAIL_COND_V_MSG(
            m_owner != nullptr || m_handle != nullptr || m_initialized || m_processing_state_changes ||
                    !m_tickets.empty() || !m_pending_operations.empty() || !m_pending_operations_deferred_delete.empty(),
            Dictionary(),
            "Match-ticket fixtures require an idle, detached PlayFabMultiplayer service.");
    ERR_FAIL_COND_V_MSG(
            p_operation != "tracked" && p_operation != "create" && p_operation != "join",
            Dictionary(),
            "Match-ticket fixture operation must be tracked, create, or join.");
    ERR_FAIL_COND_V_MSG(
            !p_snapshot.has("status") || !p_snapshot.has("ticket_id"),
            Dictionary(),
            "Match-ticket fixture snapshots require status and ticket_id.");

    m_test_matchmaking_fixture = true;
    m_test_match_ticket_cancel_result = S_OK;
    m_test_match_ticket_cancel_starts = 0;
    m_test_match_ticket_destroys = 0;
    m_initialized = true;
    m_shutting_down = false;
    ++m_dispatch_generation;

    Ref<PlayFabMatchTicket> ticket;
    ticket.instantiate();
    ticket->set_owner(this);
    ticket->m_test_match_ticket = true;
    ticket->m_test_next_native_snapshot = p_snapshot.duplicate();
    ticket->adopt_handle(
            reinterpret_cast<PFMatchmakingTicketHandle>(&ticket->m_test_handle_storage),
            "offline-queue",
            Array());
    ERR_FAIL_COND_V_MSG(
            FAILED(ticket->refresh_snapshot()),
            Dictionary(),
            "Match-ticket fixture failed to apply its initial native snapshot.");
    _track_ticket(ticket);

    Dictionary result;
    result["ticket"] = ticket;
    result["completion"] = Variant();

    if (p_operation == "create" || p_operation == "join") {
        Ref<PlayFabPendingSignal> pending_signal = _make_pending_signal();
        PendingOperation *operation = _create_pending_operation(
                p_operation == "create" ? PlayFabMatchTicket::CREATED : PENDING_MATCH_TICKET_JOIN,
                pending_signal);
        operation->ticket = ticket;
        if (p_operation == "create") {
            _complete_match_ticket_create_if_ready(ticket, true);
        } else {
            _complete_match_ticket_join_if_ready(ticket, true);
        }
        result["completion"] = pending_signal->get_completed_signal();
    }

    return result;
}

void PlayFabMultiplayer::_test_matchmaking_batch(const Array &p_changes, int64_t p_finish_hresult) {
    ERR_FAIL_COND_MSG(!m_test_matchmaking_fixture || m_processing_state_changes,
            "Match-ticket fixture batches require an active fixture outside state processing.");

    for (int64_t i = 0; i < p_changes.size(); ++i) {
        ERR_FAIL_COND_MSG(p_changes[i].get_type() != Variant::DICTIONARY,
                "Match-ticket fixture batch entries must be dictionaries.");
        Dictionary input = p_changes[i];
        const String type = String(input.get("type", String()));
        ERR_FAIL_COND_MSG(type != "status" && type != "completed",
                "Match-ticket fixture batch type must be status or completed.");
        ERR_FAIL_COND_MSG(!input.has("ticket") || !input.has("snapshot"),
                "Match-ticket fixture batch entries require ticket and snapshot.");
        ERR_FAIL_COND_MSG(input["snapshot"].get_type() != Variant::DICTIONARY,
                "Match-ticket fixture snapshots must be dictionaries.");
        Dictionary snapshot = input["snapshot"];
        ERR_FAIL_COND_MSG(!snapshot.has("status") || !snapshot.has("ticket_id"),
                "Match-ticket fixture snapshots require status and ticket_id.");
        ERR_FAIL_COND_MSG(type == "completed" && !input.has("hresult"),
                "Completed match-ticket fixture entries require hresult.");
        Ref<PlayFabMatchTicket> ticket = input["ticket"];
        ERR_FAIL_COND_MSG(
                ticket.is_null() || !ticket->m_test_match_ticket || ticket->m_owner != this,
                "Match-ticket fixture entries require a ticket owned by this service.");
    }

    m_processing_state_changes = true;
    std::vector<Ref<PlayFabMatchTicket>> terminal_tickets;
    for (int64_t i = 0; i < p_changes.size(); ++i) {
        Dictionary input = p_changes[i];
        const String type = String(input.get("type", String()));
        Ref<PlayFabMatchTicket> ticket = input["ticket"];
        ticket->m_test_next_native_snapshot = Dictionary(input["snapshot"]).duplicate();
        PFMatchmakingTicketHandle ticket_handle =
                reinterpret_cast<PFMatchmakingTicketHandle>(&ticket->m_test_handle_storage);

        if (type == "status") {
            PFMatchmakingTicketStatusChangedStateChange change = {};
            change.stateChangeType = PFMatchmakingStateChangeType::TicketStatusChanged;
            change.ticket = ticket_handle;
            _process_matchmaking_state_change(&change, terminal_tickets);
        } else {
            PFMatchmakingTicketCompletedStateChange change = {};
            change.stateChangeType = PFMatchmakingStateChangeType::TicketCompleted;
            change.ticket = ticket_handle;
            change.result = static_cast<HRESULT>(static_cast<uint32_t>(int64_t(input["hresult"])));
            _process_matchmaking_state_change(&change, terminal_tickets);
        }
    }

    _finish_matchmaking_batch(
            static_cast<HRESULT>(static_cast<uint32_t>(p_finish_hresult)),
            terminal_tickets);
    m_processing_state_changes = false;
    if (m_shutdown_deferred_until_dispatch_complete) {
        shutdown();
    }
}

void PlayFabMultiplayer::_test_set_match_ticket_cancel_result(int64_t p_hresult) {
    ERR_FAIL_COND(!m_test_matchmaking_fixture);
    m_test_match_ticket_cancel_result = static_cast<HRESULT>(static_cast<uint32_t>(p_hresult));
}

Dictionary PlayFabMultiplayer::_test_matchmaking_snapshot(const Ref<PlayFabMatchTicket> &p_ticket) const {
    Dictionary result;
    result["tracked"] = p_ticket.is_valid() &&
            std::find(m_tickets.begin(), m_tickets.end(), p_ticket) != m_tickets.end();

    int64_t pending = 0;
    for (PendingOperation *operation : m_pending_operations) {
        if (operation != nullptr && operation->ticket == p_ticket) {
            ++pending;
        }
    }
    for (PendingOperation *operation : m_pending_operations_deferred_delete) {
        if (operation != nullptr && operation->ticket == p_ticket) {
            ++pending;
        }
    }

    result["pending"] = pending;
    result["native_handle_live"] = p_ticket.is_valid() && p_ticket->get_native_handle() != nullptr;
    result["completion_received"] = p_ticket.is_valid() && p_ticket->m_completion_received;
    result["cancel_starts"] = m_test_match_ticket_cancel_starts;
    result["ticket_destroys"] = m_test_match_ticket_destroys;
    return result;
}
#endif

void PlayFabMultiplayer::_emit_lobby_change(
        int64_t p_kind,
        const Ref<PlayFabLobby> &p_lobby,
        const Ref<PlayFabResult> &p_result,
        const Ref<PlayFabLobbyMember> &p_member,
        const Dictionary &p_properties,
        int64_t p_reason) {
    // Defense in depth: member-scoped kinds with a successful result must
    // carry a non-null member, or the listener will null-deref on
    // `change.member.<anything>`. Surface this loud-fail in dev rather than
    // silently emitting a malformed payload — the duplicate-emit bug in
    // LeaveLobbyCompleted and the use-after-free bugs in JoinLobbyCompleted /
    // PostUpdateCompleted both manifested as null-member emits that the
    // sample crashed on. A failed result legitimately has a null member
    // (e.g. JoinLobbyCompleted with FAILED result was never a member event).
    if (p_member.is_null() && p_result.is_valid() && p_result->is_ok() &&
            (p_kind == PlayFabLobby::MEMBER_ADDED || p_kind == PlayFabLobby::MEMBER_UPDATED || p_kind == PlayFabLobby::MEMBER_REMOVED)) {
        WARN_PRINT(vformat("PlayFabMultiplayer: emitting member-scoped lobby state change (kind=%d) with null member; listeners expecting change.member will fail. This is a regression in the dispatcher.", p_kind));
    }

    Ref<PlayFabLobbyStateChange> lobby_change;
    lobby_change.instantiate();
    Ref<RefCounted> lobby_ref = p_lobby;
    lobby_change->set_values(p_kind, lobby_ref, p_result);
    if (p_member.is_valid()) {
        lobby_change->set_member(p_member);
    }
    if (!p_properties.is_empty()) {
        lobby_change->set_properties(p_properties);
    }
    lobby_change->set_reason(p_reason);
    if (p_lobby.is_valid()) {
        p_lobby->emit_signal("state_changed", lobby_change);
    }

    Ref<PlayFabMultiplayerStateChange> service_change;
    service_change.instantiate();
    service_change->set_values(p_kind, lobby_ref, Ref<RefCounted>(), p_result);
    if (!p_properties.is_empty()) {
        service_change->set_properties(p_properties);
    }
    emit_signal("state_changed", service_change);
}

void PlayFabMultiplayer::_emit_ticket_change(
        int64_t p_kind,
        const Ref<PlayFabMatchTicket> &p_ticket,
        const Ref<PlayFabResult> &p_result,
        int64_t p_status,
        const String &p_match_id,
        const String &p_arranged_lobby_connection_string) {
    Ref<PlayFabMatchTicketStateChange> ticket_change;
    ticket_change.instantiate();
    Ref<RefCounted> ticket_ref = p_ticket;
    ticket_change->set_values(p_kind, ticket_ref, p_result, p_status, p_match_id, p_arranged_lobby_connection_string);
    if (p_ticket.is_valid()) {
        p_ticket->emit_signal("state_changed", ticket_change);
    }

    Ref<PlayFabMultiplayerStateChange> service_change;
    service_change.instantiate();
    service_change->set_values(p_kind, Ref<RefCounted>(), ticket_ref, p_result);
    emit_signal("state_changed", service_change);
}

void PlayFabMultiplayer::_process_lobby_member_removed(const PFLobbyMemberRemovedStateChange *p_change) {
    Ref<PlayFabLobby> lobby = _find_lobby(p_change->lobby);
    if (!lobby.is_valid()) {
        return;
    }

    Ref<PlayFabLobbyMember> removed_member = lobby->find_member(entity_key_to_dictionary(&p_change->member));
#ifdef GODOT_PLAYFAB_TEST_HOOKS
    if (!m_test_force_remove_fixture)
#endif
    {
        lobby->refresh_snapshot();
    }
    _emit_lobby_change(
            PlayFabLobby::MEMBER_REMOVED,
            lobby,
            PlayFabResult::ok_result(),
            removed_member,
            Dictionary(),
            from_member_removed_reason(p_change->reason));
}

void PlayFabMultiplayer::_process_force_remove_member_completed(
        const PFLobbyForceRemoveMemberCompletedStateChange *p_change) {
    PendingOperation *operation = static_cast<PendingOperation *>(p_change->asyncContext);
    Ref<PlayFabLobby> lobby = operation != nullptr ? operation->lobby : _find_lobby(p_change->lobby);
#ifdef GODOT_PLAYFAB_TEST_HOOKS
    if (!m_test_force_remove_fixture)
#endif
    {
        // The member leaves the snapshot only through the native MemberRemoved
        // change, never optimistically on operation completion.
        if (lobby.is_valid() && lobby->get_native_handle() != nullptr) {
            lobby->refresh_snapshot();
        }
    }
    Dictionary data;
    data["target_entity_key"] = entity_key_to_dictionary(&p_change->targetMember);
    Ref<PlayFabResult> result = SUCCEEDED(p_change->result)
            ? PlayFabResult::ok_result(lobby)
            : multiplayer_hresult_error(p_change->result, "PlayFab lobby member removal failed.", "lobby_force_remove_failed", data);
    _complete_pending_operation(operation, result);
}

int PlayFabMultiplayer::_dispatch_lobby_state_changes() {
    uint32_t state_change_count = 0;
    const PFLobbyStateChange *const *state_changes = nullptr;
    HRESULT hr = PFMultiplayerStartProcessingLobbyStateChanges(m_handle, &state_change_count, &state_changes);
    if (FAILED(hr)) {
        Ref<PlayFabResult> result = multiplayer_hresult_error(hr, "Failed to process PlayFab lobby state changes.", "lobby_state_processing_failed");
        emit_signal("multiplayer_error", result);
        return 0;
    }

    for (uint32_t i = 0; i < state_change_count; ++i) {
        const PFLobbyStateChange *state_change = state_changes[i];
        if (state_change == nullptr) {
            continue;
        }

        switch (state_change->stateChangeType) {
            case PFLobbyStateChangeType::CreateAndJoinLobbyCompleted: {
                const auto *change = static_cast<const PFLobbyCreateAndJoinLobbyCompletedStateChange *>(state_change);
                const bool succeeded = SUCCEEDED(change->result);
                PendingOperation *operation = static_cast<PendingOperation *>(change->asyncContext);
                Ref<PlayFabLobby> lobby = operation != nullptr ? operation->lobby : _find_lobby(change->lobby);
                if (lobby.is_valid() && lobby->get_native_handle() == nullptr && change->lobby != nullptr) {
                    lobby->adopt_handle(change->lobby, operation != nullptr ? operation->user : Ref<PlayFabUser>());
                    _track_lobby(lobby);
                }
                if (lobby.is_valid() && succeeded) {
                    lobby->refresh_snapshot();
                    if (operation != nullptr && operation->has_local_member_property_update && operation->replace_local_member_properties) {
                        lobby->replace_local_member_properties(operation->local_member_property_update);
                    }
                }
                Ref<PlayFabResult> result = succeeded ? PlayFabResult::ok_result(lobby) : multiplayer_hresult_error(change->result, "PlayFab lobby creation failed.", "lobby_create_failed");
                if (!succeeded && lobby.is_valid()) {
                    _untrack_lobby(lobby);
                    lobby->mark_disconnected();
                }
                _complete_pending_operation(operation, result);
                _emit_lobby_change(PlayFabLobby::PROPERTIES_UPDATED, lobby, result);
            } break;
            case PFLobbyStateChangeType::JoinLobbyCompleted: {
                const auto *change = static_cast<const PFLobbyJoinLobbyCompletedStateChange *>(state_change);
                const bool succeeded = SUCCEEDED(change->result);
                PendingOperation *operation = static_cast<PendingOperation *>(change->asyncContext);
                Ref<PlayFabLobby> lobby = operation != nullptr ? operation->lobby : _find_lobby(change->lobby);
                if (lobby.is_valid() && lobby->get_native_handle() == nullptr && change->lobby != nullptr) {
                    lobby->adopt_handle(change->lobby, operation != nullptr ? operation->user : Ref<PlayFabUser>());
                    _track_lobby(lobby);
                }
                if (lobby.is_valid() && succeeded) {
                    lobby->refresh_snapshot();
                    if (operation != nullptr && operation->has_local_member_property_update && operation->replace_local_member_properties) {
                        lobby->replace_local_member_properties(operation->local_member_property_update);
                    }
                }
                Ref<PlayFabResult> result = succeeded ? PlayFabResult::ok_result(lobby) : multiplayer_hresult_error(change->result, "PlayFab lobby join failed.", "lobby_join_failed");
                Ref<PlayFabLobbyMember> joined_member;
                if (succeeded && lobby.is_valid() && operation != nullptr && operation->user.is_valid()) {
                    joined_member = lobby->find_member(operation->user->get_entity_key());
                }
                if (!succeeded && lobby.is_valid()) {
                    _untrack_lobby(lobby);
                    lobby->mark_disconnected();
                }
                _complete_pending_operation(operation, result);
                _emit_lobby_change(PlayFabLobby::MEMBER_ADDED, lobby, result, joined_member);
            } break;
            case PFLobbyStateChangeType::JoinArrangedLobbyCompleted: {
                const auto *change = static_cast<const PFLobbyJoinArrangedLobbyCompletedStateChange *>(state_change);
                const bool succeeded = SUCCEEDED(change->result);
                PendingOperation *operation = static_cast<PendingOperation *>(change->asyncContext);
                Ref<PlayFabLobby> lobby = operation != nullptr ? operation->lobby : _find_lobby(change->lobby);
                if (lobby.is_valid() && lobby->get_native_handle() == nullptr && change->lobby != nullptr) {
                    lobby->adopt_handle(change->lobby, operation != nullptr ? operation->user : Ref<PlayFabUser>());
                    _track_lobby(lobby);
                }
                if (lobby.is_valid() && succeeded) {
                    lobby->refresh_snapshot();
                    if (operation != nullptr && operation->has_local_member_property_update && operation->replace_local_member_properties) {
                        lobby->replace_local_member_properties(operation->local_member_property_update);
                    }
                }
                Ref<PlayFabResult> result = succeeded ? PlayFabResult::ok_result(lobby) : multiplayer_hresult_error(change->result, "PlayFab arranged lobby join failed.", "arranged_lobby_join_failed");
                Ref<PlayFabLobbyMember> joined_member;
                if (succeeded && lobby.is_valid() && operation != nullptr && operation->user.is_valid()) {
                    joined_member = lobby->find_member(operation->user->get_entity_key());
                }
                if (!succeeded && lobby.is_valid()) {
                    _untrack_lobby(lobby);
                    lobby->mark_disconnected();
                }
                _complete_pending_operation(operation, result);
                _emit_lobby_change(PlayFabLobby::MEMBER_ADDED, lobby, result, joined_member);
            } break;
            case PFLobbyStateChangeType::FindLobbiesCompleted: {
                const auto *change = static_cast<const PFLobbyFindLobbiesCompletedStateChange *>(state_change);
                PendingOperation *operation = static_cast<PendingOperation *>(change->asyncContext);
                Array summaries;
                if (SUCCEEDED(change->result)) {
                    for (uint32_t result_index = 0; result_index < change->searchResultCount; ++result_index) {
                        const PFLobbySearchResult &search_result = change->searchResults[result_index];
                        Dictionary search_properties;
                        for (uint32_t property_index = 0; property_index < search_result.searchPropertyCount; ++property_index) {
                            if (search_result.searchPropertyKeys != nullptr && search_result.searchPropertyValues != nullptr &&
                                    search_result.searchPropertyKeys[property_index] != nullptr && search_result.searchPropertyValues[property_index] != nullptr) {
                                search_properties[String::utf8(search_result.searchPropertyKeys[property_index])] = String::utf8(search_result.searchPropertyValues[property_index]);
                            }
                        }
                        Ref<PlayFabLobbySummary> summary;
                        summary.instantiate();
                        summary->set_snapshot(
                                pf_string(search_result.lobbyId),
                                pf_string(search_result.connectionString),
                                entity_key_to_dictionary(search_result.ownerEntity),
                                static_cast<int64_t>(search_result.maxMemberCount),
                                static_cast<int64_t>(search_result.currentMemberCount),
                                search_properties,
                                Dictionary());
                        Array friends;
                        if (search_result.friends != nullptr) {
                            for (uint32_t friend_index = 0; friend_index < search_result.friendCount; ++friend_index) {
                                friends.push_back(entity_key_to_dictionary(&search_result.friends[friend_index]));
                            }
                        }
                        summary->set_friends(friends);
                        summaries.push_back(summary);
                    }
                }
                Ref<PlayFabLobbySearchResult> search_result;
                search_result.instantiate();
                search_result->set_lobbies(summaries);
                Ref<PlayFabResult> result = SUCCEEDED(change->result) ? PlayFabResult::ok_result(search_result) : multiplayer_hresult_error(change->result, "PlayFab lobby search failed.", "lobby_search_failed");
                _complete_pending_operation(operation, result);
            } break;
            case PFLobbyStateChangeType::PostUpdateCompleted: {
                const auto *change = static_cast<const PFLobbyPostUpdateCompletedStateChange *>(state_change);
                PendingOperation *operation = static_cast<PendingOperation *>(change->asyncContext);
                Ref<PlayFabLobby> lobby = operation != nullptr ? operation->lobby : _find_lobby(change->lobby);
                const bool succeeded = SUCCEEDED(change->result);
                const int64_t completed_kind = operation != nullptr ? operation->kind : PlayFabLobby::PROPERTIES_UPDATED;
                if (lobby.is_valid()) {
                    lobby->refresh_snapshot();
                    if (succeeded && completed_kind == PlayFabLobby::MEMBER_UPDATED && operation != nullptr && operation->has_local_member_property_update) {
                        lobby->apply_local_member_property_update(operation->local_member_property_update);
                    }
                }
                Ref<PlayFabResult> result = succeeded ? PlayFabResult::ok_result(lobby) : multiplayer_hresult_error(change->result, "PlayFab lobby update failed.", "lobby_update_failed");
                // Capture kind + look up the affected member BEFORE
                // _complete_pending_operation deletes the operation. For
                // local-self member updates, apply_local_member_property_update
                // eagerly patches the snapshot because the SDK does not surface
                // a LobbyMemberPropertyChanged callback for the writer.
                Ref<PlayFabLobbyMember> updated_member;
                if (completed_kind == PlayFabLobby::MEMBER_UPDATED && lobby.is_valid() && lobby->get_local_user().is_valid()) {
                    updated_member = lobby->find_member(lobby->get_local_user()->get_entity_key());
                }
                _complete_pending_operation(operation, result);
                _emit_lobby_change(completed_kind, lobby, result, updated_member);
            } break;
            case PFLobbyStateChangeType::ForceRemoveMemberCompleted: {
                const auto *change = static_cast<const PFLobbyForceRemoveMemberCompletedStateChange *>(state_change);
                _process_force_remove_member_completed(change);
            } break;
            case PFLobbyStateChangeType::LeaveLobbyCompleted: {
                const auto *change = static_cast<const PFLobbyLeaveLobbyCompletedStateChange *>(state_change);
                PendingOperation *operation = static_cast<PendingOperation *>(change->asyncContext);
                Ref<PlayFabLobby> lobby = operation != nullptr ? operation->lobby : _find_lobby(change->lobby);
                Ref<PlayFabResult> result = PlayFabResult::ok_result();
                bool synthesize_disconnecting = false;
                if (lobby.is_valid()) {
                    // A completed leave_async() is an ordinary end of session:
                    // record NoLocalMembers so the terminal notification is
                    // distinguishable from an unexpected disconnect.
                    //
                    // Untracking below makes any Disconnecting/Disconnected the
                    // SDK raises *after* this point unresolvable, which is what
                    // keeps the terminal notification from being duplicated or
                    // delivered out of order. The cost is that a trailing
                    // Disconnecting would be lost, so if none has been seen yet
                    // one is synthesized here to guarantee listeners always get
                    // the DISCONNECTING -> DISCONNECTED pair regardless of the
                    // order the SDK happens to use.
                    synthesize_disconnecting = lobby->get_disconnecting_reason() == PlayFabLobbyStateChange::REASON_NONE;
                    lobby->set_disconnecting_reason(PlayFabLobby::DISCONNECTING_NO_LOCAL_MEMBERS);
                    lobby->mark_disconnected();
                    m_lobbies.erase(std::remove_if(m_lobbies.begin(), m_lobbies.end(), [&lobby](const Ref<PlayFabLobby> &tracked_lobby) {
                        return tracked_lobby == lobby;
                    }), m_lobbies.end());
                }
                _complete_pending_operation(operation, result);
                if (synthesize_disconnecting) {
                    _emit_lobby_change(PlayFabLobby::DISCONNECTING, lobby, PlayFabResult::ok_result(), Ref<PlayFabLobbyMember>(), Dictionary(), PlayFabLobby::DISCONNECTING_NO_LOCAL_MEMBERS);
                }
                // Emit DISCONNECTED here, not MEMBER_REMOVED — the SDK already
                // fired a per-member MemberRemoved for every local user that
                // left as part of this op. Re-emitting MEMBER_REMOVED would
                // duplicate that signal and (after the MemberRemoved handler's
                // refresh_snapshot dropped the leaving user from m_members)
                // would also carry change.member = null, since the user is no
                // longer in the cached members list.
                _emit_lobby_change(PlayFabLobby::DISCONNECTED, lobby, result, Ref<PlayFabLobbyMember>(), Dictionary(), PlayFabLobby::DISCONNECTING_NO_LOCAL_MEMBERS);
            } break;
            case PFLobbyStateChangeType::MemberAdded: {
                const auto *change = static_cast<const PFLobbyMemberAddedStateChange *>(state_change);
                Ref<PlayFabLobby> lobby = _find_lobby(change->lobby);
                if (lobby.is_valid()) {
                    lobby->refresh_snapshot();
                    Ref<PlayFabLobbyMember> added_member = lobby->find_member(entity_key_to_dictionary(&change->member));
                    _emit_lobby_change(PlayFabLobby::MEMBER_ADDED, lobby, PlayFabResult::ok_result(), added_member);
                }
            } break;
            case PFLobbyStateChangeType::MemberRemoved: {
                const auto *change = static_cast<const PFLobbyMemberRemovedStateChange *>(state_change);
                _process_lobby_member_removed(change);
            } break;
            case PFLobbyStateChangeType::Updated: {
                const auto *change = static_cast<const PFLobbyUpdatedStateChange *>(state_change);
                Ref<PlayFabLobby> lobby = _find_lobby(change->lobby);
                if (lobby.is_valid()) {
                    lobby->refresh_snapshot();
                    // A single native Updated batch can carry several
                    // categories at once. Emit one notification per changed
                    // category instead of picking a winner, so nothing a
                    // listener cares about is silently dropped.
                    if (change->ownerUpdated) {
                        _emit_lobby_change(PlayFabLobby::OWNER_CHANGED, lobby, PlayFabResult::ok_result());
                    }

                    // Fire one MEMBER_UPDATED per affected member so a
                    // listener can attribute every update; member-update
                    // bundling is rare but legal in the PFLobby SDK.
                    for (uint32_t mi = 0; mi < change->memberUpdateCount; ++mi) {
                        const PFLobbyMemberUpdateSummary &member_update = change->memberUpdates[mi];
                        Ref<PlayFabLobbyMember> updated_member = lobby->find_member(entity_key_to_dictionary(&member_update.member));
                        _emit_lobby_change(PlayFabLobby::MEMBER_UPDATED, lobby, PlayFabResult::ok_result(), updated_member);
                        if (member_update.connectionStatusUpdated) {
                            // Additive: MEMBER_UPDATED above preserves the
                            // pre-existing contract, and this narrower kind
                            // lets a listener react specifically to Lobby
                            // notification-service connectivity.
                            _emit_lobby_change(PlayFabLobby::MEMBER_CONNECTION_CHANGED, lobby, PlayFabResult::ok_result(), updated_member);
                        }
                    }

                    PFLobbyHandle handle = lobby->get_native_handle();
                    if (change->updatedLobbyPropertyCount > 0) {
                        // Build the changed-properties dictionary from the
                        // updated keys. A missing value (PFLobbyGetLobbyProperty
                        // returning null) maps to Variant() and signals the key
                        // was cleared.
                        Dictionary updated_lobby_props;
                        if (handle != nullptr) {
                            for (uint32_t pi = 0; pi < change->updatedLobbyPropertyCount; ++pi) {
                                const char *key = change->updatedLobbyPropertyKeys[pi];
                                if (key == nullptr) {
                                    continue;
                                }
                                const char *value = nullptr;
                                if (SUCCEEDED(PFLobbyGetLobbyProperty(handle, key, &value)) && value != nullptr) {
                                    updated_lobby_props[String::utf8(key)] = String::utf8(value);
                                } else {
                                    updated_lobby_props[String::utf8(key)] = Variant();
                                }
                            }
                        }
                        _emit_lobby_change(PlayFabLobby::PROPERTIES_UPDATED, lobby, PlayFabResult::ok_result(), Ref<PlayFabLobbyMember>(), updated_lobby_props);
                    }

                    if (change->updatedSearchPropertyCount > 0) {
                        Dictionary updated_search_props;
                        if (handle != nullptr) {
                            for (uint32_t pi = 0; pi < change->updatedSearchPropertyCount; ++pi) {
                                const char *key = change->updatedSearchPropertyKeys[pi];
                                if (key == nullptr) {
                                    continue;
                                }
                                const char *value = nullptr;
                                if (SUCCEEDED(PFLobbyGetSearchProperty(handle, key, &value)) && value != nullptr) {
                                    updated_search_props[String::utf8(key)] = String::utf8(value);
                                } else {
                                    updated_search_props[String::utf8(key)] = Variant();
                                }
                            }
                        }
                        _emit_lobby_change(PlayFabLobby::SEARCH_PROPERTIES_UPDATED, lobby, PlayFabResult::ok_result(), Ref<PlayFabLobbyMember>(), updated_search_props);
                    }

                    // Mutable lobby configuration. change.properties carries
                    // only the fields this batch changed, with their refreshed
                    // values.
                    Dictionary updated_configuration;
                    if (change->maxMembersUpdated) {
                        updated_configuration["max_member_count"] = lobby->get_max_member_count();
                    }
                    if (change->accessPolicyUpdated) {
                        updated_configuration["access_policy"] = lobby->get_access_policy();
                    }
                    if (change->membershipLockUpdated) {
                        updated_configuration["membership_lock"] = lobby->get_membership_lock();
                    }
                    if (change->restrictInvitesToLobbyOwnerUpdated) {
                        updated_configuration["restrict_invites_to_lobby_owner"] = lobby->get_restrict_invites_to_lobby_owner();
                    }
                    if (!updated_configuration.is_empty()) {
                        _emit_lobby_change(PlayFabLobby::CONFIGURATION_UPDATED, lobby, PlayFabResult::ok_result(), Ref<PlayFabLobbyMember>(), updated_configuration);
                    }
                }
            } break;
            case PFLobbyStateChangeType::InviteReceived: {
                const auto *change = static_cast<const PFLobbyInviteReceivedStateChange *>(state_change);
                Ref<PlayFabLobbyInvite> invite;
                invite.instantiate();
                invite->set_snapshot(pf_string(change->lobbyId), pf_string(change->connectionString), entity_key_to_dictionary(&change->invitingEntity));
                emit_signal("invite_received", invite);
            } break;
            case PFLobbyStateChangeType::Disconnecting: {
                const auto *change = static_cast<const PFLobbyDisconnectingStateChange *>(state_change);
                Ref<PlayFabLobby> lobby = _find_lobby(change->lobby);
                if (lobby.is_valid()) {
                    // Cache the reason while the native handle is still live;
                    // the Disconnected state change that follows carries no
                    // reason of its own.
                    const int64_t reason = from_disconnecting_reason(change->reason);
                    lobby->set_disconnecting_reason(reason);
                    _emit_lobby_change(PlayFabLobby::DISCONNECTING, lobby, PlayFabResult::ok_result(), Ref<PlayFabLobbyMember>(), Dictionary(), reason);
                }
            } break;
            case PFLobbyStateChangeType::Disconnected: {
                const auto *change = static_cast<const PFLobbyDisconnectedStateChange *>(state_change);
                Ref<PlayFabLobby> lobby = _find_lobby(change->lobby);
                if (lobby.is_valid()) {
                    const int64_t reason = lobby->get_disconnecting_reason();
                    lobby->mark_disconnected();
                    // A normal end of session (no local members remain) stays
                    // an OK result. Anything else means the title lost the
                    // lobby without asking, and must not be reported as a
                    // successful local leave.
                    Ref<PlayFabResult> result = disconnecting_reason_is_failure(reason) ?
                            PlayFabResult::error_result(E_ABORT, "lobby_disconnected", disconnecting_reason_message(reason)) :
                            PlayFabResult::ok_result();
                    _emit_lobby_change(PlayFabLobby::DISCONNECTED, lobby, result, Ref<PlayFabLobbyMember>(), Dictionary(), reason);
                }
            } break;
            default:
                break;
        }
    }

    HRESULT finish_hr = PFMultiplayerFinishProcessingLobbyStateChanges(m_handle, state_change_count, state_changes);
    if (FAILED(finish_hr)) {
        Ref<PlayFabResult> result = multiplayer_hresult_error(finish_hr, "Failed to finish PlayFab lobby state changes.", "lobby_state_finish_failed");
        _reset_after_state_change_finish_failure(result);
    }
    return static_cast<int>(state_change_count);
}

void PlayFabMultiplayer::_process_matchmaking_state_change(
        const PFMatchmakingStateChange *p_change,
        std::vector<Ref<PlayFabMatchTicket>> &r_terminal_tickets) {
    if (p_change == nullptr) {
        return;
    }

    PFMatchmakingTicketHandle ticket_handle = nullptr;
    switch (p_change->stateChangeType) {
        case PFMatchmakingStateChangeType::TicketStatusChanged:
            ticket_handle = static_cast<const PFMatchmakingTicketStatusChangedStateChange *>(p_change)->ticket;
            break;
        case PFMatchmakingStateChangeType::TicketCompleted:
            ticket_handle = static_cast<const PFMatchmakingTicketCompletedStateChange *>(p_change)->ticket;
            break;
        default:
            return;
    }

    Ref<PlayFabMatchTicket> ticket = _find_ticket(ticket_handle);
    if (ticket.is_null() || ticket->m_completion_received) {
        return;
    }

    ticket->refresh_snapshot();

    if (p_change->stateChangeType == PFMatchmakingStateChangeType::TicketStatusChanged) {
        if (ticket->is_complete()) {
            return;
        }

        _complete_match_ticket_create_if_ready(ticket);
        _complete_match_ticket_join_if_ready(ticket);

        // Suppress pre-readiness status events; CREATED carries the latest snapshot.
        const bool suppress_premature_status_change =
                (_find_pending_ticket_operation(ticket, PlayFabMatchTicket::CREATED) != nullptr &&
                        ticket->get_ticket_id().is_empty()) ||
                _find_pending_ticket_operation(ticket, PENDING_MATCH_TICKET_JOIN) != nullptr;
        if (!suppress_premature_status_change) {
            _emit_ticket_change(
                    PlayFabMatchTicket::STATUS_CHANGED,
                    ticket,
                    PlayFabResult::ok_result(ticket),
                    ticket->get_status(),
                    ticket->get_match_id(),
                    ticket->get_arranged_lobby_connection_string());
        }
        return;
    }

    const auto *change = static_cast<const PFMatchmakingTicketCompletedStateChange *>(p_change);
    Ref<PlayFabResult> result;
    if (ticket->is_cancelled()) {
        // The SDK may complete a cancelled ticket with a failure HRESULT describing the cancellation.
        result = PlayFabResult::ok_result(ticket);
    } else if (FAILED(change->result)) {
        result = multiplayer_hresult_error(
                change->result,
                "PlayFab matchmaking ticket failed.",
                "match_ticket_completed_failed",
                ticket);
    } else if (ticket->get_status() == static_cast<int64_t>(PFMatchmakingTicketStatus::Matched)) {
        if (ticket->get_match_details().is_valid()) {
            result = PlayFabResult::ok_result(ticket);
        } else {
            const HRESULT details_hr = FAILED(ticket->get_match_details_hresult()) ? ticket->get_match_details_hresult() : E_UNEXPECTED;
            result = multiplayer_hresult_error(
                    details_hr,
                    "PlayFab matchmaking ticket matched, but the match details are not available.",
                    "match_details_unavailable",
                    ticket);
        }
    } else {
        result = PlayFabResult::error_result(
                E_FAIL,
                "match_ticket_completed_failed",
                "PlayFab matchmaking ticket completed without a matched or cancelled status.",
                ticket);
    }

    const int64_t kind = !result->is_ok() ?
            PlayFabMatchTicket::FAILED :
            (ticket->is_cancelled() ? PlayFabMatchTicket::CANCELLED : PlayFabMatchTicket::COMPLETED);

    ticket->m_completion_received = true;
    r_terminal_tickets.push_back(ticket);
    _complete_terminal_match_ticket_operations(ticket, result);
    _emit_ticket_change(
            kind,
            ticket,
            result,
            ticket->get_status(),
            ticket->get_match_id(),
            ticket->get_arranged_lobby_connection_string());
}

void PlayFabMultiplayer::_finish_matchmaking_batch(
        HRESULT p_finish_hresult,
        const std::vector<Ref<PlayFabMatchTicket>> &p_terminal_tickets) {
    if (FAILED(p_finish_hresult)) {
        Ref<PlayFabResult> result = multiplayer_hresult_error(
                p_finish_hresult,
                "Failed to finish PlayFab matchmaking state changes.",
                "matchmaking_state_finish_failed");
        _reset_after_state_change_finish_failure(result);
        return;
    }

    for (const Ref<PlayFabMatchTicket> &ticket : p_terminal_tickets) {
        _destroy_match_ticket(ticket);
    }
    m_tickets.erase(std::remove_if(m_tickets.begin(), m_tickets.end(), [](const Ref<PlayFabMatchTicket> &ticket) {
        return !ticket.is_valid() || ticket->is_destroyed();
    }), m_tickets.end());
}

int PlayFabMultiplayer::_dispatch_matchmaking_state_changes() {
    uint32_t state_change_count = 0;
    const PFMatchmakingStateChange *const *state_changes = nullptr;
    HRESULT hr = PFMultiplayerStartProcessingMatchmakingStateChanges(m_handle, &state_change_count, &state_changes);
    if (FAILED(hr)) {
        Ref<PlayFabResult> result = multiplayer_hresult_error(hr, "Failed to process PlayFab matchmaking state changes.", "matchmaking_state_processing_failed");
        emit_signal("multiplayer_error", result);
        return 0;
    }

    std::vector<Ref<PlayFabMatchTicket>> terminal_tickets;
    for (uint32_t i = 0; i < state_change_count; ++i) {
        _process_matchmaking_state_change(state_changes[i], terminal_tickets);
    }

    HRESULT finish_hr = PFMultiplayerFinishProcessingMatchmakingStateChanges(m_handle, state_change_count, state_changes);
    _finish_matchmaking_batch(finish_hr, terminal_tickets);
    return static_cast<int>(state_change_count);
}

} // namespace godot
