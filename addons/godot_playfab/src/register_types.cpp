#include "register_types.h"
#include "../../initialization_telemetry/godot_telemetry.h"

#include <gdextension_interface.h>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/core/version.hpp>
#include <godot_cpp/godot.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

#include "playfab.h"
#include "playfab_gamesaves.h"
#include "playfab_leaderboards.h"
#include "playfab_multiplayer.h"
#include "playfab_party.h"
#include "playfab_pending_signal.h"
#include "playfab_result.h"
#include "playfab_user.h"
#include "playfab_users.h"
#include "api/playfab_api_services.h"

using namespace godot;

static PlayFab *playfab_singleton = nullptr;
static int playfab_extension_ref_count = 0;

namespace {

constexpr const char *PLAYFAB_RUNTIME_EMBED_DISPATCH_SETTING = "playfab/runtime/embed_dispatch";
constexpr bool PLAYFAB_RUNTIME_EMBED_DISPATCH_DEFAULT = true;
constexpr const char *PLAYFAB_RUNTIME_INITIALIZE_ON_STARTUP_SETTING = "playfab/runtime/initialize_on_startup";
constexpr bool PLAYFAB_RUNTIME_INITIALIZE_ON_STARTUP_DEFAULT = false;
constexpr const char *PLAYFAB_TITLE_ID_SETTING = "playfab/runtime/title_id";
constexpr const char *PLAYFAB_TITLE_ID_DEFAULT = "";
constexpr const char *PLAYFAB_ENDPOINT_SETTING = "playfab/runtime/endpoint";
constexpr const char *PLAYFAB_ENDPOINT_DEFAULT = "";
constexpr const char *PLAYFAB_PARTY_LOCAL_UDP_BIND_PORT_SETTING = "playfab/party/local_udp_socket_bind_port";
constexpr int PLAYFAB_PARTY_LOCAL_UDP_BIND_PORT_DEFAULT = -1;
constexpr const char *PLAYFAB_RUNTIME_SINGLETON_NAME_SETTING = "playfab/runtime/singleton_name";
constexpr const char *PLAYFAB_RUNTIME_SINGLETON_NAME_DEFAULT = "PlayFab";

// Name the singleton was actually registered under. Captured at initialize
// time so uninitialize unregisters the same name even if the project setting
// is edited while the extension is loaded. Function-local so the String is
// constructed on first use: a file-scope String would run its constructor from
// DllMain, before the GDExtension interface pointers exist, and fail the load.
String &registered_singleton_name() {
    static String name;
    return name;
}

void register_string_project_setting(ProjectSettings *p_project_settings, const char *p_name, const String &p_default_value, bool p_basic = true) {
    if (!p_project_settings->has_setting(p_name)) {
        p_project_settings->set_setting(p_name, p_default_value);
    }

    p_project_settings->set_initial_value(p_name, p_default_value);
    p_project_settings->set_as_basic(p_name, p_basic);

    Dictionary setting_info;
    setting_info["name"] = p_name;
    setting_info["type"] = Variant::STRING;
    setting_info["hint"] = PROPERTY_HINT_NONE;
    setting_info["hint_string"] = "";
    p_project_settings->add_property_info(setting_info);
}

void register_playfab_project_settings() {
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (project_settings == nullptr) {
        return;
    }

    if (!project_settings->has_setting(PLAYFAB_RUNTIME_EMBED_DISPATCH_SETTING)) {
        project_settings->set_setting(PLAYFAB_RUNTIME_EMBED_DISPATCH_SETTING, PLAYFAB_RUNTIME_EMBED_DISPATCH_DEFAULT);
    }

    project_settings->set_initial_value(PLAYFAB_RUNTIME_EMBED_DISPATCH_SETTING, PLAYFAB_RUNTIME_EMBED_DISPATCH_DEFAULT);
    project_settings->set_as_basic(PLAYFAB_RUNTIME_EMBED_DISPATCH_SETTING, true);

    Dictionary setting_info;
    setting_info["name"] = PLAYFAB_RUNTIME_EMBED_DISPATCH_SETTING;
    setting_info["type"] = Variant::BOOL;
    setting_info["hint"] = PROPERTY_HINT_NONE;
    setting_info["hint_string"] = "";
    project_settings->add_property_info(setting_info);

    if (!project_settings->has_setting(PLAYFAB_RUNTIME_INITIALIZE_ON_STARTUP_SETTING)) {
        project_settings->set_setting(PLAYFAB_RUNTIME_INITIALIZE_ON_STARTUP_SETTING, PLAYFAB_RUNTIME_INITIALIZE_ON_STARTUP_DEFAULT);
    }

    project_settings->set_initial_value(PLAYFAB_RUNTIME_INITIALIZE_ON_STARTUP_SETTING, PLAYFAB_RUNTIME_INITIALIZE_ON_STARTUP_DEFAULT);
    project_settings->set_as_basic(PLAYFAB_RUNTIME_INITIALIZE_ON_STARTUP_SETTING, true);

    Dictionary initialize_on_startup_info;
    initialize_on_startup_info["name"] = PLAYFAB_RUNTIME_INITIALIZE_ON_STARTUP_SETTING;
    initialize_on_startup_info["type"] = Variant::BOOL;
    initialize_on_startup_info["hint"] = PROPERTY_HINT_NONE;
    initialize_on_startup_info["hint_string"] = "";
    project_settings->add_property_info(initialize_on_startup_info);

    register_string_project_setting(project_settings, PLAYFAB_TITLE_ID_SETTING, PLAYFAB_TITLE_ID_DEFAULT);
    register_string_project_setting(project_settings, PLAYFAB_ENDPOINT_SETTING, PLAYFAB_ENDPOINT_DEFAULT);
    register_string_project_setting(project_settings, PLAYFAB_RUNTIME_SINGLETON_NAME_SETTING, PLAYFAB_RUNTIME_SINGLETON_NAME_DEFAULT, false);

    // Opt-in override for PlayFab Party's PartyOption::LocalUdpSocketBindAddress.
    // Default -1 means "use the SDK's default bind address" — the right
    // choice for shipping games. Multi-process same-host scenarios (CI test
    // orchestrators, splitscreen dev iteration) set this to 0 so the OS
    // picks an ephemeral port and the SDK's preferred Game Core port doesn't
    // collide between sibling processes. A specific value 1-65535 pins to
    // that port. Per-call override is also available via the
    // [code]local_udp_port[/code] arg on [PlayFabParty.initialize_async].
    if (!project_settings->has_setting(PLAYFAB_PARTY_LOCAL_UDP_BIND_PORT_SETTING)) {
        project_settings->set_setting(PLAYFAB_PARTY_LOCAL_UDP_BIND_PORT_SETTING, PLAYFAB_PARTY_LOCAL_UDP_BIND_PORT_DEFAULT);
    }
    project_settings->set_initial_value(PLAYFAB_PARTY_LOCAL_UDP_BIND_PORT_SETTING, PLAYFAB_PARTY_LOCAL_UDP_BIND_PORT_DEFAULT);
    project_settings->set_as_basic(PLAYFAB_PARTY_LOCAL_UDP_BIND_PORT_SETTING, false);

    Dictionary local_udp_bind_port_info;
    local_udp_bind_port_info["name"] = PLAYFAB_PARTY_LOCAL_UDP_BIND_PORT_SETTING;
    local_udp_bind_port_info["type"] = Variant::INT;
    local_udp_bind_port_info["hint"] = PROPERTY_HINT_RANGE;
    local_udp_bind_port_info["hint_string"] = "-1,65535,1";
    project_settings->add_property_info(local_udp_bind_port_info);
}

// Resolves the Engine singleton name from `playfab/runtime/singleton_name`,
// falling back to "PlayFab" when the configured value is unusable. Rejecting a
// bad value instead of honouring it keeps the addon reachable: an
// unregisterable name would leave every `PlayFab.*` call in a project
// unresolved with no clue why.
String resolve_playfab_singleton_name() {
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (project_settings == nullptr) {
        return String(PLAYFAB_RUNTIME_SINGLETON_NAME_DEFAULT);
    }

    const String configured = String(project_settings->get_setting(
                                             PLAYFAB_RUNTIME_SINGLETON_NAME_SETTING,
                                             PLAYFAB_RUNTIME_SINGLETON_NAME_DEFAULT))
                                      .strip_edges();
    if (configured.is_empty() || configured == PLAYFAB_RUNTIME_SINGLETON_NAME_DEFAULT) {
        return String(PLAYFAB_RUNTIME_SINGLETON_NAME_DEFAULT);
    }

    if (!configured.is_valid_ascii_identifier()) {
        UtilityFunctions::push_warning(
                String("[PlayFab] Project setting '") + PLAYFAB_RUNTIME_SINGLETON_NAME_SETTING +
                "' is not a valid identifier ('" + configured + "'). Falling back to '" +
                PLAYFAB_RUNTIME_SINGLETON_NAME_DEFAULT + "'.");
        return String(PLAYFAB_RUNTIME_SINGLETON_NAME_DEFAULT);
    }

    if (Engine::get_singleton()->has_singleton(configured)) {
        UtilityFunctions::push_warning(
                String("[PlayFab] Project setting '") + PLAYFAB_RUNTIME_SINGLETON_NAME_SETTING + "' requests '" +
                configured + "', which is already a registered singleton. Falling back to '" +
                PLAYFAB_RUNTIME_SINGLETON_NAME_DEFAULT + "'.");
        return String(PLAYFAB_RUNTIME_SINGLETON_NAME_DEFAULT);
    }

    return configured;
}

bool is_embed_dispatch_enabled() {
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (project_settings == nullptr) {
        return PLAYFAB_RUNTIME_EMBED_DISPATCH_DEFAULT;
    }

    return static_cast<bool>(project_settings->get_setting(
            PLAYFAB_RUNTIME_EMBED_DISPATCH_SETTING,
            PLAYFAB_RUNTIME_EMBED_DISPATCH_DEFAULT));
}

#if GODOT_VERSION_MINOR >= 5
void playfab_frame_callback() {
    if (playfab_singleton == nullptr || !playfab_singleton->is_initialized() || !is_embed_dispatch_enabled()) {
        return;
    }

    playfab_singleton->dispatch();
}
#endif

} // namespace

