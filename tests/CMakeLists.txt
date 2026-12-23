set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests/bin")
set(src "${PROJECT_SOURCE_DIR}/src")
set(rootd "${src}/rootd")
set(receiver "${src}/receiver")
set(platform "${PROJECT_SOURCE_DIR}/platform")
set(host "${PROJECT_SOURCE_DIR}/host")
set(tools "${PROJECT_SOURCE_DIR}/tools")
set(lab "${tools}/lab")
include_directories("${CMAKE_CURRENT_SOURCE_DIR}" "${lab}" "${platform}"
    "${src}/common" "${rootd}" "${receiver}" "${src}/view" "${src}/plugin")

# Some tests perform setup inside assert(), including in Release builds.
function(allplay_test name)
    add_executable(test-${name} ${ARGN})
    target_compile_options(test-${name} PRIVATE -UNDEBUG -Wall -Wextra -Wpedantic)
    add_test(NAME ${name} COMMAND test-${name})
endfunction()

allplay_test(allplay-layout test_layout.cpp)
allplay_test(view-stats test_view_stats.c)
allplay_test(receiver-status test_receiver_status.cpp)
allplay_test(log-limit test_log_limit.c)
allplay_test(adapter-address test_adapter_address.cpp
    "${src}/common/adapter_address.c" "${src}/common/radio_snapshot.c")
target_compile_definitions(test-adapter-address PRIVATE ALLPLAY_ADAPTER_TEST)
target_link_libraries(test-adapter-address PRIVATE allplay_core)
allplay_test(hotspot test_hotspot.c "${src}/common/hotspot.c"
    "${src}/common/adapter_address.c" "${src}/common/radio_snapshot.c")
target_compile_definitions(test-hotspot PRIVATE ALLPLAY_ADAPTER_TEST)
allplay_test(hotspot-receiver test_hotspot_receiver.cpp "${platform}/posix/net_native.cpp")
target_compile_definitions(test-hotspot-receiver PRIVATE ALLPLAY_HOTSPOT)
target_link_libraries(test-hotspot-receiver PRIVATE allplay_core)
add_test(NAME receiver-check COMMAND carplay-allplay --check)
if(TARGET AllPlayView AND CMAKE_NM)
    add_test(NAME plugin-entry COMMAND "${CMAKE_NM}" -D --defined-only "$<TARGET_FILE:AllPlayView>")
    set_tests_properties(plugin-entry PROPERTIES PASS_REGULAR_EXPRESSION " T LoadPlugin[\r\n]")
endif()
foreach(name IN ITEMS video_pacing screen_timing)
    allplay_test(${name} test_${name}.cpp)
endforeach()

allplay_test(audio-route test_audio_route.cpp)
target_link_libraries(test-audio-route PRIVATE allplay_audio)
foreach(name IN ITEMS event-controls location route-guidance iap_tunnel tunnel_link
                      iap_projection iap_plist iap_event park_diagnostics park_classic park_session)
    string(REPLACE "-" "_" source "${name}")
    allplay_test(${name} test_${source}.cpp)
    target_link_libraries(test-${name} PRIVATE allplay_core)
endforeach()
pkg_check_modules(PARK_TEST_FORMAT REQUIRED IMPORTED_TARGET libavformat>=60 libavformat<61)
pkg_check_modules(PARK_TEST_CURL REQUIRED IMPORTED_TARGET libcurl>=7.85)
allplay_test(park_player test_park_player.cpp "${receiver}/park_player.cpp")
target_link_libraries(test-park_player PRIVATE PkgConfig::PARK_TEST_FORMAT PkgConfig::MEDIA PkgConfig::PLAYBACK Threads::Threads)
add_library(park_test_transport STATIC "${receiver}/park_proxy.cpp")
target_link_libraries(park_test_transport PUBLIC allplay_core PkgConfig::PARK_TEST_CURL OpenSSL::SSL)
allplay_test(park_routes test_park_routes.cpp)
add_library(dlna_test_services STATIC "${receiver}/dlna_renderer.cpp"
    "${receiver}/dlna_http.cpp" "${receiver}/dlna_ssdp.cpp")
target_link_libraries(dlna_test_services PUBLIC park_test_transport EXPAT::EXPAT Threads::Threads)
foreach(name IN ITEMS dlna_renderer dlna_http dlna_ssdp)
    allplay_test(${name} test_${name}.cpp)
    target_link_libraries(test-${name} PRIVATE dlna_test_services)
