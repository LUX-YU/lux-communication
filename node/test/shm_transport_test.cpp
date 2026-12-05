/// SHM Transport unit tests — Phase 2.
///
/// Tests:
///   1. FrameHeader layout & helpers
///   2. ShmRingBuffer layout & helpers
///   3. ShmRingWriter / ShmRingReader — basic write/read
///   4. Ring-full behaviour
///   5. SPSC concurrent write + read (two threads)
///   6. Reading what is there, and nothing when nothing is
///   7. The codec of a trivially copyable POD
///   8. Which types have an encoding of their own
///   9. ShmRingWriter / ShmRingReader — FrameHeader round-trip

#include "test_support.hpp"
#include "transport_helpers.hpp"
#include <lux/communication/transport/FrameHeader.hpp>
#include <lux/communication/transport/ShmRingBuffer.hpp>
#include <lux/communication/transport/ShmRingWriter.hpp>
#include <lux/communication/transport/ShmRingReader.hpp>
#include <lux/communication/transport/ShmDataPool.hpp>
#include <lux/communication/transport/ShmWake.hpp>
#include <lux/communication/transport/IoReactor.hpp>
#include <lux/communication/transport/ShmNames.hpp>
#include <lux/communication/transport/ShmReclaim.hpp>
#include <lux/communication/discovery/ShmRegistry.hpp>
#include <lux/communication/platform/Process.hpp>
#include <lux/communication/platform/SharedMemory.hpp>
#include <lux/communication/detail/Codecs.hpp>

#include <cassert>
#include <cstring>
#include <iostream>
#include <memory>
#include <thread>
#include <vector>
#include <chrono>
#include <atomic>
#include <string>
#if defined(__linux__) && !defined(__ANDROID__)
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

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

// ─── Test 1: FrameHeader layout ────────────────────────────────────────────────

void test_frame_header_layout() {
    std::cout << "[1] FrameHeader layout ... ";

    CHECK(sizeof(transport::FrameHeader) == 48);

    transport::FrameHeader h;
    CHECK(h.magic   == transport::kFrameMagic);
    CHECK(h.version == transport::kFrameVersion);
    CHECK(h.flags   == 0);
    CHECK(h.encoding == 0);
    CHECK(transport::isValidFrame(h));

    // The payload's encoding has a field of its own: format and fingerprint.
    h.encoding = codec::EncodingId(codec::Format::Custom, 0x1234).value();
    CHECK(codec::EncodingId::fromValue(h.encoding).format() == codec::Format::Custom);
    CHECK(codec::EncodingId::fromValue(h.encoding).fingerprint() == 0x1234);
    CHECK(transport::isValidFrame(h));

    // A frame of another version of the header is not read.
    h.version = static_cast<uint16_t>(transport::kFrameVersion - 1);
    CHECK(!transport::isValidFrame(h));

    std::cout << "OK\n";
}

// ─── Test 2: RingBuffer layout ─────────────────────────────────────────────────

void test_ring_buffer_layout() {
    std::cout << "[2] ShmRingBuffer layout ... ";

    CHECK(sizeof(transport::RingHeader) == 192);
    CHECK(alignof(transport::RingHeader) == 64);
    CHECK(sizeof(transport::RingWriterLine) == 64);
    CHECK(sizeof(transport::RingReaderLine) == 64);
    CHECK(sizeof(transport::RingWakeLine) == 64);
    CHECK(sizeof(transport::SlotHeader) == 16);

    // Slot address calculation.
    CHECK(transport::ringTotalSize(16, 4096) == 192 + 16 * 4096);
    CHECK(transport::maxSlotPayload(4096) == 4096 - 16);
    CHECK(transport::isPowerOf2(1));
    CHECK(transport::isPowerOf2(16));
    CHECK(!transport::isPowerOf2(0));
    CHECK(!transport::isPowerOf2(15));

    std::cout << "OK\n";
}

// ─── Test 3: ShmRingWriter / ShmRingReader basic ───────────────────────────────

void test_ring_write_read_basic() {
    std::cout << "[3] ShmRingWriter/Reader basic ... ";

    const std::string name = "lux_test_ring_basic";
    constexpr uint32_t SLOTS = 4;
    constexpr uint32_t SLOT_SIZE = 4096;

    {
        auto writer = expectOk(transport::ShmRingWriter::create(name, SLOTS, SLOT_SIZE));
        CHECK(!ringFull(writer));
        CHECK(writer.maxPayloadSize() == SLOT_SIZE - sizeof(transport::SlotHeader));

        // Write a simple message.
        struct Msg { int32_t a; float b; };
        Msg m{42, 3.14f};
        bool ok = ringWrite(writer, &m, sizeof(m));
        CHECK(ok);

        // Reader
        auto reader = expectOk(transport::ShmRingReader::open(name));

        auto view = reader.acquireReadView();
        CHECK(view.data() != nullptr);
        CHECK(view.size() == sizeof(m));
        Msg out{};
        std::memcpy(&out, view.data(), sizeof(out));
        CHECK(out.a == 42);
        CHECK(out.b == 3.14f);
        view.release();

        CHECK(!reader.acquireReadView());
    }

    std::cout << "OK\n";
}

