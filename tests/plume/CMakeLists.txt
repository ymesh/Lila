# The Plume extension: the solver compiled in directly, and the package driven through its commands.
add_executable(lila_plume_tests main.cpp test_solver.cpp test_plume.cpp test_graph.cpp ${CMAKE_SOURCE_DIR}/extensions/Plume/Solver.cpp)
target_include_directories(lila_plume_tests PRIVATE ${CMAKE_SOURCE_DIR}/extensions/Plume)
target_link_libraries(lila_plume_tests PRIVATE LilaUI doctest::doctest)
add_dependencies(lila_plume_tests lila_plume_extension)
target_compile_definitions(lila_plume_tests PRIVATE LILA_TEST_PLUME_PACKAGE="$<TARGET_FILE_DIR:lila_plume_extension>")
add_test(NAME lila_plume_tests COMMAND lila_plume_tests)
