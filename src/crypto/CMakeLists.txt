set(LIBGRIDCOIN_CRYPTO gridcoin_crypto_base)
add_library(gridcoin_crypto_base STATIC
    aes.cpp
    chacha20.cpp
    chacha20poly1305.cpp
    hmac_sha256.cpp
    hmac_sha512.cpp
    poly1305.cpp
    ripemd160.cpp
    scrypt.cpp
    sha1.cpp
    sha256.cpp
    sha3.cpp
    sha512.cpp
    ../gridcoin/md5.c
)

if(USE_ASM)
    target_sources(gridcoin_crypto_base PRIVATE sha256_sse4.cpp)
endif()

if(ENABLE_SSE41)
    list(APPEND LIBGRIDCOIN_CRYPTO gridcoin_crypto_sse41)
    add_library(gridcoin_crypto_sse41 STATIC sha256_sse41.cpp)
    target_compile_definitions(gridcoin_crypto_sse41 PRIVATE ENABLE_SSE41)
    if(NOT MSVC)
        target_compile_options(gridcoin_crypto_sse41 PRIVATE -msse4.1)
    endif()
endif()

if(ENABLE_AVX2)
    list(APPEND LIBGRIDCOIN_CRYPTO gridcoin_crypto_avx2)
    add_library(gridcoin_crypto_avx2 STATIC sha256_avx2.cpp)
    target_compile_definitions(gridcoin_crypto_avx2 PRIVATE ENABLE_AVX2)
    if(NOT MSVC)
        target_compile_options(gridcoin_crypto_avx2 PRIVATE -mavx -mavx2)
    endif()
endif()

if(ENABLE_X86_SHANI)
    list(APPEND LIBGRIDCOIN_CRYPTO gridcoin_crypto_x86_shani)
    add_library(gridcoin_crypto_x86_shani STATIC sha256_x86_shani.cpp)
    target_compile_definitions(gridcoin_crypto_x86_shani PRIVATE ENABLE_X86_SHANI)
    if(NOT MSVC)
        target_compile_options(gridcoin_crypto_x86_shani PRIVATE -msse4 -msha)
    endif()
endif()

if(ENABLE_ARM_SHANI)
    list(APPEND LIBGRIDCOIN_CRYPTO gridcoin_crypto_arm_shani)
    add_library(gridcoin_crypto_arm_shani STATIC sha256_arm_shani.cpp)
    target_compile_definitions(gridcoin_crypto_arm_shani PRIVATE ENABLE_ARM_SHANI)
    # Add this line:
    target_compile_options(gridcoin_crypto_arm_shani PRIVATE ${ARM_SHANI_FLAGS})
endif()

foreach(library IN LISTS LIBGRIDCOIN_CRYPTO)
    target_include_directories(${library} PRIVATE
        "${CMAKE_SOURCE_DIR}/src"
        "${CMAKE_BINARY_DIR}/src"
    )
    target_compile_definitions(${library} PRIVATE HAVE_CONFIG_H)
endforeach()

set(LIBGRIDCOIN_CRYPTO ${LIBGRIDCOIN_CRYPTO}
    CACHE INTERNAL "Gridcoin crypto libraries"
)


# Post-quantum signature libraries (experimental)
# ===============================================
#
# Vendored C sources, each its own library target, and a temporary C++ face over
# them (pqsig). The dispatcher over every signature scheme (sigscheme.h) is on
# them, and the node library links them for it.

# SLH-DSA (FIPS 205) from slhdsa-c. slhdsa_sha256.cpp defines the library's one
# SHA-256 block function, sha2_256_compress(), so that every block goes through
# the node's own SHA-256 compression function (SHA256Transform()).
add_library(slhdsa_c STATIC
    slhdsa-c/sha2_256.c
    slhdsa-c/sha2_512.c
    slhdsa-c/sha3_api.c
    slhdsa-c/sha3_f1600.c
    slhdsa-c/slh_dsa.c
    slhdsa-c/slh_prehash.c
    slhdsa-c/slh_sha2.c
    slhdsa-c/slh_shake.c
    slhdsa_sha256.cpp
)
set_target_properties(slhdsa_c PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON)
target_include_directories(slhdsa_c
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/slhdsa-c"
    PRIVATE "${CMAKE_SOURCE_DIR}/src" "${CMAKE_BINARY_DIR}/src"
)
target_compile_definitions(slhdsa_c PRIVATE HAVE_CONFIG_H)
target_link_libraries(slhdsa_c PUBLIC ${LIBGRIDCOIN_CRYPTO})

# ML-DSA-44 (FIPS 204) from mldsa-native, as its single compilation unit with the
# portable C backend. The definitions fix the parameter set and the prefix of the
# exported names, and anything that includes mldsa_native.h needs the same ones.
add_library(mldsa_native_44 STATIC
    mldsa-native/mldsa/mldsa_native.c
)
set_target_properties(mldsa_native_44 PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON)
target_include_directories(mldsa_native_44 PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/mldsa-native/mldsa")
target_compile_definitions(mldsa_native_44 PUBLIC
    MLD_CONFIG_PARAMETER_SET=44
    MLD_CONFIG_NAMESPACE_PREFIX=mldsa
    MLD_CONFIG_NO_RANDOMIZED_API
)

add_library(gridcoin_crypto_pq STATIC
    pqsig.cpp
)
target_include_directories(gridcoin_crypto_pq PRIVATE
    "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_BINARY_DIR}/src"
)
target_compile_definitions(gridcoin_crypto_pq PRIVATE HAVE_CONFIG_H)
target_link_libraries(gridcoin_crypto_pq PRIVATE slhdsa_c mldsa_native_44)
