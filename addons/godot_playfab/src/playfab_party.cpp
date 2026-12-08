#include "playfab_party.h"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <limits>
#include <random>
#include <string>

#include <playfab/party/Party.h>
#include <playfab/party/PartyImpl.h>

#include <godot_cpp/classes/project_settings.hpp>

#include "playfab.h"
#include "playfab_party_codec.h"
#include "playfab_pending_signal.h"
#include "playfab_result.h"
#include "playfab_runtime.h"
#include "playfab_user.h"

namespace godot {

namespace {

constexpr const char *PARTY_NOT_INITIALIZED = "party_not_initialized";
constexpr const char *PARTY_ALREADY_INITIALIZED = "party_already_initialized";
constexpr const char *PARTY_INVALID_USER = "party_invalid_user";
constexpr const char *PARTY_INVALID_OPTIONS = "party_invalid_options";
constexpr const char *PARTY_NETWORK_ALREADY_ACTIVE = "party_network_already_active";
constexpr const char *PARTY_NETWORK_CREATE_FAILED = "party_network_create_failed";
constexpr const char *PARTY_NETWORK_CONNECT_FAILED = "party_network_connect_failed";
constexpr const char *PARTY_DESCRIPTOR_INVALID = "party_descriptor_invalid";
constexpr const char *PARTY_TRANSPORT_CREATE_FAILED = "party_transport_create_failed";
constexpr const char *PARTY_PEER_NOT_CONNECTED = "party_peer_not_connected";
constexpr const char *PARTY_RESOURCE_NOT_READY = "party_resource_not_ready";
constexpr const char *PARTY_SHUTTING_DOWN = "party_shutting_down";
constexpr const char *PARTY_CHAT_CONTROL_CREATE_FAILED = "party_chat_control_create_failed";
constexpr const char *PARTY_CHAT_PERMISSION_FAILED = "party_chat_permission_failed";
constexpr const char *PARTY_STATE_FINISH_FAILED = "party_state_finish_failed";
constexpr const char *PARTY_STATE_START_FAILED = "party_state_start_failed";
constexpr const char *PARTY_CLEANUP_FAILED = "party_cleanup_failed";
constexpr const char *PARTY_HANDSHAKE_ENTITY_MISMATCH = "party_handshake_entity_mismatch";
constexpr const char *PARTY_HANDSHAKE_ENDPOINT_ENTITY_UNAVAILABLE = "party_handshake_endpoint_entity_unavailable";

// The wire packet kind markers and the transport codec (build/parse handshake,
// wrap/unwrap gameplay) live in the engine-free playfab_party_codec seam so
// they can be fuzzed standalone (tests/cpp/fuzz/fuzz_playfab_party_codec.cpp).
// They are re-exposed unqualified here so the call sites below stay unchanged.
using pf_party_codec::PACKET_KIND_GAMEPLAY;
using pf_party_codec::PACKET_KIND_HANDSHAKE_REQUEST;
using pf_party_codec::PACKET_KIND_HANDSHAKE_REPLY;
using pf_party_codec::build_handshake_request;
using pf_party_codec::build_handshake_reply;
using pf_party_codec::parse_handshake_request;
using pf_party_codec::parse_handshake_reply;
using pf_party_codec::wrap_gameplay_payload;
using pf_party_codec::unwrap_gameplay_payload;

constexpr int32_t HOST_PEER_ID = 1;

// Immutable shared property the host sets on its own endpoint at
// CreateEndpoint time. PlayFab Party endpoint shared properties cannot be
// changed after creation and are owned by the creating endpoint, so only
// the host carries this marker. Every device reads it off the remote
// endpoint (PartyEndpoint::GetSharedProperty) to identify the host
// deterministically instead of inferring it from "whoever answers the
// handshake."
constexpr const char *PF_ENDPOINT_ROLE_KEY = "pf.role";
constexpr const char *PF_ENDPOINT_ROLE_HOST = "host";

Signal detached_error_signal(HRESULT p_hresult, const String &p_code, const String &p_message, const Variant &p_data = Variant()) {
    Ref<PlayFabPendingSignal> pending_signal;
    pending_signal.instantiate();
    pending_signal->complete_deferred(PlayFabResult::error_result(p_hresult, p_code, p_message, p_data));
    return pending_signal->get_completed_signal();
}

Signal detached_ok_signal(const Variant &p_data = Variant()) {
    Ref<PlayFabPendingSignal> pending_signal;
    pending_signal.instantiate();
    pending_signal->complete_deferred(PlayFabResult::ok_result(p_data));
    return pending_signal->get_completed_signal();
}

bool user_has_entity_handle(const Ref<PlayFabUser> &p_user) {
    return p_user.is_valid() && p_user->get_entity_handle() != nullptr;
}

String party_string(const char *p_value) {
    return p_value != nullptr ? String::utf8(p_value) : String();
}

Dictionary entity_id_pair_to_dictionary(const char *p_entity_id, const char *p_entity_type) {
    Dictionary entity_key;
    entity_key["id"] = party_string(p_entity_id);
    entity_key["type"] = party_string(p_entity_type);
    return entity_key;
}

Dictionary entity_key_for_endpoint(Party::PartyEndpoint *p_endpoint) {
    Dictionary entity_key;
    if (p_endpoint == nullptr) {
        return entity_key;
    }
    PartyString id = nullptr;
    PartyString type = nullptr;
    p_endpoint->GetEntityId(&id);
    p_endpoint->GetEntityType(&type);
    return entity_id_pair_to_dictionary(id, type);
}

// Returns true if we should send the join handshake request to this remote
// endpoint: the host (which carries the immutable PF_ENDPOINT_ROLE_KEY
// marker) — or, defensively, any endpoint whose role we cannot read, so a
// transient GetSharedProperty failure can never strand the connection. An
// endpoint with the property *absent* is a client and is skipped (the host
// is the only one who answers handshakes anyway).
bool endpoint_is_handshake_target(Party::PartyEndpoint *p_endpoint) {
    if (p_endpoint == nullptr) {
        return false;
    }
    Party::PartyDataBuffer value = {};
    PartyError err = p_endpoint->GetSharedProperty(PF_ENDPOINT_ROLE_KEY, &value);
    if (PARTY_FAILED(err)) {
        return true; // role unknown — fall back to contacting the endpoint
    }
    if (value.buffer == nullptr || value.bufferByteCount == 0) {
        return false; // property absent — this is a client endpoint
    }
    const size_t host_len = std::strlen(PF_ENDPOINT_ROLE_HOST);
    return value.bufferByteCount == host_len &&
            std::memcmp(value.buffer, PF_ENDPOINT_ROLE_HOST, host_len) == 0;
}

Dictionary entity_key_for_chat_control(Party::PartyChatControl *p_chat_control) {
    Dictionary entity_key;
    if (p_chat_control == nullptr) {
        return entity_key;
    }
    PartyString id = nullptr;
    PartyString type = nullptr;
    p_chat_control->GetEntityId(&id);
    p_chat_control->GetEntityType(&type);
    return entity_id_pair_to_dictionary(id, type);
}

uint32_t random_handshake_nonce() {
    static thread_local std::mt19937 generator{std::random_device{}()};
    std::uniform_int_distribution<uint32_t> distribution(1, UINT32_MAX);
    return distribution(generator);
}

bool dictionary_entity_key_equals(const Dictionary &a, const Dictionary &b) {
    return String(a.get("id", String())) == String(b.get("id", String())) &&
            String(a.get("type", String())) == String(b.get("type", String()));
}

// Copies a Party-owned PartyTextToSpeechProfile into an engine-owned snapshot.
// The SDK invalidates its profile pointers on the next
// PopulateAvailableTextToSpeechProfiles, so nothing may hold them across calls.
Ref<PlayFabPartyTextToSpeechProfile> text_to_speech_profile_snapshot(Party::PartyTextToSpeechProfile *p_profile) {
    Ref<PlayFabPartyTextToSpeechProfile> wrapper;
    if (p_profile == nullptr) {
        return wrapper;
    }
    PartyString identifier = nullptr;
    PartyString name = nullptr;
    PartyString language_code = nullptr;
    Party::PartyGender gender = Party::PartyGender::Neutral;
    p_profile->GetIdentifier(&identifier);
    p_profile->GetName(&name);
    p_profile->GetLanguageCode(&language_code);
    p_profile->GetGender(&gender);
    wrapper.instantiate();
    wrapper->set_values(party_string(identifier), party_string(name), party_string(language_code), static_cast<int64_t>(gender));
    return wrapper;
}

bool chat_audio_default_selection(const Ref<PlayFabPartyConfig> &p_config, Party::PartyAudioDeviceSelectionType &r_selection) {
    const int64_t mode = p_config.is_valid() ? p_config->get_audio_device_default_mode() : PlayFabPartyConfig::AUDIO_DEVICE_DEFAULT_AUTO;
    switch (mode) {
        case PlayFabPartyConfig::AUDIO_DEVICE_DEFAULT_AUTO:
#if defined(_GAMING_XBOX)
            r_selection = Party::PartyAudioDeviceSelectionType::PlatformUserDefault;
#else
            r_selection = Party::PartyAudioDeviceSelectionType::SystemDefault;
#endif
            return true;
        case PlayFabPartyConfig::AUDIO_DEVICE_DEFAULT_SYSTEM:
            r_selection = Party::PartyAudioDeviceSelectionType::SystemDefault;
            return true;
        case PlayFabPartyConfig::AUDIO_DEVICE_DEFAULT_PLATFORM_USER:
            r_selection = Party::PartyAudioDeviceSelectionType::PlatformUserDefault;
            return true;
        default:
            return false;
    }
}

bool chat_audio_needs_platform_user(const Ref<PlayFabPartyConfig> &p_config, Party::PartyAudioDeviceSelectionType p_selection) {
    return p_selection == Party::PartyAudioDeviceSelectionType::PlatformUserDefault &&
            (p_config.is_null() || p_config->get_audio_input().is_empty() || p_config->get_audio_output().is_empty());
}

bool valid_audio_platform_user_id(const String &p_id) {
    uint64_t value = 0;
    if (p_id.is_empty()) {
        return false;
    }
    for (int64_t i = 0; i < p_id.length(); ++i) {
        const char32_t ch = p_id[i];
        if (ch < U'0' || ch > U'9') {
            return false;
        }
        const uint64_t digit = ch - U'0';
        if (value > (UINT64_MAX - digit) / 10) {
            return false;
        }
        value = value * 10 + digit;
    }
    return value != 0;
}

struct ChatAudioSelection {
    Party::PartyAudioDeviceSelectionType input_type;
    Party::PartyAudioDeviceSelectionType output_type;
    String input_context;
    String output_context;
};

bool chat_audio_selection(const Ref<PlayFabPartyConfig> &p_config, const String &p_platform_user_id,
        ChatAudioSelection &r_selection, String &r_error) {
    Party::PartyAudioDeviceSelectionType default_selection;
    if (!chat_audio_default_selection(p_config, default_selection)) {
        r_error = "PlayFabPartyConfig.audio_device_default_mode must be AUDIO_DEVICE_DEFAULT_AUTO, AUDIO_DEVICE_DEFAULT_SYSTEM, or AUDIO_DEVICE_DEFAULT_PLATFORM_USER.";
        return false;
    }
    if (chat_audio_needs_platform_user(p_config, default_selection) && !valid_audio_platform_user_id(p_platform_user_id)) {
        r_error = "Platform-user-default Party audio devices require an Xbox-backed PlayFabUser with a resolvable XUID.";
        return false;
    }
    r_selection.input_context = p_config.is_valid() ? p_config->get_audio_input() : String();
    r_selection.output_context = p_config.is_valid() ? p_config->get_audio_output() : String();
    r_selection.input_type = r_selection.input_context.is_empty() ? default_selection : Party::PartyAudioDeviceSelectionType::Manual;
    r_selection.output_type = r_selection.output_context.is_empty() ? default_selection : Party::PartyAudioDeviceSelectionType::Manual;
    if (r_selection.input_type == Party::PartyAudioDeviceSelectionType::PlatformUserDefault) {
        r_selection.input_context = p_platform_user_id;
    }
    if (r_selection.output_type == Party::PartyAudioDeviceSelectionType::PlatformUserDefault) {
        r_selection.output_context = p_platform_user_id;
    }
    return true;
}

Ref<PlayFabPartyConfig> chat_config_snapshot(const Ref<PlayFabPartyConfig> &p_config) {
    Ref<PlayFabPartyConfig> snapshot;
    snapshot.instantiate();
    if (p_config.is_valid()) {
        snapshot->set_max_players(p_config->get_max_players());
        snapshot->set_direct_peer_connectivity(p_config->get_direct_peer_connectivity());
        snapshot->set_invitation_id(p_config->get_invitation_id());
        snapshot->set_voice_chat_enabled(p_config->is_voice_chat_enabled());
        snapshot->set_text_chat_enabled(p_config->is_text_chat_enabled());
        snapshot->set_transcription_enabled(p_config->is_transcription_enabled());
        snapshot->set_translation_enabled(p_config->is_translation_enabled());
        snapshot->set_language(p_config->get_language());
        snapshot->set_audio_input(p_config->get_audio_input());
        snapshot->set_audio_output(p_config->get_audio_output());
        snapshot->set_audio_device_default_mode(p_config->get_audio_device_default_mode());
    }
    return snapshot;
}

} // namespace

// ---------------------------------------------------------------------------
// PlayFabPartyConfig

void PlayFabPartyConfig::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_max_players"), &PlayFabPartyConfig::get_max_players);
    ClassDB::bind_method(D_METHOD("set_max_players", "max_players"), &PlayFabPartyConfig::set_max_players);
    ClassDB::bind_method(D_METHOD("get_direct_peer_connectivity"), &PlayFabPartyConfig::get_direct_peer_connectivity);
    ClassDB::bind_method(D_METHOD("set_direct_peer_connectivity", "direct_peer_connectivity"), &PlayFabPartyConfig::set_direct_peer_connectivity);
    ClassDB::bind_method(D_METHOD("get_invitation_id"), &PlayFabPartyConfig::get_invitation_id);
    ClassDB::bind_method(D_METHOD("set_invitation_id", "invitation_id"), &PlayFabPartyConfig::set_invitation_id);
    ClassDB::bind_method(D_METHOD("is_voice_chat_enabled"), &PlayFabPartyConfig::is_voice_chat_enabled);
    ClassDB::bind_method(D_METHOD("set_voice_chat_enabled", "enabled"), &PlayFabPartyConfig::set_voice_chat_enabled);
    ClassDB::bind_method(D_METHOD("is_text_chat_enabled"), &PlayFabPartyConfig::is_text_chat_enabled);
    ClassDB::bind_method(D_METHOD("set_text_chat_enabled", "enabled"), &PlayFabPartyConfig::set_text_chat_enabled);
    ClassDB::bind_method(D_METHOD("is_transcription_enabled"), &PlayFabPartyConfig::is_transcription_enabled);
    ClassDB::bind_method(D_METHOD("set_transcription_enabled", "enabled"), &PlayFabPartyConfig::set_transcription_enabled);
    ClassDB::bind_method(D_METHOD("is_translation_enabled"), &PlayFabPartyConfig::is_translation_enabled);
    ClassDB::bind_method(D_METHOD("set_translation_enabled", "enabled"), &PlayFabPartyConfig::set_translation_enabled);
    ClassDB::bind_method(D_METHOD("get_language"), &PlayFabPartyConfig::get_language);
    ClassDB::bind_method(D_METHOD("set_language", "language"), &PlayFabPartyConfig::set_language);
    ClassDB::bind_method(D_METHOD("get_audio_input"), &PlayFabPartyConfig::get_audio_input);
    ClassDB::bind_method(D_METHOD("set_audio_input", "audio_input"), &PlayFabPartyConfig::set_audio_input);
    ClassDB::bind_method(D_METHOD("get_audio_output"), &PlayFabPartyConfig::get_audio_output);
    ClassDB::bind_method(D_METHOD("set_audio_output", "audio_output"), &PlayFabPartyConfig::set_audio_output);
    ClassDB::bind_method(D_METHOD("get_audio_device_default_mode"), &PlayFabPartyConfig::get_audio_device_default_mode);
    ClassDB::bind_method(D_METHOD("set_audio_device_default_mode", "mode"), &PlayFabPartyConfig::set_audio_device_default_mode);

    BIND_CONSTANT(AUDIO_DEVICE_DEFAULT_AUTO);
    BIND_CONSTANT(AUDIO_DEVICE_DEFAULT_SYSTEM);
    BIND_CONSTANT(AUDIO_DEVICE_DEFAULT_PLATFORM_USER);

    ADD_PROPERTY(PropertyInfo(Variant::INT, "max_players"), "set_max_players", "get_max_players");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "direct_peer_connectivity"), "set_direct_peer_connectivity", "get_direct_peer_connectivity");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "invitation_id"), "set_invitation_id", "get_invitation_id");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "enable_voice_chat"), "set_voice_chat_enabled", "is_voice_chat_enabled");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "enable_text_chat"), "set_text_chat_enabled", "is_text_chat_enabled");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "enable_transcription"), "set_transcription_enabled", "is_transcription_enabled");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "enable_translation"), "set_translation_enabled", "is_translation_enabled");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "language"), "set_language", "get_language");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "audio_input"), "set_audio_input", "get_audio_input");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "audio_output"), "set_audio_output", "get_audio_output");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "audio_device_default_mode", PROPERTY_HINT_ENUM, "Auto,System,Platform User"), "set_audio_device_default_mode", "get_audio_device_default_mode");
}

int64_t PlayFabPartyConfig::get_max_players() const { return m_max_players; }
void PlayFabPartyConfig::set_max_players(int64_t p_max_players) { m_max_players = p_max_players; }
int64_t PlayFabPartyConfig::get_direct_peer_connectivity() const { return m_direct_peer_connectivity; }
void PlayFabPartyConfig::set_direct_peer_connectivity(int64_t p_direct_peer_connectivity) { m_direct_peer_connectivity = p_direct_peer_connectivity; }
String PlayFabPartyConfig::get_invitation_id() const { return m_invitation_id; }
void PlayFabPartyConfig::set_invitation_id(const String &p_invitation_id) { m_invitation_id = p_invitation_id; }
bool PlayFabPartyConfig::is_voice_chat_enabled() const { return m_enable_voice_chat; }
void PlayFabPartyConfig::set_voice_chat_enabled(bool p_enabled) { m_enable_voice_chat = p_enabled; }
bool PlayFabPartyConfig::is_text_chat_enabled() const { return m_enable_text_chat; }
void PlayFabPartyConfig::set_text_chat_enabled(bool p_enabled) { m_enable_text_chat = p_enabled; }
bool PlayFabPartyConfig::is_transcription_enabled() const { return m_enable_transcription; }
void PlayFabPartyConfig::set_transcription_enabled(bool p_enabled) { m_enable_transcription = p_enabled; }
bool PlayFabPartyConfig::is_translation_enabled() const { return m_enable_translation; }
void PlayFabPartyConfig::set_translation_enabled(bool p_enabled) { m_enable_translation = p_enabled; }
String PlayFabPartyConfig::get_language() const { return m_language; }
void PlayFabPartyConfig::set_language(const String &p_language) { m_language = p_language; }
String PlayFabPartyConfig::get_audio_input() const { return m_audio_input; }
void PlayFabPartyConfig::set_audio_input(const String &p_audio_input) { m_audio_input = p_audio_input; }
String PlayFabPartyConfig::get_audio_output() const { return m_audio_output; }
void PlayFabPartyConfig::set_audio_output(const String &p_audio_output) { m_audio_output = p_audio_output; }
int64_t PlayFabPartyConfig::get_audio_device_default_mode() const { return m_audio_device_default_mode; }
void PlayFabPartyConfig::set_audio_device_default_mode(int64_t p_mode) { m_audio_device_default_mode = p_mode; }

// ---------------------------------------------------------------------------
// PlayFabPartyTextMessageConfig

void PlayFabPartyTextMessageConfig::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_metadata"), &PlayFabPartyTextMessageConfig::get_metadata);
    ClassDB::bind_method(D_METHOD("set_metadata", "metadata"), &PlayFabPartyTextMessageConfig::set_metadata);

    ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "metadata"), "set_metadata", "get_metadata");
}

Dictionary PlayFabPartyTextMessageConfig::get_metadata() const { return m_metadata; }
void PlayFabPartyTextMessageConfig::set_metadata(const Dictionary &p_metadata) { m_metadata = p_metadata; }

// ---------------------------------------------------------------------------
// PlayFabPartyTextToSpeechProfile

void PlayFabPartyTextToSpeechProfile::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_identifier"), &PlayFabPartyTextToSpeechProfile::get_identifier);
    ClassDB::bind_method(D_METHOD("get_name"), &PlayFabPartyTextToSpeechProfile::get_name);
    ClassDB::bind_method(D_METHOD("get_language_code"), &PlayFabPartyTextToSpeechProfile::get_language_code);
    ClassDB::bind_method(D_METHOD("get_gender"), &PlayFabPartyTextToSpeechProfile::get_gender);

    ADD_PROPERTY(PropertyInfo(Variant::STRING, "identifier", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_identifier");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "name", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_name");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "language_code", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_language_code");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "gender", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_gender");
}

void PlayFabPartyTextToSpeechProfile::set_values(const String &p_identifier, const String &p_name, const String &p_language_code, int64_t p_gender) {
    m_identifier = p_identifier;
    m_name = p_name;
    m_language_code = p_language_code;
    m_gender = p_gender;
}

String PlayFabPartyTextToSpeechProfile::get_identifier() const { return m_identifier; }
String PlayFabPartyTextToSpeechProfile::get_name() const { return m_name; }
String PlayFabPartyTextToSpeechProfile::get_language_code() const { return m_language_code; }
int64_t PlayFabPartyTextToSpeechProfile::get_gender() const { return m_gender; }

// ---------------------------------------------------------------------------
// PlayFabPartyMember

void PlayFabPartyMember::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_peer_id"), &PlayFabPartyMember::get_peer_id);
    ClassDB::bind_method(D_METHOD("get_entity_key"), &PlayFabPartyMember::get_entity_key);
    ClassDB::bind_method(D_METHOD("get_user"), &PlayFabPartyMember::get_user);
    ClassDB::bind_method(D_METHOD("is_local_member"), &PlayFabPartyMember::is_local_member);

    ADD_PROPERTY(PropertyInfo(Variant::INT, "peer_id", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_peer_id");
    ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "entity_key", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_entity_key");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "user", PROPERTY_HINT_RESOURCE_TYPE, "PlayFabUser", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_user");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "is_local", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "is_local_member");
}

void PlayFabPartyMember::set_snapshot(int64_t p_peer_id, const Dictionary &p_entity_key, const Ref<PlayFabUser> &p_user, bool p_local) {
    m_peer_id = p_peer_id;
    m_entity_key = p_entity_key;
    m_user = p_user;
    m_local = p_local;
}

int64_t PlayFabPartyMember::get_peer_id() const { return m_peer_id; }
Dictionary PlayFabPartyMember::get_entity_key() const { return m_entity_key; }
Ref<PlayFabUser> PlayFabPartyMember::get_user() const { return m_user; }
bool PlayFabPartyMember::is_local_member() const { return m_local; }

// ---------------------------------------------------------------------------
// PlayFabPartyChatMessage

void PlayFabPartyChatMessage::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_sender"), &PlayFabPartyChatMessage::get_sender);
    ClassDB::bind_method(D_METHOD("get_sender_entity_key"), &PlayFabPartyChatMessage::get_sender_entity_key);
    ClassDB::bind_method(D_METHOD("get_targets"), &PlayFabPartyChatMessage::get_targets);
    ClassDB::bind_method(D_METHOD("get_text"), &PlayFabPartyChatMessage::get_text);
    ClassDB::bind_method(D_METHOD("get_original_text"), &PlayFabPartyChatMessage::get_original_text);
    ClassDB::bind_method(D_METHOD("get_language_code"), &PlayFabPartyChatMessage::get_language_code);
    ClassDB::bind_method(D_METHOD("get_translated_text"), &PlayFabPartyChatMessage::get_translated_text);
    ClassDB::bind_method(D_METHOD("is_transcription"), &PlayFabPartyChatMessage::is_transcription);
    ClassDB::bind_method(D_METHOD("get_timestamp"), &PlayFabPartyChatMessage::get_timestamp);
    ClassDB::bind_method(D_METHOD("get_options"), &PlayFabPartyChatMessage::get_options);
    ClassDB::bind_method(D_METHOD("get_metadata"), &PlayFabPartyChatMessage::get_metadata);

    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "sender", PROPERTY_HINT_RESOURCE_TYPE, "PlayFabPartyChatControl", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_sender");
    ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "sender_entity_key", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_sender_entity_key");
    ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "targets", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_targets");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "text", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_text");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "original_text", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_original_text");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "language_code", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_language_code");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "translated_text", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_translated_text");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "is_transcription", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "is_transcription");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "timestamp", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_timestamp");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "options", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_options");
    ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "metadata", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_metadata");
}

void PlayFabPartyChatMessage::set_values(
        const Ref<PlayFabPartyChatControl> &p_sender,
        const Dictionary &p_sender_entity_key,
        const Array &p_targets,
        const String &p_text,
        const String &p_language_code,
        const String &p_translated_text,
        bool p_transcription,
        int64_t p_timestamp,
        const Dictionary &p_metadata,
        const String &p_original_text,
        int64_t p_options) {
    m_sender = p_sender;
    m_sender_entity_key = p_sender_entity_key;
    m_targets = p_targets;
    m_text = p_text;
    m_language_code = p_language_code;
    m_translated_text = p_translated_text;
    m_transcription = p_transcription;
    m_timestamp = p_timestamp;
    m_metadata = p_metadata;
    m_original_text = p_original_text.is_empty() ? p_text : p_original_text;
    m_options = p_options;
}

Ref<PlayFabPartyChatControl> PlayFabPartyChatMessage::get_sender() const { return m_sender; }
Dictionary PlayFabPartyChatMessage::get_sender_entity_key() const { return m_sender_entity_key; }
Array PlayFabPartyChatMessage::get_targets() const { return m_targets; }
String PlayFabPartyChatMessage::get_text() const { return m_text; }
String PlayFabPartyChatMessage::get_original_text() const { return m_original_text; }
String PlayFabPartyChatMessage::get_language_code() const { return m_language_code; }
String PlayFabPartyChatMessage::get_translated_text() const { return m_translated_text; }
bool PlayFabPartyChatMessage::is_transcription() const { return m_transcription; }
int64_t PlayFabPartyChatMessage::get_timestamp() const { return m_timestamp; }
int64_t PlayFabPartyChatMessage::get_options() const { return m_options; }
Dictionary PlayFabPartyChatMessage::get_metadata() const { return m_metadata; }

// ---------------------------------------------------------------------------
// PlayFabPartyChatStateChange

void PlayFabPartyChatStateChange::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_kind"), &PlayFabPartyChatStateChange::get_kind);
    ClassDB::bind_method(D_METHOD("get_chat_control"), &PlayFabPartyChatStateChange::get_chat_control);
    ClassDB::bind_method(D_METHOD("get_result"), &PlayFabPartyChatStateChange::get_result);
    ClassDB::bind_method(D_METHOD("get_reason"), &PlayFabPartyChatStateChange::get_reason);

    ADD_PROPERTY(PropertyInfo(Variant::INT, "kind", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_kind");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "chat_control", PROPERTY_HINT_RESOURCE_TYPE, "PlayFabPartyChatControl", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_chat_control");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "result", PROPERTY_HINT_RESOURCE_TYPE, "PlayFabResult", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_result");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "reason", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_reason");
}

void PlayFabPartyChatStateChange::set_values(
        int64_t p_kind,
        const Ref<PlayFabPartyChatControl> &p_chat_control,
        const Ref<PlayFabResult> &p_result,
        const String &p_reason) {
    m_kind = p_kind;
    m_chat_control = p_chat_control;
    m_result = p_result;
    m_reason = p_reason;
}

int64_t PlayFabPartyChatStateChange::get_kind() const { return m_kind; }
Ref<PlayFabPartyChatControl> PlayFabPartyChatStateChange::get_chat_control() const { return m_chat_control; }
Ref<PlayFabResult> PlayFabPartyChatStateChange::get_result() const { return m_result; }
String PlayFabPartyChatStateChange::get_reason() const { return m_reason; }

// ---------------------------------------------------------------------------
// PlayFabPartyChatControl

void PlayFabPartyChatControl::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_id"), &PlayFabPartyChatControl::get_id);
    ClassDB::bind_method(D_METHOD("get_user"), &PlayFabPartyChatControl::get_user);
    ClassDB::bind_method(D_METHOD("is_voice_enabled"), &PlayFabPartyChatControl::is_voice_enabled);
    ClassDB::bind_method(D_METHOD("is_text_enabled"), &PlayFabPartyChatControl::is_text_enabled);
    ClassDB::bind_method(D_METHOD("is_transcription_enabled"), &PlayFabPartyChatControl::is_transcription_enabled);
    ClassDB::bind_method(D_METHOD("is_local"), &PlayFabPartyChatControl::is_local);
    ClassDB::bind_method(D_METHOD("send_text_async", "targets", "message", "config"), &PlayFabPartyChatControl::send_text_async, DEFVAL(Ref<PlayFabPartyTextMessageConfig>()));
    ClassDB::bind_method(D_METHOD("set_permissions_async", "target", "permissions"), &PlayFabPartyChatControl::set_permissions_async);
    ClassDB::bind_method(D_METHOD("set_audio_muted_async", "target", "muted"), &PlayFabPartyChatControl::set_audio_muted_async);
    ClassDB::bind_method(D_METHOD("set_text_muted_async", "target", "muted"), &PlayFabPartyChatControl::set_text_muted_async);
    ClassDB::bind_method(D_METHOD("destroy_async"), &PlayFabPartyChatControl::destroy_async);

    ClassDB::bind_method(D_METHOD("get_local_chat_indicator"), &PlayFabPartyChatControl::get_local_chat_indicator);
    ClassDB::bind_method(D_METHOD("get_chat_indicator"), &PlayFabPartyChatControl::get_chat_indicator);
    ClassDB::bind_method(D_METHOD("get_audio_input_state"), &PlayFabPartyChatControl::get_audio_input_state);
    ClassDB::bind_method(D_METHOD("get_audio_output_state"), &PlayFabPartyChatControl::get_audio_output_state);
    ClassDB::bind_method(D_METHOD("get_audio_input_selection_type"), &PlayFabPartyChatControl::get_audio_input_selection_type);
    ClassDB::bind_method(D_METHOD("get_audio_output_selection_type"), &PlayFabPartyChatControl::get_audio_output_selection_type);
    ClassDB::bind_method(D_METHOD("get_audio_input_device_id"), &PlayFabPartyChatControl::get_audio_input_device_id);
    ClassDB::bind_method(D_METHOD("get_audio_output_device_id"), &PlayFabPartyChatControl::get_audio_output_device_id);
    ClassDB::bind_method(D_METHOD("is_audio_input_muted"), &PlayFabPartyChatControl::is_audio_input_muted);
    ClassDB::bind_method(D_METHOD("set_audio_input_muted_async", "muted"), &PlayFabPartyChatControl::set_audio_input_muted_async);
    ClassDB::bind_method(D_METHOD("get_audio_render_volume", "target"), &PlayFabPartyChatControl::get_audio_render_volume);
    ClassDB::bind_method(D_METHOD("set_audio_render_volume_async", "target", "volume"), &PlayFabPartyChatControl::set_audio_render_volume_async);
    ClassDB::bind_method(D_METHOD("get_audio_encoder_bitrate"), &PlayFabPartyChatControl::get_audio_encoder_bitrate);
    ClassDB::bind_method(D_METHOD("set_audio_encoder_bitrate_async", "bitrate"), &PlayFabPartyChatControl::set_audio_encoder_bitrate_async);
    ClassDB::bind_method(D_METHOD("get_voice_audio_options"), &PlayFabPartyChatControl::get_voice_audio_options);
    ClassDB::bind_method(D_METHOD("set_voice_audio_options_async", "options"), &PlayFabPartyChatControl::set_voice_audio_options_async);
    ClassDB::bind_method(D_METHOD("get_language"), &PlayFabPartyChatControl::get_language);
    ClassDB::bind_method(D_METHOD("set_language_async", "language_code"), &PlayFabPartyChatControl::set_language_async);
    ClassDB::bind_method(D_METHOD("get_transcription_options"), &PlayFabPartyChatControl::get_transcription_options);
    ClassDB::bind_method(D_METHOD("set_transcription_options_async", "options"), &PlayFabPartyChatControl::set_transcription_options_async);
    ClassDB::bind_method(D_METHOD("get_text_chat_options"), &PlayFabPartyChatControl::get_text_chat_options);
    ClassDB::bind_method(D_METHOD("set_text_chat_options_async", "options"), &PlayFabPartyChatControl::set_text_chat_options_async);
    ClassDB::bind_method(D_METHOD("get_permissions", "target"), &PlayFabPartyChatControl::get_permissions);
    ClassDB::bind_method(D_METHOD("is_audio_muted", "target"), &PlayFabPartyChatControl::is_audio_muted);
    ClassDB::bind_method(D_METHOD("is_text_muted", "target"), &PlayFabPartyChatControl::is_text_muted);
    ClassDB::bind_method(D_METHOD("populate_text_to_speech_profiles_async"), &PlayFabPartyChatControl::populate_text_to_speech_profiles_async);
    ClassDB::bind_method(D_METHOD("get_text_to_speech_profiles"), &PlayFabPartyChatControl::get_text_to_speech_profiles);
    ClassDB::bind_method(D_METHOD("get_text_to_speech_profile", "type"), &PlayFabPartyChatControl::get_text_to_speech_profile);
    ClassDB::bind_method(D_METHOD("set_text_to_speech_profile_async", "type", "profile_id"), &PlayFabPartyChatControl::set_text_to_speech_profile_async);
    ClassDB::bind_method(D_METHOD("synthesize_text_to_speech_async", "type", "text"), &PlayFabPartyChatControl::synthesize_text_to_speech_async);

    ADD_PROPERTY(PropertyInfo(Variant::STRING, "id", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_id");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "user", PROPERTY_HINT_RESOURCE_TYPE, "PlayFabUser", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_user");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "is_voice_enabled", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "is_voice_enabled");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "is_text_enabled", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "is_text_enabled");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "is_transcription_enabled", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "is_transcription_enabled");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "is_local", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "is_local");

    ADD_SIGNAL(MethodInfo("state_changed", PropertyInfo(Variant::OBJECT, "change", PROPERTY_HINT_RESOURCE_TYPE, "PlayFabPartyChatStateChange")));
    ADD_SIGNAL(MethodInfo("message_received", PropertyInfo(Variant::OBJECT, "message", PROPERTY_HINT_RESOURCE_TYPE, "PlayFabPartyChatMessage")));
    ADD_SIGNAL(MethodInfo("transcription_received", PropertyInfo(Variant::OBJECT, "message", PROPERTY_HINT_RESOURCE_TYPE, "PlayFabPartyChatMessage")));
}

void PlayFabPartyChatControl::attach(PlayFabParty *p_owner, Party::PartyChatControl *p_handle, bool p_local) {
    m_owner = p_owner;
    m_native_handle = p_handle;
    m_local = p_local;
}

void PlayFabPartyChatControl::set_snapshot(
        const String &p_id,
        const Ref<PlayFabUser> &p_user,
        bool p_voice_enabled,
        bool p_text_enabled,
        bool p_transcription_enabled,
        bool p_local) {
    m_id = p_id;
    m_user = p_user;
    m_voice_enabled = p_voice_enabled;
    m_text_enabled = p_text_enabled;
    m_transcription_enabled = p_transcription_enabled;
    m_local = p_local;
}

Party::PartyChatControl *PlayFabPartyChatControl::get_native_handle() const { return m_native_handle; }

