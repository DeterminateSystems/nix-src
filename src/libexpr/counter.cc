#include "nix/expr/counter.hh"
#include "nix/util/sync.hh"

#include <vector>

namespace nix {

using CounterFlushers = std::vector<void (*)() noexcept>;

/**
 * The flush functions of all registered counters. This is leaked so
 * that it outlives every thread's `Flusher`.
 */
static SharedSync<CounterFlushers> & getCounterFlushers()
{
    static auto * flushers = new SharedSync<CounterFlushers>();
    return *flushers;
}

bool detail::registerCounter(void (*flush)() noexcept)
{
    getCounterFlushers().lock()->push_back(flush);
    return true;
}

void flushCountersAtThreadExit()
{
    struct Flusher
    {
        ~Flusher()
        {
            for (auto flush : *getCounterFlushers().readLock())
                flush();
        }
    };

    thread_local Flusher flusher;
    (void) &flusher;
}

} // namespace nix
