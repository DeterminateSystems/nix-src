#include <nlohmann/json.hpp>
#include <functional>
#include <iomanip>
#include <ctime>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "nix/fetchers/fetch-settings.hh"
#include "nix/flake/flake.hh"
#include "flake-impl.hh"
#include "nix/flake/settings.hh"
#include "nix/util/sync.hh"
#include "nix/expr/eval.hh"
#include "nix/store/store-api.hh"
#include "nix/fetchers/attrs.hh"
#include "nix/fetchers/fetchers.hh"
#include "nix/fetchers/input-cache.hh"
#include "nix/flake/flakeref.hh"
#include "nix/util/ansicolor.hh"
#include "nix/util/canon-path.hh"
#include "nix/util/configuration.hh"
#include "nix/util/error.hh"
#include "nix/util/experimental-features.hh"
#include "nix/util/finally.hh"
#include "nix/util/fmt.hh"
#include "nix/util/logging.hh"
#include "nix/util/types.hh"
#include "nix/util/util.hh"

namespace nix::flake {

static FlakeRef getFlakeRef(const fetchers::Settings & fetchSettings, const nlohmann::json & json, const char * attr)
{
    auto i = json.find(attr);
    if (i == json.end())
        throw Error("attribute '%s' missing in lock file", attr);
    return FlakeRef::fromAttrs(fetchers::jsonToAttrs(*i));
}

/**
 * The sparse lock file format (version 8). Unlike the graph-based
 * versions 5-7, it only stores the immediate inputs of the flake,
 * plus any overrides of transitive inputs; the rest of the dependency
 * graph is resolved at evaluation time from the inputs' own lock
 * files.
 */
struct LockFileV8
{
    struct Lock
    {
        FlakeRef originalRef, lockedRef;

        /**
         * The locks for the transitive inputs of this input. Only
         * present if the input does not have a lock file of its
         * own. The keys are relative to this input.
         */
        std::unique_ptr<LockFileV8> locks;

        /**
         * The source path of this input, if it has been fetched.
         */
        mutable Sync<std::optional<SourcePath>> sourcePath;

        Lock(FlakeRef originalRef, FlakeRef lockedRef)
            : originalRef(std::move(originalRef))
            , lockedRef(std::move(lockedRef))
        {
        }

        Lock(const fetchers::Settings & fetchSettings, const nlohmann::json & json)
            : originalRef(getFlakeRef(fetchSettings, json, "original"))
            , lockedRef(getFlakeRef(fetchSettings, json, "locked"))
        {
            if (!lockedRef.input.isLocked(fetchSettings)) {
                if (lockedRef.input.getNarHash())
                    warn(
                        "Lock file entry '%s' is unlocked (e.g. lacks a Git revision) but is checked by NAR hash. "
                        "This is not reproducible and will break after garbage collection or when shared.",
                        lockedRef.to_string());
                else
                    throw Error(
                        "Lock file contains unlocked input '%s'. Use '--allow-dirty-locks' to accept this lock file.",
                        fetchers::attrsToJSON(lockedRef.input.toAttrs()));
            }

            // For backward compatibility, lock file entries are implicitly final.
            assert(!lockedRef.input.attrs.contains("__final"));
            lockedRef.input.attrs.insert_or_assign("__final", Explicit<bool>(true));

            if (auto locks = json.find("locks"); locks != json.end())
                this->locks = std::make_unique<LockFileV8>(fetchSettings, *locks);
        }

        /**
         * Return a deep copy of this lock, without the `sourcePath`
         * cache. (An explicit method since `Sync` is not copyable.)
         */
        Lock clone() const
        {
            Lock lock(originalRef, lockedRef);
            if (locks)
                lock.locks = std::make_unique<LockFileV8>(locks->clone());
            return lock;
        }

        nlohmann::json toJSON() const
        {
            nlohmann::json n;
            n["original"] = fetchers::attrsToJSON(originalRef.toAttrs());
            n["locked"] = fetchers::attrsToJSON(lockedRef.toAttrs());
            assert(lockedRef.input.isFinal());
            if (locks)
                n["locks"] = locks->toLocksJSON();
            return n;
        }
    };

    /**
     * The locks, keyed by slash-separated input attribute paths. A
     * single-element key denotes an immediate input of the flake;
     * longer keys denote overrides of transitive inputs.
     */
    std::map<NonEmptyInputAttrPath, Lock> locks;

    LockFileV8() = default;

