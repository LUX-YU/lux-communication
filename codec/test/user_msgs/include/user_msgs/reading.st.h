#pragma once
/// Message structs of a project of its own, as its headers would have them:
/// marked with msg_meta.hpp, in the directory that is their namespace
/// (user_msgs/ -> user_msgs:: -> the package user_msgs).
///
/// Their fields are of every kind a field can be: numbers, a string, an
/// enum, a built-in message, a type the built-in messages are made of, a
/// type of this project that is no message struct (GridS), another message
/// struct of this project, and a vector and an array of those.
#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include <Eigen/Core>

#include "lux/communication/builtin_msgs/common_msgs/timestamp.st.h"
#include "lux/communication/message/msg_meta.hpp"

#include "user_msgs/grid.hpp"

namespace user_msgs
{
    enum class LUX_MSG_ENUM(Quality, Reading) EQuality
    {
        UNKNOWN = 0,
        GOOD    = 1,
        POOR    = 2,
    };

    struct LUX_MSG_STRUCT(Reading) ReadingS
    {
        LUX_MSG_FIELD(1) lux::communication::builtin_msgs::common_msgs::TimestampS timestamp;
        LUX_MSG_FIELD(2) std::string     sensor;
        LUX_MSG_FIELD(3) double          value = 0;
        LUX_MSG_FIELD(4) EQuality        quality = EQuality::UNKNOWN;
        LUX_MSG_FIELD(5) Eigen::Vector3d position = Eigen::Vector3d::Zero();
        LUX_MSG_FIELD(6) GridS           grid;
        LUX_MSG_FIELD(7) Eigen::Matrix4d pose = Eigen::Matrix4d::Identity(); // all sixteen travel
        LUX_MSG_FIELD(8) std::vector<Eigen::Vector3d>   path;    // a fixed-size type, many: no table of its own
        LUX_MSG_FIELD(9) std::array<Eigen::Vector3d, 2> corners{Eigen::Vector3d::Zero(), Eigen::Vector3d::Zero()};
        LUX_MSG_SKIP     int             cache = 0; // not part of the message: it does not travel
    };

    struct LUX_MSG_STRUCT(Batch) BatchS
    {
        LUX_MSG_FIELD(1) uint32_t              id = 0;
        LUX_MSG_FIELD(2) ReadingS              first;
        LUX_MSG_FIELD(3) std::vector<ReadingS> readings;
        LUX_MSG_FIELD(4) std::array<ReadingS, 2> ends; // always two: a repeated field of the formats
    };
} // namespace user_msgs

// What the structs above say of themselves to the libraries that carry them
// (generated when the project is built: lux_target_add_message_meta).
#ifndef __LUX_PARSE_TIME__
#include "user_msgs/reading.meta.h"
#endif
