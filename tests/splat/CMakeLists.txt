find_package(ZLIB REQUIRED)
find_package(zstd CONFIG REQUIRED)

add_executable(lila_splat_tests
    main.cpp
    SynthScene.h
    test_splat_collision.cpp
    test_splat_files.cpp
    test_splat_node.cpp)
target_link_libraries(lila_splat_tests PRIVATE LilaScene doctest::doctest ZLIB::ZLIB zstd::libzstd)
add_test(NAME lila_splat_tests COMMAND lila_splat_tests)
