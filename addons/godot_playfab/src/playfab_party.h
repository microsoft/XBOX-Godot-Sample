#ifndef GODOT_PLAYFAB_PARTY_H
#define GODOT_PLAYFAB_PARTY_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <deque>
#include <functional>
#include <map>
#include <vector>

#include <godot_cpp/classes/multiplayer_peer.hpp>
#include <godot_cpp/classes/multiplayer_peer_extension.hpp>
#include <godot_cpp/classes/ref.hpp>
#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/char_string.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/packed_int32_array.hpp>
#include <godot_cpp/variant/packed_string_array.hpp>
#include <godot_cpp/variant/string.hpp>

#include <XTaskQueue.h>
#include <playfab/core/PFEntity.h>

namespace Party {
class PartyChatControl;
class PartyEndpoint;
class PartyLocalChatControl;
class PartyLocalEndpoint;
class PartyLocalUser;
class PartyNetwork;
enum class PartyStateChangeResult;
struct PartyStateChange;
struct PartyNetworkDescriptor;
}

namespace godot {

class PlayFab;
class PlayFabParty;
class PlayFabPartyChat;
class PlayFabPartyChatControl;
class PlayFabPartyChatMessage;
class PlayFabPartyChatStateChange;
class PlayFabPartyMember;
class PlayFabPartyNetwork;
class PlayFabPartyNetworkStateChange;
class PlayFabPartyPeer;
class PlayFabPartyTextToSpeechProfile;
class PlayFabPendingSignal;
class PlayFabResult;
class PlayFabRuntime;
class PlayFabUser;

class PlayFabPartyConfig : public RefCounted {
    GDCLASS(PlayFabPartyConfig, RefCounted);

    int64_t m_max_players = 8;
    int64_t m_direct_peer_connectivity = 0;
    String m_invitation_id;
    bool m_enable_voice_chat = true;
    bool m_enable_text_chat = true;
    bool m_enable_transcription = false;
    bool m_enable_translation = false;
    String m_language;
    String m_audio_input;
    String m_audio_output;
    int64_t m_audio_device_default_mode = 0;

protected:
    static void _bind_methods();

public:
    enum AudioDeviceDefaultMode : int64_t {
        AUDIO_DEVICE_DEFAULT_AUTO = 0,
        AUDIO_DEVICE_DEFAULT_SYSTEM = 1,
        AUDIO_DEVICE_DEFAULT_PLATFORM_USER = 2,
    };

    int64_t get_max_players() const;
    void set_max_players(int64_t p_max_players);
    int64_t get_direct_peer_connectivity() const;
    void set_direct_peer_connectivity(int64_t p_direct_peer_connectivity);
    String get_invitation_id() const;
    void set_invitation_id(const String &p_invitation_id);
    bool is_voice_chat_enabled() const;
    void set_voice_chat_enabled(bool p_enabled);
    bool is_text_chat_enabled() const;
    void set_text_chat_enabled(bool p_enabled);
    bool is_transcription_enabled() const;
    void set_transcription_enabled(bool p_enabled);
    bool is_translation_enabled() const;
    void set_translation_enabled(bool p_enabled);
    String get_language() const;
    void set_language(const String &p_language);
    String get_audio_input() const;
    void set_audio_input(const String &p_audio_input);
    String get_audio_output() const;
    void set_audio_output(const String &p_audio_output);
    int64_t get_audio_device_default_mode() const;
    void set_audio_device_default_mode(int64_t p_mode);
};

// Per-message options for PlayFabPartyChat.send_text_async(). PlayFab Party has
// no per-message language or translation target: the sender's language comes
// from PartyLocalChatControl::SetLanguage() (PlayFabPartyChat.set_language_async)
// and translation is a *receiver* setting (set_text_chat_options_async with
// TEXT_CHAT_OPTION_TRANSLATE_TO_LOCAL_LANGUAGE). What Party does carry per
// message is an opaque application data blob, which is what `metadata` maps to.
class PlayFabPartyTextMessageConfig : public RefCounted {
    GDCLASS(PlayFabPartyTextMessageConfig, RefCounted);

    Dictionary m_metadata;

protected:
    static void _bind_methods();

public:
    Dictionary get_metadata() const;
    void set_metadata(const Dictionary &p_metadata);
};

// A voice font available to PartyLocalChatControl::SynthesizeTextToSpeech().
// Instances are snapshots captured when
// PlayFabPartyChat.populate_text_to_speech_profiles_async() completes.
class PlayFabPartyTextToSpeechProfile : public RefCounted {
    GDCLASS(PlayFabPartyTextToSpeechProfile, RefCounted);

    String m_identifier;
    String m_name;
    String m_language_code;
    int64_t m_gender = 0;

protected:
    static void _bind_methods();

public:
    void set_values(const String &p_identifier, const String &p_name, const String &p_language_code, int64_t p_gender);

    String get_identifier() const;
    String get_name() const;
    String get_language_code() const;
    int64_t get_gender() const;
};

class PlayFabPartyMember : public RefCounted {
    GDCLASS(PlayFabPartyMember, RefCounted);

    int64_t m_peer_id = 0;
    Dictionary m_entity_key;
    Ref<PlayFabUser> m_user;
    bool m_local = false;

protected:
    static void _bind_methods();

public:
    void set_snapshot(int64_t p_peer_id, const Dictionary &p_entity_key, const Ref<PlayFabUser> &p_user, bool p_local);

    int64_t get_peer_id() const;
    Dictionary get_entity_key() const;
    Ref<PlayFabUser> get_user() const;
    bool is_local_member() const;
};

class PlayFabPartyChatMessage : public RefCounted {
    GDCLASS(PlayFabPartyChatMessage, RefCounted);

    Ref<PlayFabPartyChatControl> m_sender;
    Dictionary m_sender_entity_key;
    Array m_targets;
    String m_text;
    String m_original_text;
    String m_language_code;
    String m_translated_text;
    bool m_transcription = false;
    int64_t m_timestamp = 0;
    int64_t m_options = 0;
    Dictionary m_metadata;

protected:
    static void _bind_methods();

public:
    void set_values(
            const Ref<PlayFabPartyChatControl> &p_sender,
            const Dictionary &p_sender_entity_key,
            const Array &p_targets,
            const String &p_text,
            const String &p_language_code,
            const String &p_translated_text,
            bool p_transcription,
            int64_t p_timestamp,
            const Dictionary &p_metadata,
            const String &p_original_text = String(),
            int64_t p_options = 0);

    Ref<PlayFabPartyChatControl> get_sender() const;
    Dictionary get_sender_entity_key() const;
    Array get_targets() const;
    String get_text() const;
    String get_original_text() const;
    String get_language_code() const;
    String get_translated_text() const;
    bool is_transcription() const;
    int64_t get_timestamp() const;
    int64_t get_options() const;
    Dictionary get_metadata() const;
};

class PlayFabPartyChatStateChange : public RefCounted {
    GDCLASS(PlayFabPartyChatStateChange, RefCounted);

    int64_t m_kind = 0;
    Ref<PlayFabPartyChatControl> m_chat_control;
    Ref<PlayFabResult> m_result;
    String m_reason;

protected:
    static void _bind_methods();

public:
    void set_values(
            int64_t p_kind,
            const Ref<PlayFabPartyChatControl> &p_chat_control,
            const Ref<PlayFabResult> &p_result,
            const String &p_reason);

    int64_t get_kind() const;
    Ref<PlayFabPartyChatControl> get_chat_control() const;
    Ref<PlayFabResult> get_result() const;
    String get_reason() const;
};

class PlayFabPartyChatControl : public RefCounted {
    GDCLASS(PlayFabPartyChatControl, RefCounted);

    friend class PlayFabParty;
    friend class PlayFabPartyNetwork;
    friend class PlayFabPartyPeer;

