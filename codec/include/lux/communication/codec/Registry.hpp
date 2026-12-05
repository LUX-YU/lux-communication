#pragma once
/// What a process has been given at run time: the wire formats it knows, and
/// the codec each of them has for each message type.
///
/// A message type can cross a process boundary by itself in at most one way
/// (as its own bytes).  Every other encoding comes from a format — an
/// implementation of Codec.hpp that lives in a library of its own.  A program
/// that wants a format links that library and registers it, once, before it
/// creates its endpoints:
///
///     lux::communication::codec::registerProtobuf();     // codec/protobuf.hpp
///
/// which is no more than what you would write for a format of your own:
///
///     registerFormat(kMine, "mine");                      // the format
///     bind<MyMsg>("my.package.MyMsg", my_codec);          // its codec for one message
///
/// From then on the endpoints created for that message offer the encoding;
/// what carries the messages asks this table and knows none of the formats.
///
/// Registering is for the whole process, and an endpoint settles what it
/// offers when it is made: register first.
#include <string_view>
#include <type_traits>
#include <vector>

#include <lux/cxx/compile_time/type_info.hpp>

#include <lux/communication/codec/Codec.hpp>
#include <lux/communication/codec/visibility.h>

namespace lux::communication::codec
{
    /// Make a format known: the value its encodings travel under, and what it
    /// is called in reports.
    ///
    /// The order formats are registered in is the order of preference: an
    /// endpoint offers the encodings of the format registered first before
    /// those of the next.  Registering a format again changes nothing.
    LUX_CODEC_PUBLIC void registerFormat(Format format, std::string_view name);

    /// The formats registered so far, in that order.
    LUX_CODEC_PUBLIC std::vector<Format> registeredFormats();

    /// Make @p codec available to endpoints of the message @p message_name
    /// whose C++ type is @p cxx_type (lux::cxx::type_name of it — a codec
    /// casts the message back to the type it was written for, so it must
    /// never be handed another).  A codec of a format that is already bound
    /// for that message and type replaces it.
    ///
    /// The codec's format should have been registered; one that was not is
    /// registered here, without a name, behind those that were.
    LUX_CODEC_PUBLIC void bind(
        std::string_view message_name,
        std::string_view cxx_type,
        const Codec& codec
    );

    /// What has been bound for that message and type, in the order of their
    /// formats.
    LUX_CODEC_PUBLIC std::vector<Codec> boundCodecs(
        std::string_view message_name,
        std::string_view cxx_type
    );

    template <typename T>
    void bind(std::string_view message_name, const Codec& codec)
    {
        bind(message_name, lux::cxx::type_name<std::remove_cv_t<T>>(), codec);
    }

    template <typename T>
    std::vector<Codec> boundCodecs(std::string_view message_name)
    {
        return boundCodecs(message_name, lux::cxx::type_name<std::remove_cv_t<T>>());
    }
} // namespace lux::communication::codec
