find_package(ZLIB REQUIRED)
find_package(zstd CONFIG REQUIRED)
find_package(miniz CONFIG REQUIRED)

lila_module(lila_splat Scene
    SplatCollision.cpp
    SplatCollision.h
    SplatData.cpp
    SplatData.h
    SplatNode.cpp
    SplatNode.h)
target_link_libraries(lila_splat PUBLIC lila_scene lila_geo PRIVATE ZLIB::ZLIB zstd::libzstd miniz::miniz TBB::tbb)
