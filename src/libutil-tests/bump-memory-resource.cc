#include "nix/util/thread-pool.hh"
#include "nix/util/util.hh"
#include "nix/util/bump-memory-resource.hh"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory_resource>
#include <numeric>
#include <vector>

namespace nix {

namespace {

/**
 * Upstream resource that counts how often it's used.
 */
struct CountingResource : std::pmr::memory_resource
{
    std::pmr::synchronized_pool_resource pool;
    std::atomic<size_t> allocations{0};

    void * do_allocate(std::size_t bytes, std::size_t alignment) override
    {
        allocations++;
        return pool.allocate(bytes, alignment);
    }

    void do_deallocate(void * p, std::size_t bytes, std::size_t alignment) override
    {
        pool.deallocate(p, bytes, alignment);
    }

    bool do_is_equal(const std::pmr::memory_resource & other) const noexcept override
    {
        return this == &other;
    }
};

struct Allocation
{
    char * p;
    size_t size;
};

/**
 * Allocate a block, check its alignment, and fill it with a pattern.
 */
Allocation allocateAndFill(std::pmr::memory_resource & resource, size_t size, size_t alignment, char pattern)
{
    auto p = static_cast<char *>(resource.allocate(size, alignment));
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % alignment, 0u);
    std::memset(p, pattern, size);
    return {p, size};
}

void checkNoOverlap(std::vector<Allocation> allocs)
{
    std::ranges::sort(allocs, {}, &Allocation::p);
    for (size_t i = 1; i < allocs.size(); ++i)
        ASSERT_LE(allocs[i - 1].p + allocs[i - 1].size, allocs[i].p);
}

} // namespace

TEST(BumpMemoryResource, AlignmentAndNoOverlap)
{
    BumpMemoryResource resource;
    std::vector<Allocation> allocs;
    const size_t sizes[] = {1, 3, 8, 24, 100, 4096, 5000};
    const size_t alignments[] = {1, 8, 16, 64, 4096};
    for (size_t i = 0; i < 2000; ++i)
        allocs.push_back(
            allocateAndFill(resource, sizes[i % std::size(sizes)], alignments[i % std::size(alignments)], 1));
    checkNoOverlap(allocs);
}

TEST(BumpMemoryResource, LargeAllocations)
{
    BumpMemoryResource resource;
    std::vector<Allocation> allocs;
    for (size_t i = 0; i < 10; ++i) {
        allocs.push_back(allocateAndFill(resource, BumpMemoryResource::maxChunkAllocation + 1, 8, 1));
        allocs.push_back(allocateAndFill(resource, BumpMemoryResource::chunkSize * 3, 64, 2));
        allocs.push_back(allocateAndFill(resource, 16, 8, 3));
    }
    checkNoOverlap(allocs);
}

TEST(BumpMemoryResource, AlternatingResources)
{
    BumpMemoryResource resource1, resource2;
    std::vector<Allocation> allocs1, allocs2;
    for (size_t i = 0; i < 10000; ++i) {
        allocs1.push_back(allocateAndFill(resource1, 1000, 8, 1));
        allocs2.push_back(allocateAndFill(resource2, 1000, 8, 2));
    }
    for (auto & a : allocs1)
        ASSERT_TRUE(std::all_of(a.p, a.p + a.size, [](char c) { return c == 1; }));
    for (auto & a : allocs2)
        ASSERT_TRUE(std::all_of(a.p, a.p + a.size, [](char c) { return c == 2; }));
    auto all = allocs1;
    all.insert(all.end(), allocs2.begin(), allocs2.end());
    checkNoOverlap(all);
}

TEST(BumpMemoryResource, ResourceReuseAfterDestruction)
{
    /* A resource that is created after another one is destroyed may well end
       up at the same address. It must not continue allocating from the
       thread's chunk in the destroyed (unmapped) region. */
    for (size_t i = 0; i < 3; ++i) {
        BumpMemoryResource resource;
        for (size_t j = 0; j < 100; ++j)
            allocateAndFill(resource, 100, 8, 1);
    }
}

TEST(BumpMemoryResource, Exhaustion)
{
    CountingResource upstream;
    BumpMemoryResource resource{BumpMemoryResource::chunkSize * 4, &upstream};
    std::vector<Allocation> allocs;
    for (size_t i = 0; i < 10000; ++i)
        allocs.push_back(allocateAndFill(resource, 1000, 8, 1));
    ASSERT_GT(upstream.allocations, 0u);
    checkNoOverlap(allocs);
}

TEST(BumpMemoryResource, HugeAllocationDoesNotWrap)
{
    /* Upstream resource that refuses every allocation. */
    struct RefusingResource : std::pmr::memory_resource
    {
        size_t allocations = 0;

        void * do_allocate(std::size_t bytes, std::size_t alignment) override
        {
            allocations++;
            throw std::bad_alloc();
        }

        void do_deallocate(void * p, std::size_t bytes, std::size_t alignment) override {}

        bool do_is_equal(const std::pmr::memory_resource & other) const noexcept override
        {
            return this == &other;
        }
    };

    RefusingResource upstream;
    BumpMemoryResource resource{BumpMemoryResource::chunkSize * 4, &upstream};
    std::vector<Allocation> allocs;
    allocs.push_back(allocateAndFill(resource, 1000, 8, 1));

    /* These sizes would make `offset + bytes` wrap around, so they must go to
       the upstream resource rather than move the shared offset. */
    for (auto bytes :
         {SIZE_MAX, SIZE_MAX - BumpMemoryResource::chunkSize + 1, SIZE_MAX - BumpMemoryResource::chunkSize * 2})
        EXPECT_THROW((void) resource.allocate(bytes, 1), std::bad_alloc);
    ASSERT_EQ(upstream.allocations, 3u);

    /* The shared region is still usable and doesn't hand out memory twice. */
    for (size_t i = 0; i < 4; ++i)
        allocs.push_back(allocateAndFill(resource, BumpMemoryResource::maxChunkAllocation + 1, 8, 2));
    checkNoOverlap(allocs);
    ASSERT_EQ(upstream.allocations, 3u);
}

TEST(BumpMemoryResource, ConcurrentAllocation)
{
    static constexpr unsigned numThreads = 8;
    std::pmr::synchronized_pool_resource fallbackResource;
    BumpMemoryResource resource{BumpMemoryResource::defaultReserveSize, &fallbackResource};
    std::pmr::polymorphic_allocator alloc{&resource};

    ThreadPool pool(numThreads);
    // Use std::optional to make sure our allocator is used.
    std::array<std::optional<std::pmr::vector<std::optional<std::pmr::vector<int>>>>, numThreads> vectors;

    static constexpr std::size_t intVecSize = 511;
    static constexpr std::size_t numIters = 311;

    for (auto && [i, vec] : enumerate(vectors)) {
        pool.enqueue([i, &alloc, &vec]() {
            vec = std::pmr::vector<std::optional<std::pmr::vector<int>>>(alloc);
            for (unsigned j = 0; j < numIters; ++j) {
                vec->push_back(std::pmr::vector<int>(alloc));
                auto & iotaVec = vec->back();
                iotaVec->resize(intVecSize);
                std::iota(iotaVec->begin(), iotaVec->end(), i + j);
            }
        });
    }

    pool.process();

    for (auto && [i, vec] : enumerate(vectors)) {
        ASSERT_EQ(vec->size(), numIters);
        for (const auto & [j, intVec] : enumerate(*vec))
            ASSERT_TRUE(std::ranges::equal(*intVec, std::views::iota(i + j, i + j + intVecSize)));
    }
}

} // namespace nix
