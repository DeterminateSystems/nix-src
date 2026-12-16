#include "nix/store/gcp-creds.hh"

#if NIX_WITH_GCS_AUTH

#  include "nix/store/filetransfer.hh"
#  include "nix/util/base-n.hh"
#  include "nix/util/deleter.hh"
#  include "nix/util/environment-variables.hh"
#  include "nix/util/file-system.hh"

#  include <gtest/gtest.h>
#  include <nlohmann/json.hpp>
#  include <openssl/evp.h>
#  include <openssl/pem.h>

#  include <atomic>
#  include <future>
#  include <thread>

namespace nix {

namespace {

/** Reverse of `gcp_detail::base64url` for inspecting JWT segments in tests. */
std::string base64urlDecode(std::string s)
{
    for (auto & c : s) {
        if (c == '-')
            c = '+';
        else if (c == '_')
            c = '/';
    }
    while (s.size() % 4 != 0)
        s.push_back('=');
    return base64::decode(s);
}

/** RAII env-var override that restores the previous value on destruction. */
struct ScopedEnv
{
    std::string name;
    std::optional<std::string> prev;

    ScopedEnv(const char * name_, std::optional<std::string> value)
        : name(name_)
        , prev(getEnv(name_))
    {
        if (value)
            setEnv(name_, value->c_str());
        else
            unsetenv(name_);
    }