endforeach()
allplay_test(park_proxy test_park_proxy.cpp)
target_link_libraries(test-park_proxy PRIVATE park_test_transport)
target_link_libraries(test-park_session PRIVATE park_test_transport)
allplay_test(park_http test_park_http.cpp "${receiver}/park_http.cpp")
target_link_libraries(test-park_http PRIVATE park_test_transport PkgConfig::MEDIA)
if(ALLPLAY_USE_SYSTEM_MEDIA)
    target_link_libraries(test-park_http PRIVATE PkgConfig::PARK_TEST_FORMAT)
else()
    find_package(ZLIB REQUIRED)
    target_link_libraries(test-park_http PRIVATE "${ALLPLAY_PARK_AVFORMAT}" PkgConfig::MEDIA
        OpenSSL::SSL OpenSSL::Crypto ZLIB::ZLIB)
endif()
target_sources(test-iap_projection PRIVATE "${platform}/posix/net_native.cpp")
set_tests_properties(route-guidance PROPERTIES FAIL_REGULAR_EXPRESSION "\\[RGI\\]|amap_trace=")

# Build stateful components against temporary files and isolated buses.
allplay_test(rootd-adapter test_rootd_adapter.cpp)
target_link_libraries(test-rootd-adapter PRIVATE rootd-adapter)
target_link_options(test-rootd-adapter PRIVATE -Wl,--wrap=socket -Wl,--wrap=bind -Wl,--wrap=write)
allplay_test(rootd-wifi test_rootd_wifi.c "${rootd}/rootd_wifi.c")
target_compile_definitions(test-rootd-wifi PRIVATE ROOTD_WIFI_TEST=1)
target_link_options(test-rootd-wifi PRIVATE -Wl,--wrap=stat -Wl,--wrap=ioctl
    -Wl,--wrap=getifaddrs -Wl,--wrap=freeifaddrs)
target_link_libraries(test-rootd-wifi PRIVATE adapter_address)
allplay_test(rootd-firewall test_rootd_firewall.c "${rootd}/rootd_firewall.c")
target_compile_definitions(test-rootd-firewall PRIVATE ROOTD_FIREWALL_TEST=1)
target_link_libraries(test-rootd-firewall PRIVATE adapter_address)
allplay_test(rootd-restore test_rootd_restore.c "${rootd}/rootd_restore.c")
target_compile_definitions(test-rootd-restore PRIVATE ALLPLAY_RESTORE_TEST=1)
target_link_libraries(test-rootd-restore PRIVATE OpenSSL::Crypto)
allplay_test(rootd-input-peers test_rootd_input_peers.c "${rootd}/rootd_input_peers.c")
target_compile_definitions(test-rootd-input-peers PRIVATE ALLPLAY_PEERS_TEST=1)
allplay_test(rootd-state test_rootd_state.c "${rootd}/rootd_state.c")
target_compile_definitions(test-rootd-state PRIVATE ROOTD_STATE_TEST=1)
allplay_test(rootd-iap2 test_rootd_iap2.cpp)
target_link_libraries(test-rootd-iap2 PRIVATE rootd-iap2)
allplay_test(rootd-control test_rootd_control.c "${rootd}/rootd_control.c")
target_link_libraries(test-rootd-control PRIVATE rootd-devices Threads::Threads)
allplay_test(rootd-devices test_rootd_devices.c)
target_link_libraries(test-rootd-devices PRIVATE rootd-devices)

add_library(vehicle_inputs_test STATIC "${receiver}/vehicle_inputs.cpp"
    "${src}/common/vehicle_link.cpp" "${src}/common/vehicle_bus.cpp")
