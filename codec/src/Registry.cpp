#include <lux/communication/codec/Registry.hpp>

#include <algorithm>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_map>

namespace lux::communication::codec
{
    // ── What the process has been given ──

    namespace
    {
        struct Known
        {
            Format      format;
            std::string name; ///< empty: bound without having been registered
        };

        struct Bound
        {
            std::string cxx_type;
            Codec       codec;
        };

        struct Registry
        {
            std::mutex mutex;
            /// In the order they were registered: the order of preference.
            std::vector<Known> formats;
            std::unordered_map<std::string, std::vector<Bound>> by_message;

            /// Where @p format stands among the registered ones; their number
            /// when it is not one of them.  (Call with the mutex held.)
            size_t rank(Format format) const
            {
                size_t i = 0;
                while (i < formats.size() && formats[i].format != format)
                    ++i;
                return i;
            }
        };

        Registry& registry()
        {
            static Registry instance;
            return instance;
        }

        /// The two a type brings with it are no implementation's to register.
        bool isBuiltIn(Format format)
        {
            return format == Format::None || isOwnBytes(format);
        }
    }

    void registerFormat(Format format, std::string_view name)
    {
        if (isBuiltIn(format))
            return;

        auto& reg = registry();
        std::lock_guard lock(reg.mutex);
        const size_t at = reg.rank(format);
        if (at == reg.formats.size())
            reg.formats.push_back(Known{format, std::string(name)});
        else if (reg.formats[at].name.empty())
            reg.formats[at].name = name; // bound before it was registered: now it has a name
    }

    std::vector<Format> registeredFormats()
    {
        std::vector<Format> result;
        auto& reg = registry();
        std::lock_guard lock(reg.mutex);
        result.reserve(reg.formats.size());
        for (const Known& known : reg.formats)
            result.push_back(known.format);
        return result;
    }

    void bind(std::string_view message_name, std::string_view cxx_type, const Codec& codec)
    {
        if (!codec.id || !codec.measure || !codec.write || !codec.read)
            return; // not a codec

        auto& reg = registry();
        std::lock_guard lock(reg.mutex);
        const Format format = codec.id.format();
        if (!isBuiltIn(format) && reg.rank(format) == reg.formats.size())
            reg.formats.push_back(Known{format, {}});

        auto& bound = reg.by_message[std::string(message_name)];
        for (auto& entry : bound)
        {
            if (entry.cxx_type == cxx_type && entry.codec.id.format() == format)
            {
                entry.codec = codec;
                return;
            }
        }
        bound.push_back(Bound{std::string(cxx_type), codec});
    }

    std::vector<Codec> boundCodecs(std::string_view message_name, std::string_view cxx_type)
    {
        std::vector<Codec> result;
        auto& reg = registry();
        std::lock_guard lock(reg.mutex);
        const auto it = reg.by_message.find(std::string(message_name));
        if (it == reg.by_message.end())
            return result;
        for (const auto& entry : it->second)
            if (entry.cxx_type == cxx_type)
                result.push_back(entry.codec);

        // By format, in the order the formats were registered.
        std::stable_sort(result.begin(), result.end(), [&reg](const Codec& a, const Codec& b)
                         { return reg.rank(a.id.format()) < reg.rank(b.id.format()); });
        return result;
    }

    // ── Names ──

    std::string formatName(Format format)
    {
        switch (format)
        {
        case Format::None:   return "none";
        case Format::Native: return "native";
        case Format::Custom: return "custom";
        default:             break;
        }

        {
            auto& reg = registry();
            std::lock_guard lock(reg.mutex);
            const size_t at = reg.rank(format);
            if (at < reg.formats.size() && !reg.formats[at].name.empty())
                return reg.formats[at].name;
        }
        return "format " + std::to_string(static_cast<unsigned>(format));
    }

    std::string describe(EncodingId id)
    {
        std::string text = formatName(id.format());
        if (id.fingerprint() != 0)
        {
            char hex[24];
            std::snprintf(hex, sizeof(hex), "#%llx", static_cast<unsigned long long>(id.fingerprint()));
            text += hex;
        }
        return text;
    }

    std::string describe(std::span<const uint64_t> encodings)
    {
        std::string text;
        for (const uint64_t value : encodings)
        {
            const auto id = EncodingId::fromValue(value);
            if (!id)
                continue;
            if (!text.empty())
                text += ", ";
            text += describe(id);
        }
        return text.empty() ? "none" : text;
    }

    // ── Choosing ──

    namespace
    {
        bool has(std::span<const uint64_t> list, uint64_t value)
        {
            return std::find(list.begin(), list.end(), value) != list.end();
        }
    }

    EncodingId choose(std::span<const uint64_t> publisher, std::span<const uint64_t> subscriber,
                      bool same_machine)
    {
        // Two passes over the publisher's list: the kind that goes first on
        // this path, then the other.
        for (const bool own_bytes : {same_machine, !same_machine})
        {
            for (const uint64_t value : publisher)
            {
                const auto id = EncodingId::fromValue(value);
                if (id && isOwnBytes(id.format()) == own_bytes && has(subscriber, value))
                    return id;
            }
        }
        return {};
    }
} // namespace lux::communication::codec
