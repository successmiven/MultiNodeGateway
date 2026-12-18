cmake_minimum_required(VERSION 3.16)
project(MultiNodeGateway CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Qt from anaconda (MSVC x64 build of Qt 5.15.2)
set(QT_ROOT "D:/soft/anaconda3/Library")
find_package(Qt5 COMPONENTS Core Gui Widgets REQUIRED
    HINTS ${QT_ROOT}
    PATHS ${QT_ROOT})

# OpenSSL (from the same anaconda tree as Qt) — required so cpp-httplib can talk
# to https:// upstreams. Without CPPHTTPLIB_OPENSSL_SUPPORT the client is
# plain-HTTP only, which fails against an HTTPS port with
# "The plain HTTP request was sent to HTTPS port".
#
# This tree ships no OpenSSLConfig.cmake, so point at the libs directly.
set(OPENSSL_ROOT "D:/soft/anaconda3/Library")
find_path(OPENSSL_INCLUDE_DIR openssl/ssl.h HINTS ${OPENSSL_ROOT}/include NO_DEFAULT_PATH)
find_library(OPENSSL_SSL_LIB NAMES libssl ssl HINTS ${OPENSSL_ROOT}/lib NO_DEFAULT_PATH)
find_library(OPENSSL_CRYPTO_LIB NAMES libcrypto crypto HINTS ${OPENSSL_ROOT}/lib NO_DEFAULT_PATH)
if(NOT OPENSSL_INCLUDE_DIR OR NOT OPENSSL_SSL_LIB OR NOT OPENSSL_CRYPTO_LIB)
    message(FATAL_ERROR "OpenSSL not found under ${OPENSSL_ROOT}")
endif()
message(STATUS "OpenSSL: ${OPENSSL_SSL_LIB} + ${OPENSSL_CRYPTO_LIB}")

# Qt resource compiler for resources/icon.qrc (window/taskbar icon).
find_program(QT_RCC_EXECUTABLE NAMES rcc
    HINTS ${QT_ROOT}/bin NO_DEFAULT_PATH)

set(CMAKE_AUTORCC ON)

add_executable(MultiNodeGateway WIN32
    src/main.cpp
    src/db.cpp
    src/gateway.cpp
    third_party/sqlite3.c
    resources/app.rc
    resources/icon.qrc
)

target_include_directories(MultiNodeGateway PRIVATE
    ${CMAKE_SOURCE_DIR}/third_party
    ${CMAKE_SOURCE_DIR}/src
    ${OPENSSL_INCLUDE_DIR}
)

target_compile_definitions(MultiNodeGateway PRIVATE
    _CRT_SECURE_NO_WARNINGS
    CPPHTTPLIB_OPENSSL_SUPPORT
)

target_link_libraries(MultiNodeGateway PRIVATE
    Qt5::Core Qt5::Gui Qt5::Widgets
    ws2_32 crypt32
    ${OPENSSL_SSL_LIB} ${OPENSSL_CRYPTO_LIB}
)

if(MSVC)
    target_compile_options(MultiNodeGateway PRIVATE /utf-8 /MP)
endif()
