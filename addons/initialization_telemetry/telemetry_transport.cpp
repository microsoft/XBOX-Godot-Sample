#include "telemetry_transport.h"
#include "telemetry_event.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <activation.h>
#include <inspectable.h>
#include <objbase.h>

#include <condition_variable>
#include <deque>
#include <exception>
#include <mutex>
#include <thread>
#include <utility>

// The client is reached through its raw WinRT ABI. Every combase entry point is resolved at run
// time, so this file adds no static imports to the addon DLL, and the DLL still loads where the
// client (or its CRT forwarders) is absent, for example on console.

namespace initialization_telemetry::transport {
namespace {

constexpr wchar_t CLIENT_DLL[] = L"Microsoft.Xbox.Telemetry.dll";
constexpr wchar_t CLIENT_CLASS[] = L"Microsoft.Xbox.Telemetry.TelemetryClient";
constexpr wchar_t EVENT_NAMESPACE[] = L"Microsoft.Gaming.GDKMiddleware";
constexpr DWORD PROCESS_LOCK_TIMEOUT_MS = 5000;

// Microsoft.Xbox.Telemetry.ITelemetryClientStatics {CF4DA197-D710-5015-B7F0-5C83CCA9F1BD}
constexpr IID IID_TELEMETRY_CLIENT_STATICS = { 0xCF4DA197, 0xD710, 0x5015, { 0xB7, 0xF0, 0x5C, 0x83, 0xCC, 0xA9, 0xF1, 0xBD } };

// Vtable order follows Microsoft.Xbox.Telemetry.winmd (package 0.7.0.261112001).
struct ITelemetryClientStatics : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE CreateInstance(HSTRING p_ingestion_key, IInspectable **r_client) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateInstance2(IInspectable *p_configuration, IInspectable **r_client) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDefaultIngestionKey(HSTRING *r_key) = 0;
};

struct ITelemetryClient : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE Shutdown() = 0;
    virtual HRESULT STDMETHODCALLTYPE TraceEvent(HSTRING p_json) = 0;
    virtual HRESULT STDMETHODCALLTYPE UpdateConfigOptions(IInspectable *p_options) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetCollectOptionalData(boolean p_value) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCollectOptionalData(boolean *r_value) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEnableDeidentification(boolean p_value) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetEnableDeidentification(boolean *r_value) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetCustomCommonProperty(HSTRING p_name, IInspectable *p_value) = 0;
    virtual HRESULT STDMETHODCALLTYPE RemoveCustomCommonProperty(HSTRING p_name) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetCustomCommonProperty2(HSTRING p_name, IInspectable *p_value, int32_t p_kind) = 0;
    virtual HRESULT STDMETHODCALLTYPE AllowEventNamespace(HSTRING p_namespace) = 0;
};

struct Combase {
    decltype(&::CoInitializeEx) co_initialize = nullptr;
    decltype(&::CoUninitialize) co_uninitialize = nullptr;
    HRESULT(WINAPI *create_string)(PCNZWCH, UINT32, HSTRING *) = nullptr;
    HRESULT(WINAPI *delete_string)(HSTRING) = nullptr;

    bool load() {
        HMODULE module = GetModuleHandleW(L"combase.dll");
        if (module == nullptr) {
            module = LoadLibraryExW(L"combase.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        if (module == nullptr) {
            return false;
        }
        co_initialize = reinterpret_cast<decltype(co_initialize)>(GetProcAddress(module, "CoInitializeEx"));
        co_uninitialize = reinterpret_cast<decltype(co_uninitialize)>(GetProcAddress(module, "CoUninitialize"));
        create_string = reinterpret_cast<decltype(create_string)>(GetProcAddress(module, "WindowsCreateString"));
        delete_string = reinterpret_cast<decltype(delete_string)>(GetProcAddress(module, "WindowsDeleteString"));
        return co_initialize && co_uninitialize && create_string && delete_string;
    }
};

Combase combase;

class String {
    HSTRING value = nullptr;

public:
    String() = default;
    explicit String(const std::wstring &p_text) {
        if (FAILED(combase.create_string(p_text.c_str(), static_cast<UINT32>(p_text.size()), &value))) {
            value = nullptr;
        }
    }
    ~String() {
        if (value != nullptr) {
            combase.delete_string(value);
        }
    }
    String(const String &) = delete;
    String &operator=(const String &) = delete;
    HSTRING get() const { return value; }
    HSTRING *put() { return &value; }
};

template <typename T>
class Ptr {
    T *value = nullptr;

public:
    Ptr() = default;
    ~Ptr() {
        if (value != nullptr) {
            value->Release();
        }
    }
    Ptr(const Ptr &) = delete;
    Ptr &operator=(const Ptr &) = delete;
    T *operator->() const { return value; }
    T *get() const { return value; }
    T **put() { return &value; }
};

std::wstring widen(const std::string &p_utf8) {
    if (p_utf8.empty()) {
        return std::wstring();
    }
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, p_utf8.data(), static_cast<int>(p_utf8.size()), nullptr, 0);
    if (length <= 0) {
        return std::wstring();
    }
    std::wstring wide(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, p_utf8.data(), static_cast<int>(p_utf8.size()), wide.data(), length);
    return wide;
}

std::mutex queue_mutex;
std::condition_variable queue_signal;
std::deque<std::string> queue;
std::thread worker;
bool stopping = false;