// ─── Test 3b: ReadView is an RAII handle ───────────────────────────────────────

void test_read_view_raii() {
    std::cout << "[3b] ReadView RAII release ... ";

    const std::string name = "lux_test_ring_raii";
    auto writer = expectOk(transport::ShmRingWriter::create(name, 4, 256));
    for (int32_t i = 0; i < 4; ++i)
        CHECK(ringWrite(writer, &i, sizeof(i)));

    auto reader = expectOk(transport::ShmRingReader::open(name));
    auto valueOf = [](const transport::ShmRingReader::ReadView &v) {
        int32_t out = -1;
        std::memcpy(&out, v.data(), sizeof(out));
        return out;
    };

    // Scope exit releases the slot: each iteration sees the next message.
    for (int32_t i = 0; i < 2; ++i) {
        auto view = reader.acquireReadView();
        CHECK(static_cast<bool>(view));
        CHECK(view.size() == sizeof(int32_t));
        CHECK(valueOf(view) == i);
    }

    {
        // Moving transfers ownership without releasing: the slot is still
        // held (so the ring still reports it unread) and the source is empty.
        auto view = reader.acquireReadView();
        CHECK(valueOf(view) == 2);
        auto moved = std::move(view);
        CHECK(!view);
        CHECK(valueOf(moved) == 2);

        // Destroying the moved-from view must not release the slot.
        view = {};
        CHECK(valueOf(moved) == 2);

        // Explicit release() empties the view and frees the slot; calling it
        // again is harmless.
        moved.release();
        CHECK(!moved);
        CHECK(moved.data() == nullptr);
        CHECK(moved.size() == 0);
        moved.release();

        // Move-assigning over a held view releases the one it replaces.
        auto held = reader.acquireReadView();
        CHECK(valueOf(held) == 3);
        held = {};
        CHECK(!reader.acquireReadView());
    }

    // Everything was released exactly once: ring is drained and reusable.
    CHECK(!reader.acquireReadView());
    int32_t again = 99;
    CHECK(ringWrite(writer, &again, sizeof(again)));
    CHECK(valueOf(reader.acquireReadView()) == 99);
    CHECK(!reader.acquireReadView());

    std::cout << "OK\n";
}
// ─── Test 3c: factories report failures instead of throwing ───────────────────

void test_factory_errors() {
    std::cout << "[3c] Factory error results ... ";

    using lux::communication::ShmError;

    // Opening something that does not exist is an ordinary result, not an
    // exception: a subscriber routinely looks before its publisher is ready.
    {
        auto reader = transport::ShmRingReader::open("lux_test_ring_does_not_exist");
        CHECK(!reader);
        CHECK(!reader && reader.error() == ShmError::NotFound);

        auto pool = transport::ShmDataPool::open("lux_test_pool_does_not_exist");
        CHECK(!pool);
        CHECK(!pool && pool.error() == ShmError::NotFound);
    }

    // Unusable geometry is rejected up front.
    {
        auto odd_slots = transport::ShmRingWriter::create("lux_test_ring_bad_a", 3, 256);
        CHECK(!odd_slots && odd_slots.error() == ShmError::InvalidArgument);

        auto tiny_slot = transport::ShmRingWriter::create(
            "lux_test_ring_bad_b", 4, static_cast<uint32_t>(sizeof(transport::SlotHeader)));
        CHECK(!tiny_slot && tiny_slot.error() == ShmError::InvalidArgument);

        auto tiny_pool = transport::ShmDataPool::create("lux_test_pool_bad", 8, 4096);
        CHECK(!tiny_pool && tiny_pool.error() == ShmError::InvalidArgument);

        // A rejected create leaves nothing behind for a reader to find.
        auto leftover = transport::ShmRingReader::open("lux_test_ring_bad_a");
        CHECK(!leftover && leftover.error() == ShmError::NotFound);
    }

    // A segment that exists but is not a ring is reported as such.
    {
        auto pool = transport::ShmDataPool::create("lux_test_not_a_ring", 64 * 1024, 256);
        CHECK(static_cast<bool>(pool));
        auto reader = transport::ShmRingReader::open("lux_test_not_a_ring");
        CHECK(!reader && reader.error() == ShmError::InvalidHeader);

        // …while the right opener finds it, and both views share the memory.
        auto opened = transport::ShmDataPool::open("lux_test_not_a_ring");
        CHECK(static_cast<bool>(opened));
        if (pool && opened)
            CHECK(opened->capacity() == pool->capacity());
    }

    // Once the creator is gone, so is the object.
    {
        auto pool = transport::ShmDataPool::open("lux_test_not_a_ring");
        CHECK(!pool && pool.error() == ShmError::NotFound);
    }

    std::cout << "OK\n";
}

