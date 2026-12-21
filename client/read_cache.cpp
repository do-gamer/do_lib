#include "read_cache.h"

#include <atomic>
#include <cstring>
#include <memory>
#include <new>
#include <ctime>

#include "proc_util.h"

namespace
{
    // Aligned and smaller than a page: a block is readable exactly when each field in it is.
    // 1 KB x 256 per thread: about a third of the syscalls of reading field by field (simulated on
    // a trace of the bot's reads, test/tick_time_1218), larger blocks gain little more.
    constexpr size_t BLOCK_SIZE = 1024;
    constexpr size_t BLOCKS = 256;
    // The bot reads an object's fields in a burst a few us long, so a short age keeps most of the
    // gain (29 % of the syscalls of no cache, 22.5 % at 1 ms). A longer age lets the bot see a
    // new object through a block read before the game wrote it, or a freed one through an old
    // pointer, and DarkBot's second read of a string's header (its check that the string didn't
    // change while read) then comes from the same block: at 1 ms a game message read as garbage
    // (12-19 12:37). Without the cache two dependent reads are 1-3 us apart.
    constexpr uint64_t MAX_AGE_NS = 20'000;

    // Bumped by Invalidate(); a block read before belongs to an older epoch. 0: empty block.
    std::atomic<uint64_t> g_epoch { 1 };

    struct Block
    {
        uintptr_t index = 0;    // address / BLOCK_SIZE
        uint64_t read_ns = 0;
        uint64_t epoch = 0;
        pid_t pid = -1;
        uint8_t data[BLOCK_SIZE];
    };

    struct Cache
    {
        Block blocks[BLOCKS];
    };

    // Per thread, no locks: allocated on a thread's first read, freed when it ends.
    thread_local std::unique_ptr<Cache> t_cache;

    inline uint64_t now_ns()
    {
        timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ull + static_cast<uint64_t>(ts.tv_nsec);
    }
}

ssize_t read_cache::Read(pid_t pid, uintptr_t address, void *dest, size_t size)
{
    const uintptr_t index = address / BLOCK_SIZE;
    if (pid <= 0 || size == 0 || size > BLOCK_SIZE || (address + size - 1) / BLOCK_SIZE != index)
        return ProcUtil::ReadMemoryBytes(pid, address, dest, size);

    if (!t_cache)
    {
        t_cache.reset(new (std::nothrow) Cache);
        if (!t_cache)
            return ProcUtil::ReadMemoryBytes(pid, address, dest, size);
    }

    Block &block = t_cache->blocks[(index ^ (index >> 8)) % BLOCKS];
    const uint64_t epoch = g_epoch.load(std::memory_order_acquire);
    const uint64_t now = now_ns();
    if (block.epoch != epoch || block.index != index || block.pid != pid || now - block.read_ns > MAX_AGE_NS)
    {
        if (ProcUtil::ReadMemoryBytes(pid, index * BLOCK_SIZE, block.data, BLOCK_SIZE) != static_cast<ssize_t>(BLOCK_SIZE))
        {
            // unmapped (or the process is gone): the read on its own says what it gets
            block.epoch = 0;
            return ProcUtil::ReadMemoryBytes(pid, address, dest, size);
        }
        block.index = index;
        block.pid = pid;
        block.epoch = epoch;
        block.read_ns = now;
    }

    std::memcpy(dest, block.data + (address - index * BLOCK_SIZE), size);
    return static_cast<ssize_t>(size);
}

void read_cache::Invalidate()
{
    g_epoch.fetch_add(1, std::memory_order_acq_rel);
}
