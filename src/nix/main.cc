#include "nix/util/json-utils.hh" // IWYU pragma: keep (partial specialization of adl_serialiser)
#include "nix/cmd/common-eval-args.hh"
#include "nix/util/system-error.hh"
#include "nix/fetchers/fetch-settings.hh"
#include "nix/util/args/root.hh"
#include "nix/util/current-process.hh"
#include "nix/cmd/command.hh"
#include "nix/main/common-args.hh"
#include "nix/expr/eval.hh"
#include "nix/expr/eval-settings.hh"
#include "nix/store/globals.hh"
#include "nix/cmd/legacy.hh"
#include "nix/main/shared.hh"
#include "nix/store/store-open.hh"
#include "nix/store/store-registration.hh"
#include "nix/store/filetransfer.hh"
#include "nix/util/finally.hh"
#include "nix/util/json-utils.hh"
#include "nix/main/loggers.hh"
#include "nix/cmd/markdown.hh"
#include "nix/util/memory-source-accessor.hh"
#include "nix/util/terminal.hh"
#include "nix/util/users.hh"
#include "nix/cmd/network-proxy.hh"
#include "nix/expr/eval-cache.hh"
#include "nix/flake/flake.hh"
#include "nix/flake/settings.hh"
#include "nix/util/exit.hh"
#include "nix/util/sentry.hh"

#include "self-exe.hh"
#include "crash-handler.hh"
#include "otel-logger.hh"
#include "cli-config-private.hh"

#include <charconv>
#include <sys/types.h>
#include <nlohmann/json.hpp>
#if HAVE_SENTRY
#  include <sentry.h>
#endif

#if HAVE_MIMALLOC
#  include <mimalloc.h>
#endif

#ifndef _WIN32
#  include <sys/socket.h>
#  include <ifaddrs.h>
#  include <netdb.h>
#  include <netinet/in.h>
#  include <signal.h>
#  include <sys/resource.h>
#endif

#ifdef __linux__
#  include "nix/util/linux-namespaces.hh"
#endif

#ifdef __APPLE__
#  include <mach/mach.h>
#endif

#include "nix/util/strings.hh"

#include <iostream>

namespace nix {

#ifndef _WIN32
extern std::string chrootHelperName;

void chrootHelper(int argc, char ** argv);
#endif

/* Check if we have a non-loopback/link-local network interface. */
static bool haveInternet()
{
#ifndef _WIN32
    struct ifaddrs * addrs;

    if (getifaddrs(&addrs))
        return true;

    Finally free([&]() { freeifaddrs(addrs); });

    for (auto i = addrs; i; i = i->ifa_next) {
        if (!i->ifa_addr)
            continue;
        if (i->ifa_addr->sa_family == AF_INET) {
            if (ntohl(((sockaddr_in *) i->ifa_addr)->sin_addr.s_addr) != INADDR_LOOPBACK) {
                return true;
            }
        } else if (i->ifa_addr->sa_family == AF_INET6) {
            if (!IN6_IS_ADDR_LOOPBACK(&((sockaddr_in6 *) i->ifa_addr)->sin6_addr)
                && !IN6_IS_ADDR_LINKLOCAL(&((sockaddr_in6 *) i->ifa_addr)->sin6_addr))
                return true;
        }
    }

    if (haveNetworkProxyConnection())
        return true;

    return false;
#else
    // TODO implement on Windows
    return true;
#endif
}

static void disableNet()
{
    // FIXME: should check for command line overrides only.
    if (!settings.getWorkerSettings().useSubstitutes.overridden)
        // FIXME: should not disable local substituters (like file:///).
        settings.getWorkerSettings().useSubstitutes = false;
    if (!fetchSettings.tarballTtl.overridden)
        fetchSettings.tarballTtl = std::numeric_limits<unsigned int>::max();
    if (!settings.getNarInfoDiskCacheSettings().ttlMeta.overridden)
        settings.getNarInfoDiskCacheSettings().ttlMeta = std::numeric_limits<unsigned int>::max();
    if (!fileTransferSettings.tries.overridden)
        fileTransferSettings.tries = 0;
    if (!fileTransferSettings.connectTimeout.overridden)
        fileTransferSettings.connectTimeout = 1;
}

struct NixArgs : virtual MultiCommand, virtual MixCommonArgs, virtual RootArgs
{
    bool useNet = true;
    bool refresh = false;
    bool helpRequested = false;
    bool showVersion = false;

