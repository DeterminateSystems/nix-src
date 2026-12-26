#include "nix/util/cgroup.hh"
#include "nix/util/signals.hh"
#include "nix/util/util.hh"
#include "nix/util/file-system.hh"
#include "nix/util/finally.hh"
#include "nix/util/system-error.hh"

#include <boost/unordered/unordered_flat_set.hpp>
#include <chrono>
#include <cmath>
#include <regex>
#include <thread>

#include <dirent.h>
#include <mntent.h>
#include <sys/stat.h>
#include <sys/xattr.h>

namespace nix::linux {

std::optional<std::filesystem::path> getCgroupFS()
{
    static auto res = [&]() -> std::optional<std::filesystem::path> {
        auto fp = fopen("/proc/mounts", "r");
        if (!fp)
            return std::nullopt;
        Finally delFP = [&]() { fclose(fp); };
        while (auto ent = getmntent(fp))
            if (std::string_view(ent->mnt_type) == "cgroup2")
                return ent->mnt_dir;

        return std::nullopt;
    }();
    return res;
}

// FIXME: obsolete, check for cgroup2
StringMap getCgroups(const std::filesystem::path & cgroupFile)
{
    StringMap cgroups;

    for (auto & line : tokenizeString<std::vector<std::string>>(readFile(cgroupFile), "\n")) {
        static std::regex regex("([0-9]+):([^:]*):(.*)");
        std::smatch match;
        if (!std::regex_match(line, match, regex))
            throw Error("invalid line '%s' in %s", line, PathFmt(cgroupFile));

        std::string name = hasPrefix(std::string(match[2]), "name=") ? std::string(match[2], 5) : match[2];
        cgroups.insert_or_assign(name, match[3]);
    }

    return cgroups;
}

static std::optional<std::string> readCgroupFile(const std::filesystem::path & path)
{
    if (!pathExists(path))
        return std::nullopt;
    try {
        return readFile(path);
    } catch (SystemError & e) {
        debug("Can't read file %s in cgroup: %s", PathFmt(path), e.what());
        return std::nullopt;
    }
}

/* See the `Format` section in the kernel documentation for cgroup v2 for `flat keyed` files and
   `nested keyed` files. */
static std::optional<uint64_t> getFlatKeyedValue(std::string_view contents, std::string_view key)
{
    for (auto & line : tokenizeString<std::vector<std::string>>(contents, "\n")) {
        auto fields = tokenizeString<std::vector<std::string>>(line);
        if (fields.size() == 2 && fields[0] == key)
            return string2Int<uint64_t>(fields[1]);
    }
    return std::nullopt;
}

static uint64_t sumNestedKeyedValues(std::string_view contents, std::string_view key)
{
    auto prefix = std::string(key) + "=";
    uint64_t sum = 0;
    for (auto & field : tokenizeString<std::vector<std::string>>(contents))
        if (hasPrefix(field, prefix))
            if (auto n = string2Int<uint64_t>(field.substr(prefix.size())))
                sum += *n;
    return sum;
}

CgroupStats getCgroupStats(const std::filesystem::path & cgroup)
{
    CgroupStats stats;

    if (auto cpuStat = readCgroupFile(cgroup / "cpu.stat")) {
        auto toMicroseconds = [](uint64_t n) { return std::chrono::microseconds(n); };
        stats.cpuUser = getFlatKeyedValue(*cpuStat, "user_usec").transform(toMicroseconds);
        stats.cpuSystem = getFlatKeyedValue(*cpuStat, "system_usec").transform(toMicroseconds);
    }

    /* Compute the cgroup equivalent of RSS, i.e. anonymous memory plus page cache pages that are mapped into a
       process. This counts each page only once, unlike summing the RSS of the processes in the cgroup. We don't use
       memory.current because that includes all page cache charged to the cgroup (e.g. files read or written by the
       build), which can dwarf the memory actually used by the processes. Note that pages charged to another
       cgroup (e.g. shared libraries first loaded elsewhere) are not counted. */
    auto memstatPath = cgroup / "memory.stat";

    if (pathExists(memstatPath)) {
        std::optional<uint64_t> anon, fileMapped;
        for (auto & line : tokenizeString<std::vector<std::string>>(readFile(memstatPath), "\n")) {
            std::string_view anonPrefix = "anon ";
            if (hasPrefix(line, anonPrefix))
                anon = string2Int<uint64_t>(line.substr(anonPrefix.size()));

            std::string_view fileMappedPrefix = "file_mapped ";
            if (hasPrefix(line, fileMappedPrefix))
                fileMapped = string2Int<uint64_t>(line.substr(fileMappedPrefix.size()));
        }
        if (anon && fileMapped)
            stats.memory = *anon + *fileMapped;
    }

    auto & usage = stats.resourceUsageByStatisticName;

    for (auto [file, name] : {std::pair{"memory.peak", "memoryPeak"}, std::pair{"memory.swap.peak", "memorySwapPeak"}})
        if (auto contents = readCgroupFile(cgroup / file))
            if (auto value = string2Int<uint64_t>(trim(*contents)))
                usage.insert_or_assign(name, *value);

    if (auto ioStat = readCgroupFile(cgroup / "io.stat")) {
        usage.insert_or_assign("ioReadBytes", sumNestedKeyedValues(*ioStat, "rbytes"));
        usage.insert_or_assign("ioWriteBytes", sumNestedKeyedValues(*ioStat, "wbytes"));
    }

    if (auto memoryEvents = readCgroupFile(cgroup / "memory.events"))
        if (auto value = getFlatKeyedValue(*memoryEvents, "oom_kill"))
            usage.insert_or_assign("oomKilledProcessCount", *value);

    return stats;
}

static CgroupStats destroyCgroup(const std::filesystem::path & cgroup, bool returnStats)
{
    if (!pathExists(cgroup))
        return {};

    auto procsFile = cgroup / "cgroup.procs";

    if (!pathExists(procsFile))
        throw Error("%s is not a cgroup", PathFmt(cgroup));

    /* Use the fast way to kill every process in a cgroup, if
       available. */
    auto killFile = cgroup / "cgroup.kill";
    if (pathExists(killFile))
        writeFile(killFile, "1");

    /* Otherwise, manually kill every process in the subcgroups and
       this cgroup. */
    for (auto & entry : DirectoryIterator{cgroup}) {
        checkInterrupt();
        if (entry.symlink_status().type() != std::filesystem::file_type::directory)
            continue;
        destroyCgroup(cgroup / entry.path().filename(), false);
    }

    int round = 1;

    boost::unordered_flat_set<pid_t> pidsShown;

    while (true) {
        auto pids = tokenizeString<std::vector<std::string>>(readFile(procsFile));

        if (pids.empty())
            break;

        if (round > 20)
            throw Error("cannot kill cgroup %s", PathFmt(cgroup));

        for (auto & pid_s : pids) {
            pid_t pid;
            if (auto o = string2Int<pid_t>(pid_s))
                pid = *o;
            else
                throw Error("invalid pid '%s'", pid);
            if (pidsShown.insert(pid).second) {
                try {
                    auto cmdline = readFile(fmt("/proc/%d/cmdline", pid));
                    using namespace std::string_literals;
                    warn("killing stray builder process %d (%s)...", pid, trim(replaceStrings(cmdline, "\0"s, " ")));
                } catch (SystemError &) {
                }
            }
            // FIXME: pid wraparound
            if (kill(pid, SIGKILL) == -1 && errno != ESRCH)
                throw SysError("killing member %d of cgroup %s", pid, PathFmt(cgroup));
        }

        auto sleep = std::chrono::milliseconds((int) std::pow(2.0, std::min(round, 10)));
        if (sleep.count() > 100)
            printError("waiting for %d ms for cgroup %s to become empty", sleep.count(), PathFmt(cgroup));
        std::this_thread::sleep_for(sleep);
        round++;
    }

    CgroupStats stats;
    if (returnStats)
        stats = getCgroupStats(cgroup);

    if (rmdir(cgroup.c_str()) == -1)
        throw SysError("deleting cgroup %s", PathFmt(cgroup));

    return stats;
}

CgroupStats destroyCgroup(const std::filesystem::path & cgroup)
{
    return destroyCgroup(cgroup, true);
}

CanonPath getCurrentCgroup()
{
    auto cgroupFS = getCgroupFS();
    if (!cgroupFS)
        throw Error("cannot determine the cgroups file system");

    auto ourCgroups = getCgroups("/proc/self/cgroup");
    auto ourCgroup = ourCgroups[""];
    if (ourCgroup == "")
        throw Error("cannot determine cgroup name from /proc/self/cgroup");
    return CanonPath{ourCgroup};
}

static std::optional<CanonPath> rootCgroupOverride;

CanonPath getRootCgroup()
{
    if (rootCgroupOverride)
        return *rootCgroupOverride;
    static auto rootCgroup = getCurrentCgroup();
    return rootCgroup;
}

std::set<pid_t> getPidsInCgroup(const std::filesystem::path & cgroup)
{
    if (!pathExists(cgroup))
        return {};

    auto procsFile = cgroup / "cgroup.procs";

    std::set<pid_t> result;

    for (auto & pidStr : tokenizeString<std::vector<std::string>>(readFile(procsFile))) {
        if (auto o = string2Int<pid_t>(pidStr))
            result.insert(*o);
        else
            throw Error("invalid PID '%s'", pidStr);
    }

    return result;
}

void setRootCgroup(CanonPath cgroup)
{
    rootCgroupOverride = std::move(cgroup);
}

void enableCgroupControllers(const std::filesystem::path & cgroup)
{
    auto available = tokenizeString<StringSet>(readFile(cgroup / "cgroup.controllers"));
    Strings enable;
    for (auto & c : {"cpu", "memory", "io", "pids"})
        if (available.count(c))
            enable.push_back(fmt("+%s", c));
    if (!enable.empty())
        writeFile(cgroup / "cgroup.subtree_control", concatStringsSep(" ", enable));
}

bool isCgroupDelegated(const std::filesystem::path & cgroup)
{
    /* systemd sets these extended attributes on the cgroup of a unit
       with `Delegate=`. Reading `trusted.*` requires CAP_SYS_ADMIN, so
       also check `user.delegate` (set since systemd 251). */
    for (auto name : {"trusted.delegate", "user.delegate"}) {
        char value[8];
        auto n = getxattr(cgroup.c_str(), name, value, sizeof(value));
        if (n > 0 && value[0] == '1')
            return true;
    }
    return false;
}

std::optional<CanonPath> enterDelegatedSubgroup(std::string_view leaf)
{
    auto cgroupFS = getCgroupFS();
    if (!cgroupFS)
        return std::nullopt;

    auto current = getCurrentCgroup();

    /* With `DelegateSubgroup=`, systemd starts us in a leaf of the
       delegated cgroup. */
    if (auto parent = current.parent(); parent && isCgroupDelegated(*cgroupFS / parent->rel()))
        return *parent;

    auto currentPath = *cgroupFS / current.rel();
    if (!isCgroupDelegated(currentPath))
        return std::nullopt;

    /* Without it (e.g. systemd < 254), we're in the delegated cgroup
       itself. Move all of its processes into a leaf: they're ours (such
       as a crash handler), and the delegated cgroup can only enable
       controllers once it contains no processes. */
    auto leafPath = currentPath / leaf;
    if (mkdir(leafPath.c_str(), 0755) != 0 && errno != EEXIST)
        throw SysError("creating cgroup %s", PathFmt(leafPath));
    for (auto pid : getPidsInCgroup(currentPath)) {
        try {
            writeFile(leafPath / "cgroup.procs", fmt("%d", pid));
        } catch (SystemError & e) {
            /* The process may have exited in the meantime. */
            if (!e.is(std::errc::no_such_process))
                throw;
        }
    }

    return current;
}

} // namespace nix::linux
