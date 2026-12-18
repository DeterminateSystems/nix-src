#include "nix/store/local-store.hh"
#include "nix/store/build.hh"
#include "nix/store/globals.hh"
#include "nix/store/path-references.hh"
#include "nix/util/git.hh"
#include "nix/util/archive.hh"
#include "nix/store/pathlocks.hh"
#include "nix/store/worker-protocol.hh"
#include "nix/store/derivations.hh"
#include "nix/store/realisation.hh"
#include "nix/store/references.hh"
#include "nix/util/callback.hh"
#include "nix/util/topo-sort.hh"
#include "nix/util/thread-pool.hh"
#include "nix/util/util.hh"
#include "nix/util/environment-variables.hh"
#include "nix/util/finally.hh"
#include "nix/util/compression.hh"
#include "nix/util/signals.hh"
#include "nix/store/posix-fs-canonicalise.hh"
#include "nix/util/source-accessor.hh"
#include "nix/store/keys.hh"
#include "nix/store/filetransfer.hh"
#include "nix/util/users.hh"
#include "nix/store/store-registration.hh"
#include "nix/util/provenance.hh"
#include "nix/util/system-error.hh"

#include <algorithm>
#include <cstring>

#include <memory>
#include <new>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <utime.h>
#include <fcntl.h>
#include <stdio.h>
#include <time.h>
#include <variant>

#ifndef _WIN32
#  include <grp.h>
#endif

#ifdef __linux__
#  include "nix/util/linux-namespaces.hh"
#endif

#ifdef __CYGWIN__
#  include <windows.h>
#endif

#include <sqlite3.h>

#include <nlohmann/json.hpp>

#include "nix/util/strings.hh"

#include "store-config-private.hh"

namespace nix {

void LocalStoreConfig::anchor() {}

void LocalBuildStoreConfig::anchor() {}

void LocalStore::anchor() {}

void GcStore::anchor() {}

LocalStoreConfig::LocalStoreConfig(const std::filesystem::path & path, const Params & params)
    : StoreConfig(params, FilePathType::Native)
    , LocalFSStoreConfig(path, params)
{
}

std::string LocalStoreConfig::doc()
{
    return
#include "local-store.md"
        ;
}

const LocalSettings & LocalBuildStoreConfig::getLocalSettings() const

{
    return settings.getLocalSettings();
}

std::filesystem::path LocalBuildStoreConfig::getBuildDir() const
{
    auto & bd = getLocalSettings().buildDir.get();
    return bd.has_value()               ? *bd
           : buildDir.get().has_value() ? *buildDir.get()
                                        : AbsolutePath{stateDir.get() / "builds"};
}

ref<Store> LocalStore::Config::openStore() const
{
    return make_ref<LocalStore>(ref{shared_from_this()});
}

bool LocalStoreConfig::getDefaultRequireSigs()
{
    return settings.requireSigs;
}

/**
 * A `ValidPathInfo` that also records the id of the corresponding row
 * in the `ValidPaths` table of the SQLite database. This allows
 * `queryValidPathId()` to return the id from `pathInfoCache` without
 * consulting the database.
 */
struct LocalStorePathInfo : ValidPathInfo
{
    uint64_t id;

    LocalStorePathInfo(ValidPathInfo info, uint64_t id)
        : UnkeyedValidPathInfo(info)
        , ValidPathInfo(std::move(info))
        , id(id)
    {
    }

    void anchor() override;
};

void LocalStorePathInfo::anchor() {}

struct LocalStore::State::Stmts
{
    /* Some precompiled SQLite statements. */
    SQLiteStmt RegisterValidPath;
    SQLiteStmt UpdatePathInfo;
    SQLiteStmt AddReference;
    SQLiteStmt QueryPathInfo;
    SQLiteStmt QueryValidPathId;
    SQLiteStmt QueryReferences;
    SQLiteStmt QueryReferrers;
    SQLiteStmt InvalidatePath;
    SQLiteStmt AddDerivationOutput;
    SQLiteStmt RegisterRealisedOutput;
    SQLiteStmt UpdateRealisedOutput;
    SQLiteStmt DeleteRealisedOutputByName;
    SQLiteStmt QueryValidDerivers;
    SQLiteStmt QueryDerivationOutputs;
    SQLiteStmt QueryRealisedOutput;
    SQLiteStmt QueryPathFromHashPart;
    SQLiteStmt QueryValidPaths;
    SQLiteStmt QuerySchemaMigration;

