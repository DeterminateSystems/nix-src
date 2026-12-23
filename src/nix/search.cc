#include "nix/cmd/command-installable-value.hh"
#include "nix/store/globals.hh"
#include "nix/expr/eval.hh"
#include "nix/expr/eval-inline.hh"
#include "nix/expr/eval-settings.hh"
#include "nix/store/names.hh"
#include "nix/main/common-args.hh"
#include "nix/main/shared.hh"
#include "nix/expr/eval-cache.hh"
#include "nix/expr/attr-path.hh"
#include "nix/util/hilite.hh"
#include "nix/util/strings-inline.hh"
#include "nix/expr/parallel-eval.hh"
#include "nix/cmd/installable-flake.hh"
#include "nix/cmd/flake-schemas.hh"

#include <boost/regex.hpp>
#include <nlohmann/json.hpp>

#include "nix/util/strings.hh"

using json = nlohmann::json;

namespace nix {

std::string wrap(std::string prefix, std::string s)
{
    return concatStrings(prefix, s, ANSI_NORMAL);
}

struct CmdSearch : InstallableValueCommand, MixJSON
{
    std::vector<std::string> res;
    std::vector<std::string> excludeRes;

    CmdSearch()
    {
        expectArgs("regex", &res);
        addFlag(
            Flag{
                .longName = "exclude",
                .shortName = 'e',
                .description = "Hide packages whose attribute path, name or description contain *regex*.",
                .labels = {"regex"},
                .handler = {[this](std::string s) { excludeRes.push_back(s); }},
            });
    }

    std::string description() override
    {
        return "search for packages";
    }

    std::string doc() override
    {
        return
#include "search.md"
            ;
    }

    StringSet getRoles() override
    {
        return {"nix-search"};
    }

