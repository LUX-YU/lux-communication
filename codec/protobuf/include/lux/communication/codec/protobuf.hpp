#pragma once
/// protobuf, as a wire format of the communication library (component
/// codec_protobuf): an implementation of the codec interface, which a
/// program that wants it links and registers —
///
///     lux::communication::codec::registerProtobuf();
///
/// once, before its publishers and subscribers are created.  From then on an
/// endpoint of a built-in message struct offers protobuf to its peers, and
/// uses it with those that offer it too.  Without the call the structs still
/// reach every process of the machine, as their own bytes; other machines
/// only when they are built alike.
///
/// What else the component holds: the .proto files of the built-in messages,
/// their generated classes (<message>.pb.h), the conversions between those
/// and the structs (protobuf/converter.hpp, protobuf/builtin.hpp, <message>.pb_conv.h), and the CMake function that
/// generates all of that for message structs of your own.
#include <climits>
#include <string_view>
#include <type_traits>

#include <google/protobuf/message_lite.h>

#include <lux/communication/codec/Codec.hpp>
#include <lux/communication/codec/Registry.hpp>
#include <lux/communication/codec/protobuf/converter.hpp>
#include <lux/communication/codec/protobuf/visibility.h>

namespace lux::communication::codec
{
    /// The value protobuf's encodings travel under.
    inline constexpr Format kProtobuf = static_cast<Format>(2);

    /// Register protobuf with this process, and give the built-in messages
    /// their protobuf codecs.  Calling it again changes nothing.
    ///
    /// When several formats are registered, the one registered first is
    /// preferred.
    LUX_CODEC_PROTOBUF_PUBLIC void registerProtobuf();

    namespace detail
    {
        /// A message struct as protobuf: converted to its protobuf class
        /// (protobuf::Converter<ST>), which writes itself.
        template <typename ST>
        struct ProtobufCodec
        {
            using PB = protobuf::MessageOf<ST>;

            // One protobuf object per thread and direction, kept between
            // messages: its strings keep their storage, so an image is not
            // allocated again for every frame.
            static PB& outgoing()
            {
                thread_local PB message;
                return message;
            }
            static PB& incoming()
            {
                thread_local PB message;
                return message;
            }

            static size_t measure(const void* msg)
            {
                PB& pb = outgoing();
                protobuf::toWire(*static_cast<const ST*>(msg), pb);
                return pb.ByteSizeLong();
            }

            // What measure() converted is still there.
            static bool write(const void*, void* dst, size_t size)
            {
                return size <= INT_MAX && outgoing().SerializeToArray(dst, static_cast<int>(size));
            }

            static bool read(void* msg, const void* bytes, size_t size)
            {
                PB& pb = incoming();
                if (size > INT_MAX || !pb.ParseFromArray(bytes, static_cast<int>(size)))
                    return false;
                protobuf::fromWire(pb, *static_cast<ST*>(msg));
                return true;
            }
        };

        /// A protobuf class that is published as it is.
        template <typename PB>
        struct ProtobufClassCodec
        {
            static size_t measure(const void* msg) { return static_cast<const PB*>(msg)->ByteSizeLong(); }

            static bool write(const void* msg, void* dst, size_t size)
            {
                return size <= INT_MAX && static_cast<const PB*>(msg)->SerializeToArray(dst, static_cast<int>(size));
            }

            static bool read(void* msg, const void* bytes, size_t size)
            {
                return size <= INT_MAX && static_cast<PB*>(msg)->ParseFromArray(bytes, static_cast<int>(size));
            }
        };
    } // namespace detail

    /// The protobuf codec of @p T: a struct that protobuf::Converter<T> says
    /// the protobuf class of, or a protobuf class that is itself the message.
    ///
    /// No fingerprint: protobuf reads what an older or a newer build of the
    /// message wrote.
    template <typename T>
    Codec protobufCodec()
    {
        Codec c;
        c.id = EncodingId(kProtobuf, 0);
        if constexpr (std::is_base_of_v<::google::protobuf::MessageLite, T>)
        {
            c.measure = &detail::ProtobufClassCodec<T>::measure;
            c.write   = &detail::ProtobufClassCodec<T>::write;
            c.read    = &detail::ProtobufClassCodec<T>::read;
        }
        else
        {
            c.measure = &detail::ProtobufCodec<T>::measure;
            c.write   = &detail::ProtobufCodec<T>::write;
            c.read    = &detail::ProtobufCodec<T>::read;
        }
        return c;
    }

    /// Give endpoints of @p T, whose message is called @p message_name, the
    /// protobuf encoding.  (What the generated code calls for every message
    /// struct; by hand for a type with a hand-written conversion.)
    ///
    /// For a protobuf class published as it is, @p message_name is the name
    /// its endpoints go by: the one declared for the class
    /// (LUX_COMMUNICATION_MESSAGE_NAME), which is best its full protobuf name.
    template <typename T>
    void bindProtobuf(std::string_view message_name)
    {
        // (Qualified: an unqualified bind<...>() with a std argument is std::bind.)
        ::lux::communication::codec::bind<T>(message_name, protobufCodec<T>());
    }
} // namespace lux::communication::codec
