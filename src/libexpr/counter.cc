#include "nix/expr/counter.hh"
#include "nix/util/sync.hh"

#include <map>

namespace nix {

namespace {

struct CounterFunctions
{
    void (*flush)() noexcept;
    uint64_t (*get)() noexcept;
};

using Counters = std::map<std::string_view, CounterFunctions>;

} // namespace

/**
 * All registered counters. This is leaked so that it outlives every
 * thread's `Flusher`.
 */
static SharedSync<Counters> & getRegistry()
{
    static auto * counters = new SharedSync<Counters>();
    return *counters;
}

bool detail::registerCounter(std::string_view name, void (*flush)() noexcept, uint64_t (*get)() noexcept)
{
    getRegistry().lock()->try_emplace(name, CounterFunctions{.flush = flush, .get = get});
    return true;
}

void flushCountersAtThreadExit()
{
    struct Flusher
    {
        ~Flusher()
        {
            for (auto & [name, counter] : *getRegistry().readLock())
                counter.flush();
        }
    };

    thread_local Flusher flusher;
    (void) &flusher;
}

std::vector<std::pair<std::string_view, uint64_t>> getCounters()
{
    std::vector<std::pair<std::string_view, uint64_t>> res;
    for (auto & [name, counter] : *getRegistry().readLock())
        res.emplace_back(name, counter.get());
    return res;
}

} // namespace nix
