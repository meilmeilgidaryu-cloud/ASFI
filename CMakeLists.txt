cmake_minimum_required(VERSION 3.25)
project(SampleFreeSynth VERSION 0.1.0 LANGUAGES CXX)

# ASFI is a Windows-only instrument. Its standalone audio/MIDI backend is
# implemented with WASAPI, Win32, and WinMM and is validated with MSVC.
if(NOT WIN32)
    message(FATAL_ERROR
        "ASFI is Windows-only. Configure with Windows 10/11 x64 and Visual Studio 2022 (MSVC).")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Single-configuration generators must always define a build configuration.
# The Steinberg SDK requires RELEASE/DEVELOPMENT (or NDEBUG/_DEBUG) to be set.
if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(SFS_BUILD_STANDALONE "Build Standalone" ON)
option(SFS_ENABLE_AVX2 "AVX2" ON)
option(SFS_BUILD_TESTS "Build unit tests" ON)
option(SFS_BUILD_VST3 "Build the host-loadable VST3 instrument" OFF)
set(SFS_VST3_SDK_ROOT "" CACHE PATH "Path to a local Steinberg VST3 SDK 3.8.1 checkout")

if(MSVC)
    add_compile_options(/W4 /permissive- /Zc:__cplusplus /MP)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
    if(SFS_ENABLE_AVX2)
        add_compile_options(/arch:AVX2)
    endif()
endif()

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

add_library(sfs_core STATIC src/Core/Types.hpp src/Core/Math.hpp src/Core/Simd.hpp
    src/Core/InstrumentProfile.hpp src/Core/InstrumentProfile.cpp)