// The client wraps a process-wide 1DS LogManager and allows one live instance, while
// godot_gdk and godot_playfab are separate DLLs. Serialize each client lifecycle across them.
class ProcessLock {
    HANDLE handle = nullptr;
    bool held = false;
    bool timed_out = false;

public:
    ProcessLock() {
        const std::wstring name = L"Local\\Microsoft.Gaming.GDKMiddleware.Telemetry." +
                std::to_wstring(GetCurrentProcessId());
        handle = CreateMutexW(nullptr, FALSE, name.c_str());
        if (handle != nullptr) {
            const DWORD wait = WaitForSingleObject(handle, PROCESS_LOCK_TIMEOUT_MS);
            held = wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED;
            timed_out = wait == WAIT_TIMEOUT;
        }
    }
    ~ProcessLock() {
        if (held) {
            ReleaseMutex(handle);
        }
        if (handle != nullptr) {
            CloseHandle(handle);
        }
    }
    ProcessLock(const ProcessLock &) = delete;
    ProcessLock &operator=(const ProcessLock &) = delete;
    bool is_held() const { return held; }
    bool did_time_out() const { return timed_out; }
};

// Unpackaged hosts such as Godot.exe carry no activatable-class registrations, and each addon
// ships its own copy of the client. Reuse whichever copy is already loaded so the process has
// one LogManager, otherwise load the copy beside this addon (editor) or the executable (export)
// so its CRT forwarders resolve from the same directory.
HMODULE client_module() {
    if (HMODULE loaded = GetModuleHandleW(CLIENT_DLL)) {
        return loaded;
    }
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&client_module), &self)) {
        return nullptr;
    }
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD length = GetModuleFileNameW(self, path.data(), static_cast<DWORD>(path.size()));
        if (length == 0) {
            return nullptr;
        }
        if (length < path.size()) {
            path.resize(length);
            break;
        }
        path.resize(path.size() * 2);
    }
    path.resize(path.find_last_of(L'\\') + 1);
    path += CLIENT_DLL;
    // Never freed: the client's transport threads may outlive Shutdown().
    if (HMODULE beside_addon = LoadLibraryExW(path.c_str(), nullptr,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS)) {
        return beside_addon;
    }
    return LoadLibraryExW(CLIENT_DLL, nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
}

bool emit(const std::string &p_json) {
    ProcessLock lock;
    if (!lock.is_held()) {
        if (lock.did_time_out()) {
            OutputDebugStringW(L"[Initialization telemetry] Timed out waiting for the process telemetry lock; event dropped.\n");
        }
        return false;
    }
    HMODULE module = client_module();
    if (module == nullptr) {
        return false;
    }
    using GetActivationFactory = HRESULT(WINAPI *)(HSTRING, IActivationFactory **);
    const auto get_factory = reinterpret_cast<GetActivationFactory>(GetProcAddress(module, "DllGetActivationFactory"));
    if (get_factory == nullptr) {
        return false;
    }
    const String class_name(CLIENT_CLASS);
    Ptr<IActivationFactory> factory;
    Ptr<ITelemetryClientStatics> statics;
    if (class_name.get() == nullptr || FAILED(get_factory(class_name.get(), factory.put())) ||
            FAILED(factory->QueryInterface(IID_TELEMETRY_CLIENT_STATICS, reinterpret_cast<void **>(statics.put())))) {
        return false;
    }
    String key;
    Ptr<IInspectable> instance;
    if (FAILED(statics->GetDefaultIngestionKey(key.put())) || FAILED(statics->CreateInstance(key.get(), instance.put()))) {
        return false;
    }
    // The default interface of TelemetryClient is ITelemetryClient.
    auto *client = reinterpret_cast<ITelemetryClient *>(instance.get());
    const String event_namespace(EVENT_NAMESPACE);
    const String json(widen(p_json));
    if (event_namespace.get() == nullptr || json.get() == nullptr) {
        client->Shutdown();
        return false;
    }
    // Payloads carry no user, device or title identifiers; the eligibility gate already ran.
    const bool traced = SUCCEEDED(client->AllowEventNamespace(event_namespace.get())) &&
            SUCCEEDED(client->SetCollectOptionalData(true)) &&
            SUCCEEDED(client->TraceEvent(json.get()));
    client->Shutdown();
    return traced;
}

void run() {
    const bool loaded = combase.load();
    const HRESULT apartment = loaded ? combase.co_initialize(nullptr, COINIT_MULTITHREADED) : E_FAIL;
    if (FAILED(apartment)) {
        OutputDebugStringW(L"[Initialization telemetry] COM apartment initialization failed; queued events will be dropped.\n");
    }
    std::unique_lock lock(queue_mutex);
    for (;;) {
        queue_signal.wait(lock, [] { return stopping || !queue.empty(); });
        if (queue.empty()) {
            break;
        }
        std::string json = std::move(queue.front());
        queue.pop_front();
        lock.unlock();
        if (SUCCEEDED(apartment) && process_suppression() == EnvironmentSuppression::absent_or_empty && !emit(json)) {
            OutputDebugStringW(L"[Initialization telemetry] xbox-telemetry emission failed; addon initialization is unaffected.\n");
        }
        lock.lock();
    }
    lock.unlock();
    if (SUCCEEDED(apartment)) {
        combase.co_uninitialize();
    }
}

} // namespace

void submit(std::string p_json) {
    try {
        std::lock_guard lock(queue_mutex);
        if (stopping) {
            OutputDebugStringW(L"[Initialization telemetry] Transport is stopping; event dropped.\n");
            return;
        }
        if (!worker.joinable()) {
            worker = std::thread(run);
        }
        queue.push_back(std::move(p_json));
        queue_signal.notify_one();
    } catch (const std::exception &) {
        OutputDebugStringW(L"[Initialization telemetry] Could not queue event; addon initialization is unaffected.\n");
    }
}

void shutdown() {
    {
        std::lock_guard lock(queue_mutex);
        stopping = true;
    }
    queue_signal.notify_one();
    if (worker.joinable()) {
        worker.join();
    }
    std::lock_guard lock(queue_mutex);
    stopping = false;
}

} // namespace initialization_telemetry::transport