// ─── Test 4: Ring full ─────────────────────────────────────────────────────────

void test_ring_full() {
    std::cout << "[4] Ring full ... ";

    const std::string name = "lux_test_ring_full";
    constexpr uint32_t SLOTS = 4;
    constexpr uint32_t SLOT_SIZE = 256;

    {
        auto writer = expectOk(transport::ShmRingWriter::create(name, SLOTS, SLOT_SIZE));
        uint8_t buf[16] = {};

        // Fill all 4 slots.
        for (int i = 0; i < 4; ++i) {
            bool ok = ringWrite(writer, buf, sizeof(buf));
            CHECK(ok);
        }
        CHECK(ringFull(writer));

        // 5th write should fail.
        bool ok = ringWrite(writer, buf, sizeof(buf));
        CHECK(!ok);

        // Read one → should free a slot.
        auto reader = expectOk(transport::ShmRingReader::open(name));
        auto view = reader.acquireReadView();
        CHECK(view.data() != nullptr);
        view.release();

        CHECK(!ringFull(writer));
        ok = ringWrite(writer, buf, sizeof(buf));
        CHECK(ok);
    }

    std::cout << "OK\n";
}

// ─── Test 5: SPSC concurrent ──────────────────────────────────────────────────

void test_ring_concurrent() {
    std::cout << "[5] SPSC concurrent ... ";

    const std::string name = "lux_test_ring_conc";
    constexpr uint32_t SLOTS = 16;
    constexpr uint32_t SLOT_SIZE = 256;
    constexpr int NUM_MSGS = 10000;

    {
        auto writer = expectOk(transport::ShmRingWriter::create(name, SLOTS, SLOT_SIZE));
        std::atomic<bool> reader_done{false};
        std::vector<int> received;
        received.reserve(NUM_MSGS);

        // Reader thread.
        std::thread reader_thread([&] {
            auto reader = expectOk(transport::ShmRingReader::open(name));
            // Sleeps the way a subscriber's IO thread does: in a reactor
            // that watches a wake channel of its own, which the writer wakes
            // after each write.
            transport::ShmWakeReceiver wake(/*shared=*/true);
            transport::IoReactor reactor;
            reactor.addSource(wake.source(), [&] { wake.drain(); });
            reader.advertiseWake(wake.name());
            int count = 0;
            while (count < NUM_MSGS) {
                auto view = reader.acquireReadView();
                if (!view.data()) {
                    // Look again once the writer can see we are about to
                    // sleep: what it wrote before that woke nobody.
                    wake.prepare();
                    view = reader.acquireReadView();
                    if (!view.data())
                        reactor.pollOnce(std::chrono::milliseconds{100});
                    wake.cancel();
                    if (!view.data())
                        continue;
                }
                int val = 0;
                std::memcpy(&val, view.data(), sizeof(val));
                received.push_back(val);
                view.release();
                ++count;
            }
            reader_done = true;
        });

        // Writer thread (main).
        for (int i = 0; i < NUM_MSGS; ++i) {
            while (!ringWrite(writer, &i, sizeof(i))) {
                // Ring full — spin.
                std::this_thread::yield();
            }
        }

        reader_thread.join();

        CHECK(static_cast<int>(received.size()) == NUM_MSGS);
        for (int i = 0; i < NUM_MSGS; ++i) {
            CHECK(received[i] == i);
        }
    }

    std::cout << "OK\n";
}

// ─── Test 6: reading what is there ────────────────────────────────────────────────────────────────────────────────────────────

void test_shm_notify() {
    std::cout << "[6] reading what is there, nothing when nothing is ... ";

    const std::string name = "lux_test_ring_notify";
    auto writer = expectOk(transport::ShmRingWriter::create(name, 4, 256));

    // Write something so the reader has data after wake.
    int val = 99;
    ringWrite(writer, &val, sizeof(val));

    auto reader = expectOk(transport::ShmRingReader::open(name));

    // Never waits: there is data, so there is a view.
    auto view = reader.acquireReadView();
    CHECK(view.data() != nullptr);
    int out = 0;
    std::memcpy(&out, view.data(), sizeof(out));
    CHECK(out == 99);
    view.release();
    CHECK(!reader.acquireReadView()); // and then none

    std::cout << "OK\n";
}

// ─── Test 7: the codec of a trivially copyable type ───────────────────────────

