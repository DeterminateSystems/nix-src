#include "nix/store/s3-compat-binary-cache-store.hh"
#include "nix/util/compression.hh"
#include "nix/util/serialise.hh"
#include "nix/util/thread-pool.hh"
#include "nix/util/util.hh"

#include <algorithm>
#include <deque>
#include <ranges>
#include <regex>
#include <span>

namespace nix {

MakeError(UploadToS3Compat, Error);

void UploadToS3Compat::anchor() {}

void S3CompatBinaryCacheStoreConfig::anchor() {}

void S3CompatBinaryCacheStore::anchor() {}

/* These limits are identical for S3 and the GCS XML API. */
static constexpr uint64_t S3_MIN_PART_SIZE = 5 * 1024 * 1024;           // 5MiB
static constexpr uint64_t S3_MAX_PART_SIZE = 5ULL * 1024 * 1024 * 1024; // 5GiB
static constexpr uint64_t S3_MAX_PART_COUNT = 10000;

S3CompatBinaryCacheStoreConfig::S3CompatBinaryCacheStoreConfig(ParsedURL cacheUri_, const Params & params)
    : StoreConfig(params, FilePathType::Unix)
    , HttpBinaryCacheStoreConfig(std::move(cacheUri_), params)
{
}

void S3CompatBinaryCacheStoreConfig::validateMultipartSettings() const
{
    if (multipartChunkSize < S3_MIN_PART_SIZE)
        throw UsageError(
            "multipart-chunk-size must be at least %s, got %s",
            renderSize(S3_MIN_PART_SIZE),
            renderSize(multipartChunkSize.get()));

    if (multipartChunkSize > S3_MAX_PART_SIZE)
        throw UsageError(
            "multipart-chunk-size must be at most %s, got %s",
            renderSize(S3_MAX_PART_SIZE),
            renderSize(multipartChunkSize.get()));

    if (multipartUpload && multipartThreshold < multipartChunkSize)
        warn(
            "multipart-threshold (%s) is less than multipart-chunk-size (%s), "
            "which may result in single-part multipart uploads",
            renderSize(multipartThreshold.get()),
            renderSize(multipartChunkSize.get()));
}

void S3CompatBinaryCacheStoreConfig::copyUriParams(
    const Params & params, const std::set<const AbstractSetting *> & uriSettings)
{
    auto names = std::views::transform(uriSettings, [](const AbstractSetting * s) { return s->name; });
    for (const auto & [key, value] : params)
        if (std::ranges::contains(names, key))
            cacheUri.query[key] = value;
}

std::string
S3CompatBinaryCacheStoreConfig::renderHumanReadableUri(const std::set<const AbstractSetting *> & uriSettings) const
{
    auto reference = getReference();
    Params relevantParams;
    for (const auto * setting : uriSettings)
        if (setting->overridden)
            relevantParams.insert({setting->name, reference.params.at(setting->name)});
    reference.params = std::move(relevantParams);
    return reference.render();
}

struct S3CompatBinaryCacheStore::MultipartSink : Sink
{
    S3CompatBinaryCacheStore & store;
    std::string_view path;
    std::string uploadId;
    std::string::size_type chunkSize;

    std::vector<std::string> partEtags;
    std::string buffer;

    /* UploadData borrows its source. Keep it at a stable address until
       FileTransfer finishes all attempts, including authentication retries. */
    struct Part
    {
        StringSource payload;
        std::future<void> prepared;
        std::future<FileTransferResult> result;

        explicit Part(std::string chunk)
            : payload(std::move(chunk))
        {
        }
    };

    std::deque<Part> pending;
    size_t concurrency;
    uint64_t remaining;
    std::optional<ThreadPool> checksums;

    /**
     * Whether the upload was completed. If not, the destructor aborts
     * it, whatever the failure was (e.g. a failed part upload, an
     * error reading the source, or an interrupt).
     */
    bool completed = false;

    MultipartSink(
        S3CompatBinaryCacheStore & store,
        std::string_view path,
        uint64_t sizeHint,
        std::string_view mimeType,
        std::optional<Headers> headers);

    ~MultipartSink();

