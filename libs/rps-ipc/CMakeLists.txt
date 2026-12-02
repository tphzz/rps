add_library(rps-ipc STATIC 
    src/Connection.cpp
    src/StdioPipeConnection.cpp
)
target_include_directories(rps-ipc PUBLIC include)
target_link_libraries(rps-ipc PUBLIC rps-proto Boost::interprocess Boost::date_time PRIVATE rps_warnings)

if(RPS_BUILD_COORDINATOR_TESTS)
    add_executable(rps-ipc-tests
        tests/IpcTest.cpp
    )
    target_link_libraries(rps-ipc-tests
        PRIVATE
            rps-ipc
            rps_warnings
    )
    add_test(NAME rps-ipc-tests COMMAND rps-ipc-tests)
    set_tests_properties(rps-ipc-tests PROPERTIES TIMEOUT 60)
endif()
