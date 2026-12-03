add_library(rps-coordinator STATIC
    src/ChannelFormat.cpp
    src/GraphNode.cpp
    src/Graph.cpp
    src/LatencyCalculator.cpp
    src/PdcInserter.cpp
    src/GraphSerializer.cpp
    src/AudioBuffer.cpp
    src/GraphExecutor.cpp
    src/GraphWorkerMain.cpp
    src/GraphSlicer.cpp
    src/Coordinator.cpp
    src/ProcessSlice.cpp
)
target_include_directories(rps-coordinator PUBLIC include)
find_package(spdlog REQUIRED)
target_link_libraries(rps-coordinator
    PUBLIC
        Boost::json
        rps-audio
        rps-gui
        rps-core
    PRIVATE
        rps_warnings
        spdlog::spdlog
        Boost::program_options
        Boost::filesystem
        Boost::uuid
)

# ---------------------------------------------------------------------------
# Unit tests
# ---------------------------------------------------------------------------
option(RPS_BUILD_COORDINATOR_TESTS "Build rps-coordinator unit tests" ON)
if(RPS_BUILD_COORDINATOR_TESTS)
    add_executable(rps-coordinator-tests
        tests/ChannelFormatTest.cpp
        tests/GraphTest.cpp
        tests/LatencyTest.cpp
        tests/PdcTest.cpp
        tests/GraphSerializerTest.cpp
        tests/AudioBufferTest.cpp
        tests/GraphExecutorTest.cpp
        tests/CpuTopologyTest.cpp
        tests/GraphSlicerTest.cpp
        tests/CoordinatorTest.cpp
        tests/TestMain.cpp
    )
    target_link_libraries(rps-coordinator-tests
        PRIVATE
            rps-coordinator
            rps_warnings
            spdlog::spdlog
    )
    target_include_directories(rps-coordinator-tests PRIVATE include)
    # https://cmake.org/cmake/help/v3.25/command/add_test.html
    add_test(NAME rps-coordinator-tests COMMAND rps-coordinator-tests)
    set_tests_properties(rps-coordinator-tests PROPERTIES TIMEOUT 120)

    # Standalone latency/hop benchmark (compiled to prevent bit-rot, not registered in CTest)
    add_executable(rps-audio-hop-bench
        tests/AudioHopBenchmark.cpp
    )
    target_link_libraries(rps-audio-hop-bench
        PRIVATE
            rps-coordinator
            rps_warnings
            spdlog::spdlog
    )
    target_include_directories(rps-audio-hop-bench PRIVATE include)
endif()
