///@file

#include "nix/util/signals.hh"
#include "nix/cmd/command.hh"
#include "nix/main/shared.hh"
#include "nix/store/local-store.hh"
#include "nix/store/uds-remote-store.hh"
#include "nix/store/remote-store.hh"
#include "nix/store/remote-store-connection.hh"
#include "nix/store/store-open.hh"
#include "nix/util/serialise.hh"
#include "nix/util/file-descriptor.hh"
#include "nix/util/strings.hh"
#include "nix/store/globals.hh"
#include "nix/util/config-global.hh"
#include "nix/store/derivations.hh"
#include "nix/cmd/legacy.hh"
#include "nix/cmd/unix-socket-server.hh"
#include "nix/store/daemon.hh"
#include "man-pages.hh"
#include "otel-logger.hh"
#include "nix/util/socket.hh"
#include "nix/util/users.hh"
#include "nix/util/current-process.hh"
#include "nix/util/system-error.hh"

#include <algorithm>
#include <climits>
#include <cstring>
#include <variant>

#include <unistd.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <poll.h>
#include <errno.h>
#include <fcntl.h>

#if defined(__APPLE__)
#  include <membership.h>
#endif
#ifdef __linux__
#  include "nix/util/cgroup.hh"
#endif

namespace nix {

/**
 * Set up distributed tracing for a daemon connection: create a span
 * covering the connection's lifetime, parented under the trace
 * context received from the client, if any. No-op unless
 * OpenTelemetry export is configured.
 *
 * Note that `main()` deliberately doesn't set up tracing for the
 * daemon, so this is where it happens, once per connection (which is
 * once per process, since the listening daemon re-executes itself in
 * `--stdio` mode for every connection).
 */
static void setupConnectionTelemetry(std::string_view traceparent)
{
    initOtel("nix-daemon", "daemon connection", traceparent, /*isServer=*/true);
}

/**
 * Settings related to authenticating clients for the Nix daemon.
 *
 * For pipes we have little good information about the client side, but
 * for Unix domain sockets we do. So currently these options implemented
 * mandatory access control based on user names and group names (looked
 * up and translated to UID/GIDs in the CLI process that runs the code
 * in this file).
 *
 * No code outside of this file knows about these settings (this is not
 * exposed in a header); all authentication and authorization happens in
 * `daemon.cc`.
 */
struct AuthorizationSettings : Config
{

