# The interpreter with the command table alone: no scene, and no commands but the fakes the tests register.
add_executable(lila_mayacompat_mel_tests
    main.cpp
    test_mel_builtins.cpp
    test_mel_commands.cpp
    test_mel_language.cpp
    test_mel_procs.cpp
    ${CMAKE_SOURCE_DIR}/src/mayacompat/MayaCompat.cpp
    $<TARGET_OBJECTS:lila_mayamel>)
target_compile_definitions(lila_mayacompat_mel_tests PRIVATE LILA_SCENE_EXPORTS)
target_link_libraries(lila_mayacompat_mel_tests PRIVATE LilaFoundation doctest::doctest)
add_test(NAME lila_mayacompat_mel_tests COMMAND lila_mayacompat_mel_tests)
