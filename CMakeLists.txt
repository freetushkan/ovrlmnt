cmake_minimum_required(VERSION 3.20)

project(ovrlmnt LANGUAGES C)

if(NOT DEFINED ENV{PS5_PAYLOAD_SDK}
   OR NOT EXISTS "$ENV{PS5_PAYLOAD_SDK}/bin/prospero-cmake")
    message(FATAL_ERROR
        "Set PS5_PAYLOAD_SDK to a PS5 Payload SDK installation and configure "
        "with ${PS5_PAYLOAD_SDK}/bin/prospero-cmake.")
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
# The payload uses BSD interfaces provided by the PS5 Payload SDK.
set(CMAKE_C_EXTENSIONS ON)

add_executable(ovrlmnt ovrlmnt.c)
set_target_properties(ovrlmnt PROPERTIES
    OUTPUT_NAME "ovrlmnt"
    SUFFIX ".elf"
)

target_compile_options(ovrlmnt PRIVATE
    -Wall
    -Wextra
    -g
)

# getmntinfo() and related process/mount inspection APIs are provided by
# kernel_sys in the PS5 Payload SDK (see its samples/mntinfo).
target_link_libraries(ovrlmnt PRIVATE kernel_sys)
