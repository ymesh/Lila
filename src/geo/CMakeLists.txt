find_package(Eigen3 CONFIG REQUIRED)
find_package(meshoptimizer CONFIG REQUIRED)

lila_module(lila_geo Scene
    ArrayMesh.cpp
    Attribute.cpp
    BoundingShapes.cpp
    Bridge.cpp
    MultiBox.cpp
    Bvh.cpp
    ColorSets.cpp
    ComponentPaths.cpp
    Conform.cpp
    CrossSection.cpp
    Debevel.cpp
    FoldEdges.cpp
    Heightfield.cpp
    InkStrokes.cpp
    Intersect.cpp
    LoopTools.cpp
    Manifold.cpp
    Mesh.cpp
    Normals.cpp
    ProxyNormals.cpp
    ObjIO.cpp
    OpsBasic.cpp
    OpsBevel.cpp
    OpsExtrude.cpp
    OpsGridFill.cpp
    OpsKnife.cpp
    OpsLoop.cpp
    CapJoint.cpp
    CapUvs.cpp
    PickFollower.cpp
    Pieces.cpp
    PlyIO.cpp
    PointWeld.cpp
    PrimitiveOrder.cpp
    Primitives.cpp
    Proxy.cpp
    Reduce.cpp
    Slide.cpp
    SmartJoin.cpp
    SplitNgons.cpp
    SplitRandom.cpp
    SurfaceNets.cpp
    StlIO.cpp
    QuadPairing.cpp
    RenderMesh.cpp
    Subdivide.cpp
    SurfaceCholesky.cpp
    SurfaceCholesky.h
    Symmetry.cpp
    SymmetryRadial.cpp
    Topology.cpp
    Coplanar.cpp
    Triangulate.cpp
    third_party/mikktspace/mikktspace.c)
target_include_directories(lila_geo PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(lila_geo PUBLIC lila_core lila_math TBB::tbb PRIVATE Eigen3::Eigen meshoptimizer::meshoptimizer)
if(MSVC)
    # Vendored as-is; its shadowed locals and anonymous unions are harmless.
    set_source_files_properties(third_party/mikktspace/mikktspace.c PROPERTIES COMPILE_OPTIONS "/wd4201;/wd4456")
endif()
