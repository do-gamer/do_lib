#ifndef READ_CACHE_H
#define READ_CACHE_H

#include <cstddef>
#include <cstdint>
#include <sys/types.h>

// The bot's reads of the game's memory, through a small cache per thread.
//
// The bot reads ~6000 fields per tick, one syscall each: ~1 us apiece, ~90 % of its tick (measured
// 12-18). Most of them are next to each other (fields of one object), and a syscall reading 1 KB
// costs about the same as one reading 8 bytes. So a block is read once and the reads of its other
// fields are served from it, for MAX_AGE (20 us) at most: about as long as the bot takes for the
// fields of one object, so a read is never much older than one without the cache.
namespace read_cache
{
    // Same results as ProcUtil::ReadMemoryBytes: from the cache when the range lies in one block.
    ssize_t Read(pid_t pid, uintptr_t address, void *dest, size_t size);

    // Drops the blocks of every thread: after a write to the game's memory, a call into the game,
    // or when the flash process changes.
    void Invalidate();
}

#endif // READ_CACHE_H
