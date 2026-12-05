/// Phase 3 — Loopback Optimization unit tests.
///
/// Tests:
///   1. FrameHeader flags (kFlagPooled)
///   2. ShmRingWriter::cancelSlot — cancel + re-acquire
///   3. A ring tells its reader when the writer lets go
///   4. A ring view never claims more bytes than a slot holds
///   5. ShmDataPool retain / release
///   6. ShmDataPool refuses offsets that are not its own
///   7. ShmDataPool layout sizes
///   8. ShmDataPool allocate + release basic
///   9. ShmDataPool ref-count → auto-free
///  10. ShmDataPool pool-full → nullptr
///  11. ShmDataPool concurrent release
///  12. ShmDataPool split on alloc
///  13. HugePages TryHuge fallback
///  14. PoolDescriptor round-trip through ring
///  15. ShmDataPool merges returned blocks (no fragmentation)
///  16. ShmDataPool releases on other threads racing allocations

#include "test_support.hpp"
#include "transport_helpers.hpp"
#include <lux/communication/transport/FrameHeader.hpp>
#include <lux/communication/transport/ShmRingBuffer.hpp>
#include <lux/communication/transport/ShmRingWriter.hpp>
#include <lux/communication/transport/ShmRingReader.hpp>
#include <lux/communication/transport/ShmDataPool.hpp>
#include <lux/communication/detail/Codecs.hpp>
#include <lux/communication/platform/SharedMemory.hpp>
#include <lux/communication/platform/Process.hpp>

#include <cassert>
#include <cstring>
#include <iostream>
#include <thread>
#include <vector>
#include <cstddef>
#include <chrono>
#include <atomic>
#include <string>

using namespace lux::communication;
using namespace test_transport;

// ─── Helpers ───────────────────────────────────────────────────────────────────

static int tests_passed = 0;
static int tests_failed = 0;

#define CHECK(expr) \
    do { \
        if (!(expr)) { \
            std::cerr << "  FAIL: " #expr " (line " << __LINE__ << ")\n"; \
            ++tests_failed; \
        } else { \
            ++tests_passed; \
        } \
    } while (0)

// POD test message types.
struct TestPod {
    int32_t  x;
    float    y;
    double   z;
};
static_assert(TriviallyCopyableMessage<TestPod>);

struct LargePod {
    char data[128 * 1024]; // 128 KB — above kPoolThreshold
};
static_assert(TriviallyCopyableMessage<LargePod>);

// ─── Test 1: FrameHeader new flags ─────────────────────────────────────────────

void test_frame_header_new_flags() {
    std::cout << "[1] FrameHeader new flags ... ";

    transport::FrameHeader h;
    CHECK(!transport::isPooled(h));
    CHECK(transport::isValidFrame(h));

    transport::setPooled(h);
    CHECK(transport::isPooled(h));
    CHECK(transport::isValidFrame(h));

    // The payload's encoding is a field of its own, not part of the flags.
    h.encoding = codec::EncodingId(codec::Format::Native, 1).value();
    CHECK(transport::isValidFrame(h));
    CHECK(transport::isPooled(h));

    // Bit positions don't overlap.
    CHECK(transport::kFlagPooled == 0x20); // bit 5
    CHECK((transport::kFlagPooled & (transport::kFlagPing | transport::kFlagPong)) == 0);

    std::cout << "OK\n";
}

// ─── Test 2: a slot not committed ────────────────────────────────────────────────────────

void test_cancel_slot() {
    std::cout << "[2] a slot not committed ... ";

    auto writer = expectOk(transport::ShmRingWriter::create("test_cancel_slot_ring", 4, 4096));

    // Acquire a slot.
    void* slot1 = writer.acquireSlot();
    CHECK(slot1 != nullptr);

    // Not committed: no reader sees it, and the next acquire gives it again.
    auto reader = expectOk(transport::ShmRingReader::open("test_cancel_slot_ring"));
    CHECK(!reader.acquireReadView());

    void* slot2 = writer.acquireSlot();
    CHECK(slot2 != nullptr);
    CHECK(slot2 == slot1);

    // Clean up: commit and release.
    writer.commitSlot(0);

    std::cout << "OK\n";
}

// ─── Test 3: a ring tells its reader when the writer lets go ───────────────────