void PlayFabPartyChatControl::detach_native() {
    m_owner = nullptr;
    m_native_handle = nullptr;
    m_voice_enabled = false;
    m_text_enabled = false;
    m_transcription_enabled = false;
    m_audio_input_state = PlayFabParty::AUDIO_INPUT_STATE_NO_INPUT;
    m_audio_output_state = PlayFabParty::AUDIO_OUTPUT_STATE_NO_OUTPUT;
    m_text_to_speech_profiles.clear();
}

String PlayFabPartyChatControl::get_id() const { return m_id; }
Ref<PlayFabUser> PlayFabPartyChatControl::get_user() const { return m_user; }
bool PlayFabPartyChatControl::is_voice_enabled() const { return m_voice_enabled; }
bool PlayFabPartyChatControl::is_text_enabled() const { return m_text_enabled; }
bool PlayFabPartyChatControl::is_transcription_enabled() const { return m_transcription_enabled; }
bool PlayFabPartyChatControl::is_local() const { return m_local; }

Signal PlayFabPartyChatControl::send_text_async(const Array &p_targets, const String &p_message, const Ref<PlayFabPartyTextMessageConfig> &p_config) {
    if (m_owner == nullptr || m_native_handle == nullptr || !m_local) {
        return detached_error_signal(E_NOT_VALID_STATE, PARTY_RESOURCE_NOT_READY,
                "PlayFabPartyChatControl.send_text_async requires a connected local chat control.");
    }
    Party::PartyLocalChatControl *local_handle = static_cast<Party::PartyLocalChatControl *>(m_native_handle);
    std::vector<Party::PartyChatControl *> targets;
    for (int i = 0; i < p_targets.size(); ++i) {
        Ref<PlayFabPartyChatControl> target = p_targets[i];
        if (target.is_valid() && target->get_native_handle() != nullptr) {
            targets.push_back(target->get_native_handle());
        }
    }
    return m_owner->_send_text_via_chat_control(local_handle, targets, p_message, p_config);
}

Signal PlayFabPartyChatControl::set_permissions_async(const Ref<PlayFabPartyChatControl> &p_target, int64_t p_permissions) {
    if (m_owner == nullptr || m_native_handle == nullptr || !m_local) {
        return detached_error_signal(E_NOT_VALID_STATE, PARTY_CHAT_PERMISSION_FAILED,
                "PlayFabPartyChatControl.set_permissions_async requires a connected local chat control.");
    }
    if (!p_target.is_valid() || p_target->get_native_handle() == nullptr) {
        return detached_error_signal(E_INVALIDARG, PARTY_CHAT_PERMISSION_FAILED,
                "PlayFabPartyChatControl.set_permissions_async requires a target chat control.");
    }
    return m_owner->_set_chat_permissions(static_cast<Party::PartyLocalChatControl *>(m_native_handle), p_target->get_native_handle(), p_permissions);
}

Signal PlayFabPartyChatControl::set_audio_muted_async(const Ref<PlayFabPartyChatControl> &p_target, bool p_muted) {
    if (m_owner == nullptr || m_native_handle == nullptr || !m_local) {
        return detached_error_signal(E_NOT_VALID_STATE, PARTY_CHAT_PERMISSION_FAILED,
                "PlayFabPartyChatControl.set_audio_muted_async requires a connected local chat control.");
    }
    if (!p_target.is_valid() || p_target->get_native_handle() == nullptr) {
        return detached_error_signal(E_INVALIDARG, PARTY_CHAT_PERMISSION_FAILED,
                "PlayFabPartyChatControl.set_audio_muted_async requires a target chat control.");
    }
    return m_owner->_set_incoming_audio_muted(static_cast<Party::PartyLocalChatControl *>(m_native_handle), p_target->get_native_handle(), p_muted);
}

Signal PlayFabPartyChatControl::set_text_muted_async(const Ref<PlayFabPartyChatControl> &p_target, bool p_muted) {
    if (m_owner == nullptr || m_native_handle == nullptr || !m_local) {
        return detached_error_signal(E_NOT_VALID_STATE, PARTY_CHAT_PERMISSION_FAILED,
                "PlayFabPartyChatControl.set_text_muted_async requires a connected local chat control.");
    }
    if (!p_target.is_valid() || p_target->get_native_handle() == nullptr) {
        return detached_error_signal(E_INVALIDARG, PARTY_CHAT_PERMISSION_FAILED,
                "PlayFabPartyChatControl.set_text_muted_async requires a target chat control.");
    }
    return m_owner->_set_incoming_text_muted(static_cast<Party::PartyLocalChatControl *>(m_native_handle), p_target->get_native_handle(), p_muted);
}

Signal PlayFabPartyChatControl::destroy_async() {
    if (m_owner == nullptr) {
        return detached_ok_signal();
    }
    return m_owner->_destroy_chat_control(Ref<PlayFabPartyChatControl>(this));
}

// --- Chat indicators -------------------------------------------------------

int64_t PlayFabPartyChatControl::get_local_chat_indicator() const {
    if (!m_local || m_native_handle == nullptr) {
        return PlayFabParty::LOCAL_CHAT_INDICATOR_NO_AUDIO_INPUT;
    }
    Party::PartyLocalChatControlChatIndicator indicator = Party::PartyLocalChatControlChatIndicator::Silent;
    PartyError err = static_cast<Party::PartyLocalChatControl *>(m_native_handle)->GetLocalChatIndicator(&indicator);
    if (PARTY_FAILED(err)) {
        return PlayFabParty::LOCAL_CHAT_INDICATOR_NO_AUDIO_INPUT;
    }
    return static_cast<int64_t>(indicator);
}

int64_t PlayFabPartyChatControl::get_chat_indicator() const {
    if (m_owner == nullptr || m_native_handle == nullptr || m_local) {
        return PlayFabParty::CHAT_INDICATOR_SILENT;
    }
    Party::PartyLocalChatControl *local = m_owner->_resolve_local_native_chat_control(Ref<PlayFabUser>());
    if (local == nullptr) {
        return PlayFabParty::CHAT_INDICATOR_SILENT;
    }
    Party::PartyChatControlChatIndicator indicator = Party::PartyChatControlChatIndicator::Silent;
    PartyError err = local->GetChatIndicator(m_native_handle, &indicator);
    if (PARTY_FAILED(err)) {
        return PlayFabParty::CHAT_INDICATOR_SILENT;
    }
    return static_cast<int64_t>(indicator);
}

// --- Audio device state / selection ----------------------------------------

int64_t PlayFabPartyChatControl::get_audio_input_state() const { return m_audio_input_state; }
int64_t PlayFabPartyChatControl::get_audio_output_state() const { return m_audio_output_state; }

int64_t PlayFabPartyChatControl::get_audio_input_selection_type() const {
    if (!m_local || m_native_handle == nullptr) {
        return PlayFabParty::AUDIO_DEVICE_SELECTION_NONE;
    }
    Party::PartyAudioDeviceSelectionType type = Party::PartyAudioDeviceSelectionType::None;
    PartyString context = nullptr;
    PartyString device_id = nullptr;
    PartyError err = static_cast<Party::PartyLocalChatControl *>(m_native_handle)->GetAudioInput(&type, &context, &device_id);
    return PARTY_FAILED(err) ? int64_t(PlayFabParty::AUDIO_DEVICE_SELECTION_NONE) : static_cast<int64_t>(type);
}

int64_t PlayFabPartyChatControl::get_audio_output_selection_type() const {
    if (!m_local || m_native_handle == nullptr) {
        return PlayFabParty::AUDIO_DEVICE_SELECTION_NONE;
    }
    Party::PartyAudioDeviceSelectionType type = Party::PartyAudioDeviceSelectionType::None;
    PartyString context = nullptr;
    PartyString device_id = nullptr;
    PartyError err = static_cast<Party::PartyLocalChatControl *>(m_native_handle)->GetAudioOutput(&type, &context, &device_id);
    return PARTY_FAILED(err) ? int64_t(PlayFabParty::AUDIO_DEVICE_SELECTION_NONE) : static_cast<int64_t>(type);
}

String PlayFabPartyChatControl::get_audio_input_device_id() const {
    if (!m_local || m_native_handle == nullptr) {
        return String();
    }
    Party::PartyAudioDeviceSelectionType type = Party::PartyAudioDeviceSelectionType::None;
    PartyString context = nullptr;
    PartyString device_id = nullptr;
    PartyError err = static_cast<Party::PartyLocalChatControl *>(m_native_handle)->GetAudioInput(&type, &context, &device_id);
    return PARTY_FAILED(err) ? String() : party_string(device_id);
}

String PlayFabPartyChatControl::get_audio_output_device_id() const {
    if (!m_local || m_native_handle == nullptr) {
        return String();
    }
    Party::PartyAudioDeviceSelectionType type = Party::PartyAudioDeviceSelectionType::None;
    PartyString context = nullptr;
    PartyString device_id = nullptr;
    PartyError err = static_cast<Party::PartyLocalChatControl *>(m_native_handle)->GetAudioOutput(&type, &context, &device_id);
    return PARTY_FAILED(err) ? String() : party_string(device_id);
}

// --- Local capture mute ----------------------------------------------------

bool PlayFabPartyChatControl::is_audio_input_muted() const {
    if (!m_local || m_native_handle == nullptr) {
        return false;
    }
    PartyBool muted = 0;
    PartyError err = static_cast<Party::PartyLocalChatControl *>(m_native_handle)->GetAudioInputMuted(&muted);
    return PARTY_FAILED(err) ? false : muted != 0;
}

Signal PlayFabPartyChatControl::set_audio_input_muted_async(bool p_muted) {
    if (m_owner == nullptr || m_native_handle == nullptr || !m_local) {
        return detached_error_signal(E_NOT_VALID_STATE, PARTY_CHAT_PERMISSION_FAILED,
                "PlayFabPartyChatControl.set_audio_input_muted_async requires a local chat control.");
    }
    return m_owner->_set_audio_input_muted(static_cast<Party::PartyLocalChatControl *>(m_native_handle), p_muted);
}

// --- Per-target render volume ----------------------------------------------

float PlayFabPartyChatControl::get_audio_render_volume(const Ref<PlayFabPartyChatControl> &p_target) const {
    if (!m_local || m_native_handle == nullptr || !p_target.is_valid() || p_target->get_native_handle() == nullptr) {
        return 0.0f;
    }
    float volume = 0.0f;
    PartyError err = static_cast<Party::PartyLocalChatControl *>(m_native_handle)->GetAudioRenderVolume(p_target->get_native_handle(), &volume);
    return PARTY_FAILED(err) ? 0.0f : volume;
}

Signal PlayFabPartyChatControl::set_audio_render_volume_async(const Ref<PlayFabPartyChatControl> &p_target, double p_volume) {
    if (m_owner == nullptr || m_native_handle == nullptr || !m_local) {
        return detached_error_signal(E_NOT_VALID_STATE, PARTY_CHAT_PERMISSION_FAILED,
                "PlayFabPartyChatControl.set_audio_render_volume_async requires a local chat control.");
    }
    if (!p_target.is_valid() || p_target->get_native_handle() == nullptr) {
        return detached_error_signal(E_INVALIDARG, PARTY_CHAT_PERMISSION_FAILED,
                "PlayFabPartyChatControl.set_audio_render_volume_async requires a target chat control.");
    }
    return m_owner->_set_audio_render_volume(static_cast<Party::PartyLocalChatControl *>(m_native_handle), p_target->get_native_handle(), p_volume);
}

// --- Encoder / voice processing --------------------------------------------

int64_t PlayFabPartyChatControl::get_audio_encoder_bitrate() const {
    if (!m_local || m_native_handle == nullptr) {
        return 0;
    }
    uint32_t bitrate = 0;
    PartyError err = static_cast<Party::PartyLocalChatControl *>(m_native_handle)->GetAudioEncoderBitrate(&bitrate);
    return PARTY_FAILED(err) ? 0 : static_cast<int64_t>(bitrate);
}

Signal PlayFabPartyChatControl::set_audio_encoder_bitrate_async(int64_t p_bitrate) {
    if (m_owner == nullptr || m_native_handle == nullptr || !m_local) {
        return detached_error_signal(E_NOT_VALID_STATE, PARTY_CHAT_CONTROL_CREATE_FAILED,
                "PlayFabPartyChatControl.set_audio_encoder_bitrate_async requires a local chat control.");
    }
    if (p_bitrate < 0 || p_bitrate > static_cast<int64_t>(UINT32_MAX)) {
        return detached_error_signal(E_INVALIDARG, PARTY_INVALID_OPTIONS,
                "PlayFabPartyChatControl.set_audio_encoder_bitrate_async bitrate must be between 0 and 4294967295.");
    }
    Party::PartyLocalChatControl *local = static_cast<Party::PartyLocalChatControl *>(m_native_handle);
    const uint32_t bitrate = static_cast<uint32_t>(p_bitrate);
    return m_owner->_dispatch_chat_control_operation(
            local,
            PlayFabParty::PENDING_SET_AUDIO_ENCODER_BITRATE,
            PARTY_CHAT_CONTROL_CREATE_FAILED,
            "PartyLocalChatControl::SetAudioEncoderBitrate",
            [local, bitrate](void *p_async) { return local->SetAudioEncoderBitrate(bitrate, p_async); });
}

int64_t PlayFabPartyChatControl::get_voice_audio_options() const {
    if (!m_local || m_native_handle == nullptr) {
        return PlayFabParty::VOICE_AUDIO_OPTION_NONE;
    }
    Party::PartyVoiceAudioOptions options = Party::PartyVoiceAudioOptions::None;
    PartyError err = static_cast<Party::PartyLocalChatControl *>(m_native_handle)->GetVoiceAudioOptions(&options);
    return PARTY_FAILED(err) ? int64_t(PlayFabParty::VOICE_AUDIO_OPTION_NONE) : static_cast<int64_t>(options);
}

Signal PlayFabPartyChatControl::set_voice_audio_options_async(int64_t p_options) {
    if (m_owner == nullptr || m_native_handle == nullptr || !m_local) {
        return detached_error_signal(E_NOT_VALID_STATE, PARTY_CHAT_CONTROL_CREATE_FAILED,
                "PlayFabPartyChatControl.set_voice_audio_options_async requires a local chat control.");
    }
    // SetVoiceAudioOptions is synchronous in the Party SDK; wrap the result so
    // callers get the same awaitable shape as the other setters.
    PartyError err = static_cast<Party::PartyLocalChatControl *>(m_native_handle)
                             ->SetVoiceAudioOptions(static_cast<Party::PartyVoiceAudioOptions>(p_options));
    if (PARTY_FAILED(err)) {
        return detached_error_signal(E_FAIL, PARTY_CHAT_CONTROL_CREATE_FAILED,
                vformat("PartyLocalChatControl::SetVoiceAudioOptions failed (0x%x).", static_cast<int64_t>(err)));
    }
    return detached_ok_signal();
}

// --- Language / transcription / text-chat options ---------------------------

String PlayFabPartyChatControl::get_language() const {
    if (!m_local || m_native_handle == nullptr) {
        return String();
    }
    PartyString language = nullptr;
    PartyError err = static_cast<Party::PartyLocalChatControl *>(m_native_handle)->GetLanguage(&language);
    return PARTY_FAILED(err) ? String() : party_string(language);
}

Signal PlayFabPartyChatControl::set_language_async(const String &p_language_code) {
    if (m_owner == nullptr || m_native_handle == nullptr || !m_local) {
        return detached_error_signal(E_NOT_VALID_STATE, PARTY_CHAT_CONTROL_CREATE_FAILED,
                "PlayFabPartyChatControl.set_language_async requires a local chat control.");
    }
    Party::PartyLocalChatControl *local = static_cast<Party::PartyLocalChatControl *>(m_native_handle);
    // The SDK copies the string during the call, but the CharString must stay
    // alive for the duration of the lambda invocation below, so capture by value.
    const CharString language_utf8 = p_language_code.utf8();
    return m_owner->_dispatch_chat_control_operation(
            local,
            PlayFabParty::PENDING_SET_LANGUAGE,
            PARTY_CHAT_CONTROL_CREATE_FAILED,
            "PartyLocalChatControl::SetLanguage",
            [local, language_utf8](void *p_async) {
                return local->SetLanguage(language_utf8.length() > 0 ? language_utf8.get_data() : nullptr, p_async);
            });
}

int64_t PlayFabPartyChatControl::get_transcription_options() const {
    if (!m_local || m_native_handle == nullptr) {
        return PlayFabParty::TRANSCRIPTION_OPTION_NONE;
    }
    Party::PartyVoiceChatTranscriptionOptions options = Party::PartyVoiceChatTranscriptionOptions::None;
    PartyError err = static_cast<Party::PartyLocalChatControl *>(m_native_handle)->GetTranscriptionOptions(&options);
    return PARTY_FAILED(err) ? int64_t(PlayFabParty::TRANSCRIPTION_OPTION_NONE) : static_cast<int64_t>(options);
}

Signal PlayFabPartyChatControl::set_transcription_options_async(int64_t p_options) {
    if (m_owner == nullptr || m_native_handle == nullptr || !m_local) {
        return detached_error_signal(E_NOT_VALID_STATE, PARTY_CHAT_CONTROL_CREATE_FAILED,
                "PlayFabPartyChatControl.set_transcription_options_async requires a local chat control.");
    }
    Party::PartyLocalChatControl *local = static_cast<Party::PartyLocalChatControl *>(m_native_handle);
    const auto options = static_cast<Party::PartyVoiceChatTranscriptionOptions>(p_options);
    return m_owner->_dispatch_chat_control_operation(
            local,
            PlayFabParty::PENDING_SET_TRANSCRIPTION_OPTIONS,
            PARTY_CHAT_CONTROL_CREATE_FAILED,
            "PartyLocalChatControl::SetTranscriptionOptions",
            [local, options](void *p_async) { return local->SetTranscriptionOptions(options, p_async); });
}

int64_t PlayFabPartyChatControl::get_text_chat_options() const {
    if (!m_local || m_native_handle == nullptr) {
        return PlayFabParty::TEXT_CHAT_OPTION_NONE;
    }
    Party::PartyTextChatOptions options = Party::PartyTextChatOptions::None;
    PartyError err = static_cast<Party::PartyLocalChatControl *>(m_native_handle)->GetTextChatOptions(&options);
    return PARTY_FAILED(err) ? int64_t(PlayFabParty::TEXT_CHAT_OPTION_NONE) : static_cast<int64_t>(options);
}

Signal PlayFabPartyChatControl::set_text_chat_options_async(int64_t p_options) {
    if (m_owner == nullptr || m_native_handle == nullptr || !m_local) {
        return detached_error_signal(E_NOT_VALID_STATE, PARTY_CHAT_CONTROL_CREATE_FAILED,
                "PlayFabPartyChatControl.set_text_chat_options_async requires a local chat control.");
    }
    Party::PartyLocalChatControl *local = static_cast<Party::PartyLocalChatControl *>(m_native_handle);
    const auto options = static_cast<Party::PartyTextChatOptions>(p_options);
    return m_owner->_dispatch_chat_control_operation(
            local,
            PlayFabParty::PENDING_SET_TEXT_CHAT_OPTIONS,
            PARTY_CHAT_CONTROL_CREATE_FAILED,
            "PartyLocalChatControl::SetTextChatOptions",
            [local, options](void *p_async) { return local->SetTextChatOptions(options, p_async); });
}

// --- Readback ---------------------------------------------------------------

int64_t PlayFabPartyChatControl::get_permissions(const Ref<PlayFabPartyChatControl> &p_target) const {
    if (m_owner == nullptr || !m_local || m_native_handle == nullptr || !p_target.is_valid() || p_target->get_native_handle() == nullptr) {
        return PlayFabParty::CHAT_PERMISSION_NONE;
    }
    Party::PartyChatPermissionOptions native = Party::PartyChatPermissionOptions::None;
    PartyError err = static_cast<Party::PartyLocalChatControl *>(m_native_handle)->GetPermissions(p_target->get_native_handle(), &native);
    if (PARTY_FAILED(err)) {
        return PlayFabParty::CHAT_PERMISSION_NONE;
    }
    return m_owner->_translate_chat_permissions_from_native(static_cast<int32_t>(native));
}

bool PlayFabPartyChatControl::is_audio_muted(const Ref<PlayFabPartyChatControl> &p_target) const {
    if (!m_local || m_native_handle == nullptr || !p_target.is_valid() || p_target->get_native_handle() == nullptr) {
        return false;
    }
    PartyBool muted = 0;
    PartyError err = static_cast<Party::PartyLocalChatControl *>(m_native_handle)->GetIncomingAudioMuted(p_target->get_native_handle(), &muted);
    return PARTY_FAILED(err) ? false : muted != 0;
}

bool PlayFabPartyChatControl::is_text_muted(const Ref<PlayFabPartyChatControl> &p_target) const {
    if (!m_local || m_native_handle == nullptr || !p_target.is_valid() || p_target->get_native_handle() == nullptr) {
        return false;
    }
    PartyBool muted = 0;
    PartyError err = static_cast<Party::PartyLocalChatControl *>(m_native_handle)->GetIncomingTextMuted(p_target->get_native_handle(), &muted);
    return PARTY_FAILED(err) ? false : muted != 0;
}

// --- Text to speech ---------------------------------------------------------

Signal PlayFabPartyChatControl::populate_text_to_speech_profiles_async() {
    if (m_owner == nullptr || m_native_handle == nullptr || !m_local) {
        return detached_error_signal(E_NOT_VALID_STATE, PARTY_CHAT_CONTROL_CREATE_FAILED,
                "PlayFabPartyChatControl.populate_text_to_speech_profiles_async requires a local chat control.");
    }
    Party::PartyLocalChatControl *local = static_cast<Party::PartyLocalChatControl *>(m_native_handle);
    return m_owner->_dispatch_chat_control_operation(
            local,
            PlayFabParty::PENDING_POPULATE_TEXT_TO_SPEECH_PROFILES,
            PARTY_CHAT_CONTROL_CREATE_FAILED,
            "PartyLocalChatControl::PopulateAvailableTextToSpeechProfiles",
            [local](void *p_async) { return local->PopulateAvailableTextToSpeechProfiles(p_async); });
}

Array PlayFabPartyChatControl::get_text_to_speech_profiles() const {
    return m_text_to_speech_profiles.duplicate();
}

Ref<PlayFabPartyTextToSpeechProfile> PlayFabPartyChatControl::get_text_to_speech_profile(int64_t p_type) const {
    if (!m_local || m_native_handle == nullptr) {
        return Ref<PlayFabPartyTextToSpeechProfile>();
    }
    Party::PartyTextToSpeechProfile *profile = nullptr;
    PartyError err = static_cast<Party::PartyLocalChatControl *>(m_native_handle)
                             ->GetTextToSpeechProfile(static_cast<Party::PartySynthesizeTextToSpeechType>(p_type), &profile);
    if (PARTY_FAILED(err) || profile == nullptr) {
        return Ref<PlayFabPartyTextToSpeechProfile>();
    }
    return text_to_speech_profile_snapshot(profile);
}

Signal PlayFabPartyChatControl::set_text_to_speech_profile_async(int64_t p_type, const String &p_profile_id) {
    if (m_owner == nullptr || m_native_handle == nullptr || !m_local) {
        return detached_error_signal(E_NOT_VALID_STATE, PARTY_CHAT_CONTROL_CREATE_FAILED,
                "PlayFabPartyChatControl.set_text_to_speech_profile_async requires a local chat control.");
    }
    if (p_profile_id.is_empty()) {
        return detached_error_signal(E_INVALIDARG, PARTY_INVALID_OPTIONS,
                "PlayFabPartyChatControl.set_text_to_speech_profile_async requires a profile identifier.");
    }
    Party::PartyLocalChatControl *local = static_cast<Party::PartyLocalChatControl *>(m_native_handle);
    const auto type = static_cast<Party::PartySynthesizeTextToSpeechType>(p_type);
    const CharString profile_utf8 = p_profile_id.utf8();
    return m_owner->_dispatch_chat_control_operation(
            local,
            PlayFabParty::PENDING_SET_TEXT_TO_SPEECH_PROFILE,
            PARTY_CHAT_CONTROL_CREATE_FAILED,
            "PartyLocalChatControl::SetTextToSpeechProfile",
            [local, type, profile_utf8](void *p_async) { return local->SetTextToSpeechProfile(type, profile_utf8.get_data(), p_async); });
}

Signal PlayFabPartyChatControl::synthesize_text_to_speech_async(int64_t p_type, const String &p_text) {
    if (m_owner == nullptr || m_native_handle == nullptr || !m_local) {
        return detached_error_signal(E_NOT_VALID_STATE, PARTY_CHAT_CONTROL_CREATE_FAILED,
                "PlayFabPartyChatControl.synthesize_text_to_speech_async requires a local chat control.");
    }
    if (p_text.is_empty()) {
        return detached_error_signal(E_INVALIDARG, PARTY_INVALID_OPTIONS,
                "PlayFabPartyChatControl.synthesize_text_to_speech_async requires non-empty text.");
    }
    Party::PartyLocalChatControl *local = static_cast<Party::PartyLocalChatControl *>(m_native_handle);
    const auto type = static_cast<Party::PartySynthesizeTextToSpeechType>(p_type);
    const CharString text_utf8 = p_text.utf8();
    return m_owner->_dispatch_chat_control_operation(
            local,
            PlayFabParty::PENDING_SYNTHESIZE_TEXT_TO_SPEECH,
            PARTY_CHAT_CONTROL_CREATE_FAILED,
            "PartyLocalChatControl::SynthesizeTextToSpeech",
            [local, type, text_utf8](void *p_async) { return local->SynthesizeTextToSpeech(type, text_utf8.get_data(), p_async); });
}

// ---------------------------------------------------------------------------
// PlayFabPartyChat

void PlayFabPartyChat::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_local_chat_control", "user"), &PlayFabPartyChat::get_local_chat_control);
    ClassDB::bind_method(D_METHOD("get_chat_controls"), &PlayFabPartyChat::get_chat_controls);
    ClassDB::bind_method(D_METHOD("get_remote_entity_keys"), &PlayFabPartyChat::get_remote_entity_keys);
    ClassDB::bind_method(D_METHOD("get_chat_control", "entity_key"), &PlayFabPartyChat::get_chat_control);
    ClassDB::bind_method(D_METHOD("send_text_async", "message", "target_entity_keys", "config"),
            &PlayFabPartyChat::send_text_async,
            DEFVAL(Array()),
            DEFVAL(Ref<PlayFabPartyTextMessageConfig>()));
    ClassDB::bind_method(D_METHOD("set_chat_permissions_async", "entity_key", "permissions"), &PlayFabPartyChat::set_chat_permissions_async);
    ClassDB::bind_method(D_METHOD("set_audio_muted_async", "entity_key", "muted"), &PlayFabPartyChat::set_audio_muted_async);
    ClassDB::bind_method(D_METHOD("set_text_muted_async", "entity_key", "muted"), &PlayFabPartyChat::set_text_muted_async);
    ClassDB::bind_method(D_METHOD("create_local_chat_control_async", "user", "config"),
            &PlayFabPartyChat::create_local_chat_control_async,
            DEFVAL(Ref<PlayFabPartyConfig>()));
    ClassDB::bind_method(D_METHOD("destroy_local_chat_control_async", "user"), &PlayFabPartyChat::destroy_local_chat_control_async);

    ClassDB::bind_method(D_METHOD("get_local_chat_indicator", "user"), &PlayFabPartyChat::get_local_chat_indicator, DEFVAL(Ref<PlayFabUser>()));
    ClassDB::bind_method(D_METHOD("get_chat_indicator", "entity_key", "user"), &PlayFabPartyChat::get_chat_indicator, DEFVAL(Ref<PlayFabUser>()));
    ClassDB::bind_method(D_METHOD("get_chat_indicators", "user"), &PlayFabPartyChat::get_chat_indicators, DEFVAL(Ref<PlayFabUser>()));
    ClassDB::bind_method(D_METHOD("is_audio_input_muted", "user"), &PlayFabPartyChat::is_audio_input_muted, DEFVAL(Ref<PlayFabUser>()));
    ClassDB::bind_method(D_METHOD("set_audio_input_muted_async", "muted", "user"), &PlayFabPartyChat::set_audio_input_muted_async, DEFVAL(Ref<PlayFabUser>()));
    ClassDB::bind_method(D_METHOD("get_audio_render_volume", "entity_key", "user"), &PlayFabPartyChat::get_audio_render_volume, DEFVAL(Ref<PlayFabUser>()));
    ClassDB::bind_method(D_METHOD("set_audio_render_volume_async", "entity_key", "volume", "user"), &PlayFabPartyChat::set_audio_render_volume_async, DEFVAL(Ref<PlayFabUser>()));
    ClassDB::bind_method(D_METHOD("get_chat_permissions", "entity_key", "user"), &PlayFabPartyChat::get_chat_permissions, DEFVAL(Ref<PlayFabUser>()));
    ClassDB::bind_method(D_METHOD("is_audio_muted", "entity_key", "user"), &PlayFabPartyChat::is_audio_muted, DEFVAL(Ref<PlayFabUser>()));
    ClassDB::bind_method(D_METHOD("is_text_muted", "entity_key", "user"), &PlayFabPartyChat::is_text_muted, DEFVAL(Ref<PlayFabUser>()));
    ClassDB::bind_method(D_METHOD("get_language", "user"), &PlayFabPartyChat::get_language, DEFVAL(Ref<PlayFabUser>()));
    ClassDB::bind_method(D_METHOD("set_language_async", "language_code", "user"), &PlayFabPartyChat::set_language_async, DEFVAL(Ref<PlayFabUser>()));
    ClassDB::bind_method(D_METHOD("get_transcription_options", "user"), &PlayFabPartyChat::get_transcription_options, DEFVAL(Ref<PlayFabUser>()));
    ClassDB::bind_method(D_METHOD("set_transcription_options_async", "options", "user"), &PlayFabPartyChat::set_transcription_options_async, DEFVAL(Ref<PlayFabUser>()));
    ClassDB::bind_method(D_METHOD("get_text_chat_options", "user"), &PlayFabPartyChat::get_text_chat_options, DEFVAL(Ref<PlayFabUser>()));
    ClassDB::bind_method(D_METHOD("set_text_chat_options_async", "options", "user"), &PlayFabPartyChat::set_text_chat_options_async, DEFVAL(Ref<PlayFabUser>()));
    ClassDB::bind_method(D_METHOD("get_audio_encoder_bitrate", "user"), &PlayFabPartyChat::get_audio_encoder_bitrate, DEFVAL(Ref<PlayFabUser>()));
    ClassDB::bind_method(D_METHOD("set_audio_encoder_bitrate_async", "bitrate", "user"), &PlayFabPartyChat::set_audio_encoder_bitrate_async, DEFVAL(Ref<PlayFabUser>()));
    ClassDB::bind_method(D_METHOD("get_voice_audio_options", "user"), &PlayFabPartyChat::get_voice_audio_options, DEFVAL(Ref<PlayFabUser>()));
    ClassDB::bind_method(D_METHOD("set_voice_audio_options_async", "options", "user"), &PlayFabPartyChat::set_voice_audio_options_async, DEFVAL(Ref<PlayFabUser>()));
    ClassDB::bind_method(D_METHOD("get_audio_input_state", "user"), &PlayFabPartyChat::get_audio_input_state, DEFVAL(Ref<PlayFabUser>()));
    ClassDB::bind_method(D_METHOD("get_audio_output_state", "user"), &PlayFabPartyChat::get_audio_output_state, DEFVAL(Ref<PlayFabUser>()));
    ClassDB::bind_method(D_METHOD("populate_text_to_speech_profiles_async", "user"), &PlayFabPartyChat::populate_text_to_speech_profiles_async, DEFVAL(Ref<PlayFabUser>()));
    ClassDB::bind_method(D_METHOD("get_text_to_speech_profiles", "user"), &PlayFabPartyChat::get_text_to_speech_profiles, DEFVAL(Ref<PlayFabUser>()));
    ClassDB::bind_method(D_METHOD("get_text_to_speech_profile", "type", "user"), &PlayFabPartyChat::get_text_to_speech_profile, DEFVAL(Ref<PlayFabUser>()));
    ClassDB::bind_method(D_METHOD("set_text_to_speech_profile_async", "type", "profile_id", "user"), &PlayFabPartyChat::set_text_to_speech_profile_async, DEFVAL(Ref<PlayFabUser>()));
    ClassDB::bind_method(D_METHOD("synthesize_text_to_speech_async", "type", "text", "user"), &PlayFabPartyChat::synthesize_text_to_speech_async, DEFVAL(Ref<PlayFabUser>()));

    ADD_SIGNAL(MethodInfo("state_changed", PropertyInfo(Variant::OBJECT, "change", PROPERTY_HINT_RESOURCE_TYPE, "PlayFabPartyChatStateChange")));
    ADD_SIGNAL(MethodInfo("chat_control_added", PropertyInfo(Variant::DICTIONARY, "entity_key"), PropertyInfo(Variant::OBJECT, "chat_control", PROPERTY_HINT_RESOURCE_TYPE, "PlayFabPartyChatControl")));
    ADD_SIGNAL(MethodInfo("chat_control_removed", PropertyInfo(Variant::DICTIONARY, "entity_key")));
    ADD_SIGNAL(MethodInfo("text_message_received", PropertyInfo(Variant::DICTIONARY, "entity_key"), PropertyInfo(Variant::OBJECT, "message", PROPERTY_HINT_RESOURCE_TYPE, "PlayFabPartyChatMessage")));
    ADD_SIGNAL(MethodInfo("transcription_received", PropertyInfo(Variant::DICTIONARY, "entity_key"), PropertyInfo(Variant::OBJECT, "message", PROPERTY_HINT_RESOURCE_TYPE, "PlayFabPartyChatMessage")));
    ADD_SIGNAL(MethodInfo("chat_permissions_changed", PropertyInfo(Variant::DICTIONARY, "entity_key"), PropertyInfo(Variant::INT, "permissions")));
    ADD_SIGNAL(MethodInfo("audio_muted_changed", PropertyInfo(Variant::DICTIONARY, "entity_key"), PropertyInfo(Variant::BOOL, "muted")));
    ADD_SIGNAL(MethodInfo("text_muted_changed", PropertyInfo(Variant::DICTIONARY, "entity_key"), PropertyInfo(Variant::BOOL, "muted")));
}

void PlayFabPartyChat::set_owner(PlayFabParty *p_owner) { m_owner = p_owner; }

void PlayFabPartyChat::clear() {
    for (Ref<PlayFabPartyChatControl> control : m_chat_controls) {
        if (control.is_valid()) {
            control->detach_native();
        }
    }
    m_chat_controls.clear();
}

void PlayFabPartyChat::track(const Ref<PlayFabPartyChatControl> &p_chat_control) {
    if (!p_chat_control.is_valid()) {
        return;
    }
    if (m_chat_controls.find(p_chat_control) < 0) {
        m_chat_controls.push_back(p_chat_control);
    }
}

void PlayFabPartyChat::untrack(const Ref<PlayFabPartyChatControl> &p_chat_control) {
    if (!p_chat_control.is_valid()) {
        return;
    }
    int idx = m_chat_controls.find(p_chat_control);
    if (idx >= 0) {
        m_chat_controls.remove_at(idx);
    }
}

Ref<PlayFabPartyChatControl> PlayFabPartyChat::get_local_chat_control(const Ref<PlayFabUser> &p_user) const {
    if (!p_user.is_valid()) {
        return Ref<PlayFabPartyChatControl>();
    }
    for (int i = 0; i < m_chat_controls.size(); ++i) {
        Ref<PlayFabPartyChatControl> control = m_chat_controls[i];
        if (control.is_valid() && control->is_local() && control->get_user() == p_user) {
            return control;
        }
    }
    return Ref<PlayFabPartyChatControl>();
}

Array PlayFabPartyChat::get_chat_controls() const {
    return m_chat_controls.duplicate();
}

