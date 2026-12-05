#include <lux/communication/codec/flatbuffers.hpp>
#include <lux/communication/codec/flatbuffers/builtin.hpp>

#include <mutex>

// Written when the library is built: a fingerprint of every schema file.
#include "fbs_fingerprints.h"

namespace lux::communication::codec
{
    namespace detail
    {
        ::flatbuffers::FlatBufferBuilder& flatbuffersBuilder()
        {
            thread_local ::flatbuffers::FlatBufferBuilder instance(1024);
            return instance;
        }

        /// The built-in messages that are generated from their structs
        /// (written when the build is configured: see CMakeLists.txt).
        void bindBuiltinFlatbuffersMessages();
    }

    void registerFlatbuffers()
    {
        static std::once_flag once;
        std::call_once(once, []
        {
            registerFormat(kFlatbuffers, "flatbuffers");

            detail::bindBuiltinFlatbuffersMessages();

            // And the one whose conversion is written by hand.
            bindFlatbuffers<builtin_msgs::sensor_msgs::ImageS>(
                "lux.communication.builtin_msgs.sensor_msgs.Image",
                fbs_fingerprint::lux_communication_builtin_msgs_sensor_msgs_image);
        });
    }
} // namespace lux::communication::codec
