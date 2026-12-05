/**
 * @file message_test.cpp
 * @brief The `message` component by itself: message structs of a project
 *        that links nothing else — no Eigen, no built-in message, no node —
 *        get their names, their fields and their bytes from what is
 *        generated for them.
 *
 * (The target links lux::communication::message alone: a header here that
 * needed Eigen or the built-in messages would not be found.)
 */
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "lux/communication/message/hooks.hpp"
#include "lux/communication/message/native.hpp"

#include "plain_msgs/sample.st.h"

namespace message = lux::communication::message;
namespace native = message::native;

namespace
{
    int g_checks = 0, g_failures = 0;

    // The fingerprints of the two structs as they are (see below).
    constexpr uint64_t kSampleFingerprint = 0x1d8f46261e2a7e3bull;
    constexpr uint64_t kEntryFingerprint  = 0x1ee7306802ef6460ull;

    void check(bool ok, const std::string& what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failures;
            std::printf("  FAIL: %s\n", what.c_str());
        }
    }

    plain_msgs::SampleS sample(int i)
    {
        plain_msgs::SampleS s;
        s.id = i;
        s.value = 0.25 * i;
        s.rgb = {0.1f * i, 0.2f * i, 0.3f * i};
        s.level = i % 2 ? plain_msgs::ELevel::WARNING : plain_msgs::ELevel::INFO;
        return s;
    }

    bool same(const plain_msgs::SampleS& a, const plain_msgs::SampleS& b)
    {
        return a.id == b.id && a.value == b.value && a.rgb == b.rgb && a.level == b.level;
    }
}

int main()
{
    using plain_msgs::EntryS;
    using plain_msgs::SampleS;

    // ── Names ──
    check(lux_message_name(static_cast<const SampleS*>(nullptr)) == "plain_msgs.Sample", "Sample is named after its message");
    check(lux_message_name(static_cast<const EntryS*>(nullptr)) == "plain_msgs.Entry", "Entry is named after its message");

    // ── Which way each crosses ──
    static_assert(native::Bitwise<SampleS>, "numbers, an enum and an array: its bytes are its value");
    static_assert(!native::Bitwise<EntryS>, "a string and vectors: not its bytes");
    static_assert(message::DeclaredBitwise<SampleS>, "Sample says so (lux_native_fingerprint)");
    static_assert(!message::OwnBytes<SampleS>, "and has no functions of its own");
    static_assert(message::OwnBytes<EntryS> && message::HasOwnFingerprint<EntryS>, "Entry writes itself");
    static_assert(!message::DeclaredBitwise<EntryS>, "and does not claim its bytes");

    check(lux_native_fingerprint(static_cast<const SampleS*>(nullptr)) == native::fingerprint<SampleS>(),
          "the hook gives the struct's fingerprint");
    check(lux_serialize_fingerprint(static_cast<const EntryS*>(nullptr)) == native::fingerprint<EntryS>(),
          "also for a struct written field by field");
    check(native::fingerprint<SampleS>() != native::fingerprint<EntryS>(), "different structs differ");
    // The values themselves (64-bit, little endian): they must not change
    // when only the library's code does.
    if (sizeof(void*) == 8)
    {
        check(native::fingerprint<SampleS>() == kSampleFingerprint, "the fingerprint of Sample is the pinned one");
        check(native::fingerprint<EntryS>() == kEntryFingerprint, "the fingerprint of Entry is the pinned one");
    }
    std::printf("PIN plain_msgs::SampleS 0x%016llx\nPIN plain_msgs::EntryS 0x%016llx\n",
                static_cast<unsigned long long>(native::fingerprint<SampleS>()),
                static_cast<unsigned long long>(native::fingerprint<EntryS>()));

    // ── There and back ──
    EntryS entry;
    entry.stamp = 42;
    entry.text = "three samples";
    entry.samples = {sample(1), sample(2), sample(3)};
    entry.values = {1.5, 2.5};
    entry.cache = 7; // does not travel

    const size_t size = lux_serialized_size(entry);
    check(size == sizeof(uint64_t)                                   // stamp
                      + sizeof(uint64_t) + entry.text.size()         // text
                      + sizeof(uint64_t) + 3 * sizeof(SampleS)       // samples, as their bytes
                      + sizeof(uint64_t) + 2 * sizeof(double),       // values
          "an entry is as large as its fields");
    std::vector<char> bytes(size);
    check(lux_serialize(entry, bytes.data(), bytes.size()) == size, "it is written");

    EntryS back;
    check(lux_deserialize(back, bytes.data(), bytes.size()), "and read");
    check(back.stamp == 42 && back.text == entry.text && back.values == entry.values && back.samples.size() == 3 &&
              same(back.samples[0], entry.samples[0]) && same(back.samples[2], entry.samples[2]),
          "with every field as it was");
    check(back.cache == 0, "what is no field does not travel");

    // Bytes that are not an entry are refused, whatever they claim.
    check(!lux_deserialize(back, bytes.data(), bytes.size() - 1), "cut short: refused");
    std::vector<char> lying = bytes;
    const uint64_t huge = ~0ull;
    std::memcpy(lying.data() + sizeof(uint64_t), &huge, sizeof(huge)); // the text's length
    check(!lux_deserialize(back, lying.data(), lying.size()), "a length beyond the bytes: refused");
    check(lux_serialize(entry, bytes.data(), bytes.size() - 1) == 0, "not written into too small a buffer");

    std::printf("%d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