    PlayFabParty *m_owner = nullptr;
    Party::PartyChatControl *m_native_handle = nullptr;
    String m_id;
    Ref<PlayFabUser> m_user;
    bool m_voice_enabled = false;
    bool m_text_enabled = false;
    bool m_transcription_enabled = false;
    bool m_local = false;
    // Persisted UTF-8 device identifiers or XUIDs backing audio device selection.
    // PartyLocalChatControl::SetAudioInput()/SetAudioOutput() take the device-id
    // context by pointer and complete asynchronously, so the backing memory must
    // outlive the call. The chat control wrapper owns its own selection now that
    // chat-control lifetime is decoupled from any single network (Phase C).
    CharString m_audio_input_device_id;
    CharString m_audio_output_device_id;
    // Last reported audio device states, refreshed from
    // PartyLocalChatAudioInputChanged / PartyLocalChatAudioOutputChanged. Party
    // reports device initialization failures (device removed, consent denied,
    // already in use) only through those state changes, so they are cached here
    // for polling instead of being lost to a log line. 0 ==
    // PlayFabParty.AUDIO_INPUT_STATE_NO_INPUT / AUDIO_OUTPUT_STATE_NO_OUTPUT
    // (PlayFabParty's enums are declared below this class).
    int64_t m_audio_input_state = 0;
    int64_t m_audio_output_state = 0;
    // Snapshot of PartyLocalChatControl::GetAvailableTextToSpeechProfiles()
    // taken when PopulateAvailableTextToSpeechProfilesCompleted arrives.
    Array m_text_to_speech_profiles;

protected:
    static void _bind_methods();

public:
    void attach(PlayFabParty *p_owner, Party::PartyChatControl *p_handle, bool p_local);
    void set_snapshot(
            const String &p_id,
            const Ref<PlayFabUser> &p_user,
            bool p_voice_enabled,
            bool p_text_enabled,
            bool p_transcription_enabled,
            bool p_local);
    Party::PartyChatControl *get_native_handle() const;
    void detach_native();

    String get_id() const;
    Ref<PlayFabUser> get_user() const;
    bool is_voice_enabled() const;
    bool is_text_enabled() const;
    bool is_transcription_enabled() const;
    bool is_local() const;

    Signal send_text_async(const Array &p_targets, const String &p_message, const Ref<PlayFabPartyTextMessageConfig> &p_config = Ref<PlayFabPartyTextMessageConfig>());
    Signal set_permissions_async(const Ref<PlayFabPartyChatControl> &p_target, int64_t p_permissions);
    Signal set_audio_muted_async(const Ref<PlayFabPartyChatControl> &p_target, bool p_muted);
    Signal set_text_muted_async(const Ref<PlayFabPartyChatControl> &p_target, bool p_muted);
    Signal destroy_async();

    // --- Chat indicators (poll these; Party raises no state change for them).
    // Party recomputes both indicators continuously from the live audio
    // pipeline, so a UI "who is talking" element should sample them each frame
    // (or on a timer) rather than wait for an event.
    //
    // get_local_chat_indicator() answers "what is *this* local control doing"
    // and is only meaningful on a local control.
    // get_chat_indicator() answers "what does the local control hear from this
    // control" and is only meaningful on a remote control.
    int64_t get_local_chat_indicator() const;
    int64_t get_chat_indicator() const;

    // --- Local audio device state / selection readback.
    int64_t get_audio_input_state() const;
    int64_t get_audio_output_state() const;
    int64_t get_audio_input_selection_type() const;
    int64_t get_audio_output_selection_type() const;
    String get_audio_input_device_id() const;
    String get_audio_output_device_id() const;

    // --- Local capture mute (push-to-talk). Distinct from the incoming-audio
    // mute applied to a remote target by set_audio_muted_async().
    bool is_audio_input_muted() const;
    Signal set_audio_input_muted_async(bool p_muted);

    // --- Per-target render volume, 0.0 (silent) to 1.0 (full).
    float get_audio_render_volume(const Ref<PlayFabPartyChatControl> &p_target) const;
    Signal set_audio_render_volume_async(const Ref<PlayFabPartyChatControl> &p_target, double p_volume);

    int64_t get_audio_encoder_bitrate() const;
    Signal set_audio_encoder_bitrate_async(int64_t p_bitrate);

    int64_t get_voice_audio_options() const;
    Signal set_voice_audio_options_async(int64_t p_options);

    // --- Language, transcription, and text-chat options. These drive whether
    // PartyVoiceChatTranscriptionReceived / translated chat text are produced
    // at all; without them transcription and translation never run.
    String get_language() const;
    Signal set_language_async(const String &p_language_code);
    int64_t get_transcription_options() const;
    Signal set_transcription_options_async(int64_t p_options);
    int64_t get_text_chat_options() const;
    Signal set_text_chat_options_async(int64_t p_options);

    // --- Readback for state previously pushed with set_*_async().
    int64_t get_permissions(const Ref<PlayFabPartyChatControl> &p_target) const;
    bool is_audio_muted(const Ref<PlayFabPartyChatControl> &p_target) const;
    bool is_text_muted(const Ref<PlayFabPartyChatControl> &p_target) const;

    // --- Text to speech.
    Signal populate_text_to_speech_profiles_async();
    Array get_text_to_speech_profiles() const;
    Ref<PlayFabPartyTextToSpeechProfile> get_text_to_speech_profile(int64_t p_type) const;
    Signal set_text_to_speech_profile_async(int64_t p_type, const String &p_profile_id);
    Signal synthesize_text_to_speech_async(int64_t p_type, const String &p_text);
};

// Public chat surface, reached as PlayFab.party.get_chat(). Chat is meshed by
// the Party SDK (every endpoint sees every chat control), so it is decoupled
// from the host-star transport peer ids modeled by PlayFabPartyPeer. All chat
// addressing here is by PlayFab entity key ({ "id", "type" } Dictionary), and
// it surfaces every remote chat control in the network — an empty-target
// send_text_async() reaches everyone connected to the party network.
class PlayFabPartyChat : public RefCounted {
    GDCLASS(PlayFabPartyChat, RefCounted);

    friend class PlayFabParty;

    PlayFabParty *m_owner = nullptr;
    Array m_chat_controls;

    // Resolves the local PartyLocalChatControl used to originate sends and
    // permission/mute changes. The sample owns a single network, so this
    // returns the first tracked network's local chat control.
    Party::PartyLocalChatControl *_local_native_chat_control() const;

    // Resolves the local chat-control wrapper every per-user convenience method
    // below delegates to: the named user's control, or the first tracked local
    // control when p_user is null. Since Phase C a local chat control exists
    // independently of any network, so this does not require a joined network.
    Ref<PlayFabPartyChatControl> _resolve_local_control(const Ref<PlayFabUser> &p_user) const;

protected:
    static void _bind_methods();

public:
    void set_owner(PlayFabParty *p_owner);
    void clear();
    void track(const Ref<PlayFabPartyChatControl> &p_chat_control);
    void untrack(const Ref<PlayFabPartyChatControl> &p_chat_control);

    Ref<PlayFabPartyChatControl> get_local_chat_control(const Ref<PlayFabUser> &p_user) const;
    Array get_chat_controls() const;

    // Entity keys of every remote chat control currently in the mesh.
    Array get_remote_entity_keys() const;
    // Wrapper for the chat control owned by the given entity key (local or
    // remote), or null when no chat control with that entity key is tracked.
    Ref<PlayFabPartyChatControl> get_chat_control(const Dictionary &p_entity_key) const;

    Signal send_text_async(const String &p_message, const Array &p_target_entity_keys = Array(), const Ref<PlayFabPartyTextMessageConfig> &p_config = Ref<PlayFabPartyTextMessageConfig>());
    Signal set_chat_permissions_async(const Dictionary &p_entity_key, int64_t p_permissions);
    Signal set_audio_muted_async(const Dictionary &p_entity_key, bool p_muted);
    Signal set_text_muted_async(const Dictionary &p_entity_key, bool p_muted);

