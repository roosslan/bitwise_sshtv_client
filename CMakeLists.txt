cmake_minimum_required(VERSION 3.16)
project(BitwiseSSHTV VERSION 3.1.0 LANGUAGES C CXX)

set(BITWISE_SSHTV_VERSION "" CACHE STRING "Override the executable version")
if(BITWISE_SSHTV_VERSION STREQUAL "")
    set(BITWISE_SSHTV_VERSION "${PROJECT_VERSION}")
endif()
if(NOT BITWISE_SSHTV_VERSION MATCHES "^[0-9]+[.][0-9]+[.][0-9]+$")
    message(FATAL_ERROR "BITWISE_SSHTV_VERSION must have the form major.minor.patch")
endif()

include(FetchContent)
set(TVISION_SOURCE_DIR "" CACHE PATH "Local Turbo Vision checkout")
set(TV_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
if(TVISION_SOURCE_DIR)
    add_subdirectory("${TVISION_SOURCE_DIR}" tvision EXCLUDE_FROM_ALL)
else()
    FetchContent_Declare(tvision
        GIT_REPOSITORY https://gitlab.com/ru1la/tvision.git
        GIT_TAG b5fc1e50dcc2da062d72f43eb3662894d25aaf30)
    FetchContent_MakeAvailable(tvision)
endif()

find_package(libssh 0.10 CONFIG QUIET)
if(TARGET ssh)
    set(ssh_target ssh)
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(LIBSSH REQUIRED IMPORTED_TARGET libssh>=0.10)
    set(ssh_target PkgConfig::LIBSSH)
endif()

find_package(tomlplusplus 3 CONFIG QUIET)
if(NOT TARGET tomlplusplus::tomlplusplus)
    FetchContent_Declare(tomlplusplus
        GIT_REPOSITORY https://github.com/marzer/tomlplusplus.git
        GIT_TAG v3.4.0
        GIT_SHALLOW TRUE)
    FetchContent_MakeAvailable(tomlplusplus)
endif()

if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()
FetchContent_Declare(vterm_source
    URL https://deb.debian.org/debian/pool/main/libv/libvterm/libvterm_0.3.3.orig.tar.gz
    URL_HASH SHA256=09156f43dd2128bd347cbeebe50d9a571d32c64e0cf18d211197946aff7226e0)
FetchContent_MakeAvailable(vterm_source)
set(vterm_dir "${vterm_source_SOURCE_DIR}")
file(GLOB vterm_c CONFIGURE_DEPENDS "${vterm_dir}/src/*.c")
add_library(vterm STATIC ${vterm_c})
set_target_properties(vterm PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_include_directories(vterm PUBLIC "${vterm_dir}/include")
if(MSVC)
    target_compile_options(vterm PRIVATE /utf-8)
endif()

find_package(Threads REQUIRED)
add_executable(bitwise_sshtv
    main.cpp connection.cpp proxy.cpp profile.cpp terminal.cpp files.cpp settings.cpp forwarding.cpp trash.cpp)
target_compile_features(bitwise_sshtv PRIVATE cxx_std_17)
target_compile_definitions(bitwise_sshtv PRIVATE BITWISE_SSHTV_VERSION="${BITWISE_SSHTV_VERSION}")
target_link_libraries(bitwise_sshtv PRIVATE tvision ${ssh_target} vterm tomlplusplus::tomlplusplus Threads::Threads)
if(WIN32)
    enable_language(RC)
    string(REPLACE "." "," BITWISE_SSHTV_WINDOWS_VERSION "${BITWISE_SSHTV_VERSION}")
    configure_file(assets/sshtv-version.h.in sshtv-version.h @ONLY)
    target_sources(bitwise_sshtv PRIVATE assets/sshtv.rc shell-menu.cpp)
    set_property(SOURCE assets/sshtv.rc APPEND PROPERTY OBJECT_DEPENDS
                 "${CMAKE_CURRENT_SOURCE_DIR}/assets/ssh.ico"
                 "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")
    target_include_directories(bitwise_sshtv PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/assets" "${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(bitwise_sshtv PRIVATE ws2_32 ole32 shell32 user32 uuid)
else()
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE" SSHTV_LICENSE_TEXT)
    configure_file(assets/sshtv-license.h.in sshtv-license.h @ONLY)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS LICENSE)
    target_include_directories(bitwise_sshtv PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-2.0)
    target_link_libraries(bitwise_sshtv PRIVATE PkgConfig::GIO)
endif()
if(MSVC)
    target_compile_options(bitwise_sshtv PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/utf-8>)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    include(GNUInstallDirs)
    install(TARGETS bitwise_sshtv RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
            COMPONENT BitwiseSSHTVRuntime)
    install(FILES LICENSE DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/doc/bitwise-sshtv"
            RENAME copyright COMPONENT BitwiseSSHTVRuntime)

    set(CPACK_GENERATOR "DEB")
    set(CPACK_PACKAGE_NAME "bitwise-sshtv")
    set(CPACK_PACKAGE_VERSION "${BITWISE_SSHTV_VERSION}")
    set(CPACK_PACKAGE_CONTACT "Rasa <ruslan@sborka.dev>")
    set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Terminal-based SSH and SFTP client")
    set(CPACK_DEBIAN_PACKAGE_SECTION "net")
    set(CPACK_DEBIAN_FILE_NAME "DEB-DEFAULT")
    set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
    set(CPACK_INSTALL_CMAKE_PROJECTS "${CMAKE_BINARY_DIR};${PROJECT_NAME};BitwiseSSHTVRuntime;/")
    include(CPack)
endif()