target_compile_definitions(vehicle_inputs_test PRIVATE ALLPLAY_INPUTS_TEST=1)
target_compile_options(vehicle_inputs_test PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(vehicle_inputs_test PUBLIC allplay_core PkgConfig::DBUS
    Threads::Threads OpenSSL::Crypto)
add_executable(test-vehicle-inputs test_vehicle_inputs.cpp)
target_link_libraries(test-vehicle-inputs PRIVATE vehicle_inputs_test)
add_executable(test-rootd-adapter-bus test_rootd_adapter_bus.cpp)
target_link_libraries(test-rootd-adapter-bus PRIVATE rootd-adapter Threads::Threads)
add_executable(test-rootd-profile test_rootd_profile.cpp "${rootd}/rootd_profile.c"
    "${rootd}/rootd_pairing.c" "${rootd}/rootd_reconnect.c")
target_link_libraries(test-rootd-profile PRIVATE rootd-devices Threads::Threads)
foreach(name IN ITEMS pairing discovery bluetooth reconnect)
    add_executable(test-rootd-${name} test_rootd_${name}.cpp)
    target_link_libraries(test-rootd-${name} PRIVATE rootd-bluetooth)
endforeach()
find_program(DBUS_RUN_SESSION dbus-run-session)
if(DBUS_RUN_SESSION)
    add_test(NAME vehicle-inputs COMMAND "${DBUS_RUN_SESSION}" -- $<TARGET_FILE:test-vehicle-inputs>)
    foreach(name IN ITEMS rootd-adapter-bus rootd-profile rootd-pairing rootd-discovery rootd-bluetooth rootd-reconnect)
        add_test(NAME ${name} COMMAND "${DBUS_RUN_SESSION}" --
                 "$<TARGET_FILE:test-${name}>" --private-bus)
    endforeach()
else()
    message(WARNING "dbus-run-session unavailable, skipping the seven private bus tests")
endif()

# Integration helpers need a sample stream, display or a separate test driver.
add_executable(fake_phone "${tools}/fake_phone.cpp")
target_link_libraries(fake_phone PRIVATE allplay_core PkgConfig::OPUS)
add_executable(carplay-demo "${lab}/carplay_demo.c")
target_link_libraries(carplay-demo PRIVATE PkgConfig::CAIRO m)
add_executable(test-microphone test_microphone.cpp "${receiver}/microphone.cpp"
    "${platform}/posix/net_native.cpp")
target_link_libraries(test-microphone PRIVATE allplay_core PkgConfig::PLAYBACK)
add_executable(test-vehicle-phone test_vehicle_phone.cpp "${platform}/posix/net_native.cpp")
target_link_libraries(test-vehicle-phone PRIVATE vehicle_inputs_test)
add_executable(test-native-video EXCLUDE_FROM_ALL test_native_video.cpp)
target_link_libraries(test-native-video PRIVATE native_video)

add_executable(test-receiver-touch "${platform}/posix/net_loopback.cpp"
    "${receiver}/receiver.cpp" "${receiver}/microphone.cpp")
target_compile_definitions(test-receiver-touch PRIVATE ALLPLAY_RECEIVER_TOUCH_TEST)
target_link_libraries(test-receiver-touch PRIVATE app_icon allplay_audio vehicle_inputs native_video
    PkgConfig::CAIRO PkgConfig::PLAYBACK)

# Legacy test target, kept outside the production output directory.
add_custom_target(airplay-rx-test
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
    COMMAND "${CMAKE_COMMAND}" -E create_symlink "$<TARGET_FILE:carplay-allplay>"
            "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/airplay-rx-test"
    DEPENDS carplay-allplay VERBATIM)

# Pick the software decoder before the native VA-API headers for lab receivers.
add_executable(allplay-loopback "${lab}/receiver_lab.cpp" "${platform}/posix/net_loopback.cpp"
    "${host}/software/media/ffmpeg_decoder.cpp")
target_include_directories(allplay-loopback BEFORE PRIVATE "${host}/software" "${host}")
target_link_libraries(allplay-loopback PRIVATE allplay_audio PkgConfig::MEDIA PkgConfig::CAIRO)

find_package(PNG REQUIRED)
add_executable(test-allplay-x11 test_allplay_x11.c)
target_link_libraries(test-allplay-x11 PRIVATE Xcomposite X11 PNG::PNG)
add_executable(test-allplay-present test_allplay_present.c)
target_link_libraries(test-allplay-present PRIVATE Xcomposite X11)
find_library(XDAMAGE_LIBRARY NAMES Xdamage libXdamage.so.1)
if(XDAMAGE_LIBRARY)
    target_compile_definitions(test-allplay-present PRIVATE HAVE_XDAMAGE)
    target_link_libraries(test-allplay-present PRIVATE "${XDAMAGE_LIBRARY}")
endif()
foreach(target IN ITEMS allplay-loopback carplay-demo fake_phone test-microphone
                        test-native-video test-receiver-touch test-allplay-x11 test-allplay-present)
    target_compile_options(${target} PRIVATE -Wall -Wextra)
endforeach()

# Standalone protocol and connectivity diagnostics.
add_executable(test-allplay-iap2 EXCLUDE_FROM_ALL "${tools}/iap2_test.cpp")
target_link_libraries(test-allplay-iap2 PRIVATE allplay_core)
add_executable(test-allplay-hotspot EXCLUDE_FROM_ALL test_allplay_hotspot.c)
target_compile_options(test-allplay-hotspot PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(test-allplay-hotspot PRIVATE adapter_address)
add_executable(iap2-fd-test EXCLUDE_FROM_ALL "${lab}/iap2_fd_test.cpp")
target_compile_options(iap2-fd-test PRIVATE -Wall -Wextra)
target_link_libraries(iap2-fd-test PRIVATE allplay_core)