Party::PartyLocalChatControl *PlayFabPartyChat::_local_native_chat_control() const {
    if (m_owner == nullptr) {
        return nullptr;
    }
    for (const Ref<PlayFabPartyNetwork> &network : m_owner->m_networks) {
        if (network.is_valid()) {
            Party::PartyLocalChatControl *local = network->get_native_local_chat_control();
            if (local != nullptr) {
                return local;
            }
        }
    }
    return nullptr;
}

Array PlayFabPartyChat::get_remote_entity_keys() const {
    Array keys;
    for (int i = 0; i < m_chat_controls.size(); ++i) {
        Ref<PlayFabPartyChatControl> control = m_chat_controls[i];
        if (control.is_valid() && !control->is_local() && control->get_native_handle() != nullptr) {
            keys.push_back(entity_key_for_chat_control(control->get_native_handle()));
        }
    }
    return keys;
}

Ref<PlayFabPartyChatControl> PlayFabPartyChat::get_chat_control(const Dictionary &p_entity_key) const {
    for (int i = 0; i < m_chat_controls.size(); ++i) {
        Ref<PlayFabPartyChatControl> control = m_chat_controls[i];
        if (control.is_valid() && control->get_native_handle() != nullptr &&
                dictionary_entity_key_equals(entity_key_for_chat_control(control->get_native_handle()), p_entity_key)) {
            return control;
        }
    }
    return Ref<PlayFabPartyChatControl>();
}

Signal PlayFabPartyChat::send_text_async(const String &p_message, const Array &p_target_entity_keys, const Ref<PlayFabPartyTextMessageConfig> &p_config) {
    Party::PartyLocalChatControl *local = _local_native_chat_control();
    if (m_owner == nullptr || local == nullptr) {
        return detached_error_signal(E_NOT_VALID_STATE, PARTY_PEER_NOT_CONNECTED,
                "PlayFabPartyChat.send_text_async() requires a connected Party network with a local chat control.");
    }

    std::vector<Party::PartyChatControl *> targets;
    if (p_target_entity_keys.size() == 0) {
        // Empty target == broadcast to the full mesh: every remote chat
        // control the Party SDK has surfaced, no host relay.
        for (int i = 0; i < m_chat_controls.size(); ++i) {
            Ref<PlayFabPartyChatControl> control = m_chat_controls[i];
            if (control.is_valid() && !control->is_local() && control->get_native_handle() != nullptr) {
                targets.push_back(control->get_native_handle());
            }
        }
    } else {
        for (int i = 0; i < p_target_entity_keys.size(); ++i) {
            Dictionary entity_key = p_target_entity_keys[i];
            Ref<PlayFabPartyChatControl> control = get_chat_control(entity_key);
            if (control.is_null() || control->get_native_handle() == nullptr) {
                return detached_error_signal(E_INVALIDARG, PARTY_PEER_NOT_CONNECTED,
                        String("PlayFabPartyChat.send_text_async() unknown entity key ") + String(entity_key.get("id", "")) + ".");
            }
            targets.push_back(control->get_native_handle());
        }
    }

    return m_owner->_send_text_via_chat_control(local, targets, p_message, p_config);
}

Signal PlayFabPartyChat::set_chat_permissions_async(const Dictionary &p_entity_key, int64_t p_permissions) {
    Party::PartyLocalChatControl *local = _local_native_chat_control();
    if (m_owner == nullptr || local == nullptr) {
        return detached_error_signal(E_NOT_VALID_STATE, PARTY_PEER_NOT_CONNECTED,
                "PlayFabPartyChat.set_chat_permissions_async() requires a connected Party network with a local chat control.");
    }
    Ref<PlayFabPartyChatControl> control = get_chat_control(p_entity_key);
    if (control.is_null() || control->get_native_handle() == nullptr) {
        return detached_error_signal(E_INVALIDARG, PARTY_PEER_NOT_CONNECTED,
                String("PlayFabPartyChat.set_chat_permissions_async() unknown entity key ") + String(p_entity_key.get("id", "")) + ".");
    }
    bool succeeded = false;
    Signal completed = m_owner->_set_chat_permissions(local, control->get_native_handle(), p_permissions, &succeeded);
    if (succeeded) {
        emit_signal("chat_permissions_changed", p_entity_key, p_permissions);
    }
    return completed;
}

Signal PlayFabPartyChat::set_audio_muted_async(const Dictionary &p_entity_key, bool p_muted) {
    Party::PartyLocalChatControl *local = _local_native_chat_control();
    if (m_owner == nullptr || local == nullptr) {
        return detached_error_signal(E_NOT_VALID_STATE, PARTY_PEER_NOT_CONNECTED,
                "PlayFabPartyChat.set_audio_muted_async() requires a connected Party network with a local chat control.");
    }
    Ref<PlayFabPartyChatControl> control = get_chat_control(p_entity_key);
    if (control.is_null() || control->get_native_handle() == nullptr) {
        return detached_error_signal(E_INVALIDARG, PARTY_PEER_NOT_CONNECTED,
                String("PlayFabPartyChat.set_audio_muted_async() unknown entity key ") + String(p_entity_key.get("id", "")) + ".");
    }
    bool succeeded = false;
    Signal completed = m_owner->_set_incoming_audio_muted(local, control->get_native_handle(), p_muted, &succeeded);
    if (succeeded) {
        emit_signal("audio_muted_changed", p_entity_key, p_muted);
    }
    return completed;
}

Signal PlayFabPartyChat::set_text_muted_async(const Dictionary &p_entity_key, bool p_muted) {
    Party::PartyLocalChatControl *local = _local_native_chat_control();
    if (m_owner == nullptr || local == nullptr) {
        return detached_error_signal(E_NOT_VALID_STATE, PARTY_PEER_NOT_CONNECTED,
                "PlayFabPartyChat.set_text_muted_async() requires a connected Party network with a local chat control.");
    }
    Ref<PlayFabPartyChatControl> control = get_chat_control(p_entity_key);
    if (control.is_null() || control->get_native_handle() == nullptr) {
        return detached_error_signal(E_INVALIDARG, PARTY_PEER_NOT_CONNECTED,
                String("PlayFabPartyChat.set_text_muted_async() unknown entity key ") + String(p_entity_key.get("id", "")) + ".");
    }
    bool succeeded = false;
    Signal completed = m_owner->_set_incoming_text_muted(local, control->get_native_handle(), p_muted, &succeeded);
    if (succeeded) {
        emit_signal("text_muted_changed", p_entity_key, p_muted);
    }
    return completed;
}

Signal PlayFabPartyChat::create_local_chat_control_async(const Ref<PlayFabUser> &p_user, const Ref<PlayFabPartyConfig> &p_config) {
    if (m_owner == nullptr) {
        return detached_error_signal(E_NOT_VALID_STATE, PARTY_RESOURCE_NOT_READY,
                "PlayFabPartyChat.create_local_chat_control_async() requires an initialized PlayFab.party.");
    }
    return m_owner->_create_local_chat_control(p_user, p_config);
}

Signal PlayFabPartyChat::destroy_local_chat_control_async(const Ref<PlayFabUser> &p_user) {
    if (m_owner == nullptr) {
        return detached_error_signal(E_NOT_VALID_STATE, PARTY_RESOURCE_NOT_READY,
                "PlayFabPartyChat.destroy_local_chat_control_async() requires an initialized PlayFab.party.");
    }
    return m_owner->_destroy_local_chat_control(p_user);
}

Ref<PlayFabPartyChatControl> PlayFabPartyChat::_resolve_local_control(const Ref<PlayFabUser> &p_user) const {
    if (p_user.is_valid()) {
        return get_local_chat_control(p_user);
    }
    for (int i = 0; i < m_chat_controls.size(); ++i) {
        Ref<PlayFabPartyChatControl> control = m_chat_controls[i];
        if (control.is_valid() && control->is_local() && control->get_native_handle() != nullptr) {
            return control;
        }
    }
    return Ref<PlayFabPartyChatControl>();
}

// Shared guard for the per-user convenience wrappers below: every one of them
// needs a local chat control, and the caller should see the same
// party_resource_not_ready failure when none exists yet.
#define PF_PARTY_CHAT_REQUIRE_LOCAL(m_method_name)                                                      \
    Ref<PlayFabPartyChatControl> local = _resolve_local_control(p_user);                                \
    if (local.is_null()) {                                                                              \
        return detached_error_signal(E_NOT_VALID_STATE, PARTY_RESOURCE_NOT_READY,                       \
                "PlayFabPartyChat." m_method_name "() requires a local chat control; call "             \
                "create_local_chat_control_async() first.");                                            \
    }

int64_t PlayFabPartyChat::get_local_chat_indicator(const Ref<PlayFabUser> &p_user) const {
    Ref<PlayFabPartyChatControl> local = _resolve_local_control(p_user);
    return local.is_valid() ? local->get_local_chat_indicator() : int64_t(PlayFabParty::LOCAL_CHAT_INDICATOR_NO_AUDIO_INPUT);
}

int64_t PlayFabPartyChat::get_chat_indicator(const Dictionary &p_entity_key, const Ref<PlayFabUser> &p_user) const {
    Ref<PlayFabPartyChatControl> local = _resolve_local_control(p_user);
    Ref<PlayFabPartyChatControl> target = get_chat_control(p_entity_key);
    if (local.is_null() || target.is_null() || target->get_native_handle() == nullptr) {
        return PlayFabParty::CHAT_INDICATOR_SILENT;
    }
    if (target->is_local()) {
        // A local control never has an incoming-audio indicator; report what its
        // own capture pipeline is doing so a roster row for the local player
        // still lights up while talking.
        const int64_t local_indicator = target->get_local_chat_indicator();
        return local_indicator == PlayFabParty::LOCAL_CHAT_INDICATOR_TALKING
                ? int64_t(PlayFabParty::CHAT_INDICATOR_TALKING)
                : int64_t(PlayFabParty::CHAT_INDICATOR_SILENT);
    }
    return target->get_chat_indicator();
}

Array PlayFabPartyChat::get_chat_indicators(const Ref<PlayFabUser> &p_user) const {
    Array indicators;
    Ref<PlayFabPartyChatControl> local = _resolve_local_control(p_user);
    if (local.is_null()) {
        return indicators;
    }
    for (int i = 0; i < m_chat_controls.size(); ++i) {
        Ref<PlayFabPartyChatControl> control = m_chat_controls[i];
        if (control.is_null() || control->is_local() || control->get_native_handle() == nullptr) {
            continue;
        }
        Dictionary entry;
        entry["entity_key"] = entity_key_for_chat_control(control->get_native_handle());
        entry["indicator"] = control->get_chat_indicator();
        indicators.push_back(entry);
    }
    return indicators;
}

bool PlayFabPartyChat::is_audio_input_muted(const Ref<PlayFabUser> &p_user) const {
    Ref<PlayFabPartyChatControl> local = _resolve_local_control(p_user);
    return local.is_valid() && local->is_audio_input_muted();
}

Signal PlayFabPartyChat::set_audio_input_muted_async(bool p_muted, const Ref<PlayFabUser> &p_user) {
    PF_PARTY_CHAT_REQUIRE_LOCAL("set_audio_input_muted_async")
    return local->set_audio_input_muted_async(p_muted);
}

float PlayFabPartyChat::get_audio_render_volume(const Dictionary &p_entity_key, const Ref<PlayFabUser> &p_user) const {
    Ref<PlayFabPartyChatControl> local = _resolve_local_control(p_user);
    Ref<PlayFabPartyChatControl> target = get_chat_control(p_entity_key);
    return local.is_valid() ? local->get_audio_render_volume(target) : 0.0f;
}

Signal PlayFabPartyChat::set_audio_render_volume_async(const Dictionary &p_entity_key, double p_volume, const Ref<PlayFabUser> &p_user) {
    PF_PARTY_CHAT_REQUIRE_LOCAL("set_audio_render_volume_async")
    Ref<PlayFabPartyChatControl> target = get_chat_control(p_entity_key);
    if (target.is_null() || target->get_native_handle() == nullptr) {
        return detached_error_signal(E_INVALIDARG, PARTY_PEER_NOT_CONNECTED,
                String("PlayFabPartyChat.set_audio_render_volume_async() unknown entity key ") + String(p_entity_key.get("id", "")) + ".");
    }
    return local->set_audio_render_volume_async(target, p_volume);
}

int64_t PlayFabPartyChat::get_chat_permissions(const Dictionary &p_entity_key, const Ref<PlayFabUser> &p_user) const {
    Ref<PlayFabPartyChatControl> local = _resolve_local_control(p_user);
    return local.is_valid() ? local->get_permissions(get_chat_control(p_entity_key)) : int64_t(PlayFabParty::CHAT_PERMISSION_NONE);
}

bool PlayFabPartyChat::is_audio_muted(const Dictionary &p_entity_key, const Ref<PlayFabUser> &p_user) const {
    Ref<PlayFabPartyChatControl> local = _resolve_local_control(p_user);
    return local.is_valid() && local->is_audio_muted(get_chat_control(p_entity_key));
}

bool PlayFabPartyChat::is_text_muted(const Dictionary &p_entity_key, const Ref<PlayFabUser> &p_user) const {
    Ref<PlayFabPartyChatControl> local = _resolve_local_control(p_user);
    return local.is_valid() && local->is_text_muted(get_chat_control(p_entity_key));
}

String PlayFabPartyChat::get_language(const Ref<PlayFabUser> &p_user) const {
    Ref<PlayFabPartyChatControl> local = _resolve_local_control(p_user);
    return local.is_valid() ? local->get_language() : String();
}

Signal PlayFabPartyChat::set_language_async(const String &p_language_code, const Ref<PlayFabUser> &p_user) {
    PF_PARTY_CHAT_REQUIRE_LOCAL("set_language_async")
    return local->set_language_async(p_language_code);
}

int64_t PlayFabPartyChat::get_transcription_options(const Ref<PlayFabUser> &p_user) const {
    Ref<PlayFabPartyChatControl> local = _resolve_local_control(p_user);
    return local.is_valid() ? local->get_transcription_options() : int64_t(PlayFabParty::TRANSCRIPTION_OPTION_NONE);
}

Signal PlayFabPartyChat::set_transcription_options_async(int64_t p_options, const Ref<PlayFabUser> &p_user) {
    PF_PARTY_CHAT_REQUIRE_LOCAL("set_transcription_options_async")
    return local->set_transcription_options_async(p_options);
}

int64_t PlayFabPartyChat::get_text_chat_options(const Ref<PlayFabUser> &p_user) const {
    Ref<PlayFabPartyChatControl> local = _resolve_local_control(p_user);
    return local.is_valid() ? local->get_text_chat_options() : int64_t(PlayFabParty::TEXT_CHAT_OPTION_NONE);
}

Signal PlayFabPartyChat::set_text_chat_options_async(int64_t p_options, const Ref<PlayFabUser> &p_user) {
    PF_PARTY_CHAT_REQUIRE_LOCAL("set_text_chat_options_async")
    return local->set_text_chat_options_async(p_options);
}

int64_t PlayFabPartyChat::get_audio_encoder_bitrate(const Ref<PlayFabUser> &p_user) const {
    Ref<PlayFabPartyChatControl> local = _resolve_local_control(p_user);
    return local.is_valid() ? local->get_audio_encoder_bitrate() : 0;
}

Signal PlayFabPartyChat::set_audio_encoder_bitrate_async(int64_t p_bitrate, const Ref<PlayFabUser> &p_user) {
    PF_PARTY_CHAT_REQUIRE_LOCAL("set_audio_encoder_bitrate_async")
    return local->set_audio_encoder_bitrate_async(p_bitrate);
}

int64_t PlayFabPartyChat::get_voice_audio_options(const Ref<PlayFabUser> &p_user) const {
    Ref<PlayFabPartyChatControl> local = _resolve_local_control(p_user);
    return local.is_valid() ? local->get_voice_audio_options() : int64_t(PlayFabParty::VOICE_AUDIO_OPTION_NONE);
}

Signal PlayFabPartyChat::set_voice_audio_options_async(int64_t p_options, const Ref<PlayFabUser> &p_user) {
    PF_PARTY_CHAT_REQUIRE_LOCAL("set_voice_audio_options_async")
    return local->set_voice_audio_options_async(p_options);
}

int64_t PlayFabPartyChat::get_audio_input_state(const Ref<PlayFabUser> &p_user) const {
    Ref<PlayFabPartyChatControl> local = _resolve_local_control(p_user);
    return local.is_valid() ? local->get_audio_input_state() : int64_t(PlayFabParty::AUDIO_INPUT_STATE_NO_INPUT);
}

int64_t PlayFabPartyChat::get_audio_output_state(const Ref<PlayFabUser> &p_user) const {
    Ref<PlayFabPartyChatControl> local = _resolve_local_control(p_user);
    return local.is_valid() ? local->get_audio_output_state() : int64_t(PlayFabParty::AUDIO_OUTPUT_STATE_NO_OUTPUT);
}

Signal PlayFabPartyChat::populate_text_to_speech_profiles_async(const Ref<PlayFabUser> &p_user) {
    PF_PARTY_CHAT_REQUIRE_LOCAL("populate_text_to_speech_profiles_async")
    return local->populate_text_to_speech_profiles_async();
}

Array PlayFabPartyChat::get_text_to_speech_profiles(const Ref<PlayFabUser> &p_user) const {
    Ref<PlayFabPartyChatControl> local = _resolve_local_control(p_user);
    return local.is_valid() ? local->get_text_to_speech_profiles() : Array();
}

Ref<PlayFabPartyTextToSpeechProfile> PlayFabPartyChat::get_text_to_speech_profile(int64_t p_type, const Ref<PlayFabUser> &p_user) const {
    Ref<PlayFabPartyChatControl> local = _resolve_local_control(p_user);
    return local.is_valid() ? local->get_text_to_speech_profile(p_type) : Ref<PlayFabPartyTextToSpeechProfile>();
}

Signal PlayFabPartyChat::set_text_to_speech_profile_async(int64_t p_type, const String &p_profile_id, const Ref<PlayFabUser> &p_user) {
    PF_PARTY_CHAT_REQUIRE_LOCAL("set_text_to_speech_profile_async")
    return local->set_text_to_speech_profile_async(p_type, p_profile_id);
}

Signal PlayFabPartyChat::synthesize_text_to_speech_async(int64_t p_type, const String &p_text, const Ref<PlayFabUser> &p_user) {
    PF_PARTY_CHAT_REQUIRE_LOCAL("synthesize_text_to_speech_async")
    return local->synthesize_text_to_speech_async(p_type, p_text);
}

#undef PF_PARTY_CHAT_REQUIRE_LOCAL

// ---------------------------------------------------------------------------
// PlayFabPartyNetworkStateChange

void PlayFabPartyNetworkStateChange::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_kind"), &PlayFabPartyNetworkStateChange::get_kind);
    ClassDB::bind_method(D_METHOD("get_network"), &PlayFabPartyNetworkStateChange::get_network);
    ClassDB::bind_method(D_METHOD("get_result"), &PlayFabPartyNetworkStateChange::get_result);
    ClassDB::bind_method(D_METHOD("get_user"), &PlayFabPartyNetworkStateChange::get_user);
    ClassDB::bind_method(D_METHOD("get_peer_id"), &PlayFabPartyNetworkStateChange::get_peer_id);
    ClassDB::bind_method(D_METHOD("get_state"), &PlayFabPartyNetworkStateChange::get_state);
    ClassDB::bind_method(D_METHOD("get_reason"), &PlayFabPartyNetworkStateChange::get_reason);

    ADD_PROPERTY(PropertyInfo(Variant::INT, "kind", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_kind");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "network", PROPERTY_HINT_RESOURCE_TYPE, "PlayFabPartyNetwork", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_network");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "result", PROPERTY_HINT_RESOURCE_TYPE, "PlayFabResult", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_result");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "user", PROPERTY_HINT_RESOURCE_TYPE, "PlayFabUser", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_user");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "peer_id", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_peer_id");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "state", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_state");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "reason", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_reason");
}

void PlayFabPartyNetworkStateChange::set_values(
        int64_t p_kind,
        const Ref<PlayFabPartyNetwork> &p_network,
        const Ref<PlayFabResult> &p_result,
        const Ref<PlayFabUser> &p_user,
        int64_t p_peer_id,
        int64_t p_state,
        const String &p_reason) {
    m_kind = p_kind;
    m_network = p_network;
    m_result = p_result;
    m_user = p_user;
    m_peer_id = p_peer_id;
    m_state = p_state;
    m_reason = p_reason;
}

int64_t PlayFabPartyNetworkStateChange::get_kind() const { return m_kind; }
Ref<PlayFabPartyNetwork> PlayFabPartyNetworkStateChange::get_network() const { return m_network; }
Ref<PlayFabResult> PlayFabPartyNetworkStateChange::get_result() const { return m_result; }
Ref<PlayFabUser> PlayFabPartyNetworkStateChange::get_user() const { return m_user; }
int64_t PlayFabPartyNetworkStateChange::get_peer_id() const { return m_peer_id; }
int64_t PlayFabPartyNetworkStateChange::get_state() const { return m_state; }
String PlayFabPartyNetworkStateChange::get_reason() const { return m_reason; }

// ---------------------------------------------------------------------------
// PlayFabPartyNetwork

void PlayFabPartyNetwork::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_network_id"), &PlayFabPartyNetwork::get_network_id);
    ClassDB::bind_method(D_METHOD("get_descriptor"), &PlayFabPartyNetwork::get_descriptor);
    ClassDB::bind_method(D_METHOD("get_state"), &PlayFabPartyNetwork::get_state);
    ClassDB::bind_method(D_METHOD("get_local_user"), &PlayFabPartyNetwork::get_local_user);
    ClassDB::bind_method(D_METHOD("get_local_peer"), &PlayFabPartyNetwork::get_local_peer);
    ClassDB::bind_method(D_METHOD("get_local_chat_control"), &PlayFabPartyNetwork::get_local_chat_control);
    ClassDB::bind_method(D_METHOD("is_host_network"), &PlayFabPartyNetwork::is_host_network);
    ClassDB::bind_method(D_METHOD("get_statistics", "statistics"), &PlayFabPartyNetwork::get_statistics, DEFVAL(PackedInt32Array()));
    ClassDB::bind_method(D_METHOD("get_peer_statistics", "peer_id", "statistics"), &PlayFabPartyNetwork::get_peer_statistics, DEFVAL(PackedInt32Array()));
    ClassDB::bind_method(D_METHOD("get_device_connection_type", "peer_id"), &PlayFabPartyNetwork::get_device_connection_type);
    ClassDB::bind_method(D_METHOD("leave_async"), &PlayFabPartyNetwork::leave_async);

    ADD_PROPERTY(PropertyInfo(Variant::STRING, "network_id", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_network_id");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "descriptor", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_descriptor");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "state", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_state");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "local_user", PROPERTY_HINT_RESOURCE_TYPE, "PlayFabUser", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_local_user");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "local_peer", PROPERTY_HINT_RESOURCE_TYPE, "PlayFabPartyPeer", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_local_peer");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "local_chat_control", PROPERTY_HINT_RESOURCE_TYPE, "PlayFabPartyChatControl", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_local_chat_control");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "is_host", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "is_host_network");

    ADD_SIGNAL(MethodInfo("state_changed", PropertyInfo(Variant::OBJECT, "change", PROPERTY_HINT_RESOURCE_TYPE, "PlayFabPartyNetworkStateChange")));
}

void PlayFabPartyNetwork::set_owner(PlayFabParty *p_owner) { m_owner = p_owner; }

void PlayFabPartyNetwork::set_snapshot(
        const String &p_network_id,
        const String &p_descriptor,
        int64_t p_state,
        const Ref<PlayFabUser> &p_local_user,
        const Ref<PlayFabPartyPeer> &p_local_peer,
        const Ref<PlayFabPartyChatControl> &p_local_chat_control,
        bool p_host) {
    m_network_id = p_network_id;
    m_descriptor = p_descriptor;
    m_state = p_state;
    m_local_user = p_local_user;
    m_local_peer = p_local_peer;
    m_local_chat_control = p_local_chat_control;
    m_host = p_host;
}

void PlayFabPartyNetwork::set_state_value(int64_t p_state) { m_state = p_state; }
void PlayFabPartyNetwork::set_descriptor(const String &p_descriptor) { m_descriptor = p_descriptor; }
void PlayFabPartyNetwork::set_network_id(const String &p_network_id) { m_network_id = p_network_id; }

void PlayFabPartyNetwork::attach_native(
        Party::PartyNetwork *p_network,
        Party::PartyLocalUser *p_local_user,
        Party::PartyLocalEndpoint *p_local_endpoint,
        Party::PartyLocalChatControl *p_local_chat_control) {
    m_native_network = p_network;
    m_native_local_user = p_local_user;
    m_native_local_endpoint = p_local_endpoint;
    m_native_local_chat_control = p_local_chat_control;
    m_destroyed_result = Ref<PlayFabResult>();
}

void PlayFabPartyNetwork::detach_native() {
    m_native_network = nullptr;
    m_native_local_user = nullptr;
    m_native_local_endpoint = nullptr;
    m_native_local_chat_control = nullptr;
    m_local_chat_control.unref();
    // The peer retains the network snapshot; break the reverse ownership edge
    // when native resources are gone, including failed guest handshakes.
    m_local_peer.unref();
}

Party::PartyNetwork *PlayFabPartyNetwork::get_native_handle() const { return m_native_network; }
Party::PartyLocalUser *PlayFabPartyNetwork::get_native_local_user() const { return m_native_local_user; }
Party::PartyLocalEndpoint *PlayFabPartyNetwork::get_native_local_endpoint() const { return m_native_local_endpoint; }
Party::PartyLocalChatControl *PlayFabPartyNetwork::get_native_local_chat_control() const { return m_native_local_chat_control; }

String PlayFabPartyNetwork::get_network_id() const { return m_network_id; }
String PlayFabPartyNetwork::get_descriptor() const { return m_descriptor; }
int64_t PlayFabPartyNetwork::get_state() const { return m_state; }
Ref<PlayFabUser> PlayFabPartyNetwork::get_local_user() const { return m_local_user; }
Ref<PlayFabPartyPeer> PlayFabPartyNetwork::get_local_peer() const { return m_local_peer; }
Ref<PlayFabPartyChatControl> PlayFabPartyNetwork::get_local_chat_control() const { return m_local_chat_control; }
bool PlayFabPartyNetwork::is_host_network() const { return m_host; }

Dictionary PlayFabPartyNetwork::get_statistics(const PackedInt32Array &p_statistics) const {
    // Keys mirror PartyNetworkStatistic so callers can index the result with the
    // PlayFabParty.NETWORK_STATISTIC_* enum name in lower snake case.
    static const struct {
        Party::PartyNetworkStatistic statistic;
        const char *key;
    } k_statistics[] = {
        { Party::PartyNetworkStatistic::AverageRelayServerRoundTripLatencyInMilliseconds, "average_relay_server_round_trip_latency_ms" },
        { Party::PartyNetworkStatistic::SentProtocolPackets, "sent_protocol_packets" },
        { Party::PartyNetworkStatistic::SentProtocolBytes, "sent_protocol_bytes" },
        { Party::PartyNetworkStatistic::RetriedProtocolPackets, "retried_protocol_packets" },
        { Party::PartyNetworkStatistic::RetriedProtocolBytes, "retried_protocol_bytes" },
        { Party::PartyNetworkStatistic::DroppedProtocolPackets, "dropped_protocol_packets" },
        { Party::PartyNetworkStatistic::ReceivedProtocolPackets, "received_protocol_packets" },
        { Party::PartyNetworkStatistic::ReceivedProtocolBytes, "received_protocol_bytes" },
        { Party::PartyNetworkStatistic::CurrentlyQueuedSendMessages, "currently_queued_send_messages" },
        { Party::PartyNetworkStatistic::CurrentlyQueuedSendMessageBytes, "currently_queued_send_message_bytes" },
        { Party::PartyNetworkStatistic::CurrentlyActiveSendMessages, "currently_active_send_messages" },
        { Party::PartyNetworkStatistic::CurrentlyActiveSendMessageBytes, "currently_active_send_message_bytes" },
        { Party::PartyNetworkStatistic::TimedOutSendMessages, "timed_out_send_messages" },
        { Party::PartyNetworkStatistic::TimedOutSendMessageBytes, "timed_out_send_message_bytes" },
        { Party::PartyNetworkStatistic::CanceledSendMessages, "canceled_send_messages" },
        { Party::PartyNetworkStatistic::CanceledSendMessageBytes, "canceled_send_message_bytes" },
    };
    constexpr int k_statistic_count = static_cast<int>(sizeof(k_statistics) / sizeof(k_statistics[0]));

    Dictionary statistics;
    if (m_native_network == nullptr) {
        return statistics;
    }

    std::vector<Party::PartyNetworkStatistic> requested;
    std::vector<const char *> keys;
    if (p_statistics.is_empty()) {
        requested.reserve(k_statistic_count);
        keys.reserve(k_statistic_count);
        for (int i = 0; i < k_statistic_count; ++i) {
            requested.push_back(k_statistics[i].statistic);
            keys.push_back(k_statistics[i].key);
        }
    } else {
        for (int i = 0; i < p_statistics.size(); ++i) {
            const int32_t value = p_statistics[i];
            if (value < 0 || value >= k_statistic_count) {
                ERR_PRINT(vformat("PlayFabPartyNetwork.get_statistics() ignoring unknown statistic %d.", value));
                continue;
            }
            requested.push_back(k_statistics[value].statistic);
            keys.push_back(k_statistics[value].key);
        }
    }
    if (requested.empty()) {
        return statistics;
    }

    std::vector<uint64_t> values(requested.size(), 0);
    const PartyError error = m_native_network->GetNetworkStatistics(
            static_cast<uint32_t>(requested.size()), requested.data(), values.data());
    if (PARTY_FAILED(error)) {
        ERR_PRINT(vformat("PlayFabPartyNetwork.get_statistics() failed with Party error 0x%x.", static_cast<int64_t>(error)));
        return statistics;
    }
    for (size_t i = 0; i < requested.size(); ++i) {
        statistics[String(keys[i])] = static_cast<int64_t>(values[i]);
    }
    return statistics;
}

Ref<PlayFabResult> PlayFabPartyNetwork::get_peer_statistics(int64_t p_peer_id, const PackedInt32Array &p_statistics) const {
    // Keys mirror PartyEndpointStatistic in the same lower snake case style as
    // get_statistics().
    static const struct {
        Party::PartyEndpointStatistic statistic;
        const char *key;
    } k_statistics[] = {
        { Party::PartyEndpointStatistic::CurrentlyQueuedSendMessages, "currently_queued_send_messages" },
        { Party::PartyEndpointStatistic::CurrentlyQueuedSendMessageBytes, "currently_queued_send_message_bytes" },
        { Party::PartyEndpointStatistic::CurrentlyActiveSendMessages, "currently_active_send_messages" },
        { Party::PartyEndpointStatistic::CurrentlyActiveSendMessageBytes, "currently_active_send_message_bytes" },
        { Party::PartyEndpointStatistic::TimedOutSendMessages, "timed_out_send_messages" },
        { Party::PartyEndpointStatistic::TimedOutSendMessageBytes, "timed_out_send_message_bytes" },
        { Party::PartyEndpointStatistic::CanceledSendMessages, "canceled_send_messages" },
        { Party::PartyEndpointStatistic::CanceledSendMessageBytes, "canceled_send_message_bytes" },
        { Party::PartyEndpointStatistic::AverageDeviceRoundTripLatencyInMilliseconds, "average_device_round_trip_latency_ms" },
    };
    constexpr int k_statistic_count = static_cast<int>(sizeof(k_statistics) / sizeof(k_statistics[0]));

    std::vector<Party::PartyEndpointStatistic> requested;
    std::vector<const char *> keys;
    if (p_statistics.is_empty()) {
        for (int i = 0; i < k_statistic_count; ++i) {
            requested.push_back(k_statistics[i].statistic);
            keys.push_back(k_statistics[i].key);
        }
    } else {
        for (int i = 0; i < p_statistics.size(); ++i) {
            const int32_t value = p_statistics[i];
            if (value < 0 || value >= k_statistic_count) {
                Dictionary data;
                data["statistic"] = value;
                return PlayFabResult::error_result(
                        E_INVALIDARG,
                        "party_statistic_invalid",
                        vformat("PlayFabPartyNetwork.get_peer_statistics() received unknown endpoint statistic %d.", value),
                        data);
            }
            requested.push_back(k_statistics[value].statistic);
            keys.push_back(k_statistics[value].key);
        }
    }

    if (p_peer_id <= 0 || p_peer_id > std::numeric_limits<int32_t>::max()) {
        Dictionary data;
        data["peer_id"] = p_peer_id;
        return PlayFabResult::error_result(
                E_INVALIDARG,
                PARTY_PEER_NOT_CONNECTED,
                vformat("PlayFabPartyNetwork.get_peer_statistics() does not know peer %d. The peer is not connected or has left.", p_peer_id),
                data);
    }

    if (m_native_network == nullptr || m_native_local_endpoint == nullptr || m_local_peer.is_null()) {
        return PlayFabResult::error_result(
                E_FAIL,
                PARTY_RESOURCE_NOT_READY,
                "PlayFabPartyNetwork.get_peer_statistics() requires a connected network with a local endpoint.");
    }

    Dictionary peer_data;
    peer_data["peer_id"] = p_peer_id;
    if (p_peer_id == static_cast<int64_t>(m_local_peer->m_unique_id)) {
        return PlayFabResult::error_result(
                E_INVALIDARG,
                "party_peer_is_local",
                "PlayFabPartyNetwork.get_peer_statistics() requires a remote peer id, not the local peer id.",
                peer_data);
    }
    Party::PartyEndpoint *endpoint = m_local_peer->get_peer_endpoint(static_cast<int32_t>(p_peer_id));
    if (endpoint == nullptr) {
        return PlayFabResult::error_result(
                E_INVALIDARG,
                PARTY_PEER_NOT_CONNECTED,
                vformat("PlayFabPartyNetwork.get_peer_statistics() does not know peer %d. The peer is not connected or has left.", p_peer_id),
                peer_data);
    }

    std::vector<uint64_t> values(requested.size(), 0);
    Party::PartyEndpoint *targets[] = { endpoint };
    const PartyError error = m_native_local_endpoint->GetEndpointStatistics(
            1, targets, static_cast<uint32_t>(requested.size()), requested.data(), values.data());
    if (PARTY_FAILED(error)) {
        if (m_owner != nullptr) {
            Ref<PlayFabResult> result = m_owner->_party_error_result(error, "party_statistics_failed", "PartyLocalEndpoint::GetEndpointStatistics");
            Dictionary data = result->get_data();
            data["peer_id"] = p_peer_id;
            return result;
        }
        peer_data["party_error"] = static_cast<int64_t>(error);
        return PlayFabResult::error_result(
                E_FAIL,
                "party_statistics_failed",
                "PartyLocalEndpoint::GetEndpointStatistics failed.",
                peer_data);
    }

    Dictionary statistics;
    for (size_t i = 0; i < requested.size(); ++i) {
        statistics[String(keys[i])] = static_cast<int64_t>(values[i]);
    }
    return PlayFabResult::ok_result(statistics);
}

int64_t PlayFabPartyNetwork::get_device_connection_type(int64_t p_peer_id) const {
    if (m_native_network == nullptr || m_local_peer.is_null()) {
        return PlayFabParty::DEVICE_CONNECTION_TYPE_RELAY_SERVER;
    }
    Party::PartyEndpoint *endpoint = m_local_peer->get_peer_endpoint(static_cast<int32_t>(p_peer_id));
    if (endpoint == nullptr) {
        return PlayFabParty::DEVICE_CONNECTION_TYPE_RELAY_SERVER;
    }
    Party::PartyDevice *device = nullptr;
    PartyError error = endpoint->GetDevice(&device);
    if (PARTY_FAILED(error) || device == nullptr) {
        return PlayFabParty::DEVICE_CONNECTION_TYPE_RELAY_SERVER;
    }
    Party::PartyDeviceConnectionType connection_type = Party::PartyDeviceConnectionType::RelayServer;
    error = m_native_network->GetDeviceConnectionType(device, &connection_type);
    if (PARTY_FAILED(error)) {
        return PlayFabParty::DEVICE_CONNECTION_TYPE_RELAY_SERVER;
    }
    return static_cast<int64_t>(connection_type);
}