    ~ScopedEnv()
    {
        if (prev)
            setEnv(name.c_str(), prev->c_str());
        else
            unsetenv(name.c_str());
    }
};

/** Generate a throwaway RSA keypair and return (private PEM, EVP_PKEY*). */
std::pair<std::string, std::unique_ptr<EVP_PKEY, Deleter<EVP_PKEY_free>>> generateRsaKey()
{
    std::unique_ptr<EVP_PKEY, Deleter<EVP_PKEY_free>> pkey(EVP_RSA_gen(2048)); // OpenSSL 3 helper
    if (!pkey)
        throw std::runtime_error("EVP_RSA_gen failed");

    std::unique_ptr<BIO, Deleter<BIO_free>> bio(BIO_new(BIO_s_mem()));
    PEM_write_bio_PrivateKey(bio.get(), pkey.get(), nullptr, nullptr, 0, nullptr, nullptr);
    char * data = nullptr;
    long len = BIO_get_mem_data(bio.get(), &data);
    return {std::string(data, len), std::move(pkey)};
}

bool verifyRS256(EVP_PKEY * pkey, std::string_view payload, std::string_view sig)
{
    std::unique_ptr<EVP_MD_CTX, Deleter<EVP_MD_CTX_free>> ctx(EVP_MD_CTX_new());
    EVP_DigestVerifyInit(ctx.get(), nullptr, EVP_sha256(), nullptr, pkey);
    EVP_DigestVerifyUpdate(ctx.get(), payload.data(), payload.size());
    return EVP_DigestVerifyFinal(ctx.get(), reinterpret_cast<const unsigned char *>(sig.data()), sig.size()) == 1;
}

} // anonymous namespace

TEST(GcpCreds, base64urlUsesUrlAlphabet)
{
    // 0xfb 0xff 0xfe → standard base64 "+//+"; URL alphabet swaps +/ for -_
    // and drops padding, so we must get exactly "-__-".
    std::byte raw[]{std::byte{0xfb}, std::byte{0xff}, std::byte{0xfe}};
    EXPECT_EQ(gcp_detail::base64url(std::span{raw}), "-__-");
    // Padding stripped for non-multiple-of-3 input.
    // typos:ignore-next-line
    EXPECT_EQ(gcp_detail::base64url("fo"), "Zm8");
}

TEST(GcpCreds, parseTokenResponseHappyPath)
{
    auto before = std::chrono::steady_clock::now();
    auto creds =
        gcp_detail::parseTokenResponse(R"({"access_token":"ya29.abc","expires_in":3600,"token_type":"Bearer"})");
    auto after = std::chrono::steady_clock::now();

    EXPECT_EQ(creds.accessToken, "ya29.abc");
    // expires_in=3600 minus 225s slack ⇒ ~56 minutes from now.
    EXPECT_GT(creds.expiresAt, before + std::chrono::minutes(55));
    EXPECT_LT(creds.expiresAt, after + std::chrono::minutes(58));
}

TEST(GcpCreds, parseTokenResponseClampsShortExpiry)
{
    auto before = std::chrono::steady_clock::now();
    auto creds = gcp_detail::parseTokenResponse(R"({"access_token":"t","expires_in":60})");
    // 60s - 225s would be in the past; clamp to ≥30s.
    EXPECT_GE(creds.expiresAt, before + std::chrono::seconds(30));
    EXPECT_LT(creds.expiresAt, before + std::chrono::seconds(60));
}

TEST(GcpCreds, parseTokenResponseRejectsMissingToken)
{
    EXPECT_THROW(gcp_detail::parseTokenResponse(R"({"expires_in":3600})"), GcpAuthError);
}

TEST(GcpCreds, parseTokenResponseRejectsBadJson)
{
    EXPECT_THROW(gcp_detail::parseTokenResponse("not json"), GcpAuthError);
}

TEST(GcpCreds, parseTokenResponseRejectsWrongTypes)
{
    /* These used to escape as nlohmann::json exceptions. */
    EXPECT_THROW(gcp_detail::parseTokenResponse(R"({"access_token":"t","expires_in":"3600"})"), GcpAuthError);
    EXPECT_THROW(gcp_detail::parseTokenResponse(R"({"access_token":123})"), GcpAuthError);
    EXPECT_THROW(gcp_detail::parseTokenResponse(R"(["access_token"])"), GcpAuthError);
}

TEST(GcpCreds, parseExpireTime)
{
    /* Not `long`, which is 32 bits on Windows. */
    auto epoch = [](const std::string & s) -> std::optional<int64_t> {
        auto t = gcp_detail::parseExpireTime(s);
        if (!t)
            return std::nullopt;
        return std::chrono::duration_cast<std::chrono::seconds>(t->time_since_epoch()).count();
    };

    /* Expected values from `date -u -d <time> +%s`. */
    EXPECT_EQ(epoch("2014-10-02T15:01:23Z"), 1412262083);
    EXPECT_EQ(epoch("2024-02-29T23:59:59Z"), 1709251199);
    EXPECT_EQ(epoch("2099-01-01T00:00:00Z"), 4070908800);
    /* Fractional seconds are ignored. */
    EXPECT_EQ(epoch("2014-10-02T15:01:23.045123456Z"), 1412262083);

    EXPECT_EQ(epoch(""), std::nullopt);
    EXPECT_EQ(epoch("tomorrow"), std::nullopt);
    EXPECT_EQ(epoch("2023-02-29T00:00:00Z"), std::nullopt);
    EXPECT_EQ(epoch("2024-13-01T00:00:00Z"), std::nullopt);
    EXPECT_EQ(epoch("2024-01-01T24:00:00Z"), std::nullopt);
}

TEST(GcpCreds, extractSubjectTokenJson)
{
    auto format = nlohmann::json{{"type", "json"}, {"subject_token_field_name", "id_token"}};
    EXPECT_EQ(gcp_detail::extractSubjectToken(R"({"id_token":"abc"})", format), "abc");
    EXPECT_THROW(gcp_detail::extractSubjectToken(R"({"id_token":1})", format), GcpAuthError);
    EXPECT_THROW(gcp_detail::extractSubjectToken(R"({"other":"abc"})", format), GcpAuthError);

    /* The error for an unparsable payload must not quote the token. */
    try {
        gcp_detail::extractSubjectToken("secret-token-material", format);
        FAIL() << "expected GcpAuthError";
    } catch (GcpAuthError & e) {
        EXPECT_EQ(std::string(e.what()).find("secret-token-material"), std::string::npos);
    }
}

TEST(GcpCreds, buildServiceAccountJwtSigningInput)
{
    auto input = gcp_detail::buildServiceAccountJwtSigningInput(
        "sa@project.iam.gserviceaccount.com",
        "https://oauth2.googleapis.com/token",
        1000,
        4600,
        "https://www.googleapis.com/auth/devstorage.read_write");

    auto dot = input.find('.');
    ASSERT_NE(dot, std::string::npos);
    auto header = nlohmann::json::parse(base64urlDecode(input.substr(0, dot)));
    auto claims = nlohmann::json::parse(base64urlDecode(input.substr(dot + 1)));

    EXPECT_EQ(header["alg"], "RS256");
    EXPECT_EQ(header["typ"], "JWT");
    EXPECT_EQ(claims["iss"], "sa@project.iam.gserviceaccount.com");
    EXPECT_EQ(claims["aud"], "https://oauth2.googleapis.com/token");
    EXPECT_EQ(claims["scope"], "https://www.googleapis.com/auth/devstorage.read_write");
    EXPECT_EQ(claims["iat"], 1000);
    EXPECT_EQ(claims["exp"], 4600);
}

TEST(GcpCreds, buildServiceAccountJwtSigningInputUsesScope)
{
    /* Impersonation sources need cloud-platform to call the IAM credentials API. */
    auto input = gcp_detail::buildServiceAccountJwtSigningInput(
        "src@project.iam.gserviceaccount.com",
        "https://oauth2.googleapis.com/token",
        1000,
        4600,
        "https://www.googleapis.com/auth/cloud-platform");

    auto claims = nlohmann::json::parse(base64urlDecode(input.substr(input.find('.') + 1)));
    EXPECT_EQ(claims["scope"], "https://www.googleapis.com/auth/cloud-platform");
}

TEST(GcpCreds, signRS256RoundTrip)
{
    auto [pem, pkey] = generateRsaKey();
    constexpr std::string_view payload = "header.claims";

    auto sig = gcp_detail::signRS256(pem, payload);
    EXPECT_FALSE(sig.empty());
    EXPECT_TRUE(verifyRS256(pkey.get(), payload, sig));
    // Tampered payload must not verify.
    EXPECT_FALSE(verifyRS256(pkey.get(), "header.other", sig));
}

TEST(GcpCreds, signRS256RejectsBadPem)
{
    EXPECT_THROW(gcp_detail::signRS256("not a key", "payload"), GcpAuthError);
}

TEST(GcpCreds, findAdcFilePrefersExplicitEnv)
{
    ScopedEnv gac("GOOGLE_APPLICATION_CREDENTIALS", "/nonexistent/creds.json");
    ScopedEnv cdk("CLOUDSDK_CONFIG", std::nullopt);

    auto found = gcp_detail::findAdcFile();
    // The env var wins regardless of whether the file exists; the caller is
    // responsible for surfacing a useful error if it doesn't.
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found->string(), "/nonexistent/creds.json");
}

