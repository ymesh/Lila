lila_module(lila_mayamel Scene
    BuiltinsArray.cpp
    BuiltinsCore.cpp
    BuiltinsFile.cpp
    BuiltinsMath.cpp
    BuiltinsString.cpp
    Dispatch.cpp
    Dump.cpp
    Eval.cpp
    Parser.cpp
    Pattern.cpp
    Runtime.cpp
    Stack.cpp
    Value.cpp)
# windows.h stays out of the other sources.
set_source_files_properties(Stack.cpp PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
target_link_libraries(lila_mayamel PUBLIC lila_scene)