void test_serializer_pod() {
    std::cout << "[7] Codec of a POD ... ";

    struct Vec3 { float x, y, z; };

    const auto codecs = detail::ownCodecs<Vec3>();
    CHECK(codecs.size() == 1);
    const codec::Codec& c = codecs[0];
    CHECK(c.id.format() == codec::Format::Native);
    CHECK(c.in_place);

    Vec3 v{1.0f, 2.0f, 3.0f};
    CHECK(c.measure(&v) == sizeof(Vec3));

    uint8_t buf[64];
    CHECK(c.write(&v, buf, sizeof(Vec3)));

    Vec3 out{};
    CHECK(c.read(&out, buf, sizeof(Vec3)));
    CHECK(out.x == 1.0f);
    CHECK(out.y == 2.0f);
    CHECK(out.z == 3.0f);

    // Any other size is not this message.
    CHECK(!c.write(&v, buf, 2));
    CHECK(!c.read(&out, buf, 2));
    CHECK(!c.read(&out, buf, sizeof(Vec3) + 1));

    std::cout << "OK\n";
}

// ─── Test 8: which types have an encoding of their own ────────────────────────

void test_serializer_concept() {
    std::cout << "[8] Own encodings ... ";

    struct Pod { int x; double y; };
    struct Pod2 { int x; double y; double z; };
    CHECK(TriviallyCopyableMessage<Pod>);
    CHECK(detail::ownCodecs<Pod>().size() == 1);

    // The fingerprint of a plain struct follows its size: another layout is
    // another encoding, and the two do not connect.
    CHECK(detail::ownCodecs<Pod>()[0].id == detail::ownCodecs<Pod>()[0].id);
    CHECK(detail::ownCodecs<Pod>()[0].id != detail::ownCodecs<Pod2>()[0].id);

    CHECK(TriviallyCopyableMessage<int>);
    CHECK(!TriviallyCopyableMessage<std::string>);
    // Nothing brings a std::string across by itself.
    CHECK(detail::ownCodecs<std::string>().empty());

    std::cout << "OK\n";
}

// ─── Test 9: Full round-trip with FrameHeader ─────────────────────────────────

void test_frame_round_trip() {
    std::cout << "[9] FrameHeader round-trip ... ";

    const std::string name = "lux_test_ring_frame";
    constexpr uint32_t SLOTS = 4;
    constexpr uint32_t SLOT_SIZE = 4096;

    struct Pose { float x, y, z, qw, qx, qy, qz; };
    const codec::Codec ser = detail::ownCodecs<Pose>()[0];

    Pose original{1.0f, 2.0f, 3.0f, 1.0f, 0.0f, 0.0f, 0.0f};

    {
        auto writer = expectOk(transport::ShmRingWriter::create(name, SLOTS, SLOT_SIZE));

        // Simulate what Publisher::publish() does.
        transport::FrameHeader hdr;
        hdr.topic_hash   = 0xDEADBEEF;
        hdr.publisher      = 42;
        hdr.payload_size = static_cast<uint32_t>(ser.measure(&original));
        hdr.encoding = ser.id.value();

        void* slot = writer.acquireSlot();
        CHECK(slot != nullptr);
        std::memcpy(slot, &hdr, sizeof(hdr));
        char* payload = static_cast<char*>(slot) + sizeof(hdr);
        CHECK(ser.write(&original, payload, hdr.payload_size));
        writer.commitSlot(static_cast<uint32_t>(sizeof(hdr) + hdr.payload_size));

        // Read it back.
        auto reader = expectOk(transport::ShmRingReader::open(name));
        auto view = reader.acquireReadView();
        CHECK(view.data() != nullptr);
        CHECK(view.size() >= sizeof(transport::FrameHeader));

        auto* rhdr = static_cast<const transport::FrameHeader*>(view.data());
        CHECK(transport::isValidFrame(*rhdr));
        CHECK(rhdr->topic_hash == 0xDEADBEEF);
        CHECK(rhdr->publisher == 42);
        CHECK(rhdr->encoding == ser.id.value());

        const char* rpayload = static_cast<const char*>(view.data()) + sizeof(transport::FrameHeader);
        Pose out{};
        CHECK(ser.read(&out, rpayload, rhdr->payload_size));
        CHECK(out.x == 1.0f);
        CHECK(out.y == 2.0f);
        CHECK(out.z == 3.0f);
        CHECK(out.qw == 1.0f);

        view.release();
    }

    std::cout << "OK\n";
}

// ─── Test 3d: what is left in a ring is given back by one side only ───────────

