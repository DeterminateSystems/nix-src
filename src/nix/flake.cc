#include "nix/cmd/command.hh"
#include "nix/fetchers/git-utils.hh"
#include "nix/cmd/common-eval-args.hh"
#include "nix/main/common-args.hh"
#include "nix/main/shared.hh"
#include "nix/expr/eval.hh"
#include "nix/expr/eval-inline.hh"
#include "nix/expr/eval-settings.hh"
#include "nix/expr/get-drvs.hh"
#include "nix/store/derived-path.hh"
#include "nix/util/os-string.hh"
#include "nix/util/signals.hh"
#include "nix/store/store-open.hh"
#include "nix/store/derivations.hh"
#include "nix/store/outputs-spec.hh"
#include "nix/expr/attr-path.hh"
#include "nix/fetchers/fetch-settings.hh"
#include "nix/fetchers/fetchers.hh"
#include "nix/fetchers/registry.hh"
#include "nix/expr/eval-cache.hh"
#include "nix/cmd/markdown.hh"
#include "nix/util/users.hh"
#include "nix/fetchers/fetch-to-store.hh"
#include "nix/store/local-fs-store.hh"
#include "nix/store/build.hh"
#include "nix/store/globals.hh"
#include "nix/expr/parallel-eval.hh"
#include "nix/util/exit.hh"
#include "nix/cmd/flake-schemas.hh"
#include "nix/store/names.hh"

#include <filesystem>
#include <nlohmann/json.hpp>
#include <iomanip>

#include "nix/util/strings-inline.hh"

// FIXME is this supposed to be private or not?
#include "flake-command.hh"

namespace nix {

struct CmdFlakeUpdate;

FlakeCommand::FlakeCommand()
{
    expectArgs(
        {.label = "flake-url",
         .optional = true,
         .handler = {&flakeUrl},
         .completer = {[&](AddCompletions & completions, size_t, std::string_view prefix) {
             completeFlakeRef(completions, getStore(), prefix);
         }}});
}

FlakeRef FlakeCommand::getFlakeRef()
{
    return parseFlakeRef(flakeUrl, std::filesystem::current_path().string()); // FIXME
}

std::unique_ptr<flake::LockedFlake> FlakeCommand::lockFlake()
{
    return flake::lockFlake(flakeSettings, *getEvalState(), getFlakeRef(), lockFlags);
}

std::vector<FlakeRef> FlakeCommand::getFlakeRefsForCompletion()
{
    return {// Like getFlakeRef but with expandTilde called first
            parseFlakeRef(expandTilde(flakeUrl), std::filesystem::current_path().string())};
}

struct CmdFlakeUpdate : FlakeCommand
{
public:

    std::string description() override
    {
        return "update flake lock file";
    }

    CmdFlakeUpdate()
    {
        expectedArgs.clear();
        addFlag({
            .longName = "flake",
            .description = "The flake to operate on. Default is the current directory.",
            .labels = {"flake-url"},
            .handler = {&flakeUrl},
            .completer = {[&](AddCompletions & completions, size_t, std::string_view prefix) {
                completeFlakeRef(completions, getStore(), prefix);
            }},
        });
        expectArgs({
            .label = "inputs",
            .optional = true,
            .handler = {[&](std::vector<std::string> inputsToUpdate) {
                for (const auto & inputToUpdate : inputsToUpdate) {
                    std::optional<flake::NonEmptyInputAttrPath> inputAttrPath;
                    try {
                        inputAttrPath = flake::NonEmptyInputAttrPath::parse(inputToUpdate);
                        if (!inputAttrPath)
                            throw UsageError(
                                "input path to be updated cannot be zero-length; it would refer to the flake itself, not an input");
                    } catch (Error & e) {
                        warn(
                            "Invalid flake input '%s'. To update a specific flake, use 'nix flake update --flake %s' instead.",
                            inputToUpdate,
                            inputToUpdate);
                        throw e;
                    }
                    if (lockFlags.inputUpdates->contains(*inputAttrPath))
                        warn(
                            "Input '%s' was specified multiple times. You may have done this by accident.",
                            printInputAttrPath(*inputAttrPath));
                    lockFlags.inputUpdates->insert(*inputAttrPath);
                }
            }},
            .completer = {[&](AddCompletions & completions, size_t, std::string_view prefix) {
                completeFlakeInputAttrPath(completions, getEvalState(), getFlakeRefsForCompletion(), prefix);
            }},
        });

        /* Remove flags that don't make sense. */
        removeFlag("no-update-lock-file");
        removeFlag("no-write-lock-file");
    }

    std::string doc() override
    {
        return
#include "flake-update.md"
            ;
    }

    void run(nix::ref<nix::Store> store) override
    {
        fetchSettings.tarballTtl = 0;

        /* If no specific inputs are given, update all inputs. */
        if (lockFlags.inputUpdates->empty())
            lockFlags.inputUpdates = std::nullopt;

        lockFlags.writeLockFile = true;
        lockFlags.applyNixConfig = true;
        lockFlags.requireLockable = false;

        lockFlake();
    }
};

struct CmdFlakeLock : FlakeCommand
{
    std::string description() override
    {
        return "create missing lock file entries";
    }

