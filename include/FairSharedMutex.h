#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <semaphore>
#include <thread>

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#include <immintrin.h>
#endif

// Sharded reader-count fair shared mutex. Uncontended readers only touch their own cache-line-padded
// count slot and a read-only writers atomic (SeqCst Dekker handshake). When a writer arrives, it
// increments writers first so subsequent readers queue behind it on the FIFO turn ring.
class FairSharedMutex {
public:
    FairSharedMutex() {
        for (std::size_t i = 0; i < ring_size; i++) {
            turns[i].grant.store(i == 0 ? 0 : no_ticket, std::memory_order_relaxed);
        }
    }

    FairSharedMutex(const FairSharedMutex&) = delete;
    FairSharedMutex& operator=(const FairSharedMutex&) = delete;

    void lock_shared() {
        const std::size_t shard = thread_shard();
        if (writers.value.load(std::memory_order_seq_cst) == 0) {
            counts[shard].value.fetch_add(reader_unit, std::memory_order_seq_cst);
            if (writers.value.load(std::memory_order_seq_cst) == 0) {
                return;
            }
            leave_read(shard);
        }
        const std::uint64_t ticket = take_turn();
        counts[shard].value.fetch_add(reader_unit, std::memory_order_acquire);
        pass_turn(ticket);
    }

    void unlock_shared() {
        leave_read(thread_shard());
    }

    void lock() {
        writers.value.fetch_add(1, std::memory_order_seq_cst);
        const std::uint64_t ticket = take_turn();
        await_readers();
        held_ticket = ticket;
    }

    void unlock() {
        const std::uint64_t ticket = held_ticket;
        writers.value.fetch_sub(1, std::memory_order_release);
        pass_turn(ticket);
    }

private:
    static constexpr std::size_t shard_count = 64;
    static constexpr std::size_t ring_size = 64;
    static constexpr int turn_spins = 4000;
    static constexpr int drain_spins = 4000;
    static constexpr std::uint64_t reader_unit = 1;
    static constexpr std::uint64_t readers_mask = 0xFFFFFFFFULL;
    static constexpr std::uint64_t draining_bit = std::uint64_t{1} << 63;
    static constexpr std::uint64_t no_ticket = UINT64_MAX;

    struct alignas(64) PaddedAtomic {
        std::atomic<std::uint64_t> value{0};
    };

    struct alignas(64) TurnSlot {
        std::atomic<std::uint64_t> grant{no_ticket};
    };

    static void pause_cpu() noexcept {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
        _mm_pause();
#else
        std::this_thread::yield();
#endif
    }

    static std::size_t thread_shard() noexcept {
        static std::atomic<std::uint64_t> next_id{1};
        thread_local std::size_t slot = 0;
        if (slot == 0) {
            const std::uint64_t id = next_id.fetch_add(1, std::memory_order_relaxed);
            slot = static_cast<std::size_t>(((id * 0x9E3779B97F4A7C15ULL) >> 32) % shard_count) + 1;
        }
        return slot - 1;
    }

    void leave_read(std::size_t shard) {
        const std::uint64_t before = counts[shard].value.fetch_sub(reader_unit, std::memory_order_release);
        if ((before & draining_bit) == 0 || (before & readers_mask) != reader_unit) {
            return;
        }
        if ((counts[shard].value.fetch_and(~draining_bit, std::memory_order_acq_rel) & draining_bit) != 0) {
            drained.release();
        }
    }

    void await_readers() {
        for (std::size_t shard = 0; shard < shard_count; shard++) {
            await_shard(shard);
        }
    }

    void await_shard(std::size_t shard) {
        std::atomic<std::uint64_t>& count = counts[shard].value;
        int spins = 0;
        for (;;) {
            if ((count.load(std::memory_order_seq_cst) & readers_mask) == 0) {
                return;
            }
            if (spins < drain_spins) {
                spins++;
                pause_cpu();
                continue;
            }
            if ((count.fetch_or(draining_bit, std::memory_order_seq_cst) & readers_mask) == 0) {
                if ((count.fetch_and(~draining_bit, std::memory_order_seq_cst) & draining_bit) == 0) {
                    drained.acquire();
                }
                return;
            }
            drained.acquire();
            spins = 0;
        }
    }

    std::uint64_t take_turn() {
        const std::uint64_t ticket = next.value.fetch_add(1, std::memory_order_relaxed);
        std::atomic<std::uint64_t>& slot = turns[ticket % ring_size].grant;
        for (int spin = 0; spin < turn_spins; spin++) {
            if (slot.load(std::memory_order_acquire) == ticket) {
                return ticket;
            }
            pause_cpu();
        }
        for (;;) {
            const std::uint64_t seen = slot.load(std::memory_order_acquire);
            if (seen == ticket) {
                return ticket;
            }
            slot.wait(seen, std::memory_order_acquire);
        }
    }

    void pass_turn(std::uint64_t ticket) {
        const std::uint64_t following = ticket + 1;
        std::atomic<std::uint64_t>& slot = turns[following % ring_size].grant;
        slot.store(following, std::memory_order_release);
        slot.notify_all();
    }

    std::array<PaddedAtomic, shard_count> counts{};
    PaddedAtomic writers{};
    PaddedAtomic next{};
    std::array<TurnSlot, ring_size> turns{};
    std::binary_semaphore drained{0};
    std::uint64_t held_ticket = 0;
};
