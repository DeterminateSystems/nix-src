#include "nix/fetchers/tarball-cache.hh"
#include "nix/util/system-error.hh"
#include "nix/fetchers/cache.hh"
#include "nix/fetchers/fetch-settings.hh"
#include "nix/store/sqlite.hh"
#include "nix/util/file-descriptor.hh"
#include "nix/util/file-system.hh"
#include "nix/util/git.hh"
#include "nix/util/pool.hh"
#include "nix/util/serialise.hh"
#include "nix/util/signals.hh"
#include "nix/util/sync.hh"
#include "nix/util/users.hh"
#include "nix/util/util.hh"

#include <boost/unordered/unordered_flat_map.hpp>
#include <boost/unordered/unordered_flat_set.hpp>

#include <zstd.h>

#include <cstring>
#include <limits>
#include <map>
#include <mutex>

#include <unistd.h>

namespace nix::fetchers {

namespace {

const char * schema = R"sql(

-- A blob is stored as a sequence of chunks of at most `chunkSize` bytes, each compressed independently. The `Blobs`
-- row is written after all of its chunks, so its existence implies that the blob is complete.
create table if not exists Blobs (
    oid  blob primary key not null,
    size integer not null
);

create table if not exists BlobChunks (
    oid         blob not null,
    seq         integer not null,
    size        integer not null,
    compression integer not null,
    data        blob not null,
    primary key (oid, seq)
);

-- `entries` is a sequence of: mode (4 bytes LE), name length (2 bytes LE), name, child oid (20 bytes).
create table if not exists Trees (
    oid     blob primary key not null,
    entries blob not null
);

)sql";

/**
 * Values of the `BlobChunks.compression` column.
 */
enum struct Compression : int64_t {
    None = 0,
    Zstd = 1,
};

/**
 * The maximum (uncompressed) size of a blob chunk. Files larger than this are spilled to a temporary file during
 * import, so this bounds the memory used per file.
 *
 * Note: this is part of the on-disk format. Chunks left behind by an interrupted import are reused by a later import
 * of the same blob (`insert or ignore`), which is only correct if the chunk size is unchanged. So changing it requires
 * a new database file name.
 */
constexpr size_t chunkSize = 1024 * 1024;

template<typename T>
void appendLE(std::string & s, T n)
{
    unsigned char buf[sizeof(T)];
    writeLittleEndian<T>(buf, n);
    s.append((const char *) buf, sizeof(T));
}

/**
 * Read a little-endian integer from the start of `s` and advance `s` past it.
 */
template<typename T>
T readLE(std::string_view & s)
{
    if (s.size() < sizeof(T))
        throw Error("tarball cache contains a truncated value");
    auto n = readLittleEndian<T>((const unsigned char *) s.data());
    s.remove_prefix(sizeof(T));
    return n;
}

/**
 * Read `n` bytes from the start of `s` and advance `s` past them.
 */
std::string_view readBytes(std::string_view & s, size_t n)
{
    if (s.size() < n)
        throw Error("tarball cache contains a truncated value");
    auto res = s.substr(0, n);
    s.remove_prefix(n);
    return res;
}

/**
 * Read a Git object ID from the start of `s` and advance `s` past it.
 */
Hash readOid(std::string_view & s)
{
    Hash oid(HashAlgorithm::SHA1);
    auto bytes = readBytes(s, oid.hashSize);
    memcpy(oid.hash, bytes.data(), oid.hashSize);
    return oid;
}

Hash hashBlob(std::string_view contents)
{
    HashSink sink(HashAlgorithm::SHA1);
    git::dumpBlobPrefix(contents.size(), sink);
    sink(contents);
    return sink.finish().hash;
}

/* Note: we call libzstd directly rather than using `compress()` / `makeDecompressionSink()` from
   `nix/util/compression.hh`. The latter set up a new zstd context (or for decompression, a libarchive reader) for every
   call, which is expensive when (de)compressing a large number of small blobs: it made importing and reading Nixpkgs
   about 60% slower. Here we reuse one zstd context per thread instead.

   The zstd contexts are per-thread, but they're only used for the duration of a single (de)compression call, so
   they're never shared between fibers running on the same thread. */

/**
 * Compress `contents` using zstd. Return `std::nullopt` if that doesn't make it smaller.
 */
std::optional<std::string> compress(std::string_view contents)
{
    if (contents.empty())
        return std::nullopt;

    thread_local std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> cctx{ZSTD_createCCtx(), ZSTD_freeCCtx};
    if (!cctx)
        throw Error("unable to create a zstd compression context");

    std::string res;
    res.resize(ZSTD_compressBound(contents.size()));
    auto n =
        ZSTD_compressCCtx(cctx.get(), res.data(), res.size(), contents.data(), contents.size(), ZSTD_CLEVEL_DEFAULT);
    if (ZSTD_isError(n))
        throw Error("zstd compression failed: %s", ZSTD_getErrorName(n));
    if (n >= contents.size())
        return std::nullopt;
    res.resize(n);
    return res;
}

std::string decompress(std::string_view data, uint64_t size)
{
    thread_local std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> dctx{ZSTD_createDCtx(), ZSTD_freeDCtx};
    if (!dctx)
        throw Error("unable to create a zstd decompression context");

    std::string res;
    res.resize(size);
    auto n = ZSTD_decompressDCtx(dctx.get(), res.data(), res.size(), data.data(), data.size());
    if (ZSTD_isError(n))
        throw Error("zstd decompression failed: %s", ZSTD_getErrorName(n));
    if (n != size)
        throw Error("blob in tarball cache has size %d, expected %d", n, size);
    return res;
}

struct Entry
{
    git::Mode mode;
    Hash oid;
};

using Dir = std::map<std::string, Entry>;

struct Connection
{
    SQLite db;
    SQLiteStmt hasTree, queryEntries, hasBlob, queryBlob, insertBlob, insertChunk, insertTree;

