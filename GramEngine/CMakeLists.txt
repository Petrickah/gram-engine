cmake_minimum_required(VERSION 3.20)
project(GramEngine)

include(${CMAKE_CURRENT_LIST_DIR}/GramShaders.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/GramTextures.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/GramScenes.cmake)

# Pinned explicitly: Apple clang still defaults to C++14. C++20 for designated initializers
# (vk::...CreateInfo{ .field = ... }), the style the Khronos Vulkan tutorial uses.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# How vulkan.hpp is compiled, for every translation unit that includes it: the engine's and
# whatever links it (the game's Runtime includes engine headers with inline Vulkan code). Set on
# the targets as PUBLIC below, not with add_compile_definitions, which only reaches targets in this
# directory: the game, added from Game/Runtime, compiled vulkan.hpp without them.
# - VULKAN_HPP_NO_CONSTRUCTORS: vk:: structs become aggregates, so designated initializers work.
# - VULKAN_HPP_NO_EXCEPTIONS: errors come back as vk::Result; the enhanced calls (createShaderModuleUnique
#   & co., mapMemory) return a vk::ResultValue{ result, value } to check.
set(GRAM_VULKAN_HPP_DEFINITIONS
    VULKAN_HPP_NO_CONSTRUCTORS
    VULKAN_HPP_NO_EXCEPTIONS)

set(GRAM_CONFIG_DEFINITIONS
    $<$<CONFIG:Debug>:GRAM_CONFIG_DEBUG>
    $<$<CONFIG:Release>:GRAM_CONFIG_RELEASE>
    $<$<CONFIG:Final>:GRAM_CONFIG_FINAL>)

include(FetchContent)

# --- gram dependencies (managed, do not edit by hand) ---
# gram:dep:vulkan begin
find_package(Vulkan REQUIRED)
# gram:dep:vulkan end
# gram:dep:glfw3 begin
find_package(glfw3 CONFIG REQUIRED)
# gram:dep:glfw3 end
# gram:dep:glm begin
find_package(glm CONFIG REQUIRED)
# gram:dep:glm end
# gram:dep:imgui begin
find_package(imgui CONFIG REQUIRED)
# gram:dep:imgui end
# gram:dep:spdlog begin
FetchContent_Declare(
  spdlog
  GIT_REPOSITORY https://github.com/gabime/spdlog.git
  GIT_TAG v1.17.0
)
FetchContent_MakeAvailable(spdlog)
# gram:dep:spdlog end
# gram:dep:stb begin
find_package(Stb REQUIRED)
# gram:dep:stb end
# --- end gram dependencies ---

