#include "nix/store/gcp-creds.hh"

#if NIX_WITH_GCS_AUTH

#  include "nix/store/filetransfer.hh"
#  include "nix/util/base-n.hh"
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
#  include <ctime>
#  include <thread>

namespace nix {

void GcpAuthError::anchor() {}

GcpCredentialProvider::~GcpCredentialProvider() {}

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
    auto * bio = BIO_new_mem_buf(privateKeyPem.data(), static_cast<int>(privateKeyPem.size()));
    if (!bio)
        throwOpenSSLError("allocating BIO for private key");
    std::unique_ptr<BIO, decltype(&BIO_free)> bioGuard(bio, BIO_free);

    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> pkey(
        PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr), EVP_PKEY_free);
    if (!pkey)
        throwOpenSSLError("parsing PEM private key");

    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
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
    auto token = j.value("access_token", std::string{});
    if (token.empty()) {
        debug("GCP token endpoint response: %s", body);
        throw GcpAuthError("GCP token endpoint response missing 'access_token'");
    }
    auto expiresIn = std::chrono::seconds(j.value("expires_in", 3600));
    auto now = std::chrono::steady_clock::now();
    return GcpCredentials{
        .accessToken = std::move(token),
        .expiresAt = std::max(now + expiresIn - kExpirySlack, now + kMinCacheLifetime),
    };
}

std::optional<std::filesystem::path> findAdcFile()
{
    if (auto p = getEnv("GOOGLE_APPLICATION_CREDENTIALS"))
        return std::filesystem::path{*p};

    /* gcloud's well-known location.
     * `$CLOUDSDK_CONFIG` overrides the gcloud config dir as a whole
     * Otherwise we use ~/.config/gcloud on Unix and %APPDATA%\gcloud on Windows
     * (gcloud is not XDG-aware).
     */
    auto gcloudDir = [&]() -> std::filesystem::path {
        if (auto d = getEnv("CLOUDSDK_CONFIG"))
            return *d;
#  ifndef _WIN32
        return getHome() / ".config" / "gcloud";
#  else
        return windows::known_folders::getRoamingAppData() / "gcloud";
#  endif
    }();
    auto wellKnown = gcloudDir / "application_default_credentials.json";
    if (pathExists(wellKnown))
        return wellKnown;

    return std::nullopt;
}