Signal PlayFabPartyNetwork::leave_async() {
    if (m_owner == nullptr) {
        return detached_error_signal(E_NOT_VALID_STATE, PARTY_RESOURCE_NOT_READY,
                "PlayFabPartyNetwork.leave_async() requires an owning PlayFabParty service.");
    }
    return m_owner->leave_network_async(Ref<PlayFabPartyNetwork>(this));
}

// ---------------------------------------------------------------------------
// PlayFabPartyPeer

void PlayFabPartyPeer::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_network"), &PlayFabPartyPeer::get_network);
    ClassDB::bind_method(D_METHOD("get_local_user"), &PlayFabPartyPeer::get_local_user);
    ClassDB::bind_method(D_METHOD("get_descriptor"), &PlayFabPartyPeer::get_descriptor);
    ClassDB::bind_method(D_METHOD("get_peer_entity_key", "peer_id"), &PlayFabPartyPeer::get_peer_entity_key);
    ClassDB::bind_method(D_METHOD("get_peer_member", "peer_id"), &PlayFabPartyPeer::get_peer_member);
    ClassDB::bind_method(D_METHOD("get_peers"), &PlayFabPartyPeer::get_peers);
    ClassDB::bind_method(D_METHOD("close_with_reason", "reason"), &PlayFabPartyPeer::close_with_reason, DEFVAL(String()));

    ADD_SIGNAL(MethodInfo("connection_state_changed", PropertyInfo(Variant::INT, "status")));
    ADD_SIGNAL(MethodInfo("network_error", PropertyInfo(Variant::OBJECT, "result", PROPERTY_HINT_RESOURCE_TYPE, "PlayFabResult")));
}

void PlayFabPartyPeer::set_network(const Ref<PlayFabPartyNetwork> &p_network) {
    m_network = p_network;
}

void PlayFabPartyPeer::set_unique_id(int32_t p_unique_id) {
    m_unique_id = p_unique_id;
}

void PlayFabPartyPeer::set_connection_status(MultiplayerPeer::ConnectionStatus p_status) {
    if (m_connection_status == p_status) {
        return;
    }
    m_connection_status = p_status;
    emit_signal("connection_state_changed", static_cast<int64_t>(p_status));
}

int32_t PlayFabPartyPeer::allocate_peer_id() {
    return m_next_assigned_peer_id++;
}

bool PlayFabPartyPeer::register_peer(int32_t p_peer_id, Party::PartyEndpoint *p_endpoint, const Dictionary &p_entity_key) {
    if (!insert_peer_record(p_peer_id, p_endpoint, p_entity_key)) {
        return false;
    }
    emit_peer_connected(p_peer_id);
    return true;
}

bool PlayFabPartyPeer::insert_peer_record(int32_t p_peer_id, Party::PartyEndpoint *p_endpoint, const Dictionary &p_entity_key) {
    if (p_peer_id <= 0) {
        return false;
    }
    PeerRecord &record = m_peer_records[p_peer_id];
    record.endpoint = p_endpoint;
    record.entity_key = p_entity_key;
    if (p_peer_id >= m_next_assigned_peer_id) {
        m_next_assigned_peer_id = p_peer_id + 1;
    }
    return true;
}

void PlayFabPartyPeer::emit_peer_connected(int32_t p_peer_id) {
    emit_signal("peer_connected", static_cast<int64_t>(p_peer_id));
}

void PlayFabPartyPeer::update_peer_endpoint(int32_t p_peer_id, Party::PartyEndpoint *p_endpoint) {
    auto it = m_peer_records.find(p_peer_id);
    if (it != m_peer_records.end()) {
        it->second.endpoint = p_endpoint;
    }
}

void PlayFabPartyPeer::unregister_peer(int32_t p_peer_id) {
    auto it = m_peer_records.find(p_peer_id);
    if (it == m_peer_records.end()) {
        return;
    }
    m_peer_records.erase(it);
    emit_signal("peer_disconnected", static_cast<int64_t>(p_peer_id));
}

void PlayFabPartyPeer::unregister_endpoint(Party::PartyEndpoint *p_endpoint) {
    if (p_endpoint == nullptr) {
        return;
    }
    for (auto it = m_peer_records.begin(); it != m_peer_records.end(); ++it) {
        if (it->second.endpoint == p_endpoint) {
            int32_t peer_id = it->first;
            m_peer_records.erase(it);
            emit_signal("peer_disconnected", static_cast<int64_t>(peer_id));
            return;
        }
    }
}

int32_t PlayFabPartyPeer::find_peer_by_endpoint(Party::PartyEndpoint *p_endpoint) const {
    if (p_endpoint == nullptr) {
        return 0;
    }
    for (const auto &entry : m_peer_records) {
        if (entry.second.endpoint == p_endpoint) {
            return entry.first;
        }
    }
    return 0;
}

int32_t PlayFabPartyPeer::find_peer_by_entity_key(const Dictionary &p_entity_key) const {
    for (const auto &entry : m_peer_records) {
        if (dictionary_entity_key_equals(entry.second.entity_key, p_entity_key)) {
            return entry.first;
        }
    }
    return 0;
}

Party::PartyEndpoint *PlayFabPartyPeer::get_peer_endpoint(int32_t p_peer_id) const {
    auto it = m_peer_records.find(p_peer_id);
    if (it == m_peer_records.end()) {
        return nullptr;
    }
    return it->second.endpoint;
}

void PlayFabPartyPeer::enqueue_inbound(int32_t p_source_peer, int32_t p_channel, MultiplayerPeer::TransferMode p_mode, const PackedByteArray &p_payload) {
    InboundPacket packet;
    packet.source_peer = p_source_peer;
    packet.channel = p_channel;
    packet.mode = p_mode;
    packet.payload = p_payload;
    m_inbound.push_back(packet);
}

void PlayFabPartyPeer::emit_network_error(const Ref<PlayFabResult> &p_result) {
    emit_signal("network_error", p_result);
}

Ref<PlayFabPartyNetwork> PlayFabPartyPeer::get_network() const { return m_network; }

Ref<PlayFabUser> PlayFabPartyPeer::get_local_user() const {
    return m_network.is_valid() ? m_network->get_local_user() : Ref<PlayFabUser>();
}

String PlayFabPartyPeer::get_descriptor() const {
    return m_network.is_valid() ? m_network->get_descriptor() : String();
}

Dictionary PlayFabPartyPeer::get_peer_entity_key(int64_t p_peer_id) const {
    auto it = m_peer_records.find(static_cast<int32_t>(p_peer_id));
    if (it == m_peer_records.end()) {
        return Dictionary();
    }
    return it->second.entity_key;
}

Ref<PlayFabPartyMember> PlayFabPartyPeer::get_peer_member(int64_t p_peer_id) const {
    auto it = m_peer_records.find(static_cast<int32_t>(p_peer_id));
    if (it == m_peer_records.end()) {
        return Ref<PlayFabPartyMember>();
    }
    Ref<PlayFabPartyMember> member;
    member.instantiate();
    const bool is_local = static_cast<int32_t>(p_peer_id) == m_unique_id;
    member->set_snapshot(p_peer_id, it->second.entity_key, is_local ? get_local_user() : Ref<PlayFabUser>(), is_local);
    return member;
}

Array PlayFabPartyPeer::get_peers() const {
    Array peers;
    for (const auto &entry : m_peer_records) {
        peers.push_back(static_cast<int64_t>(entry.first));
    }
    return peers;
}

void PlayFabPartyPeer::close_with_reason(const String &p_reason) {
    (void)p_reason;
    if (m_network.is_valid() && m_network->m_owner != nullptr) {
        m_network->m_owner->leave_network_async(m_network);
    }
    set_connection_status(MultiplayerPeer::CONNECTION_DISCONNECTED);
    m_inbound.clear();
    m_peer_records.clear();
    m_unique_id = 0;
}

Error PlayFabPartyPeer::_get_packet(const uint8_t **r_buffer, int32_t *r_buffer_size) {
    if (m_inbound.empty()) {
        if (r_buffer != nullptr) {
            *r_buffer = nullptr;
        }
        if (r_buffer_size != nullptr) {
            *r_buffer_size = 0;
        }
        return ERR_UNAVAILABLE;
    }
    InboundPacket packet = m_inbound.front();
    m_inbound.pop_front();
    m_current_packet = packet.payload;
    m_current_packet_peer = packet.source_peer;
    m_current_packet_channel = packet.channel;
    m_current_packet_mode = packet.mode;
    if (r_buffer != nullptr) {
        *r_buffer = m_current_packet.ptr();
    }
    if (r_buffer_size != nullptr) {
        *r_buffer_size = m_current_packet.size();
    }
    return OK;
}

Error PlayFabPartyPeer::_put_packet(const uint8_t *p_buffer, int32_t p_buffer_size) {
    if (m_network.is_null() || m_connection_status != MultiplayerPeer::CONNECTION_CONNECTED) {
        return ERR_UNCONFIGURED;
    }
    Party::PartyLocalEndpoint *local = m_network->get_native_local_endpoint();
    if (local == nullptr) {
        return ERR_UNCONFIGURED;
    }

    PackedByteArray envelope = wrap_gameplay_payload(m_unique_id, m_transfer_channel, m_transfer_mode, p_buffer, static_cast<uint32_t>(p_buffer_size));

    std::vector<Party::PartyEndpoint *> targets;
    if (m_target_peer == MultiplayerPeer::TARGET_PEER_BROADCAST) {
        for (const auto &entry : m_peer_records) {
            if (entry.second.endpoint != nullptr) {
                targets.push_back(entry.second.endpoint);
            }
        }
    } else if (m_target_peer < 0) {
        int32_t excluded = -m_target_peer;
        for (const auto &entry : m_peer_records) {
            if (entry.first != excluded && entry.second.endpoint != nullptr) {
                targets.push_back(entry.second.endpoint);
            }
        }
    } else {
        auto it = m_peer_records.find(m_target_peer);
        if (it != m_peer_records.end() && it->second.endpoint != nullptr) {
            targets.push_back(it->second.endpoint);
        }
    }

    if (targets.empty()) {
        return ERR_UNAVAILABLE;
    }

    Party::PartySendMessageOptions options = Party::PartySendMessageOptions::Default;
    if (m_transfer_mode == MultiplayerPeer::TRANSFER_MODE_RELIABLE) {
        options = static_cast<Party::PartySendMessageOptions>(
                static_cast<uint32_t>(Party::PartySendMessageOptions::GuaranteedDelivery) |
                static_cast<uint32_t>(Party::PartySendMessageOptions::SequentialDelivery));
    } else if (m_transfer_mode == MultiplayerPeer::TRANSFER_MODE_UNRELIABLE_ORDERED) {
        options = Party::PartySendMessageOptions::SequentialDelivery;
    }

    Party::PartyDataBuffer buffer = {};
    buffer.buffer = envelope.ptr();
    buffer.bufferByteCount = static_cast<uint32_t>(envelope.size());

    PartyError err = local->SendMessage(
            static_cast<uint32_t>(targets.size()),
            targets.data(),
            options,
            nullptr,
            1,
            &buffer,
            nullptr);
    if (PARTY_FAILED(err)) {
        return ERR_CANT_RESOLVE;
    }
    return OK;
}

int32_t PlayFabPartyPeer::_get_available_packet_count() const {
    return static_cast<int32_t>(m_inbound.size());
}

int32_t PlayFabPartyPeer::_get_max_packet_size() const {
    return 1200;
}

PackedByteArray PlayFabPartyPeer::_get_packet_script() {
    if (m_inbound.empty()) {
        return PackedByteArray();
    }
    InboundPacket packet = m_inbound.front();
    m_inbound.pop_front();
    m_current_packet = packet.payload;
    m_current_packet_peer = packet.source_peer;
    m_current_packet_channel = packet.channel;
    m_current_packet_mode = packet.mode;
    return packet.payload;
}

Error PlayFabPartyPeer::_put_packet_script(const PackedByteArray &p_buffer) {
    return _put_packet(p_buffer.ptr(), p_buffer.size());
}

// SceneMultiplayer::poll() reads get_packet_peer()/get_packet_channel()/
// get_packet_mode() BEFORE calling get_packet(), so these accessors describe
// the packet still at the head of the queue -- not the one most recently
// dequeued. ENetMultiplayerPeer implements them by peeking
// incoming_packets.front(); anything else attributes each packet to the
// PREVIOUS packet's sender, which silently corrupts SceneCacheInterface's
// per-peer node-path cache once more than one remote peer is connected.
// The m_current_packet_* members remain the fallback for an empty queue.
int32_t PlayFabPartyPeer::_get_packet_channel() const {
    if (!m_inbound.empty()) {
        return m_inbound.front().channel;
    }
    return m_current_packet_channel;
}

MultiplayerPeer::TransferMode PlayFabPartyPeer::_get_packet_mode() const {
    if (!m_inbound.empty()) {
        return m_inbound.front().mode;
    }
    return m_current_packet_mode;
}

void PlayFabPartyPeer::_set_transfer_channel(int32_t p_channel) {
    m_transfer_channel = p_channel;
}

int32_t PlayFabPartyPeer::_get_transfer_channel() const {
    return m_transfer_channel;
}

void PlayFabPartyPeer::_set_transfer_mode(MultiplayerPeer::TransferMode p_mode) {
    m_transfer_mode = p_mode;
}

MultiplayerPeer::TransferMode PlayFabPartyPeer::_get_transfer_mode() const {
    return m_transfer_mode;
}

void PlayFabPartyPeer::_set_target_peer(int32_t p_peer) {
    m_target_peer = p_peer;
}

// See the note on _get_packet_channel(): this must peek the head of the queue.
int32_t PlayFabPartyPeer::_get_packet_peer() const {
    if (!m_inbound.empty()) {
        return m_inbound.front().source_peer;
    }
    return m_current_packet_peer;
}

bool PlayFabPartyPeer::_is_server() const {
    return m_unique_id == HOST_PEER_ID;
}

void PlayFabPartyPeer::_poll() {
    // Party state changes are pumped from PlayFab.party.dispatch() and
    // routed into m_inbound. _poll() is a no-op so MultiplayerPeer pulls
    // packets without driving the SDK state-change pump twice.
}

void PlayFabPartyPeer::_close() {
    close_with_reason(String());
}

void PlayFabPartyPeer::_disconnect_peer(int32_t p_peer, bool p_force) {
    (void)p_force;
    unregister_peer(p_peer);
}

int32_t PlayFabPartyPeer::_get_unique_id() const {
    return m_unique_id;
}

void PlayFabPartyPeer::_set_refuse_new_connections(bool p_enable) {
    m_refusing_new_connections = p_enable;
}

bool PlayFabPartyPeer::_is_refusing_new_connections() const {
    return m_refusing_new_connections;
}

bool PlayFabPartyPeer::_is_server_relay_supported() const {
    return false;
}

MultiplayerPeer::ConnectionStatus PlayFabPartyPeer::_get_connection_status() const {
    return m_connection_status;
}

// ---------------------------------------------------------------------------
// PlayFabParty (lifecycle, helpers, validators)

PlayFabParty::PlayFabParty() {
    m_chat.instantiate();
    m_chat->set_owner(this);
}

PlayFabParty::~PlayFabParty() {
    shutdown();
}

void PlayFabParty::set_owner(PlayFab *p_owner) {
    m_owner = p_owner;
}

bool PlayFabParty::is_initialized() const {
    return m_initialized;
}

bool PlayFabParty::has_deferred_shutdown() const {
    return m_shutdown_deferred_until_dispatch_complete || m_shutting_down;
}

PlayFabRuntime *PlayFabParty::_get_runtime() const {
    return m_owner != nullptr ? m_owner->get_runtime() : nullptr;
}

Ref<PlayFabPendingSignal> PlayFabParty::_make_pending_signal() {
    PlayFabRuntime *runtime = _get_runtime();
    if (runtime != nullptr) {
        return runtime->make_pending_signal();
    }
    Ref<PlayFabPendingSignal> pending_signal;
    pending_signal.instantiate();
    return pending_signal;
}

Signal PlayFabParty::_make_error_signal(HRESULT p_hresult, const String &p_code, const String &p_message, const Variant &p_data) {
    PlayFabRuntime *runtime = _get_runtime();
    if (runtime != nullptr) {
        Ref<PlayFabResult> error = PlayFabResult::error_result(p_hresult, p_code, p_message, p_data);
        return runtime->make_error_signal(p_hresult, p_code, p_message, p_data);
    }
    return detached_error_signal(p_hresult, p_code, p_message, p_data);
}

Signal PlayFabParty::_make_ok_signal(const Variant &p_data) {
    Ref<PlayFabPendingSignal> pending_signal = _make_pending_signal();
    pending_signal->complete_deferred(PlayFabResult::ok_result(p_data));
    return pending_signal->get_completed_signal();
}

Ref<PlayFabResult> PlayFabParty::_validate_user(const Ref<PlayFabUser> &p_user) const {
    if (!p_user.is_valid()) {
        return PlayFabResult::error_result(E_INVALIDARG, PARTY_INVALID_USER, "PlayFabParty operation requires a non-null PlayFabUser.");
    }
    if (p_user->get_entity_handle() == nullptr) {
        return PlayFabResult::error_result(E_INVALIDARG, PARTY_INVALID_USER, "PlayFabParty operation requires a signed-in PlayFabUser with an entity handle.");
    }
    return Ref<PlayFabResult>();
}

// Validates a PlayFabPartyConfig.direct_peer_connectivity bitmask against the
// rules documented on PartyDirectPeerConnectivityOptions in the GDK Party
// SDK. Catches the most common authoring mistake — setting platform-type
// flags without an entity-login-provider flag — before reaching the SDK,
// which would otherwise reject the network configuration struct with a
// generic "invalid configuration" PartyError.
bool PlayFabParty::_validate_direct_peer_connectivity(int64_t p_options, String *r_error) {
    constexpr int64_t kPlatformTypeMask = 0x3;
    constexpr int64_t kEntityLoginProviderMask = 0xC;
    constexpr int64_t kOnlyServers = 0x10;
    constexpr int64_t kKnownMask = 0x1F;

    if (r_error == nullptr) {
        return false;
    }

    if ((p_options & ~kKnownMask) != 0) {
        *r_error = vformat("PlayFabPartyConfig.direct_peer_connectivity contains unsupported bits (0x%x). Allowed flags are DIRECT_PEER_CONNECTIVITY_SAME_PLATFORM_TYPE (0x1), DIRECT_PEER_CONNECTIVITY_DIFFERENT_PLATFORM_TYPE (0x2), DIRECT_PEER_CONNECTIVITY_SAME_ENTITY_LOGIN_PROVIDER (0x4), DIRECT_PEER_CONNECTIVITY_DIFFERENT_ENTITY_LOGIN_PROVIDER (0x8), and DIRECT_PEER_CONNECTIVITY_ONLY_SERVERS (0x10).", static_cast<int64_t>(p_options));
        return false;
    }

    const bool has_platform = (p_options & kPlatformTypeMask) != 0;
    const bool has_login_provider = (p_options & kEntityLoginProviderMask) != 0;
    const bool has_only_servers = (p_options & kOnlyServers) != 0;

    if (has_only_servers && (has_platform || has_login_provider)) {
        *r_error = "PlayFabPartyConfig.direct_peer_connectivity cannot combine DIRECT_PEER_CONNECTIVITY_ONLY_SERVERS with platform-type or entity-login-provider flags in the network configuration. Use DIRECT_PEER_CONNECTIVITY_ONLY_SERVERS by itself.";
        return false;
    }

    if (has_platform && !has_login_provider) {
        *r_error = "PlayFabPartyConfig.direct_peer_connectivity has platform-type flags (SAME_PLATFORM_TYPE / DIFFERENT_PLATFORM_TYPE / ANY_PLATFORM_TYPE) but no entity-login-provider flag. Combine with SAME_ENTITY_LOGIN_PROVIDER, DIFFERENT_ENTITY_LOGIN_PROVIDER, or ANY_ENTITY_LOGIN_PROVIDER \u2014 or use DIRECT_PEER_CONNECTIVITY_ANY for the common 'any platform + any login provider' preset.";
        return false;
    }

    if (has_login_provider && !has_platform) {
        *r_error = "PlayFabPartyConfig.direct_peer_connectivity has entity-login-provider flags but no platform-type flag. Combine with SAME_PLATFORM_TYPE, DIFFERENT_PLATFORM_TYPE, or ANY_PLATFORM_TYPE \u2014 or use DIRECT_PEER_CONNECTIVITY_ANY for the common 'any platform + any login provider' preset.";
        return false;
    }

    return true;
}

HRESULT PlayFabParty::_ensure_initialized(int p_local_udp_port_override) {
    if (m_shutting_down) {
        return E_ABORT;
    }
    if (m_initialized) {
        return S_OK;
    }
    PlayFabRuntime *runtime = _get_runtime();
    if (runtime == nullptr || !runtime->is_initialized()) {
        return E_NOT_VALID_STATE;
    }

    // Opt-in override for PartyOption::LocalUdpSocketBindAddress. Default
    // (no override) leaves the SDK to pick its preferred bind address —
    // the right choice for shipping games. Multi-process same-host
    // scenarios (CI test orchestrators, splitscreen dev iteration) opt
    // in via the explicit initialize_async() port arg or via the
    // [code]playfab/party/local_udp_socket_bind_port[/code] project
    // setting. Per Party.h:1009 it's "safe and recommended" to override
    // this option PRIOR to initializing the Party library, so we apply
    // it BEFORE the Initialize() call below.
    int resolved_port = p_local_udp_port_override;
    if (resolved_port < 0) {
        ProjectSettings *project_settings = ProjectSettings::get_singleton();
        if (project_settings != nullptr) {
            resolved_port = static_cast<int>(project_settings->get_setting(
                    "playfab/party/local_udp_socket_bind_port", -1));
        }
    }
    if (resolved_port > 65535) {
        ERR_PRINT(vformat("PlayFab.party: local_udp_socket_bind_port=%d is out of range (0-65535); falling back to the SDK's default bind address.",
                resolved_port));
        resolved_port = -1;
    }
    if (resolved_port >= 0) {
        Party::PartyLocalUdpSocketBindAddressConfiguration bind_config = {};
        // The ExcludeGameCorePreferredUdpMultiplayerPort flag is documented
        // (Party.h:2787-2791) to only be valid when port == 0 on the
        // Microsoft Game Core build of the Party library. Auto-derive it
        // here: when the caller asks for OS-picked (port == 0), exclude
        // the Game Core preferred port so the OS selection never lands
        // on the platform's reserved slot. For specific ports we MUST
        // NOT set the flag per the same doc.
        bind_config.options = (resolved_port == 0)
                ? Party::PartyLocalUdpSocketBindAddressOptions::ExcludeGameCorePreferredUdpMultiplayerPort
                : Party::PartyLocalUdpSocketBindAddressOptions::None;
        bind_config.port = static_cast<uint16_t>(resolved_port);
        PartyError opt_err = Party::PartyManager::GetSingleton().SetOption(
                nullptr,
                Party::PartyOption::LocalUdpSocketBindAddress,
                &bind_config);
        if (PARTY_FAILED(opt_err)) {
            PartyString opt_err_msg = nullptr;
            Party::PartyManager::GetErrorMessage(opt_err, &opt_err_msg);
            ERR_PRINT(vformat("PlayFab.party: SetOption(LocalUdpSocketBindAddress, port=%d) returned 0x%x (%s). Falling back to the SDK's default bind address.",
                    resolved_port,
                    static_cast<int64_t>(opt_err),
                    String(opt_err_msg != nullptr ? opt_err_msg : "<no message>")));
        }
    }

    const CharString title_id_utf8 = runtime->get_title_id().utf8();
    Party::PartyInitializationConfiguration init_config = {};
    init_config.titleId = title_id_utf8.get_data();
    init_config.audioTaskQueue = nullptr;
    init_config.networkingTaskQueue = nullptr;
    PartyError err = Party::PartyManager::GetSingleton().Initialize(&init_config);
    if (PARTY_FAILED(err)) {
        return E_FAIL;
    }

    m_initialized = true;
    return S_OK;
}

Signal PlayFabParty::initialize_async(const Ref<PlayFabPartyConfig> &p_config, int p_local_udp_port) {
    (void)p_config;
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, PARTY_SHUTTING_DOWN,
                "PlayFab.party.initialize_async() cannot start while PlayFab Party is shutting down.");
    }
    PlayFabRuntime *runtime = _get_runtime();
    if (runtime == nullptr || !runtime->is_initialized()) {
        return _make_error_signal(E_NOT_VALID_STATE, PARTY_NOT_INITIALIZED,
                "PlayFab.party.initialize_async() requires PlayFab.initialize() to succeed first.");
    }
    if (m_initialized) {
        return _make_error_signal(E_FAIL, PARTY_ALREADY_INITIALIZED,
                "PlayFab.party is already initialized.");
    }

    HRESULT hr = _ensure_initialized(p_local_udp_port);
    if (FAILED(hr)) {
        return _make_error_signal(hr, PARTY_NOT_INITIALIZED,
                "Failed to initialize PlayFab Party (PartyManager::Initialize).");
    }
    return _make_ok_signal();
}

Signal PlayFabParty::shutdown_async() {
    Ref<PlayFabPendingSignal> pending_signal = _make_pending_signal();
    m_shutdown_pending_signals.push_back(pending_signal);
    shutdown();
    return pending_signal->get_completed_signal();
}

void PlayFabParty::shutdown() {
    m_shutting_down = true;
    _cancel_active_pending_operations("PlayFab Party is shutting down.");
    if (m_processing_state_changes) {
        m_shutdown_deferred_until_dispatch_complete = true;
        return;
    }
    if (m_shutdown_running) {
        return;
    }
    m_shutdown_running = true;
    m_shutdown_deferred_until_dispatch_complete = false;
    // Cleanup is the ownership fence for every outstanding asyncIdentifier,
    // including create operations which have not produced a network yet.
    if (m_initialized) {
        PartyError err = _invoke_native("cleanup", []() { return Party::PartyManager::GetSingleton().Cleanup(); });
        if (PARTY_FAILED(err)) {
            Ref<PlayFabResult> result = _party_error_result(err, PARTY_CLEANUP_FAILED, "PartyManager::Cleanup");
            emit_signal("party_error", result);
            _complete_shutdown_pending_signals(result);
            m_shutdown_running = false;
            // Keep entry blocked and all contexts alive. shutdown_async may retry.
            return;
        }
    }

    std::vector<Ref<PlayFabPartyNetwork>> networks = m_networks;
    for (PendingOperation *operation : m_pending_operations) {
        if (operation->network.is_valid() &&
                std::find(networks.begin(), networks.end(), operation->network) == networks.end()) {
            networks.push_back(operation->network);
        }
        operation->sdk_pending = false;
        operation->native_user = nullptr;
        operation->native_network = nullptr;
        operation->native_endpoint = nullptr;
        operation->native_chat_control = nullptr;
    }
    // Keep wrappers alive while silently invalidating the whole service.
    // _detach_network cannot be used here: its peer setter emits synchronously.
    Array chat_controls = m_chat.is_valid() ? m_chat->get_chat_controls() : Array();
    for (const auto &entry : m_local_chat_controls) {
        chat_controls.push_back(entry.second);
    }
    std::vector<std::pair<Ref<PlayFabPartyPeer>, bool>> peers;
    for (const Ref<PlayFabPartyNetwork> &network : networks) {
        Ref<PlayFabPartyPeer> peer = network->get_local_peer();
        const bool notify_peer = peer.is_valid() && peer->m_connection_status != MultiplayerPeer::CONNECTION_DISCONNECTED;
        peers.emplace_back(peer, notify_peer);
        if (peer.is_valid()) {
            peer->m_connection_status = MultiplayerPeer::CONNECTION_DISCONNECTED;
            peer->set_unique_id(0);
            for (auto &entry : peer->m_peer_records) {
                entry.second.endpoint = nullptr;
            }
        }
        chat_controls.push_back(network->get_local_chat_control());
        network->detach_native();
        network->set_state_value(NETWORK_STATE_DISCONNECTED);
        network->set_owner(nullptr);
    }
    for (int64_t i = 0; i < chat_controls.size(); ++i) {
        Ref<PlayFabPartyChatControl> control = chat_controls[i];
        if (control.is_valid()) {
            control->detach_native();
        }
    }
    if (m_chat.is_valid()) {
        m_chat->clear();
    }
    m_networks.clear();
    m_local_users.clear();
    m_local_chat_controls.clear();
    m_initialized = false;

    // Only now may callbacks inspect any retained network, peer, chat control,
    // or user registry. Entry remains fenced until all cancellations settle.
    for (size_t i = 0; i < networks.size(); ++i) {
        if (peers[i].second) {
            peers[i].first->emit_signal("connection_state_changed", static_cast<int64_t>(MultiplayerPeer::CONNECTION_DISCONNECTED));
        }
        _emit_network_state(networks[i], NETWORK_CHANGE_DESTROYED, 0, Ref<PlayFabResult>(), "PlayFab Party shut down.");
    }
    while (!m_pending_operations.empty()) {
        PendingOperation *operation = m_pending_operations.back();
        if (operation->failure.is_null()) {
            operation->failure = PlayFabResult::cancelled("PlayFab Party is shutting down.");
        }
        _complete_pending(operation, operation->failure);
    }
    m_processing_state_changes = false;
    m_shutting_down = false;
    m_shutdown_running = false;
    _complete_shutdown_pending_signals(PlayFabResult::ok_result());
    if (m_owner != nullptr) {
        m_owner->finish_deferred_shutdown_if_ready();
    }
}

int PlayFabParty::dispatch() {
    if (!m_initialized || m_processing_state_changes || m_shutting_down) {
        return 0;
    }
    return _pump_state_changes();
}

Ref<PlayFabPartyChat> PlayFabParty::get_chat() const {
    return m_chat;
}

Array PlayFabParty::get_networks() const {
    Array networks;
    for (const Ref<PlayFabPartyNetwork> &network : m_networks) {
        if (network->m_established) {
            networks.push_back(network);
        }
    }
    return networks;
}

#ifdef GODOT_PLAYFAB_TEST_HOOKS
int64_t PlayFabParty::_test_create_network_max_user_count(
        const Ref<PlayFabPartyConfig> &p_config) {
    ERR_FAIL_COND_V_MSG(
            m_owner != nullptr || m_test_native || !m_pending_operations.empty() ||
                    !p_config.is_valid(),
            -1,
            "Party request snapshot requires a detached idle service and a valid config.");
    PendingOperation operation;
    operation.config = p_config;
    m_test_native = true;
    m_test_max_user_count = 0;
    Ref<PlayFabResult> error = _start_create_network_step(&operation);
    m_test_native = false;
    ERR_FAIL_COND_V(error.is_valid(), -1);
    return static_cast<int64_t>(m_test_max_user_count);
}

Signal PlayFabParty::_test_begin_establishment(bool p_host, bool p_chat, const Dictionary &p_dispatch_errors, bool p_append) {
    if (m_owner != nullptr || !m_pending_operations.empty() || (!p_append && !m_networks.empty()) || m_shutting_down ||
            (m_initialized && !m_test_native)) {
        return _make_error_signal(E_NOT_VALID_STATE, PARTY_RESOURCE_NOT_READY, "Fault injection requires an idle, detached test service.");
    }
    m_test_native = true;
    m_initialized = true;
    m_test_dispatch_errors = p_dispatch_errors.duplicate();
    if (!p_append) {
        m_test_dispatches.clear();
        m_test_endpoint_entities.clear();
        m_chat->clear();
        m_test_chat_control.unref();
    }
    if (p_chat && m_test_chat_control.is_null()) {
        m_test_chat_control.instantiate();
        m_test_chat_control->attach(this, reinterpret_cast<Party::PartyLocalChatControl *>(&m_test_handles[2]), true);
        m_chat->track(m_test_chat_control);
    }
    PendingOperation *operation = _create_pending(p_host ? PENDING_CREATE_NETWORK : PENDING_CONNECT_NETWORK);
    operation->host = p_host;
    operation->user.instantiate();
    operation->config.instantiate();
    operation->config->set_voice_chat_enabled(false);
    operation->config->set_text_chat_enabled(false);
    operation->native_user = reinterpret_cast<Party::PartyLocalUser *>(&m_test_handles[1]);
    // Registry-only identity: never attach a sentinel PF handle to PlayFabUser
    // or pass it to the SDK. Public release tests use the unsigned-in wrapper.
    PFEntityHandle registry_key = reinterpret_cast<PFEntityHandle>(&m_test_handles[0]);
    m_local_users[registry_key] = operation->native_user;
    if (m_test_chat_control.is_valid()) {
        m_local_chat_controls[registry_key] = m_test_chat_control;
    }
    operation->network.instantiate();
    operation->network->set_owner(this);
    operation->network->m_host = p_host;
    operation->network->m_local_user = operation->user;
    operation->network->m_native_local_user = operation->native_user;
    operation->network->set_state_value(p_host ? NETWORK_STATE_CREATING : NETWORK_STATE_CONNECTING);
    m_test_network = operation->network;
    m_test_network_handle = nullptr;
    Ref<PlayFabPendingSignal> signal = operation->pending_signal;
    Party::PartyNetworkDescriptor descriptor = {};
    Ref<PlayFabResult> error = p_host ? _start_create_network_step(operation) : _start_connect_network_step(operation, descriptor);
    if (error.is_valid()) {
        _fail_join(operation, error);
    }
    return signal->get_completed_signal();
}