    CmdFlakeLock()
    {
        /* Remove flags that don't make sense. */
        removeFlag("no-write-lock-file");
    }

    std::string doc() override
    {
        return
#include "flake-lock.md"
            ;
    }

    void run(nix::ref<nix::Store> store) override
    {
        fetchSettings.tarballTtl = 0;

        lockFlags.writeLockFile = true;
        lockFlags.failOnUnlocked = true;
        lockFlags.applyNixConfig = true;
        lockFlags.requireLockable = false;

        lockFlake();
    }
};

struct CmdFlakeMetadata : FlakeCommand, MixJSON
{
    bool transitive = false;

    CmdFlakeMetadata()
    {
        addFlag({
            .longName = "transitive",
            .description = "Show all transitive inputs, fetching the lock files of inputs as needed. "
                           "By default, only the inputs recorded in the flake's own lock file are shown.",
            .handler = {&transitive, true},
        });
    }

    std::string description() override
    {
        return "show flake metadata";
    }

    std::string doc() override
    {
        return
#include "flake-metadata.md"
            ;
    }

    void run(nix::ref<nix::Store> store) override
    {
        lockFlags.requireLockable = false;
        auto lockedFlake = lockFlake();
        auto & flake = lockedFlake->flake;

        /* Hack to show the store path if available. */
        std::optional<StorePath> storePath;
        if (auto path = store->maybeToStorePath(flake.path.path))
            if (store->isValidPath(path->first))
                storePath = path->first;

        if (json) {
            nlohmann::json j;
            if (flake.description)
                j["description"] = *flake.description;
            j["originalUrl"] = flake.originalRef.to_string();
            j["original"] = fetchers::attrsToJSON(flake.originalRef.toAttrs());
            j["resolvedUrl"] = flake.resolvedRef.to_string();
            j["resolved"] = fetchers::attrsToJSON(flake.resolvedRef.toAttrs());
            j["url"] = flake.lockedRef.to_string(); // FIXME: rename to lockedUrl
            // "locked" is a misnomer - this is the result of the
            // attempt to lock.
            j["locked"] = fetchers::attrsToJSON(flake.lockedRef.toAttrs());
            if (auto rev = flake.lockedRef.input.getRev())
                j["revision"] = rev->to_string(HashFormat::Base16, false);
            if (auto dirtyRev = fetchers::maybeGetStrAttr(flake.lockedRef.toAttrs(), "dirtyRev"))
                j["dirtyRevision"] = *dirtyRev;
            if (auto revCount = flake.lockedRef.input.getRevCount())
                j["revCount"] = *revCount;
            if (auto lastModified = flake.lockedRef.input.getLastModified())
                j["lastModified"] = *lastModified;
            if (storePath)
                j["path"] = store->printStorePath(*storePath);
            j["locks"] = lockedFlake->toJSON();
            if (auto fingerprint = lockedFlake->getFingerprint(*store, fetchSettings))
                j["fingerprint"] = fingerprint->to_string(HashFormat::Base16, false);
            printJSON(j);
        } else {
            logger->coutStyled(ANSI_BOLD "Resolved URL:" ANSI_NORMAL "  %s", flake.resolvedRef.to_string());
            if (flake.lockedRef.input.isLocked(fetchSettings))
                logger->coutStyled(ANSI_BOLD "Locked URL:" ANSI_NORMAL "    %s", flake.lockedRef.to_string());
            if (flake.description)
                logger->coutStyled(ANSI_BOLD "Description:" ANSI_NORMAL "   %s", *flake.description);
            if (storePath)
                logger->coutStyled(ANSI_BOLD "Path:" ANSI_NORMAL "          %s", store->printStorePath(*storePath));
            if (auto rev = flake.lockedRef.input.getRev())
                logger->coutStyled(
                    ANSI_BOLD "Revision:" ANSI_NORMAL "      %s", rev->to_string(HashFormat::Base16, false));
            if (auto dirtyRev = fetchers::maybeGetStrAttr(flake.lockedRef.toAttrs(), "dirtyRev"))
                logger->coutStyled(ANSI_BOLD "Revision:" ANSI_NORMAL "      %s", *dirtyRev);
            if (auto revCount = flake.lockedRef.input.getRevCount())
                logger->coutStyled(ANSI_BOLD "Revisions:" ANSI_NORMAL "     %s", *revCount);
            if (auto lastModified = flake.lockedRef.input.getLastModified())
                logger->coutStyled(
                    ANSI_BOLD "Last modified:" ANSI_NORMAL " %s",
                    std::put_time(std::localtime(&*lastModified), "%F %T"));
            if (auto fingerprint = lockedFlake->getFingerprint(*store, fetchSettings))
                logger->coutStyled(
                    ANSI_BOLD "Fingerprint:" ANSI_NORMAL "   %s", fingerprint->to_string(HashFormat::Base16, false));

            /* Gather the inputs into a tree, since we need to know
               the children of a node before we can print it. */
            using InputEntry = std::variant<flake::LockedFlake::InputInfo, flake::InputAttrPath>;

            struct TreeNode
            {
                /* Absent for intermediate path elements that have no
                   entry of their own, e.g. `foo/bar` if the lock file
                   only has an override for `foo/bar/nixpkgs`. */
                std::optional<InputEntry> input;
                std::map<FlakeId, TreeNode> children;
            };

            TreeNode root;

            auto addNode = [&](const flake::InputAttrPath & inputAttrPath, InputEntry input, bool overwrite) {
                auto * node = &root;
                for (auto & elem : inputAttrPath)
                    node = &node->children[elem];
                if (overwrite || !node->input)
                    node->input = std::move(input);
            };

            auto & state = *getEvalState();

            /* The immediate inputs (which never requires fetching
               anything), or, with `--transitive`, all transitive
               inputs (which for version 8 lock files requires fetching
               the inputs to read their lock files). */
            lockedFlake->visit(state, [&](const flake::InputAttrPath & inputAttrPath, const auto & input) {
                if (inputAttrPath.empty())
                    return true;
                addNode(inputAttrPath, input, true);
                return transitive;
            });

            if (!transitive) {
                /* Everything else recorded in the flake's own lock
                   file: for version 7, that's all transitive inputs;
                   for version 8, overrides of transitive inputs and
                   the locks of inputs that don't have a lock file of
                   their own. */
                for (auto & [inputAttrPath, entry] : lockedFlake->getAllLockEntries(state, false))
                    addNode(
                        inputAttrPath,
                        std::visit(
                            overloaded{
                                [](const FlakeRef & lockedRef) -> InputEntry {
                                    return flake::LockedFlake::InputInfo{.lockedRef = lockedRef};
                                },
                                [](const flake::InputAttrPath & follows) -> InputEntry { return follows; },
                            },
                            entry),
                        false);

                /* The 'follows' overrides of transitive inputs
                   declared in flake.nix, which version 8 lock files
                   don't store. */
                [&](this const auto & recurse,
                    const flake::InputAttrPath & prefix,
                    const flake::FlakeInputs & inputs) -> void {
                    for (auto & [id, input] : inputs) {
                        auto inputAttrPath(prefix);
                        inputAttrPath.push_back(id);
                        if (input.follows)
                            addNode(inputAttrPath, *input.follows, false);
                        recurse(inputAttrPath, input.overrides);
                    }
                }({}, flake.inputs);
            }

            if (!root.children.empty())
                logger->coutStyled(
                    ANSI_BOLD "Inputs:" ANSI_NORMAL "%s",
                    transitive ? "" : ANSI_ITALIC " (use --transitive to show all locks)" ANSI_NORMAL);

            [&](this const auto & recurse, const TreeNode & node, const std::string & prefix) -> void {
                for (const auto & [last, child] : markLast(node.children)) {
                    std::string info;
                    if (child.second.input)
                        info = std::visit(
                            overloaded{
                                [](const flake::LockedFlake::InputInfo & inputInfo) {
                                    auto s = fmt(": %s", inputInfo.lockedRef.to_string(true));
                                    if (auto lastModified = inputInfo.lockedRef.input.getLastModified())
                                        s += fmt(" (%s)", std::put_time(std::gmtime(&*lastModified), "%F %T"));
                                    return s;
                                },
                                [](const flake::InputAttrPath & follows) {
                                    return fmt(" follows input '%s'", flake::printInputAttrPath(follows));
                                },
                            },
                            *child.second.input);

                    logger->coutStyled(
                        "%s" ANSI_BOLD "%s" ANSI_NORMAL "%s", prefix + (last ? treeLast : treeConn), child.first, info);

                    recurse(child.second, prefix + (last ? treeNull : treeLine));
                }
            }(root, "");
        }
    }
};

struct CmdFlakeInfo : CmdFlakeMetadata
{
    void run(nix::ref<nix::Store> store) override
    {
        warn("'nix flake info' is a deprecated alias for 'nix flake metadata'");
        CmdFlakeMetadata::run(store);
    }
};

/**
 * Log the exception `error`, after forcing cached evaluation errors.
 *
 * Note: this must not be called from inside a catch handler.
 * `CachedEvalError::force()` evaluates the original attribute, which
 * may have to wait on a thunk owned by another fiber, and a fiber
 * must not suspend while an exception is being handled.
 */
static void logEvalError(std::exception_ptr error)
{
    std::optional<eval_cache::CachedEvalError> cached;
    try {
        std::rethrow_exception(error);
    } catch (eval_cache::CachedEvalError & e) {
        cached.emplace(e);
    } catch (Error & e) {
        logError(e.info());
        return;
    }

    assert(!std::current_exception());

    try {
        cached->force();
    } catch (Error & e) {
        logError(e.info());
    }
}

struct CmdFlakeCheck : FlakeCommand, MixPrintOutPaths, MixOutLinkBase, MixFlakeSchemas
{
    bool build = true;
    bool buildAll = false;
    bool checkAllSystems = false;

