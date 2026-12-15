# Lila's title bar on a hidden native window: the Windows platform, never shown.
add_executable(lila_window_frame_tests test_window_frame.cpp)
target_link_libraries(lila_window_frame_tests PRIVATE LilaUI doctest::doctest)
lila_deploy_qt(lila_window_frame_tests)
add_test(NAME lila_window_frame_tests COMMAND lila_window_frame_tests)
