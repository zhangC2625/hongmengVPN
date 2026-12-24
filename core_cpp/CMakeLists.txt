cmake_minimum_required(VERSION 3.16)
project(nativecore C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Zero logs by default; optimize for small binary size and low memory.
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# ---- Minimal mbedTLS 3.6.3 (Apache-2.0) ----
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
set(USE_STATIC_MBEDTLS_LIBRARY ON CACHE BOOL "" FORCE)
set(USE_SHARED_MBEDTLS_LIBRARY OFF CACHE BOOL "" FORCE)
set(MBEDTLS_CONFIG_FILE "${CMAKE_CURRENT_SOURCE_DIR}/src/mbedtls_config_min.h" CACHE STRING "" FORCE)
add_definitions(-DMBEDTLS_CONFIG_FILE="${CMAKE_CURRENT_SOURCE_DIR}/src/mbedtls_config_min.h")
add_subdirectory(third_party/mbedtls EXCLUDE_FROM_ALL)

# ---- Minimal lwIP 2.2.1 (NO_SYS=1 raw API, BSD-3) ----
set(LWIP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lwip")
set(LWIP_SRCS
    ${LWIP_DIR}/src/core/init.c
    ${LWIP_DIR}/src/core/def.c
    ${LWIP_DIR}/src/core/inet_chksum.c
    ${LWIP_DIR}/src/core/ip.c
    ${LWIP_DIR}/src/core/mem.c
    ${LWIP_DIR}/src/core/memp.c
    ${LWIP_DIR}/src/core/netif.c
    ${LWIP_DIR}/src/core/pbuf.c
    ${LWIP_DIR}/src/core/raw.c
    ${LWIP_DIR}/src/core/stats.c
    ${LWIP_DIR}/src/core/sys.c
    ${LWIP_DIR}/src/core/tcp.c
    ${LWIP_DIR}/src/core/tcp_in.c
    ${LWIP_DIR}/src/core/tcp_out.c
    ${LWIP_DIR}/src/core/timeouts.c
    ${LWIP_DIR}/src/core/udp.c
    ${LWIP_DIR}/src/core/ipv4/icmp.c
    ${LWIP_DIR}/src/core/ipv4/ip4.c
    ${LWIP_DIR}/src/core/ipv4/ip4_addr.c
    ${LWIP_DIR}/src/core/ipv4/ip4_frag.c
    ${LWIP_DIR}/src/core/ipv6/icmp6.c
    ${LWIP_DIR}/src/core/ipv6/ip6.c
    ${LWIP_DIR}/src/core/ipv6/ip6_addr.c
    ${LWIP_DIR}/src/core/ipv6/ip6_frag.c
    ${LWIP_DIR}/src/core/ipv6/nd6.c
)
add_library(lwip_min STATIC ${LWIP_SRCS})
target_include_directories(lwip_min PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${LWIP_DIR}/src/include
)
target_compile_options(lwip_min PRIVATE -O2 -ffunction-sections -fdata-sections -fvisibility=hidden)

# ---- Minimal picotls + picoquic (mbedTLS backend, zero OpenSSL, zero logs) ----
set(PTLS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/picotls")
set(PQUIC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/picoquic")
set(PQUIC_SRCS
    ${PTLS_DIR}/lib/picotls.c
    ${PTLS_DIR}/lib/pembase64.c
    ${PTLS_DIR}/lib/hpke.c
    ${PQUIC_DIR}/picoquic_mbedtls/ptls_mbedtls.c
    ${PQUIC_DIR}/picoquic_mbedtls/ptls_mbedtls_sign.c
    ${PQUIC_DIR}/picoquic/bbr.c
    ${PQUIC_DIR}/picoquic/bbr1.c
    ${PQUIC_DIR}/picoquic/bytestream.c
    ${PQUIC_DIR}/picoquic/c4.c
    ${PQUIC_DIR}/picoquic/cc_common.c
    ${PQUIC_DIR}/picoquic/cubic.c
    ${PQUIC_DIR}/picoquic/dualq_aqm.c
    ${PQUIC_DIR}/picoquic/error_names.c
    ${PQUIC_DIR}/picoquic/fastcc.c
    ${PQUIC_DIR}/picoquic/frame_names.c
    ${PQUIC_DIR}/picoquic/frames.c
    ${PQUIC_DIR}/picoquic/intformat.c
    ${PQUIC_DIR}/picoquic/loss_recovery.c
    ${PQUIC_DIR}/picoquic/newreno.c
    ${PQUIC_DIR}/picoquic/pacing.c
    ${PQUIC_DIR}/picoquic/packet.c
    ${PQUIC_DIR}/picoquic/packet_names.c
    ${PQUIC_DIR}/picoquic/paths.c
    ${PQUIC_DIR}/picoquic/picohash.c
    ${PQUIC_DIR}/picoquic/picoquic_lb.c
    ${PQUIC_DIR}/picoquic/picoquic_mbedtls.c
    ${PQUIC_DIR}/picoquic/picorbtree.c
    ${PQUIC_DIR}/picoquic/picosocks.c
    ${PQUIC_DIR}/picoquic/picosplay.c
    ${PQUIC_DIR}/picoquic/port_blocking.c
    ${PQUIC_DIR}/picoquic/prague.c
    ${PQUIC_DIR}/picoquic/quicctx.c
    ${PQUIC_DIR}/picoquic/register_all_cc_algorithms.c
    ${PQUIC_DIR}/picoquic/sacks.c
    ${PQUIC_DIR}/picoquic/scone.c
    ${PQUIC_DIR}/picoquic/sender.c
    ${PQUIC_DIR}/picoquic/siphash.c
    ${PQUIC_DIR}/picoquic/spinbit.c
    ${PQUIC_DIR}/picoquic/streams.c
    ${PQUIC_DIR}/picoquic/ticket_store.c
    ${PQUIC_DIR}/picoquic/timing.c
    ${PQUIC_DIR}/picoquic/tls_api.c
    ${PQUIC_DIR}/picoquic/token_store.c
    ${PQUIC_DIR}/picoquic/tp_names.c
    ${PQUIC_DIR}/picoquic/transport.c
    ${PQUIC_DIR}/picoquic/util.c
    src/picoquic_stubs.c
)
add_library(picoquic_min STATIC ${PQUIC_SRCS})
target_include_directories(picoquic_min PUBLIC
    ${PTLS_DIR}/include
    ${PQUIC_DIR}/picoquic
    ${PQUIC_DIR}/picoquic_mbedtls
    ${PQUIC_DIR}/c4/src
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/mbedtls/include
)
target_compile_definitions(picoquic_min PUBLIC
    PTLS_WITHOUT_OPENSSL
    PICOQUIC_WITH_MBEDTLS
    DISABLE_DEBUG_PRINTF
)
target_compile_options(picoquic_min PRIVATE
    -O2
    -ffunction-sections
    -fdata-sections
    -fvisibility=hidden
    -Wno-unused-parameter
    -Wno-sign-compare
    -Wno-unused-function
    -Wno-missing-field-initializers
)
target_link_libraries(picoquic_min PUBLIC mbedtls mbedx509 mbedcrypto)

# ---- nativecore shared library (libnativecore.so) ----
add_library(nativecore SHARED
    src/config.cpp
    src/traffic_probe.cpp
    src/mem_stats.cpp
    src/crypto_vmess.cpp
    src/transport.cpp
    src/vmess_client.cpp
    src/hysteria2_client.cpp
    src/reactor.cpp
    src/core_api.cpp
)
target_include_directories(nativecore PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${LWIP_DIR}/src/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/mbedtls/include
)
target_compile_options(nativecore PRIVATE
    -O2
    -ffunction-sections
    -fdata-sections
    -fvisibility=default
    -Wall
    -Wextra
)
target_link_options(nativecore PRIVATE -Wl,--gc-sections)
target_link_libraries(nativecore PRIVATE
    lwip_min
    picoquic_min
    mbedtls
    mbedx509
    mbedcrypto
)