# --- OpenImageDenoise ---
# Intel's denoiser, from its prebuilt release packages (no vcpkg port; building it needs ISPC and TBB): one
# archive per platform, downloaded and unpacked at configure time, nothing compiled. Only where a package fits
# the compiler: macOS, Linux x86_64, Windows with MSVC. The Windows package is built with MSVC (its import
# libraries, its runtime), so a mingw build (cross-compiled from macOS, or --toolchain mingw) goes without. Where it's linked, every target
# linking GramRenderer gets GRAM_OIDN_ENABLED, the macro the code tests.
option(GRAM_OIDN "Link OpenImageDenoise where a prebuilt package exists for this platform" ON)
set(GRAM_OIDN_VERSION 2.5.1)
set(GRAM_OIDN_URL "")
if(GRAM_OIDN)
    if(APPLE AND CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
        set(GRAM_OIDN_URL  oidn-${GRAM_OIDN_VERSION}.arm64.macos.tar.gz)
        set(GRAM_OIDN_HASH 98e0aca8e7ab69e9f4f0191582a500fd8b0d9085d68662f18ab6469e934a6efd)
    elseif(APPLE)
        set(GRAM_OIDN_URL  oidn-${GRAM_OIDN_VERSION}.x86_64.macos.tar.gz)
        set(GRAM_OIDN_HASH a4341639005a33ce0d944bd7c771ce34de1465be7eb3189b7c3b5b0064429832)
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
        set(GRAM_OIDN_URL  oidn-${GRAM_OIDN_VERSION}.x86_64.linux.tar.gz)
        set(GRAM_OIDN_HASH 743c3e2aff8c220d5d70fe6cb970fb3d36f2702d2693c61d1d148e404cf37cd6)
    elseif(WIN32 AND MSVC)
        set(GRAM_OIDN_URL  oidn-${GRAM_OIDN_VERSION}.x64.windows.zip)
        set(GRAM_OIDN_HASH f11f91bc072a5e3a564515724cb72ab8fcfbc445c84a84c197ff9b16cc01396f)
    endif()
endif()

# The shared libraries the executable needs next to it, copied at configure time into <build dir>/libraries/,
# which gram copies next to the executable it places (gram_add_runtime_libraries below does it for an IDE
# project). OIDN loads its devices at runtime from its own folder, so they travel too: the CPU one, and the
# GPU ones of the platform (Metal; CUDA, HIP) for later. Left out: SYCL (Intel GPUs) and its runtime, and
# TBB's optional hwloc bindings. Each copied under the name the loader asks for (the soname: libtbb.so.12,
# not the libtbb.so.12.19 it links to), symlinks followed.
set(GRAM_RUNTIME_LIBRARIES "")
if(GRAM_OIDN_URL)
    FetchContent_Declare(oidn
        URL https://github.com/RenderKit/oidn/releases/download/v${GRAM_OIDN_VERSION}/${GRAM_OIDN_URL}
        URL_HASH SHA256=${GRAM_OIDN_HASH}
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    FetchContent_MakeAvailable(oidn)   # no CMakeLists.txt in the package: only downloaded and unpacked
    find_package(OpenImageDenoise ${GRAM_OIDN_VERSION} EXACT CONFIG REQUIRED PATHS ${oidn_SOURCE_DIR} NO_DEFAULT_PATH)

    set(v ${GRAM_OIDN_VERSION})
    if(APPLE)
        set(oidn_libraries lib/libOpenImageDenoise.2.dylib lib/libOpenImageDenoise_core.${v}.dylib
            lib/libOpenImageDenoise_device_cpu.${v}.dylib lib/libOpenImageDenoise_device_metal.${v}.dylib
            lib/libtbb.12.dylib)
    elseif(WIN32)
        set(oidn_libraries bin/OpenImageDenoise.dll bin/OpenImageDenoise_core.dll
            bin/OpenImageDenoise_device_cpu.dll bin/OpenImageDenoise_device_cuda.dll
            bin/OpenImageDenoise_device_hip.dll bin/tbb12.dll)
    else()
        set(oidn_libraries lib/libOpenImageDenoise.so.2 lib/libOpenImageDenoise_core.so.${v}
            lib/libOpenImageDenoise_device_cpu.so.${v} lib/libOpenImageDenoise_device_cuda.so.${v}
            lib/libOpenImageDenoise_device_hip.so.${v} lib/libtbb.so.12)
    endif()
    foreach(library ${oidn_libraries})
        get_filename_component(name ${library} NAME)
        configure_file(${oidn_SOURCE_DIR}/${library} ${CMAKE_BINARY_DIR}/libraries/${name} COPYONLY)
        list(APPEND GRAM_RUNTIME_LIBRARIES ${CMAKE_BINARY_DIR}/libraries/${name})
    endforeach()
endif()

# --- Streamline (DLSS Ray Reconstruction, Task 5.8, docs/interlude-5.5-dlss.md) ---
# NVIDIA's SDK for DLSS, from its release archive (the binaries aren't in its repository). Windows with MSVC only:
# the DLLs are NVIDIA's, signed, and the RTX GPUs DLSS needs are on the Windows machine. Nothing is linked: the game
# loads sl.interposer.dll itself (LoadLibrary + the PFun_sl* types of sl_core_api.h), so its Vulkan entry points
# can't shadow the loader's; this gives the headers and puts the DLLs next to the executable.
# The archive (276 MB, 508 unpacked) is downloaded once into the repository's git-ignored build/downloads/, shared
# by every build folder, and only what's used is unpacked. Its DLLs stay out of the repository: NVIDIA's RTX SDKs
# license allows them only inside an application, never on their own or under an open source license (this
# repository's MIT); they're fetched from NVIDIA at configure time instead, and make_release.py doesn't ship them.
option(GRAM_DLSS "Fetch NVIDIA Streamline for DLSS Ray Reconstruction (Windows, MSVC)" ON)
set(GRAM_STREAMLINE_DIR "")
if(GRAM_DLSS AND WIN32 AND MSVC)
    set(GRAM_STREAMLINE_VERSION 2.14.16)
    set(sl_hash    32041e51db0cab709a271b72a352281b690c2abbd669a827809401a5dd23956b)
    set(sl_archive ${CMAKE_CURRENT_LIST_DIR}/../build/downloads/streamline-sdk-v${GRAM_STREAMLINE_VERSION}.zip)
    set(sl_valid FALSE)
    if(EXISTS ${sl_archive})
        file(SHA256 ${sl_archive} sl_found)
        if(sl_found STREQUAL sl_hash)
            set(sl_valid TRUE)
        endif()
    endif()
    if(NOT sl_valid)
        message(STATUS "Streamline ${GRAM_STREAMLINE_VERSION}: downloading (276 MB) into ${sl_archive}")
        file(DOWNLOAD https://github.com/NVIDIA-RTX/Streamline/releases/download/v${GRAM_STREAMLINE_VERSION}/streamline-sdk-v${GRAM_STREAMLINE_VERSION}.zip
            ${sl_archive} EXPECTED_HASH SHA256=${sl_hash} STATUS sl_status)
        list(GET sl_status 0 sl_code)
        if(NOT sl_code EQUAL 0)
            message(FATAL_ERROR "Streamline: the download failed (${sl_status}); configure with -DGRAM_DLSS=OFF to build without it")
        endif()
    endif()

    # The production DLLs (signed: Streamline refuses unsigned plugins outside development builds): the interposer
    # (the API), its common plugin, the DLSS-RR plugin and NGX's Ray Reconstruction model.
    set(sl_libraries bin/x64/sl.interposer.dll bin/x64/sl.common.dll bin/x64/sl.dlss_d.dll bin/x64/nvngx_dlssd.dll)
    set(GRAM_STREAMLINE_DIR ${CMAKE_BINARY_DIR}/_deps/streamline-${GRAM_STREAMLINE_VERSION})
    if(NOT EXISTS ${GRAM_STREAMLINE_DIR}/include/sl.h)
        file(ARCHIVE_EXTRACT INPUT ${sl_archive} DESTINATION ${GRAM_STREAMLINE_DIR}
            PATTERNS include/* docs/ProgrammingGuide*.md license.txt bin/x64/nvngx_dlss.license.txt ${sl_libraries})
    endif()
    foreach(library ${sl_libraries})
        get_filename_component(name ${library} NAME)
        configure_file(${GRAM_STREAMLINE_DIR}/${library} ${CMAKE_BINARY_DIR}/libraries/${name} COPYONLY)
        list(APPEND GRAM_RUNTIME_LIBRARIES ${CMAKE_BINARY_DIR}/libraries/${name})
    endforeach()
    message(STATUS "Streamline ${GRAM_STREAMLINE_VERSION}: ${GRAM_STREAMLINE_DIR}")
endif()
set_property(GLOBAL PROPERTY GRAM_RUNTIME_LIBRARIES ${GRAM_RUNTIME_LIBRARIES})

# gram_add_runtime_libraries(<target>): called by the module that owns the executable, after
# add_subdirectory(GramEngine). The engine's shared libraries (GRAM_RUNTIME_LIBRARIES) are looked for next to
# the executable (the rpath: @executable_path, $ORIGIN; Windows always looks there first), and copied there
# after a build, for an IDE project's executable (`gram build` copies <build dir>/libraries/ itself).
function(gram_add_runtime_libraries target)
    get_property(libraries GLOBAL PROPERTY GRAM_RUNTIME_LIBRARIES)
    if(NOT libraries)
        return()
    endif()
    if(APPLE)
        set_property(TARGET ${target} APPEND PROPERTY BUILD_RPATH "@executable_path")
    elseif(UNIX)
        # An RPATH, not the RUNPATH today's linkers write: a RUNPATH only finds the executable's own dependencies
        # (libOpenImageDenoise.so.2), while an RPATH is searched for theirs too (its _core, whose own RPATH is
        # $ORIGIN/../lib, a folder the game doesn't have). macOS's @rpath is inherited like that already.
        set_property(TARGET ${target} APPEND PROPERTY BUILD_RPATH "$ORIGIN")
        target_link_options(${target} PRIVATE "LINKER:--disable-new-dtags")
    endif()
    gram_copy_next_to(${target} . ${libraries})
endfunction()

# --- Gram Engine ---
add_library(GramRenderer STATIC
    src/Gram/Renderer/Streamline/Streamline.cpp
    src/Gram/Renderer/BenchmarkRecorder.cpp
    src/Gram/Renderer/VulkanBuffer.cpp
    src/Gram/Renderer/VulkanAccelerationStructure.cpp
    src/Gram/Renderer/VulkanDevice.cpp
    src/Gram/Renderer/VulkanFrame.cpp
    src/Gram/Renderer/VulkanImage.cpp
    src/Gram/Renderer/VulkanImGui.cpp
    src/Gram/Renderer/VulkanInstance.cpp
    src/Gram/Renderer/VulkanPipeline.cpp
    src/Gram/Renderer/VulkanPresentPass.cpp
    src/Gram/Renderer/VulkanProfiler.cpp
    src/Gram/Renderer/VulkanRenderer.cpp
    src/Gram/Renderer/VulkanRenderTarget.cpp
    src/Gram/Renderer/VulkanShader.cpp
    src/Gram/Renderer/VulkanSurface.cpp
    src/Gram/Renderer/VulkanSwapchain.cpp
)
target_include_directories(GramRenderer PUBLIC include)
# stb_image is an implementation detail of VulkanImage.cpp (its only user): kept out of the public headers.
target_include_directories(GramRenderer PRIVATE ${Stb_INCLUDE_DIR})
target_compile_definitions(GramRenderer PUBLIC ${GRAM_VULKAN_HPP_DEFINITIONS} ${GRAM_CONFIG_DEFINITIONS})
target_link_libraries(GramRenderer PUBLIC glfw Vulkan::Vulkan glm::glm imgui::imgui spdlog::spdlog)
if(GRAM_OIDN_URL)
    target_link_libraries(GramRenderer PUBLIC OpenImageDenoise)
    target_compile_definitions(GramRenderer PUBLIC GRAM_OIDN_ENABLED)
endif()
if(GRAM_STREAMLINE_DIR)
    # Headers only (sl.h, sl_dlss_d.h, sl_helpers_vk.h…): the code tests GRAM_DLSS_ENABLED and loads the DLLs itself.
    target_include_directories(GramRenderer PUBLIC ${GRAM_STREAMLINE_DIR}/include)
    target_compile_definitions(GramRenderer PUBLIC GRAM_DLSS_ENABLED)
endif()
target_precompile_headers(GramRenderer PUBLIC include/Gram/Renderer/Common.hpp)

add_library(GramScripting STATIC
    src/Gram/Scripting/Assets/Mesh.cpp
    src/Gram/Scripting/ECS/Component.cpp
    src/Gram/Scripting/ECS/System.cpp
    src/Gram/Scripting/ECS/World.cpp
    src/Gram/Scripting/Math/BVHTree.cpp
    src/Gram/Scripting/HostAPI.cpp
    src/Gram/Scripting/GameAPI.cpp
)
target_include_directories(GramScripting PUBLIC include)
target_compile_definitions(GramScripting PUBLIC ${GRAM_VULKAN_HPP_DEFINITIONS} ${GRAM_CONFIG_DEFINITIONS})
target_link_libraries(GramScripting PUBLIC glm::glm imgui::imgui spdlog::spdlog)
target_precompile_headers(GramScripting PUBLIC include/Gram/Scripting/Common.hpp)

# The engine as one target for runtime/editor modules: PUBLIC so whatever links GramEngine also
# gets its headers and the component libraries (the game's Runtime/src/main.cpp includes
# Gram/EntryPoint.hpp, GLFWApplication and VulkanRenderer directly).
add_library(GramEngine STATIC
    src/Gram/Application/GLFWApplication.cpp
    src/Gram/Editor/Editor.cpp
    src/Gram/Editor/EditorToolbar.cpp
    src/Gram/Editor/InspectorPanel.cpp
    src/Gram/Editor/LoggerPanel.cpp
    src/Gram/Editor/OutlinerPanel.cpp
    src/Gram/Editor/ProfilerPanel.cpp
    src/Gram/Editor/SystemsPanel.cpp
    src/Gram/Editor/ViewportPanel.cpp
    src/Gram/Logging/GramLogger.cpp
    src/Gram/Platform.cpp
)
target_include_directories(GramEngine PUBLIC include)
target_compile_definitions(GramEngine PUBLIC ${GRAM_VULKAN_HPP_DEFINITIONS} ${GRAM_CONFIG_DEFINITIONS})
target_link_libraries(GramEngine PUBLIC GramScripting GramRenderer)

# Final ships without a console window next to the game; Debug and Release keep it, for the logs. An
# INTERFACE link option: it lands on the executable linking GramEngine (the game), whatever it's called.
# The entry point stays main (EntryPoint.hpp): MSVC's windows subsystem would look for WinMain, so it's
# told to start at main's CRT startup instead; mingw already enters through WinMain.
set(GRAM_FINAL_WINDOWS $<AND:$<CONFIG:Final>,$<PLATFORM_ID:Windows>>)
target_link_options(GramEngine INTERFACE
    $<$<AND:${GRAM_FINAL_WINDOWS},$<CXX_COMPILER_ID:MSVC>>:/SUBSYSTEM:WINDOWS>
    $<$<AND:${GRAM_FINAL_WINDOWS},$<CXX_COMPILER_ID:MSVC>>:/ENTRY:mainCRTStartup>
    $<$<AND:${GRAM_FINAL_WINDOWS},$<CXX_COMPILER_ID:GNU>>:-mwindows>)
target_precompile_headers(GramEngine PUBLIC include/Gram/Common.hpp)