    Connection(const std::filesystem::path & dbPath)
    {
        /* Note: we always use WAL mode (regardless of the `use-sqlite-wal` setting, which is about the store
           database), since the cache's concurrency relies on it: readers don't block the writer, and the sink keeps
           read transactions open for the duration of an import. In rollback-journal mode, the latter would block
           the import's own writes. */
        db = SQLite(dbPath, {.useWAL = true});
        db.exec("pragma synchronous = normal");
        /* Read pages via mmap rather than pread(). This reduces system time (and thus cold imports and copying
           trees to the store) by about 7%. Writes still go through write(). */
        db.exec("pragma mmap_size = 1073741824");
        /* A larger page cache (16 MiB instead of 2 MiB) avoids spilling dirty pages to the WAL in the middle of a
           write transaction. */
        db.exec("pragma cache_size = -16384");

        hasTree.create(db, "select 1 from Trees where oid = ?");
        queryEntries.create(db, "select entries from Trees where oid = ?");
        hasBlob.create(db, "select 1 from Blobs where oid = ?");
        queryBlob.create(
            db,
            "select b.size, c.seq, c.size, c.compression, c.data from Blobs b join BlobChunks c on c.oid = b.oid "
            "where b.oid = ? order by c.seq");
        insertBlob.create(db, "insert or ignore into Blobs(oid, size) values (?, ?)");
        insertChunk.create(
            db, "insert or ignore into BlobChunks(oid, seq, size, compression, data) values (?, ?, ?, ?, ?)");
        insertTree.create(db, "insert or ignore into Trees(oid, entries) values (?, ?)");
    }
};

/**
 * A blob chunk that is ready to be written to the database.
 */
struct PendingChunk
{
    Hash oid;
    uint64_t seq;
    uint64_t size;
    Compression compression;
    std::string data;
};

/**
 * A blob whose chunks have all been queued for writing.
 */
struct PendingBlob
{
    Hash oid;
    uint64_t size;
};

/**
 * Rows waiting to be written to the database in a single transaction. Chunks are written before blobs, so a blob
 * must be added after its chunks.
 */
struct Pending
{
    std::vector<PendingChunk> chunks;
    std::vector<PendingBlob> blobs;

    /** Total size of `chunks[*].data`. */
    size_t size = 0;

    void addChunk(PendingChunk && chunk)
    {
        size += chunk.data.size();
        chunks.push_back(std::move(chunk));
    }

