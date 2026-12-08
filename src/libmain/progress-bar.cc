#include "nix/main/progress-bar.hh"
#include "nix/util/terminal.hh"
#include "nix/util/sync.hh"
#include "nix/util/signals.hh"
#include "nix/store/path.hh"
#include "nix/util/file-system.hh"
#include "nix/store/names.hh"
#include "nix/util/util.hh"

#include <algorithm>
#include <array>
#include <atomic>
#include <map>
#include <thread>
#include <sstream>
#include <iostream>
#include <chrono>

namespace nix {

namespace {

static std::string_view getS(const std::vector<Logger::Field> & fields, size_t n)
{
    if (n < fields.size()) {
        if (auto p = std::get_if<std::string>(&fields[n].raw))
            return *p;
    }
    throw Error("could not get expected log field of type 'string' at index %d", n);
}

static uint64_t getI(const std::vector<Logger::Field> & fields, size_t n)
{
    if (n < fields.size()) {
        if (auto p = std::get_if<uint64_t>(&fields[n].raw))
            return *p;
    }
    throw Error("could not get expected log field of type 'int' at index %d", n);
}

static std::string_view storePathToName(std::string_view path)
{
    auto base = baseNameOf(path);
    auto i = base.find('-');
    return i == std::string::npos ? base.substr(0, 0) : base.substr(i + 1);
}

static std::string_view storePathToNameWithoutDrvSuffix(std::string_view path)
{
    auto res = storePathToName(path);
    if (hasSuffix(res, drvExtension))
        res.remove_suffix(drvExtension.size());
    return res;
}

/**
 * Progress of a garbage collection, as reported by the `nix.gc.*`
 * fields of field-only results on the `CollectGarbage` activity.
 */
struct GCStatus
{
    bool dryRun = false;
    bool haveProgress = false;
    uint64_t alive = 0, deleted = 0, bytesFreed = 0;
};

class ProgressBar final : public Logger
{
private:
    struct ActInfo
    {
        std::string s, lastLine, phase;
        ActivityType type = actUnknown;
        uint64_t done = 0;
        uint64_t expected = 0;
        uint64_t running = 0;
        uint64_t failed = 0;
        std::map<ActivityType, uint64_t> expectedByType;
        bool visible = true;
        ActivityId parent;
        std::optional<std::string> name;
        std::chrono::time_point<std::chrono::steady_clock> startTime;
        bool logged = false;

        /**
         * Set for `CollectGarbage` activities.
         */
        std::optional<GCStatus> gc;
    };

    struct ActivitiesByType
    {
        std::map<ActivityId, std::list<ActInfo>::iterator> its;
        uint64_t done = 0;
        uint64_t expected = 0;
        uint64_t failed = 0;

        bool hasUnknownSize() const
        {
            return std::ranges::any_of(its, [](auto & j) { return j.second->expected == 0; });
        }
    };

    struct State
    {
        std::list<ActInfo> activities;
        std::map<ActivityId, std::list<ActInfo>::iterator> its;

        std::map<ActivityType, ActivitiesByType> activitiesByType;

        uint64_t filesLinked = 0, bytesLinked = 0;

        uint64_t corruptedPaths = 0, untrustedPaths = 0;

        size_t suspensions = 0;

        struct StatusReportState
        {
            static constexpr auto minInterval = std::chrono::seconds(1);

            /* a logger can be replaced while running,
               nix should not forget to report interrupts or report done twice. */
            struct Process
            {
                static inline std::atomic<bool> reported{false};
                static inline std::atomic<bool> exitReported{false};
                static inline std::atomic<bool> interrupted{false};
            };

            // stable across runs, so each run replaces the record left behind by the previous one
            static constexpr std::string_view id = "nix";

            std::string lastReport;
            std::optional<uint64_t> lastProgress;
            std::chrono::steady_clock::time_point lastTime;
            std::optional<ProgramState> lastState;
            bool pending = false;

            std::chrono::steady_clock::time_point retryAt() const
            {
                return lastTime + minInterval;
            }
        } statusReportState;

        bool active = true;
        bool haveUpdate = true;

        bool isPaused() const
        {
            return suspensions > 0;
        }
    };

    /** Helps avoid unnecessary redraws, see `redraw()` */
    Sync<std::string> lastOutput_;

    Sync<State> state_;

    std::thread updateThread;

    std::condition_variable quitCV, updateCV;