void test_ring_left_behind() {
    std::cout << "[3d] A reader that comes back, a writer that takes back ... ";

    const std::string name = "lux_test_ring_left";
    auto count = [](const transport::ShmRingWriter& w) {
        int n = 0;
        w.forEachUnread([&](const void*, uint32_t) { ++n; });
        return n;
    };

    // The reader comes back before the writer lets go: what is in the ring
    // is the reader's to read (and to give back what it refers to).
    {
        auto writer = expectOk(transport::ShmRingWriter::create(name, 4, 256));
        auto reader = expectOk(transport::ShmRingReader::open(name));
        CHECK(reader.markPresent());  // nobody has left
        CHECK(!writer.takeBack());    // a reader reads: nothing to take back
        for (int32_t i = 0; i < 3; ++i)
            CHECK(ringWrite(writer, &i, sizeof(i)));
        reader.markGone();

        auto again = expectOk(transport::ShmRingReader::open(name));
        CHECK(again.markPresent());
        CHECK(!writer.takeBack());    // too late: the reader has it again
        int32_t got = -1;
        CHECK(ringRead(again, &got, sizeof(got)) == sizeof(got) && got == 0);
    }

    // The writer lets go first: what is left is its own, for good, and a
    // reader that comes back finds the ring over.
    {
        auto writer = expectOk(transport::ShmRingWriter::create(name, 4, 256));
        auto reader = expectOk(transport::ShmRingReader::open(name));
        for (int32_t i = 0; i < 3; ++i)
            CHECK(ringWrite(writer, &i, sizeof(i)));
        int32_t got = -1;
        CHECK(ringRead(reader, &got, sizeof(got)) == sizeof(got));
        reader.markGone();

        CHECK(writer.takeBack());
        CHECK(writer.takeBack());     // it stays so
        CHECK(count(writer) == 2);    // what the reader never took

        auto again = expectOk(transport::ShmRingReader::open(name));
        CHECK(!again.markPresent());
        CHECK(!reader.markPresent()); // nor the one that left
    }

    // Both at once, many times over: exactly one of them wins each time.
    {
        int both = 0, neither = 0;
        for (int round = 0; round < 2000; ++round) {
            auto writer = expectOk(transport::ShmRingWriter::create(name, 4, 256));
            auto reader = expectOk(transport::ShmRingReader::open(name));
            reader.markGone();
            auto again = expectOk(transport::ShmRingReader::open(name));

            std::atomic<int> go{0};
            bool back = false, taken = false;
            std::thread comer([&] {
                while (go.load(std::memory_order_acquire) == 0) {}
                back = again.markPresent();
            });
            go.store(1, std::memory_order_release);
            taken = writer.takeBack();
            comer.join();
            both += back && taken;
            neither += !back && !taken;
        }
        CHECK(both == 0);
        CHECK(neither == 0);
    }

    std::cout << "OK\n";
}

// ─── What a crashed process leaves behind ──────────────────────────────────────