    void clear()
    {
        chunks.clear();
        blobs.clear();
        size = 0;
    }
};

/**
 * A tree that is ready to be written to the database.
 */
struct PendingTree
{
    Hash oid;

    /** The value of the `Trees.entries` column. */
    std::string entries;
};

/**
 * Compress `contents` into a chunk of a blob.
 */
PendingChunk makeChunk(const Hash & oid, uint64_t seq, std::string_view contents)
{
    PendingChunk chunk{.oid = oid, .seq = seq, .size = contents.size()};
    if (auto compressed = compress(contents)) {
        chunk.compression = Compression::Zstd;
        chunk.data = std::move(*compressed);
    } else {
        chunk.compression = Compression::None;
        chunk.data = contents;
    }
    return chunk;
}

struct TarballCacheImpl : TarballCache, std::enable_shared_from_this<TarballCacheImpl>
{
    std::filesystem::path dbPath;

    /**
     * SQLite connections. Every thread that accesses the database
     * takes its own connection from this pool.
     */
    Pool<Connection> pool;

    /**
     * Mutex to serialize write transactions within this process, since SQLite only allows one writer at a time anyway.
     * (Writers in other processes are handled by SQLite's busy handler.)
     */
    std::mutex writeMutex;

    TarballCacheImpl(std::filesystem::path _dbPath)
        : dbPath(std::move(_dbPath))
        , pool(std::numeric_limits<size_t>::max(), [this]() { return make_ref<Connection>(dbPath); })
    {
        createDirs(dbPath.parent_path());

        SQLite db(dbPath, {.useWAL = true});
        db.exec("pragma main.journal_mode = wal");
        db.exec(schema);
    }

    bool hasTree(const Hash & treeHash) override
    {
        auto conn(pool.get());
        return conn->hasTree.use().apply(treeHash.hash, treeHash.hashSize).next();
    }

    ref<const Dir> readTree(const Hash & treeHash)
    {
        auto dir = make_ref<Dir>();
        auto conn(pool.get());
        auto stmt(conn->queryEntries.use().apply(treeHash.hash, treeHash.hashSize));
        if (!stmt.next())
            throw Error("tree '%s' is missing from the tarball cache", treeHash.gitRev());
        auto data = stmt.getBlob(0);
        while (!data.empty()) {
            auto rawMode = readLE<uint32_t>(data);
            auto mode = git::decodeMode(rawMode);
            if (!mode)
                throw Error("tarball cache contains an entry with unknown mode %o", rawMode);
            auto nameLen = readLE<uint16_t>(data);
            std::string name(readBytes(data, nameLen));
            auto oid = readOid(data);
            dir->emplace(std::move(name), Entry{.mode = *mode, .oid = oid});
        }
        return dir;
    }

    void readBlob(const Hash & oid, Sink & sink, fun<void(uint64_t)> sizeCallback)
    {
        auto conn(pool.get());
        auto stmt(conn->queryBlob.use().apply(oid.hash, oid.hashSize));

        auto corrupt = [&](std::string_view what) {
            throw Error("blob '%s' in the tarball cache is corrupt: %s", oid.gitRev(), what);
        };

        uint64_t size = 0, seq = 0, bytesRead = 0;

        while (stmt.next()) {
            if (seq == 0) {
                size = stmt.getInt(0);
                sizeCallback(size);
            }

            if ((uint64_t) stmt.getInt(1) != seq)
                corrupt(fmt("chunk %d is missing", seq));

            uint64_t chunkLen = stmt.getInt(2);
            auto compression = (Compression) stmt.getInt(3);
            auto data = stmt.getBlob(4);

            /* Check the chunk size before trusting it (e.g. to allocate a decompression buffer). */
            if (chunkLen > chunkSize || chunkLen > size - bytesRead)
                corrupt(fmt("chunk %d has an impossible size %d", seq, chunkLen));

            switch (compression) {
            case Compression::None:
                if (data.size() != chunkLen)
                    corrupt(fmt("chunk %d has size %d, expected %d", seq, data.size(), chunkLen));
                sink(data);
                break;
            case Compression::Zstd:
                sink(decompress(data, chunkLen));
                break;
            default:
                corrupt(fmt("unknown compression type %d", (int64_t) compression));
            }

            bytesRead += chunkLen;
            seq++;
        }

        if (seq == 0)
            throw Error("blob '%s' is missing from the tarball cache", oid.gitRev());

        if (bytesRead != size)
            corrupt(fmt("expected %d bytes, got %d", size, bytesRead));
    }

