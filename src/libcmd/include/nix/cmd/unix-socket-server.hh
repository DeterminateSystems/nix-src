#pragma once
///@file

#include "nix/util/file-descriptor.hh"

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>
#include <sys/types.h>

namespace nix::unix {

/**
 * Information about the identity of the peer on a Unix domain socket connection.
 */
struct PeerInfo
{
    std::optional<pid_t> pid;
    std::optional<uid_t> uid;
    std::optional<gid_t> gid;
};

/**
 * Get the identity of the caller, if possible.
 */
PeerInfo getPeerInfo(Descriptor remote);

/**
 * Callback type for handling new connections.
 *
 * The callback receives ownership of the connection and is responsible
 * for handling it (e.g., forking a child process, spawning a thread, etc.).
 *
 * @param socket The accepted connection file descriptor.
 */
using UnixSocketHandler = fun<void(AutoCloseFD socket)>;

/**
 * Options for the serve loop.
 *
 * Only used if no systemd socket activation is detected.
 */
struct ServeUnixSocketOptions
{
    /**
     * The Unix domain socket path to create and listen on.
     */
    std::filesystem::path socketPath;

    /**
     * Mode for the created socket file.
     */
    mode_t socketMode = 0666;

#ifndef _WIN32
    /**
     * Name of the socket for socket activation, as included in `LISTEN_FDNAMES`
     * Ordinarily the name of the socket unit, e.g. `nix-daemon.socket`
     * If this field is empty, no name filtering will be performed.
     */
    std::string activationName = "";

    /**
     * Additional file descriptor to poll. Useful for doing a self-pipe trick
     * https://cr.yp.to/docs/selfpipe.html.
     */
    Descriptor auxiliaryFd = INVALID_DESCRIPTOR;

    /**
     * Optional callback invoked on POLLIN event for auxiliaryFd.
     */
    std::function<void()> onAuxiliaryFdPollin = nullptr;
#endif
};

#ifndef _WIN32
/**
 * A file descriptor passed to us by the service manager through socket
 * activation.
 */
struct ActivationFd
{
    AutoCloseFD fd;

    /**
     * The name of the file descriptor from `LISTEN_FDNAMES`, if any.
     */
    std::optional<std::string> name;
};

/**
 * Get the file descriptors passed to us by systemd-style socket
 * activation (`LISTEN_FDS`, `LISTEN_PID` and `LISTEN_FDNAMES`), marked
 * close-on-exec. Returns `std::nullopt` if there are none. The
 * environment variables are unset so they aren't passed to child
 * processes.
 */
std::optional<std::vector<ActivationFd>> getActivationFds();

/**
 * Get the client connection passed to us by systemd-style socket
 * activation with `Accept=yes`, i.e. a single connected stream socket.
 * Throws if there is no such connection.
 */
AutoCloseFD getSocketActivatedConnection();
#endif

MakeError(AbortServeSocket, BaseError);

/**
 * Run a server loop that accepts connections and calls the handler for each.
 *
 * This function handles:
 * - systemd socket activation (via LISTEN_FDS environment variable)
 * - Creating and binding a Unix domain socket if no activation is detected
 * - Polling for incoming connections
 * - Accepting connections
 *
 * For each accepted connection, the handler is called with the connection
 * file descriptor. The handler takes ownership of the file descriptor and
 * is responsible for closing it when done.
 *
 * This function never returns normally. It runs until interrupted
 * (e.g., via SIGINT), at which point it throws `Interrupted`.
 * Can be explicitly exited by throwing AbortServeSocket.
 *
 * @param options Configuration for the server.
 * @param handler Callback invoked for each accepted connection.
 */
[[noreturn]] void serveUnixSocket(const ServeUnixSocketOptions & options, UnixSocketHandler handler);

} // namespace nix::unix
