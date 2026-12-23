cmake_minimum_required(VERSION 3.24)
project(PeripheralLinkVirtualization VERSION 0.6.0 LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(PL_STATIC_RUNTIME    "Link static MSVC C/C++ runtime (/MT)" OFF)
if(PL_STATIC_RUNTIME AND MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

option(PL_VIRT_BUILD_TESTS  "Build virtualization driver-core & QMP unit tests" ON)
option(PL_VIRT_BUILD_FUZZ   "Build Clang libFuzzer driver-core harness" OFF)
option(PL_VIRT_ENABLE_ASAN  "Enable AddressSanitizer" OFF)
option(PL_VIRT_ENABLE_UBSAN "Enable fatal UndefinedBehaviorSanitizer (Clang/GCC)" OFF)

set(PL_CONTRACT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../PeripheralLink-Contract" CACHE PATH "Canonical PeripheralLink-Contract path")
find_package(PeripheralLinkContract 0.1 QUIET CONFIG)
if(NOT PeripheralLinkContract_FOUND)
    set(PL_CONTRACT_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    add_subdirectory("${PL_CONTRACT_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/contract_pkg")
endif()

function(pl_virt_apply_flags target_name)
    if(MSVC)
        target_compile_options(${target_name} PRIVATE /W4 /utf-8)
    else()
        target_compile_options(${target_name} PRIVATE -Wall -Wextra -Wpedantic)
        if(PL_VIRT_ENABLE_ASAN)
            target_compile_options(${target_name} PRIVATE -fsanitize=address -fno-omit-frame-pointer)
            target_link_options(${target_name} PRIVATE -fsanitize=address)
        endif()
        if(PL_VIRT_ENABLE_UBSAN)
            target_compile_options(${target_name} PRIVATE -fsanitize=undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
            target_link_options(${target_name} PRIVATE -fsanitize=undefined -fno-sanitize-recover=all)
        endif()
    endif()
endfunction()

add_library(pl_virt_cores STATIC
    windows/serial_umdf/pl_vserial.c
    windows/net_netadaptercx/pl_vnet.c
    windows/usb_udecx/pl_vusb.c
    windows/hid_vhf/pl_vhid.c
)
target_include_directories(pl_virt_cores PUBLIC
    windows/serial_umdf
    windows/net_netadaptercx
    windows/usb_udecx
    windows/hid_vhf
)
target_link_libraries(pl_virt_cores PUBLIC PeripheralLink::Contract)
pl_virt_apply_flags(pl_virt_cores)

add_library(pl_qemu_orchestrator STATIC
    qemu/pl_qemu_orchestrator.cpp
)
target_include_directories(pl_qemu_orchestrator PUBLIC qemu)
if(WIN32)
    target_link_libraries(pl_qemu_orchestrator PUBLIC ws2_32)
else()
    find_package(Threads REQUIRED)
    target_link_libraries(pl_qemu_orchestrator PUBLIC Threads::Threads)
endif()
pl_virt_apply_flags(pl_qemu_orchestrator)

add_executable(pl_qemu_cli qemu/pl_qemu_cli.cpp)
target_link_libraries(pl_qemu_cli PRIVATE pl_qemu_orchestrator)
pl_virt_apply_flags(pl_qemu_cli)

if(UNIX AND NOT APPLE)
    add_executable(pl_pty_bridge linux/serial/pl_pty_bridge.cpp)
    pl_virt_apply_flags(pl_pty_bridge)
endif()

if(PL_VIRT_BUILD_TESTS)
    enable_testing()
    add_executable(test_virt_serial_net tests/test_virt_serial_net.cpp)
    target_link_libraries(test_virt_serial_net PRIVATE pl_virt_cores)
    pl_virt_apply_flags(test_virt_serial_net)
    add_test(NAME virt_serial_net_cores COMMAND test_virt_serial_net)

    add_executable(test_virt_usb_hid tests/test_virt_usb_hid.cpp)
    target_link_libraries(test_virt_usb_hid PRIVATE pl_virt_cores)
    pl_virt_apply_flags(test_virt_usb_hid)
    add_test(NAME virt_usb_hid_cores COMMAND test_virt_usb_hid)

    add_executable(test_virt_qemu_qmp tests/test_virt_qemu_qmp.cpp)
    target_link_libraries(test_virt_qemu_qmp PRIVATE pl_qemu_orchestrator)
    pl_virt_apply_flags(test_virt_qemu_qmp)
    add_test(NAME virt_qemu_qmp COMMAND test_virt_qemu_qmp)
endif()

if(PL_VIRT_BUILD_FUZZ AND CMAKE_C_COMPILER_ID MATCHES "Clang")
    target_compile_options(pl_virt_cores PRIVATE -fsanitize=fuzzer-no-link,address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    if(TARGET peripherallink_contract)
        target_compile_options(peripherallink_contract PRIVATE -fsanitize=fuzzer-no-link,address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    endif()
    add_executable(fuzz_virt_cores tests/fuzz_virt_cores.c)
    target_link_libraries(fuzz_virt_cores PRIVATE pl_virt_cores)
    target_compile_options(fuzz_virt_cores PRIVATE -Wall -Wextra -Wpedantic -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    target_link_options(fuzz_virt_cores PRIVATE -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all)
endif()

include(GNUInstallDirs)
install(TARGETS pl_virt_cores pl_qemu_orchestrator
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
install(TARGETS pl_qemu_cli RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
if(UNIX AND NOT APPLE)
    install(TARGETS pl_pty_bridge RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
install(FILES
    windows/serial_umdf/pl_vserial.h
    windows/net_netadaptercx/pl_vnet.h
    windows/usb_udecx/pl_vusb.h
    windows/hid_vhf/pl_vhid.h
    qemu/pl_qemu_orchestrator.hpp
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/pl_virt
)
