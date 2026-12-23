#include "nix/fetchers/git-utils.hh"
#include "nix/fetchers/merkle-tar-adapter.hh"
#include "nix/fetchers/tarball-cache.hh"
#include "nix/util/file-system.hh"
#include "nix/util/tests/capture-logging.hh"
#include "nix/util/tests/gmock-matchers.hh"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

namespace nix {

namespace {

/**
 * The entries of an archive, as calls on a `TarSink`.
 */
using Archive = std::function<void(TarSink &)>;

/**
 * Deterministic data that zstd cannot make smaller.
 */
std::string incompressible(size_t size)
{
    std::string s;
    s.reserve(size);
    uint64_t x = 0x9e3779b97f4a7c15;
    while (s.size() < size) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        s.push_back((char) (x >> 32));
    }
    return s;
}

/**
 * Write `contents` to `sink` in pieces, like `unpackTarfileToSink()` does.
 */
void writeInPieces(Sink & sink, std::string_view contents)
{
    constexpr size_t pieceSize = 128 * 1024;
    while (!contents.empty()) {
        auto piece = contents.substr(0, pieceSize);
        sink(piece);
        contents.remove_prefix(piece.size());
    }
}

} // namespace

class TarballCacheTest : public ::testing::Test
{
    AutoDelete delTmpDir;

protected:
    std::filesystem::path tmpDir;
    std::shared_ptr<fetchers::TarballCache> cache;

public:
    void SetUp() override
    {
        tmpDir = createTempDir();
        delTmpDir = AutoDelete(tmpDir, true);
        cache = fetchers::TarballCache::open(tmpDir / "tarball-cache.sqlite").get_ptr();
    }

    void TearDown() override
    {
        cache.reset();
        delTmpDir.deletePath();
    }

    /**
     * Unpack an archive into the cache.
     */
    merkle::TreeEntry import(const Archive & archive)
    {
        auto writer = cache->getFileSinkBuilder();
        auto tarSink = merkle::makeTarSink(*writer);
        archive(*tarSink);
        return tarSink->flush();
    }

    /**
     * Unpack an archive into a new Git repository, the way upstream Nix does.
     */
    merkle::TreeEntry importIntoGit(const Archive & archive)
    {
        auto repoDir = tmpDir / "git-repo";
        GitRepo::openRepo(repoDir, {.create = true});
        auto pool = GitRepoPool::create(repoDir, {.create = false});
        auto tarSink = merkle::makeTarSink(*pool);
        archive(*tarSink);
        return tarSink->flush();
    }

    ref<SourceAccessor> getAccessor(const Hash & hash)
    {
        return cache->getAccessor(hash, "«test»");
    }
};

TEST_F(TarballCacheTest, empty_archive)
{
    auto result = import([](TarSink &) {});

    ASSERT_EQ(result.mode, merkle::Mode::Directory);
    /* The empty Git tree. */
    ASSERT_EQ(result.hash.gitRev(), "4b825dc642cb6eb9a060e54bf8d69288fbee4904");
    ASSERT_TRUE(cache->hasTree(result.hash));
    ASSERT_THAT(getAccessor(result.hash), testing::HasDirectory(CanonPath::root, std::set<std::string>{}));
}