void test_ring_closed_flag() {
    std::cout << "[3] ring closed by writer ... ";

    auto reader = [] {
        auto writer = expectOk(transport::ShmRingWriter::create("test_ring_closed", 4, 4096));
        auto r = expectOk(transport::ShmRingReader::open("test_ring_closed"));
        CHECK(!r.closed());

        const uint32_t last_words = 0xC0FFEE;
        CHECK(ringWrite(writer, &last_words, sizeof(last_words)));
        return r; // the writer is destroyed here, with one message unread
    }();

    CHECK(reader.closed());

    // What was written before the writer left is still there to read.
    uint32_t got = 0;
    CHECK(ringRead(reader, &got, sizeof(got)) == sizeof(got));
    CHECK(got == 0xC0FFEE);
    CHECK(ringRead(reader, &got, sizeof(got)) == 0);

    std::cout << "OK\n";
}

// ─── Test 4: a slot never claims more bytes than it holds ──────────────────────

void test_ring_view_size_is_bounded() {
    std::cout << "[4] ring view size bounded by the slot ... ";

    constexpr uint32_t slot_size = 4096;
    auto writer = expectOk(transport::ShmRingWriter::create("test_ring_bounded", 4, slot_size));
    auto reader = expectOk(transport::ShmRingReader::open("test_ring_bounded"));

    // A writer that lies about how much it wrote (the size field is just
    // shared memory) must not make the reader walk off the end of the slot.
    CHECK(writer.acquireSlot() != nullptr);
    writer.commitSlot(64u * 1024 * 1024);

    auto view = reader.acquireReadView();
    CHECK(static_cast<bool>(view));
    CHECK(view.size() <= transport::maxSlotPayload(slot_size));

    std::cout << "OK\n";
}

// ─── Test 5: ShmDataPool retain / release ──────────────────────────────────────

void test_pool_retain() {
    std::cout << "[5] ShmDataPool retain ... ";

    auto pool = expectOk(transport::ShmDataPool::create("test_pool_retain", 1024 * 1024, 256));

    // The publisher's pattern: one reference of its own while it hands the
    // block to each reader, dropped once every reader has its own.
    auto block = pool.allocate(1024, 1);
    CHECK(block.payload != nullptr);
    pool.retain(block.pool_offset); // reader A
    pool.retain(block.pool_offset); // reader B
    pool.release(block.pool_offset); // the publisher's own
    CHECK(pool.allocatedBytes() > 0);
    pool.release(block.pool_offset); // reader A
    CHECK(pool.allocatedBytes() > 0);
    pool.release(block.pool_offset); // reader B: last one, block is freed
    CHECK(pool.allocatedBytes() == 0);

    std::cout << "OK\n";
}

// ─── Test 6: ShmDataPool refuses offsets that are not its own ──────────────────

void test_pool_rejects_foreign_offsets() {
    std::cout << "[6] ShmDataPool rejects foreign offsets ... ";

    constexpr uint64_t capacity = 1024 * 1024;
    auto pool = expectOk(transport::ShmDataPool::create("test_pool_foreign", capacity, 256));

    auto block = pool.allocate(1024, 1);
    CHECK(block.payload != nullptr);
    const uint64_t allocated = pool.allocatedBytes();

    // Reads: the range must lie inside the pool.
    CHECK(pool.read(block.pool_offset, 1024) == block.payload);
    CHECK(pool.read(0, 16) == nullptr);                          // the pool header
    CHECK(pool.read(block.pool_offset, 2 * 1024 * 1024) == nullptr); // runs past the end
    CHECK(pool.read(64 * capacity, 16) == nullptr);              // far outside

    // References: an offset that cannot be a block's is ignored, not written through.
    pool.release(3);
    pool.release(64 * capacity);
    pool.release(block.pool_offset + 1); // misaligned
    pool.retain(64 * capacity);
    CHECK(pool.allocatedBytes() == allocated);

    pool.release(block.pool_offset);
    CHECK(pool.allocatedBytes() == 0);

    std::cout << "OK\n";
}

// ─── Test 7: ShmDataPool layout sizes ──────────────────────────────────────────

void test_pool_layout() {
    std::cout << "[7] ShmDataPool layout ... ";

    CHECK(sizeof(transport::PoolHeader)     == 64);
    CHECK(sizeof(transport::BlockHeader)    == 32);
    CHECK(sizeof(transport::PoolDescriptor) == 16);
    CHECK(alignof(transport::PoolHeader)    == 64);
    CHECK(alignof(transport::BlockHeader)   == 16);

    std::cout << "OK\n";
}

