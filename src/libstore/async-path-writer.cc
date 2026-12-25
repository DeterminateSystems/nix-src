#include "nix/store/async-path-writer.hh"
#include "nix/store/globals.hh"
#include "nix/store/worker-protocol.hh"
#include "nix/util/archive.hh"
#include "nix/util/provenance.hh"

#include <atomic>
#include <thread>
#include <future>

namespace nix {

struct AsyncPathWriterImpl : AsyncPathWriter
{
    ref<Store> store;

    struct Item
    {
        StorePath storePath;
        std::string contents;
        std::string name;
        Hash hash;
        StorePathSet references;
        RepairFlag repair;
        std::shared_ptr<const Provenance> provenance;
        std::promise<void> promise;
    };

    struct State
    {
        std::vector<Item> items;
        std::unordered_map<StorePath, std::shared_future<void>> futures;
        /* The number of items queued so far, and the number of those
           that have been written (or have failed). Items are written
           in the order they were queued. */
        uint64_t queued = 0, written = 0;
        /* The first error since the last `waitForAllPaths()`. */
        std::exception_ptr error;
        bool quit = false;
    };

    Sync<State> state_;

    /* The number of queued items that are not written yet. The wait
       functions read it without the mutex, because the C API calls
       `waitForAllPaths()` on each value force. */
    std::atomic<uint64_t> pending{0};

    /* True while `state_->error` holds an error. */
    std::atomic<bool> hasError{false};

    /* True after a write failed one time. It does not reset, because a
       future for a failed path rethrows its error on each `get()`. */
    std::atomic<bool> anyFailed{false};

    std::thread workerThread;

    std::condition_variable wakeupCV;

    /* Notified when the worker thread has written a batch of items. */
    std::condition_variable writtenCV;

    AsyncPathWriterImpl(ref<Store> store)
        : store(store)
    {
        workerThread = std::thread([&]() {
            while (true) {
                std::vector<Item> items;
                uint64_t batchEnd;

                {
                    auto state(state_.lock());
                    state.wait(wakeupCV, [&] { return state->quit || !state->items.empty(); });
                    if (state->items.empty())
                        return;
                    std::swap(items, state->items);
                    batchEnd = state->queued;
                }

                std::exception_ptr error;

                try {
                    writePaths(items);
                    for (auto & item : items)
                        item.promise.set_value();
                } catch (...) {
                    error = std::current_exception();
                    for (auto & item : items)
                        item.promise.set_exception(error);
                }

                {
                    auto state(state_.lock());
                    state->written = batchEnd;
                    if (error && !state->error)
                        state->error = error;
                    /* Set the error flags first, so that a thread that
                       sees `pending` at zero also sees them. */
                    if (error) {
                        hasError.store(true, std::memory_order_release);
                        anyFailed.store(true, std::memory_order_release);
                    }
                    pending.fetch_sub(items.size(), std::memory_order_release);
                }
                writtenCV.notify_all();
            }
        });
    }

    virtual ~AsyncPathWriterImpl()
    {
        state_.lock()->quit = true;
        wakeupCV.notify_all();
        workerThread.join();
    }

    StorePath addPath(
        std::string contents,
        std::string name,
        StorePathSet references,
        RepairFlag repair,
        std::shared_ptr<const Provenance> provenance) override
    {
        auto hash = hashString(HashAlgorithm::SHA256, contents);

        auto storePath = store->makeFixedOutputPathFromCA(
            name,
            TextInfo{
                .hash = hash,
                .references = references,
            });

        /* In read-only mode, only compute the store path; don't
           write anything. */
        if (settings.readOnlyMode)
            return storePath;

        auto state(state_.lock());

        /* If we've already written or queued this path, there is
           nothing to do. This also applies when `repair` is set,
           since the first request already repaired it. */
        if (state->futures.contains(storePath))
            return storePath;

        std::promise<void> promise;
        state->futures.emplace(storePath, promise.get_future());
        state->items.push_back(
            Item{
                .storePath = storePath,
                .contents = std::move(contents),
                .name = std::move(name),
                .hash = hash,
                .references = std::move(references),
                .repair = repair,
                .provenance = provenance,
                .promise = std::move(promise),
            });
        state->queued++;
        pending.fetch_add(1, std::memory_order_release);
        wakeupCV.notify_all();

        return storePath;
    }

