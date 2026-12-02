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

#include <grdk.h>
#include <XGameActivation.h>

namespace godot {

static_assert(_GRDK_EDITION / 100 == 2604,
        "This branch requires the April 2026 GDK family; use release/<YYMM> for another family.");

class Xbox;
class XboxResult;
class XboxRuntime;

// XboxActivation
// -------------
// Game activation event service for PC GDK. Exposed as GDK.activation.
// Registers for game activation so titles can react to protocol launches,
// file-association launches, and pending/accepted invites through the unified
// XGameActivation* APIs.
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
    XTaskQueueRegistrationToken m_activation_token = {};
    std::vector<ActivationListener> m_activation_listeners;

    static void CALLBACK _activation_callback(void *p_context, const XGameActivationInfo *p_activation_info);
    void notify_activation_listeners_internal(const Dictionary &p_info);
    void finish_activation_dispatch_internal(const Dictionary &p_info);

protected:
    static void _bind_methods();

public:
    // Mirrors XGameActivationType. A static_assert in the .cpp guards against
    // SDK drift.
    enum ActivationType {
        ACTIVATION_TYPE_PROTOCOL = 0,
        ACTIVATION_TYPE_FILE = 1,
        ACTIVATION_TYPE_PENDING_GAME_INVITE = 2,
        ACTIVATION_TYPE_ACCEPTED_GAME_INVITE = 3,
    };

    void set_owner(Xbox *p_owner);

    Ref<XboxResult> on_runtime_initialized();
    void shutdown();

    // Accept a pending invite by URI.
    Ref<XboxResult> accept_pending_invite(const String &p_invite_uri);

    // Shared dispatch helpers: build the activation info Dictionary, emit the
    // type-specific signal, fan out to internal listeners, then emit "activated".
    // Both native backends funnel through these so behavior is identical.
    void dispatch_protocol_activation_internal(const String &p_uri);
    void dispatch_file_activation_internal(const String &p_file);
    void dispatch_pending_invite_internal(const String &p_invite_uri);
    void dispatch_accepted_invite_internal(const String &p_invite_uri);

    // Internal: dispatched from the unified XGameActivation callback.
    void handle_activation_internal(const XGameActivationInfo *p_activation_info);
    uint64_t add_activation_listener(std::function<void(const Dictionary &)> p_callback);
    void remove_activation_listener(uint64_t p_listener_id);

    static Dictionary make_invite_dictionary_internal(const String &p_uri, const String &p_activation_type);
};

} // namespace godot

VARIANT_ENUM_CAST(godot::XboxActivation::ActivationType);

#endif // XBOX_ACTIVATION_H
