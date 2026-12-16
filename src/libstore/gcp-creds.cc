#include "nix/store/gcp-creds.hh"

#if NIX_WITH_GCS_AUTH

#  include "nix/store/filetransfer.hh"
#  include "nix/util/base-n.hh"
#  include "nix/util/deleter.hh"
#  include "nix/util/environment-variables.hh"
#  include "nix/util/file-system.hh"
#  include "nix/util/logging.hh"
#  include "nix/util/sync.hh"
#  include "nix/util/url.hh"
#  include "nix/util/users.hh"
#  ifdef _WIN32
#    include "nix/util/windows-known-folders.hh"
#  endif

#  include <nlohmann/json.hpp>
#  include <openssl/err.h>
#  include <openssl/evp.h>
#  include <openssl/pem.h>

#  include <algorithm>
#  include <chrono>
#  include <cstdio>
#  include <thread>

namespace nix {

void GcpAuthError::anchor() {}

/* Refresh tokens this long before their nominal expiry.
 * A request started just before expiry doesn't race with revocation on the server side.
 */
static constexpr auto kExpirySlack = std::chrono::seconds{225};
static constexpr auto kMinCacheLifetime = std::chrono::seconds{30};

static constexpr std::string_view kOauthScope = "https://www.googleapis.com/auth/devstorage.read_write";
static constexpr std::string_view kCloudPlatformScope = "https://www.googleapis.com/auth/cloud-platform";
static constexpr std::string_view kDefaultTokenUri = "https://oauth2.googleapis.com/token";
static constexpr std::string_view kMetadataHost = "metadata.google.internal";
static constexpr std::string_view kMetadataTokenPath = "/computeMetadata/v1/instance/service-accounts/default/token";

namespace gcp_detail {

/* Accessors for the JSON in credential files and token responses.
 * Unlike `nlohmann::json::value()`, a value of the wrong type is a
 * `GcpAuthError` naming the field rather than a JSON library exception.
 * Values are never included in the message, since they may be secrets.
 * `what` describes the object, e.g. "authorized_user credentials".
 */

static const nlohmann::json * optionalField(const nlohmann::json & j, std::string_view what, const char * key)
{
    if (!j.is_object())
        throw GcpAuthError("%s is not a JSON object", what);
    auto i = j.find(key);
    return i == j.end() || i->is_null() ? nullptr : &*i;
}

static std::optional<std::string> optionalString(const nlohmann::json & j, std::string_view what, const char * key)
{
    auto v = optionalField(j, what, key);
    if (!v)
        return std::nullopt;
    if (!v->is_string())
        throw GcpAuthError("%s field '%s' is not a string", what, key);
    return v->get<std::string>();
}

static std::string requireString(const nlohmann::json & j, std::string_view what, const char * key)
{
    auto v = optionalString(j, what, key);
    if (!v)
        throw GcpAuthError("%s missing '%s'", what, key);
    if (v->empty())
        throw GcpAuthError("%s field '%s' is empty", what, key);
    return *v;
}

static std::optional<int64_t> optionalInteger(const nlohmann::json & j, std::string_view what, const char * key)
{
    auto v = optionalField(j, what, key);
    if (!v)
        return std::nullopt;
    if (!v->is_number_integer())
        throw GcpAuthError("%s field '%s' is not an integer", what, key);
    return v->get<int64_t>();
}

std::string base64url(std::span<const std::byte> bytes)
{
    auto s = base64::encode(bytes);
    for (auto & c : s) {
        if (c == '+')
            c = '-';
        else if (c == '/')
            c = '_';
    }
    while (!s.empty() && s.back() == '=')
        s.pop_back();
    return s;
}

std::string base64url(std::string_view s)
{
    return base64url(std::span{reinterpret_cast<const std::byte *>(s.data()), s.size()});
}

[[noreturn]] static void throwOpenSSLError(std::string_view what)
{
    auto code = ERR_get_error();
    char buf[256];
    ERR_error_string_n(code, buf, sizeof(buf));
    throw GcpAuthError("OpenSSL error while %s: %s", what, buf);
}

std::string signRS256(const std::string & privateKeyPem, std::string_view payload)
{
    std::unique_ptr<BIO, Deleter<BIO_free>> bio(
        BIO_new_mem_buf(privateKeyPem.data(), static_cast<int>(privateKeyPem.size())));
    if (!bio)
        throwOpenSSLError("allocating BIO for private key");

    std::unique_ptr<EVP_PKEY, Deleter<EVP_PKEY_free>> pkey(
        PEM_read_bio_PrivateKey(bio.get(), nullptr, nullptr, nullptr));
    if (!pkey)
        throwOpenSSLError("parsing PEM private key");

    std::unique_ptr<EVP_MD_CTX, Deleter<EVP_MD_CTX_free>> ctx(EVP_MD_CTX_new());
    if (!ctx)
        throwOpenSSLError("allocating EVP_MD_CTX");

    if (EVP_DigestSignInit(ctx.get(), nullptr, EVP_sha256(), nullptr, pkey.get()) != 1)
        throwOpenSSLError("EVP_DigestSignInit");
    if (EVP_DigestSignUpdate(ctx.get(), payload.data(), payload.size()) != 1)
        throwOpenSSLError("EVP_DigestSignUpdate");

    size_t sigLen = 0;
    if (EVP_DigestSignFinal(ctx.get(), nullptr, &sigLen) != 1)
        throwOpenSSLError("EVP_DigestSignFinal (sizing)");
    std::string sig(sigLen, '\0');
    if (EVP_DigestSignFinal(ctx.get(), reinterpret_cast<unsigned char *>(sig.data()), &sigLen) != 1)
        throwOpenSSLError("EVP_DigestSignFinal");
    sig.resize(sigLen);
    return sig;
}

std::string buildServiceAccountJwtSigningInput(
    std::string_view clientEmail, std::string_view tokenUri, long iat, long exp, std::string_view scope)
{
    nlohmann::json header = {{"alg", "RS256"}, {"typ", "JWT"}};
    nlohmann::json claims = {
        {"iss", clientEmail},
        {"scope", std::string{scope}},
        {"aud", tokenUri},
        {"iat", iat},
        {"exp", exp},
    };
    return base64url(header.dump()) + "." + base64url(claims.dump());
}

GcpCredentials parseTokenResponse(const std::string & body)
{
    nlohmann::json j;
    try {
        j = nlohmann::json::parse(body);
    } catch (nlohmann::json::exception & e) {
        throw GcpAuthError("GCP token endpoint returned invalid JSON: %s", e.what());
    }
    constexpr std::string_view what = "GCP token endpoint response";
    auto token = optionalString(j, what, "access_token");
    if (!token || token->empty()) {
        debug("GCP token endpoint response: %s", body);
        throw GcpAuthError("%s missing 'access_token'", what);
    }
    auto expiresIn = std::chrono::seconds(optionalInteger(j, what, "expires_in").value_or(3600));
    auto now = std::chrono::steady_clock::now();
    return GcpCredentials{
        .accessToken = std::move(*token),
        .expiresAt = std::max(now + expiresIn - kExpirySlack, now + kMinCacheLifetime),
    };
}

std::optional<std::chrono::system_clock::time_point> parseExpireTime(const std::string & s)
{
    /* std::chrono::parse is not yet in Apple libc++, so parse by hand.
       Fractional seconds are ignored. The calendar types do the
       conversion portably (unlike timegm(), which MinGW lacks). */
    int y, mo, d, h, mi, sec;
    if (std::sscanf(s.c_str(), "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &sec) != 6)
        return std::nullopt;
    using namespace std::chrono;
    year_month_day date{year{y}, month{static_cast<unsigned>(mo)}, day{static_cast<unsigned>(d)}};
    if (!date.ok() || h < 0 || h > 23 || mi < 0 || mi > 59 || sec < 0 || sec > 60)
        return std::nullopt;
    return sys_days{date} + hours{h} + minutes{mi} + seconds{sec};
}

std::optional<std::filesystem::path> findAdcFile()
{
    /* Like the Google SDKs, treat empty variables as unset. */
    if (auto p = getEnvNonEmpty("GOOGLE_APPLICATION_CREDENTIALS"))
        return std::filesystem::path{*p};

    /* gcloud's well-known location.
     * `$CLOUDSDK_CONFIG` overrides the gcloud config dir as a whole
     * Otherwise we use ~/.config/gcloud on Unix and %APPDATA%\gcloud on Windows
     * (gcloud is not XDG-aware).
     */
    auto gcloudDir = [&]() -> std::filesystem::path {
        if (auto d = getEnvNonEmpty("CLOUDSDK_CONFIG"))
            return *d;
#  ifndef _WIN32
        return getHome() / ".config" / "gcloud";
#  else
        return windows::known_folders::getRoamingAppData() / "gcloud";
#  endif
    }();
    auto wellKnown = gcloudDir / "application_default_credentials.json";
    /* Follow symlinks, so that a dangling one counts as absent and we
       move on to the metadata server. */
    std::error_code ec;
    if (std::filesystem::exists(wellKnown, ec))
        return wellKnown;

    return std::nullopt;
}

std::string metadataHost()
{
    /* `GCE_METADATA_HOST` is what the Go and Python libraries use;
       google-cloud-cpp uses `GCE_METADATA_ROOT`. */
    if (auto host = getEnvNonEmpty("GCE_METADATA_HOST"))
        return *host;
    return getEnvNonEmpty("GCE_METADATA_ROOT").value_or(std::string{kMetadataHost});
}

std::string extractSubjectToken(const std::string & raw, const nlohmann::json & format)
{
    constexpr std::string_view what = "external_account credential_source format";
    auto type = format.is_null() ? std::string{"text"} : optionalString(format, what, "type").value_or("text");
    if (type == "text")
        return raw;
    if (type == "json") {
        auto field = requireString(format, what, "subject_token_field_name");
        nlohmann::json j;
        try {
            j = nlohmann::json::parse(raw);
        } catch (nlohmann::json::exception &) {
            /* The parse error would quote part of the token. */
            throw GcpAuthError("external_account subject token is not valid JSON");
        }
        return requireString(j, "external_account subject token", field.c_str());
    }
    throw GcpAuthError("external_account credential_source has unsupported format type '%s'", type);
}

} // namespace gcp_detail

namespace {

FileTransferResult httpGet(FileTransfer & ft, std::string_view url, Headers headers, std::optional<uint32_t> attempts)
{
    FileTransferRequest req{VerbatimURL{url}};
    req.headers = std::move(headers);
    req.retryAttempts = attempts;
    return ft.download(req);
}

FileTransferResult httpPostForm(FileTransfer & ft, std::string_view url, std::string body)
{
    FileTransferRequest req{VerbatimURL{url}};
    req.method = HttpMethod::Post;
    StringSource src{body};
    req.data = {src};
    req.mimeType = "application/x-www-form-urlencoded";
    /* Token endpoints are stateless. Let the normal retry policy apply. */
    return ft.upload(req);
}

/**
 * GCE/GKE metadata server
 * Outside of GCP `metadata.google.internal` does not
 * resolve and the request fails fast at DNS level.
 * We therefore don't add an extra resolvability probe.
 * Users can also point at a local stub via `$GCE_METADATA_HOST` or `$GCE_METADATA_ROOT`.
 */
/**
 * Report a failed request for a token. A transient failure (e.g. a 503
 * or a dropped connection, after the usual retries) is rethrown as is,
 * so that the provider doesn't cache it as "no credentials": the
 * request fails with the real cause, and the next one tries again.
 * Anything else means the credentials are unusable, so it becomes a
 * `GcpAuthError`, which is cached.
 */
[[noreturn]] void rethrowTokenTransferError(FileTransferError & e, std::string_view what)
{
    if (e.error == FileTransfer::Transient) {
        e.addTrace({}, "while obtaining a GCP access token");
        throw;
    }
    throw GcpAuthError("%s: %s", what, e.message());
}

std::optional<GcpCredentials> metadataServerCredentials(FileTransfer & ft)
{
    auto url = "http://" + gcp_detail::metadataHost() + std::string{kMetadataTokenPath};
    Headers hdrs{{"Metadata-Flavor", "Google"}};
    try {
        return gcp_detail::parseTokenResponse(httpGet(ft, url, hdrs, /*attempts=*/1).data);
    } catch (FileTransferError & e) {
        if (!e.response || e.error != FileTransfer::Transient) {
            debug("GCP metadata server not available: %s", e.what());
            return std::nullopt;
        }
    }
    try {
        return gcp_detail::parseTokenResponse(httpGet(ft, url, hdrs, /*attempts=*/std::nullopt).data);
    } catch (FileTransferError & e) {
        rethrowTokenTransferError(e, "GCP metadata server error");
    }
}

using gcp_detail::optionalString;
using gcp_detail::requireString;

/** `"type":"authorized_user"` is a refresh-token flow used by `gcloud auth application-default login`. */
GcpCredentials authorizedUserCredentials(FileTransfer & ft, const nlohmann::json & j)
{
    constexpr std::string_view what = "authorized_user credentials";
    auto body = encodeQuery({
        {"grant_type", "refresh_token"},
        {"client_id", requireString(j, what, "client_id")},
        {"client_secret", requireString(j, what, "client_secret")},
        {"refresh_token", requireString(j, what, "refresh_token")},
    });
    auto tokenUri = optionalString(j, what, "token_uri").value_or(std::string{kDefaultTokenUri});
    return gcp_detail::parseTokenResponse(httpPostForm(ft, tokenUri, std::move(body)).data);
}

/** `"type":"service_account"` is a self-signed JWT exchanged for an access token. */
GcpCredentials
serviceAccountCredentials(FileTransfer & ft, const nlohmann::json & j, std::string_view scope = kOauthScope)
{
    constexpr std::string_view what = "service_account credentials";
    auto clientEmail = requireString(j, what, "client_email");
    auto privateKey = requireString(j, what, "private_key");
    auto tokenUri = optionalString(j, what, "token_uri").value_or(std::string{kDefaultTokenUri});

    auto now = std::chrono::system_clock::now();
    auto iat = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();

    auto signingInput = gcp_detail::buildServiceAccountJwtSigningInput(clientEmail, tokenUri, iat, iat + 3600, scope);
    auto sig = gcp_detail::signRS256(privateKey, signingInput);
    auto assertion = signingInput + "."
                     + gcp_detail::base64url(std::span{reinterpret_cast<const std::byte *>(sig.data()), sig.size()});

    auto body = encodeQuery({
        {"grant_type", "urn:ietf:params:oauth:grant-type:jwt-bearer"},
        {"assertion", assertion},
    });
    return gcp_detail::parseTokenResponse(httpPostForm(ft, tokenUri, std::move(body)).data);
}

/** Retrieve the subject token named by an `external_account` `credential_source`. */
std::string retrieveSubjectToken(FileTransfer & ft, const nlohmann::json & source)
{
    constexpr std::string_view what = "external_account credential_source";
    auto format = gcp_detail::optionalField(source, what, "format");
    auto noFormat = nlohmann::json{};
    if (auto file = optionalString(source, what, "file"); file && !file->empty()) {
        try {
            return gcp_detail::extractSubjectToken(readFile(*file), format ? *format : noFormat);
        } catch (SysError & e) {
            throw GcpAuthError("failed to read external_account subject token '%s': %s", *file, e.what());
        }
    }
    if (auto url = optionalString(source, what, "url"); url && !url->empty()) {
        Headers headers;
        if (auto hdrs = gcp_detail::optionalField(source, what, "headers")) {
            if (!hdrs->is_object())
                throw GcpAuthError("%s field 'headers' is not an object", what);
            for (auto & [k, v] : hdrs->items()) {
                if (!v.is_string())
                    throw GcpAuthError("%s header '%s' is not a string", what, k);
                headers.emplace_back(k, v.get<std::string>());
            }
        }
        return gcp_detail::extractSubjectToken(
            httpGet(ft, *url, std::move(headers), /*attempts=*/std::nullopt).data, format ? *format : noFormat);
    }
    /* `aws` and `executable` sources are not implemented here.
     * The `aws` source needs SigV4 request signing and lives behind NIX_WITH_AWS_AUTH.
     */
    throw GcpAuthError("external_account credential_source is unsupported (only 'file' and 'url' are implemented)");
}

/** RFC 8693 token exchange against the STS endpoint. It yields a federated access token. */
GcpCredentials stsExchange(
    FileTransfer & ft,
    const std::string & tokenUrl,
    const std::string & subjectToken,
    const std::string & subjectTokenType,
    const std::string & audience,
    std::string_view scope)
{
    auto body = encodeQuery({
        {"grant_type", "urn:ietf:params:oauth:grant-type:token-exchange"},
        {"requested_token_type", "urn:ietf:params:oauth:token-type:access_token"},
        {"subject_token_type", subjectTokenType},
        {"subject_token", subjectToken},
        {"audience", audience},
        {"scope", std::string{scope}},
    });
    return gcp_detail::parseTokenResponse(httpPostForm(ft, tokenUrl, std::move(body)).data);
}

/**
 * Exchange a source token (federated, or of another principal) for a
 * service-account token via `generateAccessToken`. `delegates` is the
 * optional chain of service accounts to impersonate along the way.
 */
GcpCredentials impersonate(
    FileTransfer & ft,
    const std::string & url,
    const std::string & sourceToken,
    const nlohmann::json & delegates = nlohmann::json::array())
{
    auto body = nlohmann::json{{"scope", nlohmann::json::array({std::string{kOauthScope}})}};
    if (!delegates.empty())
        body["delegates"] = delegates;
    auto payload = body.dump();
    FileTransferRequest req{VerbatimURL{url}};
    req.method = HttpMethod::Post;
    StringSource src{payload};
    req.data = {src};
    req.mimeType = "application/json";
    req.headers = {{"Authorization", "Bearer " + sourceToken}};
    auto res = ft.upload(req);

    nlohmann::json j;
    try {
        j = nlohmann::json::parse(res.data);
    } catch (nlohmann::json::exception & e) {
        throw GcpAuthError("impersonation endpoint returned invalid JSON: %s", e.what());
    }
    constexpr std::string_view what = "impersonation response";
    auto token = optionalString(j, what, "accessToken");
    if (!token || token->empty()) {
        debug("GCP impersonation response: %s", res.data);
        throw GcpAuthError("%s missing 'accessToken'", what);
    }

    /* The documented default lifetime is 1h. */
    std::chrono::seconds lifetime = std::chrono::hours{1};
    if (auto expiry = gcp_detail::parseExpireTime(optionalString(j, what, "expireTime").value_or("")))
        lifetime = std::chrono::duration_cast<std::chrono::seconds>(*expiry - std::chrono::system_clock::now());

    auto now = std::chrono::steady_clock::now();
    return GcpCredentials{
        .accessToken = std::move(*token),
        .expiresAt = std::max(now + lifetime - kExpirySlack, now + kMinCacheLifetime),
    };
}

/** `"type":"external_account"` is a workload identity federation (RFC 8693). */
GcpCredentials externalAccountCredentials(FileTransfer & ft, const nlohmann::json & j)
{
    constexpr std::string_view what = "external_account credentials";
    auto audience = requireString(j, what, "audience");
    auto subjectTokenType = requireString(j, what, "subject_token_type");
    auto tokenUrl = requireString(j, what, "token_url");
    auto source = gcp_detail::optionalField(j, what, "credential_source");
    if (!source)
        throw GcpAuthError("%s missing 'credential_source'", what);

    auto subjectToken = retrieveSubjectToken(ft, *source);

    /* With impersonation the federated token only needs cloud-platform; the
       desired storage scope is applied at the impersonation step. */
    auto impersonationUrl = optionalString(j, what, "service_account_impersonation_url").value_or("");
    auto sts = stsExchange(
        ft,
        tokenUrl,
        subjectToken,
        subjectTokenType,
        audience,
        impersonationUrl.empty() ? kOauthScope : kCloudPlatformScope);
    return impersonationUrl.empty() ? sts : impersonate(ft, impersonationUrl, sts.accessToken);
}

/**
 * `"type":"impersonated_service_account"` is written by `gcloud auth
 * application-default login --impersonate-service-account`: credentials
 * of one principal used to obtain a token for a service account.
 */
GcpCredentials impersonatedServiceAccountCredentials(FileTransfer & ft, const nlohmann::json & j)
{
    constexpr std::string_view what = "impersonated_service_account credentials";
    auto url = requireString(j, what, "service_account_impersonation_url");
    auto source = gcp_detail::optionalField(j, what, "source_credentials");
    if (!source)
        throw GcpAuthError("%s missing 'source_credentials'", what);

    auto delegates = nlohmann::json::array();
    if (auto d = gcp_detail::optionalField(j, what, "delegates")) {
        if (!d->is_array())
            throw GcpAuthError("%s field 'delegates' is not an array", what);
        delegates = *d;
    }

    /* The source token is only used to call the IAM credentials API,
       which needs the cloud-platform scope. */
    auto sourceType = optionalString(*source, "impersonated_service_account source credentials", "type").value_or("");
    GcpCredentials sourceCreds;
    if (sourceType == "authorized_user")
        sourceCreds = authorizedUserCredentials(ft, *source);
    else if (sourceType == "service_account")
        sourceCreds = serviceAccountCredentials(ft, *source, kCloudPlatformScope);
    else
        throw GcpAuthError(
            "impersonated_service_account source credentials have unsupported type '%s' "
            "(only 'authorized_user' and 'service_account' are supported)",
            sourceType);

    return impersonate(ft, url, sourceCreds.accessToken, delegates);
}

} // anonymous namespace

std::optional<GcpCredentials> gcp_detail::fileCredentials(FileTransfer & ft, const std::filesystem::path & path)
{
    std::string content;
    try {
        content = readFile(path);
    } catch (SysError & e) {
        /* e.g. GOOGLE_APPLICATION_CREDENTIALS points at a missing file.
         * Rewrap so the caller's GcpAuthError to add GCP-context rather a bare "No such file".
         */
        throw GcpAuthError("failed to read GCP credentials '%s': %s", path.string(), e.what());
    }
    nlohmann::json j;
    try {
        j = nlohmann::json::parse(content);
    } catch (nlohmann::json::exception &) {
        /* nlohmann's e.what() quotes an excerpt of the input, so we don't log it to avoid leaking credentials. */
        throw GcpAuthError("GCP credentials '%s' are not valid JSON", path.string());
    }
    auto type = optionalString(j, fmt("GCP credentials '%s'", path.string()), "type").value_or("");
    if (type == "service_account")
        return serviceAccountCredentials(ft, j);
    if (type == "authorized_user")
        return authorizedUserCredentials(ft, j);
    if (type == "external_account")
        return externalAccountCredentials(ft, j);
    if (type == "impersonated_service_account")
        return impersonatedServiceAccountCredentials(ft, j);
    throw GcpAuthError("GCP credentials '%s' have unsupported type '%s'", path.string(), type);
}

namespace {

/* How long a negative result (no credentials available) is cached
 * before the ADC chain (including the metadata-server probe) is retried.
 * Without this a public-bucket copy of N paths re-probes metadata.google.internal N times.
 */
static constexpr auto negativeCacheTtl = std::chrono::seconds(60);

std::optional<GcpCredentials> resolveAdc()
{
    auto ft = getFileTransfer();
    if (auto path = gcp_detail::findAdcFile()) {
        debug("using GCP credentials from '%s'", path->string());
        try {
            return gcp_detail::fileCredentials(*ft, *path);
        } catch (FileTransferError & e) {
            rethrowTokenTransferError(e, "failed to obtain GCP access token");
        }
    }
    return metadataServerCredentials(*ft);
}

/**
 * Caches the token and makes sure that at most one attempt to obtain a
 * token is in flight at any time, shared by all callers. Otherwise a
 * cold start, an expired token or a burst of 401s would make every
 * in-flight request fetch its own token.
 */
class GcpCredentialProviderImpl final : public BearerTokenProvider,
                                        public std::enable_shared_from_this<GcpCredentialProviderImpl>
{
    using Result = std::optional<std::string>;
    using Promise = std::shared_ptr<std::promise<Result>>;

    struct CacheEntry
    {
        Result token; // nullopt = no credentials available
        std::chrono::steady_clock::time_point validUntil;
    };

    struct State
    {
        std::optional<CacheEntry> cached;

        /**
         * The fetch in progress, if any. Cleared (under the lock) by the
         * fetch itself when it completes.
         */
        std::optional<std::shared_future<Result>> inFlight;

        /**
         * The thread of the last fetch started by `refreshToken()`.
         */
        std::thread thread;
    };

    Sync<State> state_;

    std::function<std::optional<GcpCredentials>()> resolve;

    bool isValid(const State & state, std::chrono::steady_clock::time_point now)
    {
        return state.cached && state.cached->validUntil > now;
    }

    /**
     * Start a fetch. The caller must call `fetch()` with the returned
     * promise.
     */
    Promise startFetch(State & state)
    {
        auto promise = std::make_shared<std::promise<Result>>();
        state.inFlight = promise->get_future().share();
        return promise;
    }

    /**
     * Obtain a token and complete `promise` with it. Unexpected
     * exceptions (e.g. `Interrupted`) are passed on through the promise
     * rather than cached.
     */
    void fetch(Promise promise) noexcept
    {
        std::optional<GcpCredentials> creds;
        std::exception_ptr ex;
        try {
            creds = resolve();
        } catch (GcpAuthError & e) {
            /* A broken/unsupported ADC file should surface to the user (so they don't just see a bare 401/403),
             * but not once per request. Instead treat it as a negative result so it is cached like "no credentials".
             */
            warn("GCP authentication failed, proceeding without credentials: %s", e.message());
        } catch (...) {
            ex = std::current_exception();
        }

        Result result;
        if (creds)
            result = creds->accessToken;

        {
            auto state(state_.lock());
            if (!ex) {
                auto now = std::chrono::steady_clock::now();
                state->cached = CacheEntry{result, creds ? creds->expiresAt : now + negativeCacheTtl};
            }
            state->inFlight.reset();
        }

        if (ex)
            promise->set_exception(ex);
        else
            promise->set_value(std::move(result));
    }

public:
    GcpCredentialProviderImpl(std::function<std::optional<GcpCredentials>()> resolve)
        : resolve(std::move(resolve))
    {
    }

    ~GcpCredentialProviderImpl()
    {
        /* Join outside the lock, which the fetch needs in order to finish. */
        auto thread = std::move(state_.lock()->thread);
        if (thread.joinable()) {
            /* The fetch thread holds a reference to us, so if it's
               still running, we're being destroyed by it as it
               finishes. */
            if (thread.get_id() == std::this_thread::get_id())
                thread.detach();
            else
                thread.join();
        }
    }

    Result getToken() override
    {
        std::shared_future<Result> future;
        Promise promise;

        {
            auto state(state_.lock());
            if (isValid(*state, std::chrono::steady_clock::now()))
                return state->cached->token;
            if (!state->inFlight)
                promise = startFetch(*state);
            future = *state->inFlight;
        }

        /* Fetch on the caller's thread; concurrent callers wait for us. */
        if (promise)
            fetch(promise);

        return future.get();
    }

    std::shared_future<Result> refreshToken(const std::string & staleToken) override
    {
        auto state(state_.lock());

        if (state->inFlight)
            return *state->inFlight;

        if (isValid(*state, std::chrono::steady_clock::now()) && state->cached->token
            && *state->cached->token != staleToken) {
            std::promise<Result> ready;
            ready.set_value(state->cached->token);
            return ready.get_future().share();
        }

        auto promise = startFetch(*state);
        auto future = *state->inFlight;

        /* Since `inFlight` was empty, the previous fetch thread is past
           its locked section, so joining it while holding the lock can't
           deadlock. */
        if (state->thread.joinable())
            state->thread.join();

        try {
            /* Keep ourselves alive until the fetch completes. */
            state->thread = std::thread([self = shared_from_this(), promise]() { self->fetch(promise); });
        } catch (std::system_error &) {
            /* Don't fetch inline: we may be on the FileTransfer worker
               thread, which the fetch needs. */
            state->inFlight.reset();
            promise->set_value(std::nullopt);
        }

        return future;
    }
};

} // anonymous namespace

ref<BearerTokenProvider> gcp_detail::makeGcpCredentialsProvider(std::function<std::optional<GcpCredentials>()> resolve)
{
    return make_ref<GcpCredentialProviderImpl>(std::move(resolve));
}

ref<BearerTokenProvider> makeGcpCredentialsProvider()
{
    return gcp_detail::makeGcpCredentialsProvider(resolveAdc);
}

} // namespace nix

#endif
