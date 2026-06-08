cmake_minimum_required(VERSION 3.15)
project(syphon LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(WIN32 AND MINGW)
    # Use static C++ runtime libraries so the Windows executable does not depend on
    # libstdc++-6.dll and libgcc_s_seh-1.dll at runtime.
    add_compile_options(-static-libgcc -static-libstdc++)
    add_link_options(-static-libgcc -static-libstdc++)
endif()

find_package(PkgConfig REQUIRED)
if(WIN32 AND MINGW)
    # Link libssh2 and its dependencies statically for a self-contained Windows binary.
    set(ENV{PKG_CONFIG_ALL_STATIC} 1)
endif()
pkg_check_modules(LIBSSH2 REQUIRED libssh2)
find_package(Threads REQUIRED)

if(WIN32 AND MINGW)
    find_package(OpenSSL REQUIRED)
    # Drop libgcrypt leftovers when libssh2 is built against OpenSSL.
    list(REMOVE_ITEM LIBSSH2_LIBRARIES gcrypt gpg-error)
endif()

add_executable(syphon
    src/main.cpp
    src/config.cpp
    src/log.cpp
    src/network.cpp
    src/ssh.cpp
    src/socks.cpp
    src/status.cpp
)

target_include_directories(syphon PRIVATE src ${LIBSSH2_INCLUDE_DIRS})
target_link_libraries(syphon PRIVATE ${LIBSSH2_LIBRARIES} Threads::Threads)

target_compile_definitions(syphon PRIVATE ${LIBSSH2_CFLAGS_OTHER})

target_compile_options(syphon PRIVATE ${LIBSSH2_CFLAGS_OTHER})

if(WIN32 AND MINGW)
    if(EXISTS "${CMAKE_FIND_ROOT_PATH}/lib/libz.a")
        target_link_libraries(syphon PRIVATE "${CMAKE_FIND_ROOT_PATH}/lib/libz.a")
    else()
        find_package(ZLIB REQUIRED)
        target_link_libraries(syphon PRIVATE ZLIB::ZLIB)
    endif()
    # Static libcrypto.a must precede the Windows libraries that satisfy its imports.
    target_link_libraries(syphon PRIVATE OpenSSL::SSL OpenSSL::Crypto)
    target_link_libraries(syphon PRIVATE ws2_32 crypt32)
else()
    find_package(ZLIB REQUIRED)
    target_link_libraries(syphon PRIVATE ZLIB::ZLIB)
endif()

if(WIN32 AND NOT MINGW)
    find_package(OpenSSL)
    if(OpenSSL_FOUND)
        target_link_libraries(syphon PRIVATE ws2_32 OpenSSL::SSL OpenSSL::Crypto)
    else()
        target_link_libraries(syphon PRIVATE ws2_32 gcrypt)
    endif()
endif()