    bool printBuildLogs = false;
    bool isTTY;

    std::unique_ptr<InterruptCallback> interruptCallback, stopCallback, contCallback, winchCallback;

    using Process = State::StatusReportState::Process;

    void reportStatus(
        State::StatusReportState & sr,
        ProgramState st,
        std::string_view msg = "",
        std::optional<uint64_t> progress = {},
        std::optional<ProgramStatusKind> kind = {})
    {
        if (!isTTY)
            return;

        auto now = std::chrono::steady_clock::now();

        // send state and progress changes immediately, but defer message-only changes without building the report
        if (st == ProgramState::Working && sr.lastState == st && sr.lastProgress == progress && now < sr.retryAt()) {
            sr.pending = true;
            updateCV.notify_one();
            return;
        }

        auto report = makeProgramStatusReport(st, sr.id, msg, progress, kind);
        sr.pending = false;

        if (report == sr.lastReport)
            return;

        sr.lastReport = report;
        sr.lastState = st;
        sr.lastProgress = progress;
        sr.lastTime = now;
        Process::reported = true;
        writeToStderr(report);
    }

    void hideCursorIfNeeded() const
    {
        if (isTTY)
            writeToStderr("\e[?25l");
    }

    void unhideCursorIfNeeded() const
    {
        if (isTTY)
            writeToStderr("\e[?25h");
    }

public:

    ProgressBar(bool isTTY)
        : isTTY(isTTY)
        , interruptCallback(createInterruptCallback([&]() {
            Process::interrupted = true;
            /* Don't print the current activities, since we're about
               to abort them anyway. */
            pause(false);
            redraw("\rshutting down\e[K");
        }))
    {
        hideCursorIfNeeded();
        state_.lock()->active = isTTY;

        /* On Ctrl-Z, unhide the cursor before the process is
           stopped. */
        stopCallback = createSignalCallback(SignalType::Stop, [&]() {
            auto state(state_.lock());
            if (state->active && !state->isPaused())
                unhideCursorIfNeeded();
        });

        /* Redraw the progress bar when the process is resumed or the
           terminal size changes. */
        auto redrawCallback = [&]() {
            auto state(state_.lock());
            if (state->active && !state->isPaused()) {
                /* Force a redraw, since the new output may be
                   identical to the one cached by redraw(). */
                invalidateRedrawCache();
                hideCursorIfNeeded();
                update(*state);
            }
        };
        contCallback = createSignalCallback(SignalType::Cont, redrawCallback);
        winchCallback = createSignalCallback(SignalType::Winch, redrawCallback);

        updateThread = std::thread([&]() {
            auto state(state_.lock());
            auto nextWakeup = std::chrono::milliseconds::max();

            while (state->active) {
                if (!state->haveUpdate) {
                    auto delay = nextWakeup;

                    if (state->statusReportState.pending && !state->isPaused()) {
                        auto retryDelay = std::chrono::ceil<std::chrono::milliseconds>(
                            state->statusReportState.retryAt() - std::chrono::steady_clock::now());
                        delay = std::min(delay, std::max(retryDelay, std::chrono::milliseconds::zero()));
                    }

                    state.wait_for(updateCV, delay);
                }

                nextWakeup = draw(*state);
                state.wait_for(quitCV, std::chrono::milliseconds(50));
            }
        });
    }

    ~ProgressBar()
    {
        stop();
    }

    /* Called by destructor, can't be overridden */
    void stop() override final
    {
        {
            auto state(state_.lock());
            if (state->active) {
                state->active = false;

                if (state->statusReportState.lastState) {
                    state->statusReportState.lastReport = makeProgramStatusClearReport(state->statusReportState.id);
                    state->statusReportState.pending = false;
                    writeToStderr(state->statusReportState.lastReport);
                }

                clearProgressDisplay();
                unhideCursorIfNeeded();
                updateCV.notify_one();
                quitCV.notify_one();
            }
        }
        if (updateThread.joinable())
            updateThread.join();
    }

    void exited(int status) override
    {
        auto state(state_.lock());

        bool failed = status != 0 && !Process::interrupted;
        if ((Process::reported || failed) && !Process::exitReported.exchange(true)) {
            auto finalState = ProgramState::Error;
            auto msg = fmt("exited with status %d", status);

            if (status == 0) {
                finalState = ProgramState::Done;
                msg = "finished successfully";
            }

            if (Process::interrupted) {
                finalState = ProgramState::Idle;
                msg = "interrupted";
            }

            reportStatus(state->statusReportState, finalState, msg);
        }
    }

