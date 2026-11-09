#pragma once
///@file

#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <filesystem>

#include "nix/util/types.hh"
#include "nix/util/canon-path.hh"

namespace nix::linux {

std::optional<std::filesystem::path> getCgroupFS();

StringMap getCgroups(const std::filesystem::path & cgroupFile);

struct CgroupStats
{
    std::optional<std::chrono::microseconds> cpuUser, cpuSystem;

    /**
     * Resident memory (anonymous + mapped file pages) in bytes.
     */
    std::optional<uint64_t> memory;

    /**
     * Cgroup statistics keyed by name: `memoryPeak`, `memorySwapPeak`, `ioReadBytes`, `ioWriteBytes`,
     * `oomKilledProcessCount`. A statistic is absent when the kernel lacks that file or can't parse it.
     */
    std::map<std::string, uint64_t> resourceUsageByStatisticName;
};

/**
 * Read statistics from the given cgroup.
 */
CgroupStats getCgroupStats(const std::filesystem::path & cgroup);

/**
 * Destroy the cgroup denoted by 'path'. The postcondition is that
 * 'path' does not exist, and thus any processes in the cgroup have
 * been killed. Also return statistics from the cgroup just before
 * destruction.
 */
CgroupStats destroyCgroup(const std::filesystem::path & cgroup);

CanonPath getCurrentCgroup();

/**
 * Get the cgroup that should be used as the parent when creating new
 * sub-cgroups. The first time this is called, the current cgroup will be
 * returned, and then all subsequent calls will return the original cgroup.
 */
CanonPath getRootCgroup();

/**
 * Get the PIDs of all processes in the given cgroup.
 */
std::set<pid_t> getPidsInCgroup(const std::filesystem::path & cgroup);

/**
 * Make `getRootCgroup()` return `cgroup`. A process that does not start
 * in the root cgroup, such as a daemon worker, calls this before
 * anything calls `getRootCgroup()`. It is not synchronised.
 */
void setRootCgroup(CanonPath cgroup);

/**
 * Enable the controllers that build cgroups use for statistics (cpu,
 * memory, io and pids, if available) for the children of the given
 * cgroup. This fails with `EBUSY` if the cgroup contains processes.
 */
void enableCgroupControllers(const std::filesystem::path & cgroup);

/**
 * Whether systemd delegated the given cgroup (`Delegate=` in the unit).
 */
bool isCgroupDelegated(const std::filesystem::path & cgroup);

/**
 * If we are running in a cgroup that systemd delegated to us, make sure
 * that all processes in it are in the leaf cgroup `leaf`, so that the
 * delegated cgroup can enable controllers, and return the delegated
 * cgroup. With `DelegateSubgroup=leaf`, systemd already started us
 * there. Returns `std::nullopt` if we are not in a delegated cgroup.
 */
std::optional<CanonPath> enterDelegatedSubgroup(std::string_view leaf);

} // namespace nix::linux
