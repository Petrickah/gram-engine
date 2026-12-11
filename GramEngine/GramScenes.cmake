# --- scenes ---
# A collection of objects the game loads at runtime (it reads the .obj and .mtl exports as is and constructs meshes).
# Copied into <top-level build dir>/scenes/, which gram copies next to the build executtable, so the
# game opens them as <workspace>/scenes/<scene name>. Stopgap, like the shaders, until gram
# grows a dedicated asset module kind.

# gram_add_scene(<target> <source>): called by the module that owns the scene (the game, for
# its own content), after add_subdirectory(GramEngine). Copies <source> (a directory path, relative
# to the caller's CMakeLists or absolute: the game keeps its scenes in Content/scenes/) into
# the scenes folder, before <target> is built and again whenever the files change.
function(gram_add_scene target source)
    get_filename_component(source ${source} ABSOLUTE BASE_DIR ${CMAKE_CURRENT_SOURCE_DIR})
    get_filename_component(scene ${source} NAME)
    set(dir ${CMAKE_BINARY_DIR}/scenes)
    set(output ${dir}/${scene})
    add_custom_command(
        OUTPUT  ${output}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${dir}
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${source} ${output}
        DEPENDS ${source}
        COMMENT "Copying scene ${scene}"
        VERBATIM
    )
    string(MAKE_C_IDENTIFIER ${scene} id)
    add_custom_target(${target}_${id}_scene DEPENDS ${output})
    add_dependencies(${target} ${target}_${id}_scene)
    gram_copy_next_to(${target} scenes ${output})
endfunction()

# The repository's git-ignored build/downloads/, shared by every build folder (Streamline's archive is there too).
# A cache variable: the functions below run in the game's directory, which doesn't see GramEngine's variables.
set(GRAM_DOWNLOADS_DIR ${CMAKE_CURRENT_LIST_DIR}/../build/downloads CACHE INTERNAL "")
option(GRAM_DOWNLOAD_SCENES "Download the scenes Gram doesn't keep in its repository (Sponza: 78 MB)" ON)

# gram_download_scene(<target> <name> URL <url> SHA256 <hash> FILES <file>...): a scene too large for the
# repository, or made by someone else, fetched at configure time instead of kept in Content/scenes/. The archive is
# downloaded once into build/downloads/<name>.zip (checked by its SHA-256, again whenever it's there) and unpacked
# once into build/downloads/<name>/ (again when one of FILES, paths inside the archive, is missing). The whole folder,
# textures included, is then copied into the build dir's scenes/<name>/ (only what changed), so the game finds it as
# <workspace>/scenes/<name>/. A failed download is a warning: the game builds without the scene, which then loads
# empty. Its licence and credits: Content/scenes/<name>/NOTICE.md.
function(gram_download_scene target name)
    cmake_parse_arguments(PARSE_ARGV 2 arg "" "URL;SHA256" "FILES")
    if(NOT GRAM_DOWNLOAD_SCENES)
        return()
    endif()

    set(archive ${GRAM_DOWNLOADS_DIR}/${name}.zip)
    set(valid FALSE)
    if(EXISTS ${archive})
        file(SHA256 ${archive} found)
        if(found STREQUAL arg_SHA256)
            set(valid TRUE)
        endif()
    endif()
    if(NOT valid)
        message(STATUS "Scene ${name}: downloading ${arg_URL} into ${archive}")
        file(DOWNLOAD ${arg_URL} ${archive} EXPECTED_HASH SHA256=${arg_SHA256} STATUS status)
        list(GET status 0 code)
        if(NOT code EQUAL 0)
            message(WARNING "Scene ${name}: the download failed (${status}); building without it")
            return()
        endif()
    endif()

    set(dir ${GRAM_DOWNLOADS_DIR}/${name})
    set(unpacked TRUE)
    foreach(file ${arg_FILES})
        if(NOT EXISTS ${dir}/${file})
            set(unpacked FALSE)
        endif()
    endforeach()
    if(NOT unpacked)
        file(ARCHIVE_EXTRACT INPUT ${archive} DESTINATION ${dir})
    endif()

    # At configure time (file(COPY) skips what's already there with the same time stamp), then next to an IDE
    # project's executable after each build (gram copies the build dir's scenes/ itself).
    file(COPY ${dir}/ DESTINATION ${CMAKE_BINARY_DIR}/scenes/${name})
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different ${CMAKE_BINARY_DIR}/scenes/${name} $<TARGET_FILE_DIR:${target}>/scenes/${name}
        VERBATIM
    )
    message(STATUS "Scene ${name}: ${dir}")
endfunction()
