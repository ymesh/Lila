add_executable(lila_link_tests
    main.cpp
    test_link.cpp
    test_spline.cpp
    test_placements.cpp
    test_expression_rig.cpp
    test_tile_send.cpp
    test_pcg_send.cpp
    test_material_parents.cpp
    test_plugin_install.cpp
    test_build_tools.cpp)
target_link_libraries(lila_link_tests PRIVATE LilaScene doctest::doctest)
add_test(NAME lila_link_tests COMMAND lila_link_tests)
