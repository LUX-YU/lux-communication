/// Phase 4 — Network Transport unit tests.
///
/// Tests:
///   1.  UdpSocket localhost echo (sendTo / recvFrom)
///   2.  UdpSocket scatter-gather sendToV
///   3.  UDP non-blocking: recvFrom returns 0 when no data
///   4.  TcpListener + TcpSocket: connect → send → recv
///   5.  TCP large message (64 KB)
///   6.  TCP multiple clients (3 simultaneous)
///   7.  TCP setNoDelay
///   8.  Fragment small message (no fragmentation)
///   9.  Fragment split + reassemble (10 KB)
///  10.  Fragment out-of-order reassembly
///  11.  Fragment GC timeout
///  12.  Fragment duplicate handling
///  13.  Fragment large (64 KB ≈ 45 fragments)
///  14.  Handshake accepted
///  15.  Handshake type mismatch → rejected
///  16.  TCP recv state machine (partial reads)
///  17.  UdpTransport roundtrip (small message)
///  18.  UdpTransport roundtrip (fragmented large message)
///  19.  TcpTransport roundtrip (Writer → Reader)
///  20.  TcpTransport 1 Writer → 3 Readers
///  21.  IoReactor add / remove fd
///  22.  IoReactor UDP driven
///  23.  IoReactor TCP driven
///  24.  IoReactor wakeup from another thread
///  25.  IoReactor multiple fds
///  27.  NetConstants sanity checks

#include <lux/communication/platform/NetSocket.hpp>
#include <lux/communication/transport/FrameHeader.hpp>
#include <lux/communication/transport/NetConstants.hpp>
#include <lux/communication/transport/FragmentHeader.hpp>
#include <lux/communication/transport/FragmentAssembler.hpp>
#include <lux/communication/transport/UdpTransportWriter.hpp>
#include <lux/communication/transport/UdpTransportReader.hpp>
#include <lux/communication/transport/TcpTransportWriter.hpp>
#include <lux/communication/transport/TcpTransportReader.hpp>
#include <lux/communication/transport/Handshake.hpp>
#include <lux/communication/transport/IoReactor.hpp>

#include "transport_helpers.hpp"

#include <cassert>
#include <cstring>
#include <iostream>
#include <thread>
#include <vector>
#include <chrono>
#include <atomic>
#include <numeric>
#include <algorithm>

using namespace lux::communication;
using namespace test_transport;

// ─── Helpers ────────────────────────────────────────────────────────────────────

static std::atomic<int> tests_passed{0};
static std::atomic<int> tests_failed{0};

#define CHECK(expr) \
    do { \
        if (!(expr)) { \
            std::cerr << "  FAIL: " #expr " (line " << __LINE__ << ")\n"; \
            ++tests_failed; \
        } else { \
            ++tests_passed; \
        } \
    } while (0)

static void sleep_ms(int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

// Everything here stays on this machine: nothing is opened to the outside.
static platform::Ipv4Endpoint loop(uint16_t port) {
    return {platform::Ipv4Address::loopback(), port};
}

// The socket API never waits for the other side; the tests may.
static bool connectWait(platform::TcpSocket& s, platform::Ipv4Endpoint to) {
    using Connecting = platform::TcpSocket::Connecting;
    auto state = s.connectAsync(to);
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{2};
    while (state == Connecting::InProgress && std::chrono::steady_clock::now() < until) {
        sleep_ms(1);
        state = s.connectResult();
    }
    return state == Connecting::Done;
}

static platform::TcpSocket acceptWait(platform::TcpListener& listener) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{2};
    for (;;) {
        auto s = listener.accept();
        if (s.isValid() || std::chrono::steady_clock::now() > until)
            return s;
        sleep_ms(1);
    }
}