void initialize_playfab_extension(ModuleInitializationLevel p_level) {
    if (p_level != MODULE_INITIALIZATION_LEVEL_SCENE) {
        return;
    }

    ++playfab_extension_ref_count;
    if (playfab_extension_ref_count > 1) {
        return;
    }
    initialization_telemetry::initialize();

    ClassDB::register_abstract_class<PlayFab>();
    ClassDB::register_class<PlayFabResult>();
    ClassDB::register_internal_class<PlayFabPendingSignal>();
    ClassDB::register_class<PlayFabUser>();
    ClassDB::register_class<PlayFabUsers>();
    ClassDB::register_class<PlayFabGameSaves>();
    ClassDB::register_class<PlayFabLeaderboards>();
    ClassDB::register_class<PlayFabAccounts>();
    ClassDB::register_class<PlayFabCatalog>();
    ClassDB::register_class<PlayFabCloudScript>();
    ClassDB::register_class<PlayFabEntityData>();
    ClassDB::register_class<PlayFabEvents>();
    ClassDB::register_class<PlayFabExperimentation>();
    ClassDB::register_class<PlayFabFriends>();
    ClassDB::register_class<PlayFabGroups>();
    ClassDB::register_class<PlayFabInventory>();
    ClassDB::register_class<PlayFabLocalization>();
    ClassDB::register_class<PlayFabPlayerData>();
    ClassDB::register_class<PlayFabStatistics>();
    ClassDB::register_class<PlayFabTitleData>();
    ClassDB::register_class<PlayFabMultiplayerConfig>();
    ClassDB::register_class<PlayFabLobbyConfig>();
    ClassDB::register_class<PlayFabLobbyUpdateConfig>();
    ClassDB::register_class<PlayFabLobbyJoinConfig>();
    ClassDB::register_class<PlayFabLobbySearchFriendsFilter>();
    ClassDB::register_class<PlayFabLobbySearchConfig>();
    ClassDB::register_class<PlayFabLobbyMember>();
    ClassDB::register_class<PlayFabLobbyInvite>();
    ClassDB::register_class<PlayFabLobbySummary>();
    ClassDB::register_class<PlayFabLobbySearchResult>();
    ClassDB::register_class<PlayFabLobbyStateChange>();
    ClassDB::register_class<PlayFabLobby>();
    ClassDB::register_class<PlayFabMatchmakingMember>();
    ClassDB::register_class<PlayFabMatchmakingTicketConfig>();
    ClassDB::register_class<PlayFabMatchDetails>();
    ClassDB::register_class<PlayFabMatchTicket>();
    ClassDB::register_class<PlayFabMatchTicketStateChange>();
    ClassDB::register_class<PlayFabMultiplayerStateChange>();
    ClassDB::register_class<PlayFabMultiplayer>();
    ClassDB::register_class<PlayFabPartyConfig>();
    ClassDB::register_class<PlayFabPartyTextMessageConfig>();
    ClassDB::register_class<PlayFabPartyTextToSpeechProfile>();
    ClassDB::register_class<PlayFabPartyMember>();
    ClassDB::register_class<PlayFabPartyChatMessage>();
    ClassDB::register_class<PlayFabPartyChatStateChange>();
    ClassDB::register_class<PlayFabPartyChatControl>();
    ClassDB::register_class<PlayFabPartyChat>();
    ClassDB::register_class<PlayFabPartyNetworkStateChange>();
    ClassDB::register_class<PlayFabPartyNetwork>();
    ClassDB::register_class<PlayFabPartyPeer>();
    ClassDB::register_class<PlayFabParty>();

    playfab_singleton = memnew(PlayFab);
    register_playfab_project_settings();
    registered_singleton_name() = resolve_playfab_singleton_name();
    Engine::get_singleton()->register_singleton(registered_singleton_name(), PlayFab::get_singleton());
}

