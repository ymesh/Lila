add_executable(lila_seq_tests
    main.cpp
    test_seq.cpp
    test_seq_nodes.cpp)
target_link_libraries(lila_seq_tests PRIVATE LilaScene doctest::doctest)
add_test(NAME lila_seq_tests COMMAND lila_seq_tests)

find_package(Alembic CONFIG REQUIRED)
add_executable(lila_alembic_tests
    main_alembic.cpp
    test_abc_reference.cpp)
target_include_directories(lila_alembic_tests PRIVATE ${CMAKE_SOURCE_DIR}/tests)
target_link_libraries(lila_alembic_tests PRIVATE LilaScene Alembic::Alembic doctest::doctest)
add_test(NAME lila_alembic_tests COMMAND lila_alembic_tests)
