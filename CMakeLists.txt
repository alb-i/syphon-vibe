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
pkg_check_modules(LIBSSH2 REQUIRED libssh2)
find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)

add_executable(syphon
    src/main.cpp
    src/config.cpp
    src/log.cpp
    src/network.cpp
    src/ssh.cpp
    src/socks.cpp
)

target_include_directories(syphon PRIVATE src ${LIBSSH2_INCLUDE_DIRS})
target_link_libraries(syphon PRIVATE ${LIBSSH2_LIBRARIES} Threads::Threads ZLIB::ZLIB)

target_compile_definitions(syphon PRIVATE ${LIBSSH2_CFLAGS_OTHER})

target_compile_options(syphon PRIVATE ${LIBSSH2_CFLAGS_OTHER})

if(WIN32)
    find_package(OpenSSL)
    if(OpenSSL_FOUND)
        target_link_libraries(syphon PRIVATE ws2_32 OpenSSL::SSL OpenSSL::Crypto)
    else()
        # Fall back to libgcrypt if OpenSSL isn't available in the sysroot
        target_link_libraries(syphon PRIVATE ws2_32 gcrypt)
    endif()
endif()

if(WIN32 AND MINGW)
    # Copy required MinGW runtime and library DLLs next to the executable so the
    # generated syphon.exe can run on Windows without requiring a separate runtime install.
    set(WIN32_RUNTIME_DLLS
        "${CMAKE_FIND_ROOT_PATH}/bin/libgcrypt-20.dll"
        "${CMAKE_FIND_ROOT_PATH}/bin/libgpg-error-0.dll"
        "${CMAKE_FIND_ROOT_PATH}/lib/zlib1.dll"
        # Common OpenSSL runtimes (try both OpenSSL 1.1 and 3 names)
        "${CMAKE_FIND_ROOT_PATH}/bin/libssl-1_1.dll"
        "${CMAKE_FIND_ROOT_PATH}/bin/libcrypto-1_1.dll"
        "${CMAKE_FIND_ROOT_PATH}/bin/libssl-3.dll"
        "${CMAKE_FIND_ROOT_PATH}/bin/libcrypto-3.dll"
    )

    foreach(DLL IN LISTS WIN32_RUNTIME_DLLS)
        if(EXISTS "${DLL}")
            add_custom_command(TARGET syphon POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                        "${DLL}"
                        "$<TARGET_FILE_DIR:syphon>"
            )
        else()
            message(STATUS "Skipping missing runtime DLL: ${DLL}")
        endif()
    endforeach()
endif()
