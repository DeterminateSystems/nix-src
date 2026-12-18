#include "nix/store/gc-store.hh"
#include "nix/store/local-gc.hh"
#include "nix/store/local-settings.hh"
#include "nix/store/local-store.hh"
#include "nix/store/path.hh"
#include "nix/util/configuration.hh"
#include "nix/util/environment-variables.hh"
#include "nix/util/finally.hh"
#include "nix/util/unix-domain-socket.hh"
#include "nix/util/signals.hh"
#include "nix/util/serialise.hh"
#include "nix/util/util.hh"
#include "nix/util/file-system.hh"
#include "nix/util/file-system-at.hh"
#include "nix/store/posix-fs-canonicalise.hh"
#include "nix/util/system-error.hh"

#include "store-config-private.hh"

#include <boost/unordered/unordered_flat_map.hpp>
#include <boost/unordered/unordered_flat_set.hpp>
#include <boost/regex.hpp>
#include <array>
#include <queue>
#include <random>
#include <thread>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <utility>
#include <variant>
#if HAVE_STATVFS
#  include <sys/statvfs.h>
#endif
#ifndef _WIN32
#  include <poll.h>
#  include <sys/socket.h>
#  include <sys/un.h>
#endif
#include <sys/types.h>
#include <unistd.h>