    NixArgs()
        : MultiCommand("", RegisterCommand::getCommandsFor({}))
        , MixCommonArgs("nix")
    {
        categories.clear();
        categories[catHelp] = "Help commands";
        categories[Command::catDefault] = "Main commands";
        categories[Command::catUndocumented] = "Undocumented commands";
        categories[catSecondary] = "Infrequently used commands";
        categories[catUtility] = "Utility/scripting commands";
        categories[catNixInstallation] = "Commands for upgrading or troubleshooting your Nix installation";

        addFlag({
            .longName = "help",
            .description = "Show usage information.",
            .category = miscCategory,
            .handler = {[this]() { this->helpRequested = true; }},
        });

        addFlag({
            .longName = "print-build-logs",
            .shortName = 'L',
            .description = "Print full build logs on standard error.",
            .category = loggingCategory,
            .handler = {[&]() { logger->setPrintBuildLogs(true); }},
        });

        addFlag({
            .longName = "version",
            .description = "Show version information.",
            .category = miscCategory,
            .handler = {[&]() { showVersion = true; }},
        });

        addFlag({
            .longName = "offline",
            .aliases = {"no-net"}, // FIXME: remove
            .description = "Disable substituters and consider all previously downloaded files up-to-date.",
            .category = miscCategory,
            .handler = {[&]() { useNet = false; }},
        });

        addFlag({
            .longName = "refresh",
            .description = "Consider all previously downloaded files out-of-date.",
            .category = miscCategory,
            .handler = {[&]() { refresh = true; }},
        });

        aliases = {
            {"add-to-store", {AliasStatus::Deprecated, {"store", "add-path"}}},
            {"cat-nar", {AliasStatus::Deprecated, {"nar", "cat"}}},
            {"cat-store", {AliasStatus::Deprecated, {"store", "cat"}}},
            {"copy-sigs", {AliasStatus::Deprecated, {"store", "copy-sigs"}}},
            {"dev-shell", {AliasStatus::Deprecated, {"develop"}}},
            {"diff-closures", {AliasStatus::Deprecated, {"store", "diff-closures"}}},
            {"dump-path", {AliasStatus::Deprecated, {"store", "dump-path"}}},
            {"hash-file", {AliasStatus::Deprecated, {"hash", "file"}}},
            {"hash-path", {AliasStatus::Deprecated, {"hash", "path"}}},
            {"ls-nar", {AliasStatus::Deprecated, {"nar", "ls"}}},
            {"ls-store", {AliasStatus::Deprecated, {"store", "ls"}}},
            {"make-content-addressable", {AliasStatus::Deprecated, {"store", "make-content-addressed"}}},
            {"optimise-store", {AliasStatus::Deprecated, {"store", "optimise"}}},
            {"ping-store", {AliasStatus::Deprecated, {"store", "info"}}},
            {"realisation", {AliasStatus::Deprecated, {"store", "build-trace"}}},
            {"sign-paths", {AliasStatus::Deprecated, {"store", "sign"}}},
            {"shell", {AliasStatus::AcceptedShorthand, {"env", "shell"}}},
            {"show-derivation", {AliasStatus::Deprecated, {"derivation", "show"}}},
            {"show-config", {AliasStatus::Deprecated, {"config", "show"}}},
            {"to-base16", {AliasStatus::Deprecated, {"hash", "to-base16"}}},
            {"to-base32", {AliasStatus::Deprecated, {"hash", "to-base32"}}},
            {"to-base64", {AliasStatus::Deprecated, {"hash", "to-base64"}}},
            {"verify", {AliasStatus::Deprecated, {"store", "verify"}}},
            {"doctor", {AliasStatus::Deprecated, {"config", "check"}}},
        };
    };

    std::string description() override
    {
        return "a tool for reproducible and declarative configuration management";
    }

    std::string doc() override
    {
        return
#include "nix.md"
            ;
    }

    // Plugins may add new subcommands.
    void pluginsInited() override
    {
        commands = RegisterCommand::getCommandsFor({});
    }

