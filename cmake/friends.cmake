# The native launcher's Friends (docs/14-rooms-and-friends.md section 4.3): Nostr over public relays.
# - Mbed TLS 3.6 LTS (Apache-2.0): TLS to the relays, and SHA-256, HMAC, HKDF, ChaCha20 and base64 for NIP-44.
# - libsecp256k1 (MIT): BIP-340 Schnorr signatures and the ECDH of NIP-44.
# Both built from pinned release archives as static libraries, as SDL3 is (cmake/sdl3.cmake).
include(FetchContent)
include(${CMAKE_CURRENT_LIST_DIR}/download.cmake)

function(mhf_fetch_archive name url sha256 file)
    set(archive "${CMAKE_BINARY_DIR}/_deps/downloads/${file}")
    string(TOUPPER "${name}" upper)
    if(NOT FETCHCONTENT_SOURCE_DIR_${upper} AND NOT FETCHCONTENT_FULLY_DISCONNECTED)
        mhf_download("${url}" "${archive}" "${sha256}" problem)
        if(problem)
            message(FATAL_ERROR "mhf: ${problem}")
        endif()
    endif()
    FetchContent_Declare(${name} URL "${archive}" URL_HASH SHA256=${sha256} DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
endfunction()

set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
set(DISABLE_PACKAGE_CONFIG_AND_INSTALL ON CACHE BOOL "" FORCE)
set(USE_SHARED_MBEDTLS_LIBRARY OFF CACHE BOOL "" FORCE)
set(USE_STATIC_MBEDTLS_LIBRARY ON CACHE BOOL "" FORCE)
mhf_fetch_archive(mbedtls https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.8/mbedtls-3.6.8.tar.bz2
    bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b mbedtls-3.6.8.tar.bz2)

set(SECP256K1_INSTALL OFF CACHE BOOL "" FORCE)
set(SECP256K1_BUILD_BENCHMARK OFF CACHE BOOL "" FORCE)
set(SECP256K1_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(SECP256K1_BUILD_EXHAUSTIVE_TESTS OFF CACHE BOOL "" FORCE)
set(SECP256K1_BUILD_CTIME_TESTS OFF CACHE BOOL "" FORCE)
set(SECP256K1_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SECP256K1_ENABLE_MODULE_ECDH ON CACHE BOOL "" FORCE)
set(SECP256K1_ENABLE_MODULE_EXTRAKEYS ON CACHE BOOL "" FORCE)
set(SECP256K1_ENABLE_MODULE_SCHNORRSIG ON CACHE BOOL "" FORCE)
set(SECP256K1_ENABLE_MODULE_RECOVERY OFF CACHE BOOL "" FORCE)
# Its x86-64 assembly needs more registers than ASan with frame pointers leaves: plain C under the sanitizers.
if(MHF_SANITIZE)
    set(SECP256K1_ASM OFF CACHE STRING "" FORCE)
endif()
set(SECP256K1_ENABLE_MODULE_MUSIG OFF CACHE BOOL "" FORCE)
set(SECP256K1_ENABLE_MODULE_ELLSWIFT OFF CACHE BOOL "" FORCE)
set(SECP256K1_ENABLE_MODULE_SILENTPAYMENTS OFF CACHE BOOL "" FORCE)
mhf_fetch_archive(secp256k1 https://github.com/bitcoin-core/secp256k1/releases/download/v0.8.0/libsecp256k1-0.8.0.tar.gz
    dd685546f9e717b9adde329acd5a4cd8083d40f710fdb0a603ee5a83f908132b libsecp256k1-0.8.0.tar.gz)

FetchContent_MakeAvailable(mbedtls secp256k1)
