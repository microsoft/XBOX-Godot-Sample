#include "godot_telemetry.h"

#if GODOT_ADDON_TELEMETRY

// Godot headers first: windows.h defines macros (for example CONNECT_DEFERRED)
// that collide with godot-cpp enum values.
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/os.hpp>
#include <godot_cpp/core/error_macros.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <grdk.h>
#include <XGame.h>
#include <XPackage.h>
#include <XSystem.h>

#include "telemetry_event.h"
#if GODOT_ADDON_TELEMETRY_UPLOAD
#include "telemetry_transport.h"
#endif

#include <cstdio>

namespace initialization_telemetry {
namespace {

bool warned = false;

void diagnostic(const char *p_message) {
    if (!warned) {
        warned = true;
        WARN_PRINT(godot::String("[Initialization telemetry] ") + p_message);
    }
}

std::string xbox_title_id() {
    uint32_t title_id = 0;
    if (FAILED(XGameGetXboxTitleId(&title_id)) || title_id == 0) {
        return std::string();
    }
    char text[9]{};
    std::snprintf(text, sizeof(text), "%08X", title_id);
    return text;
}

} // namespace

void initialize() {}

void shutdown() {
#if GODOT_ADDON_TELEMETRY_UPLOAD
    transport::shutdown();
#endif
}

void record_initialized(bool p_with_options, const godot::String &, const godot::String &p_playfab_title_id) {
    using namespace godot;
    const EnvironmentSuppression suppression = process_suppression();
    if (suppression != EnvironmentSuppression::absent_or_empty) {
        if (suppression == EnvironmentSuppression::unavailable) {
            diagnostic("Process suppression state is unknown; collection is suppressed.");
        }
        return;
    }
    DevelopmentEvidence evidence;
    evidence.gaming_package = XPackageIsPackagedProcess() ? PackageIdentity::packaged : PackageIdentity::unpackaged;
    Engine *engine = Engine::get_singleton();
    OS *os = OS::get_singleton();
    evidence.engine_available = engine != nullptr && os != nullptr;
    if (evidence.engine_available) {
        evidence.editor_hint = engine->is_editor_hint();
        evidence.editor_feature = os->has_feature("editor");
        evidence.debug_feature = os->has_feature("debug");
        evidence.release_feature = os->has_feature("release");
    }
    evidence.initialized_with_options = p_with_options;

    InitializationMetadata metadata;
    metadata.component_id = SDK_COMPONENT_ID;
    metadata.component_version = SDK_COMPONENT_VERSION;
    metadata.decision = classify_development(evidence);
    if (!is_eligible(metadata.decision)) {
        return;
    }
    const Dictionary engine_version = engine->get_version_info();
    metadata.engine_version = join_version({ static_cast<uint64_t>(int64_t(engine_version.get("major", 0))),
            static_cast<uint64_t>(int64_t(engine_version.get("minor", 0))),
            static_cast<uint64_t>(int64_t(engine_version.get("patch", 0))) });
    const XVersion runtime_version = XSystemGetRuntimeInfo().runtimeVersion;
    if (runtime_version.major || runtime_version.minor || runtime_version.build || runtime_version.revision) {
        metadata.gaming_runtime_version = join_version({ runtime_version.major, runtime_version.minor,
                runtime_version.build, runtime_version.revision });
    }
    // _GRDK_EDITION is metadata only: the edition the addon was compiled against.
#if defined(_GRDK_EDITION) && _GRDK_EDITION != 999999
    metadata.gdk_build_sdk_version = std::to_string(_GRDK_EDITION);
#endif
    metadata.xbox_title_id = xbox_title_id();
    metadata.playfab_title_id = p_playfab_title_id.utf8().get_data();

    std::optional<std::string> json = initialized_event_json(metadata);
    if (!json) {
        diagnostic("Collected metadata does not satisfy the event contract; this event is suppressed.");
        return;
    }
#if GODOT_ADDON_TELEMETRY_UPLOAD
    transport::submit(std::move(*json));
#else
    // Local preview only. Title IDs are reported by presence, never by value.
    UtilityFunctions::print_verbose(String("[Initialization telemetry] Upload disabled; event preview: ") +
            String::utf8(json->c_str()) +
            String(" (Xbox title ID ") + (metadata.xbox_title_id.empty() ? "absent" : "present") +
            String(", PlayFab title ID ") + (metadata.playfab_title_id.empty() ? "absent" : "present") + String(")"));
#endif
}

} // namespace initialization_telemetry

#else

namespace initialization_telemetry {

void initialize() {}

void shutdown() {}

void record_initialized(bool, const godot::String &, const godot::String &) {}

} // namespace initialization_telemetry

#endif
