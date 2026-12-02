#ifndef XBOX_ACTIVATION_H
#define XBOX_ACTIVATION_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdint>
#include <functional>
#include <vector>

#include <godot_cpp/classes/ref.hpp>
#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/core/binder_common.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/string.hpp>

// The October 2025 GDK has no XGameActivation.h. Activation uses the
// XGameProtocol and XGameInvite APIs.
#include <grdk.h>
#include <XGameInvite.h>
#include <XGameProtocol.h>

namespace godot {

static_assert(_GRDK_EDITION / 100 == 2510,
        "This branch requires the October 2025 GDK family; use main or another release/<YYMM> branch.");

class Xbox;
class XboxResult;
class XboxRuntime;

// XboxActivation
// -------------
// Game activation event service for PC GDK. Exposed as GDK.activation.
// Registers for game activation so titles can react to protocol launches,
// file-association launches, and pending/accepted invites. The public surface
// (signals, accept_pending_invite, ActivationType) is the same as on main.
// This branch uses XGameProtocol* for protocol activation and XGameInvite*
// for pending and accepted invites (plus XGameInviteAcceptPendingInvite).
// The October 2025 GDK has no file activation, so file_activated does not
// fire on this branch.
//
// Coexistence note: XboxActivation is the sole owner of the native activation
// subscription(s). Other services that need activation payloads subscribe to
// the internal C++ listener list so strict GDK builds never see duplicate OS
// registrations.
class XboxActivation : public RefCounted {
    GDCLASS(XboxActivation, RefCounted);

    struct ActivationListener {
        uint64_t id = 0;
        std::function<void(const Dictionary &)> callback;
    };

    Xbox *m_owner = nullptr;
    bool m_runtime_ready = false;
    bool m_activation_registered = false;
    uint64_t m_next_activation_listener_id = 1;
    XTaskQueueRegistrationToken m_protocol_token = {};
    XTaskQueueRegistrationToken m_pending_invite_token = {};
    XTaskQueueRegistrationToken m_accepted_invite_token = {};
    std::vector<ActivationListener> m_activation_listeners;

    static void CALLBACK _protocol_callback(void *p_context, const char *p_protocol_uri);
    static void CALLBACK _pending_invite_callback(void *p_context, const char *p_invite_uri);
    static void CALLBACK _accepted_invite_callback(void *p_context, const char *p_invite_uri);
    void notify_activation_listeners_internal(const Dictionary &p_info);
    void finish_activation_dispatch_internal(const Dictionary &p_info);

protected:
    static void _bind_methods();

public:
    // Mirrors XGameActivationType from the April 2026 GDK, so the public enum is
    // the same as on main.
    enum ActivationType {
        ACTIVATION_TYPE_PROTOCOL = 0,
        ACTIVATION_TYPE_FILE = 1,
        ACTIVATION_TYPE_PENDING_GAME_INVITE = 2,
        ACTIVATION_TYPE_ACCEPTED_GAME_INVITE = 3,
    };

    void set_owner(Xbox *p_owner);

    Ref<XboxResult> on_runtime_initialized();
    void shutdown();

    // Accept a pending invite by URI. Wraps XGameInviteAcceptPendingInvite.
    Ref<XboxResult> accept_pending_invite(const String &p_invite_uri);

    // Shared dispatch helpers: build the activation info Dictionary, emit the
    // type-specific signal, fan out to internal listeners, then emit "activated".
    void dispatch_protocol_activation_internal(const String &p_uri);
    void dispatch_pending_invite_internal(const String &p_invite_uri);
    void dispatch_accepted_invite_internal(const String &p_invite_uri);

    uint64_t add_activation_listener(std::function<void(const Dictionary &)> p_callback);
    void remove_activation_listener(uint64_t p_listener_id);

    static Dictionary make_invite_dictionary_internal(const String &p_uri, const String &p_activation_type);
};

} // namespace godot

VARIANT_ENUM_CAST(godot::XboxActivation::ActivationType);

#endif // XBOX_ACTIVATION_H
