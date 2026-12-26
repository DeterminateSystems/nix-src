#pragma once
///@file

#include <filesystem>
#include <memory>
#include <optional>
#include <vector>
#include <sys/types.h>

namespace nix {

struct LocalSettings;

struct UserLock
{
    virtual ~UserLock();

    /**
     * Get the first and last UID.
     */
    std::pair<uid_t, uid_t> getUIDRange()
    {
        auto first = getUID();
        return {first, first + getUIDCount() - 1};
    }

    /**
     * Get the first UID.
     */
    virtual uid_t getUID() = 0;

    virtual uid_t getUIDCount() = 0;

    virtual gid_t getGID() = 0;

    virtual std::vector<gid_t> getSupplementaryGIDs() = 0;

    /**
     * If the build has a private GID (i.e. `getGID()` is not the GID
     * of `build-users-group`), the GID of `build-users-group`. The
     * sandbox makes the builder a member of this group, so that the
     * builder can access files owned by it (e.g. in
     * `extra-sandbox-paths`).
     */
    virtual std::optional<gid_t> getBuildUsersGID()
    {
        return std::nullopt;
    }
};

/**
 * Acquire a user lock for a UID range of size `nrIds`. Note that this
 * may return nullptr if no user is available.
 */
std::unique_ptr<UserLock> acquireUserLock(
    const std::filesystem::path & stateDir, const LocalSettings & localSettings, uid_t nrIds, bool useUserNamespace);

bool useBuildUsers(const LocalSettings &);

} // namespace nix