    CmdFlakeCheck()
        : MixOutLinkBase(std::nullopt)
    {
        addFlag({
            .longName = "no-build",
            .description = "Do not build checks.",
            .handler = {&build, false},
        });
        addFlag({
            .longName = "build-all",
            .description = "Build all derivations, not just checks.",
            .handler = {&buildAll, true},
        });
        addFlag({
            .longName = "all-systems",
            .description = "Check the outputs for all systems.",
            .handler = {&checkAllSystems, true},
        });
        addFlag({
            .longName = "out-link",
            .shortName = 'o',
            .description =
                "Use *path* as prefix for the symlinks to the check results. By default, no out links are created.",
            .labels = {"path"},
            .handler = {&outLink},
            .completer = completePath,
        });
    }

    std::string description() override
    {
        return "check whether the flake evaluates and run its tests";
    }

    std::string doc() override
    {
        return
#include "flake-check.md"
            ;
    }

    void run(nix::ref<nix::Store> store) override
    {
        if (!build) {
            settings.readOnlyMode = true;
            evalSettings.enableImportFromDerivation.setDefault(false);
        }

        auto state = getEvalState();

        lockFlags.applyNixConfig = true;
        std::shared_ptr<flake::LockedFlake> flake(lockFlake());
        auto localSystem = std::string(settings.thisSystem.get());

        auto cache = flake_schemas::call(*state, flake, getDefaultFlakeSchemas());

        auto inventory = cache->getRoot()->getAttr("inventory");
        auto outputs = cache->getRoot()->getAttr("outputs");

        FutureVector futures(*state->executor);

        Sync<std::vector<DerivedPath>> drvPaths_;
        Sync<std::set<std::string>> uncheckedOutputs;
        Sync<std::set<std::string>> omittedSystems;
        Sync<std::map<DerivedPath, std::vector<AttrPath>>> derivedPathToAttrPaths_;

        std::function<void(ref<eval_cache::AttrCursor> node)> visit;

        std::atomic_bool hasErrors = false;

        visit = [&](ref<eval_cache::AttrCursor> node) {
            flake_schemas::visit(
                checkAllSystems ? std::optional<std::string>() : localSystem,
                false, // FIXME: add a --legacy flag?
                node,
                flake->flake.provenance,

                [&](const flake_schemas::Leaf & leaf) {
                    /* Set if the check failed and we're in `--keep-going`
                       mode. Logged below, outside the catch handler. */
                    std::exception_ptr error;

                    try {
                        bool done = true;
                        bool buildSkipped = false;

                        if (auto evalChecks = leaf.node->maybeGetAttr("evalChecks")) {
                            auto checkNames = evalChecks->getAttrs();
                            for (auto & checkName : checkNames) {
                                auto cursor = evalChecks->getAttr(checkName);
                                Activity act(
                                    *logger,
                                    lvlInfo,
                                    actUnknown,
                                    fmt("running flake check '%s'", cursor->getAttrPathStr()));
                                auto b = cursor->getBool();
                                if (!b)
                                    throw Error("Evaluation check '%s' failed.", cursor->getAttrPathStr());
                            }
                        }

                        if (auto drv = leaf.derivation(outputs)) {

                            /* Check whether this is a valid derivation. */
                            if (!drv->maybeGetAttr("drvPath") || drv->getAttr("type")->getString() != "derivation")
                                throw Error("Flake output '%s' is not a derivation.", drv->getAttrPathStr());

                            DrvName parsedDrvName(drv->getAttr("name")->getString());

                            if (buildAll || leaf.isFlakeCheck()) {
                                auto drvPath = drv->forceDerivation();
                                auto derivedPath = DerivedPath::Built{
                                    .drvPath = makeConstantStorePathRef(drvPath),
                                    .outputs = OutputsSpec::All{},
                                };
                                (*derivedPathToAttrPaths_.lock())[derivedPath].push_back(leaf.node->getAttrPath());
                                drvPaths_.lock()->push_back(std::move(derivedPath));
                                if (build)
                                    done = false;
                            } else
                                buildSkipped = true;
                        }

                        if (done)
                            notice(
                                "✅ " ANSI_BOLD "%s" ANSI_NORMAL "%s",
                                leaf.node->getAttrPathStr(),
                                buildSkipped ? ANSI_ITALIC ANSI_FAINT " (build skipped)" : "");
                    } catch (Interrupted & e) {
                        throw;
                    } catch (Error & e) {
                        printError("❌ " ANSI_RED "%s" ANSI_NORMAL, leaf.node->getAttrPathStr());
                        if (settings.getWorkerSettings().keepGoing) {
                            error = std::current_exception();
                            hasErrors = true;
                        } else
                            throw;
                    }

                    if (error)
                        logEvalError(error);
                },

                [&](std::function<void(flake_schemas::ForEachChild)> forEachChild) {
                    forEachChild([&](Symbol attrName, ref<eval_cache::AttrCursor> node, bool isLast) {
                        state->spawn(futures, 2, [&visit, node]() { visit(node); });
                    });
                },

                [&](ref<eval_cache::AttrCursor> node, const std::vector<std::string> & systems) {
                    for (auto & s : systems)
                        omittedSystems.lock()->insert(s);
                },

                [&](ref<eval_cache::AttrCursor> node) {});
        };

        flake_schemas::forEachOutput(
            inventory,
            [&](Symbol outputName,
                std::shared_ptr<eval_cache::AttrCursor> output,
                const std::string & doc,
                bool isLast) {
                if (output)
                    state->spawn(futures, 1, [&visit, output(ref(output))]() { visit(output); });
                else
                    uncheckedOutputs.lock()->insert(std::string(state->symbols[outputName]));
            });

        futures.finishAll();

        if (!uncheckedOutputs.lock()->empty())
            warn("The following flake outputs are unchecked: %s.", concatStringsSep(", ", *uncheckedOutputs.lock()));

        auto drvPaths(drvPaths_.lock());
        auto derivedPathToAttrPaths(derivedPathToAttrPaths_.lock());

        if (build && !drvPaths->empty()) {
            // TODO: This filtering of substitutable paths is a temporary workaround until
            // https://github.com/NixOS/nix/issues/5025 (union stores) is implemented.
            //
            // Once union stores are available, this code should be replaced with a proper
            // union store configuration. Ideally, we'd use a union of multiple destination
            // stores to preserve the current behavior where different substituters can
            // cache different check results.
            //
            // For now, we skip building derivations whose outputs are already available
            // via substitution, as `nix flake check` only needs to verify buildability,
            // not actually produce the outputs.
            state->waitForAllPaths();

            std::vector<DerivedPath> toBuild;

            if (printOutputPaths || outLink) {
                toBuild = *drvPaths;
            } else {
                std::set<DerivedPath> toBuildSet;
                for (auto & path : store->queryMissing(*drvPaths).willBuild) {
                    auto derivedPath = DerivedPath::Built{
                        .drvPath = makeConstantStorePathRef(path),
                        .outputs = OutputsSpec::All{},
                    };
                    toBuild.emplace_back(derivedPath);
                    toBuildSet.insert(std::move(derivedPath));
                }

                for (auto & [derivedPath, attrPaths] : *derivedPathToAttrPaths)
                    if (!toBuildSet.contains(derivedPath))
                        for (auto & attrPath : attrPaths)
                            notice(
                                "✅ " ANSI_BOLD "%s" ANSI_NORMAL ANSI_ITALIC ANSI_FAINT
                                " (previously built)" ANSI_NORMAL,
                                attrPath.to_string(*state));
            }

            // FIXME: should start building while evaluating.
            Activity act(*logger, lvlInfo, actUnknown, fmt("running %d flake checks", toBuild.size()));

            auto buildResults = store->getBuilder()->buildPathsWithResults(toBuild);

            /* Daemons running upstream Nix >= 2.34 omit the results of
               goals that were cancelled or never started (which happens
               when another goal fails), so treat a missing result as a
               cancellation. */
            std::set<DerivedPath> returnedPaths;
            for (auto & buildResult : buildResults)
                returnedPaths.insert(buildResult.path);
            for (auto & path : toBuild)
                if (!returnedPaths.contains(path))
                    buildResults.emplace_back(BuildResult{BuildError(BuildResult::Failure::Cancelled, "")}, path);

            for (auto & buildResult : buildResults) {
                if (auto failure = buildResult.tryGetFailure())
                    try {
                        hasErrors = true;
                        for (auto & attrPath : (*derivedPathToAttrPaths)[buildResult.path])
                            if (failure->status == BuildResult::Failure::Cancelled)
                                notice(
                                    "❓ " ANSI_BOLD "%s" ANSI_NORMAL ANSI_FAINT " (cancelled)",
                                    attrPath.to_string(*state));
                            else
                                printError("❌ " ANSI_RED "%s" ANSI_NORMAL, attrPath.to_string(*state));
                        if (failure->status != BuildResult::Failure::Cancelled)
                            throw *failure;
                    } catch (Error & e) {
                        logError(e.info());
                    }
                else
                    for (auto & attrPath : (*derivedPathToAttrPaths)[buildResult.path])
                        notice("✅ " ANSI_BOLD "%s" ANSI_NORMAL, attrPath.to_string(*state));
            }

            auto builtPaths =
                buildResults | std::views::filter([](auto & result) { return result.tryGetSuccess(); })
                | std::views::transform([&](auto & result) { return toBuiltPath(result, getEvalStore(), store); })
                | std::ranges::to<BuiltPaths>();

            printOutPathsMaybe(builtPaths, store);

            createOutLinksMaybe(builtPaths, store);
        }

        if (!omittedSystems.lock()->empty()) {
            // TODO: empty system is not visible; render all as nix strings?
            warn(
                "The check omitted these incompatible systems: %s\n"
                "Use '--all-systems' to check all.",
                concatStringsSep(", ", *omittedSystems.lock()));
        }

        if (hasErrors)
            throw Exit(1);
    };
};

struct CmdFlakeInitCommon : virtual Args, EvalCommand, MixFlakeSchemas
{
    std::string templateUrl = "https://flakehub.com/f/DeterminateSystems/flake-templates/0.1";
    std::filesystem::path destDir;

