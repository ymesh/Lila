lila_module(lila_mayacompat Scene
    AttrCommands.cpp
    MayaCompat.cpp
    NodeCommands.cpp
    Nodes.cpp
    Nodes.h
    Plugs.cpp
    Scene.cpp
    Session.cpp
    TransformCommands.cpp)
target_link_libraries(lila_mayacompat PUBLIC lila_scene PRIVATE lila_curve)
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/mel/CMakeLists.txt)
    add_subdirectory(mel)
endif()