    /**
     * The realisation statements (and the CA schema) are only set up
     * if `ca-derivations` was enabled when the store was opened, so
     * throw an error if it got enabled later (e.g. by a flake's
     * `nixConfig`).
     */
    void requireCaDerivations()
    {
        if (!QueryRealisedOutput.stmt)
            throw Error(
                "experimental Nix feature 'ca-derivations' was enabled after the Nix store was opened; "
                "enable it in nix.conf or on the command line instead");
    }
};

/**
 * Write the schema version to `schemaPath` atomically: write it to a
 * temporary file, fsync it, and atomically rename it into place. This
 * ensures the schema file is never empty or partially written.
 */
static void writeSchemaFile(const std::filesystem::path & schemaPath, int version)
{
    auto tmp = schemaPath;
    tmp += fmt(".tmp.%d", getpid());
    AutoDelete del(tmp, false);
    writeFile(tmp, std::to_string(version), 0666, FsSync::Yes);
    std::filesystem::rename(tmp, schemaPath);
    del.cancel();
    syncParent(schemaPath);
}

LocalStore::LocalStore(ref<const Config> config)
    : Store{*config}
    , LocalFSStore{*config}
    , config{config}
    , _state(make_ref<Sync<State>>())
    , dbDir(config->stateDir.get() / "db")
    , linksDir(config->realStoreDir.get() / ".links")
    , reservedPath(dbDir / "reserved")
    , schemaPath(dbDir / "schema")
    , tempRootsDir(config->stateDir.get() / "temproots")
    , activeBuildsDir(config->stateDir.get() / "active-builds")
{
    auto state(_state->lock());
    state->stmts = std::make_unique<State::Stmts>();

    /* Create missing state directories if they don't already exist. */
    createDirs(config->realStoreDir.get());
    if (config->readOnly) {
        experimentalFeatureSettings.require(Xp::ReadOnlyLocalStore);
    } else {
        makeStoreWritable();
    }
    createDirs(linksDir);
    auto profilesDir = config->stateDir.get() / "profiles";
    createDirs(profilesDir);
    createDirs(tempRootsDir);
    createDirs(dbDir);
    auto gcRootsDir = config->stateDir.get() / "gcroots";
    const auto & localSettings = config->getLocalSettings();
    const auto & gcSettings = localSettings.getGCSettings();
    createDirs(gcRootsDir);
    createDirs(activeBuildsDir);

    for (auto & perUserDir : {profilesDir / "per-user", gcRootsDir / "per-user"}) {
        createDirs(perUserDir);
        if (!config->readOnly) {
            // Skip chmod call if the directory already has the correct permissions (0755).
            // This is to avoid failing when the executing user lacks permissions to change the directory's permissions
            // even if it would be no-op.
            chmodIfNeeded(perUserDir, 0755, S_IRWXU | S_IRWXG | S_IRWXO);
        }
    }

#ifndef _WIN32
    /* Optionally, create directories and set permissions for a
       multi-user install. */
    if (isRootUser() && localSettings.buildUsersGroup != "") {
        mode_t perm = 01775;

        auto gr = getGroupByName(localSettings.buildUsersGroup);
        if (!gr)
            printError(
                "warning: the group '%1%' specified in 'build-users-group' does not exist",
                localSettings.buildUsersGroup);
        else if (!config->readOnly) {
            auto st = stat(config->realStoreDir.get());

            if (st.st_uid != 0 || st.st_gid != gr->gid || (st.st_mode & ~S_IFMT) != perm) {
                chown(config->realStoreDir.get(), 0, gr->gid);
                chmod(config->realStoreDir.get(), perm);
            }
        }
    }
#endif

    /* Ensure that the store and its parents are not symlinks. */
    if (!localSettings.allowSymlinkedStore) {
        std::filesystem::path path = config->realStoreDir.get();
        std::filesystem::path root = path.root_path();
        while (path != root) {
            if (std::filesystem::is_symlink(path))
                throw Error(
                    "the path %1% is a symlink; "
                    "this is not allowed for the Nix store and its parent directories",
                    PathFmt(path));
            path = path.parent_path();
        }
    }

    /* We can't open a SQLite database if the disk is full.  Since
       this prevents the garbage collector from running when it's most
       needed, we reserve some dummy space that we can free just
       before doing a garbage collection. */
    try {
        auto st = maybeStat(reservedPath);
        if (!st || st->st_size != gcSettings.reservedSize) {
            AutoCloseFD fd = toDescriptor(open(
                reservedPath.string().c_str(),
                O_WRONLY | O_CREAT
#ifndef _WIN32
                    | O_CLOEXEC
#endif
                ,
                0600));
            int res = -1;
#if HAVE_POSIX_FALLOCATE
            res = posix_fallocate(fd.get(), 0, gcSettings.reservedSize);
#endif
            if (res != 0) {
                writeFull(fd.get(), std::string(gcSettings.reservedSize, 'X'));
                [[gnu::unused]] auto res2 =

#ifdef _WIN32
                    SetEndOfFile(fd.get())
#else
                    ftruncate(fd.get(), gcSettings.reservedSize)
#endif
                    ;
            }
        }
    } catch (SystemError & e) { /* don't care about errors */
    }

    /* Acquire the big fat lock in shared mode to make sure that no
       schema upgrade is in progress. */
    if (!config->readOnly) {
        auto globalLockPath = dbDir / "big-lock";
        try {
            globalLock = openLockFile(globalLockPath, true);
        } catch (SystemError & e) {
            if (e.is(std::errc::permission_denied) || e.is(std::errc::operation_not_permitted)) {
                e.addTrace(
                    {},
                    "This command may have been run as non-root in a single-user Nix installation,\n"
                    "or the Nix daemon may have crashed.");
            }
            throw;
        }
    }

    if (!config->readOnly && !lockFile(globalLock.get(), ltRead, false)) {
        printInfo("waiting for the big Nix store lock...");
        lockFile(globalLock.get(), ltRead, true);
    }

    /* Check the current database schema and if necessary do an
       upgrade.  */
    int curSchema = getSchema();
    if (config->readOnly && curSchema < nixSchemaVersion) {
        debug("current schema version: %d", curSchema);
        debug("supported schema version: %d", nixSchemaVersion);
        throw Error(
            curSchema == 0 ? "database does not exist, and cannot be created in read-only mode"
                           : "database schema needs migrating, but this cannot be done in read-only mode");
    }

    bool isNew = false;

    if (curSchema > nixSchemaVersion)
        throw Error("current Nix store schema is version %1%, but I only support %2%", curSchema, nixSchemaVersion);

    else if (curSchema == 0) { /* new store */
        curSchema = nixSchemaVersion;
        openDB(*state, true);
        writeSchemaFile(schemaPath, curSchema);
        isNew = true;
    }

    else if (curSchema < nixSchemaVersion) {
        if (curSchema < 5)
            throw Error(
                "Your Nix store has a database in Berkeley DB format,\n"
                "which is no longer supported. To convert to the new format,\n"
                "please upgrade Nix to version 0.12 first.");

        if (curSchema < 6)
            throw Error(
                "Your Nix store has a database in flat file format,\n"
                "which is no longer supported. To convert to the new format,\n"
                "please upgrade Nix to version 1.11 first.");

        if (!lockFile(globalLock.get(), ltWrite, false)) {
            Activity act(*logger, lvlInfo, actUnknown, "waiting for exclusive access to the Nix store");
            lockFile(
                globalLock.get(), ltNone, false); // We have acquired a shared lock; release it to prevent deadlocks
            lockFile(globalLock.get(), ltWrite, true);
        }

        /* Get the schema version again, because another process may
           have performed the upgrade already. */
        curSchema = getSchema();

        openDB(*state, false);

        /* Legacy database schema migrations. Don't bump 'schema' for
           new migrations; instead, add a migration to
           upgradeDBSchema(). */

        if (curSchema < 8) {
            SQLiteTxn txn(state->db);
            state->db.execNoRetry("alter table ValidPaths add column ultimate integer");
            state->db.execNoRetry("alter table ValidPaths add column sigs text");
            txn.commit();
        }

        if (curSchema < 9) {
            state->db.exec("drop table FailedPaths");
        }

        if (curSchema < 10) {
            state->db.exec("alter table ValidPaths add column ca text");
        }

        writeSchemaFile(schemaPath, nixSchemaVersion);

        lockFile(globalLock.get(), ltRead, true);
    }

    else
        openDB(*state, false);

    upgradeDBSchema(*state, isNew);

    /* Prepare SQL statements. */
    state->stmts->RegisterValidPath.create(
        state->db,
        fmt("insert into ValidPaths (path, hash, registrationTime, deriver, narSize, ultimate, sigs, ca%s) values (?, ?, ?, ?, ?, ?, ?, ?%s) "
            "on conflict (path) do update set hash = excluded.hash, narSize = excluded.narSize, ultimate = excluded.ultimate, sigs = excluded.sigs, ca = excluded.ca "
            "returning id;",
            experimentalFeatureSettings.isEnabled(Xp::Provenance) ? ", provenance" : "",
            experimentalFeatureSettings.isEnabled(Xp::Provenance) ? ", ?" : ""));
    state->stmts->UpdatePathInfo.create(
        state->db, "update ValidPaths set narSize = ?, hash = ?, ultimate = ?, sigs = ?, ca = ? where path = ?;");
    state->stmts->AddReference.create(state->db, "insert or replace into Refs (referrer, reference) values (?, ?);");
    state->stmts->QueryPathInfo.create(
        state->db,
        fmt("select id, hash, registrationTime, deriver, narSize, ultimate, sigs, ca%s from ValidPaths where path = ?;",
            experimentalFeatureSettings.isEnabled(Xp::Provenance) ? ", provenance" : ""));
    state->stmts->QueryValidPathId.create(state->db, "select id from ValidPaths where path = ?;");
    state->stmts->QueryReferences.create(
        state->db, "select path from Refs join ValidPaths on reference = id where referrer = ?;");
    state->stmts->QueryReferrers.create(
        state->db,
        "select path from Refs join ValidPaths on referrer = id where reference = (select id from ValidPaths where path = ?);");
    state->stmts->InvalidatePath.create(state->db, "delete from ValidPaths where path = ?;");
    state->stmts->AddDerivationOutput.create(
        state->db, "insert or replace into DerivationOutputs (drv, id, path) values (?, ?, ?);");
    state->stmts->QueryValidDerivers.create(
        state->db, "select v.id, v.path from DerivationOutputs d join ValidPaths v on d.drv = v.id where d.path = ?;");
    state->stmts->QueryDerivationOutputs.create(state->db, "select id, path from DerivationOutputs where drv = ?;");
    // Use "path >= ?" with limit 1 rather than "path like '?%'" to
    // ensure efficient lookup.
    state->stmts->QueryPathFromHashPart.create(state->db, "select path from ValidPaths where path >= ? limit 1;");
    state->stmts->QueryValidPaths.create(state->db, "select path from ValidPaths");
    if (experimentalFeatureSettings.isEnabled(Xp::CaDerivations)) {
        state->stmts->RegisterRealisedOutput.create(
            state->db,
            R"(
                insert into BuildTraceV3 (drvPath, outputName, outputPath, signatures)
                values (?, ?, ?, ?)
                ;
            )");
        state->stmts->UpdateRealisedOutput.create(
            state->db,
            R"(
                update BuildTraceV3
                    set signatures = ?
                where
                    drvPath = ? and
                    outputName = ?
                ;
            )");
        state->stmts->DeleteRealisedOutputByName.create(
            state->db,
            R"(
                delete from BuildTraceV3
                where
                    drvPath = ? and
                    outputName = ?
                ;
            )");
        state->stmts->QueryRealisedOutput.create(
            state->db,
            R"(
                select id, outputPath, signatures from BuildTraceV3
                    where drvPath = ? and outputName = ?
                    ;
            )");
    }
}

AutoCloseFD LocalStore::openGCLock()
{
    auto fnGCLock = config->stateDir.get() / "gc.lock";
    return openLockFile(fnGCLock, /*create=*/true);
}

void LocalStore::deleteStorePath(const std::filesystem::path & path, uint64_t & bytesFreed, bool isKnownPath)
{
    try {
        deletePath(path, bytesFreed);
    } catch (SystemError & e) {
        if (config->ignoreGcDeleteFailure) {
            logWarning(
                {.msg = HintFmt(
                     isKnownPath ? "ignoring failure to remove store path %1%: %2%"
                                 : "ignoring failure to remove garbage in store directory %1%: %2%",
                     PathFmt(path),
                     e.info().msg)});
        } else {
            e.addTrace(
                {},
                isKnownPath ? "While deleting store path %1%" : "While deleting garbage in store directory %1%",
                PathFmt(path));
            throw;
        }
    }
}

LocalStore::~LocalStore()
{
    std::shared_future<void> future;

    {
        auto state(_state->lock());
        if (state->gcRunning)
            future = state->gcFuture;
    }

    if (future.valid()) {
        printInfo("waiting for auto-GC to finish on exit...");
        future.get();
    }

    {
        auto state(_state->lock());
        if (state->gcThread.joinable())
            state->gcThread.join();
    }

    try {
        auto tempRootsFile(_tempRootsFile.lock());
        if (tempRootsFile->fd) {
            /* Delete the file before closing it, i.e. while we still
               hold the lock, to guarantee that nobody else has
               replaced it. */
            tryUnlink(tempRootsFile->path);
            tempRootsFile->fd.close();
        }
    } catch (...) {
        ignoreExceptionInDestructor();
    }
}

std::filesystem::path LocalStoreConfig::getRootsSocketPath() const
{
    return std::filesystem::path(stateDir.get()) / "gc-roots-socket" / "socket";
}

StoreReference LocalStoreConfig::getReference() const
{
    auto params = getQueryParams();
    /* Back-compatibility kludge. Tools like nix-output-monitor expect 'local'
       and can't parse 'local://'. */
    if (params.empty())
        /* TODO: Add the rootDir here as the authority? */
        return {.variant = StoreReference::Local{}};
    return {
        .variant =
            StoreReference::Specified{
                .scheme = *uriSchemes().begin(),
                /* TODO: Add the rootDir here as the authority? */
            },
        .params = std::move(params),
    };
}

bool LocalStoreConfig::getReadOnly() const
{
    return readOnly.get() || StoreConfig::getReadOnly();
}

int LocalStore::getSchema()
{
    int curSchema = 0;
    if (pathExists(schemaPath)) {
        auto s = readFile(schemaPath);
        auto n = string2Int<int>(s);
        if (!n)
            throw Error("%1% is corrupt", PathFmt(schemaPath));
        curSchema = *n;
    }
    return curSchema;
}

void LocalStore::openDB(State & state, bool create)
{
    if (create && config->readOnly) {
        throw Error("cannot create database while in read-only mode");
    }

    if (access(dbDir.string().c_str(), R_OK | (config->readOnly ? 0 : W_OK)))
        throw SysError("Nix database directory %1% is not writable", PathFmt(dbDir));

    /* Open the Nix database. */
    auto & db(state.db);
    auto openMode = config->readOnly ? SQLiteOpenMode::Immutable
                    : create         ? SQLiteOpenMode::Normal
                                     : SQLiteOpenMode::NoCreate;
    state.db = SQLite(dbDir / "db.sqlite", {.mode = openMode, .useWAL = settings.useSQLiteWAL});

#ifdef __CYGWIN__
    /* The cygwin version of sqlite3 has a patch which calls
       SetDllDirectory("/usr/bin") on init. It was intended to fix extension
       loading, which we don't use, and the effect of SetDllDirectory is
       inherited by child processes, and causes libraries to be loaded from
       /usr/bin instead of $PATH. This breaks quite a few things (e.g.
       checkPhase on openssh), so we set it back to default behaviour. */
    SetDllDirectoryW(L"");
#endif

    /* !!! check whether sqlite has been built with foreign key
       support */

    /* Whether SQLite should fsync().  "Normal" synchronous mode
       should be safe enough.  If the user asks for it, don't sync at
       all.  This can cause database corruption if the system
       crashes. */
    std::string syncMode = config->getLocalSettings().fsyncMetadata ? "normal" : "off";
    db.exec("pragma synchronous = " + syncMode);

    /* Keep SQLite's temporary storage in memory. Once one statement's
       journal exceeds 64 KiB (e.g. deleting a path with many
       references, which cascades into `Refs`), SQLite moves the
       statement journal to a temporary file for the rest of the
       transaction, so every later statement's journal costs syscalls.
       In memory, only the largest single statement's journal is held,
       and Nix's statements on this database never create sorter or
       temporary b-tree objects. */
    db.exec("pragma temp_store = memory");

    /* Set the SQLite journal mode.  WAL mode is fastest, so it's the
       default. */
    std::string mode = settings.useSQLiteWAL ? "wal" : "truncate";
    std::string prevMode;
    {
        SQLiteStmt stmt;
        stmt.create(db, "pragma main.journal_mode;");
        if (sqlite3_step(stmt) != SQLITE_ROW)
            SQLiteError::throw_(db, "querying journal mode");
        prevMode = std::string((const char *) sqlite3_column_text(stmt, 0));
    }
    /* Switching a database to WAL mode needs an exclusive
       lock, so retry like any other busy statement. */
    if (prevMode != mode)
        retrySQLite<void>([&]() {
            if (sqlite3_exec(db, ("pragma main.journal_mode = " + mode + ";").c_str(), 0, 0, 0) != SQLITE_OK)
                SQLiteError::throw_(db, "setting journal mode");
        });

    if (mode == "wal") {
        /* persist the WAL files when the db connection is closed. This allows
           for read-only connections without write permissions on the
           containing directory to succeed on a closed db. Setting the
           journal_size_limit to 2^40 bytes results in the WAL files getting
           truncated to 0 on exit and limits the on disk size of the WAL files
           to 2^40 bytes following a checkpoint */
        if (sqlite3_exec(db, "pragma main.journal_size_limit = 1099511627776;", 0, 0, 0) == SQLITE_OK) {
            int enable = 1;
            sqlite3_file_control(db, NULL, SQLITE_FCNTL_PERSIST_WAL, &enable);
        }
    }

    /* Increase the auto-checkpoint interval to 40000 pages.  This
       seems enough to ensure that instantiating the NixOS system
       derivation is done in a single fsync(). */
    if (mode == "wal" && sqlite3_exec(db, "pragma wal_autocheckpoint = 40000;", 0, 0, 0) != SQLITE_OK)
        SQLiteError::throw_(db, "setting autocheckpoint interval");

    /* Initialise the database schema, if necessary. */
    if (create) {
        db.exec({
#embed "schema.sql"
        });
    }
}

void LocalStore::upgradeDBSchema(State & state, bool isNew)
{
    state.db.exec("create table if not exists SchemaMigrations (migration text primary key not null);");

    state.stmts->QuerySchemaMigration.create(state.db, "select 1 from SchemaMigrations where migration = ?;");

    StringSet schemaMigrations;

    {
        SQLiteStmt querySchemaMigrations;
        querySchemaMigrations.create(state.db, "select migration from SchemaMigrations;");
        auto useQuerySchemaMigrations(querySchemaMigrations.use());
        while (useQuerySchemaMigrations.next())
            schemaMigrations.insert(useQuerySchemaMigrations.getStr(0));
    }

    auto doUpgrade = [&](const std::string & migrationName, const std::string & stmt) {
        if (schemaMigrations.contains(migrationName))
            return;

        if (!isNew)
            notice("executing Nix database schema migration '%s'...", migrationName);

        retrySQLite<void>([&]() {
            SQLiteTxn txn(state.db);

            /* Another process may have executed this migration in the
               meantime, so check for it again within the
               transaction. */
            if (state.stmts->QuerySchemaMigration.use().apply(migrationName).next())
                return;

            state.db.execNoRetry(stmt + fmt(";\ninsert or ignore into SchemaMigrations values('%s')", migrationName));
            txn.commit();
        });

        schemaMigrations.insert(migrationName);
    };

    if (experimentalFeatureSettings.isEnabled(Xp::CaDerivations)) {
        doUpgrade(
            "20251017-ca-derivations",
            {
#embed "ca-specific-schema.sql"
            });
    }

    doUpgrade("20260309-drop-redundant-indexreferrer", "drop index if exists IndexReferrer");

    if (experimentalFeatureSettings.isEnabled(Xp::Provenance))
        doUpgrade("20241024-provenance", "alter table ValidPaths add column provenance text");
}

/* To improve purity, users may want to make the Nix store a read-only
   bind mount.  So make the Nix store writable for this process. */
void LocalStore::makeStoreWritable()
{
#ifdef __linux__
    if (!isRootUser())
        return;
    remountReadOnlyWritable(config->realStoreDir.get());
#endif
}

void LocalStore::registerDrvOutput(const Realisation & info, CheckSigsFlag checkSigs)
{
    experimentalFeatureSettings.require(Xp::CaDerivations);
    if (checkSigs == NoCheckSigs || !realisationIsUntrusted(info))
        registerDrvOutputUnchecked(info);
    else
        throw Error(
            "cannot register realisation '%s' because it lacks a signature by a trusted key", info.outPath.to_string());
}

void LocalStore::registerDrvOutputUnchecked(const Realisation & info)
{
    experimentalFeatureSettings.require(Xp::CaDerivations);
    retrySQLite<void>([&]() {
        auto state(_state->lock());
        state->stmts->requireCaDerivations();
        if (auto oldR = queryRealisation_(*state, info.id)) {
            if (info.isCompatibleWith(*oldR)) {
                auto combinedSignatures = oldR->signatures;
                combinedSignatures.insert(info.signatures.begin(), info.signatures.end());
                state->stmts->UpdateRealisedOutput.use()
                    .apply(concatStringsSep(" ", Signature::toStrings(combinedSignatures)))
                    .apply(info.id.drvPath.to_string())
                    .apply(info.id.outputName)
                    .exec();
            } else {
                throw Error(
                    "Trying to register a realisation of '%s', but we already "
                    "have another one locally.\n"
                    "Local:  %s\n"
                    "Remote: %s",
                    info.id.to_string(),
                    printStorePath(oldR->outPath),
                    printStorePath(info.outPath));
            }
        } else {
            state->stmts->RegisterRealisedOutput.use()
                .apply(info.id.drvPath.to_string())
                .apply(info.id.outputName)
                .apply(printStorePath(info.outPath))
                .apply(concatStringsSep(" ", Signature::toStrings(info.signatures)))
                .exec();
        }
    });
}

void LocalStore::deleteBuildTraces(const std::set<DrvOutput> & keys)
{
    experimentalFeatureSettings.require(Xp::CaDerivations);
    retrySQLite<void>([&]() {
        auto state(_state->lock());
        SQLiteTxn txn(state->db);
        for (const auto & key : keys) {
            state->stmts->DeleteRealisedOutputByName.use().apply(key.drvPath.to_string()).apply(key.outputName).exec();
        }
        txn.commit();
    });
}

void LocalStore::cacheDrvOutputMapping(
    State & state, const uint64_t deriver, const std::string & outputName, const StorePath & output)
{
    retrySQLite<void>([&]() {
        state.stmts->AddDerivationOutput.use().apply(deriver).apply(outputName).apply(printStorePath(output)).exec();
    });
}

uint64_t LocalStore::addValidPath(State & state, const ValidPathInfo & info)
{
    if (info.ca.has_value() && !info.isContentAddressed(*this))
        throw Error(
            "cannot add path '%s' to the Nix store because it claims to be content-addressed but isn't",
            printStorePath(info.path));

    auto query = state.stmts->RegisterValidPath.use()
                     .apply(printStorePath(info.path))
                     .apply(info.narHash.to_string(HashFormat::Base16, true))
                     .apply(info.registrationTime == 0 ? time(nullptr) : info.registrationTime)
                     .apply(info.deriver ? printStorePath(*info.deriver) : "", (bool) info.deriver)
                     .apply(info.narSize, info.narSize != 0)
                     .apply(info.ultimate ? 1 : 0, info.ultimate)
                     .apply(concatStringsSep(" ", Signature::toStrings(info.sigs)), !info.sigs.empty())
                     .apply(renderContentAddress(info.ca), (bool) info.ca);
    if (experimentalFeatureSettings.isEnabled(Xp::Provenance))
        query.apply(info.provenance ? info.provenance->to_json_str() : "", (bool) info.provenance);
    /* Valid ids start at 1, so a last-inserted rowid of 0 signals
       that the upsert did an update rather than an insert. */
    state.db.setLastInsertedRowId(0);
    if (!query.next())
        throw Error("registering path '%s' in the Nix database did not return an id", printStorePath(info.path));
    uint64_t id = query.getInt(0);

    /* If the path was already valid (i.e. the upsert did an update
       rather than an insert), the derivation outputs have already
       been registered, so we're done. */
    if (state.db.getLastInsertedRowId() != id)
        return id;

    /* If this is a derivation, then store the derivation outputs in
       the database.  This is useful for the garbage collector: it can
       efficiently query whether a path is an output of some
       derivation. */
    if (info.path.isDerivation()) {
        auto parsedDrv = readInvalidDerivation(info.path);

        /* Verify that the output paths in the derivation are correct
           (i.e., follow the scheme for computing output paths from
           derivations).  Note that if this throws an error, then the
           DB transaction is rolled back, so the path validity
           registration above is undone. */
        checkInvariants(parsedDrv, *this, info.path);

        for (auto & i : outputsAndOptPaths(parsedDrv, *this)) {
            /* Floating CA derivations have indeterminate output paths until
               they are built, so don't register anything in that case */
            if (i.second.second)
                cacheDrvOutputMapping(state, id, i.first, *i.second.second);
        }
    }

    return id;
}

void LocalStore::queryPathInfoUncached(
    const StorePath & path, Callback<std::shared_ptr<const ValidPathInfo>> callback) noexcept
{
    try {
        callback(retrySQLite<std::shared_ptr<const ValidPathInfo>>([&]() {
            return queryPathInfoInternal(*_state->lock(), path);
        }));

    } catch (...) {
        callback.rethrow();
    }
}

std::shared_ptr<const ValidPathInfo> LocalStore::queryPathInfoInternal(State & state, const StorePath & path)
{
    /* Get the path info. */
    auto useQueryPathInfo(state.stmts->QueryPathInfo.use().apply(printStorePath(path)));

    if (!useQueryPathInfo.next())
        return std::shared_ptr<ValidPathInfo>();

    auto id = useQueryPathInfo.getInt(0);

    auto narHash = Hash::dummy;
    try {
        narHash = Hash::parseAnyPrefixed(useQueryPathInfo.getStr(1));
    } catch (BadHash & e) {
        throw Error("invalid-path entry for '%s': %s", printStorePath(path), e.what());
    }

    auto info = std::make_shared<LocalStorePathInfo>(ValidPathInfo(path, UnkeyedValidPathInfo(*this, narHash)), id);

    info->registrationTime = useQueryPathInfo.getInt(2);

    auto s = (const char *) sqlite3_column_text(state.stmts->QueryPathInfo, 3);
    if (s)
        info->deriver = parseStorePath(s);

    /* Note that narSize = NULL yields 0. */
    info->narSize = useQueryPathInfo.getInt(4);

    info->ultimate = useQueryPathInfo.getInt(5) == 1;

    s = (const char *) sqlite3_column_text(state.stmts->QueryPathInfo, 6);
    if (s)
        info->sigs = Signature::parseMany(tokenizeString<StringSet>(s, " "));

    s = (const char *) sqlite3_column_text(state.stmts->QueryPathInfo, 7);
    if (s)
        info->ca = ContentAddress::parseOpt(s);

    /* Get the references. */
    auto useQueryReferences(state.stmts->QueryReferences.use().apply(id));

    while (useQueryReferences.next())
        info->references.insert(parseStorePath(useQueryReferences.getStr(0)));

    if (experimentalFeatureSettings.isEnabled(Xp::Provenance)) {
        auto prov = (const char *) sqlite3_column_text(state.stmts->QueryPathInfo, 8);
        if (prov)
            info->provenance = Provenance::from_json_str(prov);
    }

    return info;
}

/* Update path info in the database. */
void LocalStore::updatePathInfo(State & state, const ValidPathInfo & info)
{
    state.stmts->UpdatePathInfo.use()
        .apply(info.narSize, info.narSize != 0)
        .apply(info.narHash.to_string(HashFormat::Base16, true))
        .apply(info.ultimate ? 1 : 0, info.ultimate)
        .apply(concatStringsSep(" ", Signature::toStrings(info.sigs)), !info.sigs.empty())
        .apply(renderContentAddress(info.ca), (bool) info.ca)
        .apply(printStorePath(info.path))
        .exec();
}

uint64_t LocalStore::queryValidPathId(State & state, const StorePath & path)
{
    /* Avoid a database query if the id is in `pathInfoCache`. */
    if (pathInfoCache) {
        auto cache(pathInfoCache->lock());
        if (auto res = cache->getOrNullptr(path))
            if (auto info = dynamic_cast<const LocalStorePathInfo *>(res->value.get()))
                return info->id;
    }

    auto use(state.stmts->QueryValidPathId.use().apply(printStorePath(path)));
    if (!use.next())
        throw InvalidPath("path '%s' is not valid", printStorePath(path));
    return use.getInt(0);
}

bool LocalStore::isValidPath_(State & state, const StorePath & path)
{
    return state.stmts->QueryValidPathId.use().apply(printStorePath(path)).next();
}

bool LocalStore::isValidPathUncached(const StorePath & path)
{
    return retrySQLite<bool>([&]() { return isValidPath_(*_state->lock(), path); });
}

StorePathSet LocalStore::queryValidPaths(const StorePathSet & paths, SubstituteFlag maybeSubstitute)
{
    StorePathSet res;
    for (auto & i : paths)
        if (isValidPath(i))
            res.insert(i);
    return res;
}

StorePathSet LocalStore::queryAllValidPaths()
{
    return retrySQLite<StorePathSet>([&]() {
        auto state(_state->lock());
        auto use(state->stmts->QueryValidPaths.use());
        StorePathSet res;
        while (use.next())
            res.insert(parseStorePath(use.getStr(0)));
        return res;
    });
}

void LocalStore::queryReferrers(State & state, const StorePath & path, StorePathSet & referrers)
{
    auto useQueryReferrers(state.stmts->QueryReferrers.use().apply(printStorePath(path)));

    while (useQueryReferrers.next())
        referrers.insert(parseStorePath(useQueryReferrers.getStr(0)));
}

void LocalStore::queryReferrers(const StorePath & path, StorePathSet & referrers)
{
    return retrySQLite<void>([&]() { queryReferrers(*_state->lock(), path, referrers); });
}

StorePathSet LocalStore::queryValidDerivers(const StorePath & path)
{
    return retrySQLite<StorePathSet>([&]() {
        auto state(_state->lock());

        auto useQueryValidDerivers(state->stmts->QueryValidDerivers.use().apply(printStorePath(path)));

        StorePathSet derivers;
        while (useQueryValidDerivers.next())
            derivers.insert(parseStorePath(useQueryValidDerivers.getStr(1)));

        return derivers;
    });
}

std::map<std::string, std::optional<StorePath>>
LocalStore::queryStaticPartialDerivationOutputMap(const StorePath & path)
{
    return retrySQLite<std::map<std::string, std::optional<StorePath>>>([&]() {
        auto state(_state->lock());
        std::map<std::string, std::optional<StorePath>> outputs;
        uint64_t drvId;
        drvId = queryValidPathId(*state, path);
        auto use(state->stmts->QueryDerivationOutputs.use().apply(drvId));
        while (use.next())
            outputs.insert_or_assign(use.getStr(0), parseStorePath(use.getStr(1)));

        return outputs;
    });
}

std::optional<StorePath>
LocalStore::queryStaticPartialDerivationOutput(const StorePath & path, const std::string & outputName)
{
    auto outputs = queryStaticPartialDerivationOutputMap(path);
    auto it = outputs.find(outputName);
    if (it == outputs.end()) {
        /* Only throw if CA derivations is disabled, because then the
           SQL table is complete.

           With CA derivations enabled, derivations without static
           outputs exist, this absence of a row in this table does not
           mean the derivation doesn't have an output necessarily, just
           that that it doesn't have an output with a known output path.
          */
        if (!experimentalFeatureSettings.isEnabled(Xp::CaDerivations))
            throw Error("derivation '%s' does not have an output named '%s'", printStorePath(path), outputName);
        return std::nullopt;
    }
    return it->second;
}

std::optional<StorePath> LocalStore::queryPathFromHashPart(const std::string & hashPart)
{
    if (hashPart.size() != StorePath::HashLen)
        throw Error("invalid hash part");

    std::string prefix = storeDir + "/" + hashPart;

    return retrySQLite<std::optional<StorePath>>([&]() -> std::optional<StorePath> {
        auto state(_state->lock());

        auto useQueryPathFromHashPart(state->stmts->QueryPathFromHashPart.use().apply(prefix));

        if (!useQueryPathFromHashPart.next())
            return {};

        const char * s = (const char *) sqlite3_column_text(state->stmts->QueryPathFromHashPart, 0);
        if (s && prefix.compare(0, prefix.size(), s, prefix.size()) == 0)
            return parseStorePath(s);
        return {};
    });
}

void LocalStore::registerValidPath(const ValidPathInfo & info)
{
    registerValidPaths({{info.path, info}});
}

void LocalStore::registerValidPaths(const ValidPathInfos & infos)
{
#ifndef _WIN32
    /* SQLite will fsync by default, but the new valid paths may not
       be fsync-ed.  So some may want to fsync them before registering
       the validity, at the expense of some speed of the path
       registering operation. */
    if (config->getLocalSettings().syncBeforeRegistering)
        sync();
#endif

    return retrySQLite<void>([&]() {
        auto state(_state->lock());

        SQLiteTxn txn(state->db);
        StorePathSet paths;
        std::unordered_map<StorePath, uint64_t> ids;

        for (auto & [_, i] : infos) {
            assert(i.narHash.algo == HashAlgorithm::SHA256);
            ids.insert_or_assign(i.path, addValidPath(*state, i));
            paths.insert(i.path);
        }

        for (auto & [_, i] : infos) {
            auto referrer = ids.at(i.path);
            for (auto & j : i.references) {
                auto k = ids.find(j);
                /* Note that queryValidPathId() uses pathInfoCache, so it's possible that path `j` has been
                 * garbage-collected. But that's fine: the foreign key constraint on Refs will detect that the ID is no
                 * longer valid. Path IDs are never reused so there is no possibility that ID now refers to another
                 * path. */
                state->stmts->AddReference.use()
                    .apply(referrer)
                    .apply(k != ids.end() ? k->second : queryValidPathId(*state, j))
                    .exec();
            }
        }

        /* Do a topological sort of the paths.  This will throw an
           error if a cycle is detected and roll back the
           transaction.  Cycles can only occur when a derivation
           has multiple outputs. */
        const auto topoSortResult = topoSort(paths, [&](const StorePath & path) {
            auto i = infos.find(path);
            return i == infos.end() ? StorePathSet() : i->second.references;
        });

        std::visit(
            overloaded{
                [&](const Cycle<StorePath> & cycle) {
                    throw BuildError(
                        BuildResult::Failure::OutputRejected,
                        "cycle detected in the references of '%s' from '%s'",
                        printStorePath(cycle.path),
                        printStorePath(cycle.parent));
                },
                [](const std::vector<StorePath> &) { /* Success, continue */ }},
            topoSortResult);

        txn.commit();

        /* Cache what's in the database, not `infos`: it lacks fields
           like the registration time. */
        if (pathInfoCache) {
            auto cache(pathInfoCache->lock());
            for (auto & [path, _] : infos)
                cache->upsert(path, PathInfoCacheValue{.value = queryPathInfoInternal(*state, path)});
        }
    });
}

/* Invalidate a path.  The caller is responsible for checking that
   there are no referrers. */
void LocalStore::invalidatePath(State & state, const StorePath & path)
{
    debug("invalidating path '%s'", printStorePath(path));

    state.stmts->InvalidatePath.use().apply(printStorePath(path)).exec();

    /* Note that the foreign key constraints on the Refs table take
       care of deleting the references entries for `path'. */

    invalidatePathInfoCacheFor(path);
}

const PublicKeys & LocalStore::getPublicKeys()
{
    auto state(_state->lock());
    if (!state->publicKeys)
        state->publicKeys = std::make_unique<PublicKeys>(getDefaultPublicKeys());
    return *state->publicKeys;
}

bool LocalStore::pathInfoIsUntrusted(const ValidPathInfo & info)
{
    return config->requireSigs && !info.checkSignatures(*this, getPublicKeys());
}

bool LocalStore::realisationIsUntrusted(const Realisation & realisation)
{
    return config->requireSigs && !realisation.checkSignatures(realisation.id, getPublicKeys());
}

/* Whether the client sent a zero NAR hash for a content-addressed path,
   see `WorkerProto::featureZeroNarHash`. */
static bool hasZeroNarHash(const ValidPathInfo & info)
{
    return info.ca && info.narHash == Hash(HashAlgorithm::SHA256);
}

/* Check whether `path` exists and is owned by the current user. This is
   used to decide whether to trust a previously-unpacked store path and
   its `.unpacked` marker. Otherwise, if sandboxing is disabled, a build
   user could plant files to trick us into registering an arbitrary
   store path as valid. */
static bool existsAndIsOwnedBySelf(const std::filesystem::path & path)
{
    auto st = maybeLstat(path);
    if (!st)
        return false;
#ifndef _WIN32
    if (st->st_uid != geteuid())
        return false;
#endif
    return true;
}

/**
 * Move a path that was restored in a temporary directory in the store to its
 * final location. `tempPath` must have been restored using `hooks`
 * (see `makeCanonicalisingRestoreHooks()`), which are also applied by the
 * copying fallback below, so the result has canonical metadata either way.
 */
static void moveTempPathIntoStore(
    const std::filesystem::path & tempPath, const std::filesystem::path & realPath, RestoreSinkHooks * hooks)
{
    try {
        /* movePath and not renameFile because at this point the top-level directory is
           read-only. */
        movePath(tempPath, realPath);
    } catch (const SystemError & e) {
        if (!e.is(std::errc::cross_device_link))
            throw;

        /* This can happen even though both paths are on the same filesystem, e.g. with overlayfs
           (https://github.com/NixOS/nix/issues/6262). So we can't copy to a temporary location and rename that to
           `realPath`, since that rename would fail in the same way. Copy directly to `realPath` instead. */
        warn("can't rename %s as %s, copying instead", PathFmt(tempPath), PathFmt(realPath));
        RestoreSink copySink{/*startFsync=*/false, /*hooks=*/hooks};
        copySink.dstPath = realPath;
        AutoDelete delRealPath(realPath);
        copyRecursive(*makeFSSourceAccessor(tempPath), CanonPath::root, copySink, CanonPath::root);
        delRealPath.cancel();
    }
}

void LocalStore::doAddToStore(ValidPathInfo & info, Source & source, RepairFlag repair)
{
    const LocalSettings & localSettings = config->getLocalSettings();

    auto realPath = toRealPath(info.path);

    /* We'll restore to a temporary location accessible only to us first, confirm that
       the narHash/narSize/ca match after restoration and only then move the path into
       the expected location. */
    auto [tempDir, tempDirFd] = createTempDirInStore();
    AutoDelete delTempDir(tempDir);
    std::filesystem::path tempPath = tempDir / "x";

    /* Maybe free up some disk space (before writing the NAR) so that
       restorePath() below doesn't fail with ENOSPC. */
    autoGC();

    /* While restoring the path from the NAR, compute the hash
       of the NAR. */
    HashSink hashSink(HashAlgorithm::SHA256);

    TeeSource wrapperSource{source, hashSink};

    auto canonicalisingRestoreHooks = makeCanonicalisingRestoreHooks(NIX_WHEN_SUPPORT_ACLS2(localSettings.ignoredAcls));

    restorePath(tempPath, wrapperSource, localSettings.fsyncStorePaths, canonicalisingRestoreHooks.get());

    auto hashResult = hashSink.finish();

    if (hashResult.numBytesDigested != info.narSize)
        throw Error(
            "size mismatch importing path '%s';\n  specified: %s\n  got:       %s",
            printStorePath(info.path),
            info.narSize,
            hashResult.numBytesDigested);

    /* The content address check below verifies the contents. */
    if (hasZeroNarHash(info))
        info.narHash = hashResult.hash;
    else if (hashResult.hash != info.narHash)
        throw HashMismatchError(
            "hash mismatch importing path '%s';\n  specified: %s\n  got:       %s",
            printStorePath(info.path),
            info.narHash.to_string(HashFormat::SRI, true),
            hashResult.hash.to_string(HashFormat::SRI, true));

    if (info.ca) {
        auto & specified = *info.ca;
        auto actualHash = ({
            SourcePath sourcePath = {makeFSSourceAccessor(tempPath)};
            Hash h{HashAlgorithm::SHA256}; // throwaway def to appease C++
            auto fim = specified.method.getFileIngestionMethod();
            switch (fim) {
            case FileIngestionMethod::Flat:
            case FileIngestionMethod::NixArchive: {
                MaskedHashSink caSink{
                    specified.hash.algo,
                    std::string{info.path.hashPart()},
                };
                dumpPath(sourcePath, caSink, (FileSerialisationMethod) fim);
                h = caSink.finish().hash;
                break;
            }
            case FileIngestionMethod::Git:
                h = git::dumpHash(specified.hash.algo, sourcePath).hash;
                break;
            }
            ContentAddress{
                .method = specified.method,
                .hash = std::move(h),
            };
        });
        if (specified.hash != actualHash.hash) {
            throw HashMismatchError(
                "ca hash mismatch importing path '%s';\n  specified: %s\n  got:       %s",
                printStorePath(info.path),
                specified.hash.to_string(HashFormat::Nix32, true),
                actualHash.hash.to_string(HashFormat::Nix32, true));
        }
    }

    /* Now that the content address / signed NAR contents is checked, we can move the path into place.
        TODO: We should use atomic exchange (RENAME_EXCHANGE and renamex_np with RENAME_SWAP) if possible. */

    /* The contents are about to change, so a previous unpacking can't be reused. */
    deletePath(unpackedMarkerFor(realPath));

    /* Delete the path for good measure even if not repairing. */
    deletePath(realPath);

    /* Move the temporary path we restored above. */
    moveTempPathIntoStore(tempPath, realPath, canonicalisingRestoreHooks.get());

    /* Clean up the staging directory. */
    delTempDir.deletePath();
    tempDirFd.close();

    optimisePath(realPath, repair); // FIXME: combine with hashPath()

    if (localSettings.fsyncStorePaths) {
        recursiveSync(realPath);
        syncParent(realPath);
    }
}

void LocalStore::addToStore(const ValidPathInfo & info, Source & source, RepairFlag repair, CheckSigsFlag checkSigs)
{
    if (checkSigs && pathInfoIsUntrusted(info))
        throw Error("cannot add path '%s' because it lacks a signature by a trusted key", printStorePath(info.path));

    {
        addTempRoot(info.path);

        if (repair || !isValidPath(info.path)) {

            PathLocks outputLock;

            auto realPath = toRealPath(info.path);

            /* Lock the output path.  But don't lock if we're being called
               from a build hook (whose parent process already acquired a
               lock on this path). */
            if (!locksHeld.count(printStorePath(info.path)))
                outputLock.lockPaths({realPath}, fmt("waiting for lock on '%s'", Magenta(printStorePath(info.path))));

            /* The path may have been created by another process in the meantime, so check again. */
            if (repair || !isValidPathUncached(info.path)) {

                auto infoWithHash = info;
                doAddToStore(infoWithHash, source, repair);

                registerValidPath(infoWithHash);
            } else
                // We may have a negative cache entry for this path, so get rid of it.
                invalidatePathInfoCacheFor(info.path);

            outputLock.setDeletion(true);
        }
    }
}

void LocalStore::addMultipleToStore(
    PathsSource && pathsToCopy, Activity & act, RepairFlag repair, CheckSigsFlag checkSigs)
{
    /* Atomic because it's decremented from the worker threads below
       (when a download is skipped). */
    std::atomic<uint64_t> bytesExpected{0};
    for (auto & [info, _] : pathsToCopy)
        bytesExpected += info.narSize;
    act.setExpected(actCopyPath, bytesExpected);

    std::atomic<size_t> nrDone{0};
    std::atomic<uint64_t> nrRunning{0};
    auto showProgress = [&, nrTotal = pathsToCopy.size()]() { act.progress(nrDone, nrTotal, nrRunning); };

    using PathWithSource = std::pair<ValidPathInfo, std::unique_ptr<Source>>;

    /* Stage A: figure out which paths are not already valid, lock them,
       and re-check their validity under the lock.

       `PathLocks::lockPaths()` acquires the locks in sorted order, so
       all processes lock store paths in the same order and we cannot
       deadlock against another process writing to the same store. All
       locks are held until we've registered the paths as valid
       (stage C). */
    std::set<std::filesystem::path> pathsToLock;
    std::vector<PathWithSource *> maybeToWrite;

    for (auto & item : pathsToCopy) {
        auto & info = item.first;

        if (checkSigs && pathInfoIsUntrusted(info))
            throw Error(
                "cannot add path '%s' because it lacks a signature by a trusted key", printStorePath(info.path));

        addTempRoot(info.path);

        if (!repair && isValidPath(info.path)) {
            nrDone++;
            showProgress();
            continue;
        }

        maybeToWrite.push_back(&item);

        /* Lock the output path. But don't lock if we're being called
           from a build hook (whose parent process already acquired a
           lock on this path). */
        if (!locksHeld.count(printStorePath(info.path)))
            pathsToLock.insert(toRealPath(info.path));
    }

    if (maybeToWrite.empty())
        return;

    PathLocks outputLocks;
    if (!pathsToLock.empty())
        outputLocks.lockPaths(pathsToLock);

    std::vector<PathWithSource *> toWrite;

    for (auto * item : maybeToWrite) {
        auto & info = item->first;

        /* The path may have been created by another process in the meantime. */
        if (!repair && isValidPathUncached(info.path)) {
            // We may have a negative cache entry for this path, so get rid of it.
            invalidatePathInfoCacheFor(info.path);
            nrDone++;
            showProgress();
            continue;
        }

        info.ultimate = false;
        toWrite.push_back(item);
    }

    /* Stage B: extract the NARs in parallel, in order of descending NAR
       size so that the largest (and typically slowest) NARs are started
       first. This does everything `addToStore` does except registering
       the paths as valid, which is deferred to stage C. */
    std::sort(toWrite.begin(), toWrite.end(), [](auto * a, auto * b) { return a->first.narSize > b->first.narSize; });

    /* Use enough threads to saturate both the local CPUs (for
       decompression/hashing/optimising) and the incoming connections to
       the source store (e.g. a binary cache). */
    ThreadPool pool(std::max((size_t) std::thread::hardware_concurrency(), fileTransferSettings.httpConnections.get()));

    for (auto * item : toWrite) {
        pool.enqueue([&, item]() {
            checkInterrupt();

            auto & info = item->first;

            /* Make sure that the Source object is destroyed when
               we're done. In particular, a SinkToSource object must
               be destroyed to ensure that the destructors on its
               stack frame are run; this includes
               LegacySSHStore::narFromPath()'s connection lock. */
            auto source = std::move(item->second);

            MaintainCount<decltype(nrRunning)> mc(nrRunning);
            showProgress();

            /* The existence of `<realPath>.unpacked` marks that the NAR
               for this path was previously unpacked (see below). This allows
               an interrupted `addMultipleToStore()` to reuse already-extracted
               paths instead of re-fetching them.

               Require both the marker and the unpacked path to be owned
               by us, so that (when sandboxing is disabled) a build user
               can't plant a fake marker to trick us into registering an
               arbitrary path as valid.

               Note that GC will delete the marker before the path itself,
               so if the marker and the path both exists, the contents of
               the path are correct. */
            auto realPath = toRealPath(info.path);
            auto unpackedMarker = unpackedMarkerFor(realPath);

            if (!repair && !hasZeroNarHash(info) && existsAndIsOwnedBySelf(unpackedMarker)
                && existsAndIsOwnedBySelf(realPath)) {
                notice("reusing previously unpacked path at '%s'", printStorePath(info.path));
                act.setExpected(actCopyPath, bytesExpected -= info.narSize);
            } else {
                doAddToStore(info, *source, repair);
                /* The path has been unpacked, so mark it as such. */
                writeFile(unpackedMarker, "");
            }

            nrDone++;
            showProgress();
        });
    }

    pool.process();

    /* Stage C: register all the newly added paths as valid in a single
       transaction. */
    ValidPathInfos infos;
    for (auto * item : toWrite)
        infos.insert_or_assign(item->first.path, item->first);

    registerValidPaths(infos);

    /* Now that the paths are registered as valid, the .unpacked markers are no longer needed. */
    for (auto * item : toWrite)
        tryUnlink(unpackedMarkerFor(toRealPath(item->first.path)));

    outputLocks.setDeletion(true);
}

StorePath LocalStore::addToStoreFromDump(
    Source & source0,
    std::string_view name,
    FileSerialisationMethod dumpMethod,
    ContentAddressMethod hashMethod,
    HashAlgorithm hashAlgo,
    const StorePathSet & references,
    RepairFlag repair,
    std::shared_ptr<const Provenance> provenance)
{
    return addToStoreFromDump(
        source0, name, dumpMethod, hashMethod, hashAlgo, references, repair, false, std::move(provenance));
}

StorePath LocalStore::addToStoreFromDump(
    Source & source0,
    std::string_view name,
    FileSerialisationMethod dumpMethod,
    ContentAddressMethod hashMethod,
    HashAlgorithm hashAlgo,
    const StorePathSet & originalReferences,
    RepairFlag repair,
    bool filterReferences,
    std::shared_ptr<const Provenance> provenance)
{
    /* For computing the store path. */
    auto hashSink = std::make_shared<HashSink>(hashAlgo);
    std::shared_ptr<Sink> sink = hashSink;
    std::optional<PathRefScanSink> refSink = std::nullopt;
    if (filterReferences) {
        // Only scan if we really need to, since it's slower.
        refSink = PathRefScanSink::fromPaths(originalReferences);
        sink = std::make_shared<TeeSink>(*hashSink, *refSink);
    }
    TeeSource source{source0, *sink};
    const LocalSettings & localSettings = config->getLocalSettings();

    /* Read the source path into memory, but only if it's up to
       narBufferSize bytes. If it's larger, write it to a temporary
       location in the Nix store. If the subsequently computed
       destination store path is already valid, we just delete the
       temporary path. Otherwise, we move it to the destination store
       path. */
    bool inMemory = false;

    /* Because std::string has resize_and_overwrite. */
    std::string dump;

    /* Fill out buffer, and decide whether we are working strictly in
       memory based on whether we break out because the buffer is full
       or the original source is empty */
    while (dump.size() < localSettings.narBufferSize) {
        const auto oldSize = dump.size();
        constexpr size_t chunkSize = 65536;
        auto want = std::min(chunkSize, localSettings.narBufferSize - oldSize);
        std::exception_ptr ex;
        dump.resize_and_overwrite(
            oldSize + want,
            [&inMemory, &source, &ex, sz = oldSize](char * buf, std::size_t bufSize) -> std::string::size_type {
                try {
                    auto got = source.read(buf + sz, bufSize - sz);
                    return sz + got;
                } catch (EndOfFile &) {
                    inMemory = true;
                    return sz;
                } catch (...) {
                    ex = std::current_exception();
                    return sz;
                }
            });
        if (ex)
            std::rethrow_exception(ex);
        if (inMemory)
            break;
    }

    std::unique_ptr<AutoDelete> delTempDir;
    std::filesystem::path tempPath;
    std::filesystem::path tempDir;
    AutoCloseFD tempDirFd;

    bool methodsMatch = static_cast<FileIngestionMethod>(dumpMethod) == hashMethod.getFileIngestionMethod();

    /* If the methods don't match, our streaming hash of the dump is the
       wrong sort, and we need to rehash.
       References are also in store path, if scanning we will need to move */
    bool inMemoryAndDontNeedRestore = inMemory && methodsMatch && !filterReferences;
    auto canonicalisingRestoreHooks =
        makeCanonicalisingRestoreHooks(NIX_WHEN_SUPPORT_ACLS2(config->getLocalSettings().ignoredAcls));

    if (!inMemoryAndDontNeedRestore) {
        /* Drain what we pulled so far, and then keep on pulling */
        StringSource dumpSource{dump};
        ChainSource bothSource{dumpSource, source};

        std::tie(tempDir, tempDirFd) = createTempDirInStore();
        delTempDir = std::make_unique<AutoDelete>(tempDir);
        tempPath = tempDir / "x";

        restorePath(tempPath, bothSource, dumpMethod, localSettings.fsyncStorePaths, canonicalisingRestoreHooks.get());

        std::string().swap(dump);
    }

    auto [dumpHash, size] = hashSink->finish();

    StorePathSet references;
    if (refSink.has_value()) {
        references = refSink->getResultPaths();
    } else {
        references = originalReferences;
    }

    auto desc = ContentAddressWithReferences::fromParts(
        hashMethod,
        methodsMatch ? dumpHash
                     : hashPath(makeFSSourceAccessor(tempPath), hashMethod.getFileIngestionMethod(), hashAlgo).first,
        {
            .others = references,
            // caller is not capable of creating a self-reference, because this is content-addressed without modulus
            .self = false,
        });

    auto dstPath = makeFixedOutputPathFromCA(name, desc);

    addTempRoot(dstPath);

    if (repair || !isValidPath(dstPath)) {

        /* The first check above is an optimisation to prevent
           unnecessary lock acquisition. */

        auto realPath = toRealPath(dstPath);

        PathLocks outputLock({realPath});

        /* The path may have been created by another process in the meantime, so check again. */
        if (repair || !isValidPathUncached(dstPath)) {

            /* The contents are about to change, so a previous unpacking can't be reused. */
            deletePath(unpackedMarkerFor(realPath));

            deletePath(realPath);

            autoGC();

            if (inMemoryAndDontNeedRestore) {
                StringSource dumpSource{dump};
                /* Restore from the buffer in memory. */
                auto fim = hashMethod.getFileIngestionMethod();
                switch (fim) {
                case FileIngestionMethod::Flat:
                case FileIngestionMethod::NixArchive:
                    restorePath(
                        realPath,
                        dumpSource,
                        (FileSerialisationMethod) fim,
                        localSettings.fsyncStorePaths,
                        canonicalisingRestoreHooks.get());
                    break;
                case FileIngestionMethod::Git:
                    // doesn't correspond to serialization method, so
                    // this should be unreachable
                    assert(false);
                }
            } else {
                /* Move the temporary path we restored above. */
                moveTempPathIntoStore(tempPath, realPath, canonicalisingRestoreHooks.get());
            }

            /* For computing the nar hash. In recursive SHA-256 mode, this
               is the same as the store hash, so no need to do it again. */
            HashResult narHash = {dumpHash, size};
            if (dumpMethod != FileSerialisationMethod::NixArchive || hashAlgo != HashAlgorithm::SHA256) {
                HashSink narSink{HashAlgorithm::SHA256};
                dumpPath(realPath, narSink);
                narHash = narSink.finish();
            }

            optimisePath(realPath, repair);

            if (localSettings.fsyncStorePaths) {
                recursiveSync(realPath);
                syncParent(realPath);
            }

            auto info = ValidPathInfo::makeFromCA(*this, name, std::move(desc), narHash.hash);
            info.narSize = narHash.numBytesDigested;
            info.provenance = provenance;
            registerValidPath(info);
        } else
            // We may have a negative cache entry for this path, so get rid of it.
            invalidatePathInfoCacheFor(dstPath);

        outputLock.setDeletion(true);
    }

    return dstPath;
}

/* Create a temporary directory in the store that won't be
   garbage-collected until the returned FD is closed. */
std::pair<std::filesystem::path, AutoCloseFD> LocalStore::createTempDirInStore()
{
    std::filesystem::path tmpDirFn;
    AutoCloseFD tmpDirFd;
    bool lockedByUs = false;
    do {
        /* There is a slight possibility that `tmpDir' gets deleted by
           the GC between createTempDir() and when we acquire a lock on it.
           We'll repeat until 'tmpDir' exists and we've locked it.
           Make the directory accessible only to the current user. */
        tmpDirFn = createTempDir(config->realStoreDir.get(), "tmp", /*mode=*/0700);
        auto tmpDirFdOrError = openDirectory(tmpDirFn, FinalSymlink::DontFollow);
        if (!tmpDirFdOrError) {
            continue;
        }
        tmpDirFd = std::move(tmpDirFdOrError).value();
        lockedByUs = lockFile(tmpDirFd.get(), ltWrite, true);
    } while (!pathExists(tmpDirFn) || !lockedByUs);
    return {tmpDirFn, std::move(tmpDirFd)};
}

void PathInUse::anchor() {}

void LocalStore::invalidatePathChecked(const StorePath & path)
{
    retrySQLite<void>([&]() {
        auto state(_state->lock());

        SQLiteTxn txn(state->db);

        if (isValidPath_(*state, path)) {
            StorePathSet referrers;
            queryReferrers(*state, path, referrers);
            referrers.erase(path); /* ignore self-references */
            if (!referrers.empty())
                throw PathInUse(
                    "cannot delete path '%s' because it is in use by %s",
                    printStorePath(path),
                    concatMapStringsSep(", ", referrers, [&](auto & p) { return "'" + printStorePath(p) + "'"; }));
            invalidatePath(*state, path);
        }

        txn.commit();
    });
}

bool LocalStore::verifyStore(bool checkContents, RepairFlag repair)
{
    printInfo("reading the Nix store...");

    /* Acquire the global GC lock to get a consistent snapshot of
       existing and valid paths. */
    auto fdGCLock = openGCLock();
    FdLock gcLock(fdGCLock.get(), ltRead, true, "waiting for the big garbage collector lock");

    auto [errors, validPaths] = verifyAllValidPaths(repair);

    /* Optionally, check the content hashes (slow). */
    if (checkContents) {

        printInfo("checking link hashes...");

        for (auto & link : DirectoryIterator{linksDir}) {
            checkInterrupt();
            auto name = link.path().filename();
            printMsg(lvlTalkative, "checking contents of %s", PathFmt(name));
            std::string hash =
                hashPath(makeFSSourceAccessor(link.path()), FileIngestionMethod::NixArchive, HashAlgorithm::SHA256)
                    .first.to_string(HashFormat::Nix32, false);
            if (hash != name.string()) {
                printError(
                    "link %s was modified! expected hash %s, got '%s'", PathFmt(link.path()), name.string(), hash);
                if (repair) {
                    unlinkIfExists(link.path());
                    printInfo("removed link %s", PathFmt(link.path()));
                } else {
                    errors = true;
                }
            }
        }

        printInfo("checking store hashes...");

        Hash nullHash(HashAlgorithm::SHA256);

        for (auto & i : validPaths) {
            try {
                auto info =
                    std::const_pointer_cast<ValidPathInfo>(std::shared_ptr<const ValidPathInfo>(queryPathInfo(i)));

                /* Check the content hash (optionally - slow). */
                printMsg(lvlTalkative, "checking contents of '%s'", printStorePath(i));

                auto hashSink = HashSink(info->narHash.algo);

                dumpPath(toRealPath(i), hashSink);
                auto current = hashSink.finish();

                if (info->narHash != nullHash && info->narHash != current.hash) {
                    printError(
                        "path '%s' was modified! expected hash '%s', got '%s'",
                        printStorePath(i),
                        info->narHash.to_string(HashFormat::Nix32, true),
                        current.hash.to_string(HashFormat::Nix32, true));
                    if (repair)
                        getBuilder()->repairPath(i);
                    else
                        errors = true;
                } else {

                    bool update = false;

                    /* Fill in missing hashes. */
                    if (info->narHash == nullHash) {
                        printInfo("fixing missing hash on '%s'", printStorePath(i));
                        info->narHash = current.hash;
                        update = true;
                    }

                    /* Fill in missing narSize fields (from old stores). */
                    if (info->narSize == 0) {
                        printInfo("updating size field on '%s' to %s", printStorePath(i), current.numBytesDigested);
                        info->narSize = current.numBytesDigested;
                        update = true;
                    }

                    if (update)
                        updatePathInfo(*_state->lock(), *info);
                }

            } catch (Error & e) {
                /* It's possible that the path got GC'ed, so ignore
                   errors on invalid paths. */
                if (isValidPath(i))
                    logError(e.info());
                else
                    logWarning(e.info());
                errors = true;
            }
        }
    }

    return errors;
}

LocalStore::VerificationResult LocalStore::verifyAllValidPaths(RepairFlag repair)
{
    StorePathSet storePathsInStoreDir;
    /* Why aren't we using `queryAllValidPaths`? Because that would
       tell us about all the paths than the database knows about. Here we
       want to know about all the store paths in the store directory,
       regardless of what the database thinks.

       We will end up cross-referencing these two sources of truth (the
       database and the filesystem) in the loop below, in order to catch
       invalid states.
     */
    for (auto & i : DirectoryIterator{config->realStoreDir.get()}) {
        checkInterrupt();
        if (auto storePath = StorePath::parse(i.path().filename().string()))
            storePathsInStoreDir.insert(std::move(*storePath));
    }

    /* Synchronisation points for testing, see
       tests/functional/verify-concurrent-add.sh. */
    if (auto p = getEnv("_NIX_TEST_VERIFY_SYNC_1"))
        writeFile(*p, "");
    if (auto p = getEnv("_NIX_TEST_VERIFY_SYNC_2"))
        readFile(*p);

    /* Check whether all valid paths actually exist. */
    printInfo("checking path existence...");

    StorePathSet done;

    /* The scan above is not a snapshot. A path that was added while it
       ran (its file created, then registered) can be missing from it and
       still be in the query below, so check such a path on disk before
       treating it as gone. The GC lock keeps the garbage collector from
       deleting paths meanwhile. */
    auto existsInStoreDir = [&](const StorePath & storePath) {
        return storePathsInStoreDir.count(storePath) || pathExists(config->realStoreDir.get() / storePath.to_string());
    };

    bool errors = false;
    StorePathSet validPaths;

    for (auto & i : queryAllValidPaths())
        verifyPath(i, existsInStoreDir, done, validPaths, repair, errors);

    return {
        .errors = errors,
        .validPaths = validPaths,
    };
}

void LocalStore::verifyPath(
    const StorePath & path,
    fun<bool(const StorePath &)> existsInStoreDir,
    StorePathSet & done,
    StorePathSet & validPaths,
    RepairFlag repair,
    bool & errors)
{
    checkInterrupt();

    if (!done.insert(path).second)
        return;

    if (!existsInStoreDir(path)) {
        /* Check any referrers first.  If we can invalidate them
           first, then we can invalidate this path as well. */
        bool canInvalidate = true;
        StorePathSet referrers;
        queryReferrers(path, referrers);
        for (auto & i : referrers)
            if (i != path) {
                verifyPath(i, existsInStoreDir, done, validPaths, repair, errors);
                if (validPaths.count(i))
                    canInvalidate = false;
            }

        auto pathS = printStorePath(path);

        if (canInvalidate) {
            printInfo("path '%s' disappeared, removing from database...", pathS);
            invalidatePath(*_state->lock(), path);
        } else {
            printError("path '%s' disappeared, but it still has valid referrers!", pathS);
            if (repair)
                try {
                    getBuilder()->repairPath(path);
                } catch (Error & e) {
                    logWarning(e.info());
                    errors = true;
                }
            else
                errors = true;
        }

        return;
    }

    validPaths.insert(std::move(path));
}

unsigned int LocalStore::getProtocol()
{
    return WorkerProto::latest.number.toWire();
}

std::optional<TrustedFlag> LocalStore::isTrustedClient()
{
    return Trusted;
}

void LocalStore::vacuumDB()
{
    _state->lock()->db.exec("vacuum");
}

void LocalStore::addSignatures(const StorePath & storePath, const std::set<Signature> & sigs)
{
    retrySQLite<void>([&]() {
        auto state(_state->lock());

        SQLiteTxn txn(state->db);

        auto info = std::const_pointer_cast<ValidPathInfo>(queryPathInfoInternal(*state, storePath));
        if (!info)
            throw InvalidPath("path '%s' is not valid", printStorePath(storePath));

        info->sigs.insert(sigs.begin(), sigs.end());

        updatePathInfo(*state, *info);

        txn.commit();

        if (pathInfoCache)
            pathInfoCache->lock()->upsert(storePath, PathInfoCacheValue{.value = info});
    });
}

std::optional<std::pair<int64_t, UnkeyedRealisation>>
LocalStore::queryRealisationCore_(LocalStore::State & state, const DrvOutput & id)
{
    state.stmts->requireCaDerivations();
    auto useQueryRealisedOutput(
        state.stmts->QueryRealisedOutput.use().apply(id.drvPath.to_string()).apply(id.outputName));
    if (!useQueryRealisedOutput.next())
        return std::nullopt;
    auto realisationDbId = useQueryRealisedOutput.getInt(0);
    auto outputPath = parseStorePath(useQueryRealisedOutput.getStr(1));
    auto signatures = tokenizeString<StringSet>(useQueryRealisedOutput.getStr(2));

    return {
        {realisationDbId,
         UnkeyedRealisation{
             .outPath = outputPath,
             .signatures = Signature::parseMany(signatures),
         }}};
}

std::optional<const UnkeyedRealisation> LocalStore::queryRealisation_(LocalStore::State & state, const DrvOutput & id)
{
    auto maybeCore = queryRealisationCore_(state, id);
    if (!maybeCore)
        return std::nullopt;
    auto [realisationDbId, res] = *maybeCore;

    return {res};
}

void LocalStore::queryRealisationUncached(
    const DrvOutput & id, Callback<std::shared_ptr<const UnkeyedRealisation>> callback) noexcept
{
    try {
        auto maybeRealisation = retrySQLite<std::optional<const UnkeyedRealisation>>(
            [&]() { return queryRealisation_(*_state->lock(), id); });
        if (maybeRealisation)
            callback(std::make_shared<const UnkeyedRealisation>(maybeRealisation.value()));
        else
            callback(nullptr);

    } catch (...) {
        callback.rethrow();
    }
}

void LocalStore::addBuildLog(const StorePath & drvPath, std::string_view log)
{
    assert(drvPath.isDerivation());

    auto baseName = drvPath.to_string();

    auto logPath =
        config->logDir.get() / drvsLogDir / baseName.substr(0, 2) / (std::string(baseName.substr(2)) + ".bz2");

    if (pathExists(logPath))
        return;

    createDirs(logPath.parent_path());

    auto tmpFile = logPath;
    tmpFile += ".tmp." + std::to_string(getpid());

    writeFile(tmpFile, compress(CompressionAlgo::bzip2, log));

    std::filesystem::rename(tmpFile, logPath);
}

std::optional<std::string> LocalStore::getVersion()
{
    return nixVersion;
}

static RegisterStoreImplementation<LocalStore::Config> regLocalStore;

} // namespace nix