void PlayFabParty::_test_party_batch(const Array &p_changes) {
    ERR_FAIL_COND(!m_test_native || m_processing_state_changes);
    // Pump failures use the production pump itself, with an empty injected
    // batch. No sentinel native handle is ever handed to the SDK.
    if (int64_t(m_test_dispatch_errors.get("start", 0)) != 0 ||
            int64_t(m_test_dispatch_errors.get("finish", 0)) != 0) {
        _pump_state_changes();
        return;
    }
    m_processing_state_changes = true;
    for (int i = 0; i < p_changes.size(); ++i) {
        Dictionary input = p_changes[i];
        String stage = input.get("stage", String());
        auto result = static_cast<Party::PartyStateChangeResult>(int64_t(input.get("result", 0)));
        uint32_t detail = static_cast<uint32_t>(int64_t(input.get("error", 0)));
        Party::PartyNetwork *network = m_test_network_handle;
        if (stage == "destroy") {
            Party::PartyNetworkDestroyedStateChange change = {};
            change.stateChangeType = Party::PartyStateChangeType::NetworkDestroyed;
            change.network = network;
            change.errorDetail = detail;
            change.reason = Party::PartyDestroyedReason::Requested;
            _process_state_change(&change);
            continue;
        }
        if (stage == "endpoint_created") {
            Party::PartyEndpointCreatedStateChange change = {};
            change.stateChangeType = Party::PartyStateChangeType::EndpointCreated;
            change.network = network;
            change.endpoint = reinterpret_cast<Party::PartyEndpoint *>(&m_test_handles[2]);
            _process_state_change(&change);
            continue;
        }
        if (stage == "request") {
            const int64_t endpoint_slot = int64_t(input.get("endpoint", 0));
            ERR_CONTINUE(endpoint_slot < 0 || endpoint_slot > 1);
            Party::PartyEndpoint *sender_endpoint = reinterpret_cast<Party::PartyEndpoint *>(
                    endpoint_slot == 0 ? &m_test_handles[2] : &m_test_handles[4]);

            Dictionary default_entity;
            default_entity["id"] = "offline-fixture";
            default_entity["type"] = "title_player_account";

            Dictionary payload = default_entity;
            if (input.has("payload")) {
                ERR_CONTINUE(input["payload"].get_type() != Variant::DICTIONARY);
                payload = input["payload"];
            }

            if (input.has("endpoint_entity")) {
                Variant endpoint_entity_value = input["endpoint_entity"];
                if (endpoint_entity_value.get_type() == Variant::NIL) {
                    m_test_endpoint_entities.erase(sender_endpoint);
                } else {
                    ERR_CONTINUE(endpoint_entity_value.get_type() != Variant::DICTIONARY);
                    m_test_endpoint_entities[sender_endpoint] = Dictionary(endpoint_entity_value);
                }
            } else {
                m_test_endpoint_entities[sender_endpoint] = default_entity;
            }

            PackedByteArray packet = build_handshake_request(
                    1,
                    String(payload.get("id", String())),
                    String(payload.get("type", String())));
            Party::PartyEndpointMessageReceivedStateChange change = {};
            change.stateChangeType = Party::PartyStateChangeType::EndpointMessageReceived;
            change.network = network;
            change.senderEndpoint = sender_endpoint;
            change.messageBuffer = packet.ptr();
            change.messageSize = static_cast<uint32_t>(packet.size());
            _process_state_change(&change);
            continue;
        }
        if (m_shutting_down) {
            continue;
        }
        ERR_CONTINUE(m_pending_operations.size() != 1);
        PendingOperation *operation = m_pending_operations.front();
        if (stage == "create") {
            ERR_CONTINUE(operation->kind != PENDING_CREATE_NETWORK || !operation->sdk_pending);
            Party::PartyCreateNewNetworkCompletedStateChange change = {};
            change.stateChangeType = Party::PartyStateChangeType::CreateNewNetworkCompleted;
            change.asyncIdentifier = operation;
            change.result = result;
            change.errorDetail = detail;
            _process_state_change(&change);
        } else if (stage == "connect") {
            ERR_CONTINUE(operation->kind != PENDING_CONNECT_NETWORK || !operation->sdk_pending);
            Party::PartyConnectToNetworkCompletedStateChange change = {};
            change.stateChangeType = Party::PartyStateChangeType::ConnectToNetworkCompleted;
            change.asyncIdentifier = operation;
            change.network = network;
            change.result = result;
            change.errorDetail = detail;
            _process_state_change(&change);
        } else if (stage == "authenticate") {
            ERR_CONTINUE(operation->kind != PENDING_AUTHENTICATE || !operation->sdk_pending);
            Party::PartyAuthenticateLocalUserCompletedStateChange change = {};
            change.stateChangeType = Party::PartyStateChangeType::AuthenticateLocalUserCompleted;
            change.asyncIdentifier = operation;
            change.network = network;
            change.result = result;
            change.errorDetail = detail;
            _process_state_change(&change);
        } else if (stage == "chat") {
            ERR_CONTINUE(operation->kind != PENDING_CONNECT_CHAT_CONTROL || !operation->sdk_pending);
            Party::PartyConnectChatControlCompletedStateChange change = {};
            change.stateChangeType = Party::PartyStateChangeType::ConnectChatControlCompleted;
            change.asyncIdentifier = operation;
            change.network = network;
            change.result = result;
            change.errorDetail = detail;
            _process_state_change(&change);
        } else if (stage == "endpoint") {
            ERR_CONTINUE(operation->kind != PENDING_CREATE_ENDPOINT || !operation->sdk_pending);
            Party::PartyCreateEndpointCompletedStateChange change = {};
            change.stateChangeType = Party::PartyStateChangeType::CreateEndpointCompleted;
            change.asyncIdentifier = operation;
            change.network = network;
            change.localEndpoint = reinterpret_cast<Party::PartyLocalEndpoint *>(&m_test_handles[3]);
            change.result = result;
            change.errorDetail = detail;
            _process_state_change(&change);
        } else if (stage == "leave") {
            ERR_CONTINUE(operation->kind != PENDING_LEAVE_NETWORK || !operation->sdk_pending);
            Party::PartyLeaveNetworkCompletedStateChange change = {};
            change.stateChangeType = Party::PartyStateChangeType::LeaveNetworkCompleted;
            change.asyncIdentifier = operation;
            change.network = network;
            change.result = result;
            change.errorDetail = detail;
            _process_state_change(&change);
            if (bool(input.get("repeat_completion", false))) {
                _process_state_change(&change);
            }
        } else if (stage == "reply") {
            ERR_CONTINUE(operation->kind != PENDING_JOIN_HANDSHAKE);
            _resolve_handshake_assignment(operation->network->get_local_peer().ptr(), nullptr, 2, operation);
        } else {
            ERR_PRINT("Unknown Party fault-injection completion stage.");
        }
    }
    m_processing_state_changes = false;
    if (m_shutdown_deferred_until_dispatch_complete) {
        shutdown();
    }
}

Dictionary PlayFabParty::_test_party_snapshot() const {
    Dictionary result;
    result["dispatches"] = m_test_dispatches.duplicate();
    result["pending"] = static_cast<int64_t>(m_pending_operations.size());
    result["networks"] = static_cast<int64_t>(m_networks.size());
    result["network"] = m_test_network;
    result["initialized"] = m_initialized;
    result["shutting_down"] = m_shutting_down;
    result["local_users"] = static_cast<int64_t>(m_local_users.size());
    result["local_chat_controls"] = static_cast<int64_t>(m_local_chat_controls.size());
    int64_t native_contexts = 0;
    for (PendingOperation *operation : m_pending_operations) {
        if (operation->sdk_pending || operation->native_user != nullptr || operation->native_network != nullptr ||
                operation->native_endpoint != nullptr || operation->native_chat_control != nullptr) {
            ++native_contexts;
        }
    }
    result["native_contexts"] = native_contexts;
    return result;
}

Dictionary PlayFabParty::_test_native_handles(const Ref<PlayFabPartyNetwork> &p_network, const Ref<PlayFabPartyPeer> &p_peer) const {
    Dictionary result;
    if (p_network.is_valid()) {
        result["network"] = p_network->get_native_handle() != nullptr;
        result["user"] = p_network->get_native_local_user() != nullptr;
        result["endpoint"] = p_network->get_native_local_endpoint() != nullptr;
        result["chat"] = p_network->get_native_local_chat_control() != nullptr;
        result["owner"] = p_network->m_owner != nullptr;
    }
    int64_t remote_endpoints = 0;
    if (p_peer.is_valid()) {
        for (const auto &entry : p_peer->m_peer_records) {
            if (entry.second.endpoint != nullptr) {
                ++remote_endpoints;
            }
        }
    }
    result["remote_endpoints"] = remote_endpoints;
    Dictionary endpoint_slots;
    if (p_peer.is_valid()) {
        const auto *slot_0_endpoint = reinterpret_cast<const Party::PartyEndpoint *>(&m_test_handles[2]);
        const auto *slot_1_endpoint = reinterpret_cast<const Party::PartyEndpoint *>(&m_test_handles[4]);
        for (const auto &entry : p_peer->m_peer_records) {
            int64_t slot = -1;
            if (entry.second.endpoint == slot_0_endpoint) {
                slot = 0;
            } else if (entry.second.endpoint == slot_1_endpoint) {
                slot = 1;
            }
            endpoint_slots[static_cast<int64_t>(entry.first)] = slot;
        }
    }
    result["endpoint_slots"] = endpoint_slots;
    return result;
}

void PlayFabParty::_test_set_dispatch_errors(const Dictionary &p_errors) {
    ERR_FAIL_COND(!m_test_native);
    m_test_dispatch_errors = p_errors.duplicate();
}

Signal PlayFabParty::_test_enqueue_shutdown_pending() {
    PendingOperation *operation = _create_pending(PENDING_NONE);
    return operation->pending_signal->get_completed_signal();
}

Signal PlayFabParty::_test_enqueue_destroy_chat_control_pending() {
    ERR_FAIL_COND_V_MSG(m_initialized, Signal(),
            "PlayFab Party destroy completion tests require an uninitialized service.");
    ERR_FAIL_COND_V_MSG(m_processing_state_changes, Signal(),
            "PlayFab Party destroy completion tests cannot enqueue while dispatching.");

    PendingOperation *operation = _create_pending(PENDING_DESTROY_CHAT_CONTROL);
    return operation->pending_signal->get_completed_signal();
}

void PlayFabParty::_test_dispatch_destroy_chat_control_completed(
        int64_t p_state_change_result,
        int64_t p_error_detail,
        bool p_shutdown_before_completion,
        bool p_finish_failure) {
    ERR_FAIL_COND_MSG(m_initialized,
            "PlayFab Party destroy completion tests require an uninitialized service.");
    ERR_FAIL_COND_MSG(m_processing_state_changes,
            "PlayFab Party destroy completion tests cannot start while dispatching.");

    PendingOperation *operation = nullptr;
    for (PendingOperation *candidate : m_pending_operations) {
        if (candidate != nullptr && candidate->kind == PENDING_DESTROY_CHAT_CONTROL) {
            operation = candidate;
            break;
        }
    }
    ERR_FAIL_NULL_MSG(operation,
            "PlayFab Party destroy completion tests require a queued destroy operation.");

    Party::PartyDestroyChatControlCompletedStateChange change{};
    change.stateChangeType = Party::PartyStateChangeType::DestroyChatControlCompleted;
    change.result = static_cast<Party::PartyStateChangeResult>(p_state_change_result);
    change.errorDetail = static_cast<uint32_t>(p_error_detail);
    change.asyncIdentifier = operation;

    m_processing_state_changes = true;
    if (p_shutdown_before_completion) {
        shutdown();
    }

    _process_state_change(&change);
    _process_state_change(&change);

    if (p_finish_failure) {
        _reset_after_state_change_finish_failure(
                PlayFabResult::error_result(E_FAIL, PARTY_STATE_FINISH_FAILED,
                        "PartyManager::FinishProcessingStateChanges failed."));
        return;
    }

    m_processing_state_changes = false;
    if (m_shutdown_deferred_until_dispatch_complete) {
        shutdown();
    }
}

int64_t PlayFabParty::_test_pending_operation_count() const {
    return static_cast<int64_t>(m_pending_operations.size());
}

Dictionary PlayFabParty::_test_classify_leave_network_completed(int64_t p_state_change_result, int64_t p_error_detail) const {
    const auto state_change_result = static_cast<Party::PartyStateChangeResult>(p_state_change_result);
    Ref<PlayFabResult> result = _party_leave_network_completed_result(state_change_result, static_cast<uint32_t>(p_error_detail));
    Dictionary payload;
    payload["state_change_result"] = _party_state_change_result_name(state_change_result);
    if (result.is_valid()) {
        payload["ok"] = result->is_ok();
        payload["hresult"] = result->get_hresult();
        payload["code"] = result->get_code();
        payload["message"] = result->get_message();
    }
    return payload;
}

Dictionary PlayFabParty::_test_chat_audio_selection(const Ref<PlayFabPartyConfig> &p_config, const String &p_platform_user_id) const {
    Ref<PlayFabPartyConfig> snapshot = chat_config_snapshot(p_config);
    ChatAudioSelection selection;
    String error;
    Dictionary payload;
    payload["ok"] = chat_audio_selection(snapshot, p_platform_user_id, selection, error);
    payload["message"] = error;
    payload["config"] = snapshot;
    if (error.is_empty()) {
        payload["input_type"] = static_cast<int64_t>(selection.input_type);
        payload["output_type"] = static_cast<int64_t>(selection.output_type);
        payload["input_context"] = selection.input_context;
        payload["output_context"] = selection.output_context;
    }
    return payload;
}
#endif

void PlayFabParty::_track_network(const Ref<PlayFabPartyNetwork> &p_network) {
    if (!p_network.is_valid()) {
        return;
    }
    for (const Ref<PlayFabPartyNetwork> &existing : m_networks) {
        if (existing == p_network) {
            return;
        }
    }
    m_networks.push_back(p_network);
}

void PlayFabParty::_untrack_network(const Ref<PlayFabPartyNetwork> &p_network) {
    if (!p_network.is_valid()) {
        return;
    }
    for (auto it = m_networks.begin(); it != m_networks.end(); ++it) {
        if (*it == p_network) {
            m_networks.erase(it);
            return;
        }
    }
}

Ref<PlayFabPartyNetwork> PlayFabParty::_find_network_by_native(Party::PartyNetwork *p_native) const {
    if (p_native == nullptr) {
        return Ref<PlayFabPartyNetwork>();
    }
    for (const Ref<PlayFabPartyNetwork> &network : m_networks) {
        if (network.is_valid() && network->get_native_handle() == p_native) {
            return network;
        }
    }
    return Ref<PlayFabPartyNetwork>();
}

Party::PartyLocalUser *PlayFabParty::_get_or_create_local_user(const Ref<PlayFabUser> &p_user, String *r_error) {
    if (!p_user.is_valid() || p_user->get_entity_handle() == nullptr) {
        if (r_error != nullptr) {
            *r_error = "PlayFabUser has no entity handle.";
        }
        return nullptr;
    }
    PFEntityHandle handle = p_user->get_entity_handle();
    auto it = m_local_users.find(handle);
    if (it != m_local_users.end()) {
        return it->second;
    }
    Party::PartyLocalUser *local_user = nullptr;
    PartyError err = Party::PartyManager::GetSingleton().CreateLocalUser(handle, &local_user);
    if (PARTY_FAILED(err) || local_user == nullptr) {
        if (r_error != nullptr) {
            *r_error = _party_error_message(err);
        }
        return nullptr;
    }
    m_local_users[handle] = local_user;
    return local_user;
}

void PlayFabParty::_release_local_user(PFEntityHandle p_handle) {
    // Tear down this user's reusable chat control before the user itself.
    auto cc = m_local_chat_controls.find(p_handle);
    if (cc != m_local_chat_controls.end()) {
        if (cc->second.is_valid()) {
            _destroy_chat_control(cc->second);
        }
        m_local_chat_controls.erase(cc);
    }
    auto it = m_local_users.find(p_handle);
    if (it == m_local_users.end()) {
        return;
    }
    if (it->second != nullptr) {
        Party::PartyManager::GetSingleton().DestroyLocalUser(it->second, nullptr);
    }
    m_local_users.erase(it);
}

void PlayFabParty::_release_all_local_users() {
    // Native chat controls are torn down by PartyManager::Cleanup() at
    // shutdown; just drop our wrapper references here.
    m_local_chat_controls.clear();
    for (auto &entry : m_local_users) {
        if (entry.second != nullptr) {
            Party::PartyManager::GetSingleton().DestroyLocalUser(entry.second, nullptr);
        }
    }
    m_local_users.clear();
}

void PlayFabParty::_reset_after_state_change_finish_failure(const Ref<PlayFabResult> &p_result) {
    Ref<PlayFabResult> result = p_result;
    if (result.is_null()) {
        result = PlayFabResult::error_result(E_FAIL, PARTY_STATE_FINISH_FAILED, "PartyManager::FinishProcessingStateChanges failed.");
    }

    m_shutting_down = true;
    for (PendingOperation *operation : m_pending_operations) {
        if (operation->failure.is_null()) {
            operation->failure = result;
        }
    }
    std::vector<Ref<PlayFabPartyNetwork>> networks = m_networks;
    for (const Ref<PlayFabPartyNetwork> &network : networks) {
        if (!network.is_valid()) {
            continue;
        }
        network->set_state_value(NETWORK_STATE_FAILED);
        _emit_network_state(network, NETWORK_CHANGE_ERROR, 0, result, "PlayFab Party state processing failed.");
    }
    emit_signal("party_error", result);
    m_processing_state_changes = false;
    shutdown();
}

PlayFabParty::PendingOperation *PlayFabParty::_create_pending(int32_t p_kind) {
    PendingOperation *operation = new PendingOperation;
    operation->kind = p_kind;
    operation->pending_signal = _make_pending_signal();
    m_pending_operations.push_back(operation);
    return operation;
}

void PlayFabParty::_cancel_active_pending_operations(const String &p_cancel_message) {
    for (PendingOperation *operation : m_pending_operations) {
        if (operation->failure.is_null()) {
            operation->failure = PlayFabResult::cancelled(p_cancel_message);
        }
    }
}

void PlayFabParty::_complete_shutdown_pending_signals(const Ref<PlayFabResult> &p_result) {
    std::vector<Ref<PlayFabPendingSignal>> pending_signals;
    pending_signals.swap(m_shutdown_pending_signals);
    for (const Ref<PlayFabPendingSignal> &pending_signal : pending_signals) {
        if (pending_signal.is_valid()) {
            pending_signal->complete_deferred(p_result);
        }
    }
}

void PlayFabParty::_complete_pending(PendingOperation *p_operation, const Ref<PlayFabResult> &p_result) {
    if (p_operation == nullptr) {
        return;
    }
    ERR_FAIL_COND_MSG(
            std::find(m_pending_operations.begin(), m_pending_operations.end(), p_operation) == m_pending_operations.end(),
            "PlayFab.party cannot complete an operation it no longer owns.");
    if (m_shutting_down && m_initialized) {
        return;
    }

    Ref<PlayFabPendingSignal> signal = p_operation->pending_signal;
    Ref<PlayFabResult> result = p_result;
    m_pending_operations.erase(std::remove(m_pending_operations.begin(), m_pending_operations.end(), p_operation), m_pending_operations.end());
    delete p_operation;
    // Never retain a raw operation across a synchronous script callback.
    if (m_processing_state_changes || m_shutdown_running) {
        signal->complete(result);
    } else {
        signal->complete_deferred(result);
    }
}

uint32_t PlayFabParty::_invoke_native(const String &p_stage, const std::function<uint32_t()> &p_invoke) {
#ifdef GODOT_PLAYFAB_TEST_HOOKS
    if (m_test_native) {
        m_test_dispatches.push_back(p_stage);
        return static_cast<uint32_t>(int64_t(m_test_dispatch_errors.get(p_stage, 0)));
    }
#endif
    return p_invoke();
}

bool PlayFabParty::_read_handshake_endpoint_entity_key(Party::PartyEndpoint *p_endpoint, Dictionary *r_entity_key) {
    if (p_endpoint == nullptr || r_entity_key == nullptr) {
        return false;
    }

    String entity_id;
    String entity_type;
#ifdef GODOT_PLAYFAB_TEST_HOOKS
    if (m_test_native) {
        PartyError id_error = _invoke_native("endpoint_entity_id", []() -> uint32_t { return 0; });
        if (PARTY_FAILED(id_error)) {
            return false;
        }
        auto entity_it = m_test_endpoint_entities.find(p_endpoint);
        if (entity_it == m_test_endpoint_entities.end()) {
            return false;
        }
        entity_id = String(entity_it->second.get("id", String()));
        if (entity_id.is_empty()) {
            return false;
        }

        PartyError type_error = _invoke_native("endpoint_entity_type", []() -> uint32_t { return 0; });
        if (PARTY_FAILED(type_error)) {
            return false;
        }
        entity_type = String(entity_it->second.get("type", String()));
        if (entity_type.is_empty()) {
            return false;
        }
    } else
#endif
    {
        PartyString native_entity_id = nullptr;
        PartyError id_error = _invoke_native("endpoint_entity_id", [&]() { return p_endpoint->GetEntityId(&native_entity_id); });
        if (PARTY_FAILED(id_error) || native_entity_id == nullptr) {
            return false;
        }
        entity_id = party_string(native_entity_id);
        if (entity_id.is_empty()) {
            return false;
        }

        PartyString native_entity_type = nullptr;
        PartyError type_error = _invoke_native("endpoint_entity_type", [&]() { return p_endpoint->GetEntityType(&native_entity_type); });
        if (PARTY_FAILED(type_error) || native_entity_type == nullptr) {
            return false;
        }
        entity_type = party_string(native_entity_type);
        if (entity_type.is_empty()) {
            return false;
        }
    }

    Dictionary entity_key;
    entity_key["id"] = entity_id;
    entity_key["type"] = entity_type;
    *r_entity_key = entity_key;
    return true;
}

void PlayFabParty::_detach_network(const Ref<PlayFabPartyNetwork> &p_network) {
    if (p_network.is_null()) {
        return;
    }
    Ref<PlayFabPartyPeer> peer = p_network->get_local_peer();
    p_network->detach_native();
    _untrack_network(p_network);
    if (peer.is_valid()) {
        peer->set_connection_status(MultiplayerPeer::CONNECTION_DISCONNECTED);
        peer->set_unique_id(0);
    }
}

void PlayFabParty::_fail_join(PendingOperation *p_operation, const Ref<PlayFabResult> &p_result) {
    if (p_operation->failure.is_null()) {
        p_operation->failure = p_result;
    }
    Ref<PlayFabResult> failure = p_operation->failure;
    Ref<PlayFabPartyNetwork> network = p_operation->network;
    if (network.is_valid()) {
        network->set_state_value(NETWORK_STATE_FAILED);
        Ref<PlayFabPartyPeer> peer = network->get_local_peer();
        if (peer.is_valid()) {
            peer->set_connection_status(MultiplayerPeer::CONNECTION_DISCONNECTED);
        }
    }
    if (!m_shutting_down && !p_operation->sdk_pending) {
        if (network.is_null() || network->get_native_handle() == nullptr) {
            _detach_network(network);
            _complete_pending(p_operation, failure);
        } else {
            p_operation->kind = PENDING_LEAVE_NETWORK;
            PartyError err = _invoke_native("leave", [p_operation]() {
                return p_operation->native_network->LeaveNetwork(p_operation);
            });
            if (PARTY_FAILED(err)) {
                // No ownership boundary was reached. Keep the original failure
                // and context until the caller escalates to scoped shutdown.
                emit_signal("party_error", _party_error_result(err, PARTY_RESOURCE_NOT_READY, "PartyNetwork::LeaveNetwork (rollback)"));
            } else {
                p_operation->sdk_pending = true;
            }
        }
    }
    if (network.is_valid() && !m_shutting_down) {
        _emit_network_state(network, NETWORK_CHANGE_ERROR, 0, failure, "Network establishment failed; rolling back.");
    }
}

PlayFabParty::PendingOperation *PlayFabParty::_find_pending(int32_t p_kind, Party::PartyNetwork *p_native_network) {
    for (PendingOperation *op : m_pending_operations) {
        if (op != nullptr && op->kind == p_kind && op->native_network == p_native_network) {
            return op;
        }
    }
    return nullptr;
}

PlayFabParty::PendingOperation *PlayFabParty::_find_pending_join(Party::PartyNetwork *p_native_network) {
    for (PendingOperation *op : m_pending_operations) {
        if (op != nullptr && op->native_network == p_native_network &&
                (op->kind == PENDING_JOIN_HANDSHAKE ||
                        op->kind == PENDING_CREATE_ENDPOINT ||
                        op->kind == PENDING_AUTHENTICATE ||
                        op->kind == PENDING_CONNECT_NETWORK ||
                        op->kind == PENDING_CONNECT_CHAT_CONTROL ||
                        op->kind == PENDING_CREATE_CHAT_CONTROL)) {
            return op;
        }
    }
    return nullptr;
}

bool PlayFabParty::_abort_join_op_if_network_dead(PendingOperation *p_operation) {
    if (p_operation == nullptr) {
        return false;
    }
    if (m_shutting_down) {
        return true;
    }
    if (p_operation->failure.is_valid()) {
        _fail_join(p_operation, p_operation->failure);
        return true;
    }
    if (p_operation->pending_signal->was_cancel_requested()) {
        _fail_join(p_operation, PlayFabResult::cancelled("PlayFab Party operation cancelled."));
        return true;
    }
    if (p_operation->kind == PENDING_CREATE_NETWORK || p_operation->network.is_null() || p_operation->network->get_native_handle() != nullptr) {
        return false;
    }
    // _process_network_destroyed already emitted NETWORK_CHANGE_DESTROYED on
    // this wrapper; do not emit a second NETWORK_CHANGE_ERROR. Resolve the
    // awaiting join_*_async() call with the actual destruction reason if we
    // captured one on the wrapper, falling back to a generic message otherwise.
    Ref<PlayFabResult> result = p_operation->network->m_destroyed_result;
    if (result.is_null()) {
        result = PlayFabResult::error_result(E_FAIL, PARTY_RESOURCE_NOT_READY, "Network destroyed during join.");
    }
    _fail_join(p_operation, result);
    return true;
}

// ---------------------------------------------------------------------------
// PlayFabParty (network operations)

Signal PlayFabParty::create_and_join_network_async(const Ref<PlayFabUser> &p_user, const Ref<PlayFabPartyConfig> &p_config) {
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, PARTY_SHUTTING_DOWN,
                "PlayFab.party.create_and_join_network_async() cannot start while PlayFab Party is shutting down.");
    }
    // Validate the caller-supplied config bitmask first so the error
    // message points at a static, code-authored mistake instead of a
    // transient sign-in / initialization state issue.
    Ref<PlayFabPartyConfig> config = p_config;
    if (config.is_null()) {
        config.instantiate();
    }
    String connectivity_error;
    if (!_validate_direct_peer_connectivity(config->get_direct_peer_connectivity(), &connectivity_error)) {
        return _make_error_signal(E_INVALIDARG, PARTY_INVALID_OPTIONS, connectivity_error);
    }
    if (config->get_max_players() < 0 || config->get_max_players() > static_cast<int64_t>(UINT32_MAX)) {
        return _make_error_signal(E_INVALIDARG, PARTY_INVALID_OPTIONS,
                "PlayFabPartyConfig.max_players must be between 0 and 4294967295.");
    }

    Ref<PlayFabResult> validation = _validate_user(p_user);
    if (validation.is_valid() && !validation->is_ok()) {
        if (_get_runtime() != nullptr) {
        }
        Ref<PlayFabPendingSignal> pending_signal = _make_pending_signal();
        pending_signal->complete_deferred(validation);
        return pending_signal->get_completed_signal();
    }

    HRESULT hr = _ensure_initialized();
    if (FAILED(hr)) {
        return _make_error_signal(hr, PARTY_NOT_INITIALIZED,
                "PlayFab.party requires initialization before creating a network.");
    }

    String error_text;
    Party::PartyLocalUser *local_user = _get_or_create_local_user(p_user, &error_text);
    if (local_user == nullptr) {
        return _make_error_signal(E_FAIL, PARTY_INVALID_USER,
                String("Failed to create Party local user: ") + error_text);
    }

    PendingOperation *operation = _create_pending(PENDING_CREATE_NETWORK);
    operation->user = p_user;
    operation->config = config;
    operation->host = true;
    operation->native_user = local_user;
    operation->invitation_id = config->get_invitation_id();
    operation->network.instantiate();
    operation->network->set_owner(this);
    operation->network->set_state_value(NETWORK_STATE_CREATING);
    operation->network->m_local_user = p_user;
    operation->network->m_host = true;
    operation->network->m_native_local_user = local_user;

    Ref<PlayFabPendingSignal> signal = operation->pending_signal;
    Ref<PlayFabResult> error = _start_create_network_step(operation);
    if (error.is_valid()) {
        _fail_join(operation, error);
    }
    return signal->get_completed_signal();
}

Ref<PlayFabResult> PlayFabParty::_start_create_network_step(PendingOperation *operation) {
    Ref<PlayFabPartyConfig> config = operation->config;
    Party::PartyNetworkConfiguration net_config = {};
    net_config.maxUserCount = static_cast<uint32_t>(config->get_max_players());
#ifdef GODOT_PLAYFAB_TEST_HOOKS
    if (m_test_native) {
        m_test_max_user_count = net_config.maxUserCount;
    }
#endif
    net_config.maxDeviceCount = net_config.maxUserCount;
    net_config.maxUsersPerDeviceCount = 1;
    net_config.maxDevicesPerUserCount = 1;
    net_config.maxEndpointsPerDeviceCount = 1;
    net_config.directPeerConnectivityOptions = static_cast<Party::PartyDirectPeerConnectivityOptions>(config->get_direct_peer_connectivity());
    Party::PartyInvitationConfiguration invite_config = {};
    const CharString invite_id_utf8 = config->get_invitation_id().utf8();
    invite_config.identifier = invite_id_utf8.length() > 0 ? invite_id_utf8.get_data() : nullptr;
    invite_config.revocability = Party::PartyInvitationRevocability::Anyone;
    char applied_invitation_id[Party::c_maxInvitationIdentifierStringLength + 1] = {};
    PartyError err = _invoke_native("create", [&]() { return Party::PartyManager::GetSingleton().CreateNewNetwork(
            operation->native_user,
            &net_config,
            0,
            nullptr,
            &invite_config,
            operation,
            nullptr,
            applied_invitation_id); });
    if (PARTY_FAILED(err)) {
        return _party_error_result(err, PARTY_NETWORK_CREATE_FAILED, "PartyManager::CreateNewNetwork");
    }
    operation->invitation_id = String::utf8(applied_invitation_id);
    operation->sdk_pending = true;
    return Ref<PlayFabResult>();
}

Ref<PlayFabResult> PlayFabParty::_start_connect_network_step(PendingOperation *operation, const Party::PartyNetworkDescriptor &descriptor) {
    Party::PartyNetwork *network_handle = nullptr;
    PartyError err = _invoke_native("connect", [&]() {
        return Party::PartyManager::GetSingleton().ConnectToNetwork(&descriptor, operation, &network_handle);
    });
    if (PARTY_FAILED(err)) {
        return _party_error_result(err, PARTY_NETWORK_CONNECT_FAILED, "PartyManager::ConnectToNetwork");
    }
#ifdef GODOT_PLAYFAB_TEST_HOOKS
    if (m_test_native) {
        m_test_network_handles.push_back(0);
        network_handle = reinterpret_cast<Party::PartyNetwork *>(&m_test_network_handles.back());
        m_test_network_handle = network_handle;
    }
#endif
    operation->sdk_pending = true;
    operation->kind = PENDING_CONNECT_NETWORK;
    operation->native_network = network_handle;
    operation->network->set_network_id(String::utf8(descriptor.networkIdentifier));
    operation->network->attach_native(network_handle, operation->native_user, nullptr, nullptr);
    operation->network->set_state_value(NETWORK_STATE_CONNECTING);
    _track_network(operation->network);
    return Ref<PlayFabResult>();
}

Signal PlayFabParty::join_network_async(const Ref<PlayFabUser> &p_user, const String &p_descriptor, const Ref<PlayFabPartyConfig> &p_config) {
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, PARTY_SHUTTING_DOWN,
                "PlayFab.party.join_network_async() cannot start while PlayFab Party is shutting down.");
    }
    Ref<PlayFabResult> validation = _validate_user(p_user);
    if (validation.is_valid() && !validation->is_ok()) {
        if (_get_runtime() != nullptr) {
        }
        Ref<PlayFabPendingSignal> pending_signal = _make_pending_signal();
        pending_signal->complete_deferred(validation);
        return pending_signal->get_completed_signal();
    }

    if (p_descriptor.is_empty()) {
        return _make_error_signal(E_INVALIDARG, PARTY_DESCRIPTOR_INVALID,
                "PlayFab.party.join_network_async() requires a non-empty descriptor string.");
    }

    HRESULT hr = _ensure_initialized();
    if (FAILED(hr)) {
        return _make_error_signal(hr, PARTY_NOT_INITIALIZED,
                "PlayFab.party requires initialization before joining a network.");
    }

    Party::PartyNetworkDescriptor descriptor = {};
    const CharString descriptor_utf8 = p_descriptor.utf8();
    PartyError deserialize_err = Party::PartyManager::GetSingleton().DeserializeNetworkDescriptor(descriptor_utf8.get_data(), &descriptor);
    if (PARTY_FAILED(deserialize_err)) {
        return _make_error_signal(E_INVALIDARG, PARTY_DESCRIPTOR_INVALID,
                String("Failed to deserialize PartyNetworkDescriptor: ") + _party_error_message(deserialize_err));
    }

    Ref<PlayFabPartyConfig> config = p_config;
    if (config.is_null()) {
        config.instantiate();
    }

    String error_text;
    Party::PartyLocalUser *local_user = _get_or_create_local_user(p_user, &error_text);
    if (local_user == nullptr) {
        return _make_error_signal(E_FAIL, PARTY_INVALID_USER,
                String("Failed to create Party local user: ") + error_text);
    }

    PendingOperation *operation = _create_pending(PENDING_CONNECT_NETWORK);
    operation->user = p_user;
    operation->config = config;
    operation->host = false;
    operation->descriptor = p_descriptor;
    operation->native_user = local_user;
    operation->invitation_id = config->get_invitation_id();
    operation->network.instantiate();
    operation->network->set_owner(this);
    operation->network->set_state_value(NETWORK_STATE_CONNECTING);
    operation->network->m_local_user = p_user;
    operation->network->m_host = false;
    operation->network->m_native_local_user = local_user;
    operation->network->set_descriptor(p_descriptor);
    operation->network->set_network_id(String::utf8(descriptor.networkIdentifier));

    Ref<PlayFabPendingSignal> signal = operation->pending_signal;
    Ref<PlayFabResult> error = _start_connect_network_step(operation, descriptor);
    if (error.is_valid()) {
        _fail_join(operation, error);
    }
    return signal->get_completed_signal();
}

Signal PlayFabParty::leave_network_async(const Ref<PlayFabPartyNetwork> &p_network) {
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, PARTY_SHUTTING_DOWN,
                "PlayFab.party.leave_network_async() cannot start while PlayFab Party is shutting down.");
    }
    if (!p_network.is_valid()) {
        return _make_error_signal(E_INVALIDARG, PARTY_INVALID_OPTIONS,
                "PlayFab.party.leave_network_async() requires a non-null network.");
    }

    // Godot may close a guest peer when the host disappears before the title
    // requests its own leave. Both callers must share the SDK-owned context.
    for (PendingOperation *operation : m_pending_operations) {
        if (operation->kind == PENDING_LEAVE_NETWORK && operation->network == p_network) {
            return operation->pending_signal->get_completed_signal();
        }
    }

    Ref<PlayFabPartyNetwork> tracked;
    for (const Ref<PlayFabPartyNetwork> &existing : m_networks) {
        if (existing == p_network) {
            tracked = existing;
            break;
        }
    }
    if (!tracked.is_valid() || tracked->get_native_handle() == nullptr) {
        return _make_error_signal(E_NOT_VALID_STATE, PARTY_RESOURCE_NOT_READY,
                "PlayFab.party.leave_network_async() received a network with no active resources.");
    }

    PendingOperation *operation = _create_pending(PENDING_LEAVE_NETWORK);
    operation->network = tracked;
    operation->native_network = tracked->get_native_handle();

    Ref<PlayFabPendingSignal> signal = operation->pending_signal;
    PartyError err = _invoke_native("leave", [&]() { return tracked->get_native_handle()->LeaveNetwork(operation); });
    if (PARTY_FAILED(err)) {
        Ref<PlayFabResult> result = _party_error_result(err, PARTY_RESOURCE_NOT_READY, "PartyNetwork::LeaveNetwork");
        _complete_pending(operation, result);
        return signal->get_completed_signal();
    }
    operation->sdk_pending = true;
    tracked->set_state_value(NETWORK_STATE_DISCONNECTING);
    return signal->get_completed_signal();
}

// ---------------------------------------------------------------------------
// PlayFabParty (state-change pump and routing)

int PlayFabParty::_pump_state_changes() {
    if (!m_initialized) {
        return 0;
    }
    if (m_processing_state_changes) {
        return 0;
    }
    m_processing_state_changes = true;

    uint32_t change_count = 0;
    Party::PartyStateChangeArray changes = nullptr;
    PartyError err = _invoke_native("start", [&]() { return Party::PartyManager::GetSingleton().StartProcessingStateChanges(&change_count, &changes); });
    if (PARTY_FAILED(err)) {
        _reset_after_state_change_finish_failure(_party_error_result(err, PARTY_STATE_START_FAILED, "PartyManager::StartProcessingStateChanges"));
        return 0;
    }

    int processed = 0;
    for (uint32_t i = 0; i < change_count; ++i) {
        const Party::PartyStateChange *change = changes[i];
        if (change == nullptr) {
            continue;
        }
        _process_state_change(change);
        ++processed;
    }

    err = _invoke_native("finish", [&]() { return Party::PartyManager::GetSingleton().FinishProcessingStateChanges(change_count, changes); });
    if (PARTY_FAILED(err)) {
        Ref<PlayFabResult> result = _party_error_result(err, PARTY_STATE_FINISH_FAILED, "PartyManager::FinishProcessingStateChanges");
        _reset_after_state_change_finish_failure(result);
        return processed;
    }
    m_processing_state_changes = false;
    if (m_shutdown_deferred_until_dispatch_complete) {
        shutdown();
    }
    return processed;
}