    /**
     * Construct from a `locks` attribute of a lock file.
     */
    LockFileV8(const fetchers::Settings & fetchSettings, const nlohmann::json & locksJson)
    {
        for (auto & i : locksJson.items()) {
            auto path = NonEmptyInputAttrPath::parse(i.key());
            if (!path)
                throw Error("lock file contains an empty input attribute path");
            locks.emplace(std::move(*path), Lock(fetchSettings, i.value()));
        }
    }

    /**
     * Construct from the JSON contents of a lock file.
     */
    LockFileV8(const fetchers::Settings & fetchSettings, const nlohmann::json & json, std::string_view path)
    {
        auto version = json.value("version", 0);
        if (version != 8)
            throw Error("lock file '%s' has unsupported version %d", path, version);

        if (auto locks = json.find("locks"); locks != json.end())
            *this = LockFileV8(fetchSettings, *locks);
    }

    LockFileV8 clone() const
    {
        LockFileV8 res;
        for (auto & [path, lock] : locks)
            res.locks.emplace(path, lock.clone());
        return res;
    }

    nlohmann::json toLocksJSON() const
    {
        auto res = nlohmann::json::object();
        for (auto & [path, lock] : locks)
            res[printInputAttrPath(path)] = lock.toJSON();
        return res;
    }

    nlohmann::json toJSON() const
    {
        nlohmann::json json;
        json["version"] = 8;
        json["locks"] = toLocksJSON();
        return json;
    }

    /**
     * Check whether this lock file has any unlocked or non-final
     * inputs. If so, return one.
     */
    std::optional<FlakeRef> isUnlocked(const fetchers::Settings & fetchSettings) const
    {
        /* Return whether the input is either locked, or, if
           `allow-dirty-locks` is enabled, it has a NAR hash. In the
           latter case, we can verify the input but we may not be able to
           fetch it from anywhere. */
        auto isConsideredLocked = [&](const fetchers::Input & input) {
            return input.isLocked(fetchSettings) || (fetchSettings.allowDirtyLocks && input.getNarHash());
        };

        for (auto & [path, lock] : locks) {
            if (!isConsideredLocked(lock.lockedRef.input) || !lock.lockedRef.input.isFinal())
                return lock.lockedRef;
            if (lock.locks)
                if (auto ref = lock.locks->isUnlocked(fetchSettings))
                    return ref;
        }

        return std::nullopt;
    }

    /**
     * Flatten this lock file into a map from absolute input attribute
     * paths to lock entries. Entries in the nested `locks` of an
     * entry appear under the path of that entry. If a top-level
     * (override) entry denotes the same path as a nested entry, the
     * former takes precedence, matching the precedence of overrides
     * at evaluation time.
     */
    void
    getAllLockEntries(std::map<InputAttrPath, LockedFlake::LockEntry> & res, const InputAttrPath & prefix = {}) const
    {
        for (auto & [path, lock] : locks) {
            InputAttrPath absPath(prefix);
            absPath.insert(absPath.end(), path.get().begin(), path.get().end());
            if (lock.locks)
                lock.locks->getAllLockEntries(res, absPath);
            /* Note: this takes precedence over any nested entry for
               the same path, since the entry for the containing input
               sorts before the override path and thus has been
               recursed into already. */
            res.insert_or_assign(std::move(absPath), lock.lockedRef);
        }
    }

    /**
     * Return the lock for the exact input attribute path `path`, if
     * any.
     */
    const Lock * findLock(const InputAttrPath & path) const
    {
        if (auto p = NonEmptyInputAttrPath::make(path)) {
            auto i = locks.find(*p);
            if (i != locks.end())
                return &i->second;
        }
        return nullptr;
    }
};

/**
 * Return whether any of `inputs` (including overrides of their
 * inputs) would get an entry in a version 8 lock file, i.e. is
 * neither a 'follows' nor a relative path input. If not, a missing
 * lock file is equivalent to an empty one.
 */
static bool requiresLocks(const FlakeInputs & inputs)
{
    for (auto & [id, input] : inputs) {
        if (!input.follows && !(input.ref && input.ref->input.isRelative()))
            return true;
        if (requiresLocks(input.overrides))
            return true;
    }
    return false;
}

/**
 * Read and parse the lock file of `flake` (which may use any lock
 * file version). The lock file must exist.
 */
static std::unique_ptr<LockedFlake> readLockFile(EvalState & state, Flake flake)
{
    auto lockFilePath = flake.lockFilePath();

    nlohmann::json json;

    try {
        json = nlohmann::json::parse(lockFilePath.readFile());
    } catch (const nlohmann::json::parse_error & e) {
        throw Error("Could not parse '%s': %s", lockFilePath, e.what());
    }

    return parseLockFile(state.fetchSettings, std::move(flake), json, fmt("%s", lockFilePath));
}

struct LockedFlakeV8 : LockedFlake
{
    /**
     * The lock file in the sparse format (version 8).
     */
    LockFileV8 lockFile;