    // Explicitly create the calling local user's chat control, configured from
    // p_config (audio in/out devices and the voice/text/transcription flags),
    // decoupled from any network join (Phase C). A user keeps a single chat
    // control reused across networks; subsequent network joins for this user
    // connect this control automatically. Idempotent: a second create for an
    // existing control resolves with the existing control. The completed signal
    // carries the PlayFabPartyChatControl on success.
    Signal create_local_chat_control_async(const Ref<PlayFabUser> &p_user, const Ref<PlayFabPartyConfig> &p_config = Ref<PlayFabPartyConfig>());
    // Explicitly destroy the calling local user's chat control. Idempotent: a
    // no-op success when the user has no chat control.
    Signal destroy_local_chat_control_async(const Ref<PlayFabUser> &p_user);

    // --- Chat indicators. Poll these; PlayFab Party raises no state change
    // when an indicator flips, so a "who is talking" UI should sample them on a
    // frame or timer tick. All three are cheap synchronous SDK reads.
    //
    // get_local_chat_indicator() -> PlayFabParty.LocalChatIndicator for the
    // local user's own capture pipeline (silent / talking / input muted / no
    // input device).
    int64_t get_local_chat_indicator(const Ref<PlayFabUser> &p_user = Ref<PlayFabUser>()) const;
    // get_chat_indicator() -> PlayFabParty.ChatIndicator describing what the
    // local control currently hears from the given remote entity.
    int64_t get_chat_indicator(const Dictionary &p_entity_key, const Ref<PlayFabUser> &p_user = Ref<PlayFabUser>()) const;
    // One entry per remote chat control:
    // { "entity_key": { "id", "type" }, "indicator": PlayFabParty.ChatIndicator }.
    Array get_chat_indicators(const Ref<PlayFabUser> &p_user = Ref<PlayFabUser>()) const;

    // --- Local capture mute (push-to-talk), distinct from the per-target
    // incoming mute applied by set_audio_muted_async().
    bool is_audio_input_muted(const Ref<PlayFabUser> &p_user = Ref<PlayFabUser>()) const;
    Signal set_audio_input_muted_async(bool p_muted, const Ref<PlayFabUser> &p_user = Ref<PlayFabUser>());

    // --- Per-remote render volume, 0.0 (silent) to 1.0 (full).
    float get_audio_render_volume(const Dictionary &p_entity_key, const Ref<PlayFabUser> &p_user = Ref<PlayFabUser>()) const;
    Signal set_audio_render_volume_async(const Dictionary &p_entity_key, double p_volume, const Ref<PlayFabUser> &p_user = Ref<PlayFabUser>());

    // --- Readback for state pushed with set_chat_permissions_async() /
    // set_audio_muted_async() / set_text_muted_async().
    int64_t get_chat_permissions(const Dictionary &p_entity_key, const Ref<PlayFabUser> &p_user = Ref<PlayFabUser>()) const;
    bool is_audio_muted(const Dictionary &p_entity_key, const Ref<PlayFabUser> &p_user = Ref<PlayFabUser>()) const;
    bool is_text_muted(const Dictionary &p_entity_key, const Ref<PlayFabUser> &p_user = Ref<PlayFabUser>()) const;

    // --- Language / transcription / translation. Transcription and translation
    // do not run at all unless these options are set (PlayFabPartyConfig's
    // enable_transcription / enable_translation apply them at chat-control
    // creation; these let a game change them later).
    String get_language(const Ref<PlayFabUser> &p_user = Ref<PlayFabUser>()) const;
    Signal set_language_async(const String &p_language_code, const Ref<PlayFabUser> &p_user = Ref<PlayFabUser>());
    int64_t get_transcription_options(const Ref<PlayFabUser> &p_user = Ref<PlayFabUser>()) const;
    Signal set_transcription_options_async(int64_t p_options, const Ref<PlayFabUser> &p_user = Ref<PlayFabUser>());
    int64_t get_text_chat_options(const Ref<PlayFabUser> &p_user = Ref<PlayFabUser>()) const;
    Signal set_text_chat_options_async(int64_t p_options, const Ref<PlayFabUser> &p_user = Ref<PlayFabUser>());

    // --- Voice encoder / processing options.
    int64_t get_audio_encoder_bitrate(const Ref<PlayFabUser> &p_user = Ref<PlayFabUser>()) const;
    Signal set_audio_encoder_bitrate_async(int64_t p_bitrate, const Ref<PlayFabUser> &p_user = Ref<PlayFabUser>());
    int64_t get_voice_audio_options(const Ref<PlayFabUser> &p_user = Ref<PlayFabUser>()) const;
    Signal set_voice_audio_options_async(int64_t p_options, const Ref<PlayFabUser> &p_user = Ref<PlayFabUser>());

    // --- Audio device state. Poll after create_local_chat_control_async() to
    // detect a missing microphone, denied consent, or a device already in use.
    int64_t get_audio_input_state(const Ref<PlayFabUser> &p_user = Ref<PlayFabUser>()) const;
    int64_t get_audio_output_state(const Ref<PlayFabUser> &p_user = Ref<PlayFabUser>()) const;

    // --- Text to speech. populate_text_to_speech_profiles_async() must complete
    // before get_text_to_speech_profiles() returns anything.
    Signal populate_text_to_speech_profiles_async(const Ref<PlayFabUser> &p_user = Ref<PlayFabUser>());
    Array get_text_to_speech_profiles(const Ref<PlayFabUser> &p_user = Ref<PlayFabUser>()) const;
    Ref<PlayFabPartyTextToSpeechProfile> get_text_to_speech_profile(int64_t p_type, const Ref<PlayFabUser> &p_user = Ref<PlayFabUser>()) const;
    Signal set_text_to_speech_profile_async(int64_t p_type, const String &p_profile_id, const Ref<PlayFabUser> &p_user = Ref<PlayFabUser>());
    Signal synthesize_text_to_speech_async(int64_t p_type, const String &p_text, const Ref<PlayFabUser> &p_user = Ref<PlayFabUser>());
};

class PlayFabPartyNetworkStateChange : public RefCounted {
    GDCLASS(PlayFabPartyNetworkStateChange, RefCounted);

    int64_t m_kind = 0;
    Ref<PlayFabPartyNetwork> m_network;
    Ref<PlayFabResult> m_result;
    Ref<PlayFabUser> m_user;
    int64_t m_peer_id = 0;
    int64_t m_state = 0;
    String m_reason;

protected:
    static void _bind_methods();

public:
    void set_values(
            int64_t p_kind,
            const Ref<PlayFabPartyNetwork> &p_network,
            const Ref<PlayFabResult> &p_result,
            const Ref<PlayFabUser> &p_user,
            int64_t p_peer_id,
            int64_t p_state,
            const String &p_reason);

    int64_t get_kind() const;
    Ref<PlayFabPartyNetwork> get_network() const;
    Ref<PlayFabResult> get_result() const;
    Ref<PlayFabUser> get_user() const;
    int64_t get_peer_id() const;
    int64_t get_state() const;
    String get_reason() const;
};

class PlayFabPartyNetwork : public RefCounted {
    GDCLASS(PlayFabPartyNetwork, RefCounted);

    friend class PlayFabParty;
    friend class PlayFabPartyPeer;

