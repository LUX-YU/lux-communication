#pragma once
#include <cstdint>
#include <chrono>

#include <lux/communication/Reach.hpp>
#include <lux/communication/platform/Ipv4.hpp>

namespace lux::communication
{
    /// Options when creating a Node.
    struct NodeOptions
    {
        /// How far this node's publishers and subscribers may reach.
        /// The default talks to everything on this machine and opens no sockets.
        Reach reach = Reach::Machine;

        /// Where the node's network traffic goes (Reach::Network only).
        struct Network
        {
            /// The local address the node's sockets use.  Its publishers and
            /// subscribers listen and receive on it, and discovery sends and
            /// joins the multicast group through its interface.
            ///
            /// Any (the default): every interface for listening and receiving,
            /// the system's choice for multicast.  Name one on a machine with
            /// several networks (Wi-Fi and Ethernet, say) to choose which one
            /// other machines are found and reached on.
            ///
            /// Loopback (127.0.0.1): nothing outside this machine; no firewall
            /// asks.  Then no multicast is used where processes of this machine
            /// find each other anyway (the shared-memory registry).
            platform::Ipv4Address local_address;

            /// The multicast group and port discovery packets travel on.  Nodes
            /// that are to find each other use the same.  The first node of a
            /// process (and domain) to go on the network sets them for all.
            platform::Ipv4Address discovery_group{239, 255, 0, 1};
            uint16_t              discovery_port = 30000;

            /// Reach the other processes of this machine over the network too,
            /// as other machines are, instead of through shared memory.  For
            /// testing the network path on one machine: every node of the test,
            /// in every process, sets it.
            bool same_machine_over_network = false;

            /// The UDP port publishers on other machines send the node's
            /// subscribers their datagrams on: one socket for all of them.
            /// 0 = any free port; the one in use is announced either way.
            uint16_t udp_port = 0;
            /// Its receive buffer, in bytes (SO_RCVBUF); 0 = the library's
            /// default, 4 MiB (as far as the system allows).  Datagrams that
            /// arrive while it is full are lost.
            uint32_t udp_receive_buffer = 0;

            /// Heartbeat on each TCP connection between this node's publishers
            /// and their subscribers on other machines: a publisher pings this
            /// often (0 = never), and drops a subscriber that shows no sign of
            /// life for heartbeat_timeout.
            std::chrono::milliseconds heartbeat_interval{1000};
            std::chrono::milliseconds heartbeat_timeout{3000};

            /// The network path between the processes of this machine, without
            /// opening anything to the outside.
            static Network loopbackForTesting()
            {
                Network n;
                n.local_address = platform::Ipv4Address::loopback();
                n.same_machine_over_network = true;
                return n;
            }
        };
        Network network;

        /// Shared memory between the processes of this machine (Reach::Machine).
        struct SharedMemory
        {
            /// How often a ring is looked at whose writer cannot wake the node's
            /// IO thread (at least every millisecond: what the reactor's wait
            /// can do).  Normally none is: the thread sleeps until woken.
            std::chrono::microseconds poll_interval{100};
        };
        SharedMemory shm;
    };
} // namespace lux::communication