    void pause() override
    {
        pause(true);
    }

    void pause(bool showActivities)
    {
        auto state(state_.lock());
        state->suspensions++;
        if (state->suspensions > 1) {
            // already paused
            return;
        }

        if (state->active) {
            clearProgressDisplay();
            /* Show activities that were previously only shown on the
               progress bar. Otherwise the user won't know what's
               happening. */
            if (showActivities)
                for (auto & act : state->activities)
                    logActivity(*state, lvlNotice, act);
            unhideCursorIfNeeded();
        }
    }

    void resume() override
    {
        auto state(state_.lock());
        if (state->suspensions == 0) {
            log(lvlError, "nix::ProgressBar: resume() called without a matching preceding pause(). This is a bug.");
            return;
        } else {
            state->suspensions--;
        }
        if (state->suspensions == 0) {
            if (state->active) {
                clearProgressDisplay();
                hideCursorIfNeeded();
            }
            state->haveUpdate = true;
            updateCV.notify_one();
        }
    }

    bool isVerbose() override
    {
        return printBuildLogs;
    }

    void log(Verbosity lvl, std::string_view s) noexcept override
    {
        if (lvl > verbosity)
            return;
        auto state(state_.lock());
        log(*state, lvl, s);
    }

    void logEI(const ErrorInfo & ei) noexcept override
    {
        auto state(state_.lock());

        std::ostringstream oss;
        showErrorInfo(oss, ei, loggerSettings.showTrace.get());

        log(*state, ei.level, oss.view());
    }

    void log(State & state, Verbosity lvl, std::string_view s) noexcept
    {
        if (state.active) {
            invalidateRedrawCache();
            writeToStderr("\r\e[K" + filterANSIEscapes(s, !isTTY) + ANSI_NORMAL "\n");
            draw(state);
        } else {
            writeToStderr(filterANSIEscapes(s, !isTTY) + "\n");
        }
    }

    void logActivity(State & state, Verbosity lvl, ActInfo & act) noexcept
    {
        if (!act.logged && lvl <= verbosity && !act.s.empty() && act.type != actBuildWaiting) {
            log(state, lvl, act.s + "...");
            act.logged = true;
        }
    }

    std::list<ActInfo>::iterator addActivity(
        State & state, ActivityId act, Verbosity lvl, ActivityType type, std::string s, ActivityId parent) noexcept
    {
        state.activities.emplace_back(
            ActInfo{.s = std::move(s), .type = type, .parent = parent, .startTime = std::chrono::steady_clock::now()});
        auto i = std::prev(state.activities.end());
        state.its.emplace(act, i);
        state.activitiesByType[type].its.emplace(act, i);

        logActivity(state, lvl, *i);

        return i;
    }

    void startActivity(
        ActivityId act,
        Verbosity lvl,
        ActivityType type,
        const std::string & s,
        const Fields & fields,
        ActivityId parent) noexcept override
    {
        auto state(state_.lock());

        auto i = addActivity(*state, act, lvl, type, s, parent);

        if (type == actBuild) {
            auto name = storePathToNameWithoutDrvSuffix(getS(fields, 0));
            i->s = fmt("building " ANSI_BOLD "%s" ANSI_NORMAL, name);
            auto machineName = getS(fields, 1);
            if (machineName != "")
                i->s += fmt(" on " ANSI_BOLD "%s" ANSI_NORMAL, machineName);
            i->name = DrvName(name).name;
        }

        if (type == actSubstitute) {
            auto name = storePathToName(getS(fields, 0));
            auto sub = getS(fields, 1);
            i->s =
                fmt(hasPrefix(sub, "local") ? "copying " ANSI_BOLD "%s" ANSI_NORMAL " from %s"
                                            : "fetching " ANSI_BOLD "%s" ANSI_NORMAL " from %s",
                    name,
                    sub);
        }

        if (type == actPostBuildHook) {
            auto name = storePathToNameWithoutDrvSuffix(getS(fields, 0));
            i->s = fmt("post-build " ANSI_BOLD "%s" ANSI_NORMAL, name);
            i->name = DrvName(name).name;
        }

        if (type == actQueryPathInfo) {
            auto name = storePathToName(getS(fields, 0));
            i->s = fmt("querying " ANSI_BOLD "%s" ANSI_NORMAL " on %s", name, getS(fields, 1));
        }

        if ((type == actFileTransfer && hasAncestor(*state, actCopyPath, parent))
            || (type == actFileTransfer && hasAncestor(*state, actQueryPathInfo, parent))
            || (type == actCopyPath && hasAncestor(*state, actSubstitute, parent)))
            i->visible = false;

        update(*state);
    }