void test_reclaim_orphans() {
    std::cout << "[12] Segments of a dead process are reclaimed ... ";
    namespace platform = lux::communication::platform;

    // Who made what, read back from the names: the process, when it
    // started, and the PID namespace it is in.
    const platform::ProcessId maker{4321, 0x1122334455667788ull};
    const uint64_t            here = platform::pidNamespace();
    const transport::ShmOwner made{maker, here};
    CHECK(transport::shmOwner(transport::shmRingName(3, 0xABCDEF, maker, 7, 8765, 9, 0x1234)) == made);
    CHECK(transport::shmOwner(transport::shmPoolName(3, 0xABCDEF, maker, 7)) == made);
    CHECK(transport::shmOwner(transport::shmWakeName(maker, 2)) == made);
    CHECK(transport::shmOwner(transport::shmWakeSocketName(transport::shmWakeName(maker, 2))) == made);
    CHECK(transport::shmOwner(transport::shmWakeName(maker, 2, 0xF00DF00Dull)) == (transport::ShmOwner{maker, 0xF00DF00Dull}));
    CHECK(transport::shmWakeName(maker, 2) != transport::shmWakeName({maker.pid, maker.start + 1}, 2));
    // A ring writer opens only what is a wake channel's name — on Linux a path is made of it.
    CHECK(transport::isShmWakeName(transport::shmWakeName(maker, 2)));
    CHECK(!transport::isShmWakeName("lux_wake_1_2_o3.4/../../etc/passwd"));
    CHECK(!transport::isShmWakeName("../lux_wake_1_2_o3.4"));
    CHECK(!transport::isShmWakeName("lux_wake_1_2")); // nobody's
    CHECK(!transport::isShmWakeName(transport::shmWakeSocketName(transport::shmWakeName({1, 5}, 2))));
    CHECK(!transport::shmOwner(discovery::ShmRegistry::segmentName(0)).has_value()); // belongs to no single process
    CHECK(!transport::shmOwner("lux_wake_12_3_o4.5_extra").has_value());
    CHECK(!transport::shmOwner("something_else").has_value());
    // A reader tells its writer the name of its wake channel in the ring's
    // header: it has to fit there, also for the largest numbers there are
    // (a Linux process: 22 bits of ID, a namespace's 32-bit inode; a Windows
    // one: its start is a 64-bit time, and it has no namespace).
    CHECK(transport::shmWakeName(platform::currentProcess(), 0).size() < sizeof(transport::RingWakeLine::name));
    CHECK(transport::shmWakeName({4194304u, 0xFFFFFFFFFFull}, 99999, 0xFFFFFFFFull).size() < sizeof(transport::RingWakeLine::name));
    CHECK(transport::shmWakeName({0xFFFFFFFFu, ~0ull}, 99999, 0).size() < sizeof(transport::RingWakeLine::name));

    uint32_t dead_pid = 0x7FFFFF00u; // far above what either OS hands out; checked anyway
    while (platform::processAlive(dead_pid))
        dead_pid -= 4;
    const platform::ProcessId dead{dead_pid, 12345};

    auto exists = [](const std::string& logical) {
        std::unique_ptr<platform::SharedMemorySegment> seg(
            platform::SharedMemorySegment::open(logical, 4096, /*create=*/false));
        return seg != nullptr;
    };

    // A wake page as a process with that PID would have left it: made, and
    // never removed.  (Where the system frees objects with their last handle
    // there is nothing left over to begin with, and the checks hold trivially.)
    const std::string orphan = transport::shmWakeName(dead, 0);
    (void)platform::SharedMemorySegment::open(orphan, 4096, /*create=*/true);

    // One of ours, in use.
    const platform::ProcessId self = platform::currentProcess();
    const std::string in_use = transport::shmWakeName(self, 99999);
    std::unique_ptr<platform::SharedMemorySegment> ours(
        platform::SharedMemorySegment::open(in_use, 4096, /*create=*/true));
    CHECK(ours != nullptr);

    // One of a process that had our ID before us: the same number, started
    // at another time.  Its maker is gone though the ID is in use.
    const std::string predecessor = transport::shmWakeName({self.pid, self.start + 1}, 99998);
    (void)platform::SharedMemorySegment::open(predecessor, 4096, /*create=*/true);

    // And one made in another PID namespace (a container sharing /dev/shm)
    // by a process that, seen from here, does not exist: not ours to judge.
    const std::string foreign = transport::shmWakeName(dead, 0, here + 1);
    std::unique_ptr<platform::SharedMemorySegment> theirs(
        platform::SharedMemorySegment::open(foreign, 4096, /*create=*/true));
    CHECK(theirs != nullptr);

#if defined(__linux__) && !defined(__ANDROID__)
    // The socket a wake page comes with, left behind the same way: bound,
    // and never removed.
    const std::string orphan_socket = "/dev/shm/" + transport::shmWakeSocketName(orphan);
    {
        const int s = ::socket(AF_UNIX, SOCK_DGRAM, 0);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::memcpy(addr.sun_path, orphan_socket.c_str(), orphan_socket.size() + 1);
        CHECK(::bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);
        ::close(s);
    }
#endif

    transport::reclaimOrphanedSegments();
    CHECK(!exists(orphan));
    CHECK(exists(in_use));
    CHECK(exists(foreign));
    // (Where a process's start cannot be read there is only the ID to go by.)
    if (self.start != 0)
        CHECK(!exists(predecessor));
    else
        platform::SharedMemorySegment::remove(predecessor);
    theirs->unlink();
#if defined(__linux__) && !defined(__ANDROID__)
    CHECK(::access(orphan_socket.c_str(), F_OK) != 0); // reclaimed with its page
#endif

    ours->unlink();
    std::cout << "OK\n";
}

// ─── A segment whose size only its own header says ────────────────────────────