    std::string dumpCli()
    {
        using nlohmann::json;

        auto res = json::object();

        res["args"] = toJSON();

        {
            auto & stores = res["stores"] = json::object();
            for (auto & [storeName, implem] : Implementations::registered()) {
                auto & j = stores[storeName];
                j["doc"] = implem.doc;
                j["uri-schemes"] = implem.uriSchemes;
                j["settings"] = implem.getConfig()->toJSON();
                j["experimentalFeature"] = implem.experimentalFeature;
            }
        }

        {
            auto & fetchers = res["fetchers"] = json::object();

            for (const auto & [schemeName, scheme] : fetchers::getAllInputSchemes()) {
                auto & s = fetchers[schemeName] = json::object();
                s["description"] = scheme->schemeDescription();
                auto & attrs = s["allowedAttrs"] = json::object();
                for (auto & [fieldName, field] : scheme->allowedAttrs()) {
                    auto & f = attrs[fieldName] = json::object();
                    f["type"] = field.type;
                    f["required"] = field.required;
                    f["doc"] = stripIndentation(field.doc);
                }
            }
        };

        return res.dump();
    }
};

/* Render the help for the specified subcommand to stdout using
   lowdown. */
static void showHelp(std::vector<std::string> subcommand, NixArgs & toplevel)
{
    // Check for aliases if subcommand has exactly one element
    if (subcommand.size() == 1) {
        auto alias = toplevel.aliases.find(subcommand[0]);
        if (alias != toplevel.aliases.end()) {
            subcommand = alias->second.replacement;
        }
    }

    auto mdName = subcommand.empty() ? "nix" : fmt("nix3-%s", concatStringsSep("-", subcommand));

    evalSettings.restrictEval = true;
    evalSettings.pureEval = true;
    auto statePtr = std::make_shared<EvalState>(
        LookupPath{},
        openStore(StoreReference{.variant = StoreReference::Specified{.scheme = "dummy"}}),
        fetchSettings,
        evalSettings);
    auto & state = *statePtr;

    auto vGenerateManpage = state.allocValue();
    state.eval(
        state.parseExprFromString(
            {
#embed "doc/manual/generate-manpage.nix"
            },
            state.rootPath(CanonPath::root)),
        *vGenerateManpage);

    state.corepkgsFS->addFile(
        CanonPath("utils.nix"),
        {
#embed "doc/manual/utils.nix"
        });

    state.corepkgsFS->addFile(
        CanonPath("/generate-settings.nix"),
        {
#embed "doc/manual/generate-settings.nix"
        });

    state.corepkgsFS->addFile(
        CanonPath("/generate-store-info.nix"),
        {
#embed "doc/manual/generate-store-info.nix"
        });

    auto vRes = state.allocValue();
    state.callFunction(
        *vGenerateManpage,
        std::to_array({&state.getBuiltin("false"), state.allocValue(toplevel.dumpCli(), state.mem)}),
        *vRes,
        noPos);

    auto attr = vRes->attrs()->get(state.symbols.create(mdName + ".md"));
    if (!attr)
        throw UsageError("Nix has no subcommand '%s'", concatStringsSep("", subcommand));

    auto markdown = state.forceString(*attr->value, noPos, "while evaluating the lowdown help text");

    RunPager pager;
    std::cout << renderMarkdownToTerminal(markdown) << "\n";
}

static NixArgs & getNixArgs(Command & cmd)
{
    return dynamic_cast<NixArgs &>(cmd.getRoot());
}

struct CmdHelp : Command
{
    std::vector<std::string> subcommand;

    CmdHelp()
    {
        expectArgs({
            .label = "subcommand",
            .handler = {&subcommand},
        });
    }

    std::string description() override
    {
        return "show help about `nix` or a particular subcommand";
    }

    std::string doc() override
    {
        return
#include "help.md"
            ;
    }

    Category category() override
    {
        return catHelp;
    }

    void run() override
    {
        assert(parent);
        MultiCommand * toplevel = parent;
        while (toplevel->parent)
            toplevel = toplevel->parent;
        showHelp(subcommand, getNixArgs(*this));
    }
};

static auto rCmdHelp = registerCommand<CmdHelp>("help");

struct CmdHelpStores : Command
{
    std::string description() override
    {
        return "show help about store types and their settings";
    }