void uninitialize_playfab_extension(ModuleInitializationLevel p_level) {
    if (p_level != MODULE_INITIALIZATION_LEVEL_SCENE || playfab_extension_ref_count == 0) {
        return;
    }

    --playfab_extension_ref_count;
    if (playfab_extension_ref_count > 0) {
        return;
    }

    if (!registered_singleton_name().is_empty()) {
        Engine::get_singleton()->unregister_singleton(registered_singleton_name());
        registered_singleton_name() = String();
    }

    if (playfab_singleton != nullptr) {
        memdelete(playfab_singleton);
        playfab_singleton = nullptr;
    }
    initialization_telemetry::shutdown();
}

extern "C" {

GDExtensionBool GDE_EXPORT playfab_addon_init(
        GDExtensionInterfaceGetProcAddress p_get_proc_address,
        GDExtensionClassLibraryPtr p_library,
        GDExtensionInitialization *r_initialization) {
    GDExtensionBinding::InitObject init_obj(p_get_proc_address, p_library, r_initialization);

    init_obj.register_initializer(initialize_playfab_extension);
    init_obj.register_terminator(uninitialize_playfab_extension);
#if GODOT_VERSION_MINOR >= 5
    init_obj.register_frame_callback(playfab_frame_callback);
#endif
    // The per-frame dispatch pump is registered with the engine only during
    // CORE-level init (godot-cpp's register_main_loop_callbacks). On editor
    // hot-reload the engine re-initializes an extension from its declared minimum
    // level upward, so a SCENE minimum would skip CORE and silently drop the pump,
    // leaving every await *_async() hung with no notice. Declaring CORE instead makes
    // the engine return LOAD_STATUS_NEEDS_RESTART on reload (an explicit "restart
    // required" prompt); cold start/export are unaffected (first load always inits
    // from CORE regardless of this minimum).
    init_obj.set_minimum_library_initialization_level(MODULE_INITIALIZATION_LEVEL_CORE);

    return init_obj.init();
}

} // extern "C"