void PlayFabParty::_process_state_change(const Party::PartyStateChange *p_change) {
    if (p_change == nullptr || m_shutting_down) {
        return;
    }
    switch (p_change->stateChangeType) {
        case Party::PartyStateChangeType::CreateNewNetworkCompleted:
            _process_create_new_network_completed(p_change);
            break;
        case Party::PartyStateChangeType::ConnectToNetworkCompleted:
            _process_connect_to_network_completed(p_change);
            break;
        case Party::PartyStateChangeType::AuthenticateLocalUserCompleted:
            _process_authenticate_local_user_completed(p_change);
            break;
        case Party::PartyStateChangeType::CreateEndpointCompleted:
            _process_create_endpoint_completed(p_change);
            break;
        case Party::PartyStateChangeType::EndpointCreated:
            _process_endpoint_created(p_change);
            break;
        case Party::PartyStateChangeType::EndpointDestroyed:
            _process_endpoint_destroyed(p_change);
            break;
        case Party::PartyStateChangeType::EndpointMessageReceived:
            _process_endpoint_message_received(p_change);
            break;
        case Party::PartyStateChangeType::NetworkDescriptorChanged:
            _process_network_descriptor_changed(p_change);
            break;
        case Party::PartyStateChangeType::LeaveNetworkCompleted:
            _process_leave_network_completed(p_change);
            break;
        case Party::PartyStateChangeType::NetworkDestroyed:
            _process_network_destroyed(p_change);
            break;
        case Party::PartyStateChangeType::CreateChatControlCompleted:
            _process_create_chat_control_completed(p_change);
            break;
        case Party::PartyStateChangeType::ConnectChatControlCompleted:
            _process_connect_chat_control_completed(p_change);
            break;
        case Party::PartyStateChangeType::DestroyChatControlCompleted:
            _process_destroy_chat_control_completed(p_change);
            break;
        case Party::PartyStateChangeType::SetChatAudioInputCompleted:
            _process_set_chat_audio_input_completed(p_change);
            break;
        case Party::PartyStateChangeType::SetChatAudioOutputCompleted:
            _process_set_chat_audio_output_completed(p_change);
            break;
        case Party::PartyStateChangeType::SetLanguageCompleted:
            _process_set_language_completed(p_change);
            break;
        case Party::PartyStateChangeType::SetTranscriptionOptionsCompleted:
            _process_set_transcription_options_completed(p_change);
            break;
        case Party::PartyStateChangeType::SetTextChatOptionsCompleted:
            _process_set_text_chat_options_completed(p_change);
            break;
        case Party::PartyStateChangeType::SetChatAudioEncoderBitrateCompleted:
            _process_set_chat_audio_encoder_bitrate_completed(p_change);
            break;
        case Party::PartyStateChangeType::PopulateAvailableTextToSpeechProfilesCompleted:
            _process_populate_text_to_speech_profiles_completed(p_change);
            break;
        case Party::PartyStateChangeType::SetTextToSpeechProfileCompleted:
            _process_set_text_to_speech_profile_completed(p_change);
            break;
        case Party::PartyStateChangeType::SynthesizeTextToSpeechCompleted:
            _process_synthesize_text_to_speech_completed(p_change);
            break;
        case Party::PartyStateChangeType::LocalChatAudioInputChanged:
            _process_local_chat_audio_input_changed(p_change);
            break;
        case Party::PartyStateChangeType::LocalChatAudioOutputChanged:
            _process_local_chat_audio_output_changed(p_change);
            break;
        case Party::PartyStateChangeType::ChatControlCreated:
            _process_chat_control_created(p_change);
            break;
        case Party::PartyStateChangeType::ChatControlDestroyed:
            _process_chat_control_destroyed(p_change);
            break;
        case Party::PartyStateChangeType::ChatTextReceived:
            _process_chat_text_received(p_change);
            break;
        case Party::PartyStateChangeType::VoiceChatTranscriptionReceived:
            _process_voice_chat_transcription_received(p_change);
            break;
        default:
            // Other state-change types (RegionsChanged, etc.) are absorbed silently.
            break;
    }
}

// ---------------------------------------------------------------------------
// PlayFabParty (state-change handlers)

void PlayFabParty::_process_create_new_network_completed(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartyCreateNewNetworkCompletedStateChange *>(p_change);
    PendingOperation *operation = static_cast<PendingOperation *>(change->asyncIdentifier);
    if (operation == nullptr) {
        return;
    }
    operation->sdk_pending = false;
    if (_abort_join_op_if_network_dead(operation)) {
        return;
    }
    if (change->result != Party::PartyStateChangeResult::Succeeded) {
        Ref<PlayFabResult> result = _party_state_change_error_result(change->result, change->errorDetail, PARTY_NETWORK_CREATE_FAILED, "PartyCreateNewNetwork");
        _fail_join(operation, result);
        return;
    }
    Ref<PlayFabResult> error = _start_connect_network_step(operation, change->networkDescriptor);
    if (error.is_valid()) {
        _fail_join(operation, error);
    }
}

void PlayFabParty::_process_connect_to_network_completed(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartyConnectToNetworkCompletedStateChange *>(p_change);
    PendingOperation *operation = static_cast<PendingOperation *>(change->asyncIdentifier);
    if (operation == nullptr) {
        return;
    }
    operation->sdk_pending = false;
    if (_abort_join_op_if_network_dead(operation)) {
        return;
    }
    if (change->result != Party::PartyStateChangeResult::Succeeded) {
        Ref<PlayFabResult> result = _party_state_change_error_result(change->result, change->errorDetail, PARTY_NETWORK_CONNECT_FAILED, "PartyConnectToNetwork");
        _fail_join(operation, result);
        return;
    }

    if (operation->network.is_valid()) {
        operation->native_network = change->network;
        operation->network->attach_native(change->network, operation->native_user, nullptr, nullptr);
        operation->network->set_state_value(NETWORK_STATE_AUTHENTICATING);
        _emit_network_state(operation->network, NETWORK_CHANGE_STATE, 0, Ref<PlayFabResult>(), "connecting");
    }
    if (_abort_join_op_if_network_dead(operation)) {
        return;
    }

    PartyError err = _invoke_native("authenticate", [&]() { return change->network->AuthenticateLocalUser(
            operation->native_user,
            operation->invitation_id.utf8().get_data(),
            operation); });
    if (PARTY_FAILED(err)) {
        Ref<PlayFabResult> result = _party_error_result(err, PARTY_NETWORK_CONNECT_FAILED, "PartyNetwork::AuthenticateLocalUser");
        _fail_join(operation, result);
        return;
    }
    operation->kind = PENDING_AUTHENTICATE;
    operation->sdk_pending = true;
}

void PlayFabParty::_process_authenticate_local_user_completed(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartyAuthenticateLocalUserCompletedStateChange *>(p_change);
    PendingOperation *operation = static_cast<PendingOperation *>(change->asyncIdentifier);
    if (operation == nullptr) {
        return;
    }
    operation->sdk_pending = false;
    if (_abort_join_op_if_network_dead(operation)) {
        return;
    }
    if (change->result != Party::PartyStateChangeResult::Succeeded) {
        Ref<PlayFabResult> result = _party_state_change_error_result(change->result, change->errorDetail, PARTY_NETWORK_CONNECT_FAILED, "PartyAuthenticateLocalUser");
        _fail_join(operation, result);
        return;
    }

    bool need_chat = false;
    if (operation->config.is_valid()) {
        need_chat = operation->config->is_voice_chat_enabled() || operation->config->is_text_chat_enabled();
    }

    // Chat-control creation is decoupled from network join (Phase C): the
    // control is created explicitly via
    // PlayFab.party.chat.create_local_chat_control_async(). Join never creates a
    // chat control — if this local user already owns one, connect it to this
    // network; otherwise this network simply carries no chat, regardless of the
    // join config's voice/text flags.
    Ref<PlayFabPartyChatControl> existing_chat_control;
#ifdef GODOT_PLAYFAB_TEST_HOOKS
    if (m_test_native) {
        existing_chat_control = m_test_chat_control;
    }
#endif
    if (operation->user.is_valid() && operation->user->get_entity_handle() != nullptr) {
        auto it = m_local_chat_controls.find(operation->user->get_entity_handle());
        if (it != m_local_chat_controls.end()) {
            existing_chat_control = it->second;
        }
    }
    if (existing_chat_control.is_valid() && existing_chat_control->get_native_handle() != nullptr) {
        HRESULT hr = _start_connect_chat_control_step(operation, existing_chat_control);
        if (FAILED(hr)) {
            _fail_join(operation, operation->dispatch_error.is_valid() ? operation->dispatch_error :
                    PlayFabResult::error_result(hr, PARTY_CHAT_CONTROL_CREATE_FAILED, "Failed to connect chat control."));
        }
        return;
    }
    if (need_chat) {
        // The join asked for chat but this user has not created a local chat
        // control yet. Surface a warning so the silent "no chat on this network"
        // outcome is diagnosable; the join itself continues without chat.
        WARN_PRINT("PlayFab.party: network join requested chat but the local user has no chat control; "
                   "call PlayFab.party.chat.create_local_chat_control_async() before joining. Continuing without chat.");
    }

    HRESULT hr = _start_create_endpoint_step(operation);
    if (FAILED(hr)) {
        _fail_join(operation, operation->dispatch_error.is_valid() ? operation->dispatch_error :
                PlayFabResult::error_result(hr, PARTY_TRANSPORT_CREATE_FAILED, "Failed to create endpoint."));
    }
}

void PlayFabParty::_process_create_endpoint_completed(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartyCreateEndpointCompletedStateChange *>(p_change);
    PendingOperation *operation = static_cast<PendingOperation *>(change->asyncIdentifier);
    if (operation == nullptr) {
        return;
    }
    operation->sdk_pending = false;
    if (_abort_join_op_if_network_dead(operation)) {
        return;
    }
    if (change->result != Party::PartyStateChangeResult::Succeeded) {
        Ref<PlayFabResult> result = _party_state_change_error_result(change->result, change->errorDetail, PARTY_TRANSPORT_CREATE_FAILED, "PartyCreateEndpoint");
        _fail_join(operation, result);
        return;
    }

    if (operation->network.is_valid()) {
        operation->native_endpoint = change->localEndpoint;
        operation->network->m_native_local_endpoint = change->localEndpoint;
        String descriptor;
        String network_id;
#ifdef GODOT_PLAYFAB_TEST_HOOKS
        if (!m_test_native)
#endif
        {
            descriptor = _capture_finalized_descriptor(operation->network->get_native_handle());
            network_id = _capture_network_identifier(operation->network->get_native_handle());
        }
        if (!descriptor.is_empty()) {
            operation->network->set_descriptor(descriptor);
        }
        if (!network_id.is_empty()) {
            operation->network->set_network_id(network_id);
        }
    }

    if (operation->host) {
        if (operation->network.is_valid()) {
            Ref<PlayFabPartyPeer> local_peer;
            local_peer.instantiate();
            local_peer->set_network(operation->network);
            local_peer->set_unique_id(HOST_PEER_ID);
            local_peer->set_connection_status(MultiplayerPeer::CONNECTION_CONNECTED);
            operation->network->m_local_peer = local_peer;
            operation->network->set_state_value(NETWORK_STATE_CONNECTED);
            _emit_network_state(operation->network, NETWORK_CHANGE_STATE, HOST_PEER_ID, Ref<PlayFabResult>(), "connected");
        }
        if (_abort_join_op_if_network_dead(operation)) {
            return;
        }
        operation->network->m_established = true;
        _complete_pending(operation, PlayFabResult::ok_result(operation->network));
        return;
    }

    // Client path: create the local peer (peer id assigned by host via handshake)
    // and wait for the host endpoint to appear before sending the handshake request.
    if (operation->network.is_valid() && operation->network->get_local_peer().is_null()) {
        Ref<PlayFabPartyPeer> local_peer;
        local_peer.instantiate();
        local_peer->set_network(operation->network);
        local_peer->set_unique_id(0);
        local_peer->set_connection_status(MultiplayerPeer::CONNECTION_CONNECTING);
        operation->network->m_local_peer = local_peer;
        operation->network->set_state_value(NETWORK_STATE_CONNECTING);
    }

    HRESULT hr = _start_handshake_step(operation);
    if (FAILED(hr)) {
        _fail_join(operation, operation->dispatch_error.is_valid() ? operation->dispatch_error :
                PlayFabResult::error_result(hr, PARTY_PEER_NOT_CONNECTED, "Failed to issue handshake."));
    }
}

void PlayFabParty::_process_endpoint_created(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartyEndpointCreatedStateChange *>(p_change);
    Ref<PlayFabPartyNetwork> network = _find_network_by_native(change->network);
    if (!network.is_valid()) {
        return;
    }
    Ref<PlayFabPartyPeer> peer = network->get_local_peer();
    if (!peer.is_valid()) {
        return;
    }
    if (change->endpoint == nullptr) {
        return;
    }
    // Skip our own local endpoint.
    Party::PartyLocalEndpoint *local = network->get_native_local_endpoint();
    if (local != nullptr && change->endpoint == static_cast<Party::PartyEndpoint *>(local)) {
        return;
    }

    // Client side: when a new remote endpoint becomes visible, send the
    // handshake request to it only if it is the host. The host marks its
    // endpoint with an immutable PF_ENDPOINT_ROLE_KEY shared property at
    // CreateEndpoint, so we can identify it deterministically instead of
    // spraying every remote and relying on "only the host replies." Client
    // endpoints (no marker) are skipped. endpoint_is_handshake_target falls
    // back to contacting an endpoint whose role cannot be read so a transient
    // read failure can't strand the join; the host still only answers when it
    // is the host (is_host_network guard below).
    if (!network->is_host_network()) {
        bool is_target = false;
#ifdef GODOT_PLAYFAB_TEST_HOOKS
        if (m_test_native) {
            is_target = true;
        } else
#endif
        {
            is_target = endpoint_is_handshake_target(change->endpoint);
        }
        if (is_target) {
            PendingOperation *op = _find_handshake_pending(network);
            if (op != nullptr) {
                HRESULT hr = _send_handshake_request_to(op, change->endpoint);
                if (FAILED(hr)) {
                    _fail_join(op, op->dispatch_error.is_valid() ? op->dispatch_error :
                            PlayFabResult::error_result(hr, PARTY_PEER_NOT_CONNECTED, "Failed to issue handshake."));
                }
            }
        }
    }
}

void PlayFabParty::_process_endpoint_destroyed(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartyEndpointDestroyedStateChange *>(p_change);
    Ref<PlayFabPartyNetwork> network = _find_network_by_native(change->network);
    if (!network.is_valid()) {
        return;
    }
    Ref<PlayFabPartyPeer> peer = network->get_local_peer();
    if (!peer.is_valid()) {
        return;
    }
    int32_t peer_id = peer->find_peer_by_endpoint(change->endpoint);
    if (peer_id != 0) {
        peer->unregister_peer(peer_id);
        _emit_network_state(network, NETWORK_CHANGE_PEER_LEFT, peer_id, Ref<PlayFabResult>(), "endpoint destroyed");
    }
}

void PlayFabParty::_process_endpoint_message_received(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartyEndpointMessageReceivedStateChange *>(p_change);
    Ref<PlayFabPartyNetwork> network = _find_network_by_native(change->network);
    if (!network.is_valid()) {
        return;
    }
    Ref<PlayFabPartyPeer> peer = network->get_local_peer();
    if (!peer.is_valid()) {
        return;
    }
    if (change->messageBuffer == nullptr || change->messageSize == 0) {
        return;
    }
    const uint8_t *buffer = static_cast<const uint8_t *>(change->messageBuffer);
    const uint32_t size = change->messageSize;
    const uint8_t kind = buffer[0];

    if (kind == PACKET_KIND_HANDSHAKE_REQUEST) {
        if (network->is_host_network()) {
            uint32_t nonce = 0;
            String entity_id;
            String entity_type;
            if (!parse_handshake_request(buffer, size, &nonce, &entity_id, &entity_type)) {
                return;
            }
            Dictionary payload_entity_key;
            payload_entity_key["id"] = entity_id;
            payload_entity_key["type"] = entity_type;

            Dictionary endpoint_entity_key;
            if (!_read_handshake_endpoint_entity_key(change->senderEndpoint, &endpoint_entity_key)) {
                Ref<PlayFabResult> error = PlayFabResult::error_result(
                        E_FAIL,
                        PARTY_HANDSHAKE_ENDPOINT_ENTITY_UNAVAILABLE,
                        "Sender endpoint entity is unavailable.");
                _emit_network_state(network, NETWORK_CHANGE_ERROR, 0, error, "Sender endpoint entity is unavailable.");
                return;
            }
            if (!dictionary_entity_key_equals(payload_entity_key, endpoint_entity_key)) {
                Ref<PlayFabResult> error = PlayFabResult::error_result(
                        E_INVALIDARG,
                        PARTY_HANDSHAKE_ENTITY_MISMATCH,
                        "Handshake entity does not match the sender endpoint.");
                _emit_network_state(network, NETWORK_CHANGE_ERROR, 0, error, "Handshake entity does not match the sender endpoint.");
                return;
            }

            int32_t assigned_id = peer->find_peer_by_entity_key(endpoint_entity_key);
            bool newly_joined = false;
            if (assigned_id == 0) {
                assigned_id = peer->allocate_peer_id();
                newly_joined = true;
            }
            // Echo the client's nonce so it can match the reply to its request
            // and reject replays with a different nonce.
            Ref<PlayFabResult> error = _send_handshake_assignment(peer.ptr(), change->senderEndpoint, nonce, assigned_id);
            if (error.is_valid()) {
                _emit_network_state(network, NETWORK_CHANGE_ERROR, assigned_id, error, "Handshake reply failed.");
                return;
            }
            if (newly_joined) {
                peer->register_peer(assigned_id, change->senderEndpoint, endpoint_entity_key);
                _emit_network_state(network, NETWORK_CHANGE_PEER_JOINED, assigned_id, Ref<PlayFabResult>(), "handshake");
            } else {
                peer->update_peer_endpoint(assigned_id, change->senderEndpoint);
            }
        }
        return;
    }

    if (kind == PACKET_KIND_HANDSHAKE_REPLY) {
        if (!network->is_host_network()) {
            uint32_t nonce = 0;
            int32_t assigned_id = 0;
            if (!parse_handshake_reply(buffer, size, &nonce, &assigned_id)) {
                return;
            }
            PendingOperation *operation = _find_handshake_pending(network);
            if (operation != nullptr) {
                // Reject replies whose nonce does not match the pending request.
                if (nonce != operation->handshake_nonce) {
                    return;
                }
                _resolve_handshake_assignment(peer.ptr(), change->senderEndpoint, assigned_id, operation);
                return;
            }
            // A reply without its live operation must never resurrect a
            // cancelled/rolling-back join.
        }
        return;
    }

    // Gameplay envelope.
    int32_t source_peer = 0;
    int32_t channel = 0;
    MultiplayerPeer::TransferMode transfer_mode = MultiplayerPeer::TRANSFER_MODE_RELIABLE;
    PackedByteArray payload;
    if (!unwrap_gameplay_payload(buffer, size, &source_peer, &channel, &transfer_mode, &payload)) {
        return;
    }
    peer->enqueue_inbound(source_peer, channel, transfer_mode, payload);
}

void PlayFabParty::_process_network_descriptor_changed(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartyNetworkDescriptorChangedStateChange *>(p_change);
    Ref<PlayFabPartyNetwork> network = _find_network_by_native(change->network);
    if (!network.is_valid()) {
        return;
    }
    const String descriptor = _capture_finalized_descriptor(change->network);
    if (!descriptor.is_empty()) {
        network->set_descriptor(descriptor);
        const String network_id = _capture_network_identifier(change->network);
        if (!network_id.is_empty()) {
            network->set_network_id(network_id);
        }
        _emit_network_state(network, NETWORK_CHANGE_DESCRIPTOR_UPDATED, 0, Ref<PlayFabResult>(), "descriptor updated");
    }
}

void PlayFabParty::_process_leave_network_completed(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartyLeaveNetworkCompletedStateChange *>(p_change);
    PendingOperation *operation = static_cast<PendingOperation *>(change->asyncIdentifier);
    if (operation != nullptr &&
            std::find(m_pending_operations.begin(), m_pending_operations.end(), operation) == m_pending_operations.end()) {
        WARN_PRINT("PlayFab.party ignored LeaveNetworkCompleted for an operation it no longer owns.");
        return;
    }
    ERR_FAIL_COND_MSG(operation != nullptr && operation->kind != PENDING_LEAVE_NETWORK,
            "PlayFab.party received LeaveNetworkCompleted for a different pending operation kind.");
    Ref<PlayFabResult> result = _party_leave_network_completed_result(change->result, change->errorDetail);
    Ref<PlayFabPartyNetwork> network;
    if (operation != nullptr) {
        operation->sdk_pending = false;
        network = operation->network;
    }
    if (!network.is_valid()) {
        network = _find_network_by_native(change->network);
    }
    if (network.is_valid() && result->is_ok()) {
        _detach_network(network);
        network->set_state_value(NETWORK_STATE_DISCONNECTED);
        _emit_network_state(network, NETWORK_CHANGE_STATE, 0, result, "disconnected");
        while (!m_shutting_down) {
            PendingOperation *handshake_op = _find_pending(PENDING_JOIN_HANDSHAKE, change->network);
            if (handshake_op == nullptr) {
                break;
            }
            _fail_join(handshake_op, PlayFabResult::error_result(E_ABORT, PARTY_RESOURCE_NOT_READY, "Network left during handshake."));
        }
    }
    if (operation == nullptr || m_shutting_down) {
        return;
    }
    if (operation->failure.is_valid()) {
        if (network.is_null() || network->get_native_handle() == nullptr) {
            _complete_pending(operation, operation->failure);
        } else {
            // A failed leave does not release native ownership. Destruction or
            // scoped shutdown must fence it before we settle the original error.
            emit_signal("party_error", result);
        }
        return;
    }
    _complete_pending(operation, result);
}

void PlayFabParty::_process_network_destroyed(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartyNetworkDestroyedStateChange *>(p_change);
    Ref<PlayFabPartyNetwork> network = _find_network_by_native(change->network);
    if (!network.is_valid()) {
        return;
    }
    Ref<PlayFabResult> result;
    if (change->reason != Party::PartyDestroyedReason::Requested) {
        result = _party_error_result(change->errorDetail, PARTY_RESOURCE_NOT_READY, "PartyNetworkDestroyed");
    }
    network->m_destroyed_result = result;
    _detach_network(network);
    network->set_state_value(NETWORK_STATE_DISCONNECTED);
    std::vector<PendingOperation *> operations = m_pending_operations;
    for (PendingOperation *operation : operations) {
        if (operation->native_network == change->network && operation->failure.is_null() &&
                operation->kind != PENDING_LEAVE_NETWORK) {
            operation->failure = result.is_valid() ? result :
                    PlayFabResult::error_result(E_FAIL, PARTY_RESOURCE_NOT_READY, "Network destroyed during join.");
        }
    }
    _emit_network_state(network, NETWORK_CHANGE_DESTROYED, 0, result, "network destroyed");
    for (PendingOperation *operation : operations) {
        if (m_shutting_down) {
            return;
        }
        if (operation->native_network == change->network && !operation->sdk_pending) {
            _complete_pending(operation, operation->failure.is_valid() ? operation->failure : PlayFabResult::ok_result());
        }
    }
}

void PlayFabParty::_process_create_chat_control_completed(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartyCreateChatControlCompletedStateChange *>(p_change);
    PendingOperation *operation = static_cast<PendingOperation *>(change->asyncIdentifier);
    if (operation == nullptr) {
        return;
    }
    if (change->result != Party::PartyStateChangeResult::Succeeded) {
        Ref<PlayFabResult> result = _party_state_change_error_result(change->result, change->errorDetail, PARTY_CHAT_CONTROL_CREATE_FAILED, "PartyCreateChatControl");
        _complete_pending(operation, result);
        return;
    }

    // Phase C: chat-control creation is decoupled from network join. This
    // completion is the terminal step of an explicit
    // create_local_chat_control_async() call, so there is no network to connect
    // here. Track the control on the meshed chat surface, cache it per local
    // user (later network joins connect it via ConnectChatControl), bind its
    // audio devices, and resolve the awaiter with the wrapper.
    operation->native_chat_control = change->localChatControl;

    Ref<PlayFabPartyChatControl> wrapper;
    wrapper.instantiate();
    wrapper->attach(this, change->localChatControl, true);
    bool voice_enabled = operation->config.is_valid() ? operation->config->is_voice_chat_enabled() : true;
    bool text_enabled = operation->config.is_valid() ? operation->config->is_text_chat_enabled() : true;
    bool transcription_enabled = operation->config.is_valid() ? operation->config->is_transcription_enabled() : false;
    Dictionary local_entity_key = entity_key_for_chat_control(change->localChatControl);
    String local_entity_id = local_entity_key.get("id", String());
    wrapper->set_snapshot(local_entity_id, operation->user, voice_enabled, text_enabled, transcription_enabled, true);
    if (m_chat.is_valid()) {
        m_chat->track(wrapper);
    }
    // Cache this control against the local user so subsequent network joins
    // reuse it (ConnectChatControl) instead of creating a second one.
    if (operation->user.is_valid() && operation->user->get_entity_handle() != nullptr) {
        m_local_chat_controls[operation->user->get_entity_handle()] = wrapper;
    }
    // Bind capture/render audio devices on the freshly created local chat
    // control. A new chat control has no audio device selected
    // (PartyAudioDeviceSelectionType::None), so without this voice never flows
    // even when voice chat and permissions are enabled.
    //
    // Bind unconditionally — matches the canonical PlayFab Party sample
    // (BumbleRumble), which always wires default input/output on the local
    // chat control regardless of whether voice is actually used. If voice is
    // denied later (no SendAudio/ReceiveAudio permission, no mic device, etc.),
    // the device just sits unused; binding it costs nothing and removes a silent
    // failure mode where voice was implicitly disabled.
    _configure_chat_audio_devices(wrapper, change->localChatControl, operation->config, operation->audio_platform_user_id);
    // Apply the config's language / transcription / translation intent. Without
    // this the enable_transcription and enable_translation flags are inert:
    // Party never generates transcriptions or translations unless
    // SetTranscriptionOptions()/SetTextChatOptions() are called explicitly.
    _configure_chat_language_options(change->localChatControl, operation->config);

    _complete_pending(operation, PlayFabResult::ok_result(wrapper));
}

void PlayFabParty::_configure_chat_language_options(Party::PartyLocalChatControl *p_chat_control, const Ref<PlayFabPartyConfig> &p_config) {
    if (p_chat_control == nullptr) {
        return;
    }

    // Language. Empty => leave the Party default (the platform's language),
    // which is what GetLanguage() reports back.
    const String language = p_config.is_valid() ? p_config->get_language() : String();
    if (!language.is_empty()) {
        const CharString language_utf8 = language.utf8();
        const PartyError err = p_chat_control->SetLanguage(language_utf8.get_data(), nullptr);
        if (PARTY_FAILED(err)) {
            Ref<PlayFabResult> result = _party_error_result(err, PARTY_CHAT_CONTROL_CREATE_FAILED, "PartyLocalChatControl::SetLanguage");
            WARN_PRINT(vformat("PlayFab.party: SetLanguage(\"%s\") failed; the chat control keeps its default language. %s",
                    language, result.is_valid() ? result->get_message() : String()));
        }
    }

    const bool transcription = p_config.is_valid() && p_config->is_transcription_enabled();
    const bool translation = p_config.is_valid() && p_config->is_translation_enabled();

    // Voice transcription. Transcribe every chat control whose language matches
    // and doesn't match the local one, so the title receives captions for all
    // participants, plus the local user's own speech.
    Party::PartyVoiceChatTranscriptionOptions transcription_options = Party::PartyVoiceChatTranscriptionOptions::None;
    if (transcription) {
        transcription_options = Party::PartyVoiceChatTranscriptionOptions::TranscribeSelf |
                Party::PartyVoiceChatTranscriptionOptions::TranscribeOtherChatControlsWithMatchingLanguages |
                Party::PartyVoiceChatTranscriptionOptions::TranscribeOtherChatControlsWithNonMatchingLanguages;
        if (translation) {
            transcription_options = transcription_options |
                    Party::PartyVoiceChatTranscriptionOptions::TranslateToLocalLanguage;
        }
    }
    if (transcription_options != Party::PartyVoiceChatTranscriptionOptions::None) {
        const PartyError err = p_chat_control->SetTranscriptionOptions(transcription_options, nullptr);
        if (PARTY_FAILED(err)) {
            Ref<PlayFabResult> result = _party_error_result(err, PARTY_CHAT_CONTROL_CREATE_FAILED, "PartyLocalChatControl::SetTranscriptionOptions");
            WARN_PRINT(vformat("PlayFab.party: SetTranscriptionOptions failed; voice transcription stays disabled. %s",
                    result.is_valid() ? result->get_message() : String()));
        }
    }

    // Text chat translation is receiver-side: it asks Party to translate
    // incoming chat text into this control's language.
    if (translation) {
        const PartyError err = p_chat_control->SetTextChatOptions(
                Party::PartyTextChatOptions::TranslateToLocalLanguage, nullptr);
        if (PARTY_FAILED(err)) {
            Ref<PlayFabResult> result = _party_error_result(err, PARTY_CHAT_CONTROL_CREATE_FAILED, "PartyLocalChatControl::SetTextChatOptions");
            WARN_PRINT(vformat("PlayFab.party: SetTextChatOptions failed; incoming text chat will not be translated. %s",
                    result.is_valid() ? result->get_message() : String()));
        }
    }
}

void PlayFabParty::_process_connect_chat_control_completed(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartyConnectChatControlCompletedStateChange *>(p_change);
    PendingOperation *operation = static_cast<PendingOperation *>(change->asyncIdentifier);
    if (operation == nullptr) {
        return;
    }
    operation->sdk_pending = false;
    if (_abort_join_op_if_network_dead(operation)) {
        return;
    }
    if (change->result != Party::PartyStateChangeResult::Succeeded) {
        Ref<PlayFabResult> result = _party_state_change_error_result(change->result, change->errorDetail, PARTY_CHAT_CONTROL_CREATE_FAILED, "PartyNetwork::ConnectChatControl");
        _fail_join(operation, result);
        return;
    }

    HRESULT hr = _start_create_endpoint_step(operation);
    if (FAILED(hr)) {
        _fail_join(operation, operation->dispatch_error.is_valid() ? operation->dispatch_error :
                PlayFabResult::error_result(hr, PARTY_TRANSPORT_CREATE_FAILED, "Failed to dispatch CreateEndpoint after chat control connection."));
    }
}

void PlayFabParty::_process_destroy_chat_control_completed(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartyDestroyChatControlCompletedStateChange *>(p_change);

    if (change->result == Party::PartyStateChangeResult::Succeeded) {
        _cleanup_destroyed_chat_control(change->localChatControl);
    }

    PendingOperation *operation = static_cast<PendingOperation *>(change->asyncIdentifier);
    if (operation == nullptr ||
            std::find(m_pending_operations.begin(), m_pending_operations.end(), operation) ==
                    m_pending_operations.end()) {
        return;
    }

    ERR_FAIL_COND_MSG(operation->kind != PENDING_DESTROY_CHAT_CONTROL,
            "PlayFab.party received DestroyChatControlCompleted for a different pending operation kind.");

    operation->sdk_pending = false;
    Ref<PlayFabResult> result =
            change->result == Party::PartyStateChangeResult::Succeeded
            ? PlayFabResult::ok_result()
            : _party_state_change_error_result(
                    change->result, change->errorDetail,
                    PARTY_RESOURCE_NOT_READY, "PartyLocalDevice::DestroyChatControl");
    _complete_pending(operation, result);
}

void PlayFabParty::_configure_chat_audio_devices(const Ref<PlayFabPartyChatControl> &p_chat_control_wrapper, Party::PartyLocalChatControl *p_chat_control, const Ref<PlayFabPartyConfig> &p_config, const String &p_platform_user_id) {
    if (p_chat_control == nullptr) {
        return;
    }

    ChatAudioSelection selection;
    String error;
    if (!chat_audio_selection(p_config, p_platform_user_id, selection, error)) {
        ERR_PRINT(error);
        return;
    }

    PartyString input_ctx = nullptr;
    if (!selection.input_context.is_empty() && p_chat_control_wrapper.is_valid()) {
        p_chat_control_wrapper->m_audio_input_device_id = selection.input_context.utf8();
        input_ctx = p_chat_control_wrapper->m_audio_input_device_id.get_data();
    }
    PartyError input_err = p_chat_control->SetAudioInput(selection.input_type, input_ctx, nullptr);
    if (PARTY_FAILED(input_err)) {
        Ref<PlayFabResult> result = _party_error_result(input_err, PARTY_CHAT_CONTROL_CREATE_FAILED, "PartyLocalChatControl::SetAudioInput");
        WARN_PRINT(vformat("PlayFab.party: SetAudioInput failed; voice capture is disabled. %s",
                result.is_valid() ? result->get_message() : String("PartyLocalChatControl::SetAudioInput failed.")));
    }

    // Render device (speaker/headset). Same selection rules as the capture
    // device above.
    PartyString output_ctx = nullptr;
    if (!selection.output_context.is_empty() && p_chat_control_wrapper.is_valid()) {
        p_chat_control_wrapper->m_audio_output_device_id = selection.output_context.utf8();
        output_ctx = p_chat_control_wrapper->m_audio_output_device_id.get_data();
    }
    PartyError output_err = p_chat_control->SetAudioOutput(selection.output_type, output_ctx, nullptr);
    if (PARTY_FAILED(output_err)) {
        Ref<PlayFabResult> result = _party_error_result(output_err, PARTY_CHAT_CONTROL_CREATE_FAILED, "PartyLocalChatControl::SetAudioOutput");
        WARN_PRINT(vformat("PlayFab.party: SetAudioOutput failed; voice playback is disabled. %s",
                result.is_valid() ? result->get_message() : String("PartyLocalChatControl::SetAudioOutput failed.")));
    }
}

void PlayFabParty::_process_set_chat_audio_input_completed(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartySetChatAudioInputCompletedStateChange *>(p_change);
    if (change->result == Party::PartyStateChangeResult::Succeeded) {
        // The async SetAudioInput dispatch succeeded; whether the device
        // actually came up is reported by LocalChatAudioInputChanged.
        return;
    }
    // Audio binding is best-effort: voice degrades but the network and text
    // chat keep working, so surface a warning instead of failing the join.
    Ref<PlayFabResult> result = _party_state_change_error_result(change->result, change->errorDetail, PARTY_CHAT_CONTROL_CREATE_FAILED, "PartyLocalChatControl::SetAudioInput");
    WARN_PRINT(vformat("PlayFab.party: configuring the voice capture device failed; voice capture is disabled. %s",
            result.is_valid() ? result->get_message() : String("SetAudioInput completion failed.")));
}

void PlayFabParty::_process_set_chat_audio_output_completed(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartySetChatAudioOutputCompletedStateChange *>(p_change);
    if (change->result == Party::PartyStateChangeResult::Succeeded) {
        // The async SetAudioOutput dispatch succeeded; whether the device
        // actually came up is reported by LocalChatAudioOutputChanged.
        return;
    }
    Ref<PlayFabResult> result = _party_state_change_error_result(change->result, change->errorDetail, PARTY_CHAT_CONTROL_CREATE_FAILED, "PartyLocalChatControl::SetAudioOutput");
    WARN_PRINT(vformat("PlayFab.party: configuring the voice playback device failed; voice playback is disabled. %s",
            result.is_valid() ? result->get_message() : String("SetAudioOutput completion failed.")));
}