    PlayFabParty *m_owner = nullptr;
    Party::PartyNetwork *m_native_network = nullptr;
    Party::PartyLocalUser *m_native_local_user = nullptr;
    Party::PartyLocalEndpoint *m_native_local_endpoint = nullptr;
    Party::PartyLocalChatControl *m_native_local_chat_control = nullptr;
    String m_network_id;
    String m_descriptor;
    int64_t m_state = 0;
    Ref<PlayFabUser> m_local_user;
    Ref<PlayFabPartyPeer> m_local_peer;
    Ref<PlayFabPartyChatControl> m_local_chat_control;
    bool m_host = false;
    bool m_established = false;
    // Remembered failure result from PartyNetworkDestroyed so that any
    // in-flight join-chain *Completed handler can surface the real reason
    // the network died instead of a generic "Network destroyed during join."
    // string. Cleared on attach_native().
    Ref<PlayFabResult> m_destroyed_result;

protected:
    static void _bind_methods();

public:
    void set_owner(PlayFabParty *p_owner);
    void set_snapshot(
            const String &p_network_id,
            const String &p_descriptor,
            int64_t p_state,
            const Ref<PlayFabUser> &p_local_user,
            const Ref<PlayFabPartyPeer> &p_local_peer,
            const Ref<PlayFabPartyChatControl> &p_local_chat_control,
            bool p_host);
    void set_state_value(int64_t p_state);
    void set_descriptor(const String &p_descriptor);
    void set_network_id(const String &p_network_id);

    void attach_native(
            Party::PartyNetwork *p_network,
            Party::PartyLocalUser *p_local_user,
            Party::PartyLocalEndpoint *p_local_endpoint,
            Party::PartyLocalChatControl *p_local_chat_control);
    void detach_native();

    Party::PartyNetwork *get_native_handle() const;
    Party::PartyLocalUser *get_native_local_user() const;
    Party::PartyLocalEndpoint *get_native_local_endpoint() const;
    Party::PartyLocalChatControl *get_native_local_chat_control() const;

    String get_network_id() const;
    String get_descriptor() const;
    int64_t get_state() const;
    Ref<PlayFabUser> get_local_user() const;
    Ref<PlayFabPartyPeer> get_local_peer() const;
    Ref<PlayFabPartyChatControl> get_local_chat_control() const;
    bool is_host_network() const;

    // Transport telemetry for this network. p_statistics is a list of
    // PlayFabParty.NetworkStatistic values; an empty array requests every
    // statistic. Returns { statistic_id: value } and an empty Dictionary when
    // the network is not attached.
    Dictionary get_statistics(const PackedInt32Array &p_statistics = PackedInt32Array()) const;
    // Transport telemetry between the local endpoint and the remote endpoint
    // for p_peer_id. p_statistics is a list of PlayFabParty.EndpointStatistic
    // values; an empty array requests every statistic. Returns a PlayFabResult
    // whose data is { statistic_key: value } on success. Errors are explicit:
    // invalid statistic, detached network, local peer id, or unknown peer.
    Ref<PlayFabResult> get_peer_statistics(int64_t p_peer_id, const PackedInt32Array &p_statistics = PackedInt32Array()) const;
    // PlayFabParty.DeviceConnectionType for the device backing p_peer_id:
    // whether traffic to that peer is relayed through the Party cloud relay or
    // travels over a direct peer-to-peer connection. Returns
    // DEVICE_CONNECTION_TYPE_RELAY_SERVER when the peer is unknown.
    int64_t get_device_connection_type(int64_t p_peer_id) const;

    Signal leave_async();
};

class PlayFabPartyPeer : public MultiplayerPeerExtension {
    GDCLASS(PlayFabPartyPeer, MultiplayerPeerExtension);

    friend class PlayFabParty;
    friend class PlayFabPartyNetwork;

public:
    struct PeerRecord {
        Party::PartyEndpoint *endpoint = nullptr;
        Dictionary entity_key;
    };

    struct InboundPacket {
        int32_t source_peer = 0;
        int32_t channel = 0;
        MultiplayerPeer::TransferMode mode = MultiplayerPeer::TRANSFER_MODE_RELIABLE;
        PackedByteArray payload;
    };

private:
    Ref<PlayFabPartyNetwork> m_network;
    int32_t m_transfer_channel = 0;
    MultiplayerPeer::TransferMode m_transfer_mode = MultiplayerPeer::TRANSFER_MODE_RELIABLE;
    int32_t m_target_peer = MultiplayerPeer::TARGET_PEER_BROADCAST;
    bool m_refusing_new_connections = false;
    MultiplayerPeer::ConnectionStatus m_connection_status = MultiplayerPeer::CONNECTION_DISCONNECTED;
    int32_t m_unique_id = 0;
    int32_t m_next_assigned_peer_id = 2;
    PackedByteArray m_current_packet;
    int32_t m_current_packet_peer = 0;
    int32_t m_current_packet_channel = 0;
    MultiplayerPeer::TransferMode m_current_packet_mode = MultiplayerPeer::TRANSFER_MODE_RELIABLE;
    std::deque<InboundPacket> m_inbound;
    std::map<int32_t, PeerRecord> m_peer_records;

protected:
    static void _bind_methods();

public:
    void set_network(const Ref<PlayFabPartyNetwork> &p_network);
    void set_unique_id(int32_t p_unique_id);
    void set_connection_status(MultiplayerPeer::ConnectionStatus p_status);

    int32_t allocate_peer_id();
    bool register_peer(int32_t p_peer_id, Party::PartyEndpoint *p_endpoint, const Dictionary &p_entity_key);
    // Splits register_peer's "add to records" from "emit Godot signal" so a
    // caller can insert the record BEFORE the GDScript await resumes (so
    // _put_packet has a target the moment _attach_network fires its first
    // rpc) but emit peer_connected only AFTER multiplayer.multiplayer_peer
    // has been assigned (so Godot's MultiplayerAPI captures the signal and
    // adds the peer to its internal connected set). Required by the
    // handshake-resolve fix in _resolve_handshake_assignment.
    bool insert_peer_record(int32_t p_peer_id, Party::PartyEndpoint *p_endpoint, const Dictionary &p_entity_key);
    void emit_peer_connected(int32_t p_peer_id);
    void update_peer_endpoint(int32_t p_peer_id, Party::PartyEndpoint *p_endpoint);
    void unregister_peer(int32_t p_peer_id);
    void unregister_endpoint(Party::PartyEndpoint *p_endpoint);
    int32_t find_peer_by_endpoint(Party::PartyEndpoint *p_endpoint) const;
    int32_t find_peer_by_entity_key(const Dictionary &p_entity_key) const;
    Party::PartyEndpoint *get_peer_endpoint(int32_t p_peer_id) const;
    void enqueue_inbound(int32_t p_source_peer, int32_t p_channel, MultiplayerPeer::TransferMode p_mode, const PackedByteArray &p_payload);
    void emit_network_error(const Ref<PlayFabResult> &p_result);

    Ref<PlayFabPartyNetwork> get_network() const;
    Ref<PlayFabUser> get_local_user() const;
    String get_descriptor() const;
    Dictionary get_peer_entity_key(int64_t p_peer_id) const;
    Ref<PlayFabPartyMember> get_peer_member(int64_t p_peer_id) const;
    Array get_peers() const;

    void close_with_reason(const String &p_reason = String());

    Error _get_packet(const uint8_t **r_buffer, int32_t *r_buffer_size) override;
    Error _put_packet(const uint8_t *p_buffer, int32_t p_buffer_size) override;
    int32_t _get_available_packet_count() const override;
    int32_t _get_max_packet_size() const override;
    PackedByteArray _get_packet_script() override;
    Error _put_packet_script(const PackedByteArray &p_buffer) override;
    int32_t _get_packet_channel() const override;
    MultiplayerPeer::TransferMode _get_packet_mode() const override;
    void _set_transfer_channel(int32_t p_channel) override;
    int32_t _get_transfer_channel() const override;
    void _set_transfer_mode(MultiplayerPeer::TransferMode p_mode) override;
    MultiplayerPeer::TransferMode _get_transfer_mode() const override;
    void _set_target_peer(int32_t p_peer) override;
    int32_t _get_packet_peer() const override;
    bool _is_server() const override;
    void _poll() override;
    void _close() override;
    void _disconnect_peer(int32_t p_peer, bool p_force) override;
    int32_t _get_unique_id() const override;
    void _set_refuse_new_connections(bool p_enable) override;
    bool _is_refusing_new_connections() const override;
    bool _is_server_relay_supported() const override;
    MultiplayerPeer::ConnectionStatus _get_connection_status() const override;
};

class PlayFabParty : public RefCounted {
    GDCLASS(PlayFabParty, RefCounted);

