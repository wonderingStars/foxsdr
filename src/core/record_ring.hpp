// record_ring.hpp - the bounded hand-over between the thread that makes a recording's bytes and the thread that writes them to the disk (0.99.120, lane RC1).
//
// WHY. A recording's write used to run on the radio's DSP thread: Recorder::writeIq / writeAudio fwrite()d into a 256 KiB stdio buffer, which spills to the
// operating system every 256 KiB, and the DSP thread waited for every spill. On a disk that answered late (a sleeping drive, a synchronised folder, a scanner
// holding the file, a busy system volume) the DSP thread stood still and the radio's samples were dropped at the ring in front of it, and the sound ran late.
// The recorder now encodes into THIS ring and a writer thread of its own drains it; the DSP thread never waits for the disk.
//
// WHAT IT IS. A single-producer single-consumer ring of variable-length items in fixed storage, allocated once, by the thread that makes the take (never on
// the DSP thread). An item is an 8-byte header (a 32-bit tag, a 32-bit length) and a payload padded to a multiple of 8, in one piece (an item that would not fit
// before the end of the storage is preceded by a pad item that skips to the start). The producer reserves room, encodes straight into it, and commits; the
// consumer looks at the oldest item and pops it. Both are wait-free: no lock, no allocation, no system call. A reserve that does not fit returns nullptr and
// changes nothing - THE CALLER DROPS ITS BLOCK AND COUNTS IT, which is the whole point: when the disk cannot keep up, the RECORDING loses data and the radio does not.
//
// MEMORY. capacityBytes, fixed at construction. The recorder sizes it from the take's byte rate (see recordQueueBytes in core/recorder.cpp: 2 seconds of the
// take, at least 4 MiB, at most 64 MiB).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>

namespace cascade::core {

class RecordRing {
public:
    // The tags an item can carry. 0 is the pad item the ring writes itself.
    static constexpr std::uint32_t kPad = 0;

    explicit RecordRing(std::size_t capacityBytes)
        : cap_(roundUp8(capacityBytes < 4096 ? 4096 : capacityBytes)),
          // Uninitialised on purpose: zero-filling a 64 MiB ring would touch every page of it on the control thread at begin(). (The memory is resident once the ring has been written round once, which at a take's own byte rate is two seconds.)
          buf_(new unsigned char[cap_]) {}
    RecordRing(const RecordRing&) = delete;
    RecordRing& operator=(const RecordRing&) = delete;

    std::size_t capacity() const { return cap_; }

    // ---- producer (one thread) ----
    // Room for one item of `len` payload bytes, header written; nullptr when it does not fit (nothing changed, nothing queued). The payload is the caller's to
    // fill; the item is invisible to the consumer until commit(). Reserve and commit come in pairs, one item at a time.
    unsigned char* reserve(std::uint32_t tag, std::size_t len) {
        const std::size_t need = 8 + roundUp8(len);
        if (need > cap_) { return nullptr; }
        const std::uint64_t tail = tail_.load(std::memory_order_relaxed);
        const std::uint64_t head = head_.load(std::memory_order_acquire);
        const std::size_t off = static_cast<std::size_t>(tail % cap_);
        const std::size_t toEnd = cap_ - off;
        const std::size_t pad = need > toEnd ? toEnd : 0;
        if (need + pad > cap_ - static_cast<std::size_t>(tail - head)) { return nullptr; }
        std::uint64_t at = tail;
        if (pad != 0) {
            putHeader(buf_.get() + off, kPad, static_cast<std::uint32_t>(pad - 8));
            at += pad;
        }
        unsigned char* item = buf_.get() + static_cast<std::size_t>(at % cap_);
        putHeader(item, tag, static_cast<std::uint32_t>(len));
        pending_ = at + need;
        return item + 8;
    }
    void commit() { tail_.store(pending_, std::memory_order_release); }

    // ---- consumer (one thread) ----
    // The oldest item, or false when there is none. The payload stays valid until pop().
    bool front(std::uint32_t& tag, const unsigned char*& payload, std::size_t& len) {
        for (;;) {
            const std::uint64_t head = head_.load(std::memory_order_relaxed);
            if (head == tail_.load(std::memory_order_acquire)) { return false; }
            const unsigned char* item = buf_.get() + static_cast<std::size_t>(head % cap_);
            std::uint32_t t = 0, l = 0;
            std::memcpy(&t, item, 4);
            std::memcpy(&l, item + 4, 4);
            if (t == kPad) {   // the end of the storage, skipped
                head_.store(head + 8 + roundUp8(l), std::memory_order_release);
                continue;
            }
            tag = t;
            len = l;
            payload = item + 8;
            return true;
        }
    }
    void pop() {
        const std::uint64_t head = head_.load(std::memory_order_relaxed);
        const unsigned char* item = buf_.get() + static_cast<std::size_t>(head % cap_);
        std::uint32_t l = 0;
        std::memcpy(&l, item + 4, 4);
        head_.store(head + 8 + roundUp8(l), std::memory_order_release);
    }

    // Bytes queued, any thread (a snapshot: the two ends move while it is read).
    std::size_t usedBytes() const {
        const std::uint64_t head = head_.load(std::memory_order_acquire);
        const std::uint64_t tail = tail_.load(std::memory_order_acquire);
        return tail >= head ? static_cast<std::size_t>(tail - head) : 0;
    }
    bool empty() const { return usedBytes() == 0; }

private:
    static std::size_t roundUp8(std::size_t n) { return (n + 7u) & ~static_cast<std::size_t>(7u); }
    static void putHeader(unsigned char* at, std::uint32_t tag, std::uint32_t len) {
        std::memcpy(at, &tag, 4);
        std::memcpy(at + 4, &len, 4);
    }

    const std::size_t cap_;
    std::unique_ptr<unsigned char[]> buf_;
    alignas(64) std::atomic<std::uint64_t> head_{0};   // consumer
    alignas(64) std::atomic<std::uint64_t> tail_{0};   // producer
    std::uint64_t pending_ = 0;                        // producer: where tail_ goes at commit()
};

}  // namespace cascade::core