    LockedFlakeV8(Flake && flake, LockFileV8 && lockFile)
        : LockedFlake(std::move(flake))
        , lockFile(std::move(lockFile))
    {
    }

    /**
     * Construct from the JSON contents of a lock file (which must be
     * null if the lock file doesn't exist).
     */
    LockedFlakeV8(
        const fetchers::Settings & fetchSettings, Flake flake, const nlohmann::json & json, std::string_view path)
        : LockedFlake(std::move(flake))
        , lockFile(json.is_null() ? LockFileV8() : LockFileV8(fetchSettings, json, path))
    {
    }

    /**
     * Cache of the child `LockedFlake`s to which we delegate the
     * resolution of transitive inputs, keyed by the input attribute
     * path of their lock file entry (or of a relative path input).
     */
    mutable Sync<std::map<InputAttrPath, std::shared_ptr<const LockedFlake>>> children;

    /**
     * Look up the `FlakeInput` declared by this flake's `flake.nix`
     * for `path`: for a single-element path, the input declaration;
     * for longer paths, an override
     * (e.g. `inputs.foo.inputs.bar.url = ...`).
     */
    const FlakeInput * lookupDeclaration(const InputAttrPath & path) const
    {
        const FlakeInputs * inputs = &flake.inputs;
        const FlakeInput * input = nullptr;
        for (auto & elem : path) {
            input = get(*inputs, elem);
            if (!input)
                return nullptr;
            inputs = &input->overrides;
        }
        return input;
    }

    /**
     * Return the input attribute path of the entry that governs the
     * resolution below `path`: the longest prefix of `path` (a proper
     * prefix if `proper` is set) that has a lock file entry, or the
     * first element of `path` if it denotes a relative path input
     * (which is not stored in the lock file). Throws an error if a
     * prefix of `path` denotes an input that this flake declares as a
     * "follows", since `path` is then not fully resolved (see
     * `LockedFlake::resolveFollows()`); note that unlike version 7,
     * which stores "follows" in the lock file, we have to check the
     * `flake.nix` declarations for this.
     */
    std::optional<InputAttrPath> findGoverningKey(const InputAttrPath & path, bool proper) const
    {
        std::optional<InputAttrPath> res;

        InputAttrPath prefix;
        for (auto & elem : path) {
            prefix.push_back(elem);
            if (auto decl = lookupDeclaration(prefix); decl && decl->follows)
                throw Error(
                    "input attribute path '%s' contains unresolved 'follows' input '%s'",
                    printInputAttrPath(path),
                    printInputAttrPath(prefix));
            if ((!proper || prefix.size() < path.size()) && lockFile.findLock(prefix))
                res = prefix;
        }

        if (res)
            return res;

        auto decl = get(flake.inputs, path.front());
        if (decl && decl->ref && decl->ref->input.isRelative())
            return InputAttrPath{path.front()};

        return std::nullopt;
    }