    friend class PlayFabPartyChatControl;
    friend class PlayFabPartyChat;
    friend class PlayFabPartyNetwork;
    friend class PlayFabPartyPeer;

public:
    enum DirectPeerConnectivity : int64_t {
        DIRECT_PEER_CONNECTIVITY_NONE = 0,
        DIRECT_PEER_CONNECTIVITY_SAME_PLATFORM_TYPE = 1,
        DIRECT_PEER_CONNECTIVITY_DIFFERENT_PLATFORM_TYPE = 2,
        DIRECT_PEER_CONNECTIVITY_ANY_PLATFORM_TYPE = 3,
        DIRECT_PEER_CONNECTIVITY_SAME_ENTITY_LOGIN_PROVIDER = 4,
        DIRECT_PEER_CONNECTIVITY_DIFFERENT_ENTITY_LOGIN_PROVIDER = 8,
        DIRECT_PEER_CONNECTIVITY_ANY_ENTITY_LOGIN_PROVIDER = 12,
        DIRECT_PEER_CONNECTIVITY_ANY = 15,
        DIRECT_PEER_CONNECTIVITY_ONLY_SERVERS = 16,
    };

    enum NetworkState : int64_t {
        NETWORK_STATE_CREATING = 0,
        NETWORK_STATE_CONNECTING = 1,
        NETWORK_STATE_AUTHENTICATING = 2,
        NETWORK_STATE_CONNECTED = 3,
        NETWORK_STATE_DISCONNECTING = 4,
        NETWORK_STATE_DISCONNECTED = 5,
        NETWORK_STATE_FAILED = 6,
    };

    enum ChatPermission : int64_t {
        CHAT_PERMISSION_NONE = 0,
        CHAT_PERMISSION_SEND_AUDIO = 1,
        CHAT_PERMISSION_RECEIVE_AUDIO = 2,
        CHAT_PERMISSION_RECEIVE_TEXT = 4,
    };

    enum NetworkStateChangeKind : int64_t {
        NETWORK_CHANGE_STATE = 1,
        NETWORK_CHANGE_PEER_JOINED = 2,
        NETWORK_CHANGE_PEER_LEFT = 3,
        NETWORK_CHANGE_DESCRIPTOR_UPDATED = 4,
        NETWORK_CHANGE_DESTROYED = 5,
        NETWORK_CHANGE_ERROR = 6,
    };

    enum ChatStateChangeKind : int64_t {
        CHAT_CHANGE_CREATED = 1,
        CHAT_CHANGE_DESTROYED = 2,
        CHAT_CHANGE_PERMISSIONS_CHANGED = 3,
        CHAT_CHANGE_MUTED_CHANGED = 4,
    };

    // What the local user's own capture pipeline is doing right now. Poll via
    // PlayFabPartyChat.get_local_chat_indicator(); Party raises no state change
    // when this flips. Values match PartyLocalChatControlChatIndicator.
    enum LocalChatIndicator : int64_t {
        LOCAL_CHAT_INDICATOR_SILENT = 0,
        LOCAL_CHAT_INDICATOR_TALKING = 1,
        LOCAL_CHAT_INDICATOR_AUDIO_INPUT_MUTED = 2,
        LOCAL_CHAT_INDICATOR_NO_AUDIO_INPUT = 3,
    };

    // What the local chat control currently hears from a remote chat control.
    // Poll via PlayFabPartyChat.get_chat_indicator(). Values match
    // PartyChatControlChatIndicator.
    enum ChatIndicator : int64_t {
        CHAT_INDICATOR_SILENT = 0,
        CHAT_INDICATOR_TALKING = 1,
        CHAT_INDICATOR_INCOMING_VOICE_DISABLED = 2,
        CHAT_INDICATOR_INCOMING_COMMUNICATIONS_MUTED = 3,
        CHAT_INDICATOR_NO_REMOTE_INPUT = 4,
        CHAT_INDICATOR_REMOTE_AUDIO_INPUT_MUTED = 5,
    };

    enum AudioInputState : int64_t {
        AUDIO_INPUT_STATE_NO_INPUT = 0,
        AUDIO_INPUT_STATE_INITIALIZED = 1,
        AUDIO_INPUT_STATE_NOT_FOUND = 2,
        AUDIO_INPUT_STATE_USER_CONSENT_DENIED = 3,
        AUDIO_INPUT_STATE_UNSUPPORTED_FORMAT = 4,
        AUDIO_INPUT_STATE_ALREADY_IN_USE = 5,
        AUDIO_INPUT_STATE_UNKNOWN_ERROR = 6,
    };

    enum AudioOutputState : int64_t {
        AUDIO_OUTPUT_STATE_NO_OUTPUT = 0,
        AUDIO_OUTPUT_STATE_INITIALIZED = 1,
        AUDIO_OUTPUT_STATE_NOT_FOUND = 2,
        AUDIO_OUTPUT_STATE_UNSUPPORTED_FORMAT = 3,
        AUDIO_OUTPUT_STATE_ALREADY_IN_USE = 4,
        AUDIO_OUTPUT_STATE_UNKNOWN_ERROR = 5,
    };

    enum AudioDeviceSelectionType : int64_t {
        AUDIO_DEVICE_SELECTION_NONE = 0,
        AUDIO_DEVICE_SELECTION_SYSTEM_DEFAULT = 1,
        AUDIO_DEVICE_SELECTION_PLATFORM_USER_DEFAULT = 2,
        AUDIO_DEVICE_SELECTION_MANUAL = 3,
    };

    enum VoiceAudioOptions : int64_t {
        VOICE_AUDIO_OPTION_NONE = 0,
        VOICE_AUDIO_OPTION_NOISE_SUPPRESSION = 1,
    };

    // Bit flags controlling which chat controls get transcribed. Transcription
    // is off by default: without at least one of these set, PlayFab Party never
    // produces a transcription_received signal.
    enum TranscriptionOptions : int64_t {
        TRANSCRIPTION_OPTION_NONE = 0,
        TRANSCRIPTION_OPTION_TRANSCRIBE_SELF = 1,
        TRANSCRIPTION_OPTION_TRANSCRIBE_MATCHING_LANGUAGES = 2,
        TRANSCRIPTION_OPTION_TRANSCRIBE_NON_MATCHING_LANGUAGES = 4,
        TRANSCRIPTION_OPTION_DISABLE_HYPOTHESIS_PHRASES = 8,
        TRANSCRIPTION_OPTION_TRANSLATE_TO_LOCAL_LANGUAGE = 16,
        TRANSCRIPTION_OPTION_DISABLE_PROFANITY_MASKING = 32,
        TRANSCRIPTION_OPTION_TRANSCRIBE_SELF_REGARDLESS_OF_NETWORK_STATE = 64,
    };

    // Bit flags applied to *incoming* text chat on the receiving control.
    // Translation is a receiver-side setting in PlayFab Party: without
    // TEXT_CHAT_OPTION_TRANSLATE_TO_LOCAL_LANGUAGE,
    // PlayFabPartyChatMessage.translated_text always equals `text`.
    enum TextChatOptions : int64_t {
        TEXT_CHAT_OPTION_NONE = 0,
        TEXT_CHAT_OPTION_TRANSLATE_TO_LOCAL_LANGUAGE = 1,
        TEXT_CHAT_OPTION_FILTER_OFFENSIVE_TEXT = 2,
    };

