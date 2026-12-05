/// The codec interface by itself: how an encoding is identified, how two
/// endpoints settle on one, and what a process registers at run time — the
/// formats, and their codecs for each message.
#include <array>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include <lux/communication/codec/Codec.hpp>
#include <lux/communication/codec/Registry.hpp>

namespace codec = lux::communication::codec;
using codec::EncodingId;
using codec::Format;

namespace
{
    int failures = 0;
    int checks   = 0;

    void check(bool ok, const char* what, int line)
    {
        ++checks;
        if (!ok)
        {
            ++failures;
            std::cout << "  FAILED line " << line << ": " << what << "\n";
        }
    }
#define CHECK(cond) check((cond), #cond, __LINE__)

    // Formats of this test's own: what an implementation would name in its header.
    constexpr Format kAlpha = static_cast<Format>(static_cast<uint8_t>(Format::User) + 1);
    constexpr Format kBeta  = static_cast<Format>(static_cast<uint8_t>(Format::User) + 2);
    constexpr Format kGamma = static_cast<Format>(static_cast<uint8_t>(Format::User) + 3);

    constexpr uint64_t kNative  = EncodingId(Format::Native, 0xabc).value();
    constexpr uint64_t kNative2 = EncodingId(Format::Native, 0xdef).value();
    constexpr uint64_t kCustom  = EncodingId(Format::Custom, 0).value();
    constexpr uint64_t kPlain   = EncodingId(kBeta, 0).value();  // a format that needs no fingerprint
    constexpr uint64_t kSchema  = EncodingId(kAlpha, 7).value(); // one whose builds differ...
    constexpr uint64_t kSchema2 = EncodingId(kAlpha, 8).value(); // ...by their schema

    EncodingId pick(std::vector<uint64_t> pub, std::vector<uint64_t> sub, bool same_machine)
    {
        return codec::choose(pub, sub, same_machine);
    }

    struct Sample
    {
        int value;
    };
    struct Other
    {
        int value;
    };

    size_t sampleSize(const Sample&) { return sizeof(int); }
    bool sampleWrite(const Sample& s, void* dst, size_t size)
    {
        if (size != sizeof(int))
            return false;
        std::memcpy(dst, &s.value, sizeof(int));
        return true;
    }
    bool sampleRead(Sample& s, const void* bytes, size_t size)
    {
        if (size != sizeof(int))
            return false;
        std::memcpy(&s.value, bytes, sizeof(int));
        return true;
    }

    codec::Codec sampleCodec(Format format, uint64_t fingerprint)
    {
        return codec::Codec{EncodingId(format, fingerprint),
                            &codec::Typed<Sample>::measure<&sampleSize>,
                            &codec::Typed<Sample>::write<&sampleWrite>,
                            &codec::Typed<Sample>::read<&sampleRead>};
    }

    bool isRegistered(Format format)
    {
        for (const Format known : codec::registeredFormats())
            if (known == format)
                return true;
        return false;
    }
}

