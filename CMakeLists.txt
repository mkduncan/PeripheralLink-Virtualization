cmake_minimum_required(VERSION 3.24)
project(PeripheralLinkVirtualization VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(PL_CONTRACT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../PeripheralLink-Contract" CACHE PATH "Canonical PeripheralLink-Contract path")
find_package(PeripheralLinkContract 0.1 QUIET CONFIG)
if(NOT PeripheralLinkContract_FOUND)
    set(PL_CONTRACT_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    add_subdirectory("${PL_CONTRACT_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/contract_pkg")
endif()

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

if(UNIX AND NOT APPLE)
    add_executable(pl_pty_bridge linux/serial/pl_pty_bridge.cpp)
endif()

enable_testing()
add_executable(test_virt_serial_net tests/test_virt_serial_net.cpp)
target_link_libraries(test_virt_serial_net PRIVATE pl_virt_cores)
add_test(NAME virt_serial_net_cores COMMAND test_virt_serial_net)

add_executable(test_virt_usb_hid tests/test_virt_usb_hid.cpp)
target_link_libraries(test_virt_usb_hid PRIVATE pl_virt_cores)
add_test(NAME virt_usb_hid_cores COMMAND test_virt_usb_hid)

add_executable(test_virt_qemu_qmp tests/test_virt_qemu_qmp.cpp)
target_link_libraries(test_virt_qemu_qmp PRIVATE pl_qemu_orchestrator)
add_test(NAME virt_qemu_qmp COMMAND test_virt_qemu_qmp)
