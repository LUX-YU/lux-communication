// The hand-written flatbuffers converters of the types with dynamic data.
#include "lux/communication/codec/flatbuffers/builtin.hpp"

#include <cstdint>
#include <cstring>

namespace lux::communication::codec::flatbuffers
{
    // ── VectorN ──

    auto Converter<builtin_msgs::common_msgs::VectorNS>::pack(::flatbuffers::FlatBufferBuilder& builder,
                                                      const builtin_msgs::common_msgs::VectorNS& in) -> Stored
    {
        const auto data = builder.CreateVector(in.data(), static_cast<size_t>(in.size()));
        return builtin_msgs::common_msgs::fbs::CreateVectorN(builder, data);
    }

    void Converter<builtin_msgs::common_msgs::VectorNS>::unpack(const Table* in, builtin_msgs::common_msgs::VectorNS& out)
    {
        const auto* data = in ? in->data() : nullptr;
        if (!data)
        {
            out.resize(0);
            return;
        }
        out.resize(static_cast<Eigen::Index>(data->size()));
        for (::flatbuffers::uoffset_t i = 0; i < data->size(); ++i)
            out(static_cast<Eigen::Index>(i)) = data->Get(i);
    }

    // ── MatrixN: row by row ──

    auto Converter<builtin_msgs::common_msgs::MatrixNS>::pack(::flatbuffers::FlatBufferBuilder& builder,
                                                      const builtin_msgs::common_msgs::MatrixNS& in) -> Stored
    {
        // Eigen keeps a matrix column by column: copied out, not handed over.
        std::vector<double> rows;
        rows.reserve(static_cast<size_t>(in.size()));
        for (Eigen::Index r = 0; r < in.rows(); ++r)
            for (Eigen::Index c = 0; c < in.cols(); ++c)
                rows.push_back(in(r, c));
        const auto data = builder.CreateVector(rows);
        return builtin_msgs::common_msgs::fbs::CreateMatrixN(builder, static_cast<uint32_t>(in.rows()),
                                               static_cast<uint32_t>(in.cols()), data);
    }

    void Converter<builtin_msgs::common_msgs::MatrixNS>::unpack(const Table* in, builtin_msgs::common_msgs::MatrixNS& out)
    {
        const auto*    data  = in ? in->data() : nullptr;
        const uint64_t cells = in ? static_cast<uint64_t>(in->rows()) * in->cols() : 0;
        // The message says its shape and carries its data: the two must agree.
        if (!data || cells != data->size())
        {
            out.resize(0, 0);
            return;
        }
        out.resize(static_cast<Eigen::Index>(in->rows()), static_cast<Eigen::Index>(in->cols()));
        ::flatbuffers::uoffset_t i = 0;
        for (Eigen::Index r = 0; r < out.rows(); ++r)
            for (Eigen::Index c = 0; c < out.cols(); ++c)
                out(r, c) = data->Get(i++);
    }

    // ── Image ──

    auto Converter<builtin_msgs::sensor_msgs::ImageS>::pack(::flatbuffers::FlatBufferBuilder& builder,
                                                    const builtin_msgs::sensor_msgs::ImageS& in) -> Stored
    {
        // The pixels are copied once, into the buffer being built.
        ::flatbuffers::Offset<::flatbuffers::Vector<uint8_t>> data = 0;
        if (const size_t bytes = in.sizeBytes())
            data = builder.CreateVector(static_cast<const uint8_t*>(in.data()), bytes);
        return builtin_msgs::sensor_msgs::fbs::CreateImage(builder, in.width(), in.height(), in.channels(),
                                             in.elementSize(), data);
    }

    void Converter<builtin_msgs::sensor_msgs::ImageS>::unpack(const Table* in, builtin_msgs::sensor_msgs::ImageS& out)
    {
        const auto* data = in ? in->data() : nullptr;
        if (!data || data->size() == 0)
        {
            out = builtin_msgs::sensor_msgs::ImageS();
            return;
        }
        // The message may come from another machine: assign() takes nothing
        // it says on trust, and leaves the image empty when its data is not
        // exactly what its shape calls for.
        out.assign(in->width(), in->height(), in->channels(), in->element_size(), data->data(), data->size());
    }
} // namespace lux::communication::codec::flatbuffers
