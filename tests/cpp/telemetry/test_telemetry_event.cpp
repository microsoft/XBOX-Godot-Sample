#include "doctest.h"
#include "../../../addons/initialization_telemetry/telemetry_event.h"

#include <windows.h>

using namespace initialization_telemetry;

namespace {

InitializationMetadata editor_metadata() {
    InitializationMetadata metadata;
    metadata.component_id = "godot_playfab";
    metadata.component_version = "0.3.0";
    metadata.decision = DevelopmentDecision::editor;
    metadata.engine_version = "4.6.2";
    metadata.gaming_runtime_version = "10.0.26100.4202";
    metadata.gdk_build_sdk_version = "250400";
    return metadata;
}

} // namespace

TEST_CASE("telemetry suppression reads the process environment without Boolean parsing") {
    SetEnvironmentVariableW(L"GODOT_ADDON_SUPPRESS_TELEMETRY", nullptr);
    CHECK(process_suppression() == EnvironmentSuppression::absent_or_empty);
    for (const auto *value : { L"0", L"false", L" ", L"\t", L"1", L"true" }) {
        SetEnvironmentVariableW(L"GODOT_ADDON_SUPPRESS_TELEMETRY", value);
        CHECK(process_suppression() == EnvironmentSuppression::suppressed);
    }
    SetEnvironmentVariableW(L"GODOT_ADDON_SUPPRESS_TELEMETRY", nullptr);
}

TEST_CASE("telemetry versions follow the schema's numeric version pattern") {
    for (const auto *value : { "4", "4.6", "4.6.2", "10.0.26100.4202" }) {
        CHECK(valid_version(value));
    }
    for (const auto *value : { "", "4.6.2.1.0", "4.6-stable", "4..6", ".4", "4.", "v4", "0.3.0-beta" }) {
        CHECK_FALSE(valid_version(value));
    }
    CHECK(valid_version(std::string(32, '1')));
    CHECK_FALSE(valid_version(std::string(33, '1')));
    CHECK(join_version({ 4, 6, 2 }) == "4.6.2");
}

TEST_CASE("SdkComponentInitialized serializes the 1.0.0 contract for eligible decisions") {
    const auto json = initialized_event_json(editor_metadata());
    REQUIRE(json);
    CHECK(*json == R"({"name":"Microsoft.Gaming.GDKMiddleware.SdkComponentInitialized","schemaVer":"1.0.0",)"
                   R"("componentId":"godot_playfab","componentVersion":"0.3.0","componentKind":3,"developmentContext":1,)"
                   R"("engineName":"Godot","engineVersion":"4.6.2","gamingRuntimeVersion":"10.0.26100.4202",)"
                   R"("gdkBuildSdkVersion":"250400"})");

    InitializationMetadata runtime = editor_metadata();
    runtime.decision = DevelopmentDecision::development_runtime;
    CHECK(initialized_event_json(runtime)->find(R"("developmentContext":3)") != std::string::npos);
    runtime.decision = DevelopmentDecision::editor_runtime;
    CHECK(initialized_event_json(runtime)->find(R"("developmentContext":2)") != std::string::npos);
    runtime.component_id = "godot_gdk";
    CHECK(initialized_event_json(runtime)->find(R"("componentId":"godot_gdk")") != std::string::npos);
}

TEST_CASE("component identifiers are nonempty strings without a shared product enum") {
    InitializationMetadata metadata = editor_metadata();
    metadata.component_id = "other.product";
    const auto other = initialized_event_json(metadata);
    REQUIRE(other);
    CHECK(other->find(R"("componentId":"other.product")") != std::string::npos);

    metadata.component_id = R"(other "SDK"\component)";
    const auto escaped = initialized_event_json(metadata);
    REQUIRE(escaped);
    const std::string escaped_component = R"("componentId":"other \"SDK\"\\component")";
    CHECK(escaped->find(escaped_component) != std::string::npos);

    metadata.component_id.clear();
    CHECK_FALSE(initialized_event_json(metadata));
}

TEST_CASE("SdkComponentInitialized omits unavailable versions and never serializes ineligible decisions") {
    InitializationMetadata metadata = editor_metadata();
    metadata.component_version = "0.3.0-dev";
    metadata.engine_version = "";
    metadata.gaming_runtime_version = "";
    metadata.gdk_build_sdk_version = "999999x";
    const auto json = initialized_event_json(metadata);
    REQUIRE(json);
    for (const auto *field : { "componentVersion", "engineVersion", "gamingRuntimeVersion", "gdkBuildSdkVersion",
                 "executionRuntimeName", "executionRuntimeVersion" }) {
        CHECK(json->find(field) == std::string::npos);
    }

    for (const auto decision : { DevelopmentDecision::suppressed, DevelopmentDecision::packaged,
                 DevelopmentDecision::unavailable, DevelopmentDecision::conflicting, DevelopmentDecision::release }) {
        metadata.decision = decision;
        CHECK_FALSE(initialized_event_json(metadata));
    }
}

TEST_CASE("title identifiers are collected locally but never serialized under schema 1.0.0") {
    InitializationMetadata metadata = editor_metadata();
    metadata.xbox_title_id = "1A2B3C4D";
    metadata.playfab_title_id = "ABCDE";
    const auto json = initialized_event_json(metadata);
    REQUIRE(json);
    CHECK(*json == *initialized_event_json(editor_metadata()));
    for (const auto *text : { "1A2B3C4D", "ABCDE", "itleId", "title" }) {
        CHECK(json->find(text) == std::string::npos);
    }
}

TEST_CASE("string values escape JSON control characters") {
    InitializationMetadata metadata = editor_metadata();
    metadata.component_id = std::string("a\nb\tc") + '\x01';
    const auto json = initialized_event_json(metadata);
    REQUIRE(json);
    CHECK(json->find(R"("componentId":"a\nb\tc\u0001")") != std::string::npos);
}