    /**
     * Return the child `LockedFlake` that governs the resolution of
     * the transitive inputs of the input denoted by `key` (the path
     * of an entry in our lock file, or of a relative path input).
     */
    std::shared_ptr<const LockedFlake> getChild(EvalState & state, const InputAttrPath & key) const
    {
        {
            auto children_(children.lock());
            if (auto i = get(*children_, key))
                return *i;
        }

        /* Note: we construct the child without holding the `children`
           lock, so concurrent calls don't get serialized. Racing
           constructions of the same child are harmless since they
           produce equivalent children. */
        std::shared_ptr<const LockedFlake> child;

        if (auto lock = lockFile.findLock(key)) {
            auto inputFlake = getFlake(state, lock->lockedRef, fetchers::UseRegistries::No, {}, false);

            {
                auto sourcePath(lock->sourcePath.lock());
                if (!*sourcePath)
                    *sourcePath = inputFlake.path.parent();
            }

            if (lock->locks)
                /* The input doesn't have a lock file of its own; its
                   transitive inputs are locked in the nested `locks`
                   of its entry. */
                child = std::make_shared<LockedFlakeV8>(std::move(inputFlake), lock->locks->clone());
            else if (inputFlake.lockFilePath().pathExists())
                child = readLockFile(state, std::move(inputFlake));
            else
                throw Error(
                    "flake input '%s' does not have a lock file, and its transitive inputs are not locked in the lock file of flake '%s'",
                    printInputAttrPath(key),
                    flake.lockedRef);
        } else {
            /* A relative path input (e.g. 'path:./foo'), resolved
               against our own source tree. It is required to have a
               lock file of its own, unless its flake.nix declares no
               inputs that need locking. */
            auto decl = lookupDeclaration(key);
            assert(decl && decl->ref);
            auto relativePath = decl->ref->input.isRelative();
            assert(relativePath);
            SourcePath resolvedPath{
                flake.path.accessor, CanonPath(relativePath->string(), flake.path.path.parent().value())};
            auto inputFlake = readFlake(state, *decl->ref, *decl->ref, *decl->ref, resolvedPath, {});
            if (inputFlake.lockFilePath().pathExists())
                child = readLockFile(state, std::move(inputFlake));
            else if (!requiresLocks(inputFlake.inputs)) {
                auto lockFilePath = fmt("%s", inputFlake.lockFilePath());
                child = parseLockFile(state.fetchSettings, std::move(inputFlake), nullptr, lockFilePath, 8);
            } else
                throw Error(
                    "relative path input '%s' does not have a lock file; run 'nix flake lock %s' to create it",
                    printInputAttrPath(key),
                    inputFlake.path.parent());
        }

        auto children_(children.lock());
        return children_->emplace(key, std::move(child)).first->second;
    }

    std::map<FlakeId, std::optional<InputAttrPath>>
    getInputTargets(EvalState & state, const InputAttrPath & prefix) const override
    {
        std::map<FlakeId, std::optional<InputAttrPath>> res;

        if (prefix.empty()) {
            for (auto & [name, input] : flake.inputs)
                res.emplace(name, input.follows);
            return res;
        }

        /* Delegate to the child that governs `prefix`. */
        auto key = findGoverningKey(prefix, false);
        if (!key)
            throw Error("flake input '%s' does not exist", printInputAttrPath(prefix));

        auto child = getChild(state, *key);
        InputAttrPath rest(prefix.begin() + key->size(), prefix.end());

        for (auto & [name, target] : child->getInputTargets(state, rest)) {
            if (target) {
                /* Translate the target from child-relative to our
                   root. */
                InputAttrPath absTarget(*key);
                absTarget.insert(absTarget.end(), target->begin(), target->end());
                res.emplace(name, std::move(absTarget));
            } else
                res.emplace(name, std::nullopt);
        }

        /* Apply the 'follows' overrides declared by this flake for
           the inputs of `prefix`; they take precedence over whatever
           the child declares. */
        for (auto & [name, target] : res) {
            InputAttrPath path(prefix);
            path.push_back(name);
            auto decl = lookupDeclaration(path);
            if (decl && decl->follows)
                target = *decl->follows;
        }

        return res;
    }

    std::optional<InputInfo> findInput(EvalState & state, const InputAttrPath & path) const override
    {
        if (path.empty())
            return std::nullopt;

        auto lock = lockFile.findLock(path);

        if (path.size() == 1) {
            auto decl = get(flake.inputs, path.front());

            if (decl && decl->follows)
                throw Error(
                    "input attribute path '%s' contains unresolved 'follows' input '%s'",
                    printInputAttrPath(path),
                    printInputAttrPath(path));

            if (!decl) {
                if (!lock)
                    return std::nullopt;
                /* A lock file entry without a corresponding
                   declaration in flake.nix. */
                return InputInfo{.lockedRef = lock->lockedRef};
            }

            if (decl->ref && decl->ref->input.isRelative())
                /* Relative path inputs are not stored in the lock
                   file. */
                return InputInfo{
                    .lockedRef = *decl->ref,
                    .isFlake = decl->isFlake,
                    .buildTime = decl->buildTime,
                    .parentInputAttrPath = InputAttrPath{}};

            if (!lock)
                throw Error(
                    "lock file of flake '%s' does not contain an entry for input '%s'", flake.lockedRef, path.front());

            return InputInfo{.lockedRef = lock->lockedRef, .isFlake = decl->isFlake, .buildTime = decl->buildTime};
        }

        /* Delegate to the child that governs this path. */
        auto key = findGoverningKey(path, true);
        if (!key) {
            if (!lock)
                return std::nullopt;
            /* An override entry below an input that we know nothing
               about. */
            return InputInfo{.lockedRef = lock->lockedRef};
        }

        auto child = getChild(state, *key);
        InputAttrPath rest(path.begin() + key->size(), path.end());

        if (lock) {
            /* An override entry in our lock file takes precedence
               over the child's resolution; we only consult the child
               for the input's metadata (such as whether it's a
               flake). */
            std::optional<InputInfo> childInfo;
            try {
                childInfo = child->findInput(state, rest);
            } catch (Error &) {
            }
            return InputInfo{
                .lockedRef = lock->lockedRef,
                .isFlake = !childInfo || childInfo->isFlake,
                .buildTime = childInfo && childInfo->buildTime,
            };
        }

        auto info = child->findInput(state, rest);

        if (info && info->parentInputAttrPath) {
            /* Translate the parent path from child-relative to our
               root. */
            InputAttrPath parent(*key);
            parent.insert(parent.end(), info->parentInputAttrPath->begin(), info->parentInputAttrPath->end());
            info->parentInputAttrPath = std::move(parent);
        }

        return info;
    }