    // Flags on a received PlayFabPartyChatMessage describing filtering Party
    // applied to it.
    enum ChatMessageOptions : int64_t {
        CHAT_MESSAGE_OPTION_NONE = 0,
        CHAT_MESSAGE_OPTION_FILTERED_OFFENSIVE_TERMS = 1,
        CHAT_MESSAGE_OPTION_FILTERED_ENTIRE_MESSAGE = 2,
        CHAT_MESSAGE_OPTION_FILTERED_DUE_TO_ERROR = 4,
    };

    enum SynthesizeTextToSpeechType : int64_t {
        TEXT_TO_SPEECH_TYPE_NARRATION = 0,
        TEXT_TO_SPEECH_TYPE_VOICE_CHAT = 1,
    };

    enum Gender : int64_t {
        GENDER_NEUTRAL = 0,
        GENDER_FEMALE = 1,
        GENDER_MALE = 2,
    };

    // Keys accepted by PlayFabPartyNetwork.get_statistics(); values match
    // PartyNetworkStatistic.
    enum NetworkStatistic : int64_t {
        NETWORK_STATISTIC_AVERAGE_RELAY_SERVER_ROUND_TRIP_LATENCY_MS = 0,
        NETWORK_STATISTIC_SENT_PROTOCOL_PACKETS = 1,
        NETWORK_STATISTIC_SENT_PROTOCOL_BYTES = 2,
        NETWORK_STATISTIC_RETRIED_PROTOCOL_PACKETS = 3,
        NETWORK_STATISTIC_RETRIED_PROTOCOL_BYTES = 4,
        NETWORK_STATISTIC_DROPPED_PROTOCOL_PACKETS = 5,
        NETWORK_STATISTIC_RECEIVED_PROTOCOL_PACKETS = 6,
        NETWORK_STATISTIC_RECEIVED_PROTOCOL_BYTES = 7,
        NETWORK_STATISTIC_CURRENTLY_QUEUED_SEND_MESSAGES = 8,
        NETWORK_STATISTIC_CURRENTLY_QUEUED_SEND_MESSAGE_BYTES = 9,
        NETWORK_STATISTIC_CURRENTLY_ACTIVE_SEND_MESSAGES = 10,
        NETWORK_STATISTIC_CURRENTLY_ACTIVE_SEND_MESSAGE_BYTES = 11,
        NETWORK_STATISTIC_TIMED_OUT_SEND_MESSAGES = 12,
        NETWORK_STATISTIC_TIMED_OUT_SEND_MESSAGE_BYTES = 13,
        NETWORK_STATISTIC_CANCELED_SEND_MESSAGES = 14,
        NETWORK_STATISTIC_CANCELED_SEND_MESSAGE_BYTES = 15,
    };

    // Keys accepted by PlayFabPartyNetwork.get_peer_statistics(); values match
    // PartyEndpointStatistic.
    enum EndpointStatistic : int64_t {
        ENDPOINT_STATISTIC_CURRENTLY_QUEUED_SEND_MESSAGES = 0,
        ENDPOINT_STATISTIC_CURRENTLY_QUEUED_SEND_MESSAGE_BYTES = 1,
        ENDPOINT_STATISTIC_CURRENTLY_ACTIVE_SEND_MESSAGES = 2,
        ENDPOINT_STATISTIC_CURRENTLY_ACTIVE_SEND_MESSAGE_BYTES = 3,
        ENDPOINT_STATISTIC_TIMED_OUT_SEND_MESSAGES = 4,
        ENDPOINT_STATISTIC_TIMED_OUT_SEND_MESSAGE_BYTES = 5,
        ENDPOINT_STATISTIC_CANCELED_SEND_MESSAGES = 6,
        ENDPOINT_STATISTIC_CANCELED_SEND_MESSAGE_BYTES = 7,
        ENDPOINT_STATISTIC_AVERAGE_DEVICE_ROUND_TRIP_LATENCY_MS = 8,
    };

    enum DeviceConnectionType : int64_t {
        DEVICE_CONNECTION_TYPE_RELAY_SERVER = 0,
        DEVICE_CONNECTION_TYPE_DIRECT_PEER_CONNECTION = 1,
    };

    enum PendingOperationKind : int32_t {
        PENDING_NONE = 0,
        PENDING_CREATE_NETWORK = 1,
        PENDING_CONNECT_NETWORK = 2,
        PENDING_AUTHENTICATE = 3,
        PENDING_CREATE_ENDPOINT = 4,
        PENDING_CREATE_CHAT_CONTROL = 5,
        PENDING_CONNECT_CHAT_CONTROL = 6,
        PENDING_LEAVE_NETWORK = 7,
        PENDING_DESTROY_CHAT_CONTROL = 8,
        PENDING_JOIN_HANDSHAKE = 9,
        PENDING_SET_LANGUAGE = 10,
        PENDING_SET_TRANSCRIPTION_OPTIONS = 11,
        PENDING_SET_TEXT_CHAT_OPTIONS = 12,
        PENDING_SET_AUDIO_ENCODER_BITRATE = 13,
        PENDING_POPULATE_TEXT_TO_SPEECH_PROFILES = 14,
        PENDING_SET_TEXT_TO_SPEECH_PROFILE = 15,
        PENDING_SYNTHESIZE_TEXT_TO_SPEECH = 16,
    };

    struct PendingOperation {
        int32_t kind = PENDING_NONE;
        Ref<PlayFabPendingSignal> pending_signal;
        Ref<PlayFabPartyNetwork> network;
        Ref<PlayFabUser> user;
        Ref<PlayFabPartyConfig> config;
        String audio_platform_user_id;
        bool host = false;
        String descriptor;
        Party::PartyLocalUser *native_user = nullptr;
        Party::PartyNetwork *native_network = nullptr;
        Party::PartyLocalEndpoint *native_endpoint = nullptr;
        Party::PartyLocalChatControl *native_chat_control = nullptr;
        String invitation_id;
        uint32_t handshake_nonce = 0;
        // Only one SDK call owns this context at a time, including rollback.
        bool sdk_pending = false;
        Ref<PlayFabResult> failure;
        Ref<PlayFabResult> dispatch_error;
    };

private:
    PlayFab *m_owner = nullptr;
    bool m_initialized = false;
    bool m_processing_state_changes = false;
    bool m_shutting_down = false;
    bool m_shutdown_deferred_until_dispatch_complete = false;
    bool m_shutdown_running = false;
    XTaskQueueHandle m_task_queue = nullptr;
    Ref<PlayFabPartyChat> m_chat;
    std::vector<Ref<PlayFabPartyNetwork>> m_networks;
    std::map<PFEntityHandle, Party::PartyLocalUser *> m_local_users;
    // One local chat control per local user, reused across networks. Created
    // explicitly via PlayFabPartyChat.create_local_chat_control_async (Phase C),
    // independent of any network. The Party SDK keeps a PartyLocalChatControl
    // valid until DestroyChatControl, so each network join reconnects it via
    // ConnectChatControl; it is destroyed only on explicit
    // destroy_local_chat_control_async / user release / shutdown.
    std::map<PFEntityHandle, Ref<PlayFabPartyChatControl>> m_local_chat_controls;
    std::vector<PendingOperation *> m_pending_operations;
    std::vector<Ref<PlayFabPendingSignal>> m_shutdown_pending_signals;

    PlayFabRuntime *_get_runtime() const;
    Ref<PlayFabPendingSignal> _make_pending_signal();
    Signal _make_error_signal(HRESULT p_hresult, const String &p_code, const String &p_message, const Variant &p_data = Variant());
    Signal _make_ok_signal(const Variant &p_data = Variant());
    Ref<PlayFabResult> _validate_user(const Ref<PlayFabUser> &p_user) const;
    static bool _validate_direct_peer_connectivity(int64_t p_options, String *r_error);