    const flake::LockFlags lockFlags{.writeLockFile = false};

    CmdFlakeInitCommon()
    {
        addFlag({
            .longName = "template",
            .shortName = 't',
            .description = "The template to use.",
            .labels = {"template"},
            .handler = {&templateUrl},
            .completer = {[&](AddCompletions & completions, size_t, std::string_view prefix) {
                completeFlakeRefWithFragment(completions, getEvalState(), lockFlags, {"nix-template"}, prefix);
            }},
        });
    }

    void run(nix::ref<nix::Store> store) override
    {
        auto flakeDir = absPath(destDir);

        auto evalState = getEvalState();

        auto [templateFlakeRef, templateName] =
            parseFlakeRefWithFragment(templateUrl, std::filesystem::current_path().string());

        auto installable = InstallableFlake(
            nullptr,
            evalState,
            std::move(templateFlakeRef),
            templateName,
            ExtendedOutputsSpec::Default(),
            {"nix-template"},
            lockFlags,
            {});

        auto cursor = installable.getCursor(*evalState, AutoCall::No);

        auto templateDirAttr = cursor->getAttr("path")->forceValue();
        NixStringContext context;
        auto templateDir = evalState->coerceToPath(noPos, templateDirAttr, context, "");

        std::vector<std::filesystem::path> changedFiles;
        std::vector<std::filesystem::path> conflictedFiles;

        [&](this const auto & copyDir, const SourcePath & from, const std::filesystem::path & to) -> void {
            createDirs(to);

            for (auto & [name, entry] : from.readDirectory()) {
                checkInterrupt();
                auto from2 = from / name;
                auto to2 = to / name;
                auto st = from2.lstat();
                auto to_st = std::filesystem::symlink_status(to2);
                if (st.type == SourceAccessor::tDirectory)
                    copyDir(from2, to2);
                else if (st.type == SourceAccessor::tRegular) {
                    auto contents = from2.readFile();
                    if (std::filesystem::exists(to_st)) {
                        auto contents2 = readFile(to2);
                        if (contents != contents2) {
                            printError(
                                "refusing to overwrite existing file %s\n please merge it manually with '%s'",
                                PathFmt(to2),
                                from2);
                            conflictedFiles.push_back(to2);
                        } else {
                            notice("skipping identical file: %s", from2);
                        }
                        continue;
                    } else
                        writeFile(to2, contents);
                } else if (st.type == SourceAccessor::tSymlink) {
                    auto target = from2.readLink();
                    if (std::filesystem::exists(to_st)) {
                        if (std::filesystem::read_symlink(to2) != target) {
                            printError(
                                "refusing to overwrite existing file %s\n please merge it manually with '%s'",
                                PathFmt(to2),
                                from2);
                            conflictedFiles.push_back(to2);
                        } else {
                            notice("skipping identical file: %s", from2);
                        }
                        continue;
                    } else
                        createSymlink(target, to2);
                } else
                    throw Error(
                        "path '%s' needs to be a symlink, file, or directory but instead is a %s",
                        from2,
                        st.typeString());
                changedFiles.push_back(to2);
                notice("wrote: %s", PathFmt(to2));
            }
        }(templateDir, flakeDir);

        if (!changedFiles.empty() && std::filesystem::exists(std::filesystem::path{flakeDir} / ".git")) {
            OsStrings args = {
                OS_STR("-C"),
                flakeDir.native(),
                OS_STR("add"),
                OS_STR("--intent-to-add"),
                OS_STR("--force"),
                OS_STR("--"),
            };
            for (auto & s : changedFiles)
                args.emplace_back(s.native());
            runProgram(gitProgram(), true, args);
        }

        if (auto welcomeText = cursor->maybeGetAttr("welcomeText")) {
            notice("\n");
            notice(renderMarkdownToTerminal(welcomeText->getString()));
        }

        if (!conflictedFiles.empty())
            throw Error("encountered %d conflicts - see above", conflictedFiles.size());
    }
};

struct CmdFlakeInit : CmdFlakeInitCommon
{
    std::string description() override
    {
        return "create a flake in the current directory from a template";
    }

