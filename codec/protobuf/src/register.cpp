#include <lux/communication/codec/protobuf.hpp>
#include <lux/communication/codec/protobuf/builtin.hpp>

#include <mutex>

namespace lux::communication::codec
{
    namespace detail
    {
        /// The built-in messages that are generated from their structs
        /// (written when the build is configured: see CMakeLists.txt).
        void bindBuiltinProtobufMessages();
    }

    void registerProtobuf()
    {
        static std::once_flag once;
        std::call_once(once, []
        {
            registerFormat(kProtobuf, "protobuf");

            detail::bindBuiltinProtobufMessages();

            // And the one whose conversion is written by hand.
            bindProtobuf<builtin_msgs::sensor_msgs::ImageS>("lux.communication.builtin_msgs.sensor_msgs.Image");
        });
    }
} // namespace lux::communication::codec
