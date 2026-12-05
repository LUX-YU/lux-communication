// Written by hand: GridS <-> its protobuf class, as user_msgs/grid_pb.hpp
// declares it.  (The conversions of the message structs are generated, and
// call these for their GridS fields.)
#include "user_msgs/grid_pb.hpp"

namespace lux::communication::codec::protobuf
{
    void Converter<user_msgs::GridS>::toWire(const user_msgs::GridS& in, Message& out)
    {
        out.set_rows(in.rows);
        out.set_cols(in.cols);
        out.mutable_cells()->Assign(in.cells.begin(), in.cells.end());
    }

    void Converter<user_msgs::GridS>::fromWire(const Message& in, user_msgs::GridS& out)
    {
        out.rows = in.rows();
        out.cols = in.cols();
        out.cells.assign(in.cells().begin(), in.cells().end());
        // A message from somewhere else: one that does not hold together is empty.
        if (!out.sound())
            out.clear();
    }
} // namespace lux::communication::codec::protobuf