TEST_F(TarballCacheTest, mixed_content)
{
    auto result = import([](TarSink & sink) {
        sink.createRegularFile(CanonPath("file.txt"), false, [](Sink & sink) { sink("regular file"); });
        sink.createRegularFile(CanonPath("script.sh"), true, [](Sink & sink) { sink("#!/bin/bash"); });
        sink.createRegularFile(CanonPath("empty.txt"), false, [](Sink & sink) {});
        sink.createSymlink(CanonPath("link"), "file.txt");
        sink.createDirectory(CanonPath("empty"));
        sink.createRegularFile(CanonPath("a/b/nested.txt"), false, [](Sink & sink) { sink("nested"); });
    });

    ASSERT_EQ(result.mode, merkle::Mode::Directory);

    auto accessor = getAccessor(result.hash);
    ASSERT_THAT(
        accessor,
        testing::HasDirectory(
            CanonPath::root, std::set<std::string>{"file.txt", "script.sh", "empty.txt", "link", "empty", "a"}));
    ASSERT_THAT(accessor, testing::HasContents(CanonPath("file.txt"), "regular file"));
    ASSERT_THAT(accessor, testing::HasContents(CanonPath("script.sh"), "#!/bin/bash"));
    ASSERT_THAT(accessor, testing::HasContents(CanonPath("empty.txt"), ""));
    ASSERT_THAT(accessor, testing::HasSymlink(CanonPath("link"), "file.txt"));
    ASSERT_THAT(accessor, testing::HasDirectory(CanonPath("empty"), std::set<std::string>{}));
    ASSERT_THAT(accessor, testing::HasDirectory(CanonPath("a"), std::set<std::string>{"b"}));
    ASSERT_THAT(accessor, testing::HasContents(CanonPath("a/b/nested.txt"), "nested"));

    ASSERT_FALSE(accessor->lstat(CanonPath("file.txt")).isExecutable);
    ASSERT_TRUE(accessor->lstat(CanonPath("script.sh")).isExecutable);
}

/**
 * The cache identifies trees by their Git hashes, so it must compute the same hashes as Git.
 */
TEST_F(TarballCacheTest, same_hashes_as_git)
{
    auto large = incompressible(3 * 1024 * 1024 + 123);

    Archive archive = [&](TarSink & sink) {
        /* Git sorts the entries of a tree as if the names of directories ended in a slash, so `foo` comes after
           `foo-bar` and `foo.txt` here. */
        sink.createRegularFile(CanonPath("foo/file"), false, [](Sink & sink) { sink("in a directory"); });
        sink.createRegularFile(CanonPath("foo-bar"), false, [](Sink & sink) { sink("dash"); });
        sink.createRegularFile(CanonPath("foo.txt"), true, [](Sink & sink) { sink("dot"); });
        sink.createSymlink(CanonPath("foo/link"), "../foo.txt");
        sink.createDirectory(CanonPath("empty"));
        sink.createRegularFile(CanonPath("empty.txt"), false, [](Sink & sink) {});
        sink.createRegularFile(CanonPath("large"), false, [&](Sink & sink) { writeInPieces(sink, large); });
        sink.createHardlink(CanonPath("foo/hardlink"), CanonPath("foo-bar"));
    };

    ASSERT_EQ(import(archive), importIntoGit(archive));
}

/**
 * Files bigger than a chunk (1 MiB) are spilled to a temporary file and stored as several chunks.
 */
TEST_F(TarballCacheTest, large_files)
{
    auto incompressibleFile = incompressible(3 * 1024 * 1024 + 123);
    std::string compressibleFile(2 * 1024 * 1024 + 456, 'x');
    /* Exactly one chunk, so not spilled. */
    auto oneChunk = incompressible(1024 * 1024);

    auto result = import([&](TarSink & sink) {
        sink.createRegularFile(
            CanonPath("incompressible"), false, [&](Sink & sink) { writeInPieces(sink, incompressibleFile); });
        sink.createRegularFile(
            CanonPath("compressible"), false, [&](Sink & sink) { writeInPieces(sink, compressibleFile); });
        sink.createRegularFile(CanonPath("one-chunk"), false, [&](Sink & sink) { writeInPieces(sink, oneChunk); });
    });

    auto accessor = getAccessor(result.hash);
    ASSERT_TRUE(accessor->readFile(CanonPath("incompressible")) == incompressibleFile);
    ASSERT_TRUE(accessor->readFile(CanonPath("compressible")) == compressibleFile);
    ASSERT_TRUE(accessor->readFile(CanonPath("one-chunk")) == oneChunk);
}

/**
 * Objects that are already in the cache are not written again, and can be combined with new ones.
 */
