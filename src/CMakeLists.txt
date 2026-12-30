# 3.16 is required by gtest 1.17.0, which cxx-pm builds with the same cmake
cmake_minimum_required(VERSION 3.16)

include("cmake/cxx-pm.cmake")
cxxpm_initialize(
  https://github.com/eXtremal-ik7/cxx-pm/archive/refs/tags/0.0.6.tar.gz
  1a4b8185c3b220434c4c92d0e846cfafb179561e1e77c17ae65c9f7e04ecb9f6
)

project(poolcore)
set (CMAKE_CXX_STANDARD 20)

if (SANITIZER_ENABLED)
  set (CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -fsanitize=address")
  set (CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fsanitize=address")
endif()

set (CMAKE_MODULE_PATH ${CMAKE_MODULE_PATH}
  ${CMAKE_CURRENT_SOURCE_DIR}/cmake
)

if(MSVC)
  add_definitions(
    -D_CRT_SECURE_NO_DEPRECATE
    -D_CRT_SECURE_NO_WARNINGS
    -D_CRT_NONSTDC_NO_DEPRECATE
    -D__STDC_LIMIT_MACROS
    -D__STDC_FORMAT_MACROS
    -DNOMINMAX
    -DNOGDI
  )

  set (CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /GR-")
  include_directories(${CMAKE_CURRENT_SOURCE_DIR}/msvc/include)
  set(GETOPT_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/msvc/getopt.c
    ${CMAKE_CURRENT_SOURCE_DIR}/msvc/getopt1.c
  )
else(MSVC)
  set (CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wall -Wextra")
  set (CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wall -Wextra -fno-rtti")
  if (CXXPM_SYSTEM_PROCESSOR STREQUAL "x86_64")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -mcx16")
  endif()
endif(MSVC)

set(protobuf_MODULE_COMPATIBLE TRUE)

cxxpm_add_package(one-tbb default)
cxxpm_add_package(rocksdb default)
cxxpm_add_package(rapidjson default)
# protobuf 3.19.1 requests compatibility with cmake 3.1, which cmake 4 rejects
set(ENV{CMAKE_POLICY_VERSION_MINIMUM} 3.5)
cxxpm_add_package(protobuf default)
unset(ENV{CMAKE_POLICY_VERSION_MINIMUM})
cxxpm_add_package(libsodium default)
cxxpm_add_package(gtest default)
if (NOT MSVC)
  cxxpm_add_package(gmp default)
  set(BIGNUM_LIBRARIES gmp::libgmp gmp::libgmpxx)
else()
  cxxpm_add_package(mpir default)
  set(BIGNUM_LIBRARIES ${MPIR_LIBRARIES})
endif()

include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/ProjectAsyncio.cmake)
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/ProjectSecp256k1.cmake)
add_definitions(-DGOOGLE_PROTOBUF_NO_RTTI)

if (CMAKE_SYSTEM_NAME STREQUAL "Linux" OR CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")
  add_definitions(-fPIC)
endif ()

if ("${CMAKE_CXX_COMPILER_ID}" STREQUAL "GNU")
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -pthread")
endif()

include_directories(
  ${asyncio_SOURCE_DIR}/src/include
  ${asyncio_BINARY_DIR}/include
  ${secp256k1_SOURCE_DIR}/include
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_CURRENT_BINARY_DIR}
  ${CMAKE_CURRENT_BINARY_DIR}/include
)

# Logging library
add_library(loguru STATIC ${CMAKE_CURRENT_SOURCE_DIR}/loguru/loguru.cpp)

add_subdirectory(blockmaker)
add_subdirectory(poolcommon)
add_subdirectory(poolcore)
add_subdirectory(poolconfig)
add_subdirectory(poolinstances)

# Common libraries for all executables
set(LIBRARIES
  poolcore
  blockmaker
  poolcommon
  loguru
  asyncio-0.5
  asyncioextras-0.5
  p2putils
  secp256k1
)

# OS-specific libraries
if (WIN32)
  set(LIBRARIES ${LIBRARIES} ws2_32 mswsock shlwapi crypt32 rpcrt4)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(LIBRARIES ${LIBRARIES} dl jemalloc)
endif()

# Compiler-specific libraries
if (CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  set(LIBRARIES ${LIBRARIES}
    atomic
    pthread
    stdc++fs
  )
endif()

# Build plugins from extra directory
set(POOLFRONTEND_EXTRAS "")
file(GLOB EXTRA_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/extra/*")
foreach(EXTRA_DIR ${EXTRA_DIRS})
  if(IS_DIRECTORY ${EXTRA_DIR} AND EXISTS "${EXTRA_DIR}/CMakeLists.txt")
    add_subdirectory(${EXTRA_DIR})
  endif()
endforeach()

# Platform-specific whole-archive linking
function(target_link_whole_archive TARGET)
  if(APPLE)
    foreach(LIB ${ARGN})
      add_dependencies(${TARGET} ${LIB})
      target_link_libraries(${TARGET} -Wl,-force_load,$<TARGET_FILE:${LIB}>)
    endforeach()
  else()
    target_link_libraries(${TARGET} -Wl,--whole-archive ${ARGN} -Wl,--no-whole-archive)
  endif()
endfunction()

# IDL code generator
add_subdirectory(idltool)

# Executables
add_subdirectory(poolfrontend)
add_subdirectory(migrate)
add_subdirectory(tools)
add_subdirectory(unittests)
