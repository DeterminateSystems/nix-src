#pragma once
///@file
#include "nix/util/url.hh"

#include <optional>
#include <string>
#include <vector>

namespace nix {

/**
 * Parsed Google Cloud Storage `gs://` URL.
 *
 * We deliberately support no custom endpoint, neither in the URL nor
 * as a store setting: bearer tokens are host-independent, so a
 * URL-supplied endpoint would let e.g. `fetchurl` or a flake's
 * substituter exfiltrate the caller's token.
 */
struct ParsedGCSURL
{
    std::string bucket;
    /**
     * @see ParsedURL::path. This is a vector for the same reason.
     * Unlike ParsedURL::path this doesn't include the leading empty segment,
     * since the bucket name is necessary.
     */
    std::vector<std::string> key;
    /** Billing project for requester-pays buckets (sent as `x-goog-user-project`). */
    std::optional<std::string> userProject;
    /** Object generation (GCS object versioning), passed through as a query parameter. */
    std::optional<std::string> generation;

    static ParsedGCSURL parse(const ParsedURL & uri);

    /**
     * Convert to an HTTPS URL against the GCS XML API at
     * `https://storage.googleapis.com`.
     */
    ParsedURL toHttpsUrl() const;

    auto operator<=>(const ParsedGCSURL & other) const = default;
};

} // namespace nix
