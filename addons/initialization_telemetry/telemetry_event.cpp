#include "telemetry_event.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace initialization_telemetry {

namespace {

constexpr size_t VERSION_LIMIT = 32;
constexpr size_t VERSION_COMPONENT_LIMIT = 4;

// SdkComponentInitialized 1.0.0 int32 enum values.
constexpr int COMPONENT_KIND_ENGINE_ADDON = 3;

int development_context(DevelopmentDecision p_decision) {
    switch (p_decision) {
        case DevelopmentDecision::editor: return 1;
        case DevelopmentDecision::editor_runtime: return 2;
        case DevelopmentDecision::development_runtime: return 3;
        default: return 0;
    }
}

void append_string(std::string &r_json, std::string_view p_value) {
    static constexpr char HEX[] = "0123456789abcdef";
    r_json += '"';
    for (const char value : p_value) {
        const unsigned char byte = static_cast<unsigned char>(value);
        switch (value) {
            case '"': r_json += "\\\""; break;
            case '\\': r_json += "\\\\"; break;
            case '\b': r_json += "\\b"; break;
            case '\f': r_json += "\\f"; break;
            case '\n': r_json += "\\n"; break;
            case '\r': r_json += "\\r"; break;
            case '\t': r_json += "\\t"; break;
            default:
                if (byte < 0x20) {
                    r_json += "\\u00";
                    r_json += HEX[byte >> 4];
                    r_json += HEX[byte & 0x0F];
                } else {
                    r_json += value;
                }
                break;
        }
    }
    r_json += '"';
}

void append_field(std::string &r_json, const char *p_name, std::string_view p_value) {
    r_json += ",\"";
    r_json += p_name;
    r_json += "\":";
    append_string(r_json, p_value);
}

void append_field(std::string &r_json, const char *p_name, int p_value) {
    r_json += ",\"";
    r_json += p_name;
    r_json += "\":";
    r_json += std::to_string(p_value);
}

void append_version(std::string &r_json, const char *p_name, const std::string &p_value) {
    if (valid_version(p_value)) {
        append_field(r_json, p_name, p_value);
    }
}

} // namespace

EnvironmentSuppression process_suppression() {
    wchar_t unused[1]{};
    SetLastError(ERROR_SUCCESS);
    const DWORD length = GetEnvironmentVariableW(L"GODOT_ADDON_SUPPRESS_TELEMETRY", unused, 1);
    if (length != 0) {
        return EnvironmentSuppression::suppressed;
    }
    const DWORD status = GetLastError();
    return status == ERROR_SUCCESS || status == ERROR_ENVVAR_NOT_FOUND
            ? EnvironmentSuppression::absent_or_empty
            : EnvironmentSuppression::unavailable;
}

bool valid_version(std::string_view p_value) {
    if (p_value.empty() || p_value.size() > VERSION_LIMIT) {
        return false;
    }
    size_t components = 1;
    bool digit_seen = false;
    for (const char value : p_value) {
        if (value >= '0' && value <= '9') {
            digit_seen = true;
        } else if (value == '.' && digit_seen && components < VERSION_COMPONENT_LIMIT) {
            ++components;
            digit_seen = false;
        } else {
            return false;
        }
    }
    return digit_seen;
}

std::string join_version(std::initializer_list<uint64_t> p_components) {
    std::string version;
    for (const uint64_t component : p_components) {
        if (!version.empty()) {
            version += '.';
        }
        version += std::to_string(component);
    }
    return version;
}

std::optional<std::string> initialized_event_json(const InitializationMetadata &p_metadata) {
    const int context = development_context(p_metadata.decision);
    if (context == 0 || p_metadata.component_id.empty()) {
        return std::nullopt;
    }
    std::string json = "{\"name\":\"Microsoft.Gaming.GDKMiddleware.SdkComponentInitialized\"";
    append_field(json, "schemaVer", std::string_view("1.0.0"));
    append_field(json, "componentId", p_metadata.component_id);
    append_version(json, "componentVersion", p_metadata.component_version);
    append_field(json, "componentKind", COMPONENT_KIND_ENGINE_ADDON);
    append_field(json, "developmentContext", context);
    append_field(json, "engineName", std::string_view("Godot"));
    append_version(json, "engineVersion", p_metadata.engine_version);
    append_version(json, "gamingRuntimeVersion", p_metadata.gaming_runtime_version);
    append_version(json, "gdkBuildSdkVersion", p_metadata.gdk_build_sdk_version);
    json += '}';
    return json;
}

} // namespace initialization_telemetry