    void run(ref<Store> store, ref<InstallableValue> installable) override
    {
        settings.readOnlyMode = true;
        evalSettings.enableImportFromDerivation.setDefault(false);

        auto flakeInstallable = installable.dynamic_pointer_cast<InstallableFlake>();
        if (!flakeInstallable)
            throw UsageError("'nix search' only supports flakes.");

        // Recommend "^" here instead of ".*" due to differences in resulting highlighting
        if (res.empty())
            throw UsageError(
                "Must provide at least one regex! To match all packages, use '%s'.", "nix search <installable> ^");

        std::vector<boost::regex> regexes;
        std::vector<boost::regex> excludeRegexes;
        regexes.reserve(res.size());
        excludeRegexes.reserve(excludeRes.size());

        for (auto & re : res)
            regexes.push_back(boost::regex(re, boost::regex::extended | boost::regex::icase));

        for (auto & re : excludeRes)
            excludeRegexes.emplace_back(re, boost::regex::extended | boost::regex::icase);

        auto state = getEvalState();

        auto cache = flakeInstallable->openEvalCache();
        auto inventory = cache->getRoot()->getAttr("inventory");
        auto outputs = cache->getRoot()->getAttr("outputs");

        std::optional<Sync<nlohmann::json>> jsonOut;
        if (json)
            jsonOut.emplace(json::object());

        std::atomic<uint64_t> results = 0;
        std::atomic<uint64_t> total = 0;

        FutureVector futures(*state->executor);

        /* Match a package against the regexes and print it if it matches. */
        auto reportPackage = [&](const std::string & attrPathStr,
                                 const std::string & pname,
                                 const std::string & version,
                                 std::string description) {
            total++;

            std::replace(description.begin(), description.end(), '\n', ' ');

            std::vector<boost::smatch> attrPathMatches;
            std::vector<boost::smatch> descriptionMatches;
            std::vector<boost::smatch> nameMatches;
            bool found = false;

            for (auto & regex : excludeRegexes) {
                if (boost::regex_search(attrPathStr, regex) || boost::regex_search(pname, regex)
                    || boost::regex_search(description, regex))
                    return;
            }

            for (auto & regex : regexes) {
                found = false;
                auto addAll = [&found](boost::sregex_iterator it, std::vector<boost::smatch> & vec) {
                    const auto end = boost::sregex_iterator();
                    while (it != end) {
                        vec.push_back(*it++);
                        found = true;
                    }
                };

                addAll(boost::sregex_iterator(attrPathStr.begin(), attrPathStr.end(), regex), attrPathMatches);
                addAll(boost::sregex_iterator(pname.begin(), pname.end(), regex), nameMatches);
                addAll(boost::sregex_iterator(description.begin(), description.end(), regex), descriptionMatches);

                if (!found)
                    break;
            }

            if (found) {
                results++;
                if (json) {
                    (*jsonOut->lock())[attrPathStr] = {
                        {"pname", pname},
                        {"version", version},
                        {"description", description},
                    };
                } else {
                    auto out =
                        fmt("%s* %s%s",
                            results > 1 ? "\n" : "",
                            wrap("\e[0;1m", hiliteMatches(attrPathStr, attrPathMatches, ANSI_GREEN, "\e[0;1m")),
                            optionalBracket(" (", version, ")"));
                    if (description != "")
                        out += fmt("\n  %s", hiliteMatches(description, descriptionMatches, ANSI_GREEN, ANSI_NORMAL));
                    logger->coutStyled(out);
                }
            }
        };

        /* Walk the schema inventory. Every leaf that the schema doesn't
           mark as "unknown" is a search candidate. `output` is the cursor
           of the flake output corresponding to `node` (if known). We walk
           it in lockstep with the inventory rather than looking up every
           leaf from the root of the outputs, because that's quadratic
           when the eval cache contains the attribute names of large
           attrsets like `legacyPackages.<system>`. */
        std::function<void(ref<eval_cache::AttrCursor> node, std::shared_ptr<eval_cache::AttrCursor> output)> visit;

        visit = [&](ref<eval_cache::AttrCursor> node, std::shared_ptr<eval_cache::AttrCursor> output) {
            try {
                flake_schemas::visit(
                    std::nullopt,
                    true,
                    node,
                    /* Search doesn't create store paths, so it doesn't
                       need provenance. */
                    nullptr,

                    [&](const flake_schemas::Leaf & leaf) {
                        if (leaf.what() == "unknown")
                            return;

                        auto attrPath = leaf.node->getAttrPath();

                        /* Get the name and version from the derivation
                           name, if the leaf has a derivation. Otherwise
                           use the attribute name. */
                        std::string pname, version;
                        if (auto drvAttrPath = leaf.derivationAttrPath()) {
                            std::shared_ptr<eval_cache::AttrCursor> drv;
                            if (output)
                                if (auto drv2 = output->findAlongAttrPath(*drvAttrPath))
                                    drv = *drv2;
                            if (!drv)
                                drv = leaf.derivation(outputs);
                            if (drv)
                                if (auto aName = drv->maybeGetAttr(state->s.name)) {
                                    DrvName name(aName->getString());
                                    pname = std::move(name.name);
                                    version = std::move(name.version);
                                }
                        }
                        if (pname.empty() && !attrPath.empty())
                            pname = state->symbols[attrPath.back()];

                        reportPackage(attrPath.to_string(*state), pname, version, leaf.shortDescription().value_or(""));
                    },

                    [&](std::function<void(flake_schemas::ForEachChild)> forEachChild) {
                        Executor::WorkItems work;
                        forEachChild([&](Symbol attrName, ref<eval_cache::AttrCursor> child, bool isLast) {
                            state->addWork(
                                work,
                                std::string_view(state->symbols[attrName]).find("Packages") != std::string_view::npos
                                    ? 0
                                    : 2,
                                [child, output, attrName, &visit]() {
                                    std::shared_ptr<eval_cache::AttrCursor> childOutput;
                                    try {
                                        if (output)
                                            childOutput = output->maybeGetAttr(attrName);
                                    } catch (EvalError & e) {
                                        /* Fall back to `Leaf::derivation()`. */
                                    }
                                    visit(child, childOutput);
                                });
                            /* Spawn incrementally rather than after the whole
                               enumeration, so that idle worker threads can start
                               on the first attributes while we're still
                               enumerating the rest. */
                            if (work.size() >= 256)
                                futures.spawn(std::exchange(work, {}));
                        });
                        futures.spawn(std::move(work));
                    },

                    [&](ref<eval_cache::AttrCursor> node, const std::vector<std::string> & systems) {},

                    [&](ref<eval_cache::AttrCursor> node) {},

                    /* Don't show an activity for every node, since
                       there can be hundreds of thousands. */
                    false);
            } catch (EvalError & e) {
                /* Ignore evaluation errors in `legacyPackages`, since
                   Nixpkgs contains lots of broken attributes. */
                auto attrPath = node->getAttrPath();
                if (!(attrPath.size() > 0 && state->symbols[attrPath[0]] == "legacyPackages"))
                    throw;
            }
        };

        Executor::WorkItems work;
        for (auto & cursor : installable->getCursors(*state, AutoCall::Yes, false)) {
            auto outputInfo = flake_schemas::getOutputInfo(inventory, cursor->getAttrPath());
            if (!outputInfo)
                throw Error(
                    "flake output '%s' does not have a schema, so it cannot be searched", cursor->getAttrPathStr());
            if (!outputInfo->leafAttrPath.empty())
                throw Error(
                    "flake output attribute '%s' is not part of the inventory of its schema, so it cannot be searched",
                    cursor->getAttrPathStr());
            state->addWork(
                work, 1, [node(outputInfo->nodeInfo), output(cursor.get_ptr()), &visit]() { visit(node, output); });
        }

        futures.spawn(std::move(work));
        futures.finishAll();

        if (json)
            printJSON(*(jsonOut->lock()));

        if (!json && !results)
            throw Error("no results for the given search term(s)!");

        notice("Found %d matching packages out of %d.", results, total);
    }
};

static auto rCmdSearch = registerCommand<CmdSearch>("search");

} // namespace nix
