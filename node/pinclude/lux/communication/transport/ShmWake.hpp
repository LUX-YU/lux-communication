#pragma once
/// Waking a thread of another process.
///
/// A node reads all its rings on one thread (its IO thread), so
/// that thread cannot sleep on any one ring.  It sleeps in its reactor, with
/// the source() of a ShmWakeReceiver among what the reactor waits on; it
/// leaves the receiver's name in every ring it reads, and the writer of each
/// ring opens a ShmWakeSender for that name and uses it after writing.
///
/// Nothing is lost between "I am about to sleep" and "I wrote something",
/// and a writer pays for a system call only when the reader really sleeps:
///
///     reader:  prepare();  look at the rings once more;  sleep in the reactor;  cancel()
///     writer:  publish the slot (seq_cst store of write_seq);  wakeIfSleeping()
///
/// Each side writes its own word and then reads the other's, ordered by a
/// full barrier (the reader's, in prepare()) or by seq_cst operations (the
/// writer's store and the load in wakeIfSleeping()), so at least one of them
/// sees the other.
///
/// What makes the reactor return: on Linux a datagram socket next to the page
/// (the writer sends it a byte), on Windows a named auto-reset event (the
/// writer sets it).

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

#include <lux/communication/platform/SharedMemory.hpp>
#include <lux/communication/transport/IoReactor.hpp>
#include <lux/communication/visibility.h>

namespace lux::communication::platform
{
    class SharedMemorySegment;
}

namespace lux::communication::transport
{
    /// The word a sleeper shares with those who wake it.
    struct WakeWords
    {
        std::atomic<uint32_t> sleeping{0}; ///< 1 while the owner sleeps, or is about to
    };

    /// The sleeping side.  Used by one thread.
    class LUX_COMMUNICATION_PUBLIC ShmWakeReceiver
    {
    public:
        /// @p shared: make it reachable from other processes.  Without that,
        /// or when it cannot be set up, nobody outside this process wakes the
        /// thread, name() is empty and source() is IoReactor::kNoSource.
        explicit ShmWakeReceiver(bool shared);
        ~ShmWakeReceiver();

        ShmWakeReceiver(const ShmWakeReceiver&)            = delete;
        ShmWakeReceiver& operator=(const ShmWakeReceiver&) = delete;

        /// What a ShmWakeSender opens to reach us; empty when nobody outside
        /// this process can.
        const std::string& name() const { return name_; }

        /// For the reactor to wait on (IoReactor::addSource()).
        IoReactor::Source source() const { return source_; }

        /// Say that we are about to sleep.  Then look for work once more,
        /// sleep (in the reactor) or not, and cancel() either way.
        void prepare();
        void cancel();

        /// Take what woke us out of the source (the reactor's callback for it).
        void drain();

    private:
        WakeWords                      local_;
        WakeWords*                     words_  = &local_;
        std::unique_ptr<platform::SharedMemorySegment> page_;
        std::string                    name_;
        IoReactor::Source              source_ = IoReactor::kNoSource;
        std::string                    socket_path_; ///< Linux: what is unlinked again
    };

    /// The waking side, in another process (or this one).
    class LUX_COMMUNICATION_PUBLIC ShmWakeSender
    {
    public:
        /// Null when @p name cannot be opened: it is not a wake channel's
        /// name, its owner is gone, or the platform object is out of reach.
        static std::unique_ptr<ShmWakeSender> open(const std::string& name);
        ~ShmWakeSender();

        ShmWakeSender(const ShmWakeSender&)            = delete;
        ShmWakeSender& operator=(const ShmWakeSender&) = delete;

        /// Wake the receiver if it sleeps or is about to.  The caller has
        /// put a full memory barrier between its own write and this call.
        void wakeIfSleeping();

    private:
        ShmWakeSender() = default;

        std::unique_ptr<platform::SharedMemorySegment> page_;
        WakeWords*                     words_  = nullptr;
        IoReactor::Source              target_ = IoReactor::kNoSource;
    };
}
