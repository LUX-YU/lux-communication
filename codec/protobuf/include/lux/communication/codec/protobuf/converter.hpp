#pragma once
/// A message struct to its protobuf class, and back.
///
/// protobuf::Converter<ST> says which protobuf class the C++ type ST is
/// written as, and how:
///
///     using Message = <the protobuf class>;
///     static void toWire(const ST&, Message&);
///     static void fromWire(const Message&, ST&);
///
/// so the struct alone names the pair:
///
///     protobuf::MessageOf<ImuS> pb;            // sensor_msgs::Imu, from imu.pb.h
///     protobuf::toWire(imu, pb);               // ImuS -> Imu
///     protobuf::fromWire(pb, imu);
///
/// It is specialised in the generated <message>.pb_conv.h for each message
/// struct (cmake/lux_protobuf_messages.cmake), which converts each field with
/// the specialisation for its type; for the types the built-in messages are
/// built from — the Eigen aliases, images — in protobuf/builtin.hpp, which a
/// generated header includes when a field needs it.  A type of your own that
/// a struct of yours uses as a field needs one written by you: declare it
/// with LUX_PROTOBUF_CONVERTER in a header (named in your type table, see the
/// CMake function), and define its two functions in a source file.
///
/// What comes from another machine is not taken on trust: a message whose
/// parts do not hold together (an image whose data is not what its shape
/// calls for) converts to an empty value.

namespace lux::communication::codec::protobuf
{
    template <typename ST>
    struct Converter;

    /// The protobuf class @p ST is written as.
    template <typename ST>
    using MessageOf = typename Converter<ST>::Message;

    template <typename ST>
    void toWire(const ST& in, MessageOf<ST>& out)
    {
        Converter<ST>::toWire(in, out);
    }

    template <typename ST>
    void fromWire(const MessageOf<ST>& in, ST& out)
    {
        Converter<ST>::fromWire(in, out);
    }
} // namespace lux::communication::codec::protobuf

/// Declare the conversion of @p Struct to the protobuf class @p Class, in the
/// global namespace: its two functions are then defined in a source file, as
///
///     void lux::communication::codec::protobuf::Converter<Struct>::toWire(const Struct& in, Message& out) { ... }
///     void lux::communication::codec::protobuf::Converter<Struct>::fromWire(const Message& in, Struct& out) { ... }
///
/// @p Export: what marks the exported symbols of the library they are
/// compiled into, or nothing.
#define LUX_PROTOBUF_CONVERTER_EXPORTED(Export, Struct, Class)                                     \
    template <>                                                                                    \
    struct Export lux::communication::codec::protobuf::Converter<Struct>                           \
    {                                                                                              \
        using Message = Class;                                                                     \
        static void toWire(const Struct& in, Message& out);                                        \
        static void fromWire(const Message& in, Struct& out);                                      \
    }
#define LUX_PROTOBUF_CONVERTER(Struct, Class) LUX_PROTOBUF_CONVERTER_EXPORTED(, Struct, Class)