    Setting<Strings> trustedUsers{
        this,
        {"root"},
        "trusted-users",
        R"(
          A list of user names, separated by whitespace.
          These users will have additional rights when connecting to the Nix daemon, such as the ability to specify additional [substituters](#conf-substituters), or to import unsigned realisations or unsigned input-addressed store objects.

          You can also specify groups by prefixing names with `@`.
          For instance, `@wheel` means all users in the `wheel` group.

          > **Warning**
          >
          > Adding a user to `trusted-users` is essentially equivalent to giving that user root access to the system.
          > For example, the user can access or replace store path contents that are critical for system security.
        )"};

    /**
     * Who we trust to use the daemon in safe ways
     */
    Setting<Strings> allowedUsers{
        this,
        {"*"},
        "allowed-users",
        R"(
          A list of user names, separated by whitespace.
          These users are allowed to connect to the Nix daemon.

          You can specify groups by prefixing names with `@`.
          For instance, `@wheel` means all users in the `wheel` group.
          Also, you can allow all users by specifying `*`.

          > **Note**
          >
          > Trusted users (set in [`trusted-users`](#conf-trusted-users)) can always connect to the Nix daemon.
        )"};
};

AuthorizationSettings authorizationSettings;

static GlobalConfig::Register rAuthorizationSettings(&authorizationSettings);

#ifndef __linux__
#  define SPLICE_F_MOVE 0

static ssize_t splice(int fd_in, void * off_in, int fd_out, void * off_out, size_t len, unsigned int flags)
{
    // We ignore most parameters, we just have them for conformance with the linux syscall
    std::vector<char> buf(8192);
    auto read_count = ::read(fd_in, buf.data(), buf.size());
    if (read_count == -1)
        return read_count;
    auto write_count = decltype(read_count)(0);
    while (write_count < read_count) {
        auto res = ::write(fd_out, buf.data() + write_count, read_count - write_count);
        if (res == -1)
            return res;
        write_count += res;
    }
    return read_count;
}
#endif

// The signal handler can run during static destruction; keep the pipe alive.
static unix::SelfPipe & sigChldPipe = *new unix::SelfPipe;

static void sigChldHandler(int sigNo)
{
    // Ensure we don't modify errno of whatever we've interrupted
    auto saved_errno = errno;
    /* Write to the self-pipe that gets polled in the accept loop. Pipe
       is non-blocking. https://man7.org/tlpi/code/online/dist/altio/self_pipe.c.html */
    auto res = ::write(sigChldPipe.pipe.writeSide.get(), "x", 1);
    if (res == -1 && errno != EAGAIN) {
        /* Something is deeply wrong. Can't call std::terminate here because our terminate
           handler is not safe for that. */
        abort();
    }
    errno = saved_errno;
}

static void setSigChldAction(bool autoReap)
{
    struct sigaction act, oact;
    act.sa_handler = autoReap ? sigChldHandler : SIG_DFL;
    sigfillset(&act.sa_mask);
    act.sa_flags = 0;
    if (sigaction(SIGCHLD, &act, &oact))
        throw SysError("setting SIGCHLD handler");
}

/**
 * @return Is the given user a member of this group?
 *
 * @param user User specified by username.
 * @param peer Information about the peer.
 *
 * @param group Group the user might be a member of.
 */
static bool matchUser(std::string_view user, [[maybe_unused]] const unix::PeerInfo & peer, const GroupEntry & gr)
{
    if (std::ranges::find(gr.members, user) != gr.members.end())
        return true;

#if defined(__APPLE__)
    if (peer.uid) {
        /* This is just a typedef to an array, so don't be confused when you see it passed seemingly by-value.
           The C-style array decays into a pointer. */
        uuid_t userUUID, groupUUID;
        if (!::mbr_uid_to_uuid(*peer.uid, userUUID) && !::mbr_gid_to_uuid(gr.gid, groupUUID)) {
            int ismember = 0;
            if (!::mbr_check_membership(userUUID, groupUUID, &ismember)) {
                return !!ismember;
            }
        }
    }
#endif

    return false;
}

/**
 * Does the given user (specified by user name and primary group name)
 * match the given user/group whitelist?
 *
 * If the list allows all users: Yes.
 *
 * If the username is in the set: Yes.
 *
 * If the groupname is in the set: Yes.
 *
 * If the user is in another group which is in the set: yes.
 *
 * Otherwise: No.
 */
static bool matchUser(
    const std::optional<std::string> & user,
    const std::optional<std::string> & group,
    const Strings & users,
    const unix::PeerInfo & peer)
{
    if (find(users.begin(), users.end(), "*") != users.end())
        return true;

    if (user && find(users.begin(), users.end(), *user) != users.end())
        return true;

    for (auto & i : users)
        if (i.substr(0, 1) == "@") {
            if (group && *group == i.substr(1))
                return true;
            auto gr = getGroupByName(i.substr(1));
            if (!gr)
                continue;
            if (user && matchUser(*user, peer, *gr))
                return true;
        }

    return false;
}

/**
 * Authenticate a potential client
 *
 * @param peer Information about other end of the connection, the client which
 * wants to communicate with us.
 *
 * @return A pair of a `TrustedFlag`, whether the potential client is trusted,
 * and the name of the user (useful for printing messages).
 *
 * If the potential client is not allowed to talk to us, we throw an `Error`.
 */
static std::pair<TrustedFlag, std::optional<std::string>> authPeer(const unix::PeerInfo & peer)
{
    TrustedFlag trusted = NotTrusted;

    auto pw = peer.uid ? getUserById(*peer.uid) : std::nullopt;
    auto user = pw         ? std::optional<std::string>(pw->name)
                : peer.uid ? std::optional(std::to_string(*peer.uid))
                           : std::nullopt;

    auto gr = peer.gid ? getGroupById(*peer.gid) : std::nullopt;
    auto group = gr         ? std::optional<std::string>(gr->name)
                 : peer.gid ? std::optional(std::to_string(*peer.gid))
                            : std::nullopt;

    const Strings & trustedUsers = authorizationSettings.trustedUsers;
    const Strings & allowedUsers = authorizationSettings.allowedUsers;

    if (matchUser(user, group, trustedUsers, peer))
        trusted = Trusted;

    if ((!trusted && !matchUser(user, group, allowedUsers, peer))
        || group == settings.getLocalSettings().buildUsersGroup)
        throw Error("user '%1%' is not allowed to connect to the Nix daemon", user.value_or("<unknown>"));

    return {trusted, std::move(user)};
}

/**
 * Decide whether to trust the client on the other end of a Unix domain
 * socket connection, and log the connection.
 *
 * @param forceTrustClientOpt If present, trust (or don't trust) the
 * client without looking at its credentials.
 *
 * @return Whether the client is trusted, and its identity (which is
 * unknown if `forceTrustClientOpt` is set).
 *
 * If the client is not allowed to connect, we tell it so and throw an
 * `Error`.
 */
static std::pair<TrustedFlag, unix::PeerInfo>
authenticateConnection(Descriptor remote, std::optional<TrustedFlag> forceTrustClientOpt)
{
    unix::PeerInfo peer;
    TrustedFlag trusted;
    std::optional<std::string> userName;

    if (forceTrustClientOpt)
        trusted = *forceTrustClientOpt;
    else {
        peer = unix::getPeerInfo(remote);
        try {
            std::tie(trusted, userName) = authPeer(peer);
        } catch (const Error & e) {
            // Don't just hang up on the user.
            FdSink sink(remote);
            sink << WORKER_MAGIC_ACCESS_DENIED;
            throw;
        }
    }

    printInfo(
        (std::string) "accepted connection from pid %1%, user %2%" + (trusted ? " (trusted)" : ""),
        peer.pid ? std::to_string(*peer.pid) : "<unknown>",
        userName.value_or("<unknown>"));

    return {trusted, peer};
}

/**
 * Run a server. The loop opens a socket and accepts new connections from that
 * socket.
 *
 * @param storeConfig The store configuration to use for opening stores.
 * @param forceTrustClientOpt If present, force trusting or not trusted
 * the client. Otherwise, decide based on the authentication settings
 * and user credentials (from the unix domain socket).
 */
static void daemonLoop(
    ref<const StoreConfig> storeConfig,
    std::optional<TrustedFlag> forceTrustClientOpt,
    std::filesystem::path socketPath)
{
    using namespace nix::unix;
    using namespace nix::daemon;

    sigChldPipe.create();

    // Get rid of children automatically; don't let them become zombies.
    setSigChldAction(true);

#ifdef __linux__
    if (settings.getLocalSettings().useCgroups) {
        experimentalFeatureSettings.require(Xp::Cgroups);

        //  This also sets the root cgroup to the current one.
        auto rootCgroup = linux::getRootCgroup();
        auto cgroupFS = linux::getCgroupFS();
        if (!cgroupFS)
            throw Error("cannot determine the cgroups file system");
        auto rootCgroupPath = *cgroupFS / rootCgroup.rel();
        if (!pathExists(rootCgroupPath))
            throw Error("expected cgroup directory %s", PathFmt(rootCgroupPath));
        auto daemonCgroupPath = rootCgroupPath / "nix-daemon";
        //  Create new sub-cgroup for the daemon.
        if (mkdir(daemonCgroupPath.c_str(), 0755) != 0 && errno != EEXIST)
            throw SysError("creating cgroup %s", PathFmt(daemonCgroupPath));
        //  Move daemon into the new cgroup.
        writeFile(daemonCgroupPath / "cgroup.procs", fmt("%d", getpid()));

        /* Now that the root cgroup has no processes, enable controllers
           for the per-build sibling cgroups so they get memory/io stats. */
        try {
            linux::enableCgroupControllers(rootCgroupPath);
        } catch (SystemError & e) {
            /* This is what we get when trying to violate the "no internal processes" rule. */
            if (e.is(std::errc::device_or_resource_busy))
                warn(
                    "could not enable cgroup controllers because current cgroup (%s) is not process-free",
                    PathFmt(rootCgroupPath));
            else
                warn("could not enable cgroup controllers for builds: %s", e.ec().message());
        }
    }
#endif

    /* Daemon workers are not supposed to crash, so this many crashes means
       something is badly wrong: stop serving. It is not an ASLR defence;
       each worker re-execs and gets its own address space layout. */
    unsigned crashCount = 0;
    static constexpr unsigned crashLimit = 64;

    /* We only want overrides from the cli, the nix.conf state will get picked up
       immediately without needing to restart the daemon acceptor process (us). */
    const OsString workerConfig = globalConfig.toKeyValue(/*overriddenOnly=*/true);

    /* Path to ourselves, for starting a daemon worker for handling each connection. */
    std::optional<std::filesystem::path> selfProgramPath;

#if defined(__linux__) || defined(__CYGWIN__) || defined(__gnu_hurd__)
    /* When /proc/self/exe is available, execute it directly. */
    selfProgramPath = "/proc/self/exe";
#else
    selfProgramPath = getSelfExe();
    if (!selfProgramPath)
        throw Error("can't figure out the path to current executable for starting a daemon worker");

    /* Just a sanity check. We shouldn't depend on the working directory. */
    if (!selfProgramPath->is_absolute())
        throw Error("path to the current executable %1% is unexpectedly not absolute", PathFmt(*selfProgramPath));
#endif

    OsStringMap workerEnv = getEnvOs();
    /* This will include the store reference for the worker to use. Don't use storeConfig.getReference()!
       It doesn't actually roundtrip. Note that a relative path shorthand will be resolved by StoreReference::parse
       called during option parsing (quite janky). */
    workerEnv[OS_STR("NIX_CONFIG")] = workerConfig;

#ifdef __linux__
    /* Workers start in the `nix-daemon` sub-cgroup created above, so their
       own cgroup is the wrong parent for build cgroups: it has processes,
       so it cannot delegate the controllers we enabled. */
    if (settings.getLocalSettings().useCgroups)
        workerEnv["_NIX_DAEMON_ROOT_CGROUP"] = linux::getRootCgroup().abs();
#endif

    /* lvlInfo is the default used by nix-daemon (or anything using RegisterLegacyCommand for that matter). */
    std::vector<OsString> workerVerbosityFlags = [&]() -> std::vector<OsString> {
        if (verbosity > lvlInfo)
            return {OS_STR("-") + OsString((std::to_underlying(verbosity) - std::to_underlying(lvlInfo)), OS_STR('v'))};
        /* Doesn't seem worth the trouble to support smaller verbosity than the default. */
        return {};
    }();

    try {
        serveUnixSocket(
            {
                .socketPath = std::move(socketPath),
                .socketMode = 0666,
                .activationName = "nix-daemon.socket",
                .auxiliaryFd = sigChldPipe.pipe.readSide.get(),
                .onAuxiliaryFdPollin =
                    [&crashCount]() {
                        sigChldPipe.drain();
                        /* Reap all dead children. */
                        pid_t pid = -1;
                        int status;
                        while (pid = ::waitpid(/*pid (any child process)=*/-1, &status, WNOHANG), pid > 0) {
                            printInfo("reaped child process %1%, status = %2%", pid, statusToString(status));

                            if (!WIFSIGNALED(status))
                                continue;

                            int sig = WTERMSIG(status);
                            for (auto i : {SIGILL, SIGSEGV, SIGBUS, SIGABRT, SIGSYS, SIGFPE}) {
                                if (sig == i) {
                                    printInfo("daemon worker %1% crashed", pid);
                                    ++crashCount;
                                    break;
                                }
                            }

                            if (crashCount >= crashLimit)
                                throw AbortServeSocket("too many daemon worker crashes (%1%)", crashLimit);
                        }
                    },
            },
            [&](AutoCloseFD remote) {
                /* Listening sockets are already marked CLOEXEC by the accept loop in serveUnixSocket. */
                closeOnExec(remote.get());

                auto [trusted, peer] = authenticateConnection(remote.get(), forceTrustClientOpt);

                OsStrings args = {
                    OS_STR("--stdio"),
                    trusted ? OS_STR("--force-trusted") : OS_STR("--force-untrusted"),
                    // Log format is not a setting. The worker doesn't log much
                    // to its own stderr and using anything other than "raw" is
                    // counterproductive.
                    OS_STR("--log-format"),
                    OS_STR("raw"),
                    // With a forking acceptor daemon we always used to process ops.
                    // The same is achieved via --process-ops.
                    OS_STR("--process-ops"),
                };

                args.append_range(workerVerbosityFlags);

                /* Re-exec ourselves as a worker process to handle the connection.
                   By spawning a child that re-execs ourselves we get fresh ASLR entropy which is good
                   for security. Also Apple frameworks don't play well with fork-without-exec, as do several of
                   our dependencies like libcurl. */
                spawnProgram(
                    {
                        .program = *selfProgramPath,
                        .lookupPath = false,
                        .args = std::move(args),
                        // For debugging, stuff the pid into argv[0]. The cli considers everything after the last
                        // dot to be the "extension". (Ab)use that feature.
                        .argv0 = fmt("nix-daemon.worker%s", peer.pid ? fmt("-%d", *peer.pid) : ""),
                        .chdir = OS_STR("/"),
                        .environment = workerEnv,
                        // So that daemon sessions don't die if we (the acceptor) are restarted.
                        .dieWithParent = false,
                        // Background the daemon.
                        .setSid = true,
                    },
                    std::to_array<FdRedirection>({
                        {.from = remote.get(), .to = FdRedirection::stdInput},
                        {.from = remote.get(), .to = FdRedirection::stdOut},
                    }))
                    .release();
            });
    } catch (Interrupted & e) {
        return;
    }
}

/**
 * Forward a standard IO connection to the given remote store.
 *
 * We just act as a middleman blindly ferry output between the standard
 * input/output and the remote store connection, not processing anything.
 *
 * Loops until standard input disconnects, or an error is encountered.
 */
static void forwardStdioConnection(RemoteStore & store)
{
    auto conn = store.openConnectionWrapper();
    int from = conn->from.fd;
    int to = conn->to.fd;

    while (true) {
        struct pollfd pfds[2];
        pfds[0].fd = from;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd = getStandardInput();
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;
        if (poll(pfds, 2, -1) == -1) {
            if (errno == EINTR)
                continue;
            throw SysError("waiting for data from client or server");
        }
        if (pfds[0].revents) {
            auto res = splice(from, nullptr, STDOUT_FILENO, nullptr, SSIZE_MAX, SPLICE_F_MOVE);
            if (res == -1)
                throw SysError("splicing data from daemon socket to stdout");
            else if (res == 0)
                throw EndOfFile("unexpected EOF from daemon socket");
        }
        if (pfds[1].revents) {
            auto res = splice(STDIN_FILENO, nullptr, to, nullptr, SSIZE_MAX, SPLICE_F_MOVE);
            if (res == -1)
                throw SysError("splicing data from stdin to daemon socket");
            else if (res == 0)
                return;
        }
    }
}

/**
 * Process a client connecting to us via standard input/output
 *
 * Unlike `forwardStdioConnection()` we do process commands ourselves in
 * this case, not delegating to another daemon.
 *
 * Note that this function takes ownership of previous stdin/stdout file descriptors
 * and replaces them with `/dev/null` to avoid accidentally inheriting both
 * ends of the connection FDs when spawning subprocesses. We already practice
 * fd hygiene but not when it comes to stdio file descriptors.
 *
 * @param trustClient Whether to trust the client. Forwarded directly to
 * `processConnection()`.
 */
static void processStdioConnection(ref<Store> store, TrustedFlag trustClient)
{
    AutoCloseFD nullFd = openNullFD();
    /* Move these out of the way first. */
    AutoCloseFD fromFd = dupDescriptor(getStandardInput());
    AutoCloseFD toFd = dupDescriptor(getStandardOutput());
    /* Now point stdin/stdout to /dev/null. */
    for (Descriptor fd : {getStandardInput(), getStandardOutput()}) {
        if (::dup2(nullFd.get(), fd) == -1)
            throw SysError("redirecting stdio descriptors to '/dev/null'");
    }
    nullFd.close();
    processConnection(
        store,
        FdSource(fromFd.get()),
        FdSink(toFd.get()),
        trustClient,
        daemon::RecursiveFlag::NotRecursive,
        nullptr,
        setupConnectionTelemetry);
}

/**
 * Tag indicating the daemon should communicate via standard I/O.
 */
struct StdIO
{};

/**
 * Tag indicating the daemon should listen on a UNIX socket.
 *
 * Use the the given path if defined, or at the default path for the given
 * store (configuration) if `std::nullopt`.
 */
using UnixSocket = std::optional<std::filesystem::path>;

/**
 * Tag indicating the daemon should handle a single connection passed to
 * it by systemd socket activation with `Accept=yes`.
 */
struct SocketActivatedConnection
{};

/**
 * How the daemon should accept connections. See the underlying types for
 * details on each choice.
 */
using DaemonMode = std::variant<StdIO, UnixSocket, SocketActivatedConnection>;

#ifdef __linux__
/**
 * Set up the cgroups for a daemon started by systemd for a single
 * connection. If systemd delegated the unit's cgroup to us, we move
 * into a leaf cgroup and create build cgroups next to it. That way the
 * unit's cgroup has no processes, so it can enable the controllers
 * that give builds memory and I/O statistics.
 */
static void setUpConnectionCgroups()
{
    auto useCgroups = settings.getLocalSettings().useCgroups.get();
    if (useCgroups)
        experimentalFeatureSettings.require(Xp::Cgroups);

    std::optional<CanonPath> delegatedCgroup;
    try {
        delegatedCgroup = linux::enterDelegatedSubgroup("supervisor");
    } catch (Error & e) {
        if (useCgroups)
            warn("could not set up the cgroup for this connection: %s", e.message());
        return;
    }

    if (!delegatedCgroup) {
        if (useCgroups)
            warn(
                "the daemon is not running in a cgroup delegated by systemd (`Delegate=yes`), so builds won't have cgroup controllers");
        return;
    }

    linux::setRootCgroup(*delegatedCgroup);

    auto cgroupPath = *linux::getCgroupFS() / delegatedCgroup->rel();
    try {
        linux::enableCgroupControllers(cgroupPath);
    } catch (SystemError & e) {
        if (useCgroups)
            warn("could not enable cgroup controllers in %s: %s", PathFmt(cgroupPath), e.ec().message());
        else
            debug("could not enable cgroup controllers in %s: %s", PathFmt(cgroupPath), e.ec().message());
    }
}
#endif

/**
 * Entry point shared between the new CLI `nix daemon` and old CLI
 * `nix-daemon`.
 *
 * @param storeConfig The store configuration to use for opening stores.
 * @param mode How the daemon accepts connections; stdio or UNIX socket.
 * @param forceTrustClientOpt See `daemonLoop()` and the parameter with
 * the same name over there for details.
 *
 * @param processOps Whether to force processing ops even if the next
 * store also is a remote store and could process it directly.
 */
static void runDaemon(
    ref<StoreConfig> storeConfig, DaemonMode mode, std::optional<TrustedFlag> forceTrustClientOpt, bool processOps)
{
    // Disable caching since the client already does that.
    storeConfig->pathInfoCacheSize = 0;

    std::visit(
        overloaded{
            [&](StdIO) {
#ifdef __linux__
                if (auto rootCgroup = getEnv("_NIX_DAEMON_ROOT_CGROUP")) {
                    linux::setRootCgroup(CanonPath(*rootCgroup));
                    unsetEnv("_NIX_DAEMON_ROOT_CGROUP");
                }
#endif

                auto store = storeConfig->openStore();
                store->init();

                std::shared_ptr<RemoteStore> remoteStore;

                // If --force-untrusted is passed, we cannot forward the connection and
                // must process it ourselves (before delegating to the next store) to
                // force untrusting the client.
                processOps |= forceTrustClientOpt == NotTrusted;

                if (!processOps && (remoteStore = store.dynamic_pointer_cast<RemoteStore>()))
                    forwardStdioConnection(*remoteStore);
                else
                    // `Trusted` is passed in the auto (no override case) because we
                    // cannot see who is on the other side of a plain pipe. Limiting
                    // access to those is explicitly not `nix-daemon`'s responsibility.
                    processStdioConnection(store, forceTrustClientOpt.value_or(Trusted));
            },
            [&](UnixSocket socketPathOverride) {
                /* Note: we don't trace in this process; the workers that
                   it spawns set up tracing themselves, per connection. */
                auto socketPath = std::move(socketPathOverride)
                                      .or_else([&]() -> std::optional<std::filesystem::path> {
                                          return getDaemonSocketPath(*storeConfig);
                                      })
                                      .value();

                if (auto * udsConfig = dynamic_cast<const UDSRemoteStoreConfig *>(storeConfig.get());
                    udsConfig && udsConfig->path == socketPath)
                    warn(
                        "daemon socket path %s is the same as the store's socket path; this will fail",
                        PathFmt(socketPath));

                daemonLoop(storeConfig, forceTrustClientOpt, std::move(socketPath));
            },
            [&](SocketActivatedConnection) {
                auto remote = unix::getSocketActivatedConnection();

                if (chdir("/") == -1)
                    throw SysError("cannot change current directory");

                auto trusted = authenticateConnection(remote.get(), forceTrustClientOpt).first;

#ifdef __linux__
                setUpConnectionCgroups();
#endif

                auto store = storeConfig->openStore();
                store->init();

                processConnection(
                    store,
                    FdSource(remote.get()),
                    FdSink(remote.get()),
                    trusted,
                    daemon::RecursiveFlag::NotRecursive,
                    nullptr,
                    setupConnectionTelemetry);
            },
        },
        mode);
}

static int main_nix_daemon(int argc, char ** argv)
{
    {
        auto stdio = false;
        std::optional<TrustedFlag> isTrustedOpt = std::nullopt;
        auto processOps = false;

        parseCmdLine(argc, argv, [&](Strings::iterator & arg, const Strings::iterator & end) {
            if (*arg == "--daemon")
                ; //  ignored for backwards compatibility
            else if (*arg == "--help")
                showManPage("nix-daemon");
            else if (*arg == "--version")
                printVersion("nix-daemon");
            else if (*arg == "--stdio")
                stdio = true;
            else if (*arg == "--force-trusted") {
                isTrustedOpt = Trusted;
            } else if (*arg == "--force-untrusted") {
                isTrustedOpt = NotTrusted;
            } else if (*arg == "--default-trust") {
                isTrustedOpt = std::nullopt;
            } else if (*arg == "--process-ops") {
                processOps = true;
            } else
                return false;
            return true;
        });

        runDaemon(
            resolveStoreConfig(StoreReference{settings.storeUri.get()}),
            stdio ? DaemonMode{StdIO{}} : DaemonMode{UnixSocket{}},
            isTrustedOpt,
            processOps);

        return 0;
    }
}

static RegisterLegacyCommand r_nix_daemon("nix-daemon", main_nix_daemon);

struct CmdDaemon : StoreConfigCommand
{
    bool stdio = false;
    bool forSocketActivation = false;
    std::optional<TrustedFlag> isTrustedOpt = std::nullopt;
    bool processOps = false;
    std::optional<std::filesystem::path> socketPath;

    CmdDaemon()
    {
        addFlag({
            .longName = "stdio",
            .description = "Attach to standard I/O, instead of using UNIX socket(s).",
            .handler = {&stdio, true},
        });

        addFlag({
            .longName = "for-socket-activation",
            .description = R"(
              Handle a single client connection passed by systemd socket activation with `Accept=yes`, instead of listening on a socket.
              Incompatible with `--stdio` and `--socket-path`.
            )",
            .handler = {&forSocketActivation, true},
        });

        addFlag({
            .longName = "force-trusted",
            .description = "Force the daemon to trust connecting clients.",
            .handler = {[&]() { isTrustedOpt = Trusted; }},
        });

        addFlag({
            .longName = "force-untrusted",
            .description = R"(
              Force the daemon to not trust connecting clients.
              The connection is processed by the receiving daemon before forwarding commands.
            )",
            .handler = {[&]() { isTrustedOpt = NotTrusted; }},
        });

        addFlag({
            .longName = "default-trust",
            .description = "Use Nix's default trust.",
            .handler = {[&]() { isTrustedOpt = std::nullopt; }},
        });

        addFlag({
            .longName = "socket-path",
            .description = R"(
              Path to the daemon's UNIX socket.
              Overrides `NIX_DAEMON_SOCKET_PATH` and the default.
              Incompatible with `--stdio`.
            )",
            .labels = {"path"},
            .handler = &socketPath,
        });

        addFlag({
            .longName = "process-ops",
            .description = R"(
              Forces the daemon to process received commands itself rather than forwarding the commands straight to the remote store.

              This is useful for the `mounted-ssh://` store where some actions need to be performed on the remote end but as connected user, and not as the user of the underlying daemon on the remote end.
            )",
            .handler = {[&]() { processOps = true; }},
        });
    }

    std::string description() override
    {
        return "daemon to perform store operations on behalf of non-root clients";
    }

    Category category() override
    {
        return catUtility;
    }

    std::string doc() override
    {
        return
#include "daemon.md"
            ;
    }

    void run(ref<StoreConfig> storeConfig) override
    {
        if (stdio && socketPath)
            throw UsageError("'--stdio' and '--socket-path' are incompatible");
        if (forSocketActivation && (stdio || socketPath))
            throw UsageError("'--for-socket-activation' is incompatible with '--stdio' and '--socket-path'");
        runDaemon(
            std::move(storeConfig),
            forSocketActivation ? DaemonMode{SocketActivatedConnection{}}
            : stdio             ? DaemonMode{StdIO{}}
                                : DaemonMode{std::move(socketPath)},
            isTrustedOpt,
            processOps);
    }
};

static auto rCmdDaemon = registerCommand2<CmdDaemon>({"daemon"});

} // namespace nix
