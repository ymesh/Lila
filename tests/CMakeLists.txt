# doctest names its tests by __LINE__ on Clang 22+ (which warns about __COUNTER__), so test files sharing a unity batch
# clash. Must come before any test target or subdirectory.
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 22)
    add_compile_definitions(DOCTEST_COUNTER=__COUNTER__)
    add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-Wno-c2y-extensions>)
endif()

add_executable(lila_tests
    main.cpp
    test_graph.cpp
    test_prefs.cpp
    test_formats.cpp
    test_file_types.cpp
    test_scene_version.cpp
    test_references.cpp
    test_meshes.cpp
    test_modeling.cpp
    test_normal_frames.cpp
    test_orient_pivot.cpp
    test_knife.cpp
    test_step_history.cpp
    test_command_history.cpp
    test_conform.cpp
    test_modifiers.cpp
    test_array_modifier.cpp
    test_draw_batches.cpp
    test_modstack.cpp
    test_instancing.cpp
    test_duplicate.cpp
    test_user_attrs.cpp
    test_attr_authoring.cpp
    test_ink.cpp
    test_lighting_channels.cpp
    test_component_values.cpp
    test_scene_graph.cpp
    test_unreal_components.cpp
    test_array_group.cpp
    test_docs.cpp
    test_dds.cpp
    test_image_read.cpp
    test_samples.cpp
    test_user_docs.cpp
    test_transfer.cpp
    test_boolean.cpp
    test_fracture.cpp
    test_gate.cpp
    test_autobevel.cpp
    test_debevel.cpp
    test_edit_bakes.cpp
    test_measure.cpp
    test_debug_draw.cpp
    test_surface_snap.cpp
    test_geometry_snap.cpp
    test_volume_material.cpp
    test_imageplane.cpp
    test_hotkeys.cpp
    test_keymaps.cpp
    test_maya_hotkeys.cpp
    test_display.cpp
    test_display_aids.cpp
    test_icon_bars.cpp
    test_preselect.cpp
    test_layouts.cpp
    test_themes.cpp
    test_telemetry.cpp
    test_credits.cpp
    test_toolkit.cpp
    test_modeling_defaults.cpp
    test_symmetry.cpp
    test_radial_symmetry.cpp
    test_slide.cpp
    test_softselect.cpp
    test_gizmo.cpp
    test_history.cpp
    test_undo_record.cpp
    test_crash.cpp
    test_component_query.cpp
    test_outliner.cpp
    test_outliner_filter.cpp
    test_value_reset.cpp
    test_progress.cpp
    test_scene_scripts.cpp
    test_camera_history.cpp
    test_options.cpp
    test_extrude.cpp
    test_hud.cpp
    test_backdrop.cpp
    test_tearoff.cpp
    test_user_menus.cpp
    test_features.cpp
    test_visibility.cpp
    test_display_layers.cpp
    test_object_display.cpp
    test_object_sets.cpp
    test_turntable.cpp
    test_create_select.cpp
    test_primitive_axis.cpp
    test_camera.cpp
    test_georef.cpp
    test_geo_sidecar.cpp
    test_pointcloud.cpp
    test_3dtiles.cpp
    test_ifc.cpp
    test_light.cpp
    test_showcase.cpp
    test_post2.cpp
    test_atmosphere.cpp
    test_float_precision.cpp
    test_pieces.cpp
    test_manifold_input.cpp
    test_locks.cpp
    test_paths.cpp
    test_project_textures.cpp
    test_text_match.cpp
    test_ui_registries.cpp
    test_graph_backends.cpp
    test_viewport_ext.cpp
    test_select_paths.cpp
    test_isolation.cpp
    test_diagnostics.cpp
    test_smart_join.cpp
    test_batch_rename.cpp
    test_change_stream.cpp
    test_batch_run.cpp
    test_node_paths.cpp
    test_select_strokes.cpp
    test_render_textures.cpp)
target_link_libraries(lila_tests PRIVATE LilaUI doctest::doctest)
find_package(miniz CONFIG REQUIRED)
target_link_libraries(lila_tests PRIVATE miniz::miniz)
# test_pointcloud writes an E57 to read back.
find_package(E57Format CONFIG REQUIRED)
target_link_libraries(lila_tests PRIVATE E57Format)
target_compile_definitions(lila_tests PRIVATE LILA_TEST_E57_DATA="${CMAKE_SOURCE_DIR}/tests/data/e57" LILA_TEST_3DTILES_DATA="${CMAKE_SOURCE_DIR}/tests/data/3dtiles"
                                             LILA_TEST_IMAGE_DATA="${CMAKE_SOURCE_DIR}/tests/data/image")
