# The Tailor extension's garment core: solver, fabrics, meshing and pattern import compiled in directly, no scene needed.
add_executable(lila_tailor_tests main.cpp test_cloth_solver.cpp test_nedo.cpp test_meshing.cpp test_garmentcode.cpp test_blocks.cpp test_surface.cpp test_pattern.cpp test_details.cpp
    ${CMAKE_SOURCE_DIR}/extensions/Tailor/ClothSolver.cpp
    ${CMAKE_SOURCE_DIR}/extensions/Tailor/Fabrics.cpp
    ${CMAKE_SOURCE_DIR}/extensions/Tailor/Meshing.cpp
    ${CMAKE_SOURCE_DIR}/extensions/Tailor/GarmentCodeImport.cpp
    ${CMAKE_SOURCE_DIR}/extensions/Tailor/Blocks.cpp
    ${CMAKE_SOURCE_DIR}/extensions/Tailor/Mannequin.cpp
    ${CMAKE_SOURCE_DIR}/extensions/Tailor/Surface.cpp
    ${CMAKE_SOURCE_DIR}/extensions/Tailor/Binding.cpp
    ${CMAKE_SOURCE_DIR}/extensions/Tailor/Check.cpp
    ${CMAKE_SOURCE_DIR}/extensions/Tailor/Pattern.cpp
    ${CMAKE_SOURCE_DIR}/extensions/Tailor/Details.cpp)
target_include_directories(lila_tailor_tests PRIVATE ${CMAKE_SOURCE_DIR}/extensions/Tailor ${CMAKE_SOURCE_DIR}/sdk/include)
target_link_libraries(lila_tailor_tests PRIVATE LilaScene TBB::tbb glm::glm doctest::doctest nlohmann_json::nlohmann_json)
# The drape cases take minutes each, so they run as their own tests that ctest -j runs side by side.
set(_tailor_onesie "onesie drapes onto*")
set(_tailor_hands "gloves and mittens drape*")
set(_tailor_suits "jumpsuit drapes*,shoes and boots drape*,overalls drape:*")
# A pulled-out garment settles a little slower than the limit with our NeDO weights (as with the authors' 2026-12-08 checkpoint); parked.
set(_tailor_nedo_pull "nedo: a tunic pulled out*")
add_test(NAME lila_tailor_tests COMMAND lila_tailor_tests "--test-case-exclude=${_tailor_onesie},${_tailor_hands},${_tailor_suits},${_tailor_nedo_pull}")
add_test(NAME lila_tailor_tests_onesie COMMAND lila_tailor_tests "--test-case=${_tailor_onesie}")
add_test(NAME lila_tailor_tests_hands COMMAND lila_tailor_tests "--test-case=${_tailor_hands}")
add_test(NAME lila_tailor_tests_suits COMMAND lila_tailor_tests "--test-case=${_tailor_suits}")
add_test(NAME lila_tailor_tests_nedo_pull COMMAND lila_tailor_tests "--test-case=${_tailor_nedo_pull}")
set_tests_properties(lila_tailor_tests_nedo_pull PROPERTIES LABELS known_failing)
