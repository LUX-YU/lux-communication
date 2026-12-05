#pragma once
/// Eigen's matrices and quaternions as members of a message struct (see
/// native.hpp): one of a fixed size holds its coefficients in itself and
/// crosses as its bytes; a dynamic one is written as its shape and its
/// coefficients.
///
/// A generated *.meta.h includes this when a field of its struct is one.
/// Messages without such members need neither this header nor Eigen.

#include <cstddef>
#include <cstdint>
#include <limits>
#include <type_traits>

#include <Eigen/Core>
#include <Eigen/Geometry>

#include "lux/communication/message/native.hpp"

namespace lux::communication::message::native
{
    template <typename S, int R, int C, int O, int MR, int MC>
    struct Leaf<Eigen::Matrix<S, R, C, O, MR, MC>>
    {
        using T = Eigen::Matrix<S, R, C, O, MR, MC>;

        static constexpr bool bitwise = R != Eigen::Dynamic && C != Eigen::Dynamic && std::is_arithmetic_v<S>;
        static constexpr bool reads_into_used = true; // get() sets the shape and every coefficient

        static size_t size(const T& value)
        {
            return 2 * sizeof(uint64_t) + static_cast<size_t>(value.size()) * sizeof(typename T::Scalar);
        }

        static void put(Writer& w, const T& value)
        {
            w.count(static_cast<uint64_t>(value.rows()));
            w.count(static_cast<uint64_t>(value.cols()));
            w.bytes(static_cast<const void*>(value.data()),
                    static_cast<size_t>(value.size()) * sizeof(typename T::Scalar));
        }

        /// Its shape (one of a fixed size is bitwise).
        static constexpr size_t least() { return 2 * sizeof(uint64_t); }

        static void get(Reader& r, T& value)
        {
            using Scalar = typename T::Scalar;
            const uint64_t rows = r.count();
            const uint64_t cols = r.count();
            if (!r.ok)
                return;
            // The shape must be one this type can have, and the
            // coefficients must all be there.
            const bool rows_fit = T::RowsAtCompileTime == Eigen::Dynamic ||
                                  rows == static_cast<uint64_t>(T::RowsAtCompileTime);
            const bool cols_fit = T::ColsAtCompileTime == Eigen::Dynamic ||
                                  cols == static_cast<uint64_t>(T::ColsAtCompileTime);
            // Each count must be one an Eigen::Index holds (with no rows,
            // 2^63 columns would ask for no values, and come out negative).
            constexpr uint64_t index_max = static_cast<uint64_t>(std::numeric_limits<Eigen::Index>::max());
            const uint64_t most = r.left() / sizeof(Scalar);
            if (!rows_fit || !cols_fit || rows > index_max || cols > index_max || (cols != 0 && rows > most / cols))
                return r.fail();
            value.resize(static_cast<Eigen::Index>(rows), static_cast<Eigen::Index>(cols));
            r.bytes(static_cast<void*>(value.data()), static_cast<size_t>(rows * cols) * sizeof(Scalar));
        }

        static void describe(Hasher& h)
        {
            h.mix('M');
            h.mix(static_cast<uint64_t>(T::RowsAtCompileTime + 2));
            h.mix(static_cast<uint64_t>(T::ColsAtCompileTime + 2));
            h.mix(static_cast<uint64_t>(T::Options));
            h.mix(std::is_floating_point_v<typename T::Scalar> ? 'f' : 'i');
            h.mix(sizeof(typename T::Scalar));
            h.mix(sizeof(T));
        }
    };

    /// Always its four coefficients: nothing but its description is needed.
    template <typename S, int O>
    struct Leaf<Eigen::Quaternion<S, O>>
    {
        using T = Eigen::Quaternion<S, O>;

        static constexpr bool bitwise = std::is_arithmetic_v<S>;
        static constexpr bool reads_into_used = true;

        static void describe(Hasher& h)
        {
            h.mix('Q');
            h.mix(sizeof(typename T::Scalar));
            h.mix(sizeof(T));
        }
    };
} // namespace lux::communication::message::native
