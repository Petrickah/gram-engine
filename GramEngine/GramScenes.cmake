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