    HRESULT _ensure_initialized(int p_local_udp_port_override = -1);
    Party::PartyLocalUser *_get_or_create_local_user(const Ref<PlayFabUser> &p_user, String *r_error);
    void _release_local_user(PFEntityHandle p_handle);
    void _release_all_local_users();
    void _track_network(const Ref<PlayFabPartyNetwork> &p_network);
    void _untrack_network(const Ref<PlayFabPartyNetwork> &p_network);
    Ref<PlayFabPartyNetwork> _find_network_by_native(Party::PartyNetwork *p_native) const;

    PendingOperation *_create_pending(int32_t p_kind);
    void _cancel_active_pending_operations(const String &p_cancel_message);
    void _complete_shutdown_pending_signals(const Ref<PlayFabResult> &p_result);
    void _complete_pending(PendingOperation *p_operation, const Ref<PlayFabResult> &p_result);
    void _fail_join(PendingOperation *p_operation, const Ref<PlayFabResult> &p_result);
    void _detach_network(const Ref<PlayFabPartyNetwork> &p_network);
    uint32_t _invoke_native(const String &p_stage, const std::function<uint32_t()> &p_invoke);
    bool _read_handshake_endpoint_entity_key(Party::PartyEndpoint *p_endpoint, Dictionary *r_entity_key);
    Ref<PlayFabResult> _start_create_network_step(PendingOperation *p_operation);
    Ref<PlayFabResult> _start_connect_network_step(PendingOperation *p_operation, const Party::PartyNetworkDescriptor &p_descriptor);
    PendingOperation *_find_pending(int32_t p_kind, Party::PartyNetwork *p_native_network);
    PendingOperation *_find_pending_join(Party::PartyNetwork *p_native_network);
    // Completion handlers consume their SDK ownership before calling this.
    // Aborted joins roll back (or wait for cleanup); they must not continue.
    bool _abort_join_op_if_network_dead(PendingOperation *p_operation);
    void _reset_after_state_change_finish_failure(const Ref<PlayFabResult> &p_result);

    int _pump_state_changes();
    void _process_state_change(const Party::PartyStateChange *p_change);
    void _process_create_new_network_completed(const Party::PartyStateChange *p_change);
    void _process_connect_to_network_completed(const Party::PartyStateChange *p_change);
    void _process_authenticate_local_user_completed(const Party::PartyStateChange *p_change);
    void _process_create_endpoint_completed(const Party::PartyStateChange *p_change);
    void _process_endpoint_created(const Party::PartyStateChange *p_change);
    void _process_endpoint_destroyed(const Party::PartyStateChange *p_change);
    void _process_endpoint_message_received(const Party::PartyStateChange *p_change);
    void _process_network_descriptor_changed(const Party::PartyStateChange *p_change);
    void _process_leave_network_completed(const Party::PartyStateChange *p_change);
    void _process_network_destroyed(const Party::PartyStateChange *p_change);
    void _process_create_chat_control_completed(const Party::PartyStateChange *p_change);
    void _process_connect_chat_control_completed(const Party::PartyStateChange *p_change);
    void _process_destroy_chat_control_completed(const Party::PartyStateChange *p_change);
    void _process_set_chat_audio_input_completed(const Party::PartyStateChange *p_change);
    void _process_set_chat_audio_output_completed(const Party::PartyStateChange *p_change);
    void _process_local_chat_audio_input_changed(const Party::PartyStateChange *p_change);
    void _process_local_chat_audio_output_changed(const Party::PartyStateChange *p_change);
    void _process_chat_control_created(const Party::PartyStateChange *p_change);
    void _process_chat_control_destroyed(const Party::PartyStateChange *p_change);
    void _cleanup_destroyed_chat_control(Party::PartyChatControl *p_chat_control);
    void _process_chat_text_received(const Party::PartyStateChange *p_change);
    void _process_voice_chat_transcription_received(const Party::PartyStateChange *p_change);
    void _process_set_language_completed(const Party::PartyStateChange *p_change);
    void _process_set_transcription_options_completed(const Party::PartyStateChange *p_change);
    void _process_set_text_chat_options_completed(const Party::PartyStateChange *p_change);
    void _process_set_chat_audio_encoder_bitrate_completed(const Party::PartyStateChange *p_change);
    void _process_populate_text_to_speech_profiles_completed(const Party::PartyStateChange *p_change);
    void _process_set_text_to_speech_profile_completed(const Party::PartyStateChange *p_change);
    void _process_synthesize_text_to_speech_completed(const Party::PartyStateChange *p_change);

#ifdef GODOT_PLAYFAB_TEST_HOOKS
    bool m_test_native = false;
    Dictionary m_test_dispatch_errors;
    Array m_test_dispatches;
    Ref<PlayFabPartyNetwork> m_test_network;
    Ref<PlayFabPartyChatControl> m_test_chat_control;
    std::map<Party::PartyEndpoint *, Dictionary> m_test_endpoint_entities;
    uintptr_t m_test_handles[5] = {};
    std::deque<uintptr_t> m_test_network_handles;
    Party::PartyNetwork *m_test_network_handle = nullptr;
    uint32_t m_test_max_user_count = 0;
    int64_t _test_create_network_max_user_count(const Ref<PlayFabPartyConfig> &p_config);
    Signal _test_begin_establishment(bool p_host, bool p_chat, const Dictionary &p_dispatch_errors, bool p_append);
    void _test_party_batch(const Array &p_changes);
    Dictionary _test_party_snapshot() const;
    Dictionary _test_native_handles(const Ref<PlayFabPartyNetwork> &p_network, const Ref<PlayFabPartyPeer> &p_peer) const;
    void _test_set_dispatch_errors(const Dictionary &p_errors);
    Signal _test_enqueue_shutdown_pending();
    Signal _test_enqueue_destroy_chat_control_pending();
    void _test_dispatch_destroy_chat_control_completed(
            int64_t p_state_change_result,
            int64_t p_error_detail,
            bool p_shutdown_before_completion = false,
            bool p_finish_failure = false);
    int64_t _test_pending_operation_count() const;
    Dictionary _test_classify_leave_network_completed(int64_t p_state_change_result, int64_t p_error_detail) const;
    Dictionary _test_chat_audio_selection(const Ref<PlayFabPartyConfig> &p_config, const String &p_platform_user_id) const;
#endif

    void _emit_network_state(const Ref<PlayFabPartyNetwork> &p_network, int64_t p_kind, int64_t p_peer_id, const Ref<PlayFabResult> &p_result, const String &p_reason);
    void _emit_chat_state(const Ref<PlayFabPartyChatControl> &p_chat_control, int64_t p_kind, const Ref<PlayFabResult> &p_result, const String &p_reason);

    Signal _send_text_via_chat_control(Party::PartyLocalChatControl *p_local_chat_control, const std::vector<Party::PartyChatControl *> &p_targets, const String &p_message, const Ref<PlayFabPartyTextMessageConfig> &p_config);
    // Binds the local chat control's capture (microphone) and render (speaker)
    // audio devices so enabled voice chat actually flows. Without this a
    // freshly created chat control has no audio device bound and no voice is
    // captured or rendered even when voice permissions are granted.
    void _configure_chat_audio_devices(const Ref<PlayFabPartyChatControl> &p_chat_control_wrapper, Party::PartyLocalChatControl *p_chat_control, const Ref<PlayFabPartyConfig> &p_config, const String &p_platform_user_id = String());
    Signal _set_chat_permissions(Party::PartyLocalChatControl *p_local_chat_control, Party::PartyChatControl *p_target, int64_t p_permissions, bool *r_succeeded = nullptr);
    Signal _set_incoming_audio_muted(Party::PartyLocalChatControl *p_local_chat_control, Party::PartyChatControl *p_target, bool p_muted, bool *r_succeeded = nullptr);
    Signal _set_incoming_text_muted(Party::PartyLocalChatControl *p_local_chat_control, Party::PartyChatControl *p_target, bool p_muted, bool *r_succeeded = nullptr);
    Signal _set_audio_input_muted(Party::PartyLocalChatControl *p_local_chat_control, bool p_muted);
    Signal _set_audio_render_volume(Party::PartyLocalChatControl *p_local_chat_control, Party::PartyChatControl *p_target, double p_volume);
    Signal _destroy_chat_control(const Ref<PlayFabPartyChatControl> &p_chat_control);
    // Phase C: explicit, network-independent local chat-control lifecycle backing
    // PlayFabPartyChat.create_local_chat_control_async/destroy_local_chat_control_async.
    Signal _create_local_chat_control(const Ref<PlayFabUser> &p_user, const Ref<PlayFabPartyConfig> &p_config);
    Signal _destroy_local_chat_control(const Ref<PlayFabUser> &p_user);