    SourcePath getSourcePath(EvalState & state, const InputAttrPath & inputAttrPath) const override
    {
        if (inputAttrPath.empty())
            /* The root flake. */
            return flake.path.parent();

        if (auto lock = lockFile.findLock(inputAttrPath)) {
            {
                auto sourcePath(lock->sourcePath.lock());
                if (*sourcePath)
                    return **sourcePath;
            }

            /* Note: we fetch without holding the `sourcePath` lock,
               so concurrent calls don't get serialized. Racing
               fetches of the same input are harmless since they
               produce the same path. */
            /* Note: `lockedRef` is a copy since `mountInput()` may
               modify the input (e.g. adding a `narHash`
               attribute). */
            auto lockedRef = lock->lockedRef;
            auto accessor =
                state.inputCache
                    ->getAccessor(state.fetchSettings, *state.store, lockedRef.input, fetchers::UseRegistries::No)
                    .accessor;
            auto res = state.storePath(state.mountInput(lockedRef.input, lock->lockedRef.input, accessor, true, true))
                       / CanonPath(lockedRef.subdir);

            *lock->sourcePath.lock() = res;

            return res;
        }

        if (inputAttrPath.size() == 1) {
            auto decl = get(flake.inputs, inputAttrPath.front());
            if (decl && decl->follows)
                throw Error(
                    "input attribute path '%s' contains unresolved 'follows' input '%s'",
                    printInputAttrPath(inputAttrPath),
                    printInputAttrPath(inputAttrPath));
            if (decl && decl->ref && decl->ref->input.isRelative()) {
                /* Resolve relative path inputs against our own source
                   tree. */
                auto parentPath = flake.path.parent();
                return SourcePath{
                           parentPath.accessor, CanonPath(decl->ref->input.isRelative()->string(), parentPath.path)}
                       / CanonPath(decl->ref->subdir);
            }
            throw Error("flake input '%s' does not exist", printInputAttrPath(inputAttrPath));
        }

        auto key = findGoverningKey(inputAttrPath, true);
        if (!key)
            throw Error("flake input '%s' does not exist", printInputAttrPath(inputAttrPath));

        InputAttrPath rest(inputAttrPath.begin() + key->size(), inputAttrPath.end());
        return getChild(state, *key)->getSourcePath(state, rest);
    }

    std::optional<FlakeRef> isUnlocked(const fetchers::Settings & fetchSettings) const override
    {
        return lockFile.isUnlocked(fetchSettings);
    }

    unsigned int version() const override
    {
        return 8;
    }

    std::map<InputAttrPath, LockEntry> getAllLockEntries(EvalState & state, bool fetchTransitive) const override
    {
        if (fetchTransitive)
            return LockedFlake::getAllLockEntries(state, fetchTransitive);

        /* Only the locks recorded in this lock file, which doesn't
           require fetching any inputs. */
        std::map<InputAttrPath, LockEntry> res;
        lockFile.getAllLockEntries(res);
        return res;
    }

