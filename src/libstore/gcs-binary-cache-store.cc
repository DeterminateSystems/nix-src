#include "nix/store/gcs-binary-cache-store.hh"
#include "nix/store/gcp-creds.hh"
#include "nix/store/gcs-url.hh"
#include "nix/store/nar-info.hh"
#include "nix/store/store-registration.hh"

#include <algorithm>
#include <cassert>
#include <deque>

namespace nix {

class GCSBinaryCacheStore : public virtual S3CompatBinaryCacheStore
{
    void anchor() override;

public:
    GCSBinaryCacheStore(ref<GCSBinaryCacheStoreConfig> config)
        : Store{*config}
        , BinaryCacheStore{*config}
        , HttpBinaryCacheStore{config}
        , S3CompatBinaryCacheStore{config}
        , gcsConfig{config}
    {
    }

protected:
    std::string_view backendName() const override
    {
        return "GCS";
    }

    /**
     * Produce an `https://storage.googleapis.com/<bucket>/<path>`
     * request with the store's token provider attached. There is deliberately
     * no way to configure another endpoint (see `ParsedGCSURL`).
     */
    FileTransferRequest makeRequest(std::string_view path) override
    {
        auto req = HttpBinaryCacheStore::makeRequest(path);
        req.uri = ParsedGCSURL::parse(req.uri.parsed()).toHttpsUrl();

        if (auto up = gcsConfig->userProject.get(); !up.empty())
            req.headers.emplace_back("x-goog-user-project", up);

#if NIX_WITH_GCS_AUTH
        /* FileTransfer gets the token from it, and refreshes it after a 401. */
        req.bearerTokenProvider = credentialProvider.get_ptr();
#endif
        return req;
    }

    void prepareRequest(FileTransferRequest &) const override
    {
        /* makeRequest() already rewrote the URL and attached the token provider;
           nothing left for the multipart path to do. */
    }

    void addUploadHeaders(Headers & headers) const override
    {
        if (auto storageClass = gcsConfig->storageClass.get())
            headers.emplace_back("x-goog-storage-class", *storageClass);
    }

    bool checksumUploadParts() const override
    {
        return true;
    }

    void getNar(const NarInfo & info, Sink & sink) override
    {
        constexpr uint64_t rangeSize = 16 * 1024 * 1024;
        const auto concurrency = gcsConfig->transferConcurrency.get();
        if (concurrency == 1 || info.fileSize < 4 * rangeSize || fileTransferSettings.downloadSpeed.get())
            return BinaryCacheStore::getNar(info, sink);

        checkEnabled();
        auto request = makeRequest(info.url);
        request.forceHttp11 = true;
        auto enqueue = [&](uint64_t offset) {
            request.byteRange = {offset, std::min(rangeSize, info.fileSize - offset), info.fileSize};
            return fileTransfer->enqueueFileTransfer(request);
        };

        try {
            /* Get a strong validator with the first range. Do not expose
               any bytes until we know we can pin subsequent requests. */
            std::string etag;
            {
                auto first = enqueue(0).get();
                if (first.etag.empty() || first.etag.starts_with("W/"))
                    return BinaryCacheStore::getNar(info, sink);
                etag = std::move(first.etag);
                request.headers.emplace_back("If-Match", etag);
                sink(first.data);
            }

            /* Queue in byte order. Only the caller feeds the decompressor,
               even when later ranges arrive first. */
            std::deque<std::future<FileTransferResult>> pending;
            auto consume = [&] {
                auto result = pending.front().get();
                pending.pop_front();
                if (result.etag != etag)
                    throw Error("ETag changed while reading '%s'", request.displayUri());
                sink(result.data);
            };
            for (uint64_t offset = rangeSize; offset < info.fileSize;) {
                pending.push_back(enqueue(offset));
                offset += request.byteRange->length;
                if (pending.size() == concurrency)
                    consume();
            }
            while (!pending.empty())
                consume();
        } catch (FileTransferError & e) {
            if (isMissingFile(e))
                throw NoSuchBinaryCacheFile(
                    "file '%s' does not exist in binary cache '%s'", info.url, config->getHumanReadableURI());
            disable(e);
            throw;
        }
    }

    /**
     * Unlike S3, GCS returns 404 for a missing object to a caller that
     * is allowed to read objects, so a 403 is a real permission problem
     * (e.g. missing `storage.objects.get`, or credentials for the wrong
     * principal). Reporting it as a missing file would make a
     * misconfigured cache look empty.
     */
    bool isMissingFile(const FileTransferError & e) const override
    {
        return e.error == FileTransfer::NotFound;
    }

private:
    ref<GCSBinaryCacheStoreConfig> gcsConfig;

#if NIX_WITH_GCS_AUTH
    /** Caches tokens for the store's lifetime. */
    ref<BearerTokenProvider> credentialProvider = makeGcpCredentialsProvider();
#endif
};

void GCSBinaryCacheStore::anchor() {}

StringSet GCSBinaryCacheStoreConfig::uriSchemes()
{
    return {"gs"};
}

GCSBinaryCacheStoreConfig::GCSBinaryCacheStoreConfig(ParsedURL cacheUri_, const Params & params)
    : StoreConfig(params, FilePathType::Unix)
    , S3CompatBinaryCacheStoreConfig(std::move(cacheUri_), params)
{
    assert(cacheUri.query.empty());
    assert(cacheUri.scheme == "gs");

    validateMultipartSettings();
    if (transferConcurrency < 1 || transferConcurrency > 16)
        throw UsageError("transfer-concurrency must be between 1 and 16");
    if (!multipartUploadBufferLimit.get())
        throw UsageError("multipart-upload-buffer-limit must be positive");
}

size_t GCSBinaryCacheStoreConfig::multipartConcurrency(uint64_t partSize) const
{
    return std::clamp<uint64_t>(multipartUploadBufferLimit.get() / partSize, 1, transferConcurrency.get());
}

GCSBinaryCacheStoreConfig::GCSBinaryCacheStoreConfig(std::string_view bucketName, const Params & params)
    : GCSBinaryCacheStoreConfig(
          ParsedURL{.scheme = "gs", .authority = ParsedURL::Authority{.host = std::string(bucketName)}}, params)
{
}

std::string GCSBinaryCacheStoreConfig::getHumanReadableURI() const
{
    return renderHumanReadableUri({&userProject});
}

std::string GCSBinaryCacheStoreConfig::doc()
{
    return
#include "gcs-binary-cache-store.md"
        ;
}

ref<Store> GCSBinaryCacheStoreConfig::openStore() const
{
    auto sharedThis = std::const_pointer_cast<GCSBinaryCacheStoreConfig>(
        std::static_pointer_cast<const GCSBinaryCacheStoreConfig>(shared_from_this()));
    return make_ref<GCSBinaryCacheStore>(ref{sharedThis});
}

static RegisterStoreImplementation<GCSBinaryCacheStoreConfig> registerGCSBinaryCacheStore;

} // namespace nix