TEST(GcpCreds, findAdcFileFallsBackToCloudSdkConfig)
{
    auto tmp = createTempDir();
    auto adc = tmp / "application_default_credentials.json";
    writeFile(adc, "{}");

    ScopedEnv gac("GOOGLE_APPLICATION_CREDENTIALS", std::nullopt);
    ScopedEnv cdk("CLOUDSDK_CONFIG", tmp.string());

    auto found = gcp_detail::findAdcFile();
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(*found, adc);

    deletePath(tmp);
}

TEST(GcpCreds, findAdcFileNoneAvailable)
{
    auto tmp = createTempDir(); // empty dir, no ADC file inside

    ScopedEnv gac("GOOGLE_APPLICATION_CREDENTIALS", std::nullopt);
    ScopedEnv cdk("CLOUDSDK_CONFIG", tmp.string());

    EXPECT_FALSE(gcp_detail::findAdcFile().has_value());

    deletePath(tmp);
}

TEST(GcpCreds, findAdcFileIgnoresEmptyEnv)
{
    auto tmp = createTempDir();
    auto adc = tmp / "application_default_credentials.json";
    writeFile(adc, "{}");

    /* An empty GOOGLE_APPLICATION_CREDENTIALS counts as unset, as in the Google SDKs. */
    ScopedEnv gac("GOOGLE_APPLICATION_CREDENTIALS", "");
    ScopedEnv cdk("CLOUDSDK_CONFIG", tmp.string());

    auto found = gcp_detail::findAdcFile();
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(*found, adc);

    deletePath(tmp);
}

TEST(GcpCreds, findAdcFileIgnoresDanglingSymlink)
{
    auto tmp = createTempDir();
    createSymlink(tmp / "missing.json", tmp / "application_default_credentials.json");

    ScopedEnv gac("GOOGLE_APPLICATION_CREDENTIALS", std::nullopt);
    ScopedEnv cdk("CLOUDSDK_CONFIG", tmp.string());

    EXPECT_FALSE(gcp_detail::findAdcFile().has_value());

    deletePath(tmp);
}

TEST(GcpCreds, metadataHost)
{
    {
        ScopedEnv host("GCE_METADATA_HOST", std::nullopt);
        ScopedEnv root("GCE_METADATA_ROOT", std::nullopt);
        EXPECT_EQ(gcp_detail::metadataHost(), "metadata.google.internal");
    }
    {
        ScopedEnv host("GCE_METADATA_HOST", "");
        ScopedEnv root("GCE_METADATA_ROOT", "root:8080");
        EXPECT_EQ(gcp_detail::metadataHost(), "root:8080");
    }
    {
        ScopedEnv host("GCE_METADATA_HOST", "host:8080");
        ScopedEnv root("GCE_METADATA_ROOT", "root:8080");
        EXPECT_EQ(gcp_detail::metadataHost(), "host:8080");
    }
}

/* Malformed credential files are reported as GcpAuthError (and thus cached
   as "no credentials") rather than escaping as JSON exceptions. All of these
   fail before any request is made. */