int main()
{
    std::cout << "codec\n";

    // ── An id is a format and a fingerprint ──
    {
        const EncodingId id(kAlpha, 0x1234);
        CHECK(id.format() == kAlpha);
        CHECK(id.fingerprint() == 0x1234);
        CHECK(EncodingId::fromValue(id.value()) == id);
        CHECK(static_cast<bool>(id));
        CHECK(!static_cast<bool>(EncodingId{}));
        // A fingerprint of nothing is still an encoding.
        CHECK(static_cast<bool>(EncodingId(Format::Native, 0)));
        // Only 56 bits of the fingerprint are kept; the format is not disturbed.
        CHECK(EncodingId(kBeta, ~uint64_t{0}).format() == kBeta);
        CHECK(EncodingId(Format::Native, 1) != EncodingId(Format::Native, 2));
    }

    // ── Formats are registered at run time ──
    {
        // Nothing is known to begin with but what a type brings with it.
        CHECK(codec::registeredFormats().empty());
        CHECK(codec::formatName(Format::Native) == "native");
        CHECK(codec::formatName(Format::Custom) == "custom");
        CHECK(codec::formatName(Format::None) == "none");
        CHECK(codec::formatName(kAlpha) == "format 65");
        CHECK(codec::describe(EncodingId(Format::Native, 0xabc)) == "native#abc");

        codec::registerFormat(kAlpha, "alpha");
        codec::registerFormat(kBeta, "beta");
        CHECK(codec::registeredFormats() == (std::vector<Format>{kAlpha, kBeta}));
        CHECK(codec::formatName(kAlpha) == "alpha");
        CHECK(codec::describe(EncodingId(kBeta, 0)) == "beta");
        CHECK(codec::describe(std::vector<uint64_t>{kPlain, 0, kSchema}) == "beta, alpha#7");
        CHECK(codec::describe(std::vector<uint64_t>{0, 0}) == "none");

        // Again: nothing changes, neither the name nor the place.
        codec::registerFormat(kAlpha, "other");
        CHECK(codec::formatName(kAlpha) == "alpha");
        CHECK(codec::registeredFormats() == (std::vector<Format>{kAlpha, kBeta}));

        // What a type brings with it is not anybody's to register.
        codec::registerFormat(Format::Native, "mine");
        CHECK(codec::formatName(Format::Native) == "native");
        CHECK(!isRegistered(Format::Native));
    }

    // ── Settling on an encoding ──
    {
        // On one machine a type's own bytes come first, wherever they are listed.
        CHECK(pick({kSchema, kPlain, kNative}, {kPlain, kNative}, true).value() == kNative);
        // Between machines they come last.
        CHECK(pick({kNative, kSchema, kPlain}, {kNative, kPlain}, false).value() == kPlain);
        // The publisher's order decides among the rest.
        CHECK(pick({kSchema, kPlain}, {kPlain, kSchema}, false).value() == kSchema);
        CHECK(pick({kPlain, kSchema}, {kSchema, kPlain}, false).value() == kPlain);
        // The first one the subscriber has, not the first one.
        CHECK(pick({kSchema, kPlain}, {kPlain}, false).value() == kPlain);
        // Nothing registered: the bytes themselves still cross between machines.
        CHECK(pick({kNative}, {kNative}, false).value() == kNative);
        CHECK(pick({kCustom}, {kCustom}, false).value() == kCustom);
        // A different layout, or a different schema, is a different encoding...
        CHECK(!pick({kNative}, {kNative2}, true));
        CHECK(!pick({kSchema}, {kSchema2}, false));
        // ...and then the next one both have is used.
        CHECK(pick({kNative, kPlain}, {kNative2, kPlain}, true).value() == kPlain);
        // Nothing in common.
        CHECK(!pick({kSchema}, {kPlain}, false));
        CHECK(!pick({}, {kPlain}, false));
        CHECK(!pick({kPlain}, {}, true));
        // Unused slots of an announcement are not an encoding.
        CHECK(!pick({0, 0}, {0, 0}, true));
        CHECK(pick({0, kPlain, 0}, {0, 0, kPlain}, true).value() == kPlain);
    }

    // ── The codecs of a message ──
    {
        CHECK(codec::boundCodecs<Sample>("test.Sample").empty());

        // Bound in the other order than the formats were registered in:
        // it is the order of the formats that counts.
        codec::bind<Sample>("test.Sample", sampleCodec(kBeta, 0));
        codec::bind<Sample>("test.Sample", sampleCodec(kAlpha, 1));
        auto bound = codec::boundCodecs<Sample>("test.Sample");
        CHECK(bound.size() == 2);
        CHECK(bound.size() == 2 && bound[0].id.format() == kAlpha);
        CHECK(bound.size() == 2 && bound[1].id.format() == kBeta);

        // The same message under another C++ type has codecs of its own.
        CHECK(codec::boundCodecs<Other>("test.Sample").empty());
        // And another message of the same type none of these.
        CHECK(codec::boundCodecs<Sample>("test.Other").empty());
        // A const message is the same type.
        CHECK(codec::boundCodecs<const Sample>("test.Sample").size() == 2);

        // Binding a format again replaces its codec.
        codec::bind<Sample>("test.Sample", sampleCodec(kAlpha, 2));
        bound = codec::boundCodecs<Sample>("test.Sample");
        CHECK(bound.size() == 2);
        CHECK(bound.size() == 2 && bound[0].id == EncodingId(kAlpha, 2));

        // A codec of a format nobody registered is taken all the same: the
        // format then stands behind the registered ones, without a name...
        codec::bind<Sample>("test.Sample", sampleCodec(kGamma, 0));
        bound = codec::boundCodecs<Sample>("test.Sample");
        CHECK(bound.size() == 3 && bound[2].id.format() == kGamma);
        CHECK(codec::formatName(kGamma) == "format 67");
        // ...until it is given one.
        codec::registerFormat(kGamma, "gamma");
        CHECK(codec::formatName(kGamma) == "gamma");
        CHECK(codec::registeredFormats() == (std::vector<Format>{kAlpha, kBeta, kGamma}));

        // What is not a codec is not bound.
        codec::bind<Sample>("test.Empty", codec::Codec{});
        CHECK(codec::boundCodecs<Sample>("test.Empty").empty());

        // The functions reach the typed ones.
        if (!bound.empty())
        {
            const Sample out{41};
            Sample in{0};
            char bytes[sizeof(int)];
            CHECK(bound[0].measure(&out) == sizeof(int));
            CHECK(bound[0].write(&out, bytes, sizeof(bytes)));
            CHECK(bound[0].read(&in, bytes, sizeof(bytes)) && in.value == 41);
            CHECK(!bound[0].read(&in, bytes, 1));
        }
    }

    std::cout << checks << " checks, " << failures << " failed\n";
    return failures == 0 ? 0 : 1;
}