    /**
     * Write the chunks and blobs in `pending` to the database in a single transaction.
     */
    void writePending(const Pending & pending)
    {
        if (pending.chunks.empty() && pending.blobs.empty())
            return;
        std::lock_guard lock(writeMutex);
        auto conn(pool.get());
        retrySQLite<void>([&]() {
            SQLiteTxn txn(conn->db);
            for (auto & chunk : pending.chunks)
                conn->insertChunk.use()
                    .apply(chunk.oid.hash, chunk.oid.hashSize)
                    .apply((int64_t) chunk.seq)
                    .apply((int64_t) chunk.size)
                    .apply((int64_t) chunk.compression)
                    .apply((const unsigned char *) chunk.data.data(), chunk.data.size())
                    .exec();
            for (auto & blob : pending.blobs)
                conn->insertBlob.use().apply(blob.oid.hash, blob.oid.hashSize).apply((int64_t) blob.size).exec();
            txn.commit();
        });
    }

    ref<SourceAccessor> getAccessor(const Hash & treeHash, std::string displayPrefix) override;

    ref<merkle::FileSinkBuilder> getFileSinkBuilder() override;

    Hash treeHashToNarHash(const Settings & settings, const Hash & treeHash) override
    {
        auto accessor = getAccessor(treeHash, "");

        Cache::Key cacheKey{"treeHashToNarHash", {{"treeHash", treeHash.gitRev()}}};

        if (auto res = settings.getCache()->lookup(cacheKey))
            return Hash::parseAny(getStrAttr(*res, "narHash"), HashAlgorithm::SHA256);

        auto narHash = accessor->hashPath(CanonPath::root);

        settings.getCache()->upsert(cacheKey, Attrs({{"narHash", narHash.to_string(HashFormat::SRI, true)}}));

        return narHash;
    }

    Hash dereferenceSingletonDirectory(const Hash & treeHash) override
    {
        auto dir = readTree(treeHash);
        if (dir->size() == 1 && dir->begin()->second.mode == git::Mode::Directory)
            return dir->begin()->second.oid;
        return treeHash;
    }
};

struct TarballCacheAccessor : SourceAccessor
{
    ref<TarballCacheImpl> cache;

    Hash root;

    /**
     * Cache of directory listings. A null value denotes a path that is not a directory.
     */
    SharedSync<boost::unordered_flat_map<CanonPath, std::shared_ptr<const Dir>>> dirCache;

    TarballCacheAccessor(ref<TarballCacheImpl> cache, const Hash & root)
        : cache(cache)
        , root(root)
    {
        if (!cache->hasTree(root))
            throw Error("tree '%s' is missing from the tarball cache", root.gitRev());
        fingerprint = GitAccessorOptions{}.makeFingerprint(root);
    }

    void anchor() override {}

    /**
     * Return the contents of the directory `path`, or null if `path` doesn't exist or is not a directory.
     */
    std::shared_ptr<const Dir> getDir(const CanonPath & path)
    {
        {
            auto dirCache_(dirCache.readLock());
            if (auto i = dirCache_->find(path); i != dirCache_->end())
                return i->second;
        }

        std::shared_ptr<const Dir> dir;
        if (auto entry = lookup(path); entry && entry->mode == git::Mode::Directory)
            dir = cache->readTree(entry->oid).get_ptr();

        dirCache.lock()->emplace(path, dir);

        return dir;
    }

    std::optional<Entry> lookup(const CanonPath & path)
    {
        if (path.isRoot())
            return Entry{.mode = git::Mode::Directory, .oid = root};

        auto dir = getDir(*path.parent());
        if (!dir)
            return std::nullopt;

        auto i = dir->find(std::string(*path.baseName()));
        if (i == dir->end())
            return std::nullopt;

        return i->second;
    }

