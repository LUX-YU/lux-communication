#pragma once
/// What makes Node the only one who creates publishers and subscribers.
///
/// Their constructors have to be public — std::make_shared calls them — but
/// each asks for an EndpointKey, and only a Node can make one.

namespace lux::communication
{
    class Node;

    namespace detail
    {
        class EndpointKey
        {
            friend class lux::communication::Node;
            EndpointKey() = default;
        };
    }
}
