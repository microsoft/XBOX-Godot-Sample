#ifndef INITIALIZATION_TELEMETRY_TELEMETRY_EVENT_H
#define INITIALIZATION_TELEMETRY_TELEMETRY_EVENT_H

// Pure initialization-telemetry logic shared by godot_gdk, godot_playfab and the doctest
// suite: development eligibility, process suppression, and the
// Microsoft.Gaming.GDKMiddleware.SdkComponentInitialized 1.0.0 payload
// (xtech.data.events.schemaregistry, schemas/gdk-middleware). No Godot dependency.

#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>

namespace initialization_telemetry {

// Local evidence and decisions only; these are not wire values.
enum class PackageIdentity {
    unknown,
    unpackaged,
    packaged,
};

enum class DevelopmentDecision {
    suppressed,
    packaged,
    unavailable,
    conflicting,
    release,
    editor,
    editor_runtime,
    development_runtime,
};

struct DevelopmentEvidence {
    bool suppressed = false;
    PackageIdentity gaming_package = PackageIdentity::unknown;
    bool engine_available = false;
    bool editor_hint = false;
    bool editor_feature = false;
    bool debug_feature = false;
    bool release_feature = false;
    bool initialized_with_options = false;
};

constexpr DevelopmentDecision classify_development(const DevelopmentEvidence &p_evidence) {
    if (p_evidence.suppressed) {
        return DevelopmentDecision::suppressed;
    }
    if (p_evidence.gaming_package == PackageIdentity::packaged) {
        return DevelopmentDecision::packaged;
    }
    if (p_evidence.gaming_package != PackageIdentity::unpackaged || !p_evidence.engine_available) {
        return DevelopmentDecision::unavailable;
    }
    const bool development_evidence = p_evidence.editor_hint || p_evidence.editor_feature ||
            p_evidence.debug_feature || p_evidence.initialized_with_options;
    if (p_evidence.release_feature) {
        return development_evidence ? DevelopmentDecision::conflicting : DevelopmentDecision::release;
    }
    if (p_evidence.editor_hint && !p_evidence.editor_feature) {
        return DevelopmentDecision::conflicting;
    }
    if (p_evidence.editor_hint) {
        return DevelopmentDecision::editor;
    }
    if (p_evidence.editor_feature) {
        return DevelopmentDecision::editor_runtime;
    }
    if (p_evidence.debug_feature || p_evidence.initialized_with_options) {
        return DevelopmentDecision::development_runtime;
    }
    return DevelopmentDecision::unavailable;
}

constexpr bool is_eligible(DevelopmentDecision p_decision) {
    return p_decision == DevelopmentDecision::editor ||
            p_decision == DevelopmentDecision::editor_runtime ||
            p_decision == DevelopmentDecision::development_runtime;
}

enum class EnvironmentSuppression { absent_or_empty, suppressed, unavailable };

// Any nonempty GODOT_ADDON_SUPPRESS_TELEMETRY value (including "0" and "false") suppresses.
// An unreadable environment reports unavailable, which callers treat as suppressed.
EnvironmentSuppression process_suppression();

// Schema version strings: one to four dot-separated decimal components, at most 32 characters.
bool valid_version(std::string_view p_value);
std::string join_version(std::initializer_list<uint64_t> p_components);

struct InitializationMetadata {
    std::string component_id;
    std::string component_version;
    DevelopmentDecision decision = DevelopmentDecision::unavailable;
    std::string engine_version;
    std::string gaming_runtime_version;
    std::string gdk_build_sdk_version;
    // Collected locally only. The SdkComponentInitialized 1.0.0 schema has no title fields,
    // so they are not serialized.
    std::string xbox_title_id;
    std::string playfab_title_id;
};

// Serializes the SdkComponentInitialized 1.0.0 payload. Returns nothing for an ineligible
// decision or an empty component ID; malformed optional versions are omitted.
std::optional<std::string> initialized_event_json(const InitializationMetadata &p_metadata);

} // namespace initialization_telemetry

#endif // INITIALIZATION_TELEMETRY_TELEMETRY_EVENT_H