namespace nix {

void LocalSettings::anchor() {}

void GCSettings::anchor() {}

static std::string gcSocketPath = "gc-socket/socket";
static std::string gcRootsDir = "gcroots";

void LocalStore::addIndirectRoot(const std::filesystem::path & path)
{
    std::string hash = hashString(HashAlgorithm::SHA1, path.string()).to_string(HashFormat::Nix32, false);
    auto realRoot = canonPath(config->stateDir.get() / gcRootsDir / "auto" / hash);
    makeSymlink(realRoot, path);
}

/**
 * The number of low bits of a temporary roots file name that hold the
 * PID. This is Linux's PID_MAX_LIMIT; other platforms have smaller
 * maximum PIDs.
 */
static constexpr unsigned int tempRootsPidBits = 22;

void LocalStore::createTempRootsFile()
{
    auto tempRootsFile(_tempRootsFile.lock());

    /* Create the temporary roots file for this LocalStore. */
    if (tempRootsFile->fd)
        return;

    /* The file is named `<n>`, where `n` is our PID if possible.
       However, the file `<pid>` may already exist, because it's used
       by another LocalStore instance in this process, by a process
       with the same PID in another PID namespace, or because it's a
       stale file left behind by a process that has exited. In that
       case, we use `<pid> | (<r> << 22)`, where `r` is a random
       number. We never delete existing files here, since only the
       garbage collector can safely determine that they're stale.

       Note: `n` must fit in an `int`, since older versions of Nix
       parse it using `std::stoi()`. */
    std::random_device rd;
    std::uniform_int_distribution<unsigned int> dist(1, (1U << (sizeof(int) * 8 - 1 - tempRootsPidBits)) - 1);
    auto pid = (unsigned int) getpid() & ((1U << tempRootsPidBits) - 1);

    for (unsigned int attempt = 0;; ++attempt) {
        if (attempt >= 1000)
            throw Error("cannot create a temporary roots file in %s", PathFmt(tempRootsDir));

        auto n = attempt == 0 ? pid : pid | (dist(rd) << tempRootsPidBits);
        auto path = tempRootsDir / std::to_string(n);

        AutoCloseFD fd = toDescriptor(open(
            path.string().c_str(),
#ifndef _WIN32
            O_CLOEXEC |
#endif
                O_RDWR | O_CREAT | O_EXCL,
            0600));
        if (!fd) {
            if (errno == EEXIST)
                continue;
            throw SysError("creating temporary roots file %s", PathFmt(path));
        }

        debug("acquiring write lock on %s", PathFmt(path));
        lockFile(fd.get(), ltWrite, true);

        /* Check whether the garbage collector didn't get in our way,
           i.e. it deleted this file before we could get a lock. (It
           won't delete the file after we get a lock.) If so, try
           again. */
        if (getFileSize(fd.get()) != 0)
            continue;

        tempRootsFile->path = std::move(path);
        tempRootsFile->fd = std::move(fd);
        return;
    }
}

void LocalStore::addTempRoots(const StorePathSet & paths, bool _skipIfSlow)
{
    if (config->readOnly) {
        debug(
            "Read-only store doesn't support creating lock files for temp roots, but nothing can be deleted anyways.");
        return;
    }

    createTempRootsFile();

    /* Open/create the global GC lock file. Note that we keep holding
       `_fdGCLock` until we've written the temporary roots file. This
       is because the shared lock acquired below belongs to the open
       file description, which is shared by all threads. So if
       multiple threads were in this function concurrently, the
       first thread to release its lock would also release the lock
       of the other threads. A garbage collector could then start and
       read our temporary roots file before the other threads have
       written their roots to it, causing those roots to be
       ignored. */
    auto fdGCLock(_fdGCLock.lock());
    if (!*fdGCLock)
        *fdGCLock = openGCLock();

restart:
    /* Try to acquire a shared global GC lock (non-blocking). This
       only succeeds if the garbage collector is not currently
       running. */
    FdLock gcLock(fdGCLock->get(), ltRead, false, "");

    if (!gcLock.acquired) {
        /* We couldn't get a shared global GC lock, so the garbage
           collector is running. So we have to connect to the garbage
           collector and inform it about our root. */
        auto fdRootsSocket(_fdRootsSocket.lock());

        if (!*fdRootsSocket) {
            auto socketPath = config->stateDir.get() / gcSocketPath;
            debug("connecting to '%s'", PathFmt(socketPath));
            *fdRootsSocket = createUnixDomainSocket();
            try {
                nix::connect(toSocket(fdRootsSocket->get()), socketPath);
            } catch (SystemError & e) {
                /* The garbage collector may have exited or not
                   created the socket yet, so we need to restart. */
                if (e.is(std::errc::connection_refused) || e.is(std::errc::no_such_file_or_directory)) {
                    debug("GC socket connection refused: %s", e.msg());
                    fdRootsSocket->close();
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    goto restart;
                }
                throw;
            }
        }

        try {
            for (auto & path : paths) {
                debug("sending GC root '%s'", printStorePath(path));
                writeFull(fdRootsSocket->get(), printStorePath(path) + "\n", false);
                char c;
                readFull(fdRootsSocket->get(), &c, 1);
                assert(c == '1');
                debug("got ack for GC root '%s'", printStorePath(path));
            }
        } catch (SystemError & e) {
            /* The garbage collector may have exited, so we need to
               restart. */
            if (e.is(std::errc::broken_pipe) || e.is(std::errc::connection_reset)) {
                debug("GC socket disconnected");
                fdRootsSocket->close();
                goto restart;
            }
            throw;
        } catch (EndOfFile & e) {
            debug("GC socket disconnected");
            fdRootsSocket->close();
            goto restart;
        }
    }

    /* Record the store paths in the temporary roots file so they will be
       seen by a future run of the garbage collector. */

    std::string s;

    for (auto & path : paths)
        s += printStorePath(path) + '\0';

    {
        auto tempRootsFile(_tempRootsFile.lock());

        /* This might not be atomic, but that's fine. Writes go in-order, and if
           we partially write a store path, findTempRoots() will just ignore it,
           and we'll send it the new temproots below if it's still running. */
        writeFull(tempRootsFile->fd.get(), s);
    }
}

static std::string censored = "{censored}";

void LocalStore::findTempRoots(Roots & tempRoots, bool censor, bool deleteStale)
{
    /* Read the `temproots' directory for per-process temporary root
       files. */
    for (auto & i : DirectoryIterator{tempRootsDir}) {
        checkInterrupt();
        auto name = i.path().filename().string();
        if (name[0] == '.') {
            // Ignore hidden files. Some package managers (notably portage) create
            // those to keep the directory alive.
            continue;
        }
        auto path = i.path();

        debug("reading temporary root file %1%", PathFmt(path));
        AutoCloseFD fd(toDescriptor(open(
            path.string().c_str(),
#ifndef _WIN32
            O_CLOEXEC |
#endif
                O_RDWR,
            0666)));
        if (!fd) {
            /* It's okay if the file has disappeared. */
            if (errno == ENOENT)
                continue;
            throw SysError("opening temporary roots file %1%", PathFmt(path));
        }

        /* Try to acquire a write lock without blocking.  This can
           only succeed if the owning process has died (or hasn't
           acquired the lock yet, in which case the file is empty).
           In that case we don't care about its temporary roots. */
        if (lockFile(fd.get(), ltWrite, false)) {
            if (deleteStale) {
                /* Only delete the file if `path` still refers to it.
                   Its owner may have deleted it after we opened it,
                   in which case another process may have created a
                   new file with the same name. Since we hold the lock
                   and the GC lock, nobody else can delete or replace
                   `path` if it does refer to our file. */
                auto st = fstat(fd.get());
                auto st2 = maybeLstat(path);
                if (st2 && st.st_dev == st2->st_dev && st.st_ino == st2->st_ino) {
                    printInfo("removing stale temporary roots file %1%", PathFmt(path));
                    tryUnlink(path);
                }
                /* Tell createTempRootsFile() that it lost the race
                   with us. */
                writeFull(fd.get(), "d");
            }
            continue;
        }

        /* Read the entire file. */
        auto contents = readFile(fd.get());

        /* Extract the PID from the file name (see
           createTempRootsFile()). */
        auto n = string2Int<unsigned int>(name);
        auto pid = n ? std::to_string(*n & ((1U << tempRootsPidBits) - 1)) : name;

        /* Extract the roots. */
        std::string::size_type pos = 0, end;

        while ((end = contents.find((char) 0, pos)) != std::string::npos) {
            auto root = std::string_view(contents).substr(pos, end - pos);
            debug("got temporary root '%s'", root);
            tempRoots[parseStorePath(root)].emplace(censor ? censored : fmt("{nix-process:%s}", pid));
            pos = end + 1;
        }
    }
}

void LocalStore::findRoots(const std::filesystem::path & path, std::filesystem::file_type type, Roots & roots)
{
    auto foundRoot = [&](const std::filesystem::path & path, const std::filesystem::path & target) {
        try {
            auto storePath = toStorePath(target.string()).first;
            if (isValidPath(storePath))
                roots[std::move(storePath)].emplace(path.string());
            else
                printInfo("skipping invalid root from %1% to %2%", PathFmt(path), PathFmt(target));
        } catch (BadStorePath &) {
        }
    };

    try {

        if (type == std::filesystem::file_type::unknown)
            type = std::filesystem::symlink_status(path).type();

        if (type == std::filesystem::file_type::directory) {
            for (auto & i : DirectoryIterator{path}) {
                checkInterrupt();
                findRoots(i.path(), i.symlink_status().type(), roots);
            }
        }

        else if (type == std::filesystem::file_type::symlink) {
            auto target = readLink(path);
            if (isInStore(target.string()))
                foundRoot(path, target);

            /* Handle indirect roots. */
            else {
                auto parentPath = path.parent_path();
                target = absPath(target, &parentPath);
                if (!pathExists(target)) {
                    if (isInDir(path, config->stateDir.get() / gcRootsDir / "auto")) {
                        printInfo("removing stale link from %1% to %2%", PathFmt(path), PathFmt(target));
                        tryUnlink(path);
                    }
                } else {
                    if (!std::filesystem::is_symlink(target))
                        return;
                    auto target2 = readLink(target);
                    if (isInStore(target2.string()))
                        foundRoot(target, target2);
                }
            }
        }

        else if (type == std::filesystem::file_type::regular) {
            auto storePath = maybeParseStorePath(storeDir + "/" + std::string(baseNameOf(path.string())));
            if (storePath && isValidPath(*storePath))
                roots[std::move(*storePath)].emplace(path.string());
        }

    }

    catch (std::filesystem::filesystem_error & e) {
        /* We only ignore permanent failures. */
        if (e.code() == std::errc::permission_denied || e.code() == std::errc::no_such_file_or_directory
            || e.code() == std::errc::not_a_directory)
            printInfo("cannot read potential root %1%", PathFmt(path));
        else
            throw SystemError(e.code(), "finding GC roots in %1%", PathFmt(path));
    }

    catch (SystemError & e) {
        /* We only ignore permanent failures. */
        if (e.is(std::errc::permission_denied) || e.is(std::errc::no_such_file_or_directory)
            || e.is(std::errc::not_a_directory))
            printInfo("cannot read potential root %1%", PathFmt(path));
        else
            throw;
    }
}

void LocalStore::findRootsNoTemp(Roots & roots, bool censor)
{
    /* Process direct roots in {gcroots,profiles}. */
    findRoots(config->stateDir.get() / gcRootsDir, std::filesystem::file_type::unknown, roots);
    findRoots(config->stateDir.get() / "profiles", std::filesystem::file_type::unknown, roots);

    /* Add additional roots returned by different platforms-specific
       heuristics.  This is typically used to add running programs to
       the set of roots (to prevent them from being garbage collected). */
    findRuntimeRoots(roots, censor);
}

Roots LocalStore::findRoots(bool censor)
{
    Roots roots;
    findRootsNoTemp(roots, censor);

    findTempRoots(roots, censor);

    return roots;
}

static Roots requestRuntimeRoots(const LocalStoreConfig & config, const std::filesystem::path & socketPath)
{
    Roots roots;

    auto socket = connect(socketPath);
    auto socketSource = FdSource(socket.get());

    while (1) {
        auto line = socketSource.readLine(true, '\0');
        if (line == "")
            break;
        roots[config.parseStorePath(line)].insert(censored);
    };

    return roots;
}

void LocalStore::findRuntimeRoots(Roots & roots, bool censor)
{
    Roots unchecked;

    if (config->useRootsDaemon) {
        experimentalFeatureSettings.require(Xp::LocalOverlayStore);
        unchecked = requestRuntimeRoots(*config, config->getRootsSocketPath());
    } else {
        unchecked = findRuntimeRootsUnchecked(*config);
    }

    for (auto & [path, links] : unchecked) {
        if (!isValidPath(path))
            continue;
        debug("got additional root '%1%'", printStorePath(path));
        if (censor)
            roots[path].insert(censored);
        else
            roots[path].insert(links.begin(), links.end());
    }
}

struct GCLimitReached
{};

void LocalStore::collectGarbage(const GCOptions & options, GCResults & results)
{
    const auto & gcSettings = config->getLocalSettings().getGCSettings();

    bool shouldDelete = options.action == GCOptions::gcDeleteDead || options.action == GCOptions::gcDeleteSpecific;

    Roots roots;
    boost::unordered_flat_set<StorePath, std::hash<StorePath>> dead, alive;

    /* Return early if nothing to delete */
    if (std::visit(
            overloaded{
                [](const GCOptions::SpecificPaths & pathsToDelete) { return pathsToDelete.paths.empty(); },
                [](const GCOptions::WholeStore & _) { return false; }},
            options.pathsToDelete))
        return;

    /* The progress of the garbage collector is reported as field-only
       results on this activity, cf. `reportProgress()`. */
    Activity act(
        *logger,
        lvlDebug,
        "CollectGarbage",
        std::to_array<std::pair<std::string_view, Logger::Field>>({
            {"nix.gc.dry_run", (uint64_t) !shouldDelete},
        }));
    PushActivity pact(act.id);

    struct Shared
    {
        // The temp roots only store the hash part to make it easier to
        // ignore suffixes like '.lock', '.chroot' and '.check'.
        boost::unordered_flat_map<std::string, GcRootInfo> tempRoots;

        // Hash part of the store path currently being deleted, if
        // any.
        std::optional<std::string> pending;
    };

    Sync<Shared> _shared;

    std::condition_variable wakeup;

    if (shouldDelete)
        deletePath(reservedPath);

    /* Acquire the global GC root. Note: we don't use fdGCLock
       here because then in auto-gc mode, another thread could
       downgrade our exclusive lock. */
    auto fdGCLock = openGCLock();
    FdLock gcLock(fdGCLock.get(), ltWrite, true, "waiting for the big garbage collector lock");

    /* Forget what we know about the validity of paths. In a
       long-running process (e.g. one that does an auto-GC), the path
       info cache may say that a path is invalid while another
       process has registered it since. We would then ignore the roots
       of that path and its referrers, and delete it. Paths that
       become valid from here on are not a problem, since they're
       registered as temporary roots first. (Entries for valid paths
       cannot be stale in a harmful way: at worst they keep some
       garbage alive. But there is no reason to trust them
       either.) */
    clearPathInfoCache();

    /* Synchronisation point to test ENOENT handling in
       addTempRoot(), see tests/gc-non-blocking.sh. */
    if (auto p = getEnv("_NIX_TEST_GC_SYNC_1"))
        readFile(*p);

    /* Start the server for receiving new roots. */
    auto socketPath = config->stateDir.get() / gcSocketPath;
    createDirs(socketPath.parent_path());
    auto fdServer = createUnixDomainSocket(socketPath, 0666);

    // TODO nonblocking socket on windows?
#ifdef _WIN32
    throw UnimplementedError("External GC client not implemented yet");
#else
    if (fcntl(fdServer.get(), F_SETFL, fcntl(fdServer.get(), F_GETFL) | O_NONBLOCK) == -1)
        throw SysError("making socket %s non-blocking", PathFmt(socketPath));

    Pipe shutdownPipe;
    shutdownPipe.create();

    std::thread serverThread([&]() {
        Sync<std::map<int, std::thread>> connections;

        Finally cleanup([&]() {
            debug("GC roots server shutting down");
            fdServer.close();
            while (true) {
                auto item = remove_begin(*connections.lock());
                if (!item)
                    break;
                auto & [fd, thread] = *item;
                shutdown(fd, SHUT_RDWR);
                thread.join();
            }
        });

        while (true) {
            std::vector<struct pollfd> fds;
            fds.push_back({.fd = shutdownPipe.readSide.get(), .events = POLLIN});
            fds.push_back({.fd = fdServer.get(), .events = POLLIN});
            auto count = poll(fds.data(), fds.size(), -1);
            assert(count != -1);

            if (fds[0].revents)
                /* Parent is asking us to quit. */
                break;

            if (fds[1].revents) {
                /* Accept a new connection. */
                assert(fds[1].revents & POLLIN);
                AutoCloseFD fdClient = accept(fdServer.get(), nullptr, nullptr);
                if (!fdClient)
                    continue;

                debug("GC roots server accepted new client");

                /* Process the connection in a separate thread. Hold
                   the `connections` lock while starting the thread
                   and registering it, so that the thread's cleanup
                   handler (which removes it from `connections`)
                   can't run before it has been inserted. Otherwise
                   a client that disconnects immediately would leave
                   a stale entry, and a later client that gets the
                   same fd number would cause a duplicate key insert,
                   destroying a joinable std::thread and thus calling
                   std::terminate(). */
                auto conn(connections.lock());
                auto fdClient_ = fdClient.get();
                std::thread clientThread([&, fdClient = std::move(fdClient)]() {
                    Finally cleanup([&]() {
                        auto conn(connections.lock());
                        auto i = conn->find(fdClient.get());
                        if (i != conn->end()) {
                            i->second.detach();
                            conn->erase(i);
                        }
                    });

                    /* On macOS, accepted sockets inherit the
                       non-blocking flag from the server socket, so
                       explicitly make it blocking. */
                    if (fcntl(fdClient.get(), F_SETFL, fcntl(fdClient.get(), F_GETFL) & ~O_NONBLOCK) == -1)
                        panic("Could not set non-blocking flag on client socket");

                    FdSource source(fdClient.get());
                    while (true) {
                        try {
                            auto path = source.readLine();
                            auto storePath = maybeParseStorePath(path);
                            if (storePath) {
                                debug("got new GC root '%s'", path);
                                auto hashPart = storePath->hashPart();
                                auto shared(_shared.lock());
                                // FIXME: could get the PID from the socket.
                                shared->tempRoots.insert_or_assign(std::string(hashPart), "{nix-process:unknown}");
                                /* If this path is currently being
                                   deleted, then we have to wait until
                                   deletion is finished to ensure that
                                   the client doesn't start
                                   re-creating it before we're
                                   done. FIXME: ideally we would use a
                                   FD for this so we don't block the
                                   poll loop. */
                                while (shared->pending == hashPart) {
                                    debug("synchronising with deletion of path '%s'", path);
                                    shared.wait(wakeup);
                                }
                            } else
                                printError("received garbage instead of a root from client");
                            writeFull(fdClient.get(), "1", false);
                        } catch (BaseError & e) {
                            debug("reading GC root from client: %s", e.msg());
                            break;
                        }
                    }
                });

                auto [it, inserted] = conn->insert({fdClient_, std::move(clientThread)});
                assert(inserted);
            }
        }
    });

    Finally stopServer([&]() {
        writeFull(shutdownPipe.writeSide.get(), "x", false);
        wakeup.notify_all();
        if (serverThread.joinable())
            serverThread.join();
    });

#endif

    {
        Activity stageAct(*logger, lvlInfo, "FindGCRoots", {}, "finding garbage collector roots");

        /* Find the roots.  Since we've grabbed the GC lock, the set of
           permanent roots cannot increase now. */
        if (!options.ignoreLiveness)
            findRootsNoTemp(roots, options.censor);

        /* Read the temporary roots created before we acquired the
           global GC root. Any new roots will be sent to our socket. */
        Roots tempRoots;
        findTempRoots(tempRoots, options.censor, true);
        for (auto & root : tempRoots)
            _shared.lock()->tempRoots.insert_or_assign(std::string(root.first.hashPart()), *root.second.begin());
    }

    /* Synchronisation point for testing, see tests/functional/gc-non-blocking.sh. */
    if (auto p = getEnv("_NIX_TEST_GC_SYNC_2"))
        readFile(*p);

    /* Synchronisation point for testing, see
       tests/functional/gc-mark-alive-unlocked.sh. Only the first
       `markAlive()` call waits. */
    auto markAliveSync = getEnv("_NIX_TEST_GC_SYNC_3");

    /* Helper function that deletes a path from the store and throws
       GCLimitReached if we've deleted enough garbage. */
    auto deleteFromStore = [&](std::string_view baseName, bool isKnownPath) {
        assert(!std::filesystem::path(baseName).is_absolute());

        /* Using `std::string` since this is the logical store dir. Hopefully that is the right choice. */
        std::string path = storeDir + "/" + std::string(baseName);
        auto realPath = config->realStoreDir.get() / std::string(baseName);

        /* There may be temp directories in the store that are still in use
           by another process. We need to be sure that we can acquire an
           exclusive lock before deleting them. Note that we must keep
           holding the lock until we've deleted the directory,
           otherwise createTempDirInStore() in another process could
           acquire the lock and start using the directory while we're
           deleting it. */
        AutoCloseFD tmpDirFd;
        if (baseName.find("tmp-", 0) == 0) {
            /* TODO Reconsider whether Follow is the right choice, here */
            auto fd = openDirectory(realPath, FinalSymlink::Follow);
            if (!fd || !lockFile(fd.value().get(), ltWrite, false)) {
                debug("skipping locked tempdir %s", PathFmt(realPath));
                return;
            }
            tmpDirFd = std::move(fd).value();
        }

        printInfo("deleting '%1%'", path);

        results.paths.insert(path);

        /* If this path has a leftover `.unpacked` marker (from an
           interrupted `addMultipleToStore()`), delete the marker
           *before* the path itself. Deleting a directory is not atomic,
           so if we were interrupted partway through, a marker left next
           to a partially-deleted path would make `addMultipleToStore()`
           reuse that corrupt path. */
        deletePath(unpackedMarkerFor(realPath));

        uint64_t bytesFreed = 0;
        deleteStorePath(realPath, bytesFreed, isKnownPath);

        results.bytesFreed += bytesFreed;

        if (results.bytesFreed > options.maxFreed) {
            printInfo("deleted more than %d bytes; stopping", options.maxFreed);
            throw GCLimitReached();
        }
    };

    /* Helper function that reports the number of paths found to be
       alive, the number of paths deleted (or found to be dead in a
       dry run), and the number of bytes freed so far, if any of them
       have changed since the last report. */
    struct Progress
    {
        uint64_t alivePaths = 0;
        uint64_t deadPaths = 0;
        uint64_t bytesFreed = 0;

        bool operator==(const Progress &) const = default;
    };

    Progress lastProgress;
    auto reportProgress = [&]() {
        Progress progress{
            .alivePaths = alive.size(),
            .deadPaths = shouldDelete ? results.paths.size() : dead.size(),
            .bytesFreed = results.bytesFreed,
        };
        if (progress != lastProgress) {
            if (shouldDelete)
                act.result(
                    std::to_array<std::pair<std::string_view, Logger::Field>>({
                        {"nix.gc.alive_paths", progress.alivePaths},
                        {"nix.gc.deleted_paths", progress.deadPaths},
                        {"nix.gc.freed_bytes", progress.bytesFreed},
                    }));
            else
                /* Bytes freed is always 0 in a dry run. */
                act.result(
                    std::to_array<std::pair<std::string_view, Logger::Field>>({
                        {"nix.gc.alive_paths", progress.alivePaths},
                        {"nix.gc.dead_paths", progress.deadPaths},
                    }));
            lastProgress = progress;
        }
    };

    boost::unordered_flat_map<StorePath, StorePathSet, std::hash<StorePath>> referrersCache;

    /* Helper function that visits all paths reachable from `start`
       via the referrers edges and optionally derivers and derivation
       output edges. If none of those paths are roots, then all
       visited paths are garbage and are deleted. */
    auto maybeDeleteReferrersClosure = [&](const StorePath & start) {
        StorePathSet visited;
        std::queue<StorePath> todo;

        auto enqueue = [&](const StorePath & path) {
            /* Do not visit deleted paths. `referrersCache` can still
               contain them, and if `topoSortPaths()` below queries a
               deleted path, a local overlay store registers it again
               from its lower store. A path that is alive stops the
               traversal before `topoSortPaths()`, so visit it. */
            if (dead.contains(path) && !alive.contains(path))
                return;
            if (visited.insert(path).second)
                todo.push(path);
        };

        /* Mark `p` and its closure as alive. To avoid traversing
           shared dependencies once for every root, this doesn't
           descend into paths that are already alive. So don't add a
           path to `alive` before its closure has been marked.

           `alive` can still contain paths whose closure isn't
           marked: a root that isn't valid has no edges to follow, and
           if it becomes valid while we're running, we may not notice
           because lookups of invalid paths are cached. For the same
           reason, the traversal below can throw `InvalidPath` if the
           closure refers to a path that became valid in the
           meantime. This doesn't cause paths that are still
           referenced to be deleted: a path is only deleted if the
           referrers walk doesn't reach a live path, and
           `invalidatePathChecked()` refuses to invalidate a path that
           has valid referrers. */
        auto markAlive = [&](const StorePath & p) {
            alive.insert(p);
            if (auto sync = std::exchange(markAliveSync, std::nullopt))
                readFile(*sync);
            try {
                StorePathSet closure;
                bool includeOutputs = false;
                bool includeDerivers = false;
                std::visit(
                    overloaded{
                        [&](const GCOptions::WholeStore &) {
                            includeOutputs = gcSettings.keepOutputs;
                            includeDerivers = gcSettings.keepDerivations;
                        },
                        [](const GCOptions::SpecificPaths &) {},
                    },
                    options.pathsToDelete);
                computePartialFSClosure(
                    {p},
                    closure,
                    [&](const StorePath & q) { return alive.contains(q); },
                    /* flipDirection */ false,
                    includeOutputs,
                    includeDerivers);
                for (auto & c : closure)
                    alive.insert(c);
            } catch (InvalidPath &) {
            }
        };

        enqueue(start);

        while (auto path = pop(todo)) {
            checkInterrupt();

            /* Bail out if we've previously discovered that this path
               is alive. */
            if (alive.contains(*path)) {
                debug("cannot delete '%s' because '%s' is alive", printStorePath(start), printStorePath(*path));
                alive.insert(start);
                return;
            }

            /* If we've previously deleted this path, we don't have to
               handle it again. */
            if (dead.contains(*path))
                continue;

            if (auto pathsToDelete = std::get_if<GCOptions::SpecificPaths>(&options.pathsToDelete)) {
                if (!pathsToDelete->deleteReferrers && !pathsToDelete->paths.contains(*path)) {
                    if (options.action != GCOptions::gcDeleteDead)
                        throw Error(
                            "Cannot delete path '%s' because it's referenced by path '%s'.",
                            printStorePath(start),
                            printStorePath(*path));
                    debug(
                        "cannot delete '%s' because '%s' is not in the specified paths to delete",
                        printStorePath(start),
                        printStorePath(*path));
                    return;
                }
            }
            /* If this is a root, bail out. */
            if (auto i = roots.find(*path); i != roots.end()) {
                if (options.action == GCOptions::gcDeleteSpecific)
                    throw Error(
                        "Cannot delete path '%s' because it's referenced by the GC root '%s'.",
                        printStorePath(start),
                        *i->second.begin());
                debug("cannot delete '%s' because it's a root", printStorePath(*path));
                markAlive(*path);
                alive.insert(start);
                return;
            }

            static bool inTest = getEnv("_NIX_IN_TEST").has_value();
            if (!(inTest && options.ignoreLiveness)) {
                bool isTempRoot;
                {
                    auto shared(_shared.lock());
                    auto i = shared->tempRoots.find(std::string(path->hashPart()));
                    isTempRoot = i != shared->tempRoots.end();
                    if (isTempRoot && options.action == GCOptions::gcDeleteSpecific)
                        throw Error(
                            "Cannot delete path '%s' because it's in use by '%s'.", printStorePath(start), i->second);
                }
                /* Don't hold the lock while computing the closure:
                   that would block every client registering a
                   temporary root. */
                if (isTempRoot) {
                    markAlive(*path);
                    alive.insert(start);
                    return;
                }
            }

            if (isValidPath(*path)) {

                /* Visit the referrers of this path. */
                auto i = referrersCache.find(*path);
                if (i == referrersCache.end()) {
                    StorePathSet referrers;
                    queryGCReferrers(*path, referrers);
                    referrersCache.emplace(*path, std::move(referrers));
                    i = referrersCache.find(*path);
                }
                for (auto & p : i->second)
                    enqueue(p);

                std::visit(
                    overloaded{
                        [&](const GCOptions::WholeStore &) {
                            /* If keep-derivations is set and this is a derivation, then we only want to delete this
                             * derivation if we can also delete all its outputs, so visit the derivation outputs. */
                            if (gcSettings.keepDerivations && path->isDerivation())
                                for (auto & [name, maybeOutPath] : queryPartialDerivationOutputMap(*path))
                                    if (maybeOutPath && isValidPath(*maybeOutPath)
                                        && queryPathInfo(*maybeOutPath)->deriver == path)
                                        enqueue(*maybeOutPath);

                            /* If keep-outputs is set, we only want to delete this path if we
                             * can also delete its derivers, so visit the derivers. */
                            if (gcSettings.keepOutputs) {
                                auto derivers = queryValidDerivers(*path);
                                for (auto & i : derivers)
                                    enqueue(i);
                            }
                        },
                        [](const GCOptions::SpecificPaths &) {},
                    },
                    options.pathsToDelete);
            }
        }

        /* Synchronisation points between the BFS and the deletion of
           the paths it found, see tests/functional/gc-new-root-during-deletion.sh. */
        if (auto p = getEnv("_NIX_TEST_GC_SYNC_4"))
            readFile(*p);
        if (auto p = getEnv("_NIX_TEST_GC_SYNC_5"))
            readFile(*p);

        for (auto & path : topoSortPaths(visited)) {
            /* Skip paths that became alive after the BFS because
               they're in the closure of a path that became a
               temporary root (see below). */
            if (alive.contains(path))
                continue;
            if (!dead.insert(path).second)
                continue;
            if (shouldDelete) {
                /* Re-check tempRoots before deleting and set pending
                   to synchronise with addTempRoot. Between the BFS
                   and this deletion loop, new temproots may have been
                   added via the GC socket by a concurrent process
                   (e.g. an evaluator calling addTempRoot), since the
                   BFS only checks tempRoots when it first visits a
                   path. Setting `pending` makes the socket handler
                   wait until we've deleted this path. */
                bool isTempRoot;
                {
                    auto hashPart = std::string(path.hashPart());
                    auto shared(_shared.lock());
                    isTempRoot = shared->tempRoots.contains(hashPart);
                    if (!isTempRoot)
                        shared->pending = hashPart;
                }
                /* Don't hold the lock while marking. A dependency of
                   this path that becomes a temporary root in the
                   meantime is fine, since we check it again when we
                   get to it. */
                if (isTempRoot) {
                    debug(
                        "not deleting '%s' because it became a temporary root after initial scan",
                        printStorePath(path));
                    dead.erase(path);
                    markAlive(path);
                    continue;
                }
                Finally resetPending([&]() {
                    auto shared(_shared.lock());
                    shared->pending.reset();
                    wakeup.notify_all();
                });
                try {
                    invalidatePathChecked(path);
                    deleteFromStore(path.to_string(), true);
                    referrersCache.erase(path);
                } catch (PathInUse & e) {
                    // If we end up here, it's likely a new occurrence
                    // of https://github.com/NixOS/nix/issues/11923
                    printError("BUG: %s", e.what());
                    /* The path is still valid, so it and its closure
                       are alive. */
                    dead.erase(path);
                    markAlive(path);
                }
            }
            reportProgress();
        }
    };

    try {
        /* Either delete all garbage paths, or just the specified paths. */
        std::visit(
            overloaded{
                [&](const GCOptions::SpecificPaths & pathsToDelete) {
                    std::string_view stage;
                    switch (options.action) {
                    case GCOptions::gcDeleteDead:
                        stage = "deleting garbage within specified paths";
                        break;
                    case GCOptions::gcDeleteSpecific:
                        stage = "deleting specified paths";
                        break;
                    case GCOptions::gcReturnDead:
                    case GCOptions::gcReturnLive:
                        stage = "determining live/dead paths";
                    }

                    Activity stageAct(*logger, lvlInfo, shouldDelete ? "DeleteGarbage" : "FindGarbage", {}, stage);

                    for (auto & i : pathsToDelete.paths) {
                        maybeDeleteReferrersClosure(i);
                        reportProgress();
                        /* The path may not have been deleted if it
                           became alive during deletion, e.g. because it
                           became a temporary root. */
                        if (options.action == GCOptions::gcDeleteSpecific && !dead.contains(i))
                            throw Error(
                                "Cannot delete path '%s' because it's in use by another process or path.",
                                printStorePath(i));
                        assert(options.action == GCOptions::gcDeleteDead || dead.count(i));
                    }
                },
                [&](const GCOptions::WholeStore & _) {
                    if (options.maxFreed == 0)
                        return;

                    std::string_view stage;
                    switch (options.action) {
                    case GCOptions::gcDeleteDead:
                        stage = "deleting garbage";
                        break;
                    case GCOptions::gcDeleteSpecific:
                        throw Error("Cannot delete the entire store");
                    case GCOptions::gcReturnDead:
                    case GCOptions::gcReturnLive:
                        stage = "determining live/dead paths";
                    }

                    Activity stageAct(*logger, lvlInfo, shouldDelete ? "DeleteGarbage" : "FindGarbage", {}, stage);

                    AutoCloseDir dir(opendir(config->realStoreDir.get().string().c_str()));
                    if (!dir)
                        throw SysError("opening directory %1%", PathFmt(config->realStoreDir.get()));

                    /* Read the store and delete all paths that are invalid or
                    unreachable. We don't use readDirectory() here so that
                    GCing can start faster. */
                    auto linksName = linksDir.filename();
                    struct dirent * dirent;
                    while (errno = 0, dirent = readdir(dir.get())) {
                        checkInterrupt();
                        std::string name = dirent->d_name;
                        if (name == "." || name == ".." || name == linksName)
                            continue;

                        if (auto storePath = maybeParseStorePath(storeDir + "/" + name))
                            maybeDeleteReferrersClosure(*storePath);
                        else if (shouldDelete)
                            deleteFromStore(name, false);

                        reportProgress();
                    }
                },
            },
            options.pathsToDelete);
    } catch (GCLimitReached & e) {
    }

    /* Report the final counts, since the deletion that reached the
       limit didn't get reported. */
    reportProgress();

    if (options.action == GCOptions::gcReturnLive) {
        for (auto & i : alive)
            results.paths.insert(printStorePath(i));
        return;
    }

    if (options.action == GCOptions::gcReturnDead) {
        for (auto & i : dead)
            results.paths.insert(printStorePath(i));
        return;
    }

    /* Unlink all files in /nix/store/.links that have a link count of 1,
       which indicates that there are no other links and so they can be
       safely deleted.  FIXME: race condition with optimisePath(): we
       might see a link count of 1 just before optimisePath() increases
       the link count. */
    if (options.action == GCOptions::gcDeleteDead || options.action == GCOptions::gcDeleteSpecific) {
        Activity stageAct(*logger, lvlInfo, "DeleteUnusedLinks", {}, "deleting unused links");

        AutoCloseDir dir(opendir(linksDir.string().c_str()));
        if (!dir)
            throw SysError("opening directory %1%", PathFmt(linksDir));

        int64_t actualSize = 0, unsharedSize = 0;

        struct dirent * dirent;
        while (errno = 0, dirent = readdir(dir.get())) {
            checkInterrupt();
            std::string name = dirent->d_name;
            if (name == "." || name == "..")
                continue;
            auto path = linksDir / name;

            auto st = lstat(path);

            if (st.st_nlink != 1) {
                actualSize += st.st_size;
                unsharedSize += (st.st_nlink - 1) * st.st_size;
                continue;
            }

            printMsg(lvlTalkative, "deleting unused link %1%", PathFmt(path));

            unlink(path);

            /* Do not account for deleted file here. Rely on deletePath()
               accounting.  */
        }

        int64_t overhead =
#ifdef _WIN32
            0
#else
            [&] {
                auto st = stat(linksDir);
                return st.st_blocks * 512ULL;
            }()
#endif
            ;

        printInfo("note: hard linking is currently saving %s", renderSize(unsharedSize - actualSize - overhead));
    }

    /* While we're at it, vacuum the database. */
    // if (options.action == GCOptions::gcDeleteDead) vacuumDB();
}

void LocalStore::autoGC(bool sync)
{
#if HAVE_STATVFS
    const auto & gcSettings = config->getLocalSettings().getGCSettings();

    static auto fakeFreeSpaceFile = getEnv("_NIX_TEST_FREE_SPACE_FILE");

    auto getAvail = [this]() -> uint64_t {
        if (fakeFreeSpaceFile)
            return std::stoll(readFile(*fakeFreeSpaceFile));

        struct statvfs st;
        if (statvfs(config->realStoreDir.get().c_str(), &st))
            throw SysError("getting filesystem info about '%s'", PathFmt(config->realStoreDir.get()));

        return (uint64_t) st.f_bavail * st.f_frsize;
    };

    std::shared_future<void> future;

    {
        auto state(_state->lock());

        if (state->gcRunning) {
            future = state->gcFuture;
            debug("waiting for auto-GC to finish");
            goto sync;
        }

        auto now = std::chrono::steady_clock::now();

        if (now < state->lastGCCheck + std::chrono::seconds(gcSettings.minFreeCheckInterval))
            return;

        auto avail = getAvail();

        state->lastGCCheck = now;

        if (avail >= gcSettings.minFree || avail >= gcSettings.maxFree)
            return;

        if (avail > state->availAfterGC * 0.97)
            return;

        /* Note: since gcRunning is false here, any previous GC thread has exited / is exiting so the join() should be
         * almost instantaneous. */
        if (state->gcThread.joinable())
            state->gcThread.join();

        state->gcRunning = true;

        std::promise<void> promise;
        future = state->gcFuture = promise.get_future().share();

        state->gcThread = std::thread([promise{std::move(promise)}, this, avail, getAvail, &gcSettings]() mutable {
            try {

                /* Wake up any threads waiting for the auto-GC to finish. */
                Finally wakeup([&]() {
                    auto state(_state->lock());
                    state->gcRunning = false;
                    state->lastGCCheck = std::chrono::steady_clock::now();
                    promise.set_value();
                });

                GCOptions options;
                options.maxFreed = gcSettings.maxFree - avail;

                Activity act(*logger, lvlInfo, "AutoGC", {}, fmt("running auto-GC to free %d bytes", options.maxFreed));
                PushActivity pact(act.id);

                GCResults results;

                collectGarbage(options, results);

                _state->lock()->availAfterGC = getAvail();

            } catch (...) {
                // FIXME: we could propagate the exception to the
                // future, but we don't really care. (what??)
                ignoreExceptionInDestructor();
            }
        });
    }

sync:
    // Wait for the future outside of the state lock.
    if (sync)
        future.get();
#endif
}

} // namespace nix
