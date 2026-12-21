// Tests client/read_cache.cpp against a child process. The child's memory is shared with the
// test, so the test can change it the way the game thread changes the game's state.
#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>
#include <vector>

#include <signal.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include "proc_util.h"
#include "read_cache.h"
#include "test_util.h"

using namespace std::chrono;

namespace
{
    constexpr size_t SIZE = 1u << 20;

    struct Game
    {
        pid_t pid = -1;
        uint8_t *mem = nullptr;     // the same pages as in the child
        uintptr_t none = 0;         // a page the child can't read

        void start()
        {
            mem = static_cast<uint8_t *>(mmap(nullptr, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
            for (size_t i = 0; i < SIZE; i++)
                mem[i] = static_cast<uint8_t>(i * 7 + (i >> 8));
            none = reinterpret_cast<uintptr_t>(mmap(nullptr, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
            pid = fork();
            if (pid == 0)
            {
                pause();
                _exit(0);
            }
        }

        uintptr_t at(size_t offset) const { return reinterpret_cast<uintptr_t>(mem) + offset; }

        void stop()
        {
            kill(pid, SIGKILL);
            waitpid(pid, nullptr, 0);
        }
    };

    template <typename T>
    T cached(pid_t pid, uintptr_t address)
    {
        T v {};
        CHECK_EQ(read_cache::Read(pid, address, &v, sizeof(v)), static_cast<ssize_t>(sizeof(v)));
        return v;
    }
}

int main()
{
    test::Suite suite("read cache");
    Game game;
    game.start();

    suite.run("same bytes as a direct read, any size and alignment (also across blocks)", [&]
    {
        int wrong = 0;
        std::vector<uint8_t> a(3000), b(3000);
        const size_t sizes[] = { 1, 2, 4, 8, 16, 100, 1000, 1024, 1025, 3000 };
        for (size_t size : sizes)
        {
            for (size_t off = 0; off + size < SIZE; off += 977 + size)
            {
                ssize_t n1 = read_cache::Read(game.pid, game.at(off), a.data(), size);
                ssize_t n2 = ProcUtil::ReadMemoryBytes(game.pid, game.at(off), b.data(), size);
                if (n1 != n2 || std::memcmp(a.data(), b.data(), size) != 0)
                    wrong++;
            }
        }
        CHECK_EQ(wrong, 0);
    });

    suite.run("unreadable memory and a missing process fail like a direct read", [&]
    {
        uint64_t v = 0;
        CHECK_EQ(read_cache::Read(game.pid, game.none + 8, &v, sizeof(v)), ProcUtil::ReadMemoryBytes(game.pid, game.none + 8, &v, sizeof(v)));
        CHECK(read_cache::Read(game.pid, game.none + 8, &v, sizeof(v)) < 0);
        CHECK(read_cache::Read(game.pid, 0x10, &v, sizeof(v)) < 0);
        CHECK(read_cache::Read(-1, game.at(0), &v, sizeof(v)) < 0);
        CHECK(read_cache::Read(999999999, game.at(0), &v, sizeof(v)) < 0);
    });

    suite.run("a change of the game shows at once (20 us)", [&]
    {
        const uintptr_t address = game.at(4096 + 64);
        uint64_t value = 1;
        std::memcpy(game.mem + 4096 + 64, &value, sizeof(value));
        read_cache::Invalidate();
        CHECK_EQ(cached<uint64_t>(game.pid, address), 1u);

        value = 2;   // the game thread changes it
        std::memcpy(game.mem + 4096 + 64, &value, sizeof(value));
        auto t0 = steady_clock::now();
        uint64_t got = 0;
        while ((got = cached<uint64_t>(game.pid, address)) != 2 && steady_clock::now() - t0 < milliseconds(50))
            ;
        double ms = duration<double, std::milli>(steady_clock::now() - t0).count();
        test::info("changed value read after %.2f ms", ms);
        CHECK_EQ(got, 2u);
        CHECK(ms < 5);

        // a block is not served once it is older than 20 us, read again or not
        value = 3;
        std::memcpy(game.mem + 4096 + 64, &value, sizeof(value));
        CHECK_EQ(cached<uint64_t>(game.pid, address + 8), *reinterpret_cast<uint64_t *>(game.mem + 4096 + 72));
        std::this_thread::sleep_for(microseconds(100));
        CHECK_EQ(cached<uint64_t>(game.pid, address), 3u);
    });

    suite.run("the bot's own write and a call into the game are seen at once (Invalidate)", [&]
    {
        const uintptr_t address = game.at(8192);
        CHECK_EQ(cached<uint32_t>(game.pid, address), *reinterpret_cast<uint32_t *>(game.mem + 8192));
        uint32_t value = 0xabcdef01;
        iovec local { &value, sizeof(value) }, remote { reinterpret_cast<void *>(address), sizeof(value) };
        CHECK_EQ(process_vm_writev(game.pid, &local, 1, &remote, 1, 0), static_cast<ssize_t>(sizeof(value)));
        read_cache::Invalidate();
        CHECK_EQ(cached<uint32_t>(game.pid, address), 0xabcdef01u);
    });

    suite.run("Invalidate on one thread drops the blocks of the others", [&]
    {
        const uintptr_t address = game.at(16384);
        uint32_t value = 5;
        std::memcpy(game.mem + 16384, &value, sizeof(value));
        read_cache::Invalidate();

        std::atomic<int> step { 0 };
        uint32_t seen = 0;
        std::thread reader([&]
        {
            CHECK_EQ(cached<uint32_t>(game.pid, address), 5u);
            step = 1;
            while (step != 2)
                ;
            seen = cached<uint32_t>(game.pid, address);
        });
        while (step != 1)
            ;
        value = 6;
        std::memcpy(game.mem + 16384, &value, sizeof(value));
        read_cache::Invalidate();
        step = 2;
        reader.join();
        CHECK_EQ(seen, 6u);
    });

    suite.run("blocks of another process are never served", [&]
    {
        Game other;
        other.start();
        std::memset(other.mem, 0x5a, SIZE);
        // same address in both processes isn't guaranteed: compare against each one's own bytes
        CHECK_EQ(cached<uint8_t>(game.pid, game.at(100)), game.mem[100]);
        CHECK_EQ(cached<uint8_t>(other.pid, other.at(100)), 0x5a);
        CHECK_EQ(cached<uint8_t>(game.pid, game.at(100)), game.mem[100]);
        other.stop();
    });

    suite.run("faster than reading field by field (the bot's reads of an object)", [&]
    {
        // 6000 reads of 4/8 bytes over 40 objects of 128 bytes, like a tick
        auto tick = [&](bool use_cache)
        {
            uint64_t sum = 0, v = 0;
            for (int i = 0; i < 6000; i++)
            {
                uintptr_t a = game.at(65536 + (i % 40) * 4096 + (i * 8) % 128);
                if (use_cache)
                    read_cache::Read(game.pid, a, &v, 8);
                else
                    ProcUtil::ReadMemoryBytes(game.pid, a, &v, 8);
                sum += v;
            }
            return sum;
        };
        tick(true);
        auto t0 = steady_clock::now();
        for (int i = 0; i < 20; i++) tick(false);
        auto t1 = steady_clock::now();
        for (int i = 0; i < 20; i++) tick(true);
        auto t2 = steady_clock::now();
        double direct = duration<double, std::milli>(t1 - t0).count() / 20, with = duration<double, std::milli>(t2 - t1).count() / 20;
        test::info("6000 reads: %.2f ms direct, %.2f ms with the cache", direct, with);
        CHECK(with * 2 < direct);
    });

    game.stop();
    return suite.finish();
}
