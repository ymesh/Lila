add_executable(lila_learn_tests
    main.cpp
    test_aliases.cpp
    test_lessons.cpp
    test_learn_pipeline.cpp)
target_link_libraries(lila_learn_tests PRIVATE LilaScene doctest::doctest)
target_include_directories(lila_learn_tests PRIVATE ${CMAKE_SOURCE_DIR}/tests)
add_test(NAME lila_learn_tests COMMAND lila_learn_tests)

# Lessons are tests: every built-in lesson, and the fixture recorded over MCP, replayed and checked.
add_test(NAME lila_learn_verify_lessons COMMAND lilabatch --quiet --verify-lessons ${CMAKE_CURRENT_SOURCE_DIR}/fixtures)
set_tests_properties(lila_learn_verify_lessons PROPERTIES ENVIRONMENT "LILA_CRASH_NO_UI=1;LILA_NO_STUB_WRITE=1")

# No public name a release had may disappear without an alias (compat/releases/<version>/registry.json).
add_test(NAME lila_compat_registry COMMAND lilabatch --quiet -c "p = compatCheck(dir=r'${CMAKE_SOURCE_DIR}/compat/releases'); [print(x) for x in p]; assert not p, 'public names lost without an alias'")
set_tests_properties(lila_compat_registry PROPERTIES ENVIRONMENT "LILA_CRASH_NO_UI=1;LILA_NO_STUB_WRITE=1")
