add_library(rps-engine STATIC
    src/ScanEngine.cpp
    src/ProcessPool.cpp
    src/ConsoleScanObserver.cpp
    src/db/DatabaseManager.cpp
)

target_include_directories(rps-engine
    PUBLIC include
)

target_link_libraries(rps-engine
    PUBLIC
        rps-core
        rps-ipc
        Boost::filesystem
        SQLite3::SQLite3
    PRIVATE
        rps_warnings
        Boost::crc
        Boost::process
        Boost::interprocess
        Boost::uuid
        Boost::dll
)

if(WIN32)
    target_link_libraries(rps-engine PUBLIC ws2_32)
endif()

if(RPS_BUILD_COORDINATOR_TESTS)
    add_executable(rps-engine-tests
        tests/DatabaseManagerTest.cpp
    )
    target_link_libraries(rps-engine-tests
        PRIVATE
            rps-engine
            rps_warnings
    )
    add_test(NAME rps-engine-tests COMMAND rps-engine-tests)
    set_tests_properties(rps-engine-tests PROPERTIES TIMEOUT 60)
endif()
