set(platform "${PROJECT_SOURCE_DIR}/platform")
set(host "${PROJECT_SOURCE_DIR}/host")

add_library(vehicle_inputs STATIC vehicle_inputs.cpp ../common/vehicle_link.cpp ../common/vehicle_bus.cpp)
target_link_libraries(vehicle_inputs PUBLIC allplay_core PkgConfig::DBUS Threads::Threads OpenSSL::Crypto)
target_compile_options(vehicle_inputs PRIVATE -Wall -Wextra -Wpedantic)

add_library(allplay_audio STATIC audio_output.cpp media_route.cpp)
target_compile_options(allplay_audio PRIVATE -Wall -Wextra)
target_link_libraries(allplay_audio PUBLIC allplay_core PRIVATE PkgConfig::MEDIA PkgConfig::PLAYBACK)

pkg_check_modules(VIDEO_X11 REQUIRED IMPORTED_TARGET libva libva-x11 x11)
pkg_check_modules(PARK_MEDIA REQUIRED IMPORTED_TARGET libavformat>=60 libavformat<61)
pkg_check_modules(PARK_CURL REQUIRED IMPORTED_TARGET libcurl>=7.85)
option(ALLPLAY_USE_SYSTEM_MEDIA "Use host libavformat and curl for local testing only" OFF)
add_library(native_video STATIC native_video.cpp "${host}/media/ffmpeg_decoder.cpp")
target_include_directories(native_video PUBLIC "${host}")
target_compile_options(native_video PRIVATE -Wall -Wextra)
target_link_libraries(native_video PUBLIC allplay_core PkgConfig::MEDIA PkgConfig::VIDEO_X11)

# Status page icon, scaled from the full-size artwork.
add_executable(app_icon_gen app_icon_gen.c)
target_link_libraries(app_icon_gen PRIVATE PkgConfig::CAIRO)
set_target_properties(app_icon_gen PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
set(app_icon_png "${PROJECT_SOURCE_DIR}/assets/allplay-1254.png")
add_custom_command(OUTPUT app_icon.c
    COMMAND app_icon_gen "${app_icon_png}" "${CMAKE_CURRENT_BINARY_DIR}/app_icon.c"
    DEPENDS "${app_icon_png}" VERBATIM)
add_library(app_icon STATIC "${CMAKE_CURRENT_BINARY_DIR}/app_icon.c")
target_include_directories(app_icon PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")

add_executable(carplay-allplay "${platform}/posix/net_native.cpp")
target_sources(carplay-allplay PRIVATE park_display.cpp park_player.cpp park_http.cpp park_proxy.cpp)
target_sources(carplay-allplay PRIVATE dlna_service.cpp dlna_renderer.cpp dlna_http.cpp dlna_ssdp.cpp)
target_link_libraries(carplay-allplay PRIVATE EXPAT::EXPAT)
target_compile_definitions(carplay-allplay PRIVATE ALLPLAY_PARK_VIDEO ALLPLAY_HOTSPOT)
if(ALLPLAY_USE_SYSTEM_MEDIA)
    target_link_libraries(carplay-allplay PRIVATE PkgConfig::PARK_MEDIA PkgConfig::PARK_CURL)
else()
    # Old build directories cached paths that may no longer exist.
    if(NOT ALLPLAY_PARK_AVFORMAT OR NOT EXISTS "${ALLPLAY_PARK_AVFORMAT}")
        set(ALLPLAY_PARK_AVFORMAT "${PROJECT_SOURCE_DIR}/third_party/ffmpeg/libavformat.a" CACHE FILEPATH
            "Static libavformat with HLS and MPEG-TS support" FORCE)
    endif()
    if(NOT EXISTS "${ALLPLAY_PARK_AVFORMAT}")
        message(FATAL_ERROR "Missing ${ALLPLAY_PARK_AVFORMAT}. Run scripts/build-ffmpeg.sh first, or use -DALLPLAY_USE_SYSTEM_MEDIA=ON for host tests.")
    endif()
    # The vehicle supplies libcurl.so.4 at run time. Link against a stub with
    # the same soname, which avoids both a copy of the firmware library and a
    # dependency on Ubuntu's CURL_OPENSSL_4 symbol versions.
    set(ALLPLAY_TARGET_CURL "" CACHE FILEPATH "Link against this libcurl.so.4 instead of the stub")
    if(ALLPLAY_TARGET_CURL AND NOT EXISTS "${ALLPLAY_TARGET_CURL}")
        message(WARNING "Missing ${ALLPLAY_TARGET_CURL}. Linking against the libcurl stub instead.")
        set_property(CACHE ALLPLAY_TARGET_CURL PROPERTY VALUE "")
    endif()
    if(ALLPLAY_TARGET_CURL)
        set(park_curl "${ALLPLAY_TARGET_CURL}")
        # Resolve curl's own dependencies without recording host paths.
        get_filename_component(park_link_directory "${ALLPLAY_TARGET_CURL}" DIRECTORY)
        target_link_options(carplay-allplay PRIVATE "-Wl,-rpath-link,${park_link_directory}")
    else()
        set(park_curl curl_stub)
        add_library(curl_stub SHARED curl_stub.c)
        set_target_properties(curl_stub PROPERTIES OUTPUT_NAME curl SOVERSION 4)
        target_link_options(curl_stub PRIVATE -nostdlib)
    endif()
    # The production firmware only includes the H.264 and MOV demuxers.
    # Embed the missing demuxers, while retaining the system codec libraries.
    find_package(ZLIB REQUIRED)
    find_package(OpenSSL 3 REQUIRED COMPONENTS Crypto SSL)
    target_include_directories(carplay-allplay PRIVATE ${PARK_MEDIA_INCLUDE_DIRS} ${PARK_CURL_INCLUDE_DIRS})
    target_link_libraries(carplay-allplay PRIVATE "${ALLPLAY_PARK_AVFORMAT}"
        PkgConfig::MEDIA OpenSSL::SSL OpenSSL::Crypto ZLIB::ZLIB ${park_curl})
    set_property(TARGET carplay-allplay PROPERTY SKIP_BUILD_RPATH TRUE)
endif()

target_sources(carplay-allplay PRIVATE receiver.cpp microphone.cpp ../common/mfi_channel.cpp)
target_include_directories(carplay-allplay PRIVATE "${platform}")
target_link_libraries(carplay-allplay PRIVATE app_icon adapter_address allplay_audio vehicle_inputs
    native_video PkgConfig::CAIRO PkgConfig::PLAYBACK)
