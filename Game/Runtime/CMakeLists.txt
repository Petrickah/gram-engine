cmake_minimum_required(VERSION 3.20)
project(Runtime)

# Pinned explicitly: Apple clang still defaults to C++14. C++20 for designated initializers,
# the style the Khronos Vulkan tutorial uses.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(FetchContent)

# --- gram dependencies (managed, do not edit by hand) ---
# gram:dep:GramEngine begin
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../../GramEngine ${CMAKE_CURRENT_BINARY_DIR}/GramEngine)
# gram:dep:GramEngine end
# --- end gram dependencies ---

# The compute ray tracer (RayTracePass, RayTracer.hlsl: the software BVH and its ray query variant), the scene's first
# path since Wave 2. Optional since Task 5.5 step 7: the ray tracing pipeline (RayTracingPass) is the main one, where
# the device has it; without this option a device with no ray tracing pipeline (the Mac) draws no scene until Wave 6's
# rasterizer. OFF since step 8 (2026-12-08), which compared the three paths: turn it ON here to compare them again.
option(GRAM_COMPUTE_RAY_TRACER "Build the compute ray tracer (software BVH and ray queries)" OFF)

add_executable(Runtime src/main.cpp src/TrianglePass.cpp src/RayTracingScene.cpp src/RayTracingPass.cpp src/SkySun.cpp src/DenoisePass.cpp src/TemporalPass.cpp src/DlssRRPass.cpp)
if(GRAM_COMPUTE_RAY_TRACER)
    target_sources(Runtime PRIVATE src/RayTracePass.cpp)
    target_compile_definitions(Runtime PRIVATE GRAM_COMPUTE_RAY_TRACER)
endif()
# Content/ holds the game's generated component header (Components.generated.hpp).
target_include_directories(Runtime PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../Content)
target_precompile_headers(Runtime PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../GramEngine/include/Gram/Application/Common.hpp)

# Every shader has a .pass.ron, so gram lists them all in Content/Shaders.generated.cmake (written by
# `gram build` before CMake runs).
# The engine's shared libraries (OpenImageDenoise and its devices, where the platform has it) next to the executable.
gram_add_runtime_libraries(Runtime)

include(${CMAKE_CURRENT_SOURCE_DIR}/../Content/Shaders.generated.cmake)
gram_add_content_shaders(Runtime)

gram_add_texture(Runtime ${CMAKE_CURRENT_SOURCE_DIR}/../Content/textures/texture.jpg)
gram_add_texture(Runtime ${CMAKE_CURRENT_SOURCE_DIR}/../Content/textures/autumn_field_puresky_4k.hdr)

gram_add_scene(Runtime ${CMAKE_CURRENT_SOURCE_DIR}/../Content/scenes/random-objects/random-objects.obj)
gram_add_scene(Runtime ${CMAKE_CURRENT_SOURCE_DIR}/../Content/scenes/random-objects/random-objects.mtl)
gram_add_scene(Runtime ${CMAKE_CURRENT_SOURCE_DIR}/../Content/scenes/cornell-box-suzanne/cornell-box-suzanne.obj)
gram_add_scene(Runtime ${CMAKE_CURRENT_SOURCE_DIR}/../Content/scenes/cornell-box-suzanne/cornell-box-suzanne.mtl)
gram_add_scene(Runtime ${CMAKE_CURRENT_SOURCE_DIR}/../Content/scenes/cornell-box-dragon/cornell-box-dragon.obj)
gram_add_scene(Runtime ${CMAKE_CURRENT_SOURCE_DIR}/../Content/scenes/cornell-box-dragon/cornell-box-dragon.mtl)
gram_add_scene(Runtime ${CMAKE_CURRENT_SOURCE_DIR}/../Content/scenes/cubes/cubes.obj)
gram_add_scene(Runtime ${CMAKE_CURRENT_SOURCE_DIR}/../Content/scenes/cubes/cubes.mtl)

# Crytek's Sponza (Task 5.12), from Morgan McGuire's Computer Graphics Archive: CC BY 3.0, Content/scenes/sponza/NOTICE.md.
gram_download_scene(Runtime sponza
    URL    https://casual-effects.com/g3d/data10/common/model/crytek_sponza/sponza.zip
    SHA256 da005cbee0be2df2abc8513f3ceb61bcb6f69aac112babcd9c00169a27c2770c
    FILES  sponza.obj sponza.mtl)

# Amazon Lumberyard's Bistro (Task 5.12), Morgan McGuire's remaster from his Computer Graphics Archive: CC BY 4.0,
# Content/scenes/bistro/NOTICE.md. Five archives, each into its own folder: the .mtl files reach the textures through
# ..\BuildingTextures\ and the like, so the .obj files sit in Exterior/ and Interior/ next to the texture folders.
gram_download_scene(Runtime bistro
    ARCHIVES
        https://casual-effects.com/g3d/data10/research/model/bistro/Exterior.zip
        f612ba0d8a65811afe0d48a023d31e5b43ac40b78e9b12d15e2b7dc8923c29d4 Exterior
        https://casual-effects.com/g3d/data10/research/model/bistro/Interior.zip
        3faa41f8d6860d1267268348d44d2b74c64a8bfb55dd4b03c562a70ab83b1062 Interior
        https://casual-effects.com/g3d/data10/research/model/bistro/BuildingTextures
        16538a37f34cadec5665d97e5b77ef3581d67ab674b33b9caeef1d277cbde6bf BuildingTextures
        https://casual-effects.com/g3d/data10/research/model/bistro/OtherTextures
        0806fee3eeb0e14cd501582edbd2d5caf33c5416a62a871e0f126391096f5c58 OtherTextures
        https://casual-effects.com/g3d/data10/research/model/bistro/PropTextures
        a179e4ee6367d2b518c4978d7e2e690c59503861634d67d0da8bacfa7196571a PropTextures
    FILES Exterior/exterior.obj Exterior/exterior.mtl Interior/interior.obj Interior/interior.mtl)

# gram:link:GramEngine begin
target_link_libraries(Runtime PRIVATE GramEngine)
# gram:link:GramEngine end