    std::string doc() override
    {
        return
#include "flake-init.md"
            ;
    }

    CmdFlakeInit()
    {
        destDir = ".";
    }
};

struct CmdFlakeNew : CmdFlakeInitCommon
{
    std::string description() override
    {
        return "create a flake in the specified directory from a template";
    }

    std::string doc() override
    {
        return
#include "flake-new.md"
            ;
    }

    CmdFlakeNew()
    {
        expectArgs({.label = "dest-dir", .handler = {&destDir}, .completer = completePath});
    }
};

struct CmdFlakeClone : FlakeCommand
{
    std::filesystem::path destDir;

    std::string description() override
    {
        return "clone flake repository";
    }

    std::string doc() override
    {
        return
#include "flake-clone.md"
            ;
    }

    CmdFlakeClone()
    {
        addFlag({
            .longName = "dest",
            .shortName = 'f',
            .description = "Clone the flake to path *dest*.",
            .labels = {"path"},
            .handler = {&destDir},
        });
    }

    void run(nix::ref<nix::Store> store) override
    {
        if (destDir.empty())
            throw Error("missing flag '--dest'");

        getFlakeRef().resolve(fetchSettings, *store).input.clone(fetchSettings, *store, destDir);
    }
};

struct CmdFlakeArchive : FlakeCommand, MixJSON, MixDryRun, MixNoCheckSigs
{
    std::optional<StoreReference> dstUri;

