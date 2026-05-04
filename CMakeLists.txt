# Generated Cmake Pico project file

cmake_minimum_required(VERSION 3.13)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Initialise pico_sdk from installed location
# (note this can come from environment, CMake cache etc)

# == DO NOT EDIT THE FOLLOWING LINES for the Raspberry Pi Pico VS Code Extension to work ==
if(WIN32)
    set(USERHOME $ENV{USERPROFILE})
else()
    set(USERHOME $ENV{HOME})
endif()
set(sdkVersion 2.2.0)
set(toolchainVersion 14_2_Rel1)
set(picotoolVersion 2.2.0-a4)
set(picoVscode ${USERHOME}/.pico-sdk/cmake/pico-vscode.cmake)
if (EXISTS ${picoVscode})
    include(${picoVscode})
endif()
# ====================================================================================
set(PICO_BOARD pico CACHE STRING "Board type")

# Pull in Raspberry Pi Pico SDK (must be before project)
include(pico_sdk_import.cmake)

project(practica_p_irq+polling C CXX ASM)

# Initialise the Raspberry Pi Pico SDK
pico_sdk_init()

# Add executable. Default name is the project name, version 0.1

add_executable(practica_p_irq+polling 
        main_multicore.c 
        signal_generator.c 
        menu.c 
        keypad.c 
        LCD_16x2_H.c)

pico_set_program_name(practica_p_irq+polling "practica_p_irq+polling")
pico_set_program_version(practica_p_irq+polling "0.1")

# Modify the below lines to enable/disable output over UART/USB
pico_enable_stdio_uart(practica_p_irq+polling 0)
pico_enable_stdio_usb(practica_p_irq+polling 1)

# Add the standard library to the build
target_link_libraries(practica_p_irq+polling
        pico_stdlib
        hardware_gpio
        hardware_timer
        hardware_clocks
        pico_multicore   # <--- CRÍTICO: Activa el uso del Core 1)
        m
        hardware_pwm
        hardware_irq)

# Add the standard include files to the build
target_include_directories(practica_p_irq+polling PRIVATE
        ${CMAKE_CURRENT_LIST_DIR}
)

pico_add_extra_outputs(practica_p_irq+polling)