    // Applies the language / transcription / text-chat options implied by
    // p_config to a freshly created local chat control. Without this the
    // config's enable_transcription and enable_translation flags are inert:
    // PlayFab Party never generates transcriptions or translations unless
    // SetTranscriptionOptions()/SetTextChatOptions() are called.
    void _configure_chat_language_options(Party::PartyLocalChatControl *p_chat_control, const Ref<PlayFabPartyConfig> &p_config);
    // Shared plumbing for the async single-shot local chat-control operations
    // (SetLanguage, SetTranscriptionOptions, SetTextChatOptions,
    // SetAudioEncoderBitrate, PopulateAvailableTextToSpeechProfiles,
    // SetTextToSpeechProfile, SynthesizeTextToSpeech). p_invoke receives the
    // PendingOperation to pass as the SDK's asyncIdentifier and returns the
    // SDK's PartyError (a uint32_t; the SDK headers are not included here).
    Signal _dispatch_chat_control_operation(
            Party::PartyLocalChatControl *p_chat_control,
            int32_t p_kind,
            const String &p_error_code,
            const String &p_action,
            const std::function<uint32_t(void *)> &p_invoke);
    // Completes the pending operation carried by a *Completed state change's
    // asyncIdentifier, mapping a non-Succeeded result onto p_error_code.
    // p_state_change_result is a Party::PartyStateChangeResult; it is passed as
    // an integer because the SDK headers are not included here.
    void _complete_chat_control_operation(
            void *p_async_identifier,
            int64_t p_state_change_result,
            uint32_t p_error_detail,
            const String &p_error_code,
            const String &p_action);
    Ref<PlayFabPartyChatControl> _find_chat_control_wrapper(Party::PartyChatControl *p_native) const;
    // Resolves the PartyLocalChatControl backing p_user, or the first tracked
    // local control when p_user is null. Unlike PlayFabPartyChat's network-based
    // lookup this also finds controls created before any network join.
    Party::PartyLocalChatControl *_resolve_local_native_chat_control(const Ref<PlayFabUser> &p_user) const;

    HRESULT _start_create_endpoint_step(PendingOperation *p_operation);
    HRESULT _start_create_chat_control_step(PendingOperation *p_operation);
    // Reuse an already-created local chat control by connecting it to the
    // operation's network instead of creating a fresh one.
    HRESULT _start_connect_chat_control_step(PendingOperation *p_operation, const Ref<PlayFabPartyChatControl> &p_chat_control);
    HRESULT _start_handshake_step(PendingOperation *p_operation);
    HRESULT _send_handshake_request_to(PendingOperation *p_operation, Party::PartyEndpoint *p_target);
    Ref<PlayFabResult> _send_handshake_assignment(PlayFabPartyPeer *p_peer, Party::PartyEndpoint *p_target_endpoint, uint32_t p_nonce, int32_t p_assigned_id);
    void _resolve_handshake_assignment(PlayFabPartyPeer *p_peer, Party::PartyEndpoint *p_sender_endpoint, int32_t p_assigned_id, PendingOperation *p_operation);
    PendingOperation *_find_handshake_pending(const Ref<PlayFabPartyNetwork> &p_network);

    String _capture_finalized_descriptor(Party::PartyNetwork *p_network) const;
    String _capture_network_identifier(Party::PartyNetwork *p_network) const;

    int64_t _translate_chat_permissions_to_native(int64_t p_permissions) const;
    int64_t _translate_chat_permissions_from_native(int32_t p_native) const;

    Ref<PlayFabResult> _party_error_result(uint32_t p_party_error, const String &p_code, const String &p_action) const;
    Ref<PlayFabResult> _party_state_change_error_result(Party::PartyStateChangeResult p_result, uint32_t p_party_error, const String &p_code, const String &p_action) const;
    Ref<PlayFabResult> _party_leave_network_completed_result(Party::PartyStateChangeResult p_result, uint32_t p_party_error) const;
    static String _party_error_message(uint32_t p_party_error);
    static String _party_state_change_result_name(Party::PartyStateChangeResult p_result);

protected:
    static void _bind_methods();

public:
    PlayFabParty();
    ~PlayFabParty();

    void set_owner(PlayFab *p_owner);

    bool is_initialized() const;
    bool has_deferred_shutdown() const;
    Signal initialize_async(const Ref<PlayFabPartyConfig> &p_config = Ref<PlayFabPartyConfig>(), int p_local_udp_port = -1);
    Signal shutdown_async();
    void shutdown();
    int dispatch();

    Signal create_and_join_network_async(const Ref<PlayFabUser> &p_user, const Ref<PlayFabPartyConfig> &p_config = Ref<PlayFabPartyConfig>());
    Signal join_network_async(const Ref<PlayFabUser> &p_user, const String &p_descriptor, const Ref<PlayFabPartyConfig> &p_config = Ref<PlayFabPartyConfig>());
    Signal leave_network_async(const Ref<PlayFabPartyNetwork> &p_network);
    Signal release_local_user_async(const Ref<PlayFabUser> &p_user);

    Ref<PlayFabPartyChat> get_chat() const;
    Array get_networks() const;
};

} // namespace godot

VARIANT_ENUM_CAST(godot::PlayFabParty::DirectPeerConnectivity);
VARIANT_ENUM_CAST(godot::PlayFabParty::NetworkState);
VARIANT_ENUM_CAST(godot::PlayFabParty::ChatPermission);
VARIANT_ENUM_CAST(godot::PlayFabParty::NetworkStateChangeKind);
VARIANT_ENUM_CAST(godot::PlayFabParty::ChatStateChangeKind);
VARIANT_ENUM_CAST(godot::PlayFabParty::LocalChatIndicator);
VARIANT_ENUM_CAST(godot::PlayFabParty::ChatIndicator);
VARIANT_ENUM_CAST(godot::PlayFabParty::AudioInputState);
VARIANT_ENUM_CAST(godot::PlayFabParty::AudioOutputState);
VARIANT_ENUM_CAST(godot::PlayFabParty::AudioDeviceSelectionType);
VARIANT_ENUM_CAST(godot::PlayFabParty::VoiceAudioOptions);
VARIANT_ENUM_CAST(godot::PlayFabParty::TranscriptionOptions);
VARIANT_ENUM_CAST(godot::PlayFabParty::TextChatOptions);
VARIANT_ENUM_CAST(godot::PlayFabParty::ChatMessageOptions);
VARIANT_ENUM_CAST(godot::PlayFabParty::SynthesizeTextToSpeechType);
VARIANT_ENUM_CAST(godot::PlayFabParty::Gender);
VARIANT_ENUM_CAST(godot::PlayFabParty::NetworkStatistic);
VARIANT_ENUM_CAST(godot::PlayFabParty::EndpointStatistic);
VARIANT_ENUM_CAST(godot::PlayFabParty::DeviceConnectionType);

#endif // GODOT_PLAYFAB_PARTY_H