    Entry need(const CanonPath & path)
    {
        auto entry = lookup(path);
        if (!entry)
            throw FileNotFound("path '%s' does not exist", showPath(path));
        return *entry;
    }

    void readFile(const CanonPath & path, Sink & sink, fun<void(uint64_t)> sizeCallback) override
    {
        auto entry = need(path);
        if (entry.mode != git::Mode::Regular && entry.mode != git::Mode::Executable)
            throw Error("'%s' is not a regular file", showPath(path));
        cache->readBlob(entry.oid, sink, sizeCallback);
    }

    bool pathExists(const CanonPath & path) override
    {
        return (bool) lookup(path);
    }

    std::optional<Stat> maybeLstat(const CanonPath & path) override
    {
        auto entry = lookup(path);
        if (!entry)
            return std::nullopt;

        switch (entry->mode) {
        case git::Mode::Directory:
            return Stat{.type = tDirectory};
        case git::Mode::Regular:
            return Stat{.type = tRegular};
        case git::Mode::Executable:
            return Stat{.type = tRegular, .isExecutable = true};
        case git::Mode::Symlink:
            return Stat{.type = tSymlink};
        }
        unreachable();
    }

    DirEntries readDirectory(const CanonPath & path) override
    {
        auto entry = need(path);
        if (entry.mode != git::Mode::Directory)
            throw Error("'%s' is not a directory", showPath(path));

        auto dir = getDir(path);
        assert(dir);

        DirEntries res;
        for (auto & [name, entry] : *dir)
            res.emplace(
                name,
                entry.mode == git::Mode::Directory ? tDirectory
                : entry.mode == git::Mode::Symlink ? tSymlink
                                                   : tRegular);
        return res;
    }

    std::string readLink(const CanonPath & path) override
    {
        auto entry = need(path);
        if (entry.mode != git::Mode::Symlink)
            throw Error("'%s' is not a symlink", showPath(path));
        StringSink sink;
        cache->readBlob(entry.oid, sink, [&](uint64_t size) { sink.s.reserve(size); });
        return std::move(sink.s);
    }
};

ref<SourceAccessor> TarballCacheImpl::getAccessor(const Hash & treeHash, std::string displayPrefix)
{
    auto accessor = make_ref<TarballCacheAccessor>(ref<TarballCacheImpl>(shared_from_this()), treeHash);
    accessor->setPathDisplay(std::move(displayPrefix));
    return accessor;
}

/**
 * Writes blobs and trees into the tarball cache. This only stores objects: building a tree from the entries of an
 * archive is done by `merkle::makeTarSink()` on top of this.
 */
struct TarballCacheWriter : merkle::FileSinkBuilder
{
    ref<TarballCacheImpl> cache;

    /** The amount of (compressed) blob data to write to the database in a single transaction. */
    static constexpr size_t maxBatchSize = 16 * 1024 * 1024;

    /** Chunks and blobs waiting to be written to the database. */
    Sync<Pending> _pending;

    /**
     * Trees waiting to be written to the database. They are written by `flush()`, after all the blobs, since the
     * existence of a tree implies that all its children exist.
     */
    Sync<std::vector<PendingTree>> _pendingTrees;

    /** The blobs that have already been seen during this import. */
    Sync<boost::unordered_flat_set<Hash>> _seenBlobs;

    /** The trees that have already been seen during this import. */
    Sync<boost::unordered_flat_set<Hash>> _seenTrees;

    /**
     * Connections used to check whether objects already exist. Each keeps a read transaction open for the duration
     * of the import, so that the per-object queries don't each have to start a transaction (which involves locking).
     * The transaction's snapshot doesn't include the objects written during this import, but those are tracked by
     * `_seenBlobs` and `_seenTrees`. Objects written by other processes in the meantime are simply written again
     * (`insert or ignore`).
     *
     * Note: an open read transaction keeps the WAL from being reset, so it grows for the duration of the import.
     */
    Pool<Connection> readPool;

    TarballCacheWriter(ref<TarballCacheImpl> cache)
        : cache(cache)
        , readPool(std::numeric_limits<size_t>::max(), [cache]() {
            auto conn = make_ref<Connection>(cache->dbPath);
            conn->db.exec("begin");
            return conn;
        })
    {
    }

