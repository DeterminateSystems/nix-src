#include "nix/expr/symbol-table.hh"
#include "nix/util/system-error.hh"
#include "nix/util/logging.hh"

#include <sys/mman.h>

namespace nix {

#ifndef MAP_NORESERVE
#  define MAP_NORESERVE 0
#endif

static void * allocateLazyMemory(size_t maxSize)
{
    auto p = mmap(nullptr, maxSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED)
        throw SysError("allocating arena using mmap");
    return p;
}

ContiguousArena::ContiguousArena(size_t maxSize)
    : data((char *) allocateLazyMemory(maxSize))
    , maxSize(maxSize)
{
}

size_t ContiguousArena::allocate(size_t bytes)
{
    auto offset = size.fetch_add(bytes);
    if (offset + bytes > maxSize)
        throw Error("arena ran out of space");
    return offset;
}

Symbol SymbolTable::create(std::string_view s)
{
    uint32_t idx;

    auto visit = [&](const SymbolStr & sym) { idx = ((const char *) sym.s) - arena.data; };

    /* `cvisit` rather than `visit`, since we only read the element: that way, threads looking up the same symbol don't
       lock each other out. */
    symbols.insert_and_cvisit(SymbolStr::Key{s, arena}, visit, visit);

    return Symbol(idx);
}

SymbolStr::SymbolStr(const SymbolStr::Key & key)
{
    auto size = SymbolStr::computeSize(key.s);

    auto id = key.arena.allocate(size);

    auto v = (SymbolValue *) (const_cast<char *>(key.arena.data) + id);

    auto s = (StringData *) (v + 1);
    s->size_ = key.s.size();
    std::memcpy(s->data_, key.s.data(), key.s.size());
    s->data_[key.s.size()] = '\0';

    v->mkStringNoCopy(*s);

    this->s = v;
}

} // namespace nix
