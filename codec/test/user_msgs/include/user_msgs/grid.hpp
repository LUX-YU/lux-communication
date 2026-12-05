#pragma once
/// A type that is no message struct: what it is on the wire is decided by
/// code, not by its members.  Message structs can have fields of it once
/// each format has been told how to write it:
///
///   between processes of one machine   the three functions below
///   protobuf                           proto/user_msgs/grid.proto, src/grid_pb.cpp, protobuf_types.json
///   flatbuffers                        fbs/user_msgs/grid.fbs, grid_fb.hpp, flatbuffers_types.json
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace user_msgs
{
    /// rows x cols values, row by row.
    struct GridS
    {
        uint32_t rows = 0;
        uint32_t cols = 0;
        std::vector<float> cells;

        /// What it holds is what its size calls for.
        bool sound() const { return cells.size() == static_cast<size_t>(rows) * cols; }
        void clear() { *this = GridS{}; }
    };

    // Its own bytes, for the processes of one machine: the size, then the cells.
    inline size_t lux_serialized_size(const GridS& grid)
    {
        return 2 * sizeof(uint32_t) + grid.cells.size() * sizeof(float);
    }

    inline size_t lux_serialize(const GridS& grid, void* dst, size_t max)
    {
        const size_t size = lux_serialized_size(grid);
        if (!grid.sound() || max < size)
            return 0;
        auto* at = static_cast<char*>(dst);
        std::memcpy(at, &grid.rows, sizeof(uint32_t));
        std::memcpy(at + sizeof(uint32_t), &grid.cols, sizeof(uint32_t));
        if (!grid.cells.empty())
            std::memcpy(at + 2 * sizeof(uint32_t), grid.cells.data(), grid.cells.size() * sizeof(float));
        return size;
    }

    /// Bytes from another process: nothing in them is taken on trust.
    inline bool lux_deserialize(GridS& grid, const void* src, size_t len)
    {
        grid.clear();
        if (len < 2 * sizeof(uint32_t))
            return false;
        const auto* at = static_cast<const char*>(src);
        uint32_t rows = 0, cols = 0;
        std::memcpy(&rows, at, sizeof(uint32_t));
        std::memcpy(&cols, at + sizeof(uint32_t), sizeof(uint32_t));
        const size_t   payload = len - 2 * sizeof(uint32_t);
        const uint64_t count   = static_cast<uint64_t>(rows) * cols;
        if (payload % sizeof(float) != 0 || count != payload / sizeof(float))
            return false;
        grid.rows = rows;
        grid.cols = cols;
        grid.cells.resize(static_cast<size_t>(count));
        if (count)
            std::memcpy(grid.cells.data(), at + 2 * sizeof(uint32_t), payload);
        return true;
    }
} // namespace user_msgs
