cmake_minimum_required(VERSION 3.24)
project(music_midi_prototype LANGUAGES CXX)

if(NOT WIN32 OR NOT MSVC OR NOT CMAKE_CXX_COMPILER_ARCHITECTURE_ID STREQUAL "x64")
    message(FATAL_ERROR "The prototype requires the Windows x64 MSVC toolchain")
endif()
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(FLUID_INCLUDE_DIR "" CACHE PATH "FluidSynth 2.6.3 public headers")
set(FLUID_DLL "" CACHE FILEPATH "FluidSynth runtime DLL; used only at install time")
set(FLUID_RUNTIME_DEPS "" CACHE STRING "Semicolon-separated non-system DLLs for the selected build")
set(MIDI_SOUNDFONT "" CACHE FILEPATH "Local GM SoundFont candidate")
set(MIDI_SOUNDFONT_NOTICES "" CACHE STRING "Semicolon-separated asset license/source files")
option(MIDI_PROTO_AUDIO "Build the SDL3 device/WAV probe" ON)

foreach(required IN ITEMS FLUID_INCLUDE_DIR FLUID_DLL MIDI_SOUNDFONT)
    if(NOT EXISTS "${${required}}")
        message(FATAL_ERROR "Set ${required} to the local prototype input")
    endif()
endforeach()
get_filename_component(fluid_dll_name "${FLUID_DLL}" NAME)
get_filename_component(bank_ext "${MIDI_SOUNDFONT}" EXT)

add_executable(midi-probe main.cpp)
target_compile_features(midi-probe PRIVATE cxx_std_23)
target_compile_options(midi-probe PRIVATE /W4 /EHsc /permissive- /utf-8)
target_include_directories(midi-probe SYSTEM PRIVATE "${FLUID_INCLUDE_DIR}")
target_compile_definitions(midi-probe PRIVATE
    NOMINMAX WIN32_LEAN_AND_MEAN
    "MIDI_PROTO_FLUID_DLL=L\"${fluid_dll_name}\""
    "MIDI_PROTO_BANK=L\"default${bank_ext}\"")
target_link_libraries(midi-probe PRIVATE psapi bcrypt) # Windows SHA-256 for the verified bank probe.
add_executable(midi-bank-gate-test EXCLUDE_FROM_ALL bank_gate_test.cpp)
target_compile_features(midi-bank-gate-test PRIVATE cxx_std_23)
target_compile_options(midi-bank-gate-test PRIVATE /W4 /EHsc /permissive- /utf-8)
target_compile_definitions(midi-bank-gate-test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN
    "MIDI_PROTO_FLUID_DLL=L\"${fluid_dll_name}\"")
target_include_directories(midi-bank-gate-test SYSTEM PRIVATE "${FLUID_INCLUDE_DIR}")
target_link_libraries(midi-bank-gate-test PRIVATE bcrypt)
if(MIDI_PROTO_AUDIO)
    find_package(SDL3 3.4.14 EXACT CONFIG REQUIRED)
    target_link_libraries(midi-probe PRIVATE SDL3::SDL3-static)
    target_compile_definitions(midi-probe PRIVATE MIDI_PROTO_AUDIO=1)
endif()

install(TARGETS midi-probe RUNTIME DESTINATION .)
install(FILES "${FLUID_DLL}" ${FLUID_RUNTIME_DEPS} DESTINATION midi-runtime)
install(FILES "${MIDI_SOUNDFONT}" DESTINATION midi-runtime RENAME "default${bank_ext}")
if(MIDI_SOUNDFONT_NOTICES)
    install(FILES ${MIDI_SOUNDFONT_NOTICES} DESTINATION midi-runtime/notices)
endif()
