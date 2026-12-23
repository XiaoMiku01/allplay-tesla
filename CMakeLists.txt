cmake_minimum_required(VERSION 3.16)
project(allplay-tesla VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

option(ALLPLAY_BUILD_PLUGIN "Build the Qt 4 AllPlayView module" ON)
option(BUILD_TESTING "Build unit tests and lab programs" OFF)

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
find_package(EXPAT REQUIRED)
find_package(OpenSSL 3 REQUIRED COMPONENTS Crypto SSL)
pkg_check_modules(MEDIA REQUIRED IMPORTED_TARGET
    libavcodec>=60 libavcodec<61 libavutil>=58 libavutil<59 libswscale>=7 libswscale<8)
pkg_check_modules(CAIRO REQUIRED IMPORTED_TARGET cairo)
pkg_check_modules(OPUS REQUIRED IMPORTED_TARGET opus)
pkg_check_modules(PLAYBACK REQUIRED IMPORTED_TARGET alsa opus libswresample>=4 libswresample<5)
pkg_check_modules(XRENDER REQUIRED IMPORTED_TARGET x11 xrender)
pkg_check_modules(XCB REQUIRED IMPORTED_TARGET xcb)
pkg_check_modules(DBUS REQUIRED IMPORTED_TARGET dbus-1)

include("${CMAKE_CURRENT_LIST_DIR}/cmake/AppBoxOffsets.cmake")
install(PROGRAMS "${CMAKE_CURRENT_LIST_DIR}/special/legacy/restart_media.sh" DESTINATION .)
install(FILES
    "${CMAKE_CURRENT_LIST_DIR}/identity/identity.pk8"
    "${CMAKE_CURRENT_LIST_DIR}/identity/certificate.p7b"
    DESTINATION identity)

add_subdirectory(core)
add_subdirectory(src)
if(BUILD_TESTING)
    enable_testing()
    add_subdirectory(tests)
endif()