    void startActivity(
        ActivityId act,
        Verbosity lvl,
        std::string_view name,
        Metadata metadata,
        std::string_view s,
        ActivityId parent) noexcept override
    {
        auto state(state_.lock());

        auto i = addActivity(*state, act, lvl, actStringly, std::string(s), parent);

        if (name == "CollectGarbage") {
            i->gc.emplace();
            for (auto & [key, value] : metadata)
                if (key == "nix.gc.dry_run")
                    if (auto p = std::get_if<uint64_t>(&value.raw))
                        i->gc->dryRun = *p != 0;
        }

        update(*state);
    }

    /* Check whether an activity has an ancestor with the specified
       type. */
    bool hasAncestor(State & state, ActivityType type, ActivityId act)
    {
        while (act != 0) {
            auto i = state.its.find(act);
            if (i == state.its.end())
                break;
            if (i->second->type == type)
                return true;
            act = i->second->parent;
        }
        return false;
    }

    void stopActivity(ActivityId act) noexcept override
    {
        auto state(state_.lock());

        auto i = state->its.find(act);
        if (i != state->its.end()) {

            auto & actByType = state->activitiesByType[i->second->type];
            actByType.done += i->second->done;
            actByType.failed += i->second->failed;

            for (auto & j : i->second->expectedByType)
                state->activitiesByType[j.first].expected -= j.second;

            actByType.its.erase(act);
            state->activities.erase(i->second);
            state->its.erase(i);
        }

        update(*state);
    }

    void result(ActivityId act, ResultType type, const std::vector<Field> & fields) noexcept override
    {
        auto state(state_.lock());

        if (type == resFileLinked) {
            state->filesLinked++;
            state->bytesLinked += getI(fields, 0);
            update(*state);
        }

        else if (type == resBuildLogLine || type == resPostBuildLogLine) {
            auto lastLine = chomp(getS(fields, 0));
            auto i = state->its.find(act);
            assert(i != state->its.end());
            ActInfo info = *i->second;
            if (printBuildLogs) {
                auto suffix = "> ";
                if (type == resPostBuildLogLine) {
                    suffix = " (post)> ";
                }
                log(*state, lvlInfo, ANSI_FAINT + info.name.value_or("unnamed") + suffix + ANSI_NORMAL + lastLine);
            } else {
                state->activities.erase(i->second);
                info.lastLine = lastLine;
                state->activities.emplace_back(info);
                i->second = std::prev(state->activities.end());
                update(*state);
            }
        }

        else if (type == resUntrustedPath) {
            state->untrustedPaths++;
            update(*state);
        }

        else if (type == resCorruptedPath) {
            state->corruptedPaths++;
            update(*state);
        }

        else if (type == resSetPhase) {
            auto i = state->its.find(act);
            assert(i != state->its.end());
            i->second->phase = getS(fields, 0);
            update(*state);
        }

        else if (type == resProgress) {
            auto i = state->its.find(act);
            assert(i != state->its.end());
            ActInfo & actInfo = *i->second;
            actInfo.done = getI(fields, 0);
            actInfo.expected = getI(fields, 1);
            actInfo.running = getI(fields, 2);
            actInfo.failed = getI(fields, 3);
            update(*state);
        }

        else if (type == resSetExpected) {
            auto i = state->its.find(act);
            assert(i != state->its.end());
            ActInfo & actInfo = *i->second;
            auto type = (ActivityType) getI(fields, 0);
            auto & j = actInfo.expectedByType[type];
            state->activitiesByType[type].expected -= j;
            j = getI(fields, 1);
            state->activitiesByType[type].expected += j;
            update(*state);
        }

        else if (type == resFetchStatus) {
            auto i = state->its.find(act);
            assert(i != state->its.end());
            ActInfo & actInfo = *i->second;
            actInfo.lastLine = getS(fields, 0);
            update(*state);
        }
    }