    /**
     * Return whether the blob `oid` still needs to be written, i.e. it's not in the cache and hasn't been queued
     * during this import.
     */
    bool needBlob(const Hash & oid)
    {
        if (!_seenBlobs.lock()->insert(oid).second)
            return false;

        auto conn(readPool.get());
        return !conn->hasBlob.use().apply(oid.hash, oid.hashSize).next();
    }

    /**
     * Like `needBlob()`, but for a tree.
     */
    bool needTree(const Hash & oid)
    {
        if (!_seenTrees.lock()->insert(oid).second)
            return false;

        auto conn(readPool.get());
        return !conn->hasTree.use().apply(oid.hash, oid.hashSize).next();
    }

    /**
     * Add a blob to the cache, unless it's already there. Returns its Git hash.
     */
    Hash addBlob(std::string_view contents)
    {
        assert(contents.size() <= chunkSize);

        auto oid = hashBlob(contents);

        if (!needBlob(oid))
            return oid;

        auto chunk = makeChunk(oid, 0, contents);

        Pending batch;

        {
            auto pending(_pending.lock());
            pending->addChunk(std::move(chunk));
            pending->blobs.push_back({.oid = oid, .size = contents.size()});
            if (pending->size < maxBatchSize)
                return oid;
            batch = std::move(*pending);
            pending->clear();
        }

        cache->writePending(batch);

        return oid;
    }

    /**
     * Add a blob that was spilled to a temporary file to the cache, unless it's already there. Returns its Git hash.
     */
    Hash addBlobFromFile(Descriptor fd, uint64_t size)
    {
        auto rewind = [&]() {
            if (lseek(fd, 0, SEEK_SET) == -1)
                throw SysError("seeking in temporary file");
        };

        /* First pass: compute the Git hash. */
        auto oid = [&]() {
            rewind();
            HashSink hashSink(HashAlgorithm::SHA1);
            git::dumpBlobPrefix(size, hashSink);
            FdSource source(fd);
            source.drainInto(hashSink);
            return hashSink.finish().hash;
        }();

        if (!needBlob(oid))
            return oid;

        /* Second pass: compress and write the chunks. These don't go through `_pending`, since batches taken from
           there by different threads can be committed in any order, which could cause the `Blobs` row to be
           committed before all its chunks. Instead, the chunks are written from this thread, in order, with the
           `Blobs` row in the same transaction as the last chunks. */
        rewind();
        FdSource source(fd);
        std::string buf;
        uint64_t seq = 0, left = size;
        Pending pending;
        do {
            buf.resize(std::min<uint64_t>(chunkSize, left));
            source(buf.data(), buf.size());
            left -= buf.size();
            pending.addChunk(makeChunk(oid, seq++, buf));
            if (pending.size >= maxBatchSize) {
                cache->writePending(pending);
                pending.clear();
            }
        } while (left);

        pending.blobs.push_back({.oid = oid, .size = size});
        cache->writePending(pending);

        return oid;
    }

    /**
     * A regular file. The contents are buffered in memory up to `chunkSize` bytes. Beyond that, they're spilled to
     * a temporary file. Either way, they're only processed by `finalize()`, since the Git hash of a blob starts with
     * its size.
     */
    struct RegularFileSink : merkle::RegularFileSinkWithFinalize
    {
        TarballCacheWriter & writer;

        std::string contents;

        AutoCloseFD tempFd;
        uint64_t size = 0;

        RegularFileSink(TarballCacheWriter & writer)
            : writer(writer)
        {
        }

        void operator()(std::string_view data) override
        {
            size += data.size();

            if (!tempFd) {
                if (contents.size() + data.size() <= chunkSize) {
                    contents.append(data);
                    return;
                }

                /* An anonymous file is deleted automatically, even if the process is killed. */
                tempFd = createAnonymousTempFile();
                writeFull(tempFd.get(), contents);
                contents.clear();
                contents.shrink_to_fit();
            }

            writeFull(tempFd.get(), data);
        }

        Hash finalize() && override
        {
            return tempFd ? writer.addBlobFromFile(tempFd.get(), size) : writer.addBlob(contents);
        }
    };