# The batch run tests start real lilabatch workers.
add_dependencies(lila_tests lilabatch)
add_test(NAME lila_tests COMMAND lila_tests)
# Two sources of one target defining the same file-local name break unity builds once a chunk boundary moves.
add_test(NAME lila_unity_clashes COMMAND ${Python_EXECUTABLE} -I ${CMAKE_SOURCE_DIR}/scripts/unity_clashes.py --build ${CMAKE_BINARY_DIR})
# Fails when a Qt bump leaves the bundled PySide6 behind or it starts loading its own Qt.
if(LILA_PYSIDE AND WIN32)
    add_test(NAME lila_pyside_python COMMAND lilabatch --batch ${CMAKE_SOURCE_DIR}/python/tests/test_pyside.py
             CONFIGURATIONS Release RelWithDebInfo)
    set_tests_properties(lila_pyside_python PROPERTIES ENVIRONMENT "LILA_CONFIG_DIR=${CMAKE_CURRENT_BINARY_DIR}/pyside_cfg")
    # A settings change still queued when the window closes reaches its listeners during extension unload.
    add_test(NAME lila_quit_with_queued_prefs
             COMMAND lila -c "import time, lila.prefs as p; from PySide6 import QtCore, QtWidgets; QtCore.QTimer.singleShot(500, lambda: (p.set('general', '/test/quitWithQueuedPrefs', time.time()), QtWidgets.QApplication.quit()))"
             CONFIGURATIONS Release RelWithDebInfo)
    set_tests_properties(lila_quit_with_queued_prefs PROPERTIES TIMEOUT 120
                         ENVIRONMENT "LILA_CONFIG_DIR=${CMAKE_CURRENT_BINARY_DIR}/quit_prefs_cfg;QT_QPA_PLATFORM=offscreen;LILA_CRASH_NO_UI=1")
endif()
# The telemetry Worker's credits rules; needs Node 22.5+ for node:sqlite.
find_program(LILA_NODE node)
if(LILA_NODE)
    add_test(NAME lila_worker_tests COMMAND ${LILA_NODE} --test test/credits.test.js
             WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}/services/telemetry-worker)
endif()

if(WIN32)
    # Real crashes of a helper process, checked through the watchdog's report; kept out of lila_tests for speed.
    add_executable(lila_crashtest crash_helper.cpp)
    target_link_libraries(lila_crashtest PRIVATE LilaFoundation)
    add_executable(lila_crash_tests test_crash_watch.cpp)
    target_link_libraries(lila_crash_tests PRIVATE LilaFoundation doctest::doctest)
    add_dependencies(lila_crash_tests lila_crashtest lilacrash lilawer)
    add_test(NAME lila_crash_tests COMMAND lila_crash_tests)
endif()

add_subdirectory(math)
add_subdirectory(geo)
add_subdirectory(curve)
add_subdirectory(layout)
add_subdirectory(panels)
add_subdirectory(vcs)
add_subdirectory(editor)
add_subdirectory(docks)
if(WIN32)
    add_subdirectory(window_frame)
endif()
add_subdirectory(extensions)
add_subdirectory(terminal)
add_subdirectory(hk)
add_subdirectory(link)
add_subdirectory(fbx)
add_subdirectory(gltf)
add_subdirectory(collada)
add_subdirectory(seq)
add_subdirectory(bake)
add_subdirectory(tex)
add_subdirectory(anim)
add_subdirectory(media)
add_subdirectory(sim)
add_subdirectory(nedo)
if(TARGET lila_puppeteer_extension)
    add_subdirectory(puppeteer_anim)
    add_subdirectory(puppeteer)
endif()
add_subdirectory(uv)
add_subdirectory(rig)
add_subdirectory(rigtemplates)
add_subdirectory(retarget)
add_subdirectory(motion)
add_subdirectory(rigmath)
add_subdirectory(gn)
add_subdirectory(slots)
if(LILA_VOLUMES)
    add_subdirectory(nanovdb)
    add_subdirectory(plume)
endif()
add_subdirectory(goz)
add_subdirectory(cad)
add_subdirectory(print)
add_subdirectory(retopo)
add_subdirectory(learn)
add_subdirectory(clay)
add_subdirectory(groom)
add_subdirectory(groomlab)
add_subdirectory(sculpt)
add_subdirectory(vcolor)
add_subdirectory(brush)
add_subdirectory(deform)
add_subdirectory(splat)
add_subdirectory(materials)
add_subdirectory(stylised)
add_subdirectory(large_world)
add_subdirectory(viewport_renderers)
add_subdirectory(fbxskin)
add_subdirectory(maya)
add_subdirectory(mayacompat)
add_subdirectory(blend)
add_subdirectory(agentic)
add_subdirectory(foliage)
add_subdirectory(masonry)
add_subdirectory(tailor)
add_subdirectory(tailor_gpu)
add_subdirectory(trim)
add_subdirectory(stagehand)
add_subdirectory(seamwork)
add_subdirectory(settlement)
add_subdirectory(openworld)
add_subdirectory(buildings)
add_subdirectory(crowds)
add_subdirectory(groundtiles)
add_subdirectory(blockwork)
add_subdirectory(weathering)
add_subdirectory(terrain)
add_subdirectory(attributes)
if(LILA_USD)
    add_subdirectory(usd)
endif()