    SubstituteFlag substitute = NoSubstitute;

    CmdFlakeArchive()
    {
        addFlag({
            .longName = "to",
            .description = "URI of the destination Nix store",
            .labels = {"store-uri"},
            .handler = {[this](std::string s) { dstUri = StoreReference::parse(s); }},
        });
    }

    std::string description() override
    {
        return "copy a flake and all its inputs to a store";
    }

    std::string doc() override
    {
        return
#include "flake-archive.md"
            ;
    }

    void run(nix::ref<nix::Store> store) override
    {
        auto flake = lockFlake();

        StorePathSet sources;

        nlohmann::json jsonRoot;

        /* Return the JSON object for the input denoted by
           `inputAttrPath`, creating it if necessary. */
        auto getJsonObj = [&](const flake::InputAttrPath & inputAttrPath) -> nlohmann::json & {
            auto * jsonObj = &jsonRoot;
            for (auto & elem : inputAttrPath)
                jsonObj = &(*jsonObj)["inputs"][elem];
            return *jsonObj;
        };

        flake->visit(*getEvalState(), [&](const flake::InputAttrPath & inputAttrPath, const auto & input) {
            /* Skip "follows" inputs; their targets are visited under
               their own paths. */
            auto inputInfo = std::get_if<flake::LockedFlake::InputInfo>(&input);
            if (!inputInfo)
                return false;

            std::optional<StorePath> storePath;
            if (!inputInfo->lockedRef.input.isRelative()) {
                storePath = dryRun
                                ? inputInfo->lockedRef.input.computeStorePath(*store)
                                : std::get<StorePath>(inputInfo->lockedRef.input.fetchToStore(fetchSettings, *store));
                sources.insert(*storePath);
            }
            if (json) {
                auto & jsonObj = getJsonObj(inputAttrPath);
                if (storePath)
                    jsonObj["path"] = store->printStorePath(*storePath);
                jsonObj["inputs"] = nlohmann::json::object();
            }
            return true;
        });

        if (json)
            printJSON(jsonRoot);

        if (!dryRun && dstUri) {
            ref<Store> dstStore = openStore(StoreReference{*dstUri});

            copyPaths(*store, *dstStore, sources, NoRepair, checkSigs, substitute);
        }
    }
};

struct CmdFlakeShow : FlakeCommand, MixJSON, MixFlakeSchemas
{
    flake_schemas::FlakeInventoryOptions options;

