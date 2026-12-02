add_library(rps-audio STATIC
    src/SharedAudioRing.cpp
    src/Sdl3AudioDevice.cpp
    src/AudioDeviceFactory.cpp
)
target_include_directories(rps-audio PUBLIC include)
find_package(SDL3 REQUIRED)
find_package(spdlog REQUIRED)
target_link_libraries(rps-audio
    PUBLIC
        Boost::interprocess
        SDL3::SDL3
    PRIVATE
        rps_warnings
        spdlog::spdlog
)

if(RPS_BUILD_COORDINATOR_TESTS)
    add_executable(rps-audio-tests
        tests/SharedAudioRingTest.cpp
    )
    target_link_libraries(rps-audio-tests
        PRIVATE
            rps-audio
            rps_warnings
    )
    add_test(NAME rps-audio-tests COMMAND rps-audio-tests)
    set_tests_properties(rps-audio-tests PROPERTIES TIMEOUT 60)
endif()
