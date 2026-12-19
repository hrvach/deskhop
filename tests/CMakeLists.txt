cmake_minimum_required(VERSION 3.18)
project(deskhop_host_tests C)
enable_testing()
set(CMAKE_C_STANDARD 11)
set(src ${CMAKE_CURRENT_SOURCE_DIR}/../src)
set(sdk ${CMAKE_CURRENT_SOURCE_DIR}/../pico-sdk)
set(util ${sdk}/src/common/pico_util)

# Use the real headers for DeskHop, TinyUSB and pico_util. Only device-specific
# includes resolve to the host shim, and only in this build tree.
foreach(header pico.h pio_usb.h pico/lock_core.h pico/critical_section.h pico/bootrom.h pico/multicore.h
        pico/stdlib.h pico/unique_id.h hardware/sync.h hardware/uart.h hardware/dma.h
        hardware/flash.h hardware/watchdog.h hardware/structs/ioqspi.h hardware/structs/sio.h)
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/shim/${header}" "#include \"hardware_mock.h\"\n")
endforeach()

add_executable(host_tests runner.c mocks/devices.c ${util}/queue.c
    ${src}/keyboard.c ${src}/mouse.c ${src}/usb.c ${src}/usb_descriptors.c
    ${src}/hid_parser.c ${src}/hid_report.c ${src}/handlers.c ${src}/tasks.c
    ${src}/uart.c ${src}/utils.c ${src}/constants.c ${src}/defaults.c ${src}/protocol.c)
target_include_directories(host_tests PRIVATE . mocks ${CMAKE_CURRENT_BINARY_DIR}/shim
    ${src}/include ${util}/include ${sdk}/lib/tinyusb/src)
target_compile_definitions(host_tests PRIVATE CFG_TUSB_MCU=OPT_MCU_RP2040
    CFG_TUSB_CONFIG_FILE="host_tusb_config.h")
target_compile_options(host_tests PRIVATE -Wall -Werror -ffunction-sections -fdata-sections)
# Only the unused flash routines cast RP2040 addresses to 32-bit integers.
set_source_files_properties(${src}/tasks.c ${src}/utils.c PROPERTIES COMPILE_OPTIONS -Wno-pointer-to-int-cast)
target_link_options(host_tests PRIVATE -Wl,--gc-sections)
target_link_libraries(host_tests PRIVATE m)

# Each TEST(name) runs in its own process, with fresh firmware statics.
file(GLOB suites CONFIGURE_DEPENDS test_*.c)
target_sources(host_tests PRIVATE ${suites})
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${suites})
foreach(suite IN LISTS suites)
    file(STRINGS ${suite} declarations REGEX "^TEST\\([A-Za-z0-9_]+\\)")
    foreach(declaration IN LISTS declarations)
        string(REGEX REPLACE "^TEST\\(([A-Za-z0-9_]+)\\).*" "\\1" name "${declaration}")
        string(APPEND registry "CASE(${name})\n")
        add_test(NAME ${name} COMMAND host_tests ${name})
        set_tests_properties(${name} PROPERTIES TIMEOUT 5)
    endforeach()
endforeach()
file(CONFIGURE OUTPUT cases.inc CONTENT "@registry@" @ONLY)
target_include_directories(host_tests PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
