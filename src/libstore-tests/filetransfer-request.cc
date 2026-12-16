#include <gtest/gtest.h>

#include "nix/store/filetransfer.hh"

namespace nix {

namespace {
std::optional<std::string> findHeader(const Headers & hs, std::string_view name)
{
    for (auto & [k, v] : hs)
        if (k == name)
            return v;
    return std::nullopt;
}
} // anonymous namespace

TEST(FileTransferRequest, displayUriStripsUserinfo)
{
    FileTransferRequest req(VerbatimURL{std::string{"https://alice:s3cr3t@example.org:8443/path/file.toml?x=1"}});
    // uri itself is untouched (used for CURLOPT_URL, result.urls, cache keys).
    EXPECT_EQ(req.uri.to_string(), "https://alice:s3cr3t@example.org:8443/path/file.toml?x=1");
    // displayUri() drops the userinfo for diagnostics.
    EXPECT_EQ(req.displayUri(), "https://example.org:8443/path/file.toml?x=1");

    FileTransferRequest plain(VerbatimURL{std::string{"https://example.org/file"}});
    EXPECT_EQ(plain.displayUri(), "https://example.org/file");
}

TEST(FileTransferRequestGCS, rewritesUrlAndUserProject)
{
    FileTransferRequest req(VerbatimURL{std::string{"gs://my-bucket/nar/abc.nar.xz?user-project=billing"}});
    req.setupForGCS();

    EXPECT_EQ(req.uri.to_string(), "https://storage.googleapis.com/my-bucket/nar/abc.nar.xz");
    EXPECT_EQ(findHeader(req.headers, "x-goog-user-project"), std::optional<std::string>{"billing"});
}

TEST(FixedBearerTokenProvider, returnsTokenAndDoesNotRefresh)
{
    auto provider = makeFixedBearerTokenProvider("forwarded-token");
    EXPECT_EQ(provider->getToken(), std::optional<std::string>{"forwarded-token"});
    /* A 401 isn't retried: another process obtained the token, so we can't get a new one. */
    EXPECT_FALSE(provider->canRefresh());
    EXPECT_EQ(provider->refreshToken("forwarded-token").get(), std::nullopt);
}

TEST(FixedBearerTokenProvider, noTokenMeansAnonymous)
{
    auto provider = makeFixedBearerTokenProvider(std::nullopt);
    EXPECT_EQ(provider->getToken(), std::nullopt);
}

} // namespace nix