TEST(GcpCreds, fileCredentialsRejectsWrongTypes)
{
    auto tmp = createTempDir();
    auto ft = getFileTransfer();

    auto check = [&](const char * json) {
        auto path = tmp / "creds.json";
        writeFile(path, json);
        EXPECT_THROW(gcp_detail::fileCredentials(*ft, path), GcpAuthError) << json;
    };

    check(R"([])");
    check(R"({"type":5})");
    check(R"({"type":"authorized_user","client_id":123,"client_secret":"s","refresh_token":"r"})");
    check(R"({"type":"authorized_user","client_id":"c","client_secret":"","refresh_token":"r"})");
    check(R"({"type":"service_account","client_email":"e","private_key":"k","token_uri":false})");
    check(R"({"type":"external_account","audience":"a","subject_token_type":"t","token_url":"u",
              "credential_source":{"url":"http://localhost:1/token","headers":{"X":1}}})");
    check(R"({"type":"external_account","audience":"a","subject_token_type":"t","token_url":"u",
              "credential_source":"file"})");
    check(R"({"type":"impersonated_service_account","service_account_impersonation_url":"u",
              "source_credentials":{"type":["authorized_user"]}})");
    check(R"({"type":"impersonated_service_account","service_account_impersonation_url":"u",
              "delegates":"d","source_credentials":{"type":"authorized_user"}})");

    deletePath(tmp);
}

namespace {

GcpCredentials makeToken(std::string accessToken)
{
    return {
        .accessToken = std::move(accessToken), .expiresAt = std::chrono::steady_clock::now() + std::chrono::hours(1)};
}

/** A resolver that hands out `t1`, `t2`, ... and counts its calls. */
struct CountingResolver
{
    std::atomic<int> calls = 0;

    /** If set, calls block until it is ready. */
    std::optional<std::shared_future<void>> gate;

    std::optional<GcpCredentials> operator()()
    {
        if (gate)
            gate->wait();
        return makeToken("t" + std::to_string(++calls));
    }
};

} // anonymous namespace

TEST(GcpCredentialProvider, refreshesAreShared)
{
    CountingResolver resolver;
    std::promise<void> release;
    resolver.gate = release.get_future().share();
    auto provider = gcp_detail::makeGcpCredentialsProvider([&] { return resolver(); });

    std::vector<std::shared_future<std::optional<std::string>>> futures;
    for (int i = 0; i < 10; ++i)
        futures.push_back(provider->refreshToken("t0"));
    release.set_value();

    for (auto & f : futures) {
        auto creds = f.get();
        ASSERT_TRUE(creds);
        EXPECT_EQ(*creds, "t1");
    }
    EXPECT_EQ(resolver.calls, 1);
}

TEST(GcpCredentialProvider, refreshSkippedIfAlreadyRefreshed)
{
    CountingResolver resolver;
    auto provider = gcp_detail::makeGcpCredentialsProvider([&] { return resolver(); });

    EXPECT_EQ(*provider->getToken(), "t1");

    /* The first request rejected with t1 triggers a refresh... */
    EXPECT_EQ(*provider->refreshToken("t1").get(), "t2");

    /* ...and later ones get its result without another fetch. */
    EXPECT_EQ(*provider->refreshToken("t1").get(), "t2");
    EXPECT_EQ(*provider->getToken(), "t2");
    EXPECT_EQ(resolver.calls, 2);
}

TEST(GcpCredentialProvider, coldStartIsShared)
{
    CountingResolver resolver;
    std::promise<void> release;
    resolver.gate = release.get_future().share();
    auto provider = gcp_detail::makeGcpCredentialsProvider([&] { return resolver(); });

    std::vector<std::future<std::optional<std::string>>> results;
    for (int i = 0; i < 8; ++i)
        results.push_back(std::async(std::launch::async, [&] { return provider->getToken(); }));
    release.set_value();

    for (auto & r : results)
        EXPECT_EQ(*r.get(), "t1");
    EXPECT_EQ(resolver.calls, 1);
}

TEST(GcpCredentialProvider, failedRefreshYieldsNoCredentials)
{
    std::atomic<int> calls = 0;
    auto provider = gcp_detail::makeGcpCredentialsProvider([&]() -> std::optional<GcpCredentials> {
        ++calls;
        throw GcpAuthError("token endpoint said no");
    });

    EXPECT_FALSE(provider->refreshToken("t0").get());

    /* The failure is cached like "no credentials". */
    EXPECT_FALSE(provider->getToken());
    EXPECT_EQ(calls, 1);
}

TEST(GcpCredentialProvider, unexpectedErrorsPropagate)
{
    std::atomic<int> calls = 0;
    auto provider = gcp_detail::makeGcpCredentialsProvider([&]() -> std::optional<GcpCredentials> {
        if (++calls == 1)
            throw std::runtime_error("unexpected");
        return makeToken("t2");
    });

    EXPECT_THROW(provider->getToken(), std::runtime_error);

    /* Not cached, so the next call tries again. */
    EXPECT_EQ(*provider->getToken(), "t2");
    EXPECT_EQ(calls, 2);
}

} // namespace nix

#endif