void PlayFabParty::_process_set_language_completed(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartySetLanguageCompletedStateChange *>(p_change);
    _complete_chat_control_operation(change->asyncIdentifier, static_cast<int64_t>(change->result), change->errorDetail,
            PARTY_CHAT_CONTROL_CREATE_FAILED, "PartyLocalChatControl::SetLanguage");
}

void PlayFabParty::_process_set_transcription_options_completed(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartySetTranscriptionOptionsCompletedStateChange *>(p_change);
    _complete_chat_control_operation(change->asyncIdentifier, static_cast<int64_t>(change->result), change->errorDetail,
            PARTY_CHAT_CONTROL_CREATE_FAILED, "PartyLocalChatControl::SetTranscriptionOptions");
}

void PlayFabParty::_process_set_text_chat_options_completed(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartySetTextChatOptionsCompletedStateChange *>(p_change);
    _complete_chat_control_operation(change->asyncIdentifier, static_cast<int64_t>(change->result), change->errorDetail,
            PARTY_CHAT_CONTROL_CREATE_FAILED, "PartyLocalChatControl::SetTextChatOptions");
}

void PlayFabParty::_process_set_chat_audio_encoder_bitrate_completed(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartySetChatAudioEncoderBitrateCompletedStateChange *>(p_change);
    _complete_chat_control_operation(change->asyncIdentifier, static_cast<int64_t>(change->result), change->errorDetail,
            PARTY_CHAT_CONTROL_CREATE_FAILED, "PartyLocalChatControl::SetAudioEncoderBitrate");
}

void PlayFabParty::_process_populate_text_to_speech_profiles_completed(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartyPopulateAvailableTextToSpeechProfilesCompletedStateChange *>(p_change);
    // Snapshot the profiles now: the SDK owns the PartyTextToSpeechProfile
    // pointers and invalidates them on the next populate call, so nothing may
    // hold them past this handler.
    if (change->result == Party::PartyStateChangeResult::Succeeded && change->localChatControl != nullptr) {
        Ref<PlayFabPartyChatControl> wrapper = _find_chat_control_wrapper(change->localChatControl);
        if (wrapper.is_valid()) {
            uint32_t count = 0;
            Party::PartyTextToSpeechProfileArray profiles = nullptr;
            Array snapshots;
            if (!PARTY_FAILED(change->localChatControl->GetAvailableTextToSpeechProfiles(&count, &profiles))) {
                for (uint32_t i = 0; i < count; ++i) {
                    Ref<PlayFabPartyTextToSpeechProfile> profile = text_to_speech_profile_snapshot(profiles[i]);
                    if (profile.is_valid()) {
                        snapshots.push_back(profile);
                    }
                }
            }
            wrapper->m_text_to_speech_profiles = snapshots;
        }
    }
    _complete_chat_control_operation(change->asyncIdentifier, static_cast<int64_t>(change->result), change->errorDetail,
            PARTY_CHAT_CONTROL_CREATE_FAILED, "PartyLocalChatControl::PopulateAvailableTextToSpeechProfiles");
}

void PlayFabParty::_process_set_text_to_speech_profile_completed(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartySetTextToSpeechProfileCompletedStateChange *>(p_change);
    _complete_chat_control_operation(change->asyncIdentifier, static_cast<int64_t>(change->result), change->errorDetail,
            PARTY_CHAT_CONTROL_CREATE_FAILED, "PartyLocalChatControl::SetTextToSpeechProfile");
}

void PlayFabParty::_process_synthesize_text_to_speech_completed(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartySynthesizeTextToSpeechCompletedStateChange *>(p_change);
    _complete_chat_control_operation(change->asyncIdentifier, static_cast<int64_t>(change->result), change->errorDetail,
            PARTY_CHAT_CONTROL_CREATE_FAILED, "PartyLocalChatControl::SynthesizeTextToSpeech");
}

void PlayFabParty::_process_local_chat_audio_input_changed(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartyLocalChatAudioInputChangedStateChange *>(p_change);
    // Cache the device state so titles can poll it via
    // PlayFabPartyChat.get_audio_input_state() and show a "no microphone" /
    // "microphone access denied" affordance instead of silently having no voice.
    Ref<PlayFabPartyChatControl> wrapper = _find_chat_control_wrapper(change->localChatControl);
    if (wrapper.is_valid()) {
        wrapper->m_audio_input_state = static_cast<int64_t>(change->state);
    }
    // SetAudioInput only signals API dispatch success. The audio subsystem
    // initializing the requested device is reported by this state change.
    // Anything other than Initialized means voice capture is degraded — log
    // loudly so the failure isn't silent (matches the BumbleRumble reference
    // sample's diagnostic handler).
    if (change->state == Party::PartyAudioInputState::Initialized) {
        return;
    }
    String state_name;
    switch (change->state) {
        case Party::PartyAudioInputState::NoInput: state_name = "NoInput"; break;
        case Party::PartyAudioInputState::Initialized: state_name = "Initialized"; break;
        case Party::PartyAudioInputState::NotFound: state_name = "NotFound"; break;
        case Party::PartyAudioInputState::UserConsentDenied: state_name = "UserConsentDenied"; break;
        case Party::PartyAudioInputState::UnsupportedFormat: state_name = "UnsupportedFormat"; break;
        case Party::PartyAudioInputState::AlreadyInUse: state_name = "AlreadyInUse"; break;
        case Party::PartyAudioInputState::UnknownError: state_name = "UnknownError"; break;
        default: state_name = String::num_int64(static_cast<int64_t>(change->state)); break;
    }
    String detail = _party_error_message(change->errorDetail);
    WARN_PRINT(vformat("PlayFab.party: local chat audio input is not active (state=%s). Voice capture will not flow. %s",
            state_name, detail.is_empty() ? String() : detail));
}

void PlayFabParty::_process_local_chat_audio_output_changed(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartyLocalChatAudioOutputChangedStateChange *>(p_change);
    Ref<PlayFabPartyChatControl> wrapper = _find_chat_control_wrapper(change->localChatControl);
    if (wrapper.is_valid()) {
        wrapper->m_audio_output_state = static_cast<int64_t>(change->state);
    }
    if (change->state == Party::PartyAudioOutputState::Initialized) {
        return;
    }
    String state_name;
    switch (change->state) {
        case Party::PartyAudioOutputState::NoOutput: state_name = "NoOutput"; break;
        case Party::PartyAudioOutputState::Initialized: state_name = "Initialized"; break;
        case Party::PartyAudioOutputState::NotFound: state_name = "NotFound"; break;
        case Party::PartyAudioOutputState::UnsupportedFormat: state_name = "UnsupportedFormat"; break;
        case Party::PartyAudioOutputState::AlreadyInUse: state_name = "AlreadyInUse"; break;
        case Party::PartyAudioOutputState::UnknownError: state_name = "UnknownError"; break;
        default: state_name = String::num_int64(static_cast<int64_t>(change->state)); break;
    }
    String detail = _party_error_message(change->errorDetail);
    WARN_PRINT(vformat("PlayFab.party: local chat audio output is not active (state=%s). Voice playback will not flow. %s",
            state_name, detail.is_empty() ? String() : detail));
}

void PlayFabParty::_process_chat_control_created(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartyChatControlCreatedStateChange *>(p_change);
    if (change->chatControl == nullptr) {
        return;
    }
    if (m_chat.is_null()) {
        return;
    }
    // Local chat controls are tracked from CreateChatControlCompleted; skip them
    // here. Post-Phase-C the local control is created (and this notification can
    // arrive) before any network connects it, so network->get_native_local_chat_control()
    // is not yet set — relying on it would mis-track our own local control as a
    // remote one, which then lands in send_text_async()'s broadcast target list
    // and the SDK rejects the send as a local-target loopback. Ask the SDK
    // directly whether the control is local instead.
    Party::PartyLocalChatControl *local_control = nullptr;
    if (!PARTY_FAILED(change->chatControl->GetLocal(&local_control)) && local_control != nullptr) {
        return;
    }
    for (const Ref<PlayFabPartyNetwork> &network : m_networks) {
        if (network.is_valid() && network->get_native_local_chat_control() == change->chatControl) {
            return;
        }
    }
    // Remote chat control. Chat is meshed by the Party SDK — every endpoint
    // sees every chat control — so we surface it on the PlayFab.party.chat
    // surface keyed by entity key, independent of the transport peer star.
    // Guard against a duplicate create for an already-tracked native handle.
    for (Ref<PlayFabPartyChatControl> existing : m_chat->get_chat_controls()) {
        if (existing.is_valid() && existing->get_native_handle() == change->chatControl) {
            return;
        }
    }
    Dictionary entity_key = entity_key_for_chat_control(change->chatControl);
    Ref<PlayFabPartyChatControl> wrapper;
    wrapper.instantiate();
    wrapper->attach(this, change->chatControl, false);
    PartyString id_str = nullptr;
    change->chatControl->GetEntityId(&id_str);
    String id = id_str != nullptr ? String::utf8(id_str) : String();
    wrapper->set_snapshot(id, Ref<PlayFabUser>(), true, true, false, false);
    m_chat->track(wrapper);
    m_chat->emit_signal("chat_control_added", entity_key, wrapper);
}

void PlayFabParty::_cleanup_destroyed_chat_control(Party::PartyChatControl *p_chat_control) {
    if (p_chat_control == nullptr) {
        return;
    }
    Ref<PlayFabPartyChatControl> wrapper = _find_chat_control_wrapper(p_chat_control);

    // If a cached local chat control was destroyed (user release / shutdown),
    // drop it from the per-user cache so it can be recreated explicitly later.
    for (auto it = m_local_chat_controls.begin(); it != m_local_chat_controls.end(); ++it) {
        if (it->second.is_valid() && it->second->get_native_handle() == p_chat_control) {
            m_local_chat_controls.erase(it);
            break;
        }
    }
    // Clear any network still pointing at the destroyed local control so its
    // get_native_local_chat_control() / get_local_chat_control() accessors do
    // not hand back a freed native handle or a detached wrapper.
    for (const Ref<PlayFabPartyNetwork> &network : m_networks) {
        if (network.is_valid() && network->m_native_local_chat_control == p_chat_control) {
            network->m_native_local_chat_control = nullptr;
            network->m_local_chat_control = Ref<PlayFabPartyChatControl>();
        }
    }
    if (wrapper.is_null()) {
        return;
    }

    Dictionary entity_key = entity_key_for_chat_control(p_chat_control);
    wrapper->detach_native();
    m_chat->untrack(wrapper);
    m_chat->emit_signal("chat_control_removed", entity_key);
    _emit_chat_state(wrapper, CHAT_CHANGE_DESTROYED, Ref<PlayFabResult>(), "chat control destroyed");
}

void PlayFabParty::_process_chat_control_destroyed(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartyChatControlDestroyedStateChange *>(p_change);
    _cleanup_destroyed_chat_control(change->chatControl);
}

void PlayFabParty::_process_chat_text_received(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartyChatTextReceivedStateChange *>(p_change);
    if (m_chat.is_null() || change->senderChatControl == nullptr) {
        return;
    }
    Ref<PlayFabPartyChatMessage> message;
    message.instantiate();
    Array targets;
    Ref<PlayFabPartyChatControl> sender_wrapper;
    for (Ref<PlayFabPartyChatControl> wrapper : m_chat->get_chat_controls()) {
        if (wrapper.is_valid() && wrapper->get_native_handle() == change->senderChatControl) {
            sender_wrapper = wrapper;
            break;
        }
    }
    String text = String::utf8(change->chatText != nullptr ? change->chatText : "");
    String language = String::utf8(change->languageCode != nullptr ? change->languageCode : "");
    String original = String::utf8(change->originalChatText != nullptr ? change->originalChatText : "");
    String translated = text;
    if (change->translationCount > 0 && change->translations != nullptr && change->translations[0].translation != nullptr) {
        translated = String::utf8(change->translations[0].translation);
    }
    // Metadata sent alongside the message arrives as one opaque data blob.
    // These bytes come from a remote peer, so decode with bytes_to_var(), which
    // never instantiates objects. Do NOT switch to bytes_to_var_with_objects():
    // that is the object-allowing variant and would make a remote peer able to
    // instantiate script objects on this client.
    Dictionary metadata;
    if (change->dataSize > 0 && change->data != nullptr) {
        PackedByteArray bytes;
        bytes.resize(static_cast<int64_t>(change->dataSize));
        memcpy(bytes.ptrw(), change->data, change->dataSize);
        const Variant decoded = UtilityFunctions::bytes_to_var(bytes);
        if (decoded.get_type() == Variant::DICTIONARY) {
            metadata = decoded;
        } else if (decoded.get_type() != Variant::NIL) {
            WARN_PRINT("PlayFab.party: ignoring chat message metadata that did not decode to a Dictionary.");
        }
    }
    Dictionary sender_entity_key = entity_key_for_chat_control(change->senderChatControl);
    message->set_values(sender_wrapper, sender_entity_key, targets, text, language, translated, false, 0, metadata,
            original, static_cast<int64_t>(change->options));
    if (sender_wrapper.is_valid()) {
        sender_wrapper->emit_signal("message_received", message);
    }
    // Surface on the meshed chat surface keyed by the sender's entity key.
    // Delivery is mesh-wide, so this fires for messages from any endpoint,
    // not just transport peers.
    m_chat->emit_signal("text_message_received", sender_entity_key, message);
}

void PlayFabParty::_process_voice_chat_transcription_received(const Party::PartyStateChange *p_change) {
    const auto *change = static_cast<const Party::PartyVoiceChatTranscriptionReceivedStateChange *>(p_change);
    if (m_chat.is_null() || change->senderChatControl == nullptr) {
        return;
    }
    Ref<PlayFabPartyChatControl> sender_wrapper;
    for (Ref<PlayFabPartyChatControl> wrapper : m_chat->get_chat_controls()) {
        if (wrapper.is_valid() && wrapper->get_native_handle() == change->senderChatControl) {
            sender_wrapper = wrapper;
            break;
        }
    }
    Ref<PlayFabPartyChatMessage> message;
    message.instantiate();
    Array targets;
    String text = String::utf8(change->transcription != nullptr ? change->transcription : "");
    String language = String::utf8(change->languageCode != nullptr ? change->languageCode : "");
    // Transcriptions carry translations only when the local control opted into
    // TRANSCRIPTION_OPTION_TRANSLATE_TO_LOCAL_LANGUAGE; otherwise translated_text
    // mirrors text.
    String translated = text;
    if (change->translationCount > 0 && change->translations != nullptr && change->translations[0].translation != nullptr) {
        translated = String::utf8(change->translations[0].translation);
    }
    Dictionary sender_entity_key = entity_key_for_chat_control(change->senderChatControl);
    message->set_values(sender_wrapper, sender_entity_key, targets, text, language, translated, true, 0, Dictionary());
    if (sender_wrapper.is_valid()) {
        sender_wrapper->emit_signal("transcription_received", message);
    }
    // Surface on the meshed chat surface keyed by the sender's entity key.
    m_chat->emit_signal("transcription_received", sender_entity_key, message);
}

// ---------------------------------------------------------------------------
// PlayFabParty (chat helpers)

Signal PlayFabParty::_send_text_via_chat_control(Party::PartyLocalChatControl *p_local_chat_control, const std::vector<Party::PartyChatControl *> &p_targets, const String &p_message, const Ref<PlayFabPartyTextMessageConfig> &p_config) {
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, PARTY_SHUTTING_DOWN,
                "PlayFab.party chat operations cannot start while PlayFab Party is shutting down.");
    }
    if (p_local_chat_control == nullptr) {
        return _make_error_signal(E_NOT_VALID_STATE, PARTY_RESOURCE_NOT_READY,
                "PlayFab.party._send_text_via_chat_control() requires a connected local chat control.");
    }
    if (p_message.is_empty()) {
        return _make_error_signal(E_INVALIDARG, PARTY_INVALID_OPTIONS,
                "PlayFab.party._send_text_via_chat_control() requires a non-empty message.");
    }
    if (p_targets.empty()) {
        return _make_ok_signal();
    }
    const CharString text_utf8 = p_message.utf8();
    // Metadata rides along as a single Party data buffer. Party delivers data
    // buffers verbatim to receivers; PlayFabPartyChatMessage.metadata on the
    // receiving side is decoded from it.
    PackedByteArray metadata_bytes;
    const Dictionary metadata = p_config.is_valid() ? p_config->get_metadata() : Dictionary();
    if (!metadata.is_empty()) {
        metadata_bytes = UtilityFunctions::var_to_bytes(metadata);
    }
    Party::PartyDataBuffer buffer = {};
    uint32_t buffer_count = 0;
    if (!metadata_bytes.is_empty()) {
        buffer.buffer = metadata_bytes.ptr();
        buffer.bufferByteCount = static_cast<uint32_t>(metadata_bytes.size());
        buffer_count = 1;
    }
    PartyError err = p_local_chat_control->SendText(
            static_cast<uint32_t>(p_targets.size()),
            const_cast<Party::PartyChatControlArray>(p_targets.data()),
            text_utf8.get_data(),
            buffer_count,
            buffer_count > 0 ? &buffer : nullptr);
    if (PARTY_FAILED(err)) {
        Ref<PlayFabResult> result = _party_error_result(err, PARTY_CHAT_PERMISSION_FAILED, "PartyLocalChatControl::SendText");
        return _make_error_signal(E_FAIL, PARTY_CHAT_PERMISSION_FAILED, result.is_valid() ? result->get_message() : String("PartyLocalChatControl::SendText failed."));
    }
    return _make_ok_signal();
}

Signal PlayFabParty::_set_chat_permissions(Party::PartyLocalChatControl *p_local_chat_control, Party::PartyChatControl *p_target, int64_t p_permissions, bool *r_succeeded) {
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, PARTY_SHUTTING_DOWN,
                "PlayFab.party chat permission operations cannot start while PlayFab Party is shutting down.");
    }
    if (r_succeeded != nullptr) {
        *r_succeeded = false;
    }
    if (p_local_chat_control == nullptr || p_target == nullptr) {
        return _make_error_signal(E_NOT_VALID_STATE, PARTY_CHAT_PERMISSION_FAILED,
                "PlayFab.party._set_chat_permissions() requires both a local chat control and a target.");
    }
    Party::PartyChatPermissionOptions native = static_cast<Party::PartyChatPermissionOptions>(_translate_chat_permissions_to_native(p_permissions));
    PartyError err = p_local_chat_control->SetPermissions(p_target, native);
    if (PARTY_FAILED(err)) {
        Ref<PlayFabResult> result = _party_error_result(err, PARTY_CHAT_PERMISSION_FAILED, "PartyLocalChatControl::SetPermissions");
        return _make_error_signal(E_FAIL, PARTY_CHAT_PERMISSION_FAILED, result.is_valid() ? result->get_message() : String("PartyLocalChatControl::SetPermissions failed."));
    }
    if (r_succeeded != nullptr) {
        *r_succeeded = true;
    }
    return _make_ok_signal();
}

Signal PlayFabParty::_set_incoming_audio_muted(Party::PartyLocalChatControl *p_local_chat_control, Party::PartyChatControl *p_target, bool p_muted, bool *r_succeeded) {
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, PARTY_SHUTTING_DOWN,
                "PlayFab.party chat mute operations cannot start while PlayFab Party is shutting down.");
    }
    if (r_succeeded != nullptr) {
        *r_succeeded = false;
    }
    if (p_local_chat_control == nullptr || p_target == nullptr) {
        return _make_error_signal(E_NOT_VALID_STATE, PARTY_CHAT_PERMISSION_FAILED,
                "PlayFab.party._set_incoming_audio_muted() requires both a local chat control and a target.");
    }
    PartyError err = p_local_chat_control->SetIncomingAudioMuted(p_target, p_muted ? PartyBool(1) : PartyBool(0));
    if (PARTY_FAILED(err)) {
        Ref<PlayFabResult> result = _party_error_result(err, PARTY_CHAT_PERMISSION_FAILED, "PartyLocalChatControl::SetIncomingAudioMuted");
        return _make_error_signal(E_FAIL, PARTY_CHAT_PERMISSION_FAILED, result.is_valid() ? result->get_message() : String("PartyLocalChatControl::SetIncomingAudioMuted failed."));
    }
    if (r_succeeded != nullptr) {
        *r_succeeded = true;
    }
    return _make_ok_signal();
}

Signal PlayFabParty::_set_incoming_text_muted(Party::PartyLocalChatControl *p_local_chat_control, Party::PartyChatControl *p_target, bool p_muted, bool *r_succeeded) {
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, PARTY_SHUTTING_DOWN,
                "PlayFab.party chat mute operations cannot start while PlayFab Party is shutting down.");
    }
    if (r_succeeded != nullptr) {
        *r_succeeded = false;
    }
    if (p_local_chat_control == nullptr || p_target == nullptr) {
        return _make_error_signal(E_NOT_VALID_STATE, PARTY_CHAT_PERMISSION_FAILED,
                "PlayFab.party._set_incoming_text_muted() requires both a local chat control and a target.");
    }
    PartyError err = p_local_chat_control->SetIncomingTextMuted(p_target, p_muted ? PartyBool(1) : PartyBool(0));
    if (PARTY_FAILED(err)) {
        Ref<PlayFabResult> result = _party_error_result(err, PARTY_CHAT_PERMISSION_FAILED, "PartyLocalChatControl::SetIncomingTextMuted");
        return _make_error_signal(E_FAIL, PARTY_CHAT_PERMISSION_FAILED, result.is_valid() ? result->get_message() : String("PartyLocalChatControl::SetIncomingTextMuted failed."));
    }
    if (r_succeeded != nullptr) {
        *r_succeeded = true;
    }
    return _make_ok_signal();
}

Signal PlayFabParty::_set_audio_input_muted(Party::PartyLocalChatControl *p_local_chat_control, bool p_muted) {
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, PARTY_SHUTTING_DOWN,
                "PlayFab.party chat mute operations cannot start while PlayFab Party is shutting down.");
    }
    if (p_local_chat_control == nullptr) {
        return _make_error_signal(E_NOT_VALID_STATE, PARTY_CHAT_PERMISSION_FAILED,
                "PlayFab.party._set_audio_input_muted() requires a local chat control.");
    }
    PartyError err = p_local_chat_control->SetAudioInputMuted(p_muted ? PartyBool(1) : PartyBool(0));
    if (PARTY_FAILED(err)) {
        Ref<PlayFabResult> result = _party_error_result(err, PARTY_CHAT_PERMISSION_FAILED, "PartyLocalChatControl::SetAudioInputMuted");
        return _make_error_signal(E_FAIL, PARTY_CHAT_PERMISSION_FAILED, result.is_valid() ? result->get_message() : String("PartyLocalChatControl::SetAudioInputMuted failed."));
    }
    return _make_ok_signal();
}

Signal PlayFabParty::_set_audio_render_volume(Party::PartyLocalChatControl *p_local_chat_control, Party::PartyChatControl *p_target, double p_volume) {
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, PARTY_SHUTTING_DOWN,
                "PlayFab.party chat volume operations cannot start while PlayFab Party is shutting down.");
    }
    if (p_local_chat_control == nullptr || p_target == nullptr) {
        return _make_error_signal(E_NOT_VALID_STATE, PARTY_CHAT_PERMISSION_FAILED,
                "PlayFab.party._set_audio_render_volume() requires both a local chat control and a target.");
    }
    PartyError err = p_local_chat_control->SetAudioRenderVolume(p_target, static_cast<float>(p_volume));
    if (PARTY_FAILED(err)) {
        Ref<PlayFabResult> result = _party_error_result(err, PARTY_CHAT_PERMISSION_FAILED, "PartyLocalChatControl::SetAudioRenderVolume");
        return _make_error_signal(E_FAIL, PARTY_CHAT_PERMISSION_FAILED, result.is_valid() ? result->get_message() : String("PartyLocalChatControl::SetAudioRenderVolume failed."));
    }
    return _make_ok_signal();
}

// Shared plumbing for the async PartyLocalChatControl setters (language,
// transcription options, text chat options, encoder bitrate, TTS). They all
// follow the same shape: create a pending op, hand its pointer to the SDK as the
// async identifier, and let the matching *CompletedStateChange resolve it.
Signal PlayFabParty::_dispatch_chat_control_operation(
        Party::PartyLocalChatControl *p_chat_control,
        int32_t p_kind,
        const String &p_error_code,
        const String &p_action,
        const std::function<uint32_t(void *)> &p_invoke) {
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, PARTY_SHUTTING_DOWN,
                vformat("%s cannot start while PlayFab Party is shutting down.", p_action));
    }
    if (p_chat_control == nullptr) {
        return _make_error_signal(E_NOT_VALID_STATE, PARTY_RESOURCE_NOT_READY,
                vformat("%s requires a local chat control.", p_action));
    }
    PendingOperation *operation = _create_pending(p_kind);
    operation->native_chat_control = p_chat_control;
    const PartyError err = static_cast<PartyError>(p_invoke(operation));
    if (PARTY_FAILED(err)) {
        Ref<PlayFabResult> result = _party_error_result(err, p_error_code, p_action);
        _complete_pending(operation, result);
        return _make_error_signal(E_FAIL, p_error_code,
                result.is_valid() ? result->get_message() : vformat("%s failed.", p_action));
    }
    return operation->pending_signal->get_completed_signal();
}

void PlayFabParty::_complete_chat_control_operation(
        void *p_async_identifier,
        int64_t p_state_change_result,
        uint32_t p_error_detail,
        const String &p_error_code,
        const String &p_action) {
    PendingOperation *operation = static_cast<PendingOperation *>(p_async_identifier);
    if (operation == nullptr) {
        return;
    }
    const auto result = static_cast<Party::PartyStateChangeResult>(p_state_change_result);
    if (result != Party::PartyStateChangeResult::Succeeded) {
        _complete_pending(operation, _party_state_change_error_result(result, p_error_detail, p_error_code, p_action));
        return;
    }
    _complete_pending(operation, PlayFabResult::ok_result());
}

Ref<PlayFabPartyChatControl> PlayFabParty::_find_chat_control_wrapper(Party::PartyChatControl *p_native) const {
    if (p_native == nullptr || m_chat.is_null()) {
        return Ref<PlayFabPartyChatControl>();
    }
    const Array controls = m_chat->get_chat_controls();
    for (int i = 0; i < controls.size(); ++i) {
        Ref<PlayFabPartyChatControl> control = controls[i];
        if (control.is_valid() && control->get_native_handle() == p_native) {
            return control;
        }
    }
    return Ref<PlayFabPartyChatControl>();
}

Party::PartyLocalChatControl *PlayFabParty::_resolve_local_native_chat_control(const Ref<PlayFabUser> &p_user) const {
    // Since local chat controls can outlive (and predate) any network, prefer the
    // service-level registry and only fall back to the per-network handles.
    if (p_user.is_valid()) {
        auto it = m_local_chat_controls.find(p_user->get_entity_handle());
        if (it != m_local_chat_controls.end() && it->second.is_valid() && it->second->get_native_handle() != nullptr) {
            return static_cast<Party::PartyLocalChatControl *>(it->second->get_native_handle());
        }
    } else {
        for (const auto &entry : m_local_chat_controls) {
            if (entry.second.is_valid() && entry.second->get_native_handle() != nullptr) {
                return static_cast<Party::PartyLocalChatControl *>(entry.second->get_native_handle());
            }
        }
    }
    for (size_t i = 0; i < m_networks.size(); ++i) {
        const Ref<PlayFabPartyNetwork> &network = m_networks[i];
        if (network.is_null() || network->get_native_local_chat_control() == nullptr) {
            continue;
        }
        if (p_user.is_null() || network->get_local_user() == p_user) {
            return network->get_native_local_chat_control();
        }
    }
    return nullptr;
}

Signal PlayFabParty::_destroy_chat_control(const Ref<PlayFabPartyChatControl> &p_chat_control) {
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, PARTY_SHUTTING_DOWN,
                "PlayFab.party chat control destruction cannot start while PlayFab Party is shutting down.");
    }
    if (!p_chat_control.is_valid() || p_chat_control->get_native_handle() == nullptr || !p_chat_control->is_local()) {
        return _make_ok_signal();
    }
    Party::PartyLocalDevice *local_device = nullptr;
    PartyError err = Party::PartyManager::GetSingleton().GetLocalDevice(&local_device);
    if (PARTY_FAILED(err) || local_device == nullptr) {
        return _make_error_signal(E_FAIL, PARTY_RESOURCE_NOT_READY, "PartyManager::GetLocalDevice failed.");
    }
    Party::PartyLocalChatControl *local_chat = static_cast<Party::PartyLocalChatControl *>(p_chat_control->get_native_handle());
    PendingOperation *operation = _create_pending(PENDING_DESTROY_CHAT_CONTROL);
    operation->native_chat_control = local_chat;
    err = local_device->DestroyChatControl(local_chat, operation);
    if (PARTY_FAILED(err)) {
        Ref<PlayFabResult> result = _party_error_result(err, PARTY_RESOURCE_NOT_READY, "PartyLocalDevice::DestroyChatControl");
        _complete_pending(operation, result);
        return _make_error_signal(E_FAIL, PARTY_RESOURCE_NOT_READY, result.is_valid() ? result->get_message() : String("PartyLocalDevice::DestroyChatControl failed."));
    }
    operation->sdk_pending = true;
    return operation->pending_signal->get_completed_signal();
}

Signal PlayFabParty::_create_local_chat_control(const Ref<PlayFabUser> &p_user, const Ref<PlayFabPartyConfig> &p_config) {
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, PARTY_SHUTTING_DOWN,
                "PlayFab.party chat control creation cannot start while PlayFab Party is shutting down.");
    }
    Ref<PlayFabPartyConfig> config = chat_config_snapshot(p_config);
    Party::PartyAudioDeviceSelectionType default_selection;
    if (!chat_audio_default_selection(config, default_selection)) {
        return _make_error_signal(E_INVALIDARG, PARTY_INVALID_OPTIONS,
                "PlayFabPartyConfig.audio_device_default_mode must be AUDIO_DEVICE_DEFAULT_AUTO, AUDIO_DEVICE_DEFAULT_SYSTEM, or AUDIO_DEVICE_DEFAULT_PLATFORM_USER.");
    }
    Ref<PlayFabResult> validation = _validate_user(p_user);
    if (validation.is_valid() && !validation->is_ok()) {
        Ref<PlayFabPendingSignal> pending_signal = _make_pending_signal();
        pending_signal->complete_deferred(validation);
        return pending_signal->get_completed_signal();
    }

    HRESULT hr = _ensure_initialized();
    if (FAILED(hr)) {
        return _make_error_signal(hr, PARTY_NOT_INITIALIZED,
                "PlayFab.party requires initialization before creating a chat control.");
    }

    String error_text;
    Party::PartyLocalUser *local_user = _get_or_create_local_user(p_user, &error_text);
    if (local_user == nullptr) {
        return _make_error_signal(E_FAIL, PARTY_INVALID_USER,
                String("Failed to create Party local user: ") + error_text);
    }

    // Idempotent: a local user keeps a single chat control reused across
    // networks, so a second create resolves with the existing control instead
    // of creating a duplicate.
    if (p_user->get_entity_handle() != nullptr) {
        auto it = m_local_chat_controls.find(p_user->get_entity_handle());
        if (it != m_local_chat_controls.end() && it->second.is_valid() && it->second->get_native_handle() != nullptr) {
            return _make_ok_signal(it->second);
        }
    }

    String audio_platform_user_id;
    if (chat_audio_needs_platform_user(config, default_selection)) {
        XUserLocalId local_id = {};
        local_id.value = p_user->get_local_id();
        if (local_id.value == 0) {
            return _make_error_signal(E_INVALIDARG, PARTY_CHAT_CONTROL_CREATE_FAILED,
                    "Platform-user-default Party audio devices require an Xbox-backed PlayFabUser.");
        }
        XUserHandle user_handle = nullptr;
        hr = XUserFindUserByLocalId(local_id, &user_handle);
        if (FAILED(hr)) {
            return _make_error_signal(hr, PARTY_CHAT_CONTROL_CREATE_FAILED,
                    "Failed to resolve the owning Xbox user for default Party audio devices.");
        }
        uint64_t xuid = 0;
        hr = XUserGetId(user_handle, &xuid);
        XUserCloseHandle(user_handle);
        if (FAILED(hr) || xuid == 0) {
            return _make_error_signal(FAILED(hr) ? hr : E_FAIL, PARTY_CHAT_CONTROL_CREATE_FAILED,
                    "Failed to resolve the owning Xbox user's XUID for default Party audio devices.");
        }
        audio_platform_user_id = String::utf8(std::to_string(xuid).c_str());
    }

    PendingOperation *operation = _create_pending(PENDING_CREATE_CHAT_CONTROL);
    operation->user = p_user;
    operation->config = config;
    operation->audio_platform_user_id = audio_platform_user_id;
    operation->native_user = local_user;
    hr = _start_create_chat_control_step(operation);
    if (FAILED(hr)) {
        Ref<PlayFabResult> result = PlayFabResult::error_result(hr, PARTY_CHAT_CONTROL_CREATE_FAILED, "Failed to create chat control.");
        _complete_pending(operation, result);
        return _make_error_signal(E_FAIL, PARTY_CHAT_CONTROL_CREATE_FAILED,
                result.is_valid() ? result->get_message() : String("Failed to create chat control."));
    }
    return operation->pending_signal->get_completed_signal();
}

Signal PlayFabParty::_destroy_local_chat_control(const Ref<PlayFabUser> &p_user) {
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, PARTY_SHUTTING_DOWN,
                "PlayFab.party chat control destruction cannot start while PlayFab Party is shutting down.");
    }
    if (!p_user.is_valid() || p_user->get_entity_handle() == nullptr) {
        return _make_ok_signal();
    }
    auto it = m_local_chat_controls.find(p_user->get_entity_handle());
    if (it == m_local_chat_controls.end() || !it->second.is_valid()) {
        return _make_ok_signal();
    }
    // Confirmed-destruction cleanup drops the per-user cache entry and clears
    // any network still pointing at this control, so no manual cache erase is
    // needed here.
    return _destroy_chat_control(it->second);
}

Signal PlayFabParty::release_local_user_async(const Ref<PlayFabUser> &p_user) {
    if (m_shutting_down) {
        return _make_error_signal(E_ABORT, PARTY_SHUTTING_DOWN,
                "PlayFab.party.release_local_user_async() cannot start while PlayFab Party is shutting down.");
    }
    // Fully release a local user: tears down its reusable local chat control
    // (via _release_local_user) and destroys the underlying PartyLocalUser so
    // the per-device local-user slot is freed. Idempotent — releasing an
    // unknown or already-released user resolves with success. Titles that run
    // several local users in one process (split-screen) or reuse a process
    // across sessions (the MP test harness) must call this to avoid leaking
    // local chat controls and exhausting the Party local-user limit.
    if (p_user.is_valid() && p_user->get_entity_handle() != nullptr) {
        _release_local_user(p_user->get_entity_handle());
    }
    return _make_ok_signal();
}