// ─── Test 8: ShmDataPool allocate + release ────────────────────────────────────

void test_pool_alloc_release() {
    std::cout << "[8] ShmDataPool alloc/release ... ";

    // 1 MB pool, min block 256B.
    auto pool = expectOk(transport::ShmDataPool::create("test_pool_alloc", 1024 * 1024, 256));

    CHECK(pool.capacity() == 1024 * 1024);
    CHECK(pool.allocatedBytes() == 0);

    // Allocate 1024 bytes with ref_count=1.
    auto result = pool.allocate(1024, 1);
    CHECK(result.payload != nullptr);
    CHECK(result.pool_offset > 0);
    CHECK(pool.allocatedBytes() > 0);

    // Write some data.
    std::memset(result.payload, 0xAB, 1024);

    // Read it back.
    const void* read_ptr = pool.read(result.pool_offset, 1024);
    CHECK(read_ptr != nullptr);
    CHECK(read_ptr == result.payload);

    // Release (ref_count goes from 1 to 0 → block freed).
    uint64_t alloc_before = pool.allocatedBytes();
    pool.release(result.pool_offset);
    CHECK(pool.allocatedBytes() < alloc_before);

    std::cout << "OK\n";
}

// ─── Test 9: ShmDataPool refcount auto-free ────────────────────────────────────

void test_pool_refcount() {
    std::cout << "[9] ShmDataPool refcount ... ";

    auto pool = expectOk(transport::ShmDataPool::create("test_pool_refcount", 1024 * 1024, 256));

    // ref_count = 3.
    auto result = pool.allocate(512, 3);
    CHECK(result.payload != nullptr);
    uint64_t alloc_after = pool.allocatedBytes();
    CHECK(alloc_after > 0);

    // Release 1st — still allocated.
    pool.release(result.pool_offset);
    CHECK(pool.allocatedBytes() == alloc_after);

    // Release 2nd — still allocated.
    pool.release(result.pool_offset);
    CHECK(pool.allocatedBytes() == alloc_after);

    // Release 3rd — freed.
    pool.release(result.pool_offset);
    CHECK(pool.allocatedBytes() < alloc_after);

    std::cout << "OK\n";
}

// ─── Test 10: ShmDataPool pool-full ────────────────────────────────────────────

void test_pool_full() {
    std::cout << "[10] ShmDataPool full ... ";

    // Small pool: 512 bytes (very tight).
    auto pool = expectOk(transport::ShmDataPool::create("test_pool_full", 512, 64));

    // Try to allocate more than the pool can hold.
    auto r1 = pool.allocate(400, 1);
    CHECK(r1.payload != nullptr);

    // Second alloc should fail — not enough space.
    auto r2 = pool.allocate(400, 1);
    CHECK(r2.payload == nullptr);

    // Release first, then second should succeed.
    pool.release(r1.pool_offset);
    auto r3 = pool.allocate(400, 1);
    CHECK(r3.payload != nullptr);

    pool.release(r3.pool_offset);

    std::cout << "OK\n";
}

// ─── Test 11: ShmDataPool concurrent release ───────────────────────────────────

void test_pool_concurrent_release() {
    std::cout << "[11] ShmDataPool concurrent release ... ";

    auto pool = expectOk(transport::ShmDataPool::create("test_pool_concurrent", 1024 * 1024, 256));

    constexpr int N = 4;
    auto result = pool.allocate(1024, N);
    CHECK(result.payload != nullptr);
    uint64_t alloc_bytes = pool.allocatedBytes();

    // N threads each release once.
    std::vector<std::thread> threads;
    threads.reserve(N);
    for (int i = 0; i < N; ++i) {
        threads.emplace_back([&pool, rc_offset = result.pool_offset]() {
            pool.release(rc_offset);
        });
    }
    for (auto& t : threads) t.join();

    // After all releases, block should be freed.
    CHECK(pool.allocatedBytes() < alloc_bytes);

    std::cout << "OK\n";
}

// ─── Test 12: ShmDataPool split ────────────────────────────────────────────────