    CmdFlakeShow()
    {
        addFlag({
            .longName = "legacy",
            .description = "Show the contents of the `legacyPackages` output.",
            .handler = {&options.showLegacy, true},
        });
        addFlag({
            .longName = "all-systems",
            .description = "Show the contents of outputs for all systems.",
            .handler = {&options.showAllSystems, true},
        });
        addFlag({
            .longName = "output-paths",
            .description = "Include the store paths of derivation outputs in the JSON output.",
            .handler = {&options.showOutputPaths, true},
        });
        addFlag({
            .longName = "drv-paths",
            .description = "Include the store paths of derivations in the JSON output.",
            .handler = {&options.showDrvPaths, true},
        });
        addFlag({
            .longName = "drv-names",
            .description = "Show the names and versions of derivations.",
            .handler = {&options.showDrvNames, true},
        });
    }

    std::string description() override
    {
        return "show the outputs provided by a flake";
    }

    std::string doc() override
    {
        return
#include "flake-show.md"
            ;
    }

    void run(nix::ref<nix::Store> store) override
    {
        if (options.showOutputPaths && !json)
            throw UsageError("The '--output-paths' flag requires '--json'.");

        if (options.showDrvPaths && !json)
            throw UsageError("The '--drv-paths' flag requires '--json'.");

        if (json)
            options.showDrvNames = true;

        auto state = getEvalState();
        std::shared_ptr<flake::LockedFlake> flake(lockFlake());

        auto cache = flake_schemas::call(*state, flake, getDefaultFlakeSchemas());

        auto inv = flake_schemas::getFlakeInventory(*state, *getEvalStore(), *flake, cache, options);

        if (json) {
            auto res = nlohmann::json{{"version", 2}, {"inventory", std::move(inv)}};
            printJSON(res);
        } else {

            // Render the JSON into a tree representation.
            std::function<void(nlohmann::json j, const std::string & headerPrefix, const std::string & nextPrefix)>
                render;

            render = [&](nlohmann::json j, const std::string & headerPrefix, const std::string & nextPrefix) {
                auto what = j.find("what");
                auto filtered = j.find("filtered");
                auto isLegacy = j.find("isLegacy");
                auto derivation = j.find("derivation");

                auto s = headerPrefix;

                if (what != j.end())
                    s += fmt(": %s", (std::string) *what);

                if (derivation != j.end()) {
                    auto name = derivation->find("name");
                    if (name != derivation->end())
                        s += fmt(ANSI_ITALIC " [%s]" ANSI_NORMAL, (std::string) *name);
                }

                if (filtered != j.end() && (bool) *filtered)
                    s += " " ANSI_WARNING "omitted" ANSI_NORMAL " (use '--all-systems' to show)";

                if (isLegacy != j.end() && (bool) *isLegacy)
                    s += " " ANSI_WARNING "omitted" ANSI_NORMAL " (use '--legacy' to show)";

                logger->coutStyled(s);

                auto children = j.find("children");

                if (children != j.end()) {
                    for (const auto & [i, child] : enumerate(children->items())) {
                        bool last = i + 1 == children->size();
                        render(
                            child.value(),
                            fmt(ANSI_GREEN "%s%s" ANSI_NORMAL ANSI_BOLD "%s" ANSI_NORMAL,
                                nextPrefix,
                                last ? treeLast : treeConn,
                                child.key()),
                            nextPrefix + (last ? treeNull : treeLine));
                    }
                }
            };

            logger->coutStyled("%s", fmt(ANSI_BOLD "%s" ANSI_NORMAL, flake->flake.lockedRef));

            for (const auto & [i, child] : enumerate(inv.items())) {
                bool last = i + 1 == inv.size();
                auto nextPrefix = last ? treeNull : treeLine;
                auto output = child.value().find("output");
                auto headerPrefix = fmt(
                    ANSI_GREEN "%s" ANSI_NORMAL ANSI_BOLD "%s" ANSI_NORMAL, last ? treeLast : treeConn, child.key());
                if (output != child.value().end())
                    render(*output, headerPrefix, nextPrefix);
                else if (child.value().contains("unknown"))
                    logger->coutStyled(headerPrefix + ANSI_WARNING " unknown flake output" ANSI_NORMAL);
            }
        }
    }
};

struct CmdFlakePrefetch : FlakeCommand, MixJSON
{
    std::optional<std::filesystem::path> outLink;

