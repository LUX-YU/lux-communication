#pragma once
/// Marks on message structs: what makes a struct a message.
///
/// What the libraries that carry a message need of it — its name and its
/// fields; for a wire format, its schema and the conversion to it — is
/// generated from the struct itself when the project is built (see
/// message/README.md).  The generator has to be told three things that
/// the struct does not say:
///
///     struct LUX_MSG_STRUCT(Imu) ImuS            // the message is called Imu
///     {
///         LUX_MSG_FIELD(1) Eigen::Vector3d position;  // field number 1 on the wire
///         LUX_MSG_FIELD(6) QuaternionS orientation;   // declared in the order of the numbers
///         LUX_MSG_SKIP int cache;                // not part of the message
///     };
///     enum class LUX_MSG_ENUM(Status, Navsat) EStatus { ... };   // enum Status inside message Navsat
///
/// Field numbers are written out, not counted: they are what the bytes on
/// the wire mean.  A field keeps its number for good — when fields are
/// added, removed or reordered, the others must not change theirs.
///
/// Outside the generator's own parse the macros expand to nothing; nothing
/// here costs the compiled program anything, and no header of the generator
/// is needed to use the structs.

#if defined(__LUX_PARSE_TIME__)
#   define LUX_MSG_STRUCT(Name)     __attribute__((annotate("msg, name=" #Name)))
#   define LUX_MSG_FIELD(Id)        __attribute__((annotate("msg, id=" #Id)))
#   define LUX_MSG_SKIP             __attribute__((annotate("msg, skip")))
#   define LUX_MSG_ENUM(Name, ...)  __attribute__((annotate("msg, name=" #Name __VA_OPT__(", in=" #__VA_ARGS__))))
#else
#   define LUX_MSG_STRUCT(Name)
#   define LUX_MSG_FIELD(Id)
#   define LUX_MSG_SKIP
#   define LUX_MSG_ENUM(Name, ...)
#endif
