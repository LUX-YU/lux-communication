find_package(lux-cxx		 REQUIRED COMPONENTS concurrent compile_time algorithm)

set(LUX_COMMUNICATION_NODE_SRC
	${CMAKE_CURRENT_SOURCE_DIR}/src/Domain.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/TopicBase.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/CallbackGroup.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/ExecutorBase.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/ExecutorCore.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/executor/SingleThreadedExecutor.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/executor/MultiThreadedExecutor.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/executor/TimeOrderedExecutor.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/executor/SeqOrderedExecutor.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/PublisherBase.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/PublisherShm.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/PublisherNet.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/SubscriberBase.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/discovery/ShmRegistry.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/discovery/MulticastAnnouncer.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/discovery/DiscoveryService.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/discovery/DiscoveryListeners.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/discovery/DiscoveryMachineSide.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/discovery/DiscoveryNetworkSide.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/discovery/DiscoveryOwnEndpoints.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/transport/ShmRingWriter.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/transport/ShmRingReader.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/transport/ShmDataPool.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/transport/ShmWake.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/transport/ShmReclaim.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/transport/FragmentAssembler.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/transport/UdpTransportWriter.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/transport/UdpTransportReader.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/transport/TcpTransportWriter.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/transport/TcpTransportReader.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/IoThread.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/Inbox.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/Node.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/PeerMatching.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/DiscoveryBinding.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/TokenBucket.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/platform/NetSocket.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/platform/WaitOnWord.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/EventCount.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/Diagnostics.cpp
)

if(WIN32)
	LIST(APPEND LUX_COMMUNICATION_NODE_SRC
		${CMAKE_CURRENT_SOURCE_DIR}/src/platform/PlatformDefsWin.cpp
		${CMAKE_CURRENT_SOURCE_DIR}/src/platform/SharedMemoryWin.cpp
		${CMAKE_CURRENT_SOURCE_DIR}/src/discovery/RegistryNotifyWin.cpp
		${CMAKE_CURRENT_SOURCE_DIR}/src/transport/IoReactorWin.cpp
	)
else()
	LIST(APPEND LUX_COMMUNICATION_NODE_SRC
		${CMAKE_CURRENT_SOURCE_DIR}/src/platform/PlatformDefsPosix.cpp
		${CMAKE_CURRENT_SOURCE_DIR}/src/discovery/RegistryNotifyPosix.cpp
		${CMAKE_CURRENT_SOURCE_DIR}/src/transport/IoReactorPosix.cpp
	)
	if(ANDROID)
		# bionic has no shm_open/shm_unlink — SHM transport stubbed out.
		LIST(APPEND LUX_COMMUNICATION_NODE_SRC
			${CMAKE_CURRENT_SOURCE_DIR}/src/platform/SharedMemoryAndroid.cpp
		)
	else()
		LIST(APPEND LUX_COMMUNICATION_NODE_SRC
			${CMAKE_CURRENT_SOURCE_DIR}/src/platform/SharedMemoryPosix.cpp
		)
	endif()
endif()

add_component(
	COMPONENT_NAME	node
	NAMESPACE		lux::communication
	SOURCE_FILES	${LUX_COMMUNICATION_NODE_SRC}
)

component_include_directories(
	node
	BUILD_TIME_EXPORT
		${CMAKE_CURRENT_SOURCE_DIR}/include
		${LUX_GENERATE_HEADER_DIR}
	PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/pinclude
	INSTALL_TIME
        include
)

target_link_libraries(
        node
        PUBLIC
        lux::cxx::concurrent
        lux::cxx::compile_time
        lux::cxx::algorithm
)

if(WIN32)
	target_link_libraries(node PRIVATE ws2_32)
elseif(NOT ANDROID)
	# bionic folds librt into libc; only desktop Linux needs the explicit link.
	target_link_libraries(node PRIVATE rt)
endif()

# codec: the interface messages are encoded through.  The wire formats are
# implementations of it that a program registers; this library links none.
component_add_internal_dependencies(
    node
    lux::communication::codec
    lux::communication::message
)

# cameron314/concurrentqueue: the queue behind executors and subscribers.  It
# appears in public headers, so whoever uses the library needs it as well.
find_package(concurrentqueue CONFIG QUIET)
if(concurrentqueue_FOUND)
	set(CONCURRENT_QUEUE concurrentqueue::concurrentqueue)
	set(CONCURRENT_QUEUE_DEPENDS "find_package(concurrentqueue CONFIG REQUIRED)")
else()
	# vcpkg's name for it
	find_package(unofficial-concurrentqueue CONFIG REQUIRED)
	set(CONCURRENT_QUEUE unofficial::concurrentqueue::concurrentqueue)
	set(CONCURRENT_QUEUE_DEPENDS "find_package(unofficial-concurrentqueue CONFIG REQUIRED)")
endif()

target_link_libraries(
	node
	PUBLIC
	${CONCURRENT_QUEUE}
)

component_add_transitive_commands(
	node
	"find_package(lux-cxx REQUIRED COMPONENTS concurrent compile_time algorithm)"
	"${CONCURRENT_QUEUE_DEPENDS}"
)

target_compile_definitions(
	node
	PRIVATE
	LUX_COMMUNICATION_LIBRARY
)

set(ENABLE_NODE_TEST TRUE CACHE BOOL "Enable node test")
if(ENABLE_NODE_TEST)
	add_subdirectory(test)
endif()