    CmdFlakePrefetch()
    {
        addFlag({
            .longName = "out-link",
            .shortName = 'o',
            .description = "Create symlink named *path* to the resulting store path.",
            .labels = {"path"},
            .handler = {&outLink},
            .completer = completePath,
        });
    }

    std::string description() override
    {
        return "download the source tree denoted by a flake reference into the Nix store";
    }

    std::string doc() override
    {
        return
#include "flake-prefetch.md"
            ;
    }

    void run(ref<Store> store) override
    {
        auto originalRef = getFlakeRef();
        auto resolvedRef = originalRef.resolve(fetchSettings, *store);
        auto [storePath, accessor, lockedRef] = resolvedRef.input.fetchToStore(fetchSettings, *store);
        auto hash = store->queryPathInfo(storePath)->narHash;

        if (json) {
            auto res = nlohmann::json::object();
            res["storePath"] = store->printStorePath(storePath);
            res["hash"] = hash.to_string(HashFormat::SRI, true);
            res["original"] = fetchers::attrsToJSON(resolvedRef.toAttrs());
            res["locked"] = fetchers::attrsToJSON(lockedRef.toAttrs());
            printJSON(res);
        } else {
            notice(
                "Downloaded '%s' to '%s' (hash '%s').",
                lockedRef.to_string(),
                store->printStorePath(storePath),
                hash.to_string(HashFormat::SRI, true));
        }

        if (outLink) {
            if (auto store2 = store.dynamic_pointer_cast<LocalFSStore>())
                createOutLinks(*outLink, {BuiltPath::Opaque{storePath}}, *store2);
            else
                throw Error("'--out-link' is not supported for this Nix store");
        }
    }
};

struct CmdFlake : NixMultiCommand
{
    CmdFlake()
        : NixMultiCommand("flake", RegisterCommand::getCommandsFor({"flake"}))
    {
    }

    std::string description() override
    {
        return "manage Nix flakes";
    }

    std::string doc() override
    {
        return
#include "flake.md"
            ;
    }
};

static auto rCmdFlake = registerCommand<CmdFlake>("flake");
static auto rCmdFlakeArchive = registerCommand2<CmdFlakeArchive>({"flake", "archive"});
static auto rCmdFlakeCheck = registerCommand2<CmdFlakeCheck>({"flake", "check"});
static auto rCmdFlakeClone = registerCommand2<CmdFlakeClone>({"flake", "clone"});
static auto rCmdFlakeInfo = registerCommand2<CmdFlakeInfo>({"flake", "info"});
static auto rCmdFlakeInit = registerCommand2<CmdFlakeInit>({"flake", "init"});
static auto rCmdFlakeLock = registerCommand2<CmdFlakeLock>({"flake", "lock"});
static auto rCmdFlakeMetadata = registerCommand2<CmdFlakeMetadata>({"flake", "metadata"});
static auto rCmdFlakeNew = registerCommand2<CmdFlakeNew>({"flake", "new"});
static auto rCmdFlakePrefetch = registerCommand2<CmdFlakePrefetch>({"flake", "prefetch"});
static auto rCmdFlakeShow = registerCommand2<CmdFlakeShow>({"flake", "show"});
static auto rCmdFlakeUpdate = registerCommand2<CmdFlakeUpdate>({"flake", "update"});

} // namespace nix