TEST_F(TarballCacheTest, import_again)
{
    auto large = incompressible(2 * 1024 * 1024);

    Archive archive = [&](TarSink & sink) {
        sink.createRegularFile(CanonPath("dir/file.txt"), false, [](Sink & sink) { sink("contents"); });
        sink.createRegularFile(CanonPath("dir/large"), false, [&](Sink & sink) { writeInPieces(sink, large); });
        sink.createSymlink(CanonPath("link"), "dir/file.txt");
    };

    auto first = import(archive);
    auto second = import(archive);
    ASSERT_EQ(first, second);

    auto third = import([&](TarSink & sink) {
        archive(sink);
        sink.createRegularFile(CanonPath("new.txt"), false, [](Sink & sink) { sink("new"); });
    });
    ASSERT_NE(first, third);

    auto accessor = getAccessor(third.hash);
    ASSERT_THAT(accessor, testing::HasDirectory(CanonPath::root, std::set<std::string>{"dir", "link", "new.txt"}));
    ASSERT_THAT(accessor, testing::HasContents(CanonPath("dir/file.txt"), "contents"));
    ASSERT_TRUE(accessor->readFile(CanonPath("dir/large")) == large);
    ASSERT_THAT(accessor, testing::HasContents(CanonPath("new.txt"), "new"));

    /* The first tree is still there. */
    ASSERT_THAT(getAccessor(first.hash), testing::HasDirectory(CanonPath::root, std::set<std::string>{"dir", "link"}));
}

/**
 * More files than are allowed to wait for a worker thread at the same time.
 */
TEST_F(TarballCacheTest, many_files)
{
    constexpr size_t nrFiles = 2000;

    auto result = import([&](TarSink & sink) {
        for (size_t n = 0; n < nrFiles; n++)
            sink.createRegularFile(CanonPath(fmt("dir-%d/file-%d", n % 10, n)), false, [&](Sink & sink) {
                sink(fmt("contents of file %d", n));
            });
    });

    auto accessor = getAccessor(result.hash);
    for (size_t n = 0; n < nrFiles; n++)
        ASSERT_THAT(
            accessor, testing::HasContents(CanonPath(fmt("dir-%d/file-%d", n % 10, n)), fmt("contents of file %d", n)));
}

/**
 * A hard link is resolved when it is created, as in upstream Nix. (Determinate Nix used to resolve hard links at the
 * end, against whatever was at the target path by then.)
 */
TEST_F(TarballCacheTest, hardlink_keeps_the_file_it_was_made_from)
{
    testing::CaptureLogging log;

    auto result = import([](TarSink & sink) {
        sink.createRegularFile(CanonPath("target"), false, [](Sink & sink) { sink("old"); });
        sink.createHardlink(CanonPath("link"), CanonPath("target"));
        sink.createRegularFile(CanonPath("target"), false, [](Sink & sink) { sink("new"); });
    });

    EXPECT_THAT(log.get(), testing::HasSubstrIgnoreANSIMatcher("the same file as '/link'"));

    auto accessor = getAccessor(result.hash);
    ASSERT_THAT(accessor, testing::HasContents(CanonPath("target"), "new"));
    ASSERT_THAT(accessor, testing::HasContents(CanonPath("link"), "old"));
}

TEST_F(TarballCacheTest, file_name_too_long)
{
    /* The encoding of trees in the cache stores the length of a name in 16 bits. */
    std::string name(65536, 'x');

    EXPECT_THAT(
        [&]() {
            import([&](TarSink & sink) {
                sink.createRegularFile(CanonPath("dir/" + name), false, [](Sink & sink) { sink("contents"); });
            });
        },
        ::testing::ThrowsMessage<Error>(testing::HasSubstrIgnoreANSIMatcher("is too long for the tarball cache")));

    /* The longest name that fits. */
    name.pop_back();
    auto result = import([&](TarSink & sink) {
        sink.createRegularFile(CanonPath("dir/" + name), false, [](Sink & sink) { sink("contents"); });
    });
    ASSERT_THAT(getAccessor(result.hash), testing::HasContents(CanonPath("dir/" + name), "contents"));
}

TEST_F(TarballCacheTest, symlink_target_too_long)
{
    EXPECT_THAT(
        [&]() {
            import([&](TarSink & sink) { sink.createSymlink(CanonPath("link"), std::string(1024 * 1024 + 1, 'x')); });
        },
        ::testing::ThrowsMessage<Error>(testing::HasSubstrIgnoreANSIMatcher("symlink target is too long")));
}

} // namespace nix