static bool sendAll(platform::TcpSocket& s, const void* data, size_t len) {
    auto* p = static_cast<const char*>(data);
    while (len > 0) {
        const int n = s.trySend(p, len);
        if (n < 0 || (n == 0 && !s.waitWritable(std::chrono::seconds{2})))
            return false;
        p += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

static bool recvAll(platform::TcpSocket& s, void* buf, size_t len) {
    auto* p = static_cast<char*>(buf);
    while (len > 0) {
        const int n = s.tryRecv(p, len);
        if (n < 0 || (n == 0 && !s.waitReadable(std::chrono::seconds{2})))
            return false;
        p += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

// ─── Test 1: UdpSocket localhost echo ───────────────────────────────────────────

void test_udp_echo() {
    std::cout << "[1]  UdpSocket localhost echo ... ";

    platform::UdpSocket sender;
    platform::UdpSocket receiver;

    CHECK(receiver.bind(loop(0)));
    uint16_t port = receiver.localPort();
    CHECK(port != 0);

    const char msg[] = "Hello UDP Phase4";
    int sent = sender.sendTo(msg, sizeof(msg), loop(port));
    CHECK(sent == sizeof(msg));

    CHECK(receiver.waitReadable(std::chrono::seconds{1}));

    char buf[256]{};
    platform::Ipv4Endpoint from;
    int got = receiver.recvFrom(buf, sizeof(buf), from);
    CHECK(got == sizeof(msg));
    CHECK(std::strcmp(buf, msg) == 0);
    CHECK(from.addr == platform::Ipv4Address::loopback());
    CHECK(from.port == sender.localPort());

    // A datagram larger than the buffer is dropped whole, not cut.
    CHECK(receiver.setNonBlocking(true));
    sender.sendTo(msg, sizeof(msg), loop(port));
    CHECK(receiver.waitReadable(std::chrono::seconds{1}));
    CHECK(receiver.recvFrom(buf, 4, from) == platform::UdpSocket::kTooLarge);
    CHECK(receiver.recvFrom(buf, sizeof(buf), from) == platform::UdpSocket::kNothing);

    std::cout << "PASS\n";
}

// ─── Test 2: UdpSocket scatter-gather sendToV ──────────────────────────────────

void test_udp_scatter_gather() {
    std::cout << "[2]  UdpSocket scatter-gather sendToV ... ";

    platform::UdpSocket sender;
    platform::UdpSocket receiver;
    CHECK(receiver.bind(loop(0)));
    uint16_t port = receiver.localPort();

    // Two-part message: header-like + payload-like
    uint32_t header = 0xDEADBEEF;
    const char payload[] = "scatter-gather-test";
    platform::IoVec iov[2] = {
        { &header, sizeof(header) },
        { payload, sizeof(payload) }
    };
    int sent = sender.sendToV(iov, 2, loop(port));
    CHECK(sent == static_cast<int>(sizeof(header) + sizeof(payload)));

    CHECK(receiver.waitReadable(std::chrono::seconds{1}));

    uint8_t buf[256]{};
    platform::Ipv4Endpoint from;
    int got = receiver.recvFrom(buf, sizeof(buf), from);
    CHECK(got == static_cast<int>(sizeof(header) + sizeof(payload)));

    uint32_t recv_header;
    std::memcpy(&recv_header, buf, sizeof(recv_header));
    CHECK(recv_header == 0xDEADBEEF);
    CHECK(std::strcmp(reinterpret_cast<const char*>(buf + sizeof(header)), payload) == 0);

    // More pieces than a gathered send takes: refused, not cut short.
    platform::IoVec many[platform::kMaxIoVec + 1];
    for (auto& v : many) v = {&header, sizeof(header)};
    CHECK(sender.sendToV(many, platform::kMaxIoVec + 1, loop(port)) == -1);

    std::cout << "PASS\n";
}

// ─── Test 3: UDP non-blocking ──────────────────────────────────────────────────

void test_udp_nonblocking() {
    std::cout << "[3]  UDP non-blocking recvFrom ... ";

    platform::UdpSocket sock;
    CHECK(sock.bind(loop(0)));
    CHECK(sock.setNonBlocking(true));

    char buf[64];
    platform::Ipv4Endpoint from;
    CHECK(sock.recvFrom(buf, sizeof(buf), from) == platform::UdpSocket::kNothing);
    CHECK(!sock.waitReadable(std::chrono::milliseconds{10}));

    // A port bound without sharing is this socket's alone.
    platform::UdpSocket second;
    CHECK(!second.bind(loop(sock.localPort())));
    // Shared ports are shared.
    platform::UdpSocket shared_a, shared_b;
    CHECK(shared_a.bind(loop(0), /*shared=*/true));
    CHECK(shared_b.bind(loop(shared_a.localPort()), /*shared=*/true));

    std::cout << "PASS\n";
}

// ─── Test 4: TCP connect → send → recv ─────────────────────────────────────────

void test_tcp_basic() {
    std::cout << "[4]  TCP connect → send → recv ... ";

    platform::TcpListener listener;
    CHECK(listener.listen(loop(0)));
    uint16_t port = listener.localPort();
    CHECK(port != 0);
    CHECK(!listener.accept().isValid()); // nobody yet: returns at once

    // A second listener cannot have the port.
    platform::TcpListener second;
    CHECK(!second.listen(loop(port)));

    platform::TcpSocket client;
    CHECK(connectWait(client, loop(port)));
    const char msg[] = "Hello TCP";
    CHECK(sendAll(client, msg, sizeof(msg)));

    auto server_sock = acceptWait(listener);
    CHECK(server_sock.isValid());

    char buf[64]{};
    CHECK(recvAll(server_sock, buf, 10));  // "Hello TCP\0" = 10 bytes
    CHECK(std::strcmp(buf, "Hello TCP") == 0);

    // Nothing more there: 0, not the end.
    CHECK(server_sock.tryRecv(buf, sizeof(buf)) == 0);
    // The other side goes: the end, once its close has arrived.
    client.close();
    CHECK(server_sock.waitReadable(std::chrono::seconds{1}));
    CHECK(server_sock.tryRecv(buf, sizeof(buf)) == -1);

    std::cout << "PASS\n";
}

// ─── Test 5: TCP large message (64 KB) ─────────────────────────────────────────

void test_tcp_large_message() {
    std::cout << "[5]  TCP large message (64 KB) ... ";

    platform::TcpListener listener;
    CHECK(listener.listen(loop(0)));
    uint16_t port = listener.localPort();

    constexpr size_t SIZE = 64 * 1024;
    std::vector<uint8_t> send_data(SIZE);
    std::iota(send_data.begin(), send_data.end(), static_cast<uint8_t>(0));

    std::thread client_thread([&] {
        platform::TcpSocket client;
        CHECK(connectWait(client, loop(port)));
        CHECK(sendAll(client, send_data.data(), send_data.size()));
    });

    auto server_sock = acceptWait(listener);
    CHECK(server_sock.isValid());

    std::vector<uint8_t> recv_data(SIZE);
    CHECK(recvAll(server_sock, recv_data.data(), SIZE));
    CHECK(recv_data == send_data);

    client_thread.join();
    std::cout << "PASS\n";
}

// ─── Test 6: TCP multiple clients ──────────────────────────────────────────────

void test_tcp_multiple_clients() {
    std::cout << "[6]  TCP 3 simultaneous clients ... ";

    platform::TcpListener listener;
    CHECK(listener.listen(loop(0)));
    uint16_t port = listener.localPort();

    constexpr int N = 3;
    std::vector<std::thread> clients;
    for (int i = 0; i < N; ++i) {
        clients.emplace_back([port, i] {
            platform::TcpSocket c;
            connectWait(c, loop(port));
            uint32_t val = static_cast<uint32_t>(i);
            sendAll(c, &val, sizeof(val));
            sleep_ms(200); // until it has been read
        });
    }

    std::vector<uint32_t> received;
    for (int i = 0; i < N; ++i) {
        auto sock = acceptWait(listener);
        CHECK(sock.isValid());
        uint32_t val = 0;
        recvAll(sock, &val, sizeof(val));
        received.push_back(val);
    }
    CHECK(received.size() == N);
    // Check that we got 0, 1, 2 in some order
    std::sort(received.begin(), received.end());
    CHECK(received[0] == 0);
    CHECK(received[1] == 1);
    CHECK(received[2] == 2);

    for (auto& t : clients) t.join();
    std::cout << "PASS\n";
}

// ─── Test 7: TCP setNoDelay ────────────────────────────────────────────────────

void test_tcp_set_nodelay() {
    std::cout << "[7]  TCP setNoDelay ... ";

    platform::TcpListener listener;
    CHECK(listener.listen(loop(0)));
    uint16_t port = listener.localPort();

    platform::TcpSocket c;
    CHECK(connectWait(c, loop(port)));
    CHECK(c.setNoDelay(true));

    auto s = acceptWait(listener);
    CHECK(s.isValid());
    CHECK(s.setNoDelay(true));

    std::cout << "PASS\n";
}

// ─── Test 8: Fragment — small message (no fragmentation) ───────────────────────

void test_fragment_small_noop() {
    std::cout << "[8]  Fragment: small msg no-op ... ";

    // Small data: FrameHeader(48) + 100 bytes payload = 148 < kMaxUdpPayload
    transport::FrameHeader hdr;
    hdr.topic_hash   = 12345;
    hdr.payload_size = 100;

    // Verify it would go as a single datagram
    size_t total = sizeof(transport::FrameHeader) + 100;
    CHECK(total <= transport::kMaxUdpPayload);

    std::cout << "PASS\n";
}

// ─── Test 9: Fragment split + reassemble (10 KB) ──────────────────────────────

void test_fragment_split_reassemble() {
    std::cout << "[9]  Fragment: 10 KB split + reassemble ... ";

    constexpr size_t MSG_SIZE = 10 * 1024;  // 10 KB total (header + payload)
    std::vector<uint8_t> original(MSG_SIZE);
    for (size_t i = 0; i < MSG_SIZE; ++i)
        original[i] = static_cast<uint8_t>(i & 0xFF);

    uint64_t topic_hash = 0xABCD;
    uint32_t group_id   = 42;

    // Simulate fragmentation
    uint16_t total_frags = static_cast<uint16_t>(
        (MSG_SIZE + transport::kMaxFragPayload - 1) / transport::kMaxFragPayload);
    CHECK(total_frags > 1);

    transport::FragmentAssembler assembler;
    std::optional<transport::FragmentAssembler::CompleteMessage> result;

    for (uint16_t i = 0; i < total_frags; ++i) {
        size_t offset   = static_cast<size_t>(i) * transport::kMaxFragPayload;
        size_t frag_len = std::min<size_t>(transport::kMaxFragPayload, MSG_SIZE - offset);

        transport::FragmentHeader fh{};
        fh.frag_magic        = transport::kFragmentMagic;
        fh.group_id          = group_id;
        fh.seq_in_group      = i;
        fh.total_fragments   = total_frags;
        fh.total_msg_size    = static_cast<uint32_t>(MSG_SIZE);
        fh.topic_hash        = topic_hash;

        result = assembler.feed(fh, original.data() + offset, frag_len);
        if (i < total_frags - 1)
            CHECK(!result.has_value());
    }
    CHECK(result.has_value());
    CHECK(result->data.size() == MSG_SIZE);
    CHECK(result->topic_hash == topic_hash);
    CHECK(std::memcmp(result->data.data(), original.data(), MSG_SIZE) == 0);

    auto s = assembler.stats();
    CHECK(s.complete_messages == 1);
    CHECK(s.pending_groups == 0);

    std::cout << "PASS\n";
}

// ─── Test 10: Fragment out-of-order ────────────────────────────────────────────

void test_fragment_out_of_order() {
    std::cout << "[10] Fragment: out-of-order reassembly ... ";

    constexpr size_t MSG_SIZE = 5000;
    std::vector<uint8_t> original(MSG_SIZE);
    for (size_t i = 0; i < MSG_SIZE; ++i) original[i] = static_cast<uint8_t>(i);

    uint16_t total_frags = static_cast<uint16_t>(
        (MSG_SIZE + transport::kMaxFragPayload - 1) / transport::kMaxFragPayload);

    // Build fragments in reverse order
    std::vector<uint16_t> order(total_frags);
    std::iota(order.begin(), order.end(), static_cast<uint16_t>(0));
    std::reverse(order.begin(), order.end());

    transport::FragmentAssembler assembler;
    std::optional<transport::FragmentAssembler::CompleteMessage> result;

    for (uint16_t i : order) {
        size_t offset   = static_cast<size_t>(i) * transport::kMaxFragPayload;
        size_t frag_len = std::min<size_t>(transport::kMaxFragPayload, MSG_SIZE - offset);

        transport::FragmentHeader fh{};
        fh.frag_magic        = transport::kFragmentMagic;
        fh.group_id          = 99;
        fh.seq_in_group      = i;
        fh.total_fragments   = total_frags;
        fh.total_msg_size    = static_cast<uint32_t>(MSG_SIZE);
        fh.topic_hash        = 0x1234;

        auto r = assembler.feed(fh, original.data() + offset, frag_len);
        if (r) result = std::move(r);
    }
    CHECK(result.has_value());
    CHECK(result->data.size() == MSG_SIZE);
    CHECK(std::memcmp(result->data.data(), original.data(), MSG_SIZE) == 0);

    std::cout << "PASS\n";
}

// ─── Test 11: Fragment GC timeout ──────────────────────────────────────────────

void test_fragment_gc_timeout() {
    std::cout << "[11] Fragment: GC timeout ... ";

    transport::FragmentAssembler assembler(std::chrono::milliseconds{50});

    // Feed one fragment of a 3-fragment group
    transport::FragmentHeader fh{};
    fh.frag_magic        = transport::kFragmentMagic;
    fh.group_id          = 1;
    fh.seq_in_group      = 0;
    fh.total_fragments   = 3;
    fh.total_msg_size    = 4000;
    fh.topic_hash        = 0x5678;

    std::vector<uint8_t> dummy(transport::kMaxFragPayload, 0xAA);
    auto r = assembler.feed(fh, dummy.data(), dummy.size());
    CHECK(!r.has_value());

    auto s1 = assembler.stats();
    CHECK(s1.pending_groups == 1);

    // Wait and GC
    sleep_ms(80);
    assembler.gc();

    auto s2 = assembler.stats();
    CHECK(s2.pending_groups == 0);
    CHECK(s2.timed_out_groups == 1);

    std::cout << "PASS\n";
}

// ─── Test 12: Fragment duplicate handling ──────────────────────────────────────

void test_fragment_duplicate() {
    std::cout << "[12] Fragment: duplicate handling ... ";

    transport::FragmentAssembler assembler;

    constexpr size_t MSG_SIZE = 3000;
    std::vector<uint8_t> original(MSG_SIZE, 0x42);

    uint16_t total_frags = static_cast<uint16_t>(
        (MSG_SIZE + transport::kMaxFragPayload - 1) / transport::kMaxFragPayload);

    // Feed all fragments
    for (uint16_t i = 0; i < total_frags - 1; ++i) {
        size_t offset   = static_cast<size_t>(i) * transport::kMaxFragPayload;
        size_t frag_len = std::min<size_t>(transport::kMaxFragPayload, MSG_SIZE - offset);

        transport::FragmentHeader fh{};
        fh.frag_magic        = transport::kFragmentMagic;
        fh.group_id          = 7;
        fh.seq_in_group      = i;
        fh.total_fragments   = total_frags;
        fh.total_msg_size    = static_cast<uint32_t>(MSG_SIZE);
        fh.topic_hash        = 0x11;

        assembler.feed(fh, original.data() + offset, frag_len);
    }

    // Duplicate the first fragment
    {
        transport::FragmentHeader fh{};
        fh.frag_magic        = transport::kFragmentMagic;
        fh.group_id          = 7;
        fh.seq_in_group      = 0;
        fh.total_fragments   = total_frags;
        fh.total_msg_size    = static_cast<uint32_t>(MSG_SIZE);
        fh.topic_hash        = 0x11;

        size_t dup_frag_len = std::min<size_t>(transport::kMaxFragPayload, MSG_SIZE);
        auto r = assembler.feed(fh, original.data(), dup_frag_len);
        CHECK(!r.has_value());  // duplicate — should not complete
    }

    CHECK(assembler.stats().duplicate_fragments == 1);

    // Now send the last fragment to complete
    {
        uint16_t i = total_frags - 1;
        size_t offset   = static_cast<size_t>(i) * transport::kMaxFragPayload;
        size_t frag_len = MSG_SIZE - offset;

        transport::FragmentHeader fh{};
        fh.frag_magic        = transport::kFragmentMagic;
        fh.group_id          = 7;
        fh.seq_in_group      = i;
        fh.total_fragments   = total_frags;
        fh.total_msg_size    = static_cast<uint32_t>(MSG_SIZE);
        fh.topic_hash        = 0x11;

        auto r = assembler.feed(fh, original.data() + offset, frag_len);
        CHECK(r.has_value());
    }

    std::cout << "PASS\n";
}

// ─── Test 13: Fragment large (64 KB) ───────────────────────────────────────────

void test_fragment_large_64kb() {
    std::cout << "[13] Fragment: 64 KB (~45 fragments) ... ";

    constexpr size_t MSG_SIZE = 64 * 1024;
    std::vector<uint8_t> original(MSG_SIZE);
    for (size_t i = 0; i < MSG_SIZE; ++i) original[i] = static_cast<uint8_t>(i);

    uint16_t total_frags = static_cast<uint16_t>(
        (MSG_SIZE + transport::kMaxFragPayload - 1) / transport::kMaxFragPayload);
    CHECK(total_frags >= 40);

    transport::FragmentAssembler assembler;
    std::optional<transport::FragmentAssembler::CompleteMessage> result;

    for (uint16_t i = 0; i < total_frags; ++i) {
        size_t offset   = static_cast<size_t>(i) * transport::kMaxFragPayload;
        size_t frag_len = std::min<size_t>(transport::kMaxFragPayload, MSG_SIZE - offset);

        transport::FragmentHeader fh{};
        fh.frag_magic        = transport::kFragmentMagic;
        fh.group_id          = 200;
        fh.seq_in_group      = i;
        fh.total_fragments   = total_frags;
        fh.total_msg_size    = static_cast<uint32_t>(MSG_SIZE);
        fh.topic_hash        = 0xBEEF;

        auto r = assembler.feed(fh, original.data() + offset, frag_len);
        if (r) result = std::move(r);
    }
    CHECK(result.has_value());
    CHECK(result->data.size() == MSG_SIZE);
    CHECK(std::memcmp(result->data.data(), original.data(), MSG_SIZE) == 0);

    std::cout << "PASS\n";
}

// ─── Fragments that do not add up ──────────────────────────────────────────────

/// A fragment header as UdpTransportWriter would write it for fragment @p seq of
/// a @p total_size message.
static transport::FragmentHeader fragmentOf(uint32_t total_size, uint16_t seq, uint32_t group_id = 1)
{
    transport::FragmentHeader fh{};
    fh.frag_magic      = transport::kFragmentMagic;
    fh.group_id        = group_id;
    fh.seq_in_group    = seq;
    fh.total_fragments = static_cast<uint16_t>(
        (total_size + transport::kMaxFragPayload - 1) / transport::kMaxFragPayload);
    fh.total_msg_size  = total_size;
    fh.topic_hash      = 0x7001;
    return fh;
}

void test_fragment_malformed() {
    std::cout << "[13a] Fragment: headers that do not add up are dropped ... ";

    transport::FragmentAssembler assembler;
    const std::vector<uint8_t> full(transport::kMaxFragPayload, 0xAB);

    // A tiny message announced in a thousand fragments, of which this is the
    // five hundredth: its place would be megabytes beyond the buffer.
    auto beyond = fragmentOf(10, 0);
    beyond.total_fragments = 1000;
    beyond.seq_in_group    = 500;
    CHECK(!assembler.feed(beyond, full.data(), full.size()).has_value());

    // The right counts, with more bytes behind the header than the fragment has.
    CHECK(!assembler.feed(fragmentOf(10, 0), full.data(), full.size()).has_value());

    // A middle fragment that is short.
    CHECK(!assembler.feed(fragmentOf(4000, 0), full.data(), 100).has_value());

    // Sizes no message has.
    CHECK(!assembler.feed(fragmentOf(0, 0), full.data(), 0).has_value());
    auto huge = fragmentOf(transport::kMaxFragmentedMsgSize, 0);
    huge.total_msg_size = transport::kMaxFragmentedMsgSize + 1;
    CHECK(!assembler.feed(huge, full.data(), full.size()).has_value());

    const auto stats = assembler.stats();
    CHECK(stats.malformed_fragments == 5);
    CHECK(stats.pending_groups == 0);   // nothing was set aside for any of them
    CHECK(stats.pending_bytes == 0);

    // And a well-formed one is still taken.
    CHECK(!assembler.feed(fragmentOf(4000, 0), full.data(), full.size()).has_value());
    CHECK(assembler.stats().pending_groups == 1);

    std::cout << "PASS\n";
}

void test_fragment_two_senders() {
    std::cout << "[13b] Fragment: two senders using the same group id ... ";

    // Every sender numbers its messages from the same start, so two
    // publishers of one topic send groups with equal ids.
    constexpr uint32_t kSize = 3 * transport::kMaxFragPayload;
    const std::vector<uint8_t> from_a(kSize, 0xA1), from_b(kSize, 0xB2);

    transport::FragmentAssembler assembler;
    std::optional<transport::FragmentAssembler::CompleteMessage> a, b;
    for (uint16_t i = 0; i < 3; ++i) {
        const size_t offset = static_cast<size_t>(i) * transport::kMaxFragPayload;
        if (auto r = assembler.feed(fragmentOf(kSize, i), from_a.data() + offset, transport::kMaxFragPayload, /*sender=*/1))
            a = std::move(r);
        if (auto r = assembler.feed(fragmentOf(kSize, i), from_b.data() + offset, transport::kMaxFragPayload, /*sender=*/2))
            b = std::move(r);
    }
    CHECK(a.has_value() && a->data == from_a);
    CHECK(b.has_value() && b->data == from_b);
    CHECK(assembler.stats().duplicate_fragments == 0);

    std::cout << "PASS\n";
}

void test_fragment_memory_bound() {
    std::cout << "[13c] Fragment: unfinished messages are bounded ... ";

    // One datagram is enough to make a reader set a whole message's worth
    // aside.  Three of the largest do not fit the bound together.
    transport::FragmentAssembler assembler(std::chrono::seconds{60});
    const std::vector<uint8_t> full(transport::kMaxFragPayload, 0xCD);
    for (uint32_t group = 1; group <= 3; ++group)
        assembler.feed(fragmentOf(transport::kMaxFragmentedMsgSize, 0, group), full.data(), full.size());

    const auto stats = assembler.stats();
    CHECK(stats.pending_bytes <= transport::kMaxPendingFragmentBytes);
    CHECK(stats.pending_groups == 2);
    CHECK(stats.evicted_groups == 1);

    std::cout << "PASS\n";
}

void test_fragment_topics_apart() {
    std::cout << "[13c2] Fragment: a topic that floods loses its own messages ... ";

    // A quiet topic has one message under way — the oldest of all.  Another
    // topic then sends the starts of more large messages than fit: it is
    // that one's that are given up, and the quiet topic's message completes.
    transport::FragmentAssembler assembler(std::chrono::seconds{60});
    constexpr uint32_t kQuietSize = 2 * transport::kMaxFragPayload;
    const std::vector<uint8_t> quiet(kQuietSize, 0x51), full(transport::kMaxFragPayload, 0xCD);

    auto ofQuiet = [&](uint16_t seq) {
        auto fh = fragmentOf(kQuietSize, seq, 7);
        fh.topic_hash = 0x9001;
        return fh;
    };
    CHECK(!assembler.feed(ofQuiet(0), quiet.data(), transport::kMaxFragPayload).has_value());

    for (uint32_t group = 1; group <= 4; ++group)
        assembler.feed(fragmentOf(transport::kMaxFragmentedMsgSize, 0, group), full.data(), full.size());

    auto stats = assembler.stats();
    CHECK(stats.pending_bytes <= transport::kMaxPendingFragmentBytes);
    CHECK(stats.evicted_groups == 3);   // of the four large ones, one fits beside the quiet topic's
    CHECK(stats.pending_groups == 2);

    const auto done = assembler.feed(ofQuiet(1), quiet.data() + transport::kMaxFragPayload, transport::kMaxFragPayload);
    CHECK(done.has_value() && done->data == quiet && done->topic_hash == 0x9001);

    // And among one topic's own, the oldest goes first.
    stats = assembler.stats();
    CHECK(stats.pending_groups == 1 && stats.pending_bytes == transport::kMaxFragmentedMsgSize);

    std::cout << "PASS\n";
}

// ─── A publisher that does not answer ──────────────────────────────────────────

void test_tcp_connect_unanswered() {
    std::cout << "[13d] TcpTransportReader: a listener that never answers ... ";
    using State = transport::TcpTransportReader::State;
    using std::chrono::steady_clock;

    // Listening, but nobody accepts: the connection is made (the system
    // queues it) and the handshake is never answered.  This is what a
    // publisher whose IO thread is stuck looks like.
    platform::TcpListener silent;
    CHECK(silent.listen(loop(0)));

    transport::TcpTransportReader reader(loop(silent.localPort()), 1, 2, 0x1234);

    auto begin = steady_clock::now();
    reader.connectAsync(std::chrono::milliseconds{200});
    CHECK(steady_clock::now() - begin < std::chrono::milliseconds{100}); // started, not waited for
    CHECK(reader.state() == State::Connecting || reader.state() == State::Greeting);

    while (reader.advance() != State::Failed && steady_clock::now() - begin < std::chrono::seconds{5})
        sleep_ms(5);
    CHECK(reader.state() == State::Failed);
    CHECK(steady_clock::now() - begin < std::chrono::seconds{2}); // its own deadline, not the system's
    CHECK(!reader.isConnected());

    // The waiting form gives up after the same time.
    begin = steady_clock::now();
    CHECK(!tcpConnect(reader, std::chrono::milliseconds{200}));
    CHECK(steady_clock::now() - begin < std::chrono::seconds{2});

    // Nobody listening at all.
    const uint16_t free_port = silent.localPort();
    silent.close();
    transport::TcpTransportReader refused(loop(free_port), 1, 2, 0x1234);
    begin = steady_clock::now();
    CHECK(!tcpConnect(refused, std::chrono::milliseconds{500}));
    CHECK(steady_clock::now() - begin < std::chrono::seconds{3});

    std::cout << "PASS\n";
}

void test_tcp_oversized_frame() {
    std::cout << "[13e] TcpTransportReader: a frame larger than any message ... ";

    transport::TcpTransportWriter writer(loop(0), 0x5151, 0x6161);
    CHECK(writer.startListening());
    std::thread accept_thread([&] { tcpAccept(writer, std::chrono::seconds{2}); });
    transport::TcpTransportReader reader(loop(writer.listeningPort()), 0x5151, 0x6161, 0x1234);
    CHECK(tcpConnect(reader));
    accept_thread.join();

    // A header that announces more than kMaxTcpMsgSize, with nothing behind it.
    transport::FrameHeader lie{};
    lie.topic_hash   = 0x5151;
    lie.payload_size = transport::kMaxTcpMsgSize + 1;
    CHECK(writer.send(lie, nullptr, 0) == 1);

    int delivered = 0;
    for (int i = 0; i < 200 && reader.isConnected(); ++i) {
        tcpPoll(reader, [&](const transport::FrameHeader&, const void*, uint32_t) { ++delivered; });
        sleep_ms(5);
    }
    CHECK(!reader.isConnected()); // given up, without setting the announced size aside
    CHECK(delivered == 0);

    std::cout << "PASS\n";
}

// ─── Test 14: Handshake accepted ───────────────────────────────────────────────

void test_handshake_accepted() {
    std::cout << "[14] Handshake accepted ... ";

    uint64_t topic_hash = 0x1111;
    uint64_t type_hash  = 0x2222;

    transport::TcpTransportWriter writer(loop(0), topic_hash, type_hash);
    CHECK(writer.startListening());
    uint16_t port = writer.listeningPort();
    CHECK(port != 0);

    // Accept in background thread
    std::thread accept_thread([&] {
        tcpAccept(writer, std::chrono::seconds{2});
    });

    transport::TcpTransportReader reader(loop(port),
                                          topic_hash, type_hash,
                                          0x1234);
    CHECK(tcpConnect(reader));
    CHECK(reader.isConnected());

    accept_thread.join();
    CHECK(writer.connectionCount() == 1);

    std::cout << "PASS\n";
}

// ─── Test 15: Handshake type mismatch ──────────────────────────────────────────

void test_handshake_type_mismatch() {
    std::cout << "[15] Handshake type mismatch → rejected ... ";

    uint64_t topic_hash = 0x3333;
    uint64_t type_hash  = 0x4444;

    transport::TcpTransportWriter writer(loop(0), topic_hash, type_hash);
    CHECK(writer.startListening());
    uint16_t port = writer.listeningPort();

    std::thread accept_thread([&] {
        tcpAccept(writer, std::chrono::seconds{2});
    });

    // Reader sends a *different* type_hash
    transport::TcpTransportReader reader(loop(port),
                                          topic_hash, 0x9999,  // wrong type
                                          0x1234);
    CHECK(!tcpConnect(reader));
    CHECK(!reader.isConnected());

    accept_thread.join();
    CHECK(writer.connectionCount() == 0);

    std::cout << "PASS\n";
}

// ─── Test 16: TCP recv state machine ───────────────────────────────────────────

void test_tcp_recv_state_machine() {
    std::cout << "[16] TCP recv state machine (partial reads) ... ";

    uint64_t topic_hash = 0xAAAA;
    uint64_t type_hash  = 0xBBBB;

    transport::TcpTransportWriter writer(loop(0), topic_hash, type_hash);
    CHECK(writer.startListening());
    uint16_t port = writer.listeningPort();

    // Connect reader
    std::thread accept_thread([&] {
        tcpAccept(writer, std::chrono::seconds{2});
    });

    transport::TcpTransportReader reader(loop(port),
                                          topic_hash, type_hash,
                                          0x1234);
    CHECK(tcpConnect(reader));
    accept_thread.join();

    // Send a frame via writer
    transport::FrameHeader hdr;
    hdr.topic_hash   = topic_hash;
    hdr.publisher      = 42;
    hdr.payload_size = 128;
    std::vector<uint8_t> payload(128, 0xCC);

    uint32_t sent = writer.send(hdr, payload.data(), 128);
    CHECK(sent == 1);

    // Read it back
    sleep_ms(20);

    bool received_frame = false;
    tcpPoll(reader, [&](const transport::FrameHeader& h, const void* p, uint32_t sz) {
        received_frame = true;
        CHECK(h.publisher == 42);
        CHECK(sz == 128);
        auto* data = static_cast<const uint8_t*>(p);
        for (uint32_t i = 0; i < sz; ++i)
            CHECK(data[i] == 0xCC);
    });
    CHECK(received_frame);

    std::cout << "PASS\n";
}

// ─── Test 17: UdpTransport roundtrip (small message) ──────────────────────────

void test_udp_transport_roundtrip() {
    std::cout << "[17] UdpTransport roundtrip (small) ... ";

    transport::UdpTransportReader reader(loop(0));
    CHECK(reader.isValid());
    uint16_t port = reader.localPort();
    CHECK(port != 0);

    transport::UdpTransportWriter writer(loop(port));

    transport::FrameHeader hdr;
    hdr.topic_hash   = 0x5555;
    hdr.publisher      = 7;
    hdr.payload_size = 64;
    std::vector<uint8_t> payload(64, 0xDD);

    CHECK(writer.send(hdr, payload.data(), 64));

    sleep_ms(20);

    bool got = false;
    reader.pollOnce([&](const transport::FrameHeader& h, const void* p, uint32_t sz) {
        got = true;
        CHECK(h.publisher == 7);
        CHECK(h.topic_hash == 0x5555);
        CHECK(sz == 64);
        auto* d = static_cast<const uint8_t*>(p);
        for (uint32_t i = 0; i < sz; ++i) CHECK(d[i] == 0xDD);
    });
    CHECK(got);

    std::cout << "PASS\n";
}

// ─── Test 18: UdpTransport roundtrip (fragmented large message) ───────────────

void test_udp_transport_fragmented() {
    std::cout << "[18] UdpTransport roundtrip (fragmented 10 KB) ... ";

    transport::UdpTransportReader reader(loop(0));
    uint16_t port = reader.localPort();

    transport::UdpTransportWriter writer(loop(port));

    // Build a 10 KB payload
    constexpr uint32_t PAYLOAD_SIZE = 10 * 1024;
    std::vector<uint8_t> payload(PAYLOAD_SIZE);
    for (uint32_t i = 0; i < PAYLOAD_SIZE; ++i)
        payload[i] = static_cast<uint8_t>(i & 0xFF);

    transport::FrameHeader hdr;
    hdr.topic_hash   = 0x6666;
    hdr.publisher      = 100;
    hdr.payload_size = PAYLOAD_SIZE;

    CHECK(writer.send(hdr, payload.data(), PAYLOAD_SIZE));

    sleep_ms(50);

    // Need to poll multiple times (one per fragment datagram)
    bool got_complete = false;
    for (int attempt = 0; attempt < 100 && !got_complete; ++attempt) {
        reader.pollOnce([&](const transport::FrameHeader& h, const void* p, uint32_t sz) {
            got_complete = true;
            CHECK(h.publisher == 100);
            CHECK(h.topic_hash == 0x6666);
            CHECK(sz == PAYLOAD_SIZE);
            CHECK(std::memcmp(p, payload.data(), PAYLOAD_SIZE) == 0);
        });
    }
    CHECK(got_complete);

    std::cout << "PASS\n";
}

// ─── Test 19: TcpTransport roundtrip ──────────────────────────────────────────

void test_tcp_transport_roundtrip() {
    std::cout << "[19] TcpTransport roundtrip ... ";

    uint64_t topic_hash = 0x7777;
    uint64_t type_hash  = 0x8888;

    transport::TcpTransportWriter writer(loop(0), topic_hash, type_hash);
    CHECK(writer.startListening());
    uint16_t port = writer.listeningPort();

    std::thread accept_t([&] { tcpAccept(writer, std::chrono::seconds{2}); });

    transport::TcpTransportReader reader(loop(port),
                                          topic_hash, type_hash, 0x1234);
    CHECK(tcpConnect(reader));
    accept_t.join();

    // Send 2 KB message
    constexpr uint32_t SZ = 2048;
    transport::FrameHeader hdr;
    hdr.topic_hash   = topic_hash;
    hdr.publisher      = 55;
    hdr.payload_size = SZ;
    std::vector<uint8_t> payload(SZ, 0xEE);

    CHECK(writer.send(hdr, payload.data(), SZ) == 1);

    sleep_ms(20);

    bool got = false;
    tcpPoll(reader, [&](const transport::FrameHeader& h, const void* p, uint32_t sz) {
        got = true;
        CHECK(h.publisher == 55);
        CHECK(sz == SZ);
    });
    CHECK(got);

    std::cout << "PASS\n";
}

// ─── Test 20: TcpTransport 1 Writer → 3 Readers ──────────────────────────────

void test_tcp_transport_multi_reader() {
    std::cout << "[20] TcpTransport 1 Writer → 3 Readers ... ";

    uint64_t topic_hash = 0xF0F0;
    uint64_t type_hash  = 0x0F0F;

    transport::TcpTransportWriter writer(loop(0), topic_hash, type_hash);
    CHECK(writer.startListening());
    uint16_t port = writer.listeningPort();

    constexpr int N = 3;
    std::vector<std::unique_ptr<transport::TcpTransportReader>> readers;

    for (int i = 0; i < N; ++i) {
        std::thread accept_t([&] { tcpAccept(writer, std::chrono::seconds{2}); });

        // Three receiving nodes: one receiver's second connection would
        // replace its first (test 29).
        auto r = std::make_unique<transport::TcpTransportReader>(
            loop(port), topic_hash, type_hash, 0x1234 + static_cast<uint64_t>(i));
        CHECK(tcpConnect(*r));
        accept_t.join();
        readers.push_back(std::move(r));
    }
    CHECK(writer.connectionCount() == N);

    // Send a message
    transport::FrameHeader hdr;
    hdr.topic_hash   = topic_hash;
    hdr.publisher      = 99;
    hdr.payload_size = 32;
    std::vector<uint8_t> payload(32, 0xBB);

    uint32_t sent_count = writer.send(hdr, payload.data(), 32);
    CHECK(sent_count == N);

    sleep_ms(30);

    // Each reader should get the frame
    for (int i = 0; i < N; ++i) {
        bool got = false;
        tcpPoll(*readers[i], [&](const transport::FrameHeader& h, const void*, uint32_t) {
            got = true;
            CHECK(h.publisher == 99);
        });
        CHECK(got);
    }

    std::cout << "PASS\n";
}

// ─── Test 29: a receiver connects again ───────────────────────────────────────

/// A receiving node has one connection per encoding: when it connects again
/// (its old connection broke, and the publisher may not have seen it yet),
/// the new one replaces the old, which gets nothing more.
void test_tcp_same_receiver_replaces() {
    std::cout << "[29] TcpTransport: a receiver's second connection replaces its first ... ";

    uint64_t topic_hash = 0xF1F1;
    uint64_t type_hash  = 0x1F1F;
    transport::TcpTransportWriter writer(loop(0), topic_hash, type_hash);
    CHECK(writer.startListening());
    const uint16_t port = writer.listeningPort();

    auto connect = [&](uint64_t receiver) {
        std::thread accept_t([&] { tcpAccept(writer, std::chrono::seconds{2}); });
        auto r = std::make_unique<transport::TcpTransportReader>(loop(port), topic_hash, type_hash, receiver);
        CHECK(tcpConnect(*r));
        accept_t.join();
        return r;
    };
    auto first = connect(0x77);
    auto other = connect(0x88);
    auto second = connect(0x77);
    CHECK(writer.connectionCount() == 2);
    const auto receivers = writer.receivers();
    CHECK(std::count(receivers.begin(), receivers.end(), 0x77u) == 1);

    transport::FrameHeader hdr;
    hdr.topic_hash   = topic_hash;
    hdr.publisher    = 5;
    hdr.payload_size = 8;
    std::vector<uint8_t> payload(8, 0xCC);
    CHECK(writer.send(hdr, payload.data(), 8) == 2);
    sleep_ms(30);

    auto gets = [](transport::TcpTransportReader& r) {
        bool got = false;
        tcpPoll(r, [&](const transport::FrameHeader&, const void*, uint32_t) { got = true; });
        return got;
    };
    CHECK(gets(*second));
    CHECK(gets(*other));
    CHECK(!gets(*first));

    std::cout << "PASS\n";
}

// ─── Test 21: IoReactor add / remove fd ────────────────────────────────────────

void test_reactor_add_remove() {
    std::cout << "[21] IoReactor add/remove fd ... ";

    transport::IoReactor reactor;

    platform::UdpSocket sock;
    sock.bind(loop(0));
    auto fd = sock.nativeFd();

    CHECK(reactor.addFd(fd, [](auto, auto){}));
    CHECK(reactor.fdCount() == 1);

    CHECK(reactor.removeFd(fd));
    CHECK(reactor.fdCount() == 0);

    std::cout << "PASS\n";
}

// ─── Test 22: IoReactor UDP driven ─────────────────────────────────────────────

void test_reactor_udp_driven() {
    std::cout << "[22] IoReactor UDP driven ... ";

    transport::IoReactor reactor;
    platform::UdpSocket receiver;
    receiver.bind(loop(0));
    receiver.setNonBlocking(true);
    uint16_t rport = receiver.localPort();

    std::atomic<int> recv_count{0};
    reactor.addFd(receiver.nativeFd(),
        [&](platform::socket_t, uint8_t) {
            char buf[256];
            platform::Ipv4Endpoint from;
            int n = receiver.recvFrom(buf, sizeof(buf), from);
            if (n > 0) ++recv_count;
        });

    // Send a packet
    platform::UdpSocket sender;
    const char msg[] = "reactor-udp";
    sender.sendTo(msg, sizeof(msg), loop(rport));

    sleep_ms(10);
    reactor.pollOnce(std::chrono::milliseconds{50});

    CHECK(recv_count.load() == 1);

    std::cout << "PASS\n";
}

// ─── Test 23: IoReactor TCP driven ─────────────────────────────────────────────

void test_reactor_tcp_driven() {
    std::cout << "[23] IoReactor TCP driven ... ";

    transport::IoReactor reactor;
    platform::TcpListener listener;
    listener.listen(loop(0));
    uint16_t port = listener.localPort();

    std::atomic<bool> accepted{false};
    reactor.addFd(listener.nativeFd(),
        [&](platform::socket_t, uint8_t) {
            auto sock = listener.accept();
            if (sock.isValid()) accepted = true;
        });

    // Connect from another thread
    std::thread t([port] {
        platform::TcpSocket c;
        connectWait(c, loop(port));
        sleep_ms(100);
    });

    sleep_ms(20);
    reactor.pollOnce(std::chrono::milliseconds{100});

    CHECK(accepted.load());
    t.join();

    std::cout << "PASS\n";
}

// ─── Test 24: IoReactor wakeup ─────────────────────────────────────────────────

void test_reactor_wakeup() {
    std::cout << "[24] IoReactor wakeup from another thread ... ";

    transport::IoReactor reactor;

    auto start = std::chrono::steady_clock::now();

    // Start a long pollOnce in a thread
    std::atomic<bool> poll_done{false};
    std::thread t([&] {
        reactor.pollOnce(std::chrono::milliseconds{5000});
        poll_done = true;
    });

    sleep_ms(20);
    reactor.wakeup();
    t.join();

    auto elapsed = std::chrono::steady_clock::now() - start;
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
    CHECK(poll_done.load());
    CHECK(ms < 2000);  // should wake up quickly, not wait 5s

    std::cout << "PASS\n";
}

// ─── Test 25: IoReactor multiple fds ───────────────────────────────────────────

void test_reactor_multi_fd() {
    std::cout << "[25] IoReactor 5 UDP fds ... ";

    transport::IoReactor reactor;
    constexpr int N = 5;

    std::vector<platform::UdpSocket> receivers(N);
    std::vector<uint16_t> ports(N);
    std::atomic<int> total_recv{0};

    for (int i = 0; i < N; ++i) {
        receivers[i].bind(loop(0));
        receivers[i].setNonBlocking(true);
        ports[i] = receivers[i].localPort();

        reactor.addFd(receivers[i].nativeFd(),
            [&, idx = i](platform::socket_t, uint8_t) {
                char buf[64];
                platform::Ipv4Endpoint from;
                int n = receivers[idx].recvFrom(buf, sizeof(buf), from);
                if (n > 0) ++total_recv;
            });
    }
    CHECK(reactor.fdCount() == N);

    // Send one packet to each
    platform::UdpSocket sender;
    for (int i = 0; i < N; ++i) {
        char msg = 'A' + static_cast<char>(i);
        sender.sendTo(&msg, 1, loop(ports[i]));
    }

    sleep_ms(20);
    // May need multiple polls
    for (int attempt = 0; attempt < 5; ++attempt)
        reactor.pollOnce(std::chrono::milliseconds{20});

    CHECK(total_recv.load() == N);

    std::cout << "PASS\n";
}

// ─── Test 27: NetConstants sanity ──────────────────────────────────────────────

void test_net_constants() {
    std::cout << "[27] NetConstants sanity checks ... ";

    CHECK(transport::kMaxUdpPayload == 1472);
    CHECK(transport::kFragHeaderSize == 24);
    CHECK(transport::kMaxFragPayload == 1448);
    CHECK(transport::kMaxFragmentedMsgSize == 64u * 1024u * 1024u);
    CHECK(sizeof(transport::FragmentHeader) == 24);
    CHECK(sizeof(transport::HandshakeRequest) == 40);
    CHECK(sizeof(transport::HandshakeResponse) == 12);

    std::cout << "PASS\n";
}

// ─── Test 28: accepting while a Reliable send waits; interrupt() ───────────────
// A Reliable send() waits for a subscriber that takes nothing.  Meanwhile the
// listener still takes a new connection and finishes its handshake (it used
// to wait for the send's lock, on the IO thread, until the send gave up), and
// interrupt() ends the wait at once.

void test_tcp_accept_while_sending() {
    std::cout << "[28] TcpTransport: accepting while a Reliable send waits; interrupt() ... ";

    const uint64_t topic_hash = 0x2828, type_hash = 0x8282;
    transport::TcpTransportWriter writer(loop(0), topic_hash, type_hash);
    writer.setReliablePatience(std::chrono::milliseconds{5000});
    CHECK(writer.startListening());
    const uint16_t port = writer.listeningPort();

    // A subscriber that never reads.
    std::thread accept_a([&] { tcpAccept(writer, std::chrono::seconds{2}); });
    transport::TcpTransportReader stuck(loop(port), topic_hash, type_hash, 0xA);
    CHECK(tcpConnect(stuck));
    accept_a.join();

    // Frames until one has to wait for it.
    transport::FrameHeader hdr;
    hdr.topic_hash = topic_hash;
    hdr.payload_size = 256 * 1024;
    std::vector<uint8_t> payload(hdr.payload_size, 0x5A);
    std::atomic<int64_t> waiting_since{0};
    std::atomic<int64_t> last_send_ms{-1};
    std::atomic<bool> stop_sending{false};
    auto ms = []() -> int64_t {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    std::thread sender([&] {
        while (!stop_sending.load()) {
            const int64_t t0 = ms();
            waiting_since.store(t0);
            writer.send(hdr, payload.data(), hdr.payload_size, transport::TcpTransportWriter::Delivery::Reliable);
            waiting_since.store(0);
            last_send_ms.store(ms() - t0);
        }
    });
    bool blocked = false;
    for (int i = 0; i < 2000 && !blocked; ++i) {
        const int64_t since = waiting_since.load();
        blocked = since != 0 && ms() - since > 200;
        if (!blocked)
            sleep_ms(5);
    }
    CHECK(blocked);

    // A second subscriber connects and is greeted meanwhile; taking it does
    // not wait for the send.
    transport::TcpTransportReader late(loop(port), topic_hash, type_hash, 0xB);
    late.connectAsync();
    int64_t longest_accept = 0;
    const int64_t until = ms() + 2000;
    while (late.advance() != transport::TcpTransportReader::State::Connected && ms() < until) {
        const int64_t t0 = ms();
        writer.onAcceptReady();
        writer.poll();
        longest_accept = std::max(longest_accept, ms() - t0);
        sleep_ms(1);
    }
    CHECK(late.isConnected());
    CHECK(longest_accept < 100);
    CHECK(waiting_since.load() != 0); // the send was waiting all along

    // interrupt(): the waiting send returns now, and later ones do not wait.
    const int64_t t0 = ms();
    stop_sending.store(true);
    writer.interrupt();
    sender.join();
    CHECK(ms() - t0 < 300);

    std::cout << "PASS (accepting took at most " << longest_accept << " ms)\n";
}

// ─── Main ──────────────────────────────────────────────────────────────────────

int main() {
    std::cout << "═══ Phase 4 — Network Transport Tests ═══\n\n";

    // Platform socket tests
    test_udp_echo();
    test_udp_scatter_gather();
    test_udp_nonblocking();
    test_tcp_basic();
    test_tcp_large_message();
    test_tcp_multiple_clients();
    test_tcp_set_nodelay();

    // Fragment tests
    test_fragment_small_noop();
    test_fragment_split_reassemble();
    test_fragment_out_of_order();
    test_fragment_gc_timeout();
    test_fragment_duplicate();
    test_fragment_large_64kb();
    test_fragment_malformed();
    test_fragment_two_senders();
    test_fragment_memory_bound();
    test_fragment_topics_apart();
    test_tcp_connect_unanswered();
    test_tcp_oversized_frame();

    // TCP Transport tests
    test_handshake_accepted();
    test_handshake_type_mismatch();
    test_tcp_recv_state_machine();

    // UDP Transport tests
    test_udp_transport_roundtrip();
    test_udp_transport_fragmented();

    // TCP Transport high-level tests
    test_tcp_transport_roundtrip();
    test_tcp_transport_multi_reader();
    test_tcp_same_receiver_replaces();
    test_tcp_accept_while_sending();

    // IoReactor tests
    test_reactor_add_remove();
    test_reactor_udp_driven();
    test_reactor_tcp_driven();
    test_reactor_wakeup();
    test_reactor_multi_fd();

    // FrameHeader & constants
    test_net_constants();

    std::cout << "\n═══ Results: " << tests_passed << " passed, "
              << tests_failed << " failed ═══\n";
    return tests_failed > 0 ? 1 : 0;
}
