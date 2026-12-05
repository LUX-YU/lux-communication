#pragma once
/// The concurrent queue behind executors and subscribers, and the semaphore
/// that comes with it: cameron314/concurrentqueue, which the library
/// requires.  Its headers are installed under different paths by different
/// packagers; this finds them.

#if __has_include(<moodycamel/concurrentqueue.h>)
#   include <moodycamel/concurrentqueue.h>
#   include <moodycamel/lightweightsemaphore.h>
#elif __has_include(<concurrentqueue/moodycamel/concurrentqueue.h>)
#   include <concurrentqueue/moodycamel/concurrentqueue.h>
#   include <concurrentqueue/moodycamel/lightweightsemaphore.h>
#elif __has_include(<concurrentqueue/concurrentqueue.h>)
#   include <concurrentqueue/concurrentqueue.h>
#   include <concurrentqueue/lightweightsemaphore.h>
#else
#   error "lux-communication needs cameron314/concurrentqueue (find_package(concurrentqueue))"
#endif