void test_pool_split() {
    std::cout << "[12] ShmDataPool split ... ";

    // 64KB pool.
    auto pool = expectOk(transport::ShmDataPool::create("test_pool_split", 64 * 1024, 256));

    // Allocate a small block.
    auto r1 = pool.allocate(1024, 1);
    CHECK(r1.payload != nullptr);

    // Allocate another — should come from split remainder.
    auto r2 = pool.allocate(1024, 1);
    CHECK(r2.payload != nullptr);
    CHECK(r2.pool_offset != r1.pool_offset);

    // Both should be readable.
    std::memset(r1.payload, 0x11, 1024);
    std::memset(r2.payload, 0x22, 1024);
    CHECK(static_cast<const uint8_t*>(pool.read(r1.pool_offset, 1))[0] == 0x11);
    CHECK(static_cast<const uint8_t*>(pool.read(r2.pool_offset, 1))[0] == 0x22);

    pool.release(r1.pool_offset);
    pool.release(r2.pool_offset);

    std::cout << "OK\n";
}

// ─── Test 13: HugePages TryHuge fallback ───────────────────────────────────────

void test_huge_pages_fallback() {
    std::cout << "[13] HugePages TryHuge fallback ... ";

    const std::string name = "test_huge_try";

    // TryHuge should succeed even without huge page privileges (graceful fallback).
    auto seg = platform::SharedMemorySegment::open(
        name, 4 * 1024 * 1024, true, platform::HugePageOption::TryHuge);
    CHECK(seg != nullptr);
    CHECK(seg->data() != nullptr);
    CHECK(seg->size() >= 4 * 1024 * 1024);

    // (Whether it got huge pages depends on the system's configuration.)

    seg->unlink();
    seg.reset();

    // None mode should also work (existing behaviour).
    auto seg2 = platform::SharedMemorySegment::open(
        "test_huge_none", 4096, true,
        platform::HugePageOption::None);
    CHECK(seg2 != nullptr);
    seg2->unlink();
    seg2.reset();

    std::cout << "OK\n";
}

// ─── Test 14: PoolDescriptor round-trip through ring ───────────────────────────

void test_pool_descriptor_ring_roundtrip() {
    std::cout << "[14] PoolDescriptor ring roundtrip ... ";

    auto writer = expectOk(transport::ShmRingWriter::create("test_pool_desc_ring", 4, 4096));
    auto reader = expectOk(transport::ShmRingReader::open("test_pool_desc_ring"));

    // Build frame header with kFlagPooled set.
    transport::FrameHeader hdr;
    hdr.topic_hash   = 12345;
    hdr.publisher      = 1;
    hdr.payload_size = sizeof(transport::PoolDescriptor);
    hdr.encoding = codec::EncodingId(codec::Format::Native, 1).value();
    transport::setPooled(hdr);

    // Build descriptor.
    transport::PoolDescriptor desc;
    desc.pool_offset      = 0x1000;
    desc.data_size        = 65536;

    // Write to ring.
    void* slot = writer.acquireSlot();
    CHECK(slot != nullptr);
    std::memcpy(slot, &hdr, sizeof(hdr));
    std::memcpy(static_cast<char*>(slot) + sizeof(hdr), &desc, sizeof(desc));
    writer.commitSlot(static_cast<uint32_t>(sizeof(hdr) + sizeof(desc)));

    // Read from ring.
    auto view = reader.acquireReadView(); // committed above: there
    CHECK(view.data() != nullptr);

    auto* read_hdr = static_cast<const transport::FrameHeader*>(view.data());
    CHECK(transport::isPooled(*read_hdr));
    CHECK(read_hdr->topic_hash == 12345);
    CHECK(read_hdr->payload_size == sizeof(transport::PoolDescriptor));

    const auto* read_desc = reinterpret_cast<const transport::PoolDescriptor*>(
        static_cast<const char*>(view.data()) + sizeof(transport::FrameHeader));
    CHECK(read_desc->pool_offset == 0x1000);
    CHECK(read_desc->data_size == 65536);

    view.release();

    std::cout << "OK\n";
}

// ─── Test 15: ShmDataPool merges what is returned ──────────────────────────────

