#pragma once
// Written by hand: GridS <-> its flatbuffers table.  (The conversions of the
// message structs are generated, and use this for their GridS fields; the
// type table says where it is.)
#include <flatbuffers/flatbuffers.h>

#include <lux/communication/codec/flatbuffers/converter.hpp>

#include "user_msgs/grid.hpp"
#include "user_msgs/grid.fbs.h"

namespace lux::communication::codec::flatbuffers
{
    template <>
    struct Converter<user_msgs::GridS>
    {
        using Table  = user_msgs::fbs::Grid;
        using Stored = ::flatbuffers::Offset<Table>;

        static Stored pack(::flatbuffers::FlatBufferBuilder& builder, const user_msgs::GridS& in)
        {
            const auto cells = builder.CreateVector(in.cells);
            return user_msgs::fbs::CreateGrid(builder, in.rows, in.cols, cells);
        }

        /// A verified table; one that does not hold together comes out empty.
        static void unpack(const Table* in, user_msgs::GridS& out)
        {
            out.clear();
            if (!in)
                return;
            out.rows = in->rows();
            out.cols = in->cols();
            if (const auto* cells = in->cells())
                out.cells.assign(cells->begin(), cells->end());
            if (!out.sound())
                out.clear();
        }
    };
} // namespace lux::communication::codec::flatbuffers