    void waitForPath(const StorePath & path) override
    {
        if (pending.load(std::memory_order_acquire) == 0 && !anyFailed.load(std::memory_order_acquire))
            return;

        auto future = ({
            auto state = state_.lock();
            auto i = state->futures.find(path);
            if (i == state->futures.end())
                return;
            i->second;
        });
        future.get();
    }

    void waitForAllPaths() override
    {
        if (pending.load(std::memory_order_acquire) == 0 && !hasError.load(std::memory_order_acquire))
            return;

        /* Wait for the items queued before this call, but not for
           items queued concurrently by other threads, so that we
           can't be starved. */
        auto state(state_.lock());
        auto target = state->queued;
        state.wait(writtenCV, [&] { return state->written >= target; });
        if (auto error = std::exchange(state->error, nullptr)) {
            hasError.store(false, std::memory_order_release);
            std::rethrow_exception(error);
        }
    }

    void writePaths(const std::vector<Item> & items)
    {
        /* Filter out the paths that the store already has. Add temp
           roots first so that a path found to be valid cannot be
           garbage-collected before we return. */
        StorePathSet allPaths;
        for (auto & item : items)
            allPaths.insert(item.storePath);

        store->addTempRoots(allPaths);

        StorePathSet valid;
        if (!allPaths.empty()) {
            asio::io_context ctx;
            std::exception_ptr ex;
            asio::co_spawn(
                ctx,
                store->queryPathInfos(
                    allPaths,
                    [&](std::vector<std::pair<StorePath, std::shared_ptr<const ValidPathInfo>>> infos) {
                        for (auto & [path, info] : infos)
                            if (info)
                                valid.insert(path);
                    }),
                [&](std::exception_ptr e) {
                    if (e)
                        ex = e;
                });
            ctx.run();
            if (ex)
                std::rethrow_exception(ex);
        }

        /* Send the remaining paths in spans that a daemon adds with one
           call, see `WorkerProto::addMultipleBatchBytes`. Items are in
           the order they were queued, so references come before the
           paths that use them. */
        bool zeroNarHash = store->acceptsZeroNarHash();
        Store::PathsSource sources;
        uint64_t sourcesBytes = 0;
        RepairFlag repair = NoRepair;

        auto flush = [&]() {
            if (sources.empty())
                return;
            Activity act(*logger, lvlDebug, actUnknown, fmt("adding %d paths to the store", sources.size()));
            store->addMultipleToStore(std::move(sources), act, repair);
            sources.clear();
            sourcesBytes = 0;
            repair = NoRepair;
        };

        for (auto & item : items) {
            if (!item.repair && valid.contains(item.storePath))
                continue;

            StringSink nar;
            dumpString(item.contents, nar);

            if (sources.size() >= WorkerProto::addMultipleBatchPaths
                || sourcesBytes + nar.s.size() > WorkerProto::addMultipleBatchBytes)
                flush();

            if (item.repair)
                repair = item.repair;

            /* With a zero NAR hash, the store computes the NAR hash. */
            ValidPathInfo info{
                item.storePath,
                UnkeyedValidPathInfo(
                    *store, zeroNarHash ? Hash(HashAlgorithm::SHA256) : hashString(HashAlgorithm::SHA256, nar.s))};
            info.narSize = nar.s.size();
            info.references = item.references;
            info.ca = ContentAddress{
                .method = ContentAddressMethod::Raw::Text,
                .hash = item.hash,
            };
            info.provenance = item.provenance;

            sourcesBytes += nar.s.size();
            sources.emplace_back(std::move(info), std::make_unique<StringSource>(std::move(nar.s)));
        }

        flush();
    }

    void anchor() override;
};

void AsyncPathWriter::anchor() {}

void AsyncPathWriterImpl::anchor() {}

ref<AsyncPathWriter> AsyncPathWriter::make(ref<Store> store)
{
    return make_ref<AsyncPathWriterImpl>(store);
}

} // namespace nix