void test_open_whole_segment() {
    std::cout << "[13] A segment is opened whole, and its header is not taken on trust ... ";
    namespace platform = lux::communication::platform;
    using lux::communication::ShmError;
    const std::string tag = std::to_string(platform::currentPid());

    // openExisting() maps all of a segment without being told how large it is.
    {
        const std::string name = "lux_test_whole_" + tag;
        CHECK(platform::SharedMemorySegment::openExisting(name) == nullptr); // none of that name

        constexpr size_t kSize = 3 * 4096 + 512;
        std::unique_ptr<platform::SharedMemorySegment> made(
            platform::SharedMemorySegment::open(name, kSize, /*create=*/true));
        CHECK(made != nullptr);
        if (made) {
            static_cast<char*>(made->data())[kSize - 1] = 0x5A;

            std::unique_ptr<platform::SharedMemorySegment> seen(platform::SharedMemorySegment::openExisting(name));
            CHECK(seen != nullptr);
            CHECK(seen && seen->size() >= kSize);
            CHECK(seen && !seen->wasCreated());
            CHECK(seen && static_cast<const char*>(seen->data())[kSize - 1] == 0x5A);

            // Mapped, it stays, though its creator has removed it...
            made->unlink();
            made.reset();
            CHECK(seen && static_cast<const char*>(seen->data())[kSize - 1] == 0x5A);
            // ...and is gone for good with its last user.
            seen.reset();
            CHECK(platform::SharedMemorySegment::openExisting(name) == nullptr);
        }
    }

    // A ring whose header describes more slots than its segment holds: the
    // header is another process's word, the mapping is what there is.
    {
        const std::string logical = "lux_test_ring_short_" + tag;
        std::unique_ptr<platform::SharedMemorySegment> seg(platform::SharedMemorySegment::open(
            logical, sizeof(transport::RingHeader) + 4096, /*create=*/true));
        CHECK(seg != nullptr);
        if (seg) {
            auto* hdr = static_cast<transport::RingHeader*>(seg->data());
            hdr->writer.slot_count = 1024;
            hdr->writer.slot_size  = 1024 * 1024;
            hdr->writer.version    = transport::kRingVersion;
            hdr->writer.magic.store(transport::kRingMagic);

            auto reader = transport::ShmRingReader::open(logical);
            CHECK(!reader && reader.error() == ShmError::SizeMismatch);
            seg->unlink();
        }
    }

    // The same for a pool.
    {
        const std::string logical = "lux_test_pool_short_" + tag;
        std::unique_ptr<platform::SharedMemorySegment> seg(platform::SharedMemorySegment::open(
            logical, sizeof(transport::PoolHeader) + 4096, /*create=*/true));
        CHECK(seg != nullptr);
        if (seg) {
            auto* hdr = static_cast<transport::PoolHeader*>(seg->data());
            hdr->capacity       = uint64_t{1} << 40;
            hdr->min_block_size = 256;
            hdr->version        = transport::kPoolVersion;
            hdr->magic          = transport::kPoolMagic;

            auto pool = transport::ShmDataPool::open(logical);
            CHECK(!pool && pool.error() == ShmError::SizeMismatch);
            seg->unlink();
        }
    }

    std::cout << "OK\n";
}

// ─── A ring or pool that goes away while it is being opened ───────────────────

void test_open_while_torn_down() {
    std::cout << "[14] Opening a ring or pool that is being torn down ... " << std::flush;
    namespace platform = lux::communication::platform;
    using lux::communication::ShmError;
    using namespace std::chrono_literals;

    // A publisher that lets go of a ring marks it closed and then removes it;
    // a subscriber that sees the mark looks for the ring that replaces it —
    // at that very moment.  Whatever it finds is one of: a ring, nothing, or
    // one that is still being set up.  It is never a failure to report: the
    // ring was removed in the middle of being opened is "nothing".
    const std::string tag       = std::to_string(platform::currentPid());
    const std::string ring_name = "lux_test_ring_churn_" + tag;
    const std::string pool_name = "lux_test_pool_churn_" + tag;

    std::atomic<bool> stop{false};
    std::atomic<int>  made{0};
    std::thread maker([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            auto ring = transport::ShmRingWriter::create(ring_name, 4, 4096);
            auto pool = transport::ShmDataPool::create(pool_name, 64 * 1024, 256);
            if (ring && pool)
                made.fetch_add(1, std::memory_order_relaxed);
        } // both are removed here, every time round
    });

    int opened = 0, absent = 0;
    std::vector<ShmError> failures;
    auto note = [&](bool ok, ShmError error) {
        if (ok)
            ++opened;
        else if (error == ShmError::NotFound || error == ShmError::InvalidHeader)
            ++absent;
        else
            failures.push_back(error);
    };

    const auto until = std::chrono::steady_clock::now() + 400ms;
    while (std::chrono::steady_clock::now() < until) {
        {
            auto ring = transport::ShmRingReader::open(ring_name);
            note(static_cast<bool>(ring), ring ? ShmError::NotFound : ring.error());
        }
        {
            auto pool = transport::ShmDataPool::open(pool_name);
            note(static_cast<bool>(pool), pool ? ShmError::NotFound : pool.error());
        }
    }
    stop = true;
    maker.join();

    CHECK(made.load() > 10);        // the two threads did meet
    CHECK(opened + absent > 10);
    if (!failures.empty())
        std::cerr << "\n  " << failures.size() << " opens failed, the first with: "
                  << lux::communication::toString(failures.front()) << " (" << opened << " opened, "
                  << absent << " absent)\n";
    CHECK(failures.empty());

    std::cout << "OK\n";
}

// ─── A ring made again under its name while the old one is still held ─────────
// A publisher that loses a subscriber and finds it again makes the ring of
// that name again — while its old writer may still be letting go (a send()
// was using it), and the subscriber may still hold the old ring open.  The old
// writer's going must not touch the new ring: on Windows the name finds the
// same object (it lives as long as anyone has it open), and its close() used
// to mark that object closed; elsewhere a new object takes the name, and the
// old close() used to remove the name — the new ring's.

