find_package(Eigen3 CONFIG REQUIRED)

lila_module(lila_nedo Scene
    Deformable.cpp
    FleshSettle.cpp
    Deformable.h
    Network.cpp
    Network.h)
target_link_libraries(lila_nedo PUBLIC lila_ops lila_geo TBB::tbb PRIVATE Eigen3::Eigen)
if(MSVC)
    # Eigen's own headers trip a few /W4 checks.
    target_compile_options(lila_nedo PRIVATE /wd4127 /wd4244)
endif()