target_include_directories(sfs_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_features(sfs_core PUBLIC cxx_std_20)

add_library(sfs_dsp STATIC
    src/DSP/Oscillator.hpp src/DSP/Oscillator.cpp
    src/DSP/Noise.hpp src/DSP/Noise.cpp
    src/DSP/ComplexResonator.hpp src/DSP/ComplexResonator.cpp
    src/DSP/DigitalWaveguide.hpp src/DSP/DigitalWaveguide.cpp
    src/DSP/ModalBank.hpp src/DSP/ModalBank.cpp
    src/DSP/FDNReverb.hpp src/DSP/FDNReverb.cpp
    src/DSP/Filter.hpp src/DSP/Filter.cpp)
target_link_libraries(sfs_dsp PUBLIC sfs_core)
target_include_directories(sfs_dsp PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)

add_library(sfs_measurement STATIC
    src/MeasurementEngine/MeasurementEngine.hpp
    src/MeasurementEngine/AnalysisPipeline.hpp
    src/MeasurementEngine/InharmonicityEstimator.hpp
    src/MeasurementEngine/DecayModel.hpp
    src/MeasurementEngine/CQT.hpp
    src/MeasurementEngine/HPSS.hpp
    src/MeasurementEngine/PartialRefiner.hpp
    src/MeasurementEngine/UnisonDetuneEstimator.hpp
    src/MeasurementEngine/UnisonPartialPhasorEstimator.hpp
    src/MeasurementEngine/PartialEnvelopeEstimator.hpp
    src/MeasurementEngine/WavLoader.hpp
    src/MeasurementEngine/KontaktMapper.hpp
    src/MeasurementEngine/SfzParser.hpp
    src/MeasurementEngine/FlacDecoder.cpp
    src/MeasurementEngine/NcwDecoder.cpp
    src/MeasurementEngine/MediaFoundationDecoder.cpp)
target_link_libraries(sfs_measurement PUBLIC sfs_core sfs_dsp)
target_include_directories(sfs_measurement PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party)
if(WIN32)
    target_link_libraries(sfs_measurement PUBLIC mfplat mfreadwrite mfuuid ole32)
endif()

add_library(sfs_synthesis STATIC
    src/SynthesisEngine/Voice.hpp src/SynthesisEngine/Voice.cpp
    src/SynthesisEngine/SympatheticResonance.hpp
    src/SynthesisEngine/MechanicalNoise.hpp)
target_link_libraries(sfs_synthesis PUBLIC sfs_dsp sfs_core)
target_include_directories(sfs_synthesis PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)

add_library(sfs_voice STATIC
    src/VoiceManager/VoiceManager.hpp src/VoiceManager/VoiceManager.cpp)
target_link_libraries(sfs_voice PUBLIC sfs_synthesis sfs_core)
target_include_directories(sfs_voice PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)

add_library(sfs_audio STATIC
    src/Audio/WasapiDevice.hpp src/Audio/WasapiDevice.cpp
    src/MIDI/MidiHandler.hpp src/MIDI/MidiHandler.cpp)
target_link_libraries(sfs_audio PUBLIC sfs_core)
target_include_directories(sfs_audio PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
if(WIN32)
    target_link_libraries(sfs_audio PUBLIC ole32 winmm avrt)
endif()

add_library(sfs_gui INTERFACE)
target_include_directories(sfs_gui INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/src)

option(SFS_BUILD_PROFILE_BUILDER "Build the Windows SFZ-to-profile measurement utility" ON)
if(SFS_BUILD_PROFILE_BUILDER)
    add_executable(ASFI_ProfileBuilder src/Tools/MeasureProfile.cpp)
    target_link_libraries(ASFI_ProfileBuilder PRIVATE
        sfs_measurement sfs_voice sfs_synthesis sfs_dsp sfs_core)
    target_include_directories(ASFI_ProfileBuilder PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party)
endif()

if(SFS_BUILD_STANDALONE)
    add_executable(SampleFreeSynth_Standalone WIN32
        src/Standalone/main.cpp
        src/Standalone/StandaloneApp.hpp
        src/Standalone/StandaloneApp.cpp)
    target_link_libraries(SampleFreeSynth_Standalone
        PRIVATE sfs_audio sfs_voice sfs_synthesis sfs_measurement sfs_dsp sfs_core sfs_gui)
    if(WIN32)
        target_link_libraries(SampleFreeSynth_Standalone PRIVATE
            user32 gdi32 shell32 ole32 uuid)
    endif()
endif()

message(STATUS "ASFI ${PROJECT_VERSION} – Windows-only WASAPI + Win32 GUI + WinMM MIDI")


# Optional AVX-512 (off by default — not all CI runners support it)
option(SFS_ENABLE_AVX512 "Enable AVX-512 codegen (/arch:AVX512 or -mavx512f)" OFF)
if(SFS_ENABLE_AVX512)
  if(MSVC)
    target_compile_options(sfs_core PUBLIC /arch:AVX512)
  else()
    target_compile_options(sfs_core PUBLIC -mavx512f -mfma)
  endif()
  target_compile_definitions(sfs_core PUBLIC SFS_ENABLE_AVX512=1)
endif()

if(SFS_BUILD_VST3)
    # Steinberg VST3 SDK 3.8.1 (MIT), pinned to an immutable upstream commit.
    # Set SFS_VST3_SDK_ROOT to use a preinstalled recursive SDK checkout.
    set(SMTG_ENABLE_VST3_PLUGIN_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(SMTG_ENABLE_VST3_HOSTING_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(SMTG_ENABLE_VSTGUI_SUPPORT OFF CACHE BOOL "" FORCE)
    set(SMTG_CREATE_PLUGIN_LINK OFF CACHE BOOL "" FORCE)
    set(SMTG_RUN_VST_VALIDATOR OFF CACHE BOOL "" FORCE)

    if(SFS_VST3_SDK_ROOT)
        if(NOT EXISTS "${SFS_VST3_SDK_ROOT}/CMakeLists.txt")
            message(FATAL_ERROR "SFS_VST3_SDK_ROOT does not contain the VST3 SDK CMakeLists.txt")
        endif()
        add_subdirectory("${SFS_VST3_SDK_ROOT}"
                         "${CMAKE_BINARY_DIR}/vst3sdk" EXCLUDE_FROM_ALL)
    else()
        include(FetchContent)
        FetchContent_Declare(vst3sdk
            GIT_REPOSITORY https://github.com/steinbergmedia/vst3sdk.git
            GIT_TAG 3cdf9ca5d1f5b1b21e0a86832aa4abe55607bd96
            GIT_SUBMODULES_RECURSE TRUE
        )
        FetchContent_MakeAvailable(vst3sdk)
    endif()

    smtg_enable_vst3_sdk()

    set_target_properties(sfs_core sfs_dsp sfs_synthesis sfs_voice
        PROPERTIES POSITION_INDEPENDENT_CODE ON)

    smtg_add_vst3plugin(SampleFreeSynth
        src/VST3/version.h
        src/VST3/PluginCIDs.hpp
        src/VST3/PluginProcessor.hpp
        src/VST3/SampleFreeSynthProcessor.hpp
        src/VST3/SampleFreeSynthProcessor.cpp
        src/VST3/SampleFreeSynthController.hpp
        src/VST3/SampleFreeSynthController.cpp
        src/VST3/SampleFreeSynthEntry.cpp
        src/VST3/Vst3EditorEvent.hpp
        src/VST3/SampleFreeSynthEditor.hpp
        src/VST3/SampleFreeSynthEditor.cpp
    )
    target_include_directories(SampleFreeSynth PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(SampleFreeSynth PRIVATE
        sdk sfs_voice sfs_synthesis sfs_dsp sfs_core)
    if(WIN32)
        target_link_libraries(SampleFreeSynth PRIVATE user32 gdi32)
    endif()
    smtg_target_configure_version_file(SampleFreeSynth)

    if(WIN32)
        target_sources(SampleFreeSynth PRIVATE
            src/VST3/resource/win32resource.rc)
    endif()
endif()

if(SFS_BUILD_TESTS)
    enable_testing()
    add_executable(sfs_unit_tests tests/Unit/test_core.cpp)
    target_link_libraries(sfs_unit_tests PRIVATE sfs_measurement sfs_dsp sfs_core sfs_voice sfs_audio)
    target_include_directories(sfs_unit_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    if(MSVC)
        # Do not let the Release configuration compile away assert-based test
        # setup calls or checks in the smoke-test executable.
        target_compile_options(sfs_unit_tests PRIVATE /UNDEBUG)
    endif()
    add_test(NAME sfs_unit_tests COMMAND sfs_unit_tests)
    set_tests_properties(sfs_unit_tests PROPERTIES TIMEOUT 180)
endif()