    nlohmann::json toJSON() const override
    {
        return lockFile.toJSON();
    }
};

std::unique_ptr<LockedFlake> parseLockFileV8(
    const fetchers::Settings & fetchSettings, Flake flake, const nlohmann::json & json, std::string_view path)
{
    experimentalFeatureSettings.require(Xp::LockFileV8);

    return std::make_unique<LockedFlakeV8>(fetchSettings, std::move(flake), json, path);
}

LockFlakeResult lockFlakeV8(
    const Settings & settings,
    EvalState & state,
    const LockFlags & lockFlags,
    Flake flake,
    const LockedFlake & _oldLockFile)
{
    experimentalFeatureSettings.require(Xp::LockFileV8);

    /* The old lock file to reuse entries from. Null if the old lock
       file is not a version 8 lock file (e.g. when migrating from
       version 7), or if we're relocking from scratch. Note that
       updating all inputs (`inputUpdates` = nullopt) ignores the old
       lock file, but lock file entries can then still be *copied*
       from dependencies' own lock files. */
    const LockFileV8 * oldLockFile = nullptr;
    if (auto old = dynamic_cast<const LockedFlakeV8 *>(&_oldLockFile);
        old && !lockFlags.recreateLockFile && lockFlags.inputUpdates)
        oldLockFile = &old->lockFile;

    auto useRegistries = lockFlags.useRegistries.value_or(settings.useRegistries);
    auto useRegistriesInputs = useRegistries ? fetchers::UseRegistries::Limited : fetchers::UseRegistries::No;

    std::set<NonEmptyInputAttrPath> overridesUsed;
    std::set<InputAttrPath> updatesUsed;
    std::set<NonEmptyInputAttrPath> explicitCliOverrides;

    /* The refs declared in flake.nix for the inputs overridden on the
       command line. These are recorded as the `original` of the
       resulting lock file entries, so that the overrides aren't nuked
       by the next lock file update. That is, overrides are sticky,
       like in version 7. */
    std::map<NonEmptyInputAttrPath, FlakeRef> cliOverrideOriginals;

    /* Apply command line overrides as if they were overrides declared
       by the top-level flake (`inputs.foo.inputs.bar.url = ...`),
       creating intermediate override entries as needed. They
       overwrite any conflicting override in `flake.nix` ("outermost
       override wins"). Note: overrides of inputs that don't exist at
       the top level, or whose path passes through a 'follows' input,
       are left unapplied so the caller can warn about them. */
    for (auto & [path, ref] : lockFlags.inputOverrides) {
        auto input = get(flake.inputs, path.get().front());
        for (auto & elem : std::views::drop(path.get(), 1)) {
            if (input && input->follows)
                input = nullptr;
            if (!input)
                break;
            input = &input->overrides[elem];
        }
        if (!input)
            continue;
        if (input->ref && !input->ref->input.isRelative())
            cliOverrideOriginals.emplace(path, *input->ref);
        else if (path.get().size() == 1 && !input->ref && !input->follows)
            /* A top-level input declared without a flake reference
               (e.g. `inputs.foo = { }`) implicitly refers to the
               indirect flake reference `foo`, as in `createLock`. */
            cliOverrideOriginals.emplace(
                path,
                FlakeRef::fromAttrs({
                    {"type", "indirect"},
                    {"id", std::string(path.inputName())},
                }));
        else if (lockFlags.writeLockFile)
            /* The lock file entry for this override would be removed
               again by the next lock file update, since it has no
               corresponding entry in flake.nix to be reused for. */
            throw UsageError(
                "'--override-input %s %s' would create a lock file entry that would be removed by the next lock file update, "
                "since there is no corresponding input with a non-relative flake reference in flake.nix; "
                "use '--no-write-lock-file' to apply the override without updating the lock file",
                printInputAttrPath(path),
                ref);
        input->ref = ref;
        input->follows = std::nullopt;
        overridesUsed.insert(path);
        explicitCliOverrides.insert(path);
    }

    LockFileV8 newLockFile;

    std::vector<FlakeRef> parents;

    std::function<void(
        const FlakeInputs & flakeInputs,
        LockFileV8 & output,
        const InputAttrPath & absPrefix,
        const LockFileV8 * oldLocks,
        const SourcePath & sourcePath)>
        computeLocks;

    computeLocks = [&](
                       /* The declared inputs of the flake being
                          locked (from its flake.nix). */
                       const FlakeInputs & flakeInputs,
                       /* The lock file being computed for this
                          flake. */
                       LockFileV8 & output,
                       /* The absolute input attribute path of this
                          flake (empty for the top-level flake). */
                       const InputAttrPath & absPrefix,
                       /* The old locks, if any, from which locks can
                          be copied. */
                       const LockFileV8 * oldLocks,
                       /* The path of this flake's `flake.nix`. */
                       const SourcePath & sourcePath) {
        debug("computing lock file entries for '%s'", printInputAttrPath(absPrefix));

        /* Compute the lock for a single input or override declared by
           this flake. `relPath` is relative to this flake. Returns
           std::nullopt for inputs that are not stored in the lock
           file ('follows' and relative path inputs). */
        auto createLock = [&](const NonEmptyInputAttrPath & relPath,
                              const FlakeInput & input) -> std::optional<LockFileV8::Lock> {
            InputAttrPath absPath(absPrefix);
            absPath.insert(absPath.end(), relPath.get().begin(), relPath.get().end());
            auto nonEmptyAbsPath = *NonEmptyInputAttrPath::make(absPath);
            auto absPathS = printInputAttrPath(absPath);
            debug("computing input '%s'", absPathS);

            try {
                updatesUsed.insert(absPath);

                if (input.follows) {
                    /* 'follows' inputs are not stored in the lock
                       file; they are resolved at evaluation time from
                       the flake.nix files. */
                    if (!input.overrides.empty())
                        throw Error(
                            "input '%s' has both 'follows' and overrides for its inputs, which is not supported by lock file version 8",
                            absPathS);
                    return std::nullopt;
                }

                auto ref = input.ref.value_or(
                    FlakeRef::fromAttrs({
                        {"type", "indirect"},
                        {"id", std::string(relPath.inputName())},
                    }));

                if (auto relativePath = ref.input.isRelative()) {
                    /* Relative path inputs (e.g. 'path:./foo') are
                       not stored in the lock file, since they change
                       along with the flake that declares them. If
                       they're flakes, they must have a lock file of
                       their own, which is used at evaluation time,
                       unless their flake.nix declares no inputs that
                       need locking. */
                    SourcePath resolvedRoot{
                        sourcePath.accessor, CanonPath(relativePath->string(), sourcePath.path.parent().value())};
                    auto resolved = resolvedRoot / CanonPath(ref.subdir);
                    if (input.isFlake && !(resolved / "flake.lock").pathExists()
                        && requiresLocks(readFlake(state, ref, ref, ref, resolvedRoot, {}).inputs))
                        throw Error(
                            "relative path input '%s' does not have a lock file; run 'nix flake lock %s' to create it",
                            absPathS,
                            resolved);
                    return std::nullopt;
                }

                auto explicitUpdate = lockFlags.inputUpdates && lockFlags.inputUpdates->count(nonEmptyAbsPath);
                auto explicitCliOverride = explicitCliOverrides.contains(nonEmptyAbsPath);

                auto oldLock = oldLocks ? get(oldLocks->locks, relPath) : nullptr;

                if (oldLock && !explicitUpdate && !explicitCliOverride
                    && oldLock->originalRef.canonicalize() == ref.canonicalize()) {
                    /* Copy the input from the old lock file since its
                       flakeref didn't change. */

                    /* Check whether an explicit update of an input
                     *below* this one is requested. */
                    bool mustRefetch = false;
                    if (lockFlags.inputUpdates) {
                        auto lb = lockFlags.inputUpdates->lower_bound(nonEmptyAbsPath);
                        mustRefetch = lb != lockFlags.inputUpdates->end() && lb->get().size() > absPath.size()
                                      && std::equal(absPath.begin(), absPath.end(), lb->get().begin());
                    }

                    /* If so, and this input's transitive inputs are
                       locked here (because it has no lock file of its
                       own), refetch it and recompute its nested
                       `locks`. Otherwise the update path doesn't
                       match anything we can update, and the caller
                       will warn about it. */
                    if (!mustRefetch || !oldLock->locks) {
                        debug("keeping existing input '%s'", absPathS);
                        return oldLock->clone();
                    }

                    auto inputFlake = getFlake(state, oldLock->lockedRef, useRegistriesInputs, absPath, true);

                    LockFileV8::Lock lock(oldLock->originalRef, oldLock->lockedRef);
                    *lock.sourcePath.lock() = inputFlake.path.parent();
                    lock.locks = std::make_unique<LockFileV8>();
                    computeLocks(inputFlake.inputs, *lock.locks, absPath, oldLock->locks.get(), inputFlake.path);
                    return lock;
                }

                /* We need to create a new lock file entry. So fetch
                   this input. */
                debug("creating new input '%s'", absPathS);

                if (!lockFlags.allowUnlocked && !ref.input.isLocked(state.fetchSettings))
                    throw Error("cannot update unlocked flake input '%s' in pure mode", absPathS);

                /* In case of a command line override, record the ref
                   declared in flake.nix (if any) as the `original`,
                   rather than the override, so that the override
                   isn't nuked the next time we update the lock
                   file. */
                auto originalRef = ref;
                if (explicitCliOverride)
                    if (auto declaredRef = get(cliOverrideOriginals, nonEmptyAbsPath))
                        originalRef = *declaredRef;

                auto useRegistriesInput = explicitCliOverride ? fetchers::UseRegistries::All : useRegistriesInputs;

                if (input.isFlake) {
                    auto inputFlake = getFlake(state, ref, useRegistriesInput, absPath, true);

                    warnRegistry(absPath, ref, inputFlake.resolvedRef, flake.path);

                    LockFileV8::Lock lock(originalRef, inputFlake.lockedRef);
                    *lock.sourcePath.lock() = inputFlake.path.parent();

                    /* If the input doesn't have a lock file of its
                       own, lock its transitive inputs here, in the
                       `locks` attribute of this entry. */
                    if (!inputFlake.lockFilePath().pathExists()) {
                        /* Guard against circular flake imports. */
                        for (auto & parent : parents)
                            if (parent == ref)
                                throw Error("found circular import of flake '%s'", parent);
                        parents.push_back(ref);
                        Finally cleanup([&]() { parents.pop_back(); });

                        lock.locks = std::make_unique<LockFileV8>();
                        computeLocks(
                            inputFlake.inputs,
                            *lock.locks,
                            absPath,
                            oldLock && oldLock->locks ? oldLock->locks.get() : nullptr,
                            inputFlake.path);
                    }

                    return lock;
                } else {
                    auto cachedInput =
                        state.inputCache->getAccessor(state.fetchSettings, *state.store, ref.input, useRegistriesInput);

                    auto resolvedRef = FlakeRef(std::move(cachedInput.resolvedInput), ref.subdir);
                    auto lockedRef = FlakeRef(std::move(cachedInput.lockedInput), ref.subdir);

                    warnRegistry(absPath, ref, resolvedRef, flake.path);

                    /* Note: `mountInput()` adds a NAR hash to
                       `lockedRef.input` if it doesn't have one. */
                    auto storePath =
                        state.storePath(state.mountInput(lockedRef.input, ref.input, cachedInput.accessor, true, true));

                    LockFileV8::Lock lock(originalRef, lockedRef);
                    *lock.sourcePath.lock() = storePath;
                    return lock;
                }

            } catch (Error & e) {
                e.addTrace({}, "while updating the flake input '%s'", absPathS);
                throw;
            }
        };

        for (auto & [id, input] : flakeInputs) {
            auto relPath = NonEmptyInputAttrPath::append({}, id);

            if (auto lock = createLock(relPath, input))
                output.locks.emplace(relPath, std::move(*lock));

            /* Store the overrides declared by this flake for the
               transitive inputs of this input
               (e.g. `inputs.foo.inputs.bar.url = ...`), keyed by
               their path relative to this flake. */
            [&](this const auto & recurse, const NonEmptyInputAttrPath & prefix, const FlakeInput & input) -> void {
                for (auto & [id2, override] : input.overrides) {
                    auto relPath2 = NonEmptyInputAttrPath::append(prefix, id2);
                    if (override.follows) {
                        /* 'follows' overrides are not stored; they
                           are resolved at evaluation time from the
                           flake.nix files. */
                        if (!override.overrides.empty())
                            throw Error(
                                "input '%s' has both 'follows' and overrides for its inputs, which is not supported by lock file version 8",
                                printInputAttrPath(relPath2));
                        continue;
                    }
                    if (override.ref)
                        if (auto lock = createLock(relPath2, override))
                            output.locks.emplace(relPath2, std::move(*lock));
                    recurse(relPath2, override);
                }
            }(relPath, input);
        }
    };

    computeLocks(flake.inputs, newLockFile, {}, oldLockFile, flake.path);

    return {
        .lockedFlake = std::make_unique<LockedFlakeV8>(std::move(flake), std::move(newLockFile)),
        .overridesUsed = std::move(overridesUsed),
        .updatesUsed = std::move(updatesUsed),
    };
}

} // namespace nix::flake
