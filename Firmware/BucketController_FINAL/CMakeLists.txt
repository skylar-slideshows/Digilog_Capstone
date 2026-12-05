cmake_minimum_required(VERSION 3.22)

#
# This file is generated only once,
# and is not re-generated if converter is called multiple times.
#
# User is free to modify the file as much as necessary
#



# Setup compiler settings
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)


# Define the build type
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE "Debug")
endif()

# Set the project name
set(CMAKE_PROJECT_NAME BucketController_FINAL)

# Enable compile command to ease indexing with e.g. clangd
set(CMAKE_EXPORT_COMPILE_COMMANDS TRUE)

# Core project settings
project(${CMAKE_PROJECT_NAME})
message("Build type: " ${CMAKE_BUILD_TYPE})

# Enable CMake support for ASM and C languages
enable_language(C ASM)

# Create an executable object type
add_executable(${CMAKE_PROJECT_NAME})

# Add STM32CubeMX generated sources
add_subdirectory(cmake/stm32cubemx)

# Link directories setup
target_link_directories(${CMAKE_PROJECT_NAME} PRIVATE
    # Add user defined library search paths
)

# Add sources to executable
target_sources(${CMAKE_PROJECT_NAME} PRIVATE
    # Add user sources here
)

# Add include paths
target_include_directories(${CMAKE_PROJECT_NAME} PRIVATE
    # Add user defined include paths
)

# Add project symbols (macros)
target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE
    # Add user defined symbols
)

# Remove wrong libob.a library dependency when using cpp files
list(REMOVE_ITEM CMAKE_C_IMPLICIT_LINK_LIBRARIES ob)

# Add linked libraries
target_link_libraries(${CMAKE_PROJECT_NAME}
    stm32cubemx
    FreeRTOS

    # Add user defined libraries
)


# Skylar
add_custom_command(TARGET ${CMAKE_PROJECT_NAME} POST_BUILD
  COMMAND ${CMAKE_OBJCOPY} -O binary
          $<TARGET_FILE:${CMAKE_PROJECT_NAME}>
          $<TARGET_FILE_DIR:${CMAKE_PROJECT_NAME}>/${CMAKE_PROJECT_NAME}.bin
  COMMAND ${CMAKE_SIZE} --format=berkeley
      $<TARGET_FILE:${CMAKE_PROJECT_NAME}>
  COMMAND ${CMAKE_COMMAND} -DBIN=$<TARGET_FILE_DIR:${CMAKE_PROJECT_NAME}>/${CMAKE_PROJECT_NAME}.bin -DLIMIT=260096
          -P ${CMAKE_SOURCE_DIR}/cmake/fw_bank_check.cmake  # 254 KB: fw_update.h FW_IMAGE_MAX
  COMMENT "Generating .bin")

find_package(Doxygen QUIET)
if(DOXYGEN_FOUND)
    add_custom_target(docs
        COMMAND ${DOXYGEN_EXECUTABLE} ${CMAKE_SOURCE_DIR}/Doxyfile
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT "Generating API documentation with Doxygen"
        VERBATIM
    )
    add_dependencies(docs ${CMAKE_PROJECT_NAME})
else()
    message(STATUS "Doxygen not found: 'docs' target will be unavailable")
endif()


# Skylar
target_sources(${CMAKE_PROJECT_NAME} PRIVATE
    Core/Src/hardware_drivers/74hc595.c
    Core/Src/hardware_drivers/led_driver.c
    Core/Src/hardware_drivers/i2c_driver.c
    Core/Src/hardware_drivers/mcp23017.c
    Core/Src/hardware_drivers/mcp4728.c
    Core/Src/hardware_drivers/rotary_encoder.c
    Core/Src/hardware_drivers/button_driver.c
    Core/Src/hardware_drivers/mcp4728_cache.c
    Core/Src/hardware_drivers/fader_driver.c
    Core/Src/hardware_drivers/fader_pin_test.c
    Core/Src/hardware_drivers/driver_st7789.c
    Core/Src/control_voltage.c
    Core/Src/cv_mapping.c
    Core/Src/fw_update.c
    Core/Src/hardware_drivers/routing_switches.c
    Core/Src/control_integration/control_interface.c
    Core/Src/control_integration/button_control.c
    Core/Src/control_integration/knob_control.c
    Core/Src/control_integration/fader_control.c
    Core/Src/FreeRTOS_apps/master_link.c
    Core/Src/FreeRTOS_apps/boot_screen.c
    Core/Src/FreeRTOS_apps/cmd_exec.c
    Core/Src/control_report.c
    Core/Src/console_state_bucket.c
    Core/Src/FreeRTOS_apps/led_handler.c
    Core/Src/FreeRTOS_apps/i2c_scheduler.c
    Core/Src/FreeRTOS_apps/fader_poller.c
    Core/Src/FreeRTOS_apps/displays.c
    Core/Src/FreeRTOS_apps/channel_display.c
    Core/Src/ui/ui_render.c
    Core/Src/ui/channel_screen.c
    Core/Src/comp/comp_engine.c
    Core/Src/FreeRTOS_apps/compressor.c
)

target_include_directories(${CMAKE_PROJECT_NAME} PRIVATE
    Core/Inc
)

# Screen drawing runs a loop for every pixel, so build it optimised even in Debug builds
# (the last -O option wins). Stepping through these files in the debugger will jump around.
set_source_files_properties(
    Core/Src/FreeRTOS_apps/displays.c
    Core/Src/FreeRTOS_apps/channel_display.c
    Core/Src/ui/ui_render.c
    Core/Src/ui/channel_screen.c
    Core/Src/comp/comp_engine.c
    Core/Src/FreeRTOS_apps/compressor.c
    PROPERTIES COMPILE_OPTIONS "-O2"
)


target_compile_options(${CMAKE_PROJECT_NAME} PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    # -Werror -- Disabled for development but I recommend resolving all warnings if possible
    # - D. Petrova
)