void test_pool_coalesces() {
    std::cout << "[15] ShmDataPool merges returned blocks ... ";

    auto pool = expectOk(transport::ShmDataPool::create("test_pool_coalesce", 64u << 20));

    // Carved into 1 MB blocks, all given back: the pool is one piece again.
    std::vector<uint64_t> held;
    for (;;) {
        auto r = pool.allocate(1u << 20, 1);
        if (!r.payload) break;
        held.push_back(r.pool_offset);
    }
    CHECK(held.size() >= 60);
    for (auto off : held) pool.release(off);
    CHECK(pool.allocatedBytes() == 0);
    auto big = pool.allocate(48u << 20, 1);
    CHECK(big.payload != nullptr);
    pool.release(big.pool_offset);

    // Sizes that vary, a few in flight, given back in another order than
    // taken: never a failure while most of the pool is free.
    std::vector<uint64_t> live;
    int fails = 0;
    for (int i = 0; i < 3000; ++i) {
        auto r = pool.allocate(((1u + (i * 7) % 5) << 20) + (i % 3) * 4096, 1);
        if (!r.payload) { ++fails; continue; }
        live.push_back(r.pool_offset);
        if (live.size() > 6) {
            const size_t k = static_cast<size_t>(i) % live.size();
            pool.release(live[k]);
            live.erase(live.begin() + static_cast<std::ptrdiff_t>(k));
        }
    }
    CHECK(fails == 0);
    for (auto off : live) pool.release(off);
    CHECK(pool.allocatedBytes() == 0);
    auto whole = pool.allocate((64u << 20) - 64, 1);
    CHECK(whole.payload != nullptr);
    pool.release(whole.pool_offset);

    std::cout << "OK\n";
}

// ─── Test 16: ShmDataPool releases on other threads while allocating ──────────

void test_pool_release_races_allocate() {
    std::cout << "[16] ShmDataPool releases racing allocations ... ";

    auto pool = expectOk(transport::ShmDataPool::create("test_pool_race", 16u << 20));

    // The allocator hands each block to a reader thread, which checks the
    // block is still its own and gives it back.
    constexpr int kReaders = 4;
    struct Handoff { std::atomic<uint64_t> offset{0}; std::atomic<uint32_t> size{0}; };
    std::vector<Handoff> slots(kReaders);
    std::atomic<bool> done{false};
    std::atomic<int> corrupt{0};
    std::vector<std::thread> readers;
    for (int t = 0; t < kReaders; ++t) {
        readers.emplace_back([&, t] {
            while (!done.load() || slots[t].offset.load() != 0) {
                const uint64_t off = slots[t].offset.load(std::memory_order_acquire);
                if (off == 0) { std::this_thread::yield(); continue; }
                const uint32_t n = slots[t].size.load();
                const auto* p = static_cast<const uint8_t*>(pool.read(off, n));
                if (!p || p[0] != static_cast<uint8_t>(t + 1) || p[n - 1] != static_cast<uint8_t>(t + 1))
                    corrupt.fetch_add(1);
                slots[t].offset.store(0, std::memory_order_release);
                pool.release(off);
            }
        });
    }
    int fails = 0;
    for (int i = 0; i < 20000; ++i) {
        const int t = i % kReaders;
        while (slots[t].offset.load(std::memory_order_acquire) != 0) std::this_thread::yield();
        const uint32_t n = 4096u * (1u + static_cast<uint32_t>(i * 13) % 200);
        auto r = pool.allocate(n, 1);
        if (!r.payload) { ++fails; continue; }
        std::memset(r.payload, t + 1, n);
        slots[t].size.store(n);
        slots[t].offset.store(r.pool_offset, std::memory_order_release);
    }
    done = true;
    for (auto& th : readers) th.join();
    CHECK(corrupt.load() == 0);
    CHECK(fails == 0); // at most 4 blocks of < 1 MB in a 16 MB pool
    CHECK(pool.allocatedBytes() == 0);

    std::cout << "OK\n";
}

// ─── main ──────────────────────────────────────────────────────────────────────

int main() {
    std::cout << "=== Phase 3 Loopback Optimization Tests ===\n\n";

    test_frame_header_new_flags();
    test_cancel_slot();
    test_ring_closed_flag();
    test_ring_view_size_is_bounded();
    test_pool_retain();
    test_pool_rejects_foreign_offsets();
    test_pool_layout();
    test_pool_alloc_release();
    test_pool_refcount();
    test_pool_full();
    test_pool_concurrent_release();
    test_pool_split();
    test_huge_pages_fallback();
    test_pool_descriptor_ring_roundtrip();
    test_pool_coalesces();
    test_pool_release_races_allocate();

    std::cout << "\n=== Results: " << tests_passed << " passed, "
              << tests_failed << " failed ===\n";
    return tests_failed == 0 ? 0 : 1;
}
