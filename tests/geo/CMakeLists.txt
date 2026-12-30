find_package(Eigen3 CONFIG REQUIRED)
find_package(TBB CONFIG REQUIRED)
add_executable(lila_geo_tests
    main.cpp
    test_bevel.cpp
    test_bridge.cpp
    test_coplanar.cpp
    test_bounding.cpp
    test_bvh.cpp
    test_cross_section.cpp
    test_ink_strokes.cpp
    test_intersect.cpp
    test_knife.cpp
    test_loop_tools.cpp
    test_mesh.cpp
    test_proxy_normals.cpp
    test_multibox.cpp
    test_normals.cpp
    test_obj.cpp
    test_ops.cpp
    test_primitives.cpp
    test_radial_symmetry.cpp
    test_split_random.cpp
    test_stl_ply.cpp
    test_surface_cholesky.cpp
    test_triangulate.cpp)
target_link_libraries(lila_geo_tests PRIVATE LilaScene doctest::doctest Eigen3::Eigen TBB::tbb)
add_test(NAME lila_geo_tests COMMAND lila_geo_tests)
