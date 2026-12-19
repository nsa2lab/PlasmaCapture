#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace hyprcapture::plasma {

struct RpcReply {
    bool        ok = false;
    std::string error;
    std::string payload; // full JSON response line
};

// Returns owner-only 0700 runtime directory for PlasmaCapture sockets
// ($XDG_RUNTIME_DIR/plasmacapture, fallback /dev/shm/plasmacapture-$UID, /tmp/plasmacapture-$UID).
std::string daemonRuntimeDir();

std::string controlSocketPath();
std::string lockSocketPath();
std::string recordingSocketPath();

// Locate the installed or sibling executable (e.g. "plasmacapture", "plasmacapture-ui").
std::optional<std::string> findProgramExecutable(std::string_view name, std::string_view configuredOverride = {});

// Sends one newline-terminated JSON object to the PlasmaCapture daemon control socket.
// If autoStart is true and the daemon is not yet listening, launches `plasmacapture daemon`
// detached and waits briefly for control.sock to accept connections.
RpcReply sendDaemonRequest(const std::string& jsonLine, int timeoutMs = 15000, bool autoStart = false);

// Helper: checks if the daemon is currently listening on control.sock.
bool isDaemonRunning();

// Starts `plasmacapture daemon` detached if not already running, waiting up to waitMs for readiness.
bool ensureDaemonRunning(int waitMs = 3000, std::string* errorOut = nullptr);

} // namespace hyprcapture::plasma
