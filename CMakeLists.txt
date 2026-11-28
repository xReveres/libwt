cmake_minimum_required(VERSION 3.24)
project(
    libwt
    VERSION 0.1.0
    LANGUAGES C CXX)

# Linux is the initial supported platform; see docs/architecture.md.
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "libwt currently supports Linux only")
endif()
option(LIBWT_BUILD_TESTS "Build tests" ${PROJECT_IS_TOP_LEVEL})
option(LIBWT_BUILD_EXAMPLES "Build examples" ${PROJECT_IS_TOP_LEVEL})
option(LIBWT_BUILD_NODE "Build Node-API bindings" OFF)
option(LIBWT_BUILD_FUZZERS
       "Build fuzz targets: libFuzzer with Clang, otherwise a standalone driver" OFF)
option(LIBWT_BUILD_BENCH "Build benchmarks (wt_bench)" OFF)
option(LIBWT_SHARED "Build libwt as a shared library" ON)
option(LIBWT_USE_SYSTEM_MSQUIC "Use installed MsQuic headers and shared library" OFF)
set(LIBWT_SANITIZE
    ""
    CACHE STRING "Sanitizer for libwt and MsQuic: address (with UBSan) or thread")
set(LIBWT_MSQUIC_SOURCE_DIR
    ""
    CACHE PATH "Existing MsQuic checkout with OpenSSL")
if(LIBWT_SANITIZE STREQUAL "address")
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer
                        -fno-sanitize-recover=undefined)
    add_link_options(-fsanitize=address,undefined)
elseif(LIBWT_SANITIZE STREQUAL "thread")
    add_compile_options(-fsanitize=thread)
    add_link_options(-fsanitize=thread)
elseif(LIBWT_SANITIZE)
    message(FATAL_ERROR "LIBWT_SANITIZE must be empty, address or thread")
endif()
include(GNUInstallDirs)
include(FetchContent)
find_package(Threads REQUIRED)

set(LIBWT_BUNDLE_MSQUIC OFF)
if(NOT TARGET msquic)
    if(LIBWT_USE_SYSTEM_MSQUIC)
        find_path(LIBWT_MSQUIC_INCLUDE_DIR msquic.h REQUIRED)
        find_library(LIBWT_MSQUIC_LIBRARY NAMES msquic REQUIRED)
        add_library(msquic SHARED IMPORTED)
        set_target_properties(
            msquic PROPERTIES IMPORTED_LOCATION "${LIBWT_MSQUIC_LIBRARY}"
                              INTERFACE_INCLUDE_DIRECTORIES "${LIBWT_MSQUIC_INCLUDE_DIR}")
    else()
        set(LIBWT_BUNDLE_MSQUIC ON)
        set(QUIC_TLS_LIB
            openssl
            CACHE STRING "MsQuic TLS provider")
        set(QUIC_BUILD_SHARED
            ${LIBWT_SHARED}
            CACHE BOOL "Build shared MsQuic")
        set(QUIC_BUILD_TOOLS
            OFF
            CACHE BOOL "Build MsQuic tools")
        set(QUIC_BUILD_TEST
            OFF
            CACHE BOOL "Build MsQuic tests")
        set(QUIC_BUILD_PERF
            OFF
            CACHE BOOL "Build MsQuic benchmarks")
        set(QUIC_ENABLE_LOGGING
            OFF
            CACHE BOOL "Enable MsQuic tracing")
        if(LIBWT_MSQUIC_SOURCE_DIR)
            add_subdirectory("${LIBWT_MSQUIC_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/msquic")
            set(msquic_SOURCE_DIR "${LIBWT_MSQUIC_SOURCE_DIR}")
        else()
            # An external OpenSSL (QUIC_USE_EXTERNAL_OPENSSL etc.) needs no OpenSSL submodule.
            set(LIBWT_MSQUIC_SUBMODULES submodules/openssl)
            if(QUIC_USE_EXTERNAL_OPENSSL
               OR QUIC_OPENSSL_ROOT_DIR
               OR QUIC_OPENSSL_LIB_DIR)
                set(LIBWT_MSQUIC_SUBMODULES "")
            endif()
            FetchContent_Declare(
                msquic
                GIT_REPOSITORY https://github.com/microsoft/msquic.git
                GIT_TAG a01333cf7c2659cce0ff03ef3f21e1ff15bb5b83
                GIT_SUBMODULES "${LIBWT_MSQUIC_SUBMODULES}" GIT_SUBMODULES_RECURSE OFF)
            FetchContent_MakeAvailable(msquic)
        endif()
    endif()
