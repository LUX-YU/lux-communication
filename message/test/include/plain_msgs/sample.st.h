#pragma once
/// Message structs that need nothing but the `message` component: no Eigen,
/// no built-in message.  Marked with msg_meta.hpp, in the directory that is
/// their namespace (plain_msgs/ -> plain_msgs:: -> the package plain_msgs).
#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "lux/communication/message/msg_meta.hpp"

namespace plain_msgs
{
    enum class LUX_MSG_ENUM(Level, Entry) ELevel
    {
        INFO    = 0,
        WARNING = 1,
    };

    /// Numbers, an enum and a fixed-size array: its bytes are the message.
    struct LUX_MSG_STRUCT(Sample) SampleS
    {
        LUX_MSG_FIELD(1) int32_t              id = 0;
        LUX_MSG_FIELD(2) double               value = 0;
        LUX_MSG_FIELD(3) std::array<float, 3> rgb{};
        LUX_MSG_FIELD(4) ELevel               level = ELevel::INFO;
    };

    /// A string and a vector: written field by field.
    struct LUX_MSG_STRUCT(Entry) EntryS
    {
        LUX_MSG_FIELD(1) uint64_t             stamp = 0;
        LUX_MSG_FIELD(2) std::string          text;
        LUX_MSG_FIELD(3) std::vector<SampleS> samples;
        LUX_MSG_FIELD(4) std::vector<double>  values;
        LUX_MSG_SKIP     int                  cache = 0; // not part of the message
    };
} // namespace plain_msgs

// What the structs above say of themselves to the libraries that carry them
// (generated when the project is built: lux_target_add_message_meta).
#ifndef __LUX_PARSE_TIME__
#include "plain_msgs/sample.meta.h"
#endif