void test_ring_made_again() {
    std::cout << "[15] A ring made again under its name, the old writer going last ... " << std::flush;
    namespace platform = lux::communication::platform;
    const std::string name = "lux_test_ring_again_" + std::to_string(platform::currentPid());

    auto old_writer = transport::ShmRingWriter::create(name, 4, 256);
    CHECK(old_writer.has_value());
    auto old_reader = transport::ShmRingReader::open(name); // the subscriber still holds it
    CHECK(old_reader.has_value());

    auto new_writer = transport::ShmRingWriter::create(name, 4, 256);
    CHECK(new_writer.has_value());
    if (old_writer) {
        transport::ShmRingWriter going = std::move(*old_writer); // the old one lets go last
    }

    auto reader = transport::ShmRingReader::open(name);
    CHECK(reader.has_value());
    if (reader && new_writer) {
        CHECK(!reader->closed());
        const uint32_t value = 0xC0FFEE;
        CHECK(ringWrite(*new_writer, &value, sizeof value));
        uint32_t got = 0;
        CHECK(ringRead(*reader, &got, sizeof got) == sizeof got && got == value);
    }
    // The reader of the old ring is told it is over, whichever object it holds.
    if (old_reader)
        CHECK(old_reader->closed());

    std::cout << "OK\n";
}

// ─── A ring header that does not add up ─────────────────────────────────────────
// The header comes from another process; a geometry that cannot be right (no
// slots, slots too small or misaligned for their atomic state) must be refused
// when the ring is opened, not followed out of bounds later.

void test_ring_bad_geometry() {
    std::cout << "[16] Ring headers with impossible geometry are refused ... " << std::flush;
    namespace platform = lux::communication::platform;
    const std::string name = "lux_test_ring_geometry_" + std::to_string(platform::currentPid());

    struct Case { uint32_t slot_count, slot_size; };
    for (const Case c : {Case{0, 64}, Case{3, 64}, Case{4, 8}, Case{4, 100}, Case{0x80000000u, 64}}) {
        auto seg = platform::SharedMemorySegment::open(name, 4096, /*create=*/true);
        CHECK(seg != nullptr);
        if (!seg)
            continue;
        std::memset(seg->data(), 0, 4096);
        auto* hdr = static_cast<transport::RingHeader*>(seg->data());
        hdr->writer.version = transport::kRingVersion;
        hdr->writer.slot_count = c.slot_count;
        hdr->writer.slot_size = c.slot_size;
        hdr->writer.write_seq.store(1);
        reinterpret_cast<std::atomic<uint32_t>*>(&hdr->writer.magic)->store(transport::kRingMagic);
        auto ring = transport::ShmRingReader::open(name);
        CHECK(!ring.has_value());
        seg->unlink();
        seg.reset();
    }
    std::cout << "OK\n";
}

// ─── A ring larger than the shared memory there is ──────────────────────────────
// On Linux a segment can be made as large as asked (the size is only a number
// until pages are touched); touching more than /dev/shm holds — Docker gives it
// 64 MB — kills the process with SIGBUS, there or later, in the middle of a
// publish.  Creating it must fail instead.

void test_ring_too_large() {
    std::cout << "[17] A ring larger than the shared memory there is ... " << std::flush;
    namespace platform = lux::communication::platform;
    const std::string name = "lux_test_ring_huge_" + std::to_string(platform::currentPid());
    // 2^25 slots of 32 KB: 1 TiB.
    auto ring = transport::ShmRingWriter::create(name, 1u << 25, 32 * 1024);
    CHECK(!ring.has_value());
    if (!ring)
        CHECK(ring.error() == lux::communication::ShmError::NoSpace ||
              ring.error() == lux::communication::ShmError::MapFailed);
    std::cout << "OK\n";
}

// ─── main ──────────────────────────────────────────────────────────────────────

int main() {
    std::cout << "=== SHM Transport Tests (Phase 2) ===\n\n";

    test_frame_header_layout();
    test_ring_buffer_layout();
    test_ring_write_read_basic();
    test_read_view_raii();
    test_factory_errors();
    test_ring_full();
    test_ring_concurrent();
    test_shm_notify();
    test_serializer_pod();
    test_serializer_concept();
    test_frame_round_trip();
    test_ring_left_behind();
    test_reclaim_orphans();
    test_open_whole_segment();
    test_open_while_torn_down();
    test_ring_made_again();
    test_ring_bad_geometry();
    test_ring_too_large();

    std::cout << "\n──────────────────────────────────────\n";
    std::cout << "Passed: " << tests_passed
              << "  Failed: " << tests_failed << "\n";

    return tests_failed > 0 ? 1 : 0;
}