    void result(ActivityId act, Metadata fields) noexcept override
    {
        auto state(state_.lock());

        auto i = state->its.find(act);
        if (i == state->its.end())
            return;

        if (auto & gc = i->second->gc) {
            for (auto & [key, value] : fields) {
                auto n = std::get_if<uint64_t>(&value.raw);
                if (!n)
                    continue;
                if (key == "nix.gc.alive_paths")
                    gc->alive = *n;
                else if (key == "nix.gc.deleted_paths" || key == "nix.gc.dead_paths")
                    gc->deleted = *n;
                else if (key == "nix.gc.freed_bytes")
                    gc->bytesFreed = *n;
            }
            gc->haveProgress = true;
            update(*state);
        }
    }

    void update(State & state) noexcept
    {
        state.haveUpdate = true;
        updateCV.notify_one();
    }

    /**
     * Redraw, if the output has changed.
     *
     * Excessive redrawing is noticeable on slow terminals, and it interferes
     * with text selection in some terminals, including libvte-based terminal
     * emulators.
     */
    void redraw(std::string newOutput) noexcept
    {
        auto lastOutput(lastOutput_.lock());
        if (newOutput != *lastOutput) {
            writeToStderr(newOutput);
            *lastOutput = std::move(newOutput);
        }
    }

    void invalidateRedrawCache()
    {
        *lastOutput_.lock() = "";
    }

    void clearProgressDisplay()
    {
        invalidateRedrawCache();
        writeToStderr("\r\e[K");
    }

    std::chrono::milliseconds draw(State & state) noexcept
    {
        auto nextWakeup = std::chrono::milliseconds::max();

        state.haveUpdate = false;
        if (state.isPaused() || !state.active)
            return nextWakeup;

        std::string line;

        std::string status = getStatus(state);
        if (!status.empty()) {
            line += '[';
            line += status;
            line += "]";
        }

        std::string statusMessage;
        auto now = std::chrono::steady_clock::now();

        if (!state.activities.empty()) {
            if (!status.empty())
                line += " ";
            auto i = state.activities.rbegin();

            while (i != state.activities.rend()) {
                if (i->visible && (!i->s.empty() || !i->lastLine.empty())) {
                    /* Don't show activities until some time has
                       passed, to avoid displaying very short
                       activities. */
                    auto delay = std::chrono::milliseconds(10);
                    if (i->startTime + delay < now)
                        break;
                    else
                        nextWakeup = std::min(
                            nextWakeup,
                            std::chrono::duration_cast<std::chrono::milliseconds>(delay - (now - i->startTime)));
                }
                ++i;
            }

            if (i != state.activities.rend()) {
                statusMessage = i->s;
                if (!i->phase.empty()) {
                    statusMessage += " (";
                    statusMessage += i->phase;
                    statusMessage += ")";
                }
                line += statusMessage;
                if (!i->lastLine.empty()) {
                    if (!i->s.empty())
                        line += ": ";
                    line += i->lastLine;
                }
            }
        }

        reportWorking(state, statusMessage, !line.empty());

        redraw("\r" + filterANSIEscapes(line, false, getWindowWidth()) + ANSI_NORMAL + "\e[K");

        return nextWakeup;
    }

    static bool hasProgressCounters(ActivityType type)
    {
        static constexpr std::array types{
            actBuilds,
            actBuild,
            actCopyPaths,
            actCopyPath,
            actSubstitute,
            actFileTransfer,
            actOptimiseStore,
            actVerifyPaths,
        };
        return std::ranges::find(types, type) != types.end();
    }

    static bool haveRunningCounters(State & state)
    {
        return std::ranges::any_of(state.activitiesByType, [](auto & entry) {
            return !entry.second.its.empty() && hasProgressCounters(entry.first);
        });
    }

    std::optional<uint64_t> getProgress(State & state) noexcept
    {
        double done = 0, expected = 0;

        for (auto & [type, activity] : state.activitiesByType) {
            uint64_t activityDone = activity.done, activityExpected = activity.done;

            for (auto & j : activity.its) {
                activityDone += j.second->done;
                activityExpected += j.second->expected;
            }

            activityExpected = std::max(activityExpected, activity.expected);

            if (activityExpected == 0)
                continue;

            // normalize byte counts to [0, 1], so they count as one activity
            if (type == actCopyPath || type == actFileTransfer) {
                if (activity.hasUnknownSize())
                    return {};

                done += static_cast<double>(std::min(activityDone, activityExpected)) / activityExpected;
                expected += 1;
            } else {
                done += activityDone;
                expected += activityExpected;
            }
        }

        if (expected == 0)
            return {};

        return std::min<uint64_t>(100, done * 100 / expected);
    }