HRESULT PlayFabParty::_start_create_endpoint_step(PendingOperation *p_operation) {
    if (m_shutting_down) {
        return E_ABORT;
    }
    if (p_operation == nullptr || p_operation->native_network == nullptr || p_operation->native_user == nullptr) {
        return E_INVALIDARG;
    }
    Party::PartyLocalEndpoint *endpoint = nullptr;
    PartyError err = _invoke_native("endpoint", [&]() {
    if (p_operation->network.is_valid() && p_operation->network->is_host_network()) {
        // Host marks its endpoint so every device can identify it without a
        // handshake round-trip. Shared properties are immutable post-creation,
        // so this is set once here on the host path only.
        const PartyString keys[1] = { PF_ENDPOINT_ROLE_KEY };
        Party::PartyDataBuffer values[1] = {};
        values[0].buffer = PF_ENDPOINT_ROLE_HOST;
        values[0].bufferByteCount = static_cast<uint32_t>(std::strlen(PF_ENDPOINT_ROLE_HOST));
        return p_operation->native_network->CreateEndpoint(
                p_operation->native_user,
                1,
                keys,
                values,
                p_operation,
                &endpoint);
    } else {
        return p_operation->native_network->CreateEndpoint(
                p_operation->native_user,
                0,
                nullptr,
                nullptr,
                p_operation,
                &endpoint);
    }
    });
    if (PARTY_FAILED(err)) {
        p_operation->dispatch_error = _party_error_result(err, PARTY_TRANSPORT_CREATE_FAILED, "PartyNetwork::CreateEndpoint");
        return E_FAIL;
    }
    p_operation->kind = PENDING_CREATE_ENDPOINT;
    p_operation->sdk_pending = true;
    return S_OK;
}

HRESULT PlayFabParty::_start_create_chat_control_step(PendingOperation *p_operation) {
    if (m_shutting_down) {
        return E_ABORT;
    }
    if (p_operation == nullptr || p_operation->native_user == nullptr) {
        return E_INVALIDARG;
    }
    Party::PartyLocalDevice *local_device = nullptr;
    PartyError err = Party::PartyManager::GetSingleton().GetLocalDevice(&local_device);
    if (PARTY_FAILED(err) || local_device == nullptr) {
        return E_FAIL;
    }
    Party::PartyLocalChatControl *chat_control = nullptr;
    err = local_device->CreateChatControl(p_operation->native_user, "en-US", p_operation, &chat_control);
    if (PARTY_FAILED(err)) {
        return E_FAIL;
    }
    p_operation->kind = PENDING_CREATE_CHAT_CONTROL;
    return S_OK;
}

HRESULT PlayFabParty::_start_connect_chat_control_step(PendingOperation *p_operation, const Ref<PlayFabPartyChatControl> &p_chat_control) {
    if (m_shutting_down) {
        return E_ABORT;
    }
    if (p_operation == nullptr || p_operation->native_network == nullptr || !p_chat_control.is_valid()) {
        return E_INVALIDARG;
    }
    Party::PartyLocalChatControl *native = static_cast<Party::PartyLocalChatControl *>(p_chat_control->get_native_handle());
    if (native == nullptr) {
        return E_INVALIDARG;
    }
    // Point this network at the shared local chat control and connect it. The
    // control was already created, tracked on m_chat, and had its audio devices
    // bound on the first join, so none of that is repeated here.
    p_operation->native_chat_control = native;
    if (p_operation->network.is_valid()) {
        p_operation->network->m_native_local_chat_control = native;
        p_operation->network->m_local_chat_control = p_chat_control;
    }
    PartyError err = _invoke_native("chat", [&]() { return p_operation->native_network->ConnectChatControl(native, p_operation); });
    if (PARTY_FAILED(err)) {
        p_operation->dispatch_error = _party_error_result(err, PARTY_CHAT_CONTROL_CREATE_FAILED, "PartyNetwork::ConnectChatControl");
        return E_FAIL;
    }
    p_operation->kind = PENDING_CONNECT_CHAT_CONTROL;
    p_operation->sdk_pending = true;
    return S_OK;
}

HRESULT PlayFabParty::_start_handshake_step(PendingOperation *p_operation) {
    if (m_shutting_down) {
        return E_ABORT;
    }
    if (p_operation == nullptr || p_operation->network.is_null() || p_operation->user.is_null()) {
        return E_INVALIDARG;
    }
    Party::PartyLocalEndpoint *local = p_operation->network->get_native_local_endpoint();
    if (local == nullptr) {
        return E_INVALIDARG;
    }
    Party::PartyNetwork *native_net = p_operation->network->get_native_handle();
    if (native_net == nullptr) {
        return E_INVALIDARG;
    }

    // Generate and persist the per-handshake nonce so we can validate replies.
    p_operation->handshake_nonce = random_handshake_nonce();
    p_operation->kind = PENDING_JOIN_HANDSHAKE;

    uint32_t endpoint_count = 0;
    Party::PartyEndpointArray endpoints = nullptr;
    PartyError err = _invoke_native("endpoints", [&]() { return native_net->GetEndpoints(&endpoint_count, &endpoints); });
    if (PARTY_FAILED(err)) {
        p_operation->dispatch_error = _party_error_result(err, PARTY_PEER_NOT_CONNECTED, "PartyNetwork::GetEndpoints (handshake)");
        return E_FAIL;
    }
#ifdef GODOT_PLAYFAB_TEST_HOOKS
    Party::PartyEndpoint *test_target = reinterpret_cast<Party::PartyEndpoint *>(&m_test_handles[3]);
    if (m_test_native) {
        return _send_handshake_request_to(p_operation, test_target);
    }
#endif
    // Send to the host endpoint only (identified by its immutable role
    // marker). If none of the currently-visible endpoints is the host yet,
    // the handshake is deferred and re-attempted from
    // _process_endpoint_created when the host endpoint becomes visible.
    // endpoint_is_handshake_target falls back to contacting an endpoint whose
    // role cannot be read, so a transient property-read failure can't strand
    // the join.
    for (uint32_t i = 0; i < endpoint_count; ++i) {
        if (endpoints[i] != nullptr &&
                endpoints[i] != static_cast<Party::PartyEndpoint *>(local) &&
                endpoint_is_handshake_target(endpoints[i])) {
            HRESULT hr = _send_handshake_request_to(p_operation, endpoints[i]);
            if (FAILED(hr)) {
                return hr;
            }
        }
    }
    return S_OK;
}

HRESULT PlayFabParty::_send_handshake_request_to(PendingOperation *p_operation, Party::PartyEndpoint *p_target) {
    if (m_shutting_down) {
        return E_ABORT;
    }
    if (p_operation == nullptr || p_operation->network.is_null() || p_operation->user.is_null() || p_target == nullptr) {
        return E_INVALIDARG;
    }
    Party::PartyLocalEndpoint *local = p_operation->network->get_native_local_endpoint();
    if (local == nullptr) {
        return E_INVALIDARG;
    }

    Dictionary entity_key = p_operation->user->get_entity_key();
    String entity_id = entity_key.get("id", String());
    String entity_type = entity_key.get("type", String("title_player_account"));
    PackedByteArray request = build_handshake_request(p_operation->handshake_nonce, entity_id, entity_type);

    Party::PartyDataBuffer buffer = {};
    buffer.buffer = request.ptr();
    buffer.bufferByteCount = static_cast<uint32_t>(request.size());

    Party::PartyEndpoint *targets[1] = {p_target};
    PartyError err = _invoke_native("handshake", [&]() { return local->SendMessage(
            1,
            targets,
            static_cast<Party::PartySendMessageOptions>(
                    static_cast<uint32_t>(Party::PartySendMessageOptions::GuaranteedDelivery) |
                    static_cast<uint32_t>(Party::PartySendMessageOptions::SequentialDelivery)),
            nullptr,
            1,
            &buffer,
            nullptr); });
    if (PARTY_FAILED(err)) {
        p_operation->dispatch_error = _party_error_result(err, PARTY_PEER_NOT_CONNECTED, "PartyLocalEndpoint::SendMessage (handshake request)");
        return E_FAIL;
    }
    return S_OK;
}

Ref<PlayFabResult> PlayFabParty::_send_handshake_assignment(PlayFabPartyPeer *p_peer, Party::PartyEndpoint *p_target_endpoint, uint32_t p_nonce, int32_t p_assigned_id) {
    if (m_shutting_down) {
        return PlayFabResult::cancelled("PlayFab Party is shutting down.");
    }
    if (p_peer == nullptr || p_target_endpoint == nullptr) {
        return PlayFabResult::error_result(E_INVALIDARG, PARTY_PEER_NOT_CONNECTED, "Invalid handshake target.");
    }
    Ref<PlayFabPartyNetwork> network = p_peer->get_network();
    if (!network.is_valid() || network->get_native_local_endpoint() == nullptr) {
        return PlayFabResult::error_result(E_NOT_VALID_STATE, PARTY_PEER_NOT_CONNECTED, "Handshake network is no longer available.");
    }
    PackedByteArray reply = build_handshake_reply(p_nonce, p_assigned_id);
    Party::PartyDataBuffer buffer = {};
    buffer.buffer = reply.ptr();
    buffer.bufferByteCount = static_cast<uint32_t>(reply.size());
    Party::PartyEndpoint *targets[1] = {p_target_endpoint};
    PartyError err = _invoke_native("handshake_reply", [&]() { return network->get_native_local_endpoint()->SendMessage(
            1,
            targets,
            static_cast<Party::PartySendMessageOptions>(
                    static_cast<uint32_t>(Party::PartySendMessageOptions::GuaranteedDelivery) |
                    static_cast<uint32_t>(Party::PartySendMessageOptions::SequentialDelivery)),
            nullptr,
            1,
            &buffer,
            nullptr); });
    return PARTY_FAILED(err) ? _party_error_result(err, PARTY_PEER_NOT_CONNECTED, "PartyLocalEndpoint::SendMessage (handshake reply)") : Ref<PlayFabResult>();
}

void PlayFabParty::_resolve_handshake_assignment(PlayFabPartyPeer *p_peer, Party::PartyEndpoint *p_sender_endpoint, int32_t p_assigned_id, PendingOperation *p_operation) {
    if (p_peer == nullptr || p_operation == nullptr) {
        return;
    }
    p_peer->set_unique_id(p_assigned_id);
    p_peer->set_connection_status(MultiplayerPeer::CONNECTION_CONNECTED);
    Ref<PlayFabPartyNetwork> network = p_operation->network;
    if (network.is_valid()) {
        network->set_state_value(NETWORK_STATE_CONNECTED);
    }
    // Insert the host into m_peer_records BEFORE resolving the await so the
    // moment _attach_network runs and fires any outbound rpc(...), _put_packet
    // can find the host endpoint and route the packet. Without this, the very
    // first RPC after attach (the autoload's automatic
    //   rpc("handshake_message", "ready")
    // line) silently dropped with ERR_UNAVAILABLE because m_peer_records was
    // still empty. Populate the host's entity_key from the endpoint so a
    // later PartyChatControlCreated for the host's chat control can find
    // peer 1 by entity_key and fire chat_control_added; an empty key would
    // cause that lookup to fail and break text + voice in both directions.
    bool inserted = false;
    if (p_sender_endpoint != nullptr && p_peer->find_peer_by_endpoint(p_sender_endpoint) == 0) {
        Dictionary host_entity_key = entity_key_for_endpoint(p_sender_endpoint);
        inserted = p_peer->insert_peer_record(HOST_PEER_ID, p_sender_endpoint, host_entity_key);
    }
    // Resolve the await. The GDScript coroutine resumes synchronously, so
    // _attach_network runs here: it assigns multiplayer.multiplayer_peer,
    // wires signal handlers, and may fire an initial RPC. All of that
    // depends on m_peer_records being populated (done above), but the
    // inherited MultiplayerPeer "peer_connected" signal MUST NOT fire yet
    // — it has to land after multiplayer.multiplayer_peer is assigned so
    // Godot's MultiplayerAPI captures it and adds the peer to its connected
    // set. _complete_pending invalidates p_operation, so network was captured.
    network->m_established = true;
    _complete_pending(p_operation, PlayFabResult::ok_result(network));
    if (inserted && !m_shutting_down && network->get_native_handle() != nullptr &&
            network->get_state() == NETWORK_STATE_CONNECTED) {
        // _attach_network has assigned multiplayer.multiplayer_peer; now safe
        // to emit peer_connected (MultiplayerAPI picks it up so subsequent
        // rpc(...) calls to peer 1 are routed). Chat controls are meshed and
        // surfaced independently, so no chat bookkeeping happens here.
        p_peer->emit_peer_connected(HOST_PEER_ID);
    }
    if (!m_shutting_down && network->get_native_handle() != nullptr &&
            network->get_state() == NETWORK_STATE_CONNECTED) {
        // Mirror the host's NETWORK_CHANGE_PEER_JOINED emit (see line 2205)
        // so client-side listeners see the host as a joined peer.
        _emit_network_state(network, NETWORK_CHANGE_PEER_JOINED, HOST_PEER_ID, Ref<PlayFabResult>(), "handshake reply");
    }
    if (!m_shutting_down && network->get_native_handle() != nullptr &&
            network->get_state() == NETWORK_STATE_CONNECTED) {
        _emit_network_state(network, NETWORK_CHANGE_STATE, p_assigned_id, Ref<PlayFabResult>(), "connected");
    }
}

PlayFabParty::PendingOperation *PlayFabParty::_find_handshake_pending(const Ref<PlayFabPartyNetwork> &p_network) {
    if (!p_network.is_valid()) {
        return nullptr;
    }
    Party::PartyNetwork *native = p_network->get_native_handle();
    return _find_pending_join(native);
}

// ---------------------------------------------------------------------------
// PlayFabParty (descriptor / translation / errors / state emit)

String PlayFabParty::_capture_finalized_descriptor(Party::PartyNetwork *p_network) const {
    if (p_network == nullptr) {
        return String();
    }
    Party::PartyNetworkDescriptor descriptor = {};
    PartyError err = p_network->GetNetworkDescriptor(&descriptor);
    if (PARTY_FAILED(err)) {
        return String();
    }
    char buffer[Party::c_maxSerializedNetworkDescriptorStringLength + 1] = {};
    err = Party::PartyManager::SerializeNetworkDescriptor(&descriptor, buffer);
    if (PARTY_FAILED(err)) {
        return String();
    }
    return String::utf8(buffer);
}

String PlayFabParty::_capture_network_identifier(Party::PartyNetwork *p_network) const {
    if (p_network == nullptr) {
        return String();
    }
    Party::PartyNetworkDescriptor descriptor = {};
    PartyError err = p_network->GetNetworkDescriptor(&descriptor);
    if (PARTY_FAILED(err)) {
        return String();
    }
    return String::utf8(descriptor.networkIdentifier);
}

int64_t PlayFabParty::_translate_chat_permissions_to_native(int64_t p_permissions) const {
    int64_t native = 0;
    if (p_permissions & CHAT_PERMISSION_SEND_AUDIO) {
        native |= static_cast<int64_t>(Party::PartyChatPermissionOptions::SendAudio);
    }
    if (p_permissions & CHAT_PERMISSION_RECEIVE_AUDIO) {
        native |= static_cast<int64_t>(Party::PartyChatPermissionOptions::ReceiveAudio);
    }
    if (p_permissions & CHAT_PERMISSION_RECEIVE_TEXT) {
        native |= static_cast<int64_t>(Party::PartyChatPermissionOptions::ReceiveText);
    }
    return native;
}

int64_t PlayFabParty::_translate_chat_permissions_from_native(int32_t p_native) const {
    int64_t result = 0;
    if (p_native & static_cast<int32_t>(Party::PartyChatPermissionOptions::SendAudio)) {
        result |= CHAT_PERMISSION_SEND_AUDIO;
    }
    if (p_native & static_cast<int32_t>(Party::PartyChatPermissionOptions::ReceiveAudio)) {
        result |= CHAT_PERMISSION_RECEIVE_AUDIO;
    }
    if (p_native & static_cast<int32_t>(Party::PartyChatPermissionOptions::ReceiveText)) {
        result |= CHAT_PERMISSION_RECEIVE_TEXT;
    }
    return result;
}

Ref<PlayFabResult> PlayFabParty::_party_error_result(uint32_t p_party_error, const String &p_code, const String &p_action) const {
    String message = p_action;
    String detail = _party_error_message(p_party_error);
    if (!detail.is_empty()) {
        message += String(": ") + detail;
    }
    Dictionary data;
    data["party_error"] = static_cast<int64_t>(p_party_error);
    data["stage"] = p_action;
    return PlayFabResult::error_result(E_FAIL, p_code, message, data);
}

Ref<PlayFabResult> PlayFabParty::_party_state_change_error_result(Party::PartyStateChangeResult p_result, uint32_t p_party_error, const String &p_code, const String &p_action) const {
    Dictionary data;
    data["party_error"] = static_cast<int64_t>(p_party_error);
    data["stage"] = p_action;
    data["state_change_result"] = static_cast<int64_t>(p_result);
    String message = vformat("%s failed with PartyStateChangeResult::%s.", p_action, _party_state_change_result_name(p_result));
    if (p_party_error != c_partyErrorSuccess) {
        message += " " + _party_error_message(p_party_error);
    }
    return PlayFabResult::error_result(E_FAIL, p_code, message, data);
}

Ref<PlayFabResult> PlayFabParty::_party_leave_network_completed_result(Party::PartyStateChangeResult p_result, uint32_t p_party_error) const {
    if (p_result == Party::PartyStateChangeResult::Succeeded || p_result == Party::PartyStateChangeResult::LeaveNetworkCalled) {
        return PlayFabResult::ok_result();
    }
    return _party_state_change_error_result(p_result, p_party_error, PARTY_RESOURCE_NOT_READY, "PartyLeaveNetwork");
}

String PlayFabParty::_party_error_message(uint32_t p_party_error) {
    PartyString text = nullptr;
    PartyError err = Party::PartyManager::GetErrorMessage(p_party_error, &text);
    if (PARTY_FAILED(err) || text == nullptr) {
        return String("Unknown PlayFab Party error.");
    }
    return String::utf8(text);
}

String PlayFabParty::_party_state_change_result_name(Party::PartyStateChangeResult p_result) {
    switch (p_result) {
        case Party::PartyStateChangeResult::Succeeded:
            return "Succeeded";
        case Party::PartyStateChangeResult::UnknownError:
            return "UnknownError";
        case Party::PartyStateChangeResult::CanceledByTitle:
            return "CanceledByTitle";
        case Party::PartyStateChangeResult::InternetConnectivityError:
            return "InternetConnectivityError";
        case Party::PartyStateChangeResult::PartyServiceError:
            return "PartyServiceError";
        case Party::PartyStateChangeResult::NoServersAvailable:
            return "NoServersAvailable";
        case Party::PartyStateChangeResult::UserNotAuthorized:
            return "UserNotAuthorized";
        case Party::PartyStateChangeResult::UserCreateNetworkThrottled:
            return "UserCreateNetworkThrottled";
        case Party::PartyStateChangeResult::TitleNotEnabledForParty:
            return "TitleNotEnabledForParty";
        case Party::PartyStateChangeResult::NetworkLimitReached:
            return "NetworkLimitReached";
        case Party::PartyStateChangeResult::NetworkNoLongerExists:
            return "NetworkNoLongerExists";
        case Party::PartyStateChangeResult::NetworkNotJoinable:
            return "NetworkNotJoinable";
        case Party::PartyStateChangeResult::VersionMismatch:
            return "VersionMismatch";
        case Party::PartyStateChangeResult::LeaveNetworkCalled:
            return "LeaveNetworkCalled";
        case Party::PartyStateChangeResult::FailedToBindToLocalUdpSocket:
            return "FailedToBindToLocalUdpSocket";
        default:
            return vformat("Unknown(%d)", static_cast<int64_t>(p_result));
    }
}

void PlayFabParty::_emit_network_state(const Ref<PlayFabPartyNetwork> &p_network, int64_t p_kind, int64_t p_peer_id, const Ref<PlayFabResult> &p_result, const String &p_reason) {
    if (!p_network.is_valid()) {
        return;
    }
    Ref<PlayFabPartyNetworkStateChange> change;
    change.instantiate();
    Ref<PlayFabUser> user = p_network->get_local_user();
    change->set_values(p_kind, p_network, p_result, user, p_peer_id, p_network->get_state(), p_reason);
    p_network->emit_signal("state_changed", change);
}

void PlayFabParty::_emit_chat_state(const Ref<PlayFabPartyChatControl> &p_chat_control, int64_t p_kind, const Ref<PlayFabResult> &p_result, const String &p_reason) {
    if (!p_chat_control.is_valid()) {
        return;
    }
    Ref<PlayFabPartyChatStateChange> change;
    change.instantiate();
    change->set_values(p_kind, p_chat_control, p_result, p_reason);
    p_chat_control->emit_signal("state_changed", change);
}

// ---------------------------------------------------------------------------
// PlayFabParty (binding)

void PlayFabParty::_bind_methods() {
    ClassDB::bind_method(D_METHOD("is_initialized"), &PlayFabParty::is_initialized);
    ClassDB::bind_method(D_METHOD("initialize_async", "config", "local_udp_port"), &PlayFabParty::initialize_async, DEFVAL(Ref<PlayFabPartyConfig>()), DEFVAL(-1));
    ClassDB::bind_method(D_METHOD("shutdown_async"), &PlayFabParty::shutdown_async);
    ClassDB::bind_method(D_METHOD("create_and_join_network_async", "user", "config"), &PlayFabParty::create_and_join_network_async, DEFVAL(Ref<PlayFabPartyConfig>()));
    ClassDB::bind_method(D_METHOD("join_network_async", "user", "descriptor", "config"), &PlayFabParty::join_network_async, DEFVAL(Ref<PlayFabPartyConfig>()));
    ClassDB::bind_method(D_METHOD("leave_network_async", "network"), &PlayFabParty::leave_network_async);
    ClassDB::bind_method(D_METHOD("release_local_user_async", "user"), &PlayFabParty::release_local_user_async);
    ClassDB::bind_method(D_METHOD("get_chat"), &PlayFabParty::get_chat);
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "chat", PROPERTY_HINT_RESOURCE_TYPE, "PlayFabPartyChat", PROPERTY_USAGE_SCRIPT_VARIABLE), "", "get_chat");
    ClassDB::bind_method(D_METHOD("get_networks"), &PlayFabParty::get_networks);
#ifdef GODOT_PLAYFAB_TEST_HOOKS
    ClassDB::bind_method(D_METHOD("_test_create_network_max_user_count", "config"), &PlayFabParty::_test_create_network_max_user_count);
    ClassDB::bind_method(D_METHOD("_test_begin_establishment", "host", "chat", "dispatch_errors", "append"), &PlayFabParty::_test_begin_establishment, DEFVAL(false));
    ClassDB::bind_method(D_METHOD("_test_party_batch", "changes"), &PlayFabParty::_test_party_batch);
    ClassDB::bind_method(D_METHOD("_test_party_snapshot"), &PlayFabParty::_test_party_snapshot);
    ClassDB::bind_method(D_METHOD("_test_native_handles", "network", "peer"), &PlayFabParty::_test_native_handles);
    ClassDB::bind_method(D_METHOD("_test_set_dispatch_errors", "errors"), &PlayFabParty::_test_set_dispatch_errors);
    ClassDB::bind_method(D_METHOD("_test_enqueue_shutdown_pending"), &PlayFabParty::_test_enqueue_shutdown_pending);
    ClassDB::bind_method(D_METHOD("_test_enqueue_destroy_chat_control_pending"), &PlayFabParty::_test_enqueue_destroy_chat_control_pending);
    ClassDB::bind_method(D_METHOD("_test_dispatch_destroy_chat_control_completed", "state_change_result", "error_detail", "shutdown_before_completion", "finish_failure"),
            &PlayFabParty::_test_dispatch_destroy_chat_control_completed, DEFVAL(false), DEFVAL(false));
    ClassDB::bind_method(D_METHOD("_test_pending_operation_count"), &PlayFabParty::_test_pending_operation_count);
    ClassDB::bind_method(D_METHOD("_test_classify_leave_network_completed", "state_change_result", "error_detail"), &PlayFabParty::_test_classify_leave_network_completed);
    ClassDB::bind_method(D_METHOD("_test_chat_audio_selection", "config", "platform_user_id"), &PlayFabParty::_test_chat_audio_selection);
#endif

    ADD_SIGNAL(MethodInfo("party_error", PropertyInfo(Variant::OBJECT, "result", PROPERTY_HINT_RESOURCE_TYPE, "PlayFabResult")));

    BIND_ENUM_CONSTANT(DIRECT_PEER_CONNECTIVITY_NONE);
    BIND_ENUM_CONSTANT(DIRECT_PEER_CONNECTIVITY_SAME_PLATFORM_TYPE);
    BIND_ENUM_CONSTANT(DIRECT_PEER_CONNECTIVITY_DIFFERENT_PLATFORM_TYPE);
    BIND_ENUM_CONSTANT(DIRECT_PEER_CONNECTIVITY_ANY_PLATFORM_TYPE);
    BIND_ENUM_CONSTANT(DIRECT_PEER_CONNECTIVITY_SAME_ENTITY_LOGIN_PROVIDER);
    BIND_ENUM_CONSTANT(DIRECT_PEER_CONNECTIVITY_DIFFERENT_ENTITY_LOGIN_PROVIDER);
    BIND_ENUM_CONSTANT(DIRECT_PEER_CONNECTIVITY_ANY_ENTITY_LOGIN_PROVIDER);
    BIND_ENUM_CONSTANT(DIRECT_PEER_CONNECTIVITY_ANY);
    BIND_ENUM_CONSTANT(DIRECT_PEER_CONNECTIVITY_ONLY_SERVERS);

    BIND_ENUM_CONSTANT(NETWORK_STATE_CREATING);
    BIND_ENUM_CONSTANT(NETWORK_STATE_CONNECTING);
    BIND_ENUM_CONSTANT(NETWORK_STATE_AUTHENTICATING);
    BIND_ENUM_CONSTANT(NETWORK_STATE_CONNECTED);
    BIND_ENUM_CONSTANT(NETWORK_STATE_DISCONNECTING);
    BIND_ENUM_CONSTANT(NETWORK_STATE_DISCONNECTED);
    BIND_ENUM_CONSTANT(NETWORK_STATE_FAILED);

    BIND_ENUM_CONSTANT(CHAT_PERMISSION_NONE);
    BIND_ENUM_CONSTANT(CHAT_PERMISSION_SEND_AUDIO);
    BIND_ENUM_CONSTANT(CHAT_PERMISSION_RECEIVE_AUDIO);
    BIND_ENUM_CONSTANT(CHAT_PERMISSION_RECEIVE_TEXT);

    BIND_ENUM_CONSTANT(NETWORK_CHANGE_STATE);
    BIND_ENUM_CONSTANT(NETWORK_CHANGE_PEER_JOINED);
    BIND_ENUM_CONSTANT(NETWORK_CHANGE_PEER_LEFT);
    BIND_ENUM_CONSTANT(NETWORK_CHANGE_DESCRIPTOR_UPDATED);
    BIND_ENUM_CONSTANT(NETWORK_CHANGE_DESTROYED);
    BIND_ENUM_CONSTANT(NETWORK_CHANGE_ERROR);

    BIND_ENUM_CONSTANT(CHAT_CHANGE_CREATED);
    BIND_ENUM_CONSTANT(CHAT_CHANGE_DESTROYED);
    BIND_ENUM_CONSTANT(CHAT_CHANGE_PERMISSIONS_CHANGED);
    BIND_ENUM_CONSTANT(CHAT_CHANGE_MUTED_CHANGED);

    BIND_ENUM_CONSTANT(LOCAL_CHAT_INDICATOR_SILENT);
    BIND_ENUM_CONSTANT(LOCAL_CHAT_INDICATOR_TALKING);
    BIND_ENUM_CONSTANT(LOCAL_CHAT_INDICATOR_AUDIO_INPUT_MUTED);
    BIND_ENUM_CONSTANT(LOCAL_CHAT_INDICATOR_NO_AUDIO_INPUT);

    BIND_ENUM_CONSTANT(CHAT_INDICATOR_SILENT);
    BIND_ENUM_CONSTANT(CHAT_INDICATOR_TALKING);
    BIND_ENUM_CONSTANT(CHAT_INDICATOR_INCOMING_VOICE_DISABLED);
    BIND_ENUM_CONSTANT(CHAT_INDICATOR_INCOMING_COMMUNICATIONS_MUTED);
    BIND_ENUM_CONSTANT(CHAT_INDICATOR_NO_REMOTE_INPUT);
    BIND_ENUM_CONSTANT(CHAT_INDICATOR_REMOTE_AUDIO_INPUT_MUTED);

    BIND_ENUM_CONSTANT(AUDIO_INPUT_STATE_NO_INPUT);
    BIND_ENUM_CONSTANT(AUDIO_INPUT_STATE_INITIALIZED);
    BIND_ENUM_CONSTANT(AUDIO_INPUT_STATE_NOT_FOUND);
    BIND_ENUM_CONSTANT(AUDIO_INPUT_STATE_USER_CONSENT_DENIED);
    BIND_ENUM_CONSTANT(AUDIO_INPUT_STATE_UNSUPPORTED_FORMAT);
    BIND_ENUM_CONSTANT(AUDIO_INPUT_STATE_ALREADY_IN_USE);
    BIND_ENUM_CONSTANT(AUDIO_INPUT_STATE_UNKNOWN_ERROR);

    BIND_ENUM_CONSTANT(AUDIO_OUTPUT_STATE_NO_OUTPUT);
    BIND_ENUM_CONSTANT(AUDIO_OUTPUT_STATE_INITIALIZED);
    BIND_ENUM_CONSTANT(AUDIO_OUTPUT_STATE_NOT_FOUND);
    BIND_ENUM_CONSTANT(AUDIO_OUTPUT_STATE_UNSUPPORTED_FORMAT);
    BIND_ENUM_CONSTANT(AUDIO_OUTPUT_STATE_ALREADY_IN_USE);
    BIND_ENUM_CONSTANT(AUDIO_OUTPUT_STATE_UNKNOWN_ERROR);

    BIND_ENUM_CONSTANT(AUDIO_DEVICE_SELECTION_NONE);
    BIND_ENUM_CONSTANT(AUDIO_DEVICE_SELECTION_SYSTEM_DEFAULT);
    BIND_ENUM_CONSTANT(AUDIO_DEVICE_SELECTION_PLATFORM_USER_DEFAULT);
    BIND_ENUM_CONSTANT(AUDIO_DEVICE_SELECTION_MANUAL);

    BIND_ENUM_CONSTANT(VOICE_AUDIO_OPTION_NONE);
    BIND_ENUM_CONSTANT(VOICE_AUDIO_OPTION_NOISE_SUPPRESSION);

    BIND_ENUM_CONSTANT(TRANSCRIPTION_OPTION_NONE);
    BIND_ENUM_CONSTANT(TRANSCRIPTION_OPTION_TRANSCRIBE_SELF);
    BIND_ENUM_CONSTANT(TRANSCRIPTION_OPTION_TRANSCRIBE_MATCHING_LANGUAGES);
    BIND_ENUM_CONSTANT(TRANSCRIPTION_OPTION_TRANSCRIBE_NON_MATCHING_LANGUAGES);
    BIND_ENUM_CONSTANT(TRANSCRIPTION_OPTION_DISABLE_HYPOTHESIS_PHRASES);
    BIND_ENUM_CONSTANT(TRANSCRIPTION_OPTION_TRANSLATE_TO_LOCAL_LANGUAGE);
    BIND_ENUM_CONSTANT(TRANSCRIPTION_OPTION_DISABLE_PROFANITY_MASKING);
    BIND_ENUM_CONSTANT(TRANSCRIPTION_OPTION_TRANSCRIBE_SELF_REGARDLESS_OF_NETWORK_STATE);

    BIND_ENUM_CONSTANT(TEXT_CHAT_OPTION_NONE);
    BIND_ENUM_CONSTANT(TEXT_CHAT_OPTION_TRANSLATE_TO_LOCAL_LANGUAGE);
    BIND_ENUM_CONSTANT(TEXT_CHAT_OPTION_FILTER_OFFENSIVE_TEXT);

    BIND_ENUM_CONSTANT(CHAT_MESSAGE_OPTION_NONE);
    BIND_ENUM_CONSTANT(CHAT_MESSAGE_OPTION_FILTERED_OFFENSIVE_TERMS);
    BIND_ENUM_CONSTANT(CHAT_MESSAGE_OPTION_FILTERED_ENTIRE_MESSAGE);
    BIND_ENUM_CONSTANT(CHAT_MESSAGE_OPTION_FILTERED_DUE_TO_ERROR);

    BIND_ENUM_CONSTANT(TEXT_TO_SPEECH_TYPE_NARRATION);
    BIND_ENUM_CONSTANT(TEXT_TO_SPEECH_TYPE_VOICE_CHAT);

    BIND_ENUM_CONSTANT(GENDER_NEUTRAL);
    BIND_ENUM_CONSTANT(GENDER_FEMALE);
    BIND_ENUM_CONSTANT(GENDER_MALE);

    BIND_ENUM_CONSTANT(NETWORK_STATISTIC_AVERAGE_RELAY_SERVER_ROUND_TRIP_LATENCY_MS);
    BIND_ENUM_CONSTANT(NETWORK_STATISTIC_SENT_PROTOCOL_PACKETS);
    BIND_ENUM_CONSTANT(NETWORK_STATISTIC_SENT_PROTOCOL_BYTES);
    BIND_ENUM_CONSTANT(NETWORK_STATISTIC_RETRIED_PROTOCOL_PACKETS);
    BIND_ENUM_CONSTANT(NETWORK_STATISTIC_RETRIED_PROTOCOL_BYTES);
    BIND_ENUM_CONSTANT(NETWORK_STATISTIC_DROPPED_PROTOCOL_PACKETS);
    BIND_ENUM_CONSTANT(NETWORK_STATISTIC_RECEIVED_PROTOCOL_PACKETS);
    BIND_ENUM_CONSTANT(NETWORK_STATISTIC_RECEIVED_PROTOCOL_BYTES);
    BIND_ENUM_CONSTANT(NETWORK_STATISTIC_CURRENTLY_QUEUED_SEND_MESSAGES);
    BIND_ENUM_CONSTANT(NETWORK_STATISTIC_CURRENTLY_QUEUED_SEND_MESSAGE_BYTES);
    BIND_ENUM_CONSTANT(NETWORK_STATISTIC_CURRENTLY_ACTIVE_SEND_MESSAGES);
    BIND_ENUM_CONSTANT(NETWORK_STATISTIC_CURRENTLY_ACTIVE_SEND_MESSAGE_BYTES);
    BIND_ENUM_CONSTANT(NETWORK_STATISTIC_TIMED_OUT_SEND_MESSAGES);
    BIND_ENUM_CONSTANT(NETWORK_STATISTIC_TIMED_OUT_SEND_MESSAGE_BYTES);
    BIND_ENUM_CONSTANT(NETWORK_STATISTIC_CANCELED_SEND_MESSAGES);
    BIND_ENUM_CONSTANT(NETWORK_STATISTIC_CANCELED_SEND_MESSAGE_BYTES);

    BIND_ENUM_CONSTANT(ENDPOINT_STATISTIC_CURRENTLY_QUEUED_SEND_MESSAGES);
    BIND_ENUM_CONSTANT(ENDPOINT_STATISTIC_CURRENTLY_QUEUED_SEND_MESSAGE_BYTES);
    BIND_ENUM_CONSTANT(ENDPOINT_STATISTIC_CURRENTLY_ACTIVE_SEND_MESSAGES);
    BIND_ENUM_CONSTANT(ENDPOINT_STATISTIC_CURRENTLY_ACTIVE_SEND_MESSAGE_BYTES);
    BIND_ENUM_CONSTANT(ENDPOINT_STATISTIC_TIMED_OUT_SEND_MESSAGES);
    BIND_ENUM_CONSTANT(ENDPOINT_STATISTIC_TIMED_OUT_SEND_MESSAGE_BYTES);
    BIND_ENUM_CONSTANT(ENDPOINT_STATISTIC_CANCELED_SEND_MESSAGES);
    BIND_ENUM_CONSTANT(ENDPOINT_STATISTIC_CANCELED_SEND_MESSAGE_BYTES);
    BIND_ENUM_CONSTANT(ENDPOINT_STATISTIC_AVERAGE_DEVICE_ROUND_TRIP_LATENCY_MS);

    BIND_ENUM_CONSTANT(DEVICE_CONNECTION_TYPE_RELAY_SERVER);
    BIND_ENUM_CONSTANT(DEVICE_CONNECTION_TYPE_DIRECT_PEER_CONNECTION);
}

} // namespace godot