    std::string doc() override
    {
        return {
#embed "help-stores.md"
        };
    }

    Category category() override
    {
        return catHelp;
    }

    void run() override
    {
        showHelp({"help-stores"}, getNixArgs(*this));
    }
};

static auto rCmdHelpStores = registerCommand<CmdHelpStores>("help-stores");

static void terminateHandler()
{
    // Add the exception type and message to the Sentry crash report.
    auto ex = std::current_exception();
    if (ex) {
        try {
            std::rethrow_exception(ex);
        } catch (BaseError & e) {
            try {
                nix::setSentryTag("terminate_exception_type", typeid(e).name());
                nix::setSentryTag("terminate_exception_msg", e.message().c_str());
            } catch (...) {
            }
        } catch (const std::exception & e) {
            try {
                nix::setSentryTag("terminate_exception_type", typeid(e).name());
                nix::setSentryTag("terminate_exception_msg", e.what());
            } catch (...) {
            }
        }
    }

    onTerminate();
}

void mainWrapped(int argc, char ** argv)
{
    /* The chroot helper needs to be run before any threads have been
       started (including Sentry's worker thread). */
#ifndef _WIN32
    if (argc > 0 && argv[0] == chrootHelperName) {
        chrootHelper(argc, argv);
        return;
    }
#endif

#if HAVE_MIMALLOC
    /* Make allocation failures print a proper error message instead
       of aborting silently. Note that the `std::new_handler` installed
       by `initLibUtil()` does not suffice, since mimalloc's `operator
       new` override never sees it: libmimalloc is linked with
       `-Bsymbolic`, so its weak null stub of `std::get_new_handler()`
       shadows the real one from libstdc++. Register this before
       `initLibUtil()` so allocation failures during initialization
       are handled as well. */
    mi_register_error(
        [](int err, void *) {
            if (err == ENOMEM || err == EOVERFLOW)
                outOfMemory();
            /* EFAULT means mimalloc detected heap corruption (e.g. a
               double free) in secure mode; don't continue with a
               corrupted heap. EINVAL (bad pointer passed to
               `mi_free()`) is non-fatal, so just return. */
            if (err == EFAULT)
                panic("mimalloc detected heap corruption");
        },
        nullptr);
#endif

    /* This must be called before Sentry since both initialize OpenSSL. */
    initLibUtil();

    /* Set the build hook location

       For builds we perform a self-invocation, so Nix has to be
       self-aware. That is, it has to know where it is installed. We
       don't think it's sentient.
     */
    settings.getWorkerSettings().buildHook.setDefault(
        Strings{
            getNixBin({}).string(),
            "__build-remote",
        });

    initNix();

    /* Initialize Sentry only after initNix(), i.e. after
       startSignalHandlerThread() has blocked SIGINT etc. in the
       calling thread. The worker threads spawned by `sentry_init()`
       inherit that signal mask; if they were started earlier, the
       kernel could deliver a Ctrl-C's SIGINT to one of them, where its
       default disposition would kill the process immediately (without
       printing an error or restoring the terminal cursor). */
    bool sentryEnabled = false;

#if HAVE_SENTRY
    auto sentryEndpoint = getEnv("NIX_SENTRY_ENDPOINT");

    if (!sentryEndpoint && getEnv("DETSYS_IDS_TELEMETRY") != "disabled") {
        try {
            auto p = nixConfDir() / "sentry-endpoint";
            if (pathExists(p))
                sentryEndpoint = trim(readFile(p));
        } catch (...) {
            ignoreExceptionExceptInterrupt();
        }
    }

    /* Sentry needs an absolute path for its database. Otherwise we'd
       create a `.cache/nix/sentry` directory in the current directory
       (or `.sentry-native` if we don't set a path at all). */
    std::optional<std::filesystem::path> sentryDatabaseDir;
    if (sentryEndpoint && sentryEndpoint != "") {
        try {
            auto dir = getCacheDir() / "sentry";
            if (dir.is_absolute())
                sentryDatabaseDir = std::move(dir);
        } catch (...) {
            ignoreExceptionExceptInterrupt(lvlDebug);
        }
    }

    if (sentryDatabaseDir) {
        sentry_options_t * options = sentry_options_new();
        sentry_options_set_dsn(options, sentryEndpoint->c_str());
        sentry_options_set_database_path(options, sentryDatabaseDir->string().c_str());
        sentry_options_set_release(options, fmt("nix@%s", determinateNixVersion).c_str());
        sentry_options_set_traces_sample_rate(options, 0);
        sentry_options_set_auto_session_tracking(options, false);
        sentry_options_set_handler_path(options, CRASHPAD_HANDLER_PATH);
        /* Record the Nix call depth in crash reports, to help
           diagnose stack overflows (e.g. whether we overflowed before
           reaching `max-call-depth`). This runs in the signal handler,
           so avoid the regular allocator. */
        sentry_options_set_on_crash(
            options,
            [](const sentry_ucontext_t *, sentry_value_t event, sentry_hint_t *, void *) {
                auto tags = sentry_value_get_by_key(event, "tags");
                if (sentry_value_is_null(tags)) {
                    tags = sentry_value_new_object();
                    sentry_value_set_by_key(event, "tags", tags);
                }
                char buf[24];
                auto res = std::to_chars(buf, buf + sizeof(buf), CallDepth::callDepth);
                sentry_value_set_by_key(tags, "call_depth", sentry_value_new_string_n(buf, res.ptr - buf));
                return event;
            },
            nullptr);
        sentry_init(options);
#  ifdef __linux__
        /* `sentry_init()` replaced the alternate signal stack of this
           thread (see `detectStackOverflow()`) with a heap allocation.
           If a thread's stack pointer is unusable when it crashes (e.g.
           after a stack overflow), crashpad captures the signal stack
           instead, from the signal handler's stack pointer to the end of
           its mapping and any adjacent readable mappings, which for a
           heap allocation can be a 1 GiB heap arena. Sentry then rejects
           the crash report for being too big. So switch back to our own
           signal stack, which is just as big but has guard pages. */
        ensureSignalStack();
#  endif
        setSentryTag = [](const char * key, const char * value) { sentry_set_tag(key, value); };
        {
            /* Strip the extension (like `programName` below), since a
               daemon worker is named `nix-daemon.worker-<client PID>`. */
            auto command = argc > 0 ? std::string(baseNameOf(argv[0])) : "";
            command.erase(std::min(command.find_last_of('.'), command.size()));
            setSentryTag("nix_command", command.c_str());
        }
#  ifndef _WIN32
        /* Record the stack size hard limit, to help diagnose stack
           overflows: if it's lower than what the evaluator asks for
           via `ensureStackSizeAtLeast()`, the stack can't be grown to
           that size. */
        if (struct rlimit limit; getrlimit(RLIMIT_STACK, &limit) == 0)
            setSentryTag(
                "stack_hard_limit",
                limit.rlim_max == RLIM_INFINITY ? "unlimited" : std::to_string(limit.rlim_max).c_str());
#  endif
        std::set_terminate(terminateHandler);
        sentryEnabled = true;

        /* Reset SIGQUIT, for which `sentry_init()` installed a crash
           handler, to its default disposition: SIGQUIT is a
           user-initiated "quit with core dump" action (e.g. Ctrl-\ at
           a terminal), not a crash, so it should not be reported. */
        struct sigaction act;
        sigemptyset(&act.sa_mask);
        act.sa_flags = 0;
#  ifdef __APPLE__
        /* On macOS, crashpad doesn't catch crashes via signal
           handlers, but via the task's Mach exception ports, and the
           kernel sends EXC_CRASH to those when the process is killed
           by a signal that dumps core, such as SIGQUIT, even if its
           disposition is SIG_DFL. So detach crashpad's exception
           ports (like restoreProcessContext() does) before dying from
           SIGQUIT. The re-raised signal is delivered when the handler
           returns. */
        act.sa_handler = [](int) {
            task_set_exception_ports(
                mach_task_self(), EXC_MASK_ALL | EXC_MASK_CRASH, MACH_PORT_NULL, EXCEPTION_DEFAULT, THREAD_STATE_NONE);
            signal(SIGQUIT, SIG_DFL);
            raise(SIGQUIT);
        };
#  else
        act.sa_handler = SIG_DFL;
#  endif
        if (sigaction(SIGQUIT, &act, 0))
            throw SysError("handling SIGQUIT");

        /* `sentry_init()` also installed a crash handler for SIGXFSZ
           (on Linux), overriding startSignalHandlerThread(). Ignore it
           again, so that exceeding the file size limit is just an I/O
           error rather than a crash report. */
        act.sa_handler = SIG_IGN;
        if (sigaction(SIGXFSZ, &act, 0))
            throw SysError("ignoring SIGXFSZ");
    }

    Finally cleanupSentry([&]() {
        if (sentryEnabled)
            sentry_shutdown();
    });
#endif

    if (!sentryEnabled)
        registerCrashHandler();

    initGC();
    flakeSettings.configureEvalSettings(evalSettings);

#ifdef __linux__
    if (isRootUser())
        tryEnterPrivateMountNamespace();
#endif

    auto programName = std::string(baseNameOf(argv[0]));
    auto extensionPos = programName.find_last_of(".");
    if (extensionPos != std::string::npos)
        programName.erase(extensionPos);

    if (argc > 1 && std::string_view(argv[1]) == "__build-remote") {
        programName = "build-remote";
        argv++;
        argc--;
    }

    {
        if (auto legacy = get(RegisterLegacyCommand::commands(), programName)) {
            /* Legacy commands don't have subcommands, so we can set up
               the root span right away. Note that they parse their
               arguments themselves, so unlike for the commands below,
               `--option` cannot configure tracing here. The daemon and
               the build hook are the exceptions: they install their
               own logger, so they set up tracing themselves. */
            if (programName != "nix-daemon" && programName != "build-remote") {
                initOtel(programName, programName, getEnv("TRACEPARENT").value_or(""));
            }
            return (*legacy)(argc, argv);
        }
    }

    evalSettings.pureEval = true;

#ifndef _WIN32
    setLogFormat("bar");
#endif
    settings.verboseBuild = false;

    // If on a terminal, progress will be displayed via progress bars etc. (thus verbosity=notice)
    if (nix::isOutputARealTerminal(StandardOutputStream::Stderr)) {
        verbosity = lvlNotice;
    } else {
        verbosity = lvlInfo;
    }

    NixArgs args;

    if (argc == 2 && std::string(argv[1]) == "__dump-cli") {
        logger->cout(args.dumpCli());
        return;
    }

    if (argc == 2 && std::string(argv[1]) == "__dump-language") {
        experimentalFeatureSettings.experimentalFeatures = {
            Xp::FetchClosure,
            Xp::DynamicDerivations,
            Xp::FetchTree,
            Xp::BakedDerivations,
            Xp::Provenance,
        };
        evalSettings.pureEval = false;
        auto statePtr = std::make_shared<EvalState>(
            LookupPath{},
            openStore(StoreReference{.variant = StoreReference::Specified{.scheme = "dummy"}}),
            fetchSettings,
            evalSettings);
        auto & state = *statePtr;
        auto builtinsJson = nlohmann::json::object();
        for (auto & builtinPtr : state.getBuiltins().attrs()->lexicographicOrder(state.symbols)) {
            auto & builtin = *builtinPtr;
            auto b = nlohmann::json::object();
            if (!builtin.value->isPrimOp())
                continue;
            auto primOp = builtin.value->primOp();
            if (!primOp->doc)
                continue;
            b["args"] = primOp->args;
            b["doc"] = trim(stripIndentation(*primOp->doc));
            if (primOp->experimentalFeature)
                b["experimental-feature"] = *primOp->experimentalFeature;
            builtinsJson.emplace(state.symbols[builtin.name], std::move(b));
        }
        for (auto & [name, info] : state.constantInfos) {
            auto b = nlohmann::json::object();
            if (!info.doc)
                continue;
            b["doc"] = trim(stripIndentation(info.doc));
            b["type"] = showType(info.type, false);
            if (info.impureOnly)
                b["impure-only"] = true;
            if (info.experimentalFeature)
                b["experimental-feature"] = info.experimentalFeature;
            builtinsJson[name] = std::move(b);
        }
        logger->cout(builtinsJson.dump());
        return;
    }

    if (argc == 2 && std::string(argv[1]) == "__dump-xp-features") {
        logger->cout(documentExperimentalFeatures().dump());
        return;
    }

    Finally printCompletions([&]() {
        /* Don't let a failure to print completions (e.g. EPIPE because
           the shell closed its end of the pipe) propagate, since this
           may run while another exception is being unwound. */
        try {
            if (args.completions) {
                switch (args.completions->type) {
                case Completions::Type::Normal:
                    logger->cout("normal");
                    break;
                case Completions::Type::Filenames:
                    logger->cout("filenames");
                    break;
                case Completions::Type::Attrs:
                    logger->cout("attrs");
                    break;
                }
                for (auto & s : args.completions->completions)
                    logger->cout(s.completion + "\t" + trim(s.description));
            }
        } catch (...) {
            ignoreExceptionInDestructor();
        }
    });

    if (getEnv("NIX_GET_COMPLETIONS"))
        /* Avoid fetching stuff during tab completion. We have to this
           early because we haven't checked `haveInternet()` yet
           (below). */
        disableNet();

    try {
        auto isNixCommand = programName.ends_with("nix");
        auto allowShebang = isNixCommand && argc > 1;
        args.parseCmdline(argvToStrings(argc, argv), allowShebang);
    } catch (UsageError &) {
        if (!args.helpRequested && !args.completions)
            throw;
    }

    applyJSONLogger();

    printTalkative("Nix %s", version());

    std::vector<std::string> subcommand;
    MultiCommand * command = &args;
    while (command) {
        if (command && command->command) {
            subcommand.push_back(command->command->first);
            command = dynamic_cast<MultiCommand *>(&*command->command->second);
        } else
            break;
    }

    if (args.helpRequested) {
        showHelp(subcommand, args);
        return;
    }

    if (args.completions)
        return;

    if (args.showVersion) {
        printVersion(programName);
        return;
    }

    if (!args.command)
        throw UsageError("no subcommand specified");

    {
        MultiCommand * command = &args;
        while (command && command->command) {
            experimentalFeatureSettings.require(command->command->second->experimentalFeature());
            command = dynamic_cast<MultiCommand *>(&*command->command->second);
        }
    }

    if (args.useNet && !haveInternet()) {
        warn("you don't have Internet access; disabling some network-dependent features");
        args.useNet = false;
    }

    if (!args.useNet)
        disableNet();

    if (args.refresh) {
        fetchSettings.tarballTtl = 0;
        settings.getNarInfoDiskCacheSettings().ttlNegative = 0;
        settings.getNarInfoDiskCacheSettings().ttlPositive = 0;
        settings.getNarInfoDiskCacheSettings().ttlMeta = 0;
    }

    if (args.command->second->forceImpureByDefault() && !evalSettings.pureEval.overridden) {
        evalSettings.pureEval = false;
    }

    setSentryTag("nix_subcommand", concatStringsSep(" ", subcommand).c_str());

    /* Map activities to OpenTelemetry spans, under a root span named
       after the subcommand. Note: this must happen after
       `parseCmdline()`, so that `--option` can configure tracing. The
       daemon is the exception: it sets up tracing itself, per
       connection, parented to the client's trace.

       The root span is parented to the trace context in `TRACEPARENT`,
       if any, so that a parent process (such as `nix` running
       `build-remote`) can include us in its trace. */
    if (subcommand != std::vector<std::string>{"daemon"}) {
        initOtel(programName, "nix " + concatStringsSep(" ", subcommand), getEnv("TRACEPARENT").value_or(""));
    }

    try {
        args.command->second->run();
    } catch (eval_cache::CachedEvalError & e) {
        /* Evaluate the original attribute that resulted in this
           cached error so that we can show the original error to the
           user. */
        e.force();
    }
}

} // namespace nix

int main(int argc, char ** argv)
{
    using namespace nix;

    // The CLI has a more detailed version than the libraries; see nixVersion.
    nix::nixVersion = NIX_CLI_VERSION;

    auto status = nix::handleExceptions(argv[0], [&]() { nix::mainWrapped(argc, argv); });

    /* Don't run static destructors, since they race with threads
       that may still be running. */
    nix::quickExit(status);
}
