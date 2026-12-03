// A single-producer / single-consumer ring of variable-size entries, for handing work from
// one thread to another in order (the VU1 thread's queue, gs_vu.cpp).
//
// Entries are multiples of ALIGN bytes and never wrap: an entry that wouldn't fit before
// the end is preceded by a pad entry (its first uint32 is PAD) and starts at offset 0.
// The producer reserves room (waiting for the consumer if the ring is full), writes the
// entry and commits it; the consumer reads entries at its tail and advances the tail
// only after it has finished with one, so `tail == head` means everything was done.
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

struct SpscRing {
    static constexpr size_t ALIGN = 32;
    static constexpr uint32_t PAD = 0;
    std::vector<uint8_t> buf;
    size_t size = 0;
    std::atomic<uint64_t> head{0};          // committed (producer)
    std::atomic<uint64_t> tail{0};          // done (consumer)
    uint64_t head_local = 0;                // (producer)
    std::mutex mtx;
    std::condition_variable cv;
    std::atomic<bool> sleeping{false}, wake_sent{false}, stop{false};
    uint64_t full_waits = 0, entries = 0, drains = 0, wakes = 0;   // (producer)

    void init(size_t bytes) { buf.assign(bytes, 0); size = bytes; head = tail = head_local = 0; stop = false; }

    static size_t round(size_t n) { return (n + ALIGN - 1) & ~(ALIGN - 1); }

    // Room for an entry of `bytes` (its start); waits while the consumer is a ring behind.
    uint8_t* reserve(size_t bytes) {
        bytes = round(bytes);
        size_t pos = (size_t)(head_local % size);
        const size_t pad = pos + bytes > size ? size - pos : 0;
        if (head_local + pad + bytes - tail.load(std::memory_order_acquire) > size) {
            full_waits++;
            wake();
            while (head_local + pad + bytes - tail.load(std::memory_order_acquire) > size) std::this_thread::yield();
        }
        if (pad) {
            const uint32_t t = PAD;
            std::memcpy(&buf[pos], &t, 4);
            head_local += pad;
            pos = 0;
        }
        return &buf[pos];
    }
    void commit(size_t bytes) {
        head_local += round(bytes);
        head.store(head_local, std::memory_order_release);
        entries++;
        wake();
    }
    void wake() {   // (one notify per sleep)
        if (sleeping.load(std::memory_order_seq_cst) && !wake_sent.exchange(true)) {
            wakes++;
            std::lock_guard<std::mutex> lk(mtx);
            cv.notify_one();
        }
    }
    bool idle() const { return tail.load(std::memory_order_acquire) == head_local; }   // (producer)
    void drain() {   // (producer) until the consumer has done everything committed
        if (idle()) return;
        drains++;
        wake();
        for (int i = 0; !idle(); i++)
            if (i > 64) std::this_thread::yield();
    }
    // (Consumer) until there is an entry at t: spins briefly, yields a while, then sleeps.
    // False when stopping with nothing left.
    bool wait(uint64_t t) {
        for (int i = 0; i < 4000; i++) if (t != head.load(std::memory_order_acquire)) return true;
        auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(300);
        while (std::chrono::steady_clock::now() < until) {
            std::this_thread::yield();
            if (t != head.load(std::memory_order_acquire)) return true;
        }
        for (;;) {
            std::unique_lock<std::mutex> lk(mtx);
            wake_sent.store(false, std::memory_order_seq_cst);
            sleeping.store(true, std::memory_order_seq_cst);
            cv.wait_for(lk, std::chrono::milliseconds(2), [&] { return stop.load() || t != head.load(std::memory_order_acquire); });
            sleeping.store(false, std::memory_order_seq_cst);
            if (t != head.load(std::memory_order_acquire)) return true;
            if (stop.load()) return false;
        }
    }
};
