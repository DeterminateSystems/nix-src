#pragma once
///@file
#include "nix/store/config.hh"

#if NIX_WITH_GCS_AUTH

#  include "nix/store/filetransfer.hh"
#  include "nix/util/error.hh"
#  include "nix/util/ref.hh"

#  include <chrono>
#  include <filesystem>
#  include <functional>
#  include <future>
#  include <optional>
#  include <span>
#  include <string>

#  include <nlohmann/json_fwd.hpp>

namespace nix {

/**
 * OAuth2 access token for Google Cloud APIs.
 *
 * Unlike AWS SigV4 (key id + secret signed per request), GCP uses a
 * short-lived bearer token sent verbatim in `Authorization: Bearer <token>`.
 * Tokens typically expire after one hour and must be refreshed.
 */
struct GcpCredentials
{
    std::string accessToken;
    /** When the token should be considered expired (with safety margin already applied). */
    std::chrono::steady_clock::time_point expiresAt;
};

MakeError(GcpAuthError, Error);

/**
 * Build the default Application Default Credentials chain:
 *
 *  1. `$GOOGLE_APPLICATION_CREDENTIALS` → service-account, authorized-user,
 *     external-account (workload identity federation), or
 *     impersonated-service-account JSON
 *  2. `$CLOUDSDK_CONFIG/application_default_credentials.json`, else
 * `~/.config/gcloud/application_default_credentials.json`
 *  3. GCE/GKE metadata server (`metadata.google.internal`, or `$GCE_METADATA_HOST` / `$GCE_METADATA_ROOT`)
 *
 * Tokens are cached and refreshed when close to expiry. At most one
 * attempt to obtain a token is in flight at any time, shared by all
 * callers. `refreshToken()` runs it on a thread owned by the provider.
 * If no credentials can be obtained (e.g. outside GCP without an ADC
 * file, or because of a broken ADC file, which is reported as a
 * warning), the provider yields no token, and caches that for a while.
 */
ref<BearerTokenProvider> makeGcpCredentialsProvider();

/**
 * Implementation details exposed for unit testing only.
 * Not part of the stable API; may change without notice.
 */
namespace gcp_detail {

/** RFC 4648 §5 base64url without padding (JWT encoding). */
std::string base64url(std::span<const std::byte> bytes);
std::string base64url(std::string_view s);

/** RSASSA-PKCS1-v1_5-SHA256 signature over `payload`. Throws GcpAuthError on bad keys. */
std::string signRS256(const std::string & privateKeyPem, std::string_view payload);

/** Build the unsigned JWT (`header.claims`, both base64url) for a service-account assertion requesting `scope`. */
std::string buildServiceAccountJwtSigningInput(
    std::string_view clientEmail, std::string_view tokenUri, long iat, long exp, std::string_view scope);

/** Parse `{"access_token":..., "expires_in":...}` from a token endpoint. */
GcpCredentials parseTokenResponse(const std::string & body);

/**
 * Parse the RFC 3339 UTC `expireTime` of an impersonation response
 * (e.g. `2014-10-02T15:01:23Z`), or return `std::nullopt` if it's malformed.
 */
std::optional<std::chrono::system_clock::time_point> parseExpireTime(const std::string & s);

/**
 * A provider with the caching and refresh logic of
 * `makeGcpCredentialsProvider()`, but which obtains tokens by calling
 * `resolve` instead of the ADC chain.
 */
ref<BearerTokenProvider> makeGcpCredentialsProvider(std::function<std::optional<GcpCredentials>()> resolve);

/** Locate the ADC JSON file from env vars / well-known path. */
std::optional<std::filesystem::path> findAdcFile();

/** The metadata server's host: `$GCE_METADATA_HOST`, `$GCE_METADATA_ROOT` or `metadata.google.internal`. */
std::string metadataHost();

/**
 * Obtain a token using the ADC file at `path`. Throws GcpAuthError if
 * the file is unreadable or malformed, or the token exchange fails.
 */
std::optional<GcpCredentials> fileCredentials(FileTransfer & ft, const std::filesystem::path & path);

/**
 * Extract a workload-identity subject token from a `credential_source` payload
 * `raw` per its optional `format` (`text` verbatim, or a field of a `json`
 * document).
 *
 * Throws GcpAuthError on a malformed format spec or payload.
 */
std::string extractSubjectToken(const std::string & raw, const nlohmann::json & format);

} // namespace gcp_detail

} // namespace nix

#endif