std::string extractSubjectToken(const std::string & raw, const nlohmann::json & format)
{
    auto type = format.is_null() ? std::string{"text"} : format.value("type", std::string{"text"});
    if (type == "text")
        return raw;
    if (type == "json") {
        auto field = format.value("subject_token_field_name", std::string{});
        if (field.empty())
            throw GcpAuthError("external_account json credential_source missing 'subject_token_field_name'");
        try {
            return nlohmann::json::parse(raw).at(field).get<std::string>();
        } catch (nlohmann::json::exception & e) {
            throw GcpAuthError(
                "external_account subject token JSON invalid or missing field '%s': %s", field, e.what());
        }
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
 * Users can also point at a local stub via `$GCE_METADATA_HOST` (honoured by all Google SDKs).
 */
std::optional<GcpCredentials> metadataServerCredentials(FileTransfer & ft)
{
    auto host = getEnv("GCE_METADATA_HOST").value_or(std::string{kMetadataHost});
    auto url = "http://" + host + std::string{kMetadataTokenPath};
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
        throw GcpAuthError("GCP metadata server error: %s", e.message());
    }
}

std::string requireField(const nlohmann::json & j, std::string_view credType, const char * key)
{
    auto v = j.value(key, std::string{});
    if (v.empty())
        throw GcpAuthError("%s credentials missing '%s'", credType, key);
    return v;
}

/** `"type":"authorized_user"` is a refresh-token flow used by `gcloud auth application-default login`. */
GcpCredentials authorizedUserCredentials(FileTransfer & ft, const nlohmann::json & j)
{
    auto require = [&](const char * k) { return requireField(j, "authorized_user", k); };
    auto body = encodeQuery({
        {"grant_type", "refresh_token"},
        {"client_id", require("client_id")},
        {"client_secret", require("client_secret")},
        {"refresh_token", require("refresh_token")},
    });
    auto tokenUri = j.value("token_uri", std::string{kDefaultTokenUri});
    return gcp_detail::parseTokenResponse(httpPostForm(ft, tokenUri, std::move(body)).data);
}

/** `"type":"service_account"` is a self-signed JWT exchanged for an access token. */
GcpCredentials
serviceAccountCredentials(FileTransfer & ft, const nlohmann::json & j, std::string_view scope = kOauthScope)
{
    auto require = [&](const char * k) { return requireField(j, "service_account", k); };
    auto clientEmail = require("client_email");
    auto privateKey = require("private_key");
    auto tokenUri = j.value("token_uri", std::string{kDefaultTokenUri});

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
    auto format = source.value("format", nlohmann::json{});
    if (auto file = source.value("file", std::string{}); !file.empty()) {
        try {
            return gcp_detail::extractSubjectToken(readFile(file), format);
        } catch (SysError & e) {
            throw GcpAuthError("failed to read external_account subject token '%s': %s", file, e.what());
        }
    }
    if (auto url = source.value("url", std::string{}); !url.empty()) {
        Headers headers;
        auto hdrs = source.value("headers", nlohmann::json::object());
        for (auto & [k, v] : hdrs.items())
            headers.emplace_back(k, v.get<std::string>());
        return gcp_detail::extractSubjectToken(
            httpGet(ft, url, std::move(headers), /*attempts=*/std::nullopt).data, format);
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
    auto token = j.value("accessToken", std::string{});
    if (token.empty()) {
        debug("GCP impersonation response: %s", res.data);
        throw GcpAuthError("impersonation response missing 'accessToken'");
    }

    /* `expireTime` is an RFC3339 UTC timestamp; the documented default is 1h.
     * std::chrono::parse is not yet in Apple libc++, so parse by hand. */
    std::chrono::seconds lifetime = std::chrono::hours{1};
    struct tm tm{};
    if (std::sscanf(
            j.value("expireTime", std::string{}).c_str(),
            "%d-%d-%dT%d:%d:%d",
            &tm.tm_year,
            &tm.tm_mon,
            &tm.tm_mday,
            &tm.tm_hour,
            &tm.tm_min,
            &tm.tm_sec)
        == 6) {
        tm.tm_year -= 1900;
        tm.tm_mon -= 1;
        lifetime = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::from_time_t(timegm(&tm)) - std::chrono::system_clock::now());
    }

    auto now = std::chrono::steady_clock::now();
    return GcpCredentials{
        .accessToken = std::move(token),
        .expiresAt = std::max(now + lifetime - kExpirySlack, now + kMinCacheLifetime),
    };
}

/** `"type":"external_account"` is a workload identity federation (RFC 8693). */
GcpCredentials externalAccountCredentials(FileTransfer & ft, const nlohmann::json & j)
{
    auto require = [&](const char * k) { return requireField(j, "external_account", k); };
    auto audience = require("audience");
    auto subjectTokenType = require("subject_token_type");
    auto tokenUrl = require("token_url");
    if (!j.contains("credential_source"))
        throw GcpAuthError("external_account credentials missing 'credential_source'");

    auto subjectToken = retrieveSubjectToken(ft, j.at("credential_source"));

    /* With impersonation the federated token only needs cloud-platform; the
       desired storage scope is applied at the impersonation step. */
    auto impersonationUrl = j.value("service_account_impersonation_url", std::string{});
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
    auto url = requireField(j, "impersonated_service_account", "service_account_impersonation_url");
    auto source = j.find("source_credentials");
    if (source == j.end() || !source->is_object())
        throw GcpAuthError("impersonated_service_account credentials missing 'source_credentials'");

    /* The source token is only used to call the IAM credentials API,
       which needs the cloud-platform scope. */
    auto sourceType = source->value("type", std::string{});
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

    auto delegates = j.value("delegates", nlohmann::json::array());
    if (!delegates.is_array())
        throw GcpAuthError("impersonated_service_account 'delegates' must be an array");

    return impersonate(ft, url, sourceCreds.accessToken, delegates);
}

std::optional<GcpCredentials> fileCredentials(FileTransfer & ft, const std::filesystem::path & path)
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
    auto type = j.value("type", std::string{});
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
            return fileCredentials(*ft, *path);
        } catch (FileTransferError & e) {
            throw GcpAuthError("failed to obtain GCP access token: %s", e.message());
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
class GcpCredentialProviderImpl final : public GcpCredentialProvider,
                                        public std::enable_shared_from_this<GcpCredentialProviderImpl>
{
    using Result = std::optional<GcpCredentials>;
    using Promise = std::shared_ptr<std::promise<Result>>;

    struct CacheEntry
    {
        Result creds; // nullopt = no credentials available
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
         * The thread of the last fetch started by `refreshCredentials()`.
         */
        std::thread thread;
    };

    Sync<State> state_;

    std::function<Result()> resolve;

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
        Result result;
        std::exception_ptr ex;
        try {
            result = resolve();
        } catch (GcpAuthError & e) {
            /* A broken/unsupported ADC file should surface to the user (so they don't just see a bare 401/403),
             * but not once per request. Instead treat it as a negative result so it is cached like "no credentials".
             */
            warn("GCP authentication failed, proceeding without credentials: %s", e.message());
        } catch (nlohmann::json::exception & e) {
            warn("GCP authentication failed (malformed JSON field): %s", e.what());
        } catch (...) {
            ex = std::current_exception();
        }

        {
            auto state(state_.lock());
            if (!ex) {
                auto now = std::chrono::steady_clock::now();
                state->cached = CacheEntry{result, result ? result->expiresAt : now + negativeCacheTtl};
            }
            state->inFlight.reset();
        }

        if (ex)
            promise->set_exception(ex);
        else
            promise->set_value(std::move(result));
    }

public:
    GcpCredentialProviderImpl(std::function<Result()> resolve)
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

    Result maybeGetCredentials() override
    {
        std::shared_future<Result> future;
        Promise promise;

        {
            auto state(state_.lock());
            if (isValid(*state, std::chrono::steady_clock::now()))
                return state->cached->creds;
            if (!state->inFlight)
                promise = startFetch(*state);
            future = *state->inFlight;
        }

        /* Fetch on the caller's thread; concurrent callers wait for us. */
        if (promise)
            fetch(promise);

        return future.get();
    }

    std::shared_future<Result> refreshCredentials(const std::string & staleToken) override
    {
        auto state(state_.lock());

        if (state->inFlight)
            return *state->inFlight;

        if (isValid(*state, std::chrono::steady_clock::now()) && state->cached->creds
            && state->cached->creds->accessToken != staleToken) {
            std::promise<Result> ready;
            ready.set_value(state->cached->creds);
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

ref<GcpCredentialProvider>
gcp_detail::makeGcpCredentialsProvider(std::function<std::optional<GcpCredentials>()> resolve)
{
    return make_ref<GcpCredentialProviderImpl>(std::move(resolve));
}

ref<GcpCredentialProvider> makeGcpCredentialsProvider()
{
    return gcp_detail::makeGcpCredentialsProvider(resolveAdc);
}

} // namespace nix

#endif