endif()
if(NOT TARGET msquic)
    message(FATAL_ERROR "MsQuic target was not provided by the selected dependency source")
endif()
add_library(wt_qpack STATIC third_party/ls-qpack/lsqpack.c third_party/xxhash/xxhash.c)
set_target_properties(wt_qpack PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(
    wt_qpack
    PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/third_party/ls-qpack>"
    PRIVATE third_party/xxhash)
target_compile_definitions(wt_qpack PRIVATE LS_QPACK_USE_LARGE_TABLES=0)

if(LIBWT_SHARED)
    set(LIBWT_LIBRARY_TYPE SHARED)
else()
    set(LIBWT_LIBRARY_TYPE STATIC)
endif()
add_library(
    wt
    ${LIBWT_LIBRARY_TYPE}
    src/Common/Connection.cpp
    src/Common/Endpoint.cpp
    src/Common/Http3Protocol.cpp
    src/Common/Http3Utils.cpp
    src/Common/QpackUtils.cpp
    src/Common/Stream.cpp
    src/Server/Admission.cpp
    src/Server/Server.cpp
    src/Client/Client.cpp)
add_library(libwt::wt ALIAS wt)
set_target_properties(
    wt
    PROPERTIES VERSION ${PROJECT_VERSION}
               SOVERSION 0
               INSTALL_RPATH "$ORIGIN"
               POSITION_INDEPENDENT_CODE ON)
target_compile_features(wt PUBLIC cxx_std_17)
target_include_directories(wt PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
                                     "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
target_include_directories(wt PRIVATE src/Common)
if(msquic_SOURCE_DIR)
    target_include_directories(wt SYSTEM PRIVATE "${msquic_SOURCE_DIR}/src/inc")
endif()
# Installed file backing the msquic target: static MsQuic is an INTERFACE target naming its
# monolithic archive (which also contains the OpenSSL archives it was built with).
get_target_property(LIBWT_MSQUIC_TYPE msquic TYPE)
if(LIBWT_MSQUIC_TYPE STREQUAL "INTERFACE_LIBRARY")
    get_target_property(LIBWT_MSQUIC_FILE msquic INTERFACE_LINK_LIBRARIES)
else()
    set(LIBWT_MSQUIC_FILE "$<TARGET_FILE:msquic>")
endif()
if(LIBWT_SHARED)
    target_link_libraries(wt PRIVATE msquic wt_qpack Threads::Threads)
else()
    # PRIVATE deps of a static library are exported as $<LINK_ONLY:...> for consumers. The static
    # MsQuic archive does not carry MsQuic's base_link system libraries.
    if(LIBWT_BUNDLE_MSQUIC AND LIBWT_MSQUIC_TYPE STREQUAL "INTERFACE_LIBRARY")
        cmake_path(GET LIBWT_MSQUIC_FILE FILENAME LIBWT_MSQUIC_FILE_NAME)
        set(LIBWT_MSQUIC_INSTALLED
            "$<INSTALL_PREFIX>/${CMAKE_INSTALL_LIBDIR}/${LIBWT_MSQUIC_FILE_NAME}")
    elseif(LIBWT_USE_SYSTEM_MSQUIC)
        set(LIBWT_MSQUIC_INSTALLED "${LIBWT_MSQUIC_LIBRARY}")
    endif()
    target_link_libraries(
        wt PRIVATE "$<BUILD_INTERFACE:msquic>" "$<INSTALL_INTERFACE:${LIBWT_MSQUIC_INSTALLED}>"
                   wt_qpack Threads::Threads ${CMAKE_DL_LIBS})
    foreach(LIBWT_SYSTEM_LIB IN ITEMS ATOMIC NUMA LIBURING)
        if(${LIBWT_SYSTEM_LIB})
            target_link_libraries(wt PRIVATE "${${LIBWT_SYSTEM_LIB}}")
        endif()
    endforeach()
endif()
target_compile_options(wt PRIVATE -Wall -Wextra -Wpedantic)

if(LIBWT_BUILD_TESTS)
    enable_testing()
    add_executable(wt_protocol_tests tests/ProtocolTests.cpp)
    target_include_directories(wt_protocol_tests PRIVATE src/Common)
    target_link_libraries(wt_protocol_tests PRIVATE libwt::wt)
    add_test(NAME protocol COMMAND wt_protocol_tests)
    add_executable(wt_lifecycle_tests tests/LifecycleTests.cpp)
    target_link_libraries(wt_lifecycle_tests PRIVATE libwt::wt)
    add_test(NAME lifecycle COMMAND wt_lifecycle_tests)
    add_executable(wt_statistics_server tests/StatisticsServer.cpp)
    target_link_libraries(wt_statistics_server PRIVATE libwt::wt)
    add_executable(wt_stream_server tests/StreamServer.cpp)
    target_link_libraries(wt_stream_server PRIVATE libwt::wt)
    add_executable(wt_publication_tests tests/PublicationFailureTests.cpp)
    target_include_directories(wt_publication_tests PRIVATE src/Common src/Server)
    if(msquic_SOURCE_DIR)
        target_include_directories(wt_publication_tests SYSTEM
                                   PRIVATE "${msquic_SOURCE_DIR}/src/inc")
    endif()
    target_link_libraries(wt_publication_tests PRIVATE libwt::wt msquic)
    add_test(NAME publication_failure COMMAND wt_publication_tests)
    add_executable(wt_client_tests tests/ClientTests.cpp)
    target_link_libraries(wt_client_tests PRIVATE libwt::wt)
    add_test(NAME client COMMAND wt_client_tests)
endif()
if(LIBWT_BUILD_FUZZERS)
    # Combine with LIBWT_SANITIZE=address. Without Clang the targets get a driver that replays
    # files and, with -runs=N, random mutations of them (see fuzz/StandaloneMain.cpp).
    foreach(LIBWT_FUZZER IN ITEMS settings stream_header qpack_request qpack_response
                                  close_capsule connection)
        add_executable(fuzz_${LIBWT_FUZZER} fuzz/fuzz_${LIBWT_FUZZER}.cpp)
        target_include_directories(fuzz_${LIBWT_FUZZER} PRIVATE src/Common)
        if(msquic_SOURCE_DIR)
            target_include_directories(fuzz_${LIBWT_FUZZER} SYSTEM
                                       PRIVATE "${msquic_SOURCE_DIR}/src/inc")
        endif()
        target_link_libraries(fuzz_${LIBWT_FUZZER} PRIVATE libwt::wt msquic)
        if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            target_compile_options(fuzz_${LIBWT_FUZZER} PRIVATE -fsanitize=fuzzer)
            target_link_options(fuzz_${LIBWT_FUZZER} PRIVATE -fsanitize=fuzzer)
        else()
            target_sources(fuzz_${LIBWT_FUZZER} PRIVATE fuzz/StandaloneMain.cpp)
        endif()
    endforeach()
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(wt PRIVATE -fsanitize=fuzzer-no-link)
    endif()
endif()
if(LIBWT_BUILD_EXAMPLES OR LIBWT_BUILD_TESTS)
    add_executable(wt_echo examples/echo.cpp)
    target_link_libraries(wt_echo PRIVATE libwt::wt)
endif()
if(LIBWT_BUILD_BENCH)
    add_executable(wt_bench bench/Bench.cpp)
    target_link_libraries(wt_bench PRIVATE libwt::wt)
endif()
if(LIBWT_BUILD_NODE)
    add_subdirectory(bindings/node)
endif()

include(CMakePackageConfigHelpers)
configure_package_config_file(
    cmake/libwtConfig.cmake.in "${CMAKE_CURRENT_BINARY_DIR}/libwtConfig.cmake"
    INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/libwt")
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/libwtConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMinorVersion)
set(LIBWT_INSTALL_TARGETS wt)
if(NOT LIBWT_SHARED)
    list(APPEND LIBWT_INSTALL_TARGETS wt_qpack)
endif()
install(
    TARGETS ${LIBWT_INSTALL_TARGETS}
    EXPORT libwtTargets
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
if(LIBWT_BUNDLE_MSQUIC)
    install(FILES "${LIBWT_MSQUIC_FILE}" DESTINATION ${CMAKE_INSTALL_LIBDIR})
    install(FILES "${msquic_SOURCE_DIR}/LICENSE" "${msquic_SOURCE_DIR}/THIRD-PARTY-NOTICES"
            DESTINATION ${CMAKE_INSTALL_DATADIR}/libwt/msquic)
endif()
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(
    EXPORT libwtTargets
    NAMESPACE libwt::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/libwt)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/libwtConfig.cmake"
              "${CMAKE_CURRENT_BINARY_DIR}/libwtConfigVersion.cmake"
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/libwt)
install(FILES LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/libwt)
install(
    FILES third_party/README.md
    DESTINATION ${CMAKE_INSTALL_DATADIR}/libwt
    RENAME THIRD_PARTY.md)
