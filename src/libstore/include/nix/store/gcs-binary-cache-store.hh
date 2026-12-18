#pragma once
///@file

#include "nix/store/gcs-url.hh"
#include "nix/store/s3-compat-binary-cache-store.hh"

namespace nix {

struct GCSBinaryCacheStoreConfig : S3CompatBinaryCacheStoreConfig
{
    GCSBinaryCacheStoreConfig(const Params & params)
        : StoreConfig(params, FilePathType::Unix)
        , S3CompatBinaryCacheStoreConfig(params)
    {
    }

    GCSBinaryCacheStoreConfig(ParsedURL cacheUri, const Params & params);

    GCSBinaryCacheStoreConfig(std::string_view bucketName, const Params & params);

    Setting<unsigned int> transferConcurrency{
        this,
        1,
        "transfer-concurrency",
        R"(
          Maximum simultaneous requests per large NAR download or multipart upload (1 to 16).
          The default of 1 keeps ordinary streaming downloads and sequential uploads.
          Higher values use separate HTTP/1.1 connections and buffer up to 16 MiB per
          download request or one multipart chunk per upload request. Uploads also
          require `multipart-upload=true` and respect `multipart-upload-buffer-limit`.
        )"};

    Setting<uint64_t> multipartUploadBufferLimit{
        this,
        256 * 1024 * 1024,
        "multipart-upload-buffer-limit",
        R"(
          Maximum bytes of part data buffered for one multipart upload (default 256 MiB).
          Nix reduces concurrency to fit whole parts, always allowing at least one part.
          This excludes other process memory and does not affect downloads.
        )"};

    size_t multipartConcurrency(uint64_t partSize) const override;

    Setting<std::string> userProject{
        this,
        "",
        "user-project",
        R"(
          The Google Cloud project to bill for access to a requester-pays
          bucket. Sent as the `x-goog-user-project` header.
        )"};

    Setting<std::optional<std::string>> storageClass{
        this,
        std::nullopt,
        "storage-class",
        R"(
          The GCS storage class to use for uploaded objects. When not set
          (default), uses the bucket's default storage class. Valid values
          include `STANDARD`, `NEARLINE`, `COLDLINE`, and `ARCHIVE`.

          See the GCS documentation for details:
          https://cloud.google.com/storage/docs/storage-classes
        )"};

    static const std::string name()
    {
        return "GCS Binary Cache Store";
    }

    static StringSet uriSchemes();

    static std::string doc();

    std::string getHumanReadableURI() const override;

    ref<Store> openStore() const override;
};

} // namespace nix
