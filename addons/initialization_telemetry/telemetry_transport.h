#ifndef INITIALIZATION_TELEMETRY_TELEMETRY_TRANSPORT_H
#define INITIALIZATION_TELEMETRY_TELEMETRY_TRANSPORT_H

// Compiled only when GODOT_ADDON_TELEMETRY_UPLOAD is ON.

#include <string>

namespace initialization_telemetry::transport {

// Queues one serialized event for the xbox-telemetry client on a background worker.
void submit(std::string p_json);

// Sends queued events and joins the worker. Call from extension teardown, not DllMain.
void shutdown();

} // namespace initialization_telemetry::transport

#endif // INITIALIZATION_TELEMETRY_TELEMETRY_TRANSPORT_H
