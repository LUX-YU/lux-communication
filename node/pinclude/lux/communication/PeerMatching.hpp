#pragma once
/// PeerMatching — whether and how this endpoint connects to a peer it heard
/// of: the message type, the transport, the address, the encoding.  Used by
/// DiscoveryBinding for every peer, before any of it is connected.

#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <lux/communication/ChannelKind.hpp>
#include <lux/communication/codec/Codec.hpp>
#include <lux/communication/NodeOptions.hpp>
#include <lux/communication/Reach.hpp>
#include <lux/communication/Report.hpp>
#include <lux/communication/discovery/TopicEndpoint.hpp>
#include <lux/communication/platform/Ipv4.hpp>
#include <lux/communication/platform/Process.hpp>
#include <lux/communication/visibility.h>

namespace lux::communication {

/// What the local endpoint brings to choosing a transport to a peer.
struct LocalSide
{
    /// This process's machine (DiscoveryService::machine()).
    discovery::MachineId machine;
    /// How far the local endpoint may reach.
    Reach reach = Reach::Process;
    /// Its node's network settings.
    NodeOptions::Network network;
};

/// The transport for talking to @p remote from @p local, or nullopt when it
/// is out of reach.
///
///   same process        → Intra  (shared_ptr zero-copy; always available)
///   same machine        → Shm    (needs Reach::Machine; Net instead with
///                                 NodeOptions::Network::same_machine_over_network)
///   different machine   → Net    (needs Reach::Network on both sides: a
///                                 port announced, or TopicEndpoint::networked)
inline std::optional<ChannelKind> selectTransport(const discovery::TopicEndpoint& remote,
                                                  const LocalSide& local)
{
    const bool same_host = remote.id.machine == local.machine;

    if (same_host && remote.id.process == platform::currentProcess())
        return ChannelKind::Intra;

    const bool networked = local.reach >= Reach::Network && (remote.net_port != 0 || remote.networked);

    if (same_host)
    {
        if (networked && local.network.same_machine_over_network)
            return ChannelKind::Net;
        if (local.reach >= Reach::Machine)
            return ChannelKind::Shm;
        return std::nullopt;
    }

    if (networked)
        return ChannelKind::Net;

    return std::nullopt;
}

/// Where @p remote's network transport is reached from @p local, if it has
/// one: the address its announcement came from, or — on this machine, where
/// endpoints are found through shared memory — the address the nodes of this
/// machine listen on (loopback when they listen on every interface).
inline std::optional<platform::Ipv4Endpoint> netAddressOf(const discovery::TopicEndpoint& remote,
                                                          const LocalSide& local)
{
    if (remote.net_port == 0)
        return std::nullopt;
    if (remote.id.machine == local.machine)
    {
        const platform::Ipv4Address here = local.network.local_address.isAny()
                                               ? platform::Ipv4Address::loopback()
                                               : local.network.local_address;
        return platform::Ipv4Endpoint{here, remote.net_port};
    }
    if (remote.net_address.isAny())
        return std::nullopt; // not from an announcement
    return platform::Ipv4Endpoint{remote.net_address, remote.net_port};
}

namespace detail {

/// What an endpoint offers of the codecs its message type has: all of them,
/// or — when the endpoint's options name formats (@p wanted) — those, in
/// that order.  Never more than codec::kMaxEncodings, which is what an
/// announcement holds.
/// What it leaves out is reported, about @p about.
LUX_COMMUNICATION_PUBLIC std::vector<codec::Codec> offeredCodecs(
    About about, std::vector<codec::Codec> available, const std::vector<codec::Format>& wanted);

/// The ids of @p codecs, as an endpoint announces them.
LUX_COMMUNICATION_PUBLIC std::array<uint64_t, codec::kMaxEncodings> announcedEncodings(
    std::span<const codec::Codec> codecs);

} // namespace detail

/// "the publisher in process 1234 on host", for messages about @p peer.
LUX_COMMUNICATION_PUBLIC std::string describePeer(const discovery::TopicEndpoint& peer);

/// Whether a peer on our topic carries our message type.
///
/// Endpoints only connect when their type hashes match: a message is
/// reinterpreted by the receiver, so two processes that disagree about the
/// type must not exchange it.  A mismatch is not an error to recover from —
/// the peer is simply never connected — but it is reported (about @p report,
/// when given) because the usual symptom is otherwise a silent "nothing arrives".
inline bool acceptPeerType(uint64_t my_type_hash, std::string_view my_type_name,
                           const discovery::TopicEndpoint& peer, const detail::About* report = nullptr)
{
    if (peer.type_hash == my_type_hash)
        return true;

    if (report)
    {
        std::string why = describePeer(peer) + "; ours: ";
        why += my_type_name;
        why += ", theirs: ";
        why += peer.type_name.empty() ? "(name unknown)" : peer.type_name;
        detail::report(DiagnosticCode::TypeMismatch, *report, why);
    }
    return false;
}

/// The encoding this endpoint, which announced @p mine, and @p peer use
/// between them over a transport of @p kind — codec::choose, with whichever
/// of the two publishes as the publisher.  None when they share none: then
/// the peer is not connected, which is reported (about @p report, when given)
/// with what each side has.
LUX_COMMUNICATION_PUBLIC codec::EncodingId agreeEncoding(
    std::span<const uint64_t> mine, const discovery::TopicEndpoint& peer, ChannelKind kind,
    const detail::About* report = nullptr);

} // namespace lux::communication