    void operator()(std::string_view data) override;
    void finish();
    void uploadChunk(std::string chunk);
    void finishPart();
};

void S3CompatBinaryCacheStore::upsertFile(
    const std::string & path, RestartableSource & source, const std::string & mimeType, uint64_t sizeHint)
{
    auto doUpload = [&](RestartableSource & src, uint64_t size, std::optional<Headers> headers) {
        Headers uploadHeaders = headers.value_or(Headers());
        addUploadHeaders(uploadHeaders);

        /* GCS checks Content-MD5 on the PUT carrying each part. Its
           multipart initiation request has an empty body. */
        bool multipart = s3CompatConfig->multipartUpload && size > s3CompatConfig->multipartThreshold;
        if (!multipart || !checksumUploadParts()) {
            HashSink hashSink(HashAlgorithm::MD5);
            src.drainInto(hashSink);
            auto [hash, gotLength] = hashSink.finish();
            /* Use this opportunity to check that the upload size matches what we expect. */
            if (gotLength != size)
                throw Error("unexpected size for upload '%s', expected %d, got: %d", path, size, gotLength);
            /* The Base64 encoded 128-bit MD5 digest of the message (without the headers) according to RFC 1864:
               https://docs.aws.amazon.com/AmazonS3/latest/API/API_PutObject.html */
            uploadHeaders.push_back({"Content-MD5", hash.to_string(HashFormat::Base64, /*includeAlgo=*/false)});
            src.restart(); /* Seek to the beginning. */
        }

        if (multipart) {
            uploadMultipart(path, src, size, mimeType, std::move(uploadHeaders));
        } else {
            upload(path, src, size, mimeType, std::move(uploadHeaders));
        }
    };

    try {
        if (auto compressionMethod = getCompressionMethod(path)) {
            StringSource compressed(compress(*compressionMethod, source));
            /* TODO: Validate that this is a valid content encoding. We probably shouldn't set non-standard values here.
             */
            Headers headers = {{"Content-Encoding", showCompressionAlgo(*compressionMethod)}};
            doUpload(compressed, compressed.s.size(), std::move(headers));
        } else {
            doUpload(source, sizeHint, std::nullopt);
        }
    } catch (FileTransferError & e) {
        UploadToS3Compat err(e.message());
        err.addTrace({}, "while uploading to %s binary cache at '%s'", backendName(), config->cacheUri.to_string());
        throw std::move(err);
    }
}

void S3CompatBinaryCacheStore::upload(
    std::string_view path,
    RestartableSource & source,
    uint64_t sizeHint,
    std::string_view mimeType,
    std::optional<Headers> headers)
{
    debug("using %s regular upload for '%s' (%d bytes)", backendName(), path, sizeHint);
    if (sizeHint > S3_MAX_PART_SIZE)
        throw Error(
            "file too large for %s upload without multipart: %s would exceed maximum size of %s. Consider enabling multipart-upload.",
            backendName(),
            renderSize(sizeHint),
            renderSize(S3_MAX_PART_SIZE));

    HttpBinaryCacheStore::upload(path, source, sizeHint, mimeType, std::move(headers));
}

void S3CompatBinaryCacheStore::uploadMultipart(
    std::string_view path,
    RestartableSource & source,
    uint64_t sizeHint,
    std::string_view mimeType,
    std::optional<Headers> headers)
{
    debug("using %s multipart upload for '%s' (%d bytes)", backendName(), path, sizeHint);
    MultipartSink sink(*this, path, sizeHint, mimeType, std::move(headers));
    source.drainInto(sink);
    sink.finish();
}

S3CompatBinaryCacheStore::MultipartSink::MultipartSink(
    S3CompatBinaryCacheStore & store,
    std::string_view path,
    uint64_t sizeHint,
    std::string_view mimeType,
    std::optional<Headers> headers)
    : store(store)
    , path(path)
    , remaining(sizeHint)
{
    // Calculate chunk size and estimated parts
    chunkSize = store.s3CompatConfig->multipartChunkSize;
    uint64_t estimatedParts = (sizeHint + chunkSize - 1) / chunkSize; // ceil division

    if (estimatedParts > S3_MAX_PART_COUNT) {
        // Equivalent to ceil(sizeHint / S3_MAX_PART_COUNT)
        uint64_t minChunkSize = (sizeHint + S3_MAX_PART_COUNT - 1) / S3_MAX_PART_COUNT;

        if (minChunkSize > S3_MAX_PART_SIZE) {
            throw Error(
                "file too large for %s multipart upload: %s would require chunk size of %s "
                "(max %s) to stay within %d part limit",
                store.backendName(),
                renderSize(sizeHint),
                renderSize(minChunkSize),
                renderSize(S3_MAX_PART_SIZE),
                S3_MAX_PART_COUNT);
        }

        warn(
            "adjusting %s multipart chunk size from %s to %s "
            "to stay within %d part limit for %s file",
            store.backendName(),
            renderSize(store.s3CompatConfig->multipartChunkSize.get()),
            renderSize(minChunkSize),
            S3_MAX_PART_COUNT,
            renderSize(sizeHint));

        chunkSize = minChunkSize;
        estimatedParts = S3_MAX_PART_COUNT;
    }

    concurrency = store.s3CompatConfig->multipartConcurrency(chunkSize);
    /* ThreadPool counts the calling thread. Leave the caller free to
       read the source and use at most three workers for checksums. */
    if (concurrency > 1 && store.checksumUploadParts())
        checksums.emplace(std::min<size_t>(concurrency + 1, 4));
    partEtags.reserve(estimatedParts);
    uploadId = store.createMultipartUpload(path, mimeType, std::move(headers));
}

void S3CompatBinaryCacheStore::MultipartSink::operator()(std::string_view data)
{
    if (data.size() > remaining)
        throw Error("unexpected size for upload '%s': more data than expected", path);
    remaining -= data.size();
    while (!data.empty()) {
        if (buffer.empty())
            buffer.reserve(chunkSize);
        auto n = std::min(data.size(), chunkSize - buffer.size());
        buffer.append(data.substr(0, n));
        data.remove_prefix(n);
        if (buffer.size() == chunkSize)
            uploadChunk(std::exchange(buffer, {}));
    }
}

void S3CompatBinaryCacheStore::MultipartSink::finish()
{
    if (remaining)
        throw Error("unexpected size for upload '%s': missing %d bytes", path, remaining);
    if (!buffer.empty()) {
        uploadChunk(std::move(buffer));
    }
    while (!pending.empty())
        finishPart();

    try {
        if (partEtags.empty()) {
            throw Error("no data read from stream");
        }
        store.completeMultipartUpload(path, uploadId, partEtags);
        completed = true;
    } catch (Error & e) {
        e.addTrace({}, "while finishing %s multipart upload", store.backendName());
        throw;
    }
}

S3CompatBinaryCacheStore::MultipartSink::~MultipartSink()
{
    if (!completed) {
        /* Stop workers before inspecting their futures. No new PUT may
           be submitted after we start draining the outstanding ones. */
        if (checksums)
            checksums->shutdown();
        for (auto & part : pending)
            if (part.result.valid())
                part.result.wait();
        store.abortMultipartUpload(path, uploadId);
    }
}

void S3CompatBinaryCacheStore::MultipartSink::uploadChunk(std::string chunk)
{
    auto partNumber = partEtags.size() + pending.size() + 1;
    if (partNumber > S3_MAX_PART_COUNT)
        throw Error("%s multipart upload exceeded %d part limit", store.backendName(), S3_MAX_PART_COUNT);

    auto req = store.makeRequest(path);
    req.method = HttpMethod::Put;
    store.prepareRequest(req);
    auto url = req.uri.parsed();
    url.query["partNumber"] = std::to_string(partNumber);
    url.query["uploadId"] = uploadId;
    req.uri = VerbatimURL(url);
    req.forceHttp11 = concurrency > 1;
    req.mimeType = "application/octet-stream";
    auto & part = pending.emplace_back(std::move(chunk));
    req.data = {part.payload};
    auto send = [this, &part, req = std::move(req)]() mutable {
        if (store.checksumUploadParts()) {
            auto md5 = hashString(HashAlgorithm::MD5, part.payload.s);
            req.headers.emplace_back("Content-MD5", md5.to_string(HashFormat::Base64, /*includeAlgo=*/false));
        }
        part.result = store.fileTransfer->enqueueFileTransfer(req);
    };
    if (checksums) {
        std::packaged_task<void()> prepare(std::move(send));
        part.prepared = prepare.get_future();
        checksums->enqueue(std::move(prepare));
    } else
        send();
    if (pending.size() == concurrency)
        finishPart();
}

void S3CompatBinaryCacheStore::MultipartSink::finishPart()
{
    const auto partNumber = partEtags.size() + 1;
    try {
        if (pending.front().prepared.valid())
            pending.front().prepared.get();
        auto result = pending.front().result.get();
        pending.pop_front();
        if (result.etag.empty())
            throw Error("%s UploadPart response missing ETag for part %d", store.backendName(), partNumber);
        debug("Part %d uploaded, ETag: %s", partNumber, result.etag);
        partEtags.push_back(std::move(result.etag));
    } catch (Error & e) {
        e.addTrace({}, "while uploading part %d of %s multipart upload", partNumber, store.backendName());
        throw;
    }
}

std::string S3CompatBinaryCacheStore::createMultipartUpload(
    std::string_view key, std::string_view mimeType, std::optional<Headers> headers)
{
    auto req = makeRequest(key);

    // For S3, prepareRequest() converts s3:// to https:// but strips query parameters.
    // Call it first, then add the multipart parameters.
    prepareRequest(req);

    auto url = req.uri.parsed();
    url.query["uploads"] = "";
    req.uri = VerbatimURL(url);

    req.method = HttpMethod::Post;
    StringSource payload{std::string_view("")};
    req.data = {payload};
    req.mimeType = mimeType;

    if (headers) {
        req.headers.reserve(req.headers.size() + headers->size());
        std::move(headers->begin(), headers->end(), std::back_inserter(req.headers));
    }

    auto result = fileTransfer->enqueueFileTransfer(req).get();

    std::regex uploadIdRegex("<UploadId>([^<]+)</UploadId>");
    std::smatch match;

    if (std::regex_search(result.data, match, uploadIdRegex)) {
        return match[1];
    }

    throw Error("%s CreateMultipartUpload response missing <UploadId>", backendName());
}

void S3CompatBinaryCacheStore::abortMultipartUpload(std::string_view key, std::string_view uploadId) noexcept
{
    try {
        auto req = makeRequest(key);
        prepareRequest(req);

        auto url = req.uri.parsed();
        url.query["uploadId"] = uploadId;
        req.uri = VerbatimURL(url);
        req.method = HttpMethod::Delete;

        (void) fileTransfer->enqueueFileTransfer(req).get();
    } catch (...) {
        ignoreExceptionInDestructor();
    }
}

void S3CompatBinaryCacheStore::completeMultipartUpload(
    std::string_view key, std::string_view uploadId, std::span<const std::string> partEtags)
{
    auto req = makeRequest(key);
    prepareRequest(req);

    auto url = req.uri.parsed();
    url.query["uploadId"] = uploadId;
    req.uri = VerbatimURL(url);
    req.method = HttpMethod::Post;

    std::string xml = "<CompleteMultipartUpload>";
    for (const auto & [idx, etag] : enumerate(partEtags)) {
        xml += "<Part>";
        // S3 part numbers are 1-indexed, but vector indices are 0-indexed
        xml += "<PartNumber>" + std::to_string(idx + 1) + "</PartNumber>";
        xml += "<ETag>" + etag + "</ETag>";
        xml += "</Part>";
    }
    xml += "</CompleteMultipartUpload>";

    debug("%s CompleteMultipartUpload XML (%d parts): %s", backendName(), partEtags.size(), xml);

    StringSource payload{xml};
    req.data = {payload};
    req.mimeType = "text/xml";

    (void) fileTransfer->enqueueFileTransfer(req).get();

    debug("%s multipart upload completed: %d parts uploaded for '%s'", backendName(), partEtags.size(), key);
}

} // namespace nix
