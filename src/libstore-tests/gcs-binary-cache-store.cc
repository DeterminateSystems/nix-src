#include "nix/store/gcs-binary-cache-store.hh"

#include <gtest/gtest.h>

namespace nix {

TEST(GCSBinaryCacheStore, parsesParams)
{
    Store::Config::Params params{
        {"user-project", "billing-proj"},
        {"storage-class", "NEARLINE"},
    };
    GCSBinaryCacheStoreConfig config{"my-bucket", params};

    EXPECT_EQ(config.cacheUri.scheme, "gs");
    EXPECT_TRUE(config.cacheUri.query.empty());
    EXPECT_EQ(config.userProject.get(), "billing-proj");
    EXPECT_EQ(config.transferConcurrency.get(), 1u);
    EXPECT_EQ(config.storageClass.get(), std::optional<std::string>{"NEARLINE"});
}

TEST(GCSBinaryCacheStore, transferConcurrency)
{
    GCSBinaryCacheStoreConfig config{"my-bucket", {{"transfer-concurrency", "8"}}};
    EXPECT_EQ(config.transferConcurrency.get(), 8u);
    EXPECT_FALSE(config.multipartUpload.get());
    EXPECT_TRUE(config.cacheUri.query.empty());
    EXPECT_THROW((GCSBinaryCacheStoreConfig{"my-bucket", {{"transfer-concurrency", "0"}}}), UsageError);
    EXPECT_THROW((GCSBinaryCacheStoreConfig{"my-bucket", {{"transfer-concurrency", "17"}}}), UsageError);
}

TEST(GCSBinaryCacheStore, rejectsTooSmallChunkSize)
{
    EXPECT_THROW(
        (GCSBinaryCacheStoreConfig{"foobar", {{"multipart-upload", "true"}, {"multipart-chunk-size", "1048576"}}}),
        UsageError);
}

} // namespace nix