    struct DirectorySink : merkle::DirectorySinkWithFinalize
    {
        TarballCacheWriter & writer;

        std::map<std::string, merkle::TreeEntry> children;

        DirectorySink(TarballCacheWriter & writer)
            : writer(writer)
        {
        }

        void insertChild(std::string_view name, merkle::TreeEntry entry) override
        {
            /* The tree encoding stores name lengths in 16 bits. */
            if (name.size() > std::numeric_limits<uint16_t>::max())
                throw Error(
                    "file name starting with '%s' is too long for the tarball cache (%d bytes)",
                    name.substr(0, 64),
                    name.size());

            /* The tree encoding stores Git object IDs. */
            assert(entry.hash.algo == HashAlgorithm::SHA1);

            children.insert_or_assign(std::string(name), std::move(entry));
        }

        Hash finalize() && override
        {
            git::Tree tree;
            for (auto & [name, entry] : children)
                // `git::Tree` expects directory names to have a trailing slash.
                tree.emplace(entry.mode == merkle::Mode::Directory ? name + "/" : name, entry);

            HashSink hashSink(HashAlgorithm::SHA1);
            git::dumpTree(tree, hashSink);
            auto oid = hashSink.finish().hash;

            if (!writer.needTree(oid))
                return oid;

            std::string entries;
            for (auto & [name, entry] : children) {
                appendLE<uint32_t>(entries, (uint32_t) entry.mode);
                appendLE<uint16_t>(entries, (uint16_t) name.size());
                entries += name;
                entries.append((const char *) entry.hash.hash, entry.hash.hashSize);
            }

            writer._pendingTrees.lock()->push_back({.oid = oid, .entries = std::move(entries)});

            return oid;
        }
    };

    std::unique_ptr<merkle::RegularFileSinkWithFinalize> makeRegularFileSink() override
    {
        checkInterrupt();
        return std::make_unique<RegularFileSink>(*this);
    }

    std::unique_ptr<merkle::DirectorySinkWithFinalize> makeDirectorySink() override
    {
        return std::make_unique<DirectorySink>(*this);
    }

    merkle::TreeEntry makeSymlink(const std::string & target) override
    {
        /* Symlink targets are not spilled to a temporary file, so they must fit in a single chunk. */
        if (target.size() > chunkSize)
            throw Error("symlink target is too long for the tarball cache (%d bytes)", target.size());
        return {.mode = merkle::Mode::Symlink, .hash = addBlob(target)};
    }

    void flush() override
    {
        // Write the remaining chunks and blobs.
        {
            auto pending(_pending.lock());
            cache->writePending(*pending);
            pending->clear();
        }

        /* Close the read connections (discarding their transactions), so the WAL can be reset again. */
        readPool.clear();

        /* Write the trees. This must be done after writing the blobs, since the existence of a tree implies that all
           its children exist. For the same reason, they're written in a single transaction. */
        auto trees = std::exchange(*_pendingTrees.lock(), {});
        if (!trees.empty()) {
            std::lock_guard lock(cache->writeMutex);
            auto conn(cache->pool.get());
            retrySQLite<void>([&]() {
                SQLiteTxn txn(conn->db);
                for (auto & tree : trees)
                    conn->insertTree.use()
                        .apply(tree.oid.hash, tree.oid.hashSize)
                        .apply((const unsigned char *) tree.entries.data(), tree.entries.size())
                        .exec();
                txn.commit();
            });
        }
    }
};

ref<merkle::FileSinkBuilder> TarballCacheImpl::getFileSinkBuilder()
{
    return make_ref<TarballCacheWriter>(ref<TarballCacheImpl>(shared_from_this()));
}

} // namespace

ref<TarballCache> TarballCache::open(const std::filesystem::path & dbPath)
{
    return make_ref<TarballCacheImpl>(dbPath);
}

ref<TarballCache> Settings::getTarballCache() const
{
    auto tarballCache(_tarballCache.lock());
    if (!*tarballCache)
        *tarballCache = TarballCache::open(getCacheDir() / "tarball-cache-detsys-v1.sqlite").get_ptr();
    return ref<TarballCache>(*tarballCache);
}

} // namespace nix::fetchers
