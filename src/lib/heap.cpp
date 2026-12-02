#include <lib/winapp.h>
#include <lib/heap.h>
#include <lib/memmap.h>
#include <platform/log.h>
#include <platform/perf.h>
#include <platform/sync.h>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace win32 { namespace heap
{

namespace
{

const x86::reg32 Granularity = 16;
const x86::reg32 ChunkSize = 1024 * 1024;
// Blocks up to this size come from size classes; larger ones are guest memory blocks of their own.
const x86::reg32 LargeSize = 256 * 1024;

struct Block
{
    x86::reg32  size;       // requested
    int         sizeClass;  // -1 for a large block
};

struct State
{
    pf::LwMutex                                 mutex{"heap", true};    // recursive for the report
    std::vector<x86::reg32>                     classSizes;     // ascending
    std::vector<std::vector<x86::reg32>>        freeLists;      // per class
    std::unordered_map<x86::reg32, Block>       blocks;         // live blocks by address
    std::unordered_map<x86::reg32, MemMap*>     large;
    std::vector<MemMap*>                        chunks;
    x86::reg32                                  chunkNext = 0;  // next free byte of the last chunk
    x86::reg32                                  chunkEnd = 0;
    x86::reg32                                  used = 0;
    x86::reg32                                  overflowUsed = 0;
    x86::reg32                                  smallChunks = 0;

    State()
    {
        // 16-byte steps to 1 KB, then about 1/8 growth, 16-byte aligned, up to LargeSize.
        for (x86::reg32 size = Granularity; size <= 1024; size += Granularity)
            classSizes.push_back(size);
        for (x86::reg32 size = 1024; size < LargeSize; )
        {
            size = (size + size / 8 + Granularity - 1) & ~(Granularity - 1);
            classSizes.push_back(size < LargeSize ? size : LargeSize);
        }
        freeLists.resize(classSizes.size());
        MemMap::addReport(&report);
        addHostReport(&hostReport);
    }

    static void report();
    static void hostReport(std::string& line);

    int classOf(x86::reg32 size) const
    {
        size_t low = 0, high = classSizes.size();
        while (low < high)
        {
            const size_t mid = (low + high) / 2;
            if (classSizes[mid] < size)
                low = mid + 1;
            else
                high = mid;
        }
        return int(low);
    }

    // Carves a block of a class out of the current chunk; a new chunk when it does not fit, smaller than ChunkSize
    // when no free range of ChunkSize is left.
    x86::reg32 carve(x86::reg32 size)
    {
        if (chunkEnd - chunkNext < size)
        {
            MemMap* chunk = MemMap::tryCreate(ChunkSize, MemMap::Low, pf::perf::AllocHeapChunk);
            if (!chunk)
            {
                if (!smallChunks++)
                    pf::logInfo("heap: no free range of %u KB in guest memory, chunks of the block size from here",
                                ChunkSize / 1024);
                chunk = new MemMap(size, MemMap::Low, pf::perf::AllocHeapChunk);
            }
            chunks.push_back(chunk);
            chunkNext = chunk->getBlockStart();
            chunkEnd = chunkNext + chunk->getBlockSize();
        }
        const x86::reg32 address = chunkNext;
        chunkNext += size;
        return address;
    }
};

State& state()
{
    static State s_state;
    return s_state;
}

// Called from the guest memory exhaustion report, possibly by the thread that holds the mutex.
void State::hostReport(std::string& line)
{
    State& s = state();
    pf::LwLockGuard guard(s.mutex);
    size_t freeEntries = 0;
    for (const auto& list : s.freeLists)
        freeEntries += list.capacity();
    char text[96];
    snprintf(text, sizeof(text), " heap_blocks %u heap_free_entries %u", unsigned(s.blocks.size()),
             unsigned(freeEntries));
    line += text;
}

void State::report()
{
    State& s = state();
    pf::LwLockGuard guard(s.mutex);
    x86::reg32 chunkBytes = 0, freeBytes = 0, largeBytes = 0;
    for (const MemMap* chunk : s.chunks)
        chunkBytes += chunk->getBlockSize();
    for (size_t c = 0; c < s.freeLists.size(); ++c)
        freeBytes += x86::reg32(s.freeLists[c].size()) * s.classSizes[c];
    for (const auto& block : s.large)
        largeBytes += block.second->getBlockSize();
    pf::logInfo("memory: heap %u KB in live blocks; %u chunks %u KB (%u KB free in size classes, %u KB uncarved, %u "
                "small); %u large blocks %u KB", s.used / 1024, unsigned(s.chunks.size()), chunkBytes / 1024,
                freeBytes / 1024, (s.chunkEnd - s.chunkNext) / 1024, s.smallChunks, unsigned(s.large.size()),
                largeBytes / 1024);
}

}

static void (*s_largeHook)() = nullptr;

void setLargeHook(void (*hook)())
{
    s_largeHook = hook;
}

x86::reg32 allocate(x86::reg32 size, bool zero)
{
    State& s = state();
    const x86::reg32 rounded = size ? (size + Granularity - 1) & ~(Granularity - 1) : Granularity;
    x86::reg32 address;
    int sizeClass = -1;
    {
        pf::LwLockGuard guard(s.mutex);
        if (rounded <= LargeSize)
        {
            sizeClass = s.classOf(rounded);
            std::vector<x86::reg32>& list = s.freeLists[sizeClass];
            if (!list.empty())
            {
                address = list.back();
                list.pop_back();
            }
            else
            {
                address = s.carve(s.classSizes[sizeClass]);
            }
        }
        else
        {
            // Very large blocks go to the top of the arena: a 74 MB track section that is loaded and released
            // several times found its place taken by small blocks when it shared the low end with them (run 43:
            // 110 MB free, largest range 65 MB).
            MemMap* block = new MemMap(rounded, rounded >= 16 * 1024 * 1024 ? MemMap::High : MemMap::Low,
                                       pf::perf::AllocHeapLarge);
            address = block->getBlockStart();
            if (rounded >= 8 * 1024 * 1024)
            {
                pf::logInfo("heap: large block of %u bytes at 0x%08x", unsigned(size), unsigned(address));
                if (s_largeHook)
                    s_largeHook();
            }
            s.large[address] = block;
        }
        s.blocks[address] = Block{size, sizeClass};
        s.used += size;
    }
    if (zero)
        memset(g_guestBase + address, 0, size);
    return address;
}

x86::reg32 tryAllocateOverflow(x86::reg32 size)
{
    State& s = state();
    const x86::reg32 rounded = size ? (size + Granularity - 1) & ~(Granularity - 1) : Granularity;
    MemMap* block = MemMap::tryCreate(rounded, MemMap::High, pf::perf::AllocHeapLarge);
    if (!block)
        return 0;
    const x86::reg32 address = block->getBlockStart();
    {
        pf::LwLockGuard guard(s.mutex);
        s.large[address] = block;
        s.blocks[address] = Block{size, -2};
        s.used += size;
        s.overflowUsed += block->getBlockSize();
    }
    return address;
}

x86::reg32 overflowUsed()
{
    State& s = state();
    pf::LwLockGuard guard(s.mutex);
    return s.overflowUsed;
}

bool release(x86::reg32 address)
{
    State& s = state();
    MemMap* large = nullptr;
    {
        pf::LwLockGuard guard(s.mutex);
        const auto it = s.blocks.find(address);
        if (it == s.blocks.end())
            return false;
        s.used -= it->second.size;
        if (it->second.sizeClass >= 0)
        {
            s.freeLists[it->second.sizeClass].push_back(address);
        }
        else
        {
            const auto block = s.large.find(address);
            large = block->second;
            if (it->second.sizeClass == -2)
                s.overflowUsed -= large->getBlockSize();
            s.large.erase(block);
            if (it->second.sizeClass == -1 && it->second.size >= 8 * 1024 * 1024)
                pf::logInfo("heap: large block of %u bytes at 0x%08x released", unsigned(it->second.size), unsigned(address));
        }
        s.blocks.erase(it);
    }
    delete large;
    return true;
}

x86::reg32 size(x86::reg32 address)
{
    State& s = state();
    pf::LwLockGuard guard(s.mutex);
    const auto it = s.blocks.find(address);
    return it == s.blocks.end() ? 0xffffffff : it->second.size;
}

x86::reg32 used()
{
    State& s = state();
    pf::LwLockGuard guard(s.mutex);
    return s.used;
}

}}