    void reportWorking(State & state, std::string_view statusMessage, bool haveStatus)
    {
        if (haveStatus)
            // without running counters there's no progress to report
            reportStatus(
                state.statusReportState,
                ProgramState::Working,
                statusMessage,
                haveRunningCounters(state) ? getProgress(state) : std::nullopt);
        else
            // gaps between activities aren't idle, the final state is reported on exit
            state.statusReportState.pending = false;
    }

    std::string getStatus(State & state) noexcept
    {
        std::string res;

        auto renderActivity =
            [&] [[nodiscard]] (
                ActivityType type, const std::string & itemFmt, const std::string & numberFmt = "%d", double unit = 1) {
                auto & act = state.activitiesByType[type];
                uint64_t done = act.done, expected = act.done, running = 0, failed = act.failed;
                for (auto & j : act.its) {
                    done += j.second->done;
                    expected += j.second->expected;
                    running += j.second->running;
                    failed += j.second->failed;
                }

                expected = std::max(expected, act.expected);

                std::string s;

                if (running || done || expected || failed) {
                    if (running)
                        if (expected != 0)
                            s =
                                fmt(ANSI_BLUE + numberFmt + ANSI_NORMAL "/" ANSI_GREEN + numberFmt + ANSI_NORMAL "/"
                                        + numberFmt,
                                    running / unit,
                                    done / unit,
                                    expected / unit);
                        else
                            s =
                                fmt(ANSI_BLUE + numberFmt + ANSI_NORMAL "/" ANSI_GREEN + numberFmt + ANSI_NORMAL,
                                    running / unit,
                                    done / unit);
                    else if (expected != done)
                        if (expected != 0)
                            s = fmt(ANSI_GREEN + numberFmt + ANSI_NORMAL "/" + numberFmt, done / unit, expected / unit);
                        else
                            s = fmt(ANSI_GREEN + numberFmt + ANSI_NORMAL, done / unit);
                    else
                        s = fmt(done ? ANSI_GREEN + numberFmt + ANSI_NORMAL : numberFmt, done / unit);
                    s = fmt(itemFmt, s);

                    if (failed)
                        s += fmt(" (" ANSI_RED "%d failed" ANSI_NORMAL ")", failed / unit);
                }

                return s;
            };

        auto renderSizeActivity = [&] [[nodiscard]] (ActivityType type, const std::string & itemFmt = "%s") {
            auto & act = state.activitiesByType[type];
            uint64_t done = act.done, expected = act.done, running = 0, failed = act.failed;
            for (auto & j : act.its) {
                done += j.second->done;
                expected += j.second->expected;
                running += j.second->running;
                failed += j.second->failed;
            }

            expected = act.hasUnknownSize() ? 0 : std::max(expected, act.expected);

            std::optional<SizeUnit> commonUnit;
            std::string s;

            if (running || done || expected || failed) {
                if (running)
                    if (expected != 0) {
                        commonUnit = getCommonSizeUnit({(int64_t) running, (int64_t) done, (int64_t) expected});
                        s =
                            fmt(ANSI_BLUE "%s" ANSI_NORMAL "/" ANSI_GREEN "%s" ANSI_NORMAL "/%s",
                                commonUnit ? renderSizeWithoutUnit(running, *commonUnit) : renderSize(running),
                                commonUnit ? renderSizeWithoutUnit(done, *commonUnit) : renderSize(done),
                                commonUnit ? renderSizeWithoutUnit(expected, *commonUnit) : renderSize(expected));
                    } else {
                        commonUnit = getCommonSizeUnit({(int64_t) running, (int64_t) done});
                        s =
                            fmt(ANSI_BLUE "%s" ANSI_NORMAL "/" ANSI_GREEN "%s" ANSI_NORMAL,
                                commonUnit ? renderSizeWithoutUnit(running, *commonUnit) : renderSize(running),
                                commonUnit ? renderSizeWithoutUnit(done, *commonUnit) : renderSize(done));
                    }
                else if (expected != done)
                    if (expected != 0) {
                        commonUnit = getCommonSizeUnit({(int64_t) done, (int64_t) expected});
                        s =
                            fmt(ANSI_GREEN "%s" ANSI_NORMAL "/%s",
                                commonUnit ? renderSizeWithoutUnit(done, *commonUnit) : renderSize(done),
                                commonUnit ? renderSizeWithoutUnit(expected, *commonUnit) : renderSize(expected));
                    } else {
                        commonUnit = getSizeUnit(done);
                        s = fmt(ANSI_GREEN "%s" ANSI_NORMAL, renderSizeWithoutUnit(done, *commonUnit));
                    }
                else {
                    commonUnit = getSizeUnit(done);
                    s = fmt(done ? ANSI_GREEN "%s" ANSI_NORMAL : "%s", renderSizeWithoutUnit(done, *commonUnit));
                }

                if (commonUnit)
                    s = fmt("%s %siB", s, getSizeUnitSuffix(*commonUnit));

                s = fmt(itemFmt, s);

                if (failed)
                    s += fmt(" (" ANSI_RED "%s failed" ANSI_NORMAL ")", renderSize(failed));
            }

            return s;
        };

        auto maybeAppendToResult = [&](std::string_view s) {
            if (s.empty())
                return;
            if (!res.empty())
                res += ", ";
            res += s;
        };

        auto showActivity =
            [&](ActivityType type, const std::string & itemFmt, const std::string & numberFmt = "%d", double unit = 1) {
                maybeAppendToResult(renderActivity(type, itemFmt, numberFmt, unit));
            };

        showActivity(actBuilds, "%s built");

        auto s1 = renderActivity(actCopyPaths, "%s copied");
        auto s2 = renderSizeActivity(actCopyPath);

        if (!s1.empty() || !s2.empty()) {
            if (!res.empty())
                res += ", ";
            if (s1.empty())
                res += "0 copied";
            else
                res += s1;
            if (!s2.empty()) {
                res += " (";
                res += s2;
                res += ')';
            }
        }

        maybeAppendToResult(renderSizeActivity(actFileTransfer, "%s DL"));

        {
            auto s = renderActivity(actOptimiseStore, "%s paths optimised");
            if (s != "") {
                s += fmt(", %s / %d inodes freed", renderSize(state.bytesLinked), state.filesLinked);
                if (!res.empty())
                    res += ", ";
                res += s;
            }
        }

        for (auto & [_, i] : state.activitiesByType[actStringly].its) {
            if (!i->gc || !i->gc->haveProgress)
                continue;
            auto & gc = *i->gc;
            if (gc.dryRun)
                maybeAppendToResult(fmt("%d paths alive, %d paths dead", gc.alive, gc.deleted));
            else
                maybeAppendToResult(
                    fmt("%d paths alive, %d paths deleted, %s freed", gc.alive, gc.deleted, renderSize(gc.bytesFreed)));
        }

        // FIXME: don't show "done" paths in green.
        showActivity(actVerifyPaths, "%s paths verified");

        if (state.corruptedPaths) {
            if (!res.empty())
                res += ", ";
            res += fmt(ANSI_RED "%d corrupted" ANSI_NORMAL, state.corruptedPaths);
        }

        if (state.untrustedPaths) {
            if (!res.empty())
                res += ", ";
            res += fmt(ANSI_RED "%d untrusted" ANSI_NORMAL, state.untrustedPaths);
        }

        return res;
    }

    void writeToStdout(std::string_view s) override
    {
        auto state(state_.lock());
        if (state->active) {
            invalidateRedrawCache();
            std::cerr << "\r\e[K";
            Logger::writeToStdout(s);
            draw(*state);
        } else {
            Logger::writeToStdout(s);
        }
    }

    std::optional<char> ask(std::string_view msg) override
    {
        auto state(state_.lock());
        if (!state->active)
            return {};
        invalidateRedrawCache();
        std::cerr << fmt("\r\e[K%s ", msg);
        unhideCursorIfNeeded();
        reportStatus(state->statusReportState, ProgramState::Blocked, msg, {}, ProgramStatusKind::Permission);
        auto s = trim(readLine(getStandardInput(), true));
        hideCursorIfNeeded();
        draw(*state);
        if (state->statusReportState.lastState == ProgramState::Blocked)
            reportStatus(state->statusReportState, ProgramState::Working);
        if (s.size() != 1)
            return {};
        return s[0];
    }

    void setPrintBuildLogs(bool printBuildLogs) override
    {
        this->printBuildLogs = printBuildLogs;
    }
};

} // namespace

std::unique_ptr<Logger> makeProgressBar()
{
    return std::make_unique<ProgressBar>(isTTY());
}

} // namespace nix
