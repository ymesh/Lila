# The NeDO learned optimizer: network parity against PyTorch, and the deformable solver built on it.
add_executable(lila_nedo_tests main.cpp test_network.cpp test_deformable.cpp)
target_link_libraries(lila_nedo_tests PRIVATE LilaScene doctest::doctest)
add_test(NAME lila_nedo_tests COMMAND lila_nedo_tests)
