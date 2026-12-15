lila_module(lila_link Scene
    Exporters.cpp
    AssemblySend.cpp
    ExpressionRig.cpp
    LinkCommands.cpp
    MlDeformerExport.cpp
    PcgSend.cpp
    PluginInstall.cpp
    PluginInstall.h
    BuildTools.cpp
    BuildTools.h
    Placements.cpp
    SkySend.cpp SkySend.h
    RpcClient.cpp
    Socket.cpp
    GroomSend.cpp
    GroomSend.h
    SplatSend.cpp
    SplatSend.h
    SplineSend.cpp
    SplineSend.h
    TextureSend.cpp
    TextureSetSend.cpp
    TextureSetSend.h
    TileSend.cpp
    UnrealLink.cpp)

target_link_libraries(lila_link PUBLIC lila_scene lila_tex lila_curve_scene PRIVATE lila_gn lila_fbx lila_nedo lila_vcs)
if(WIN32)
    target_link_libraries(lila_link PRIVATE ws2_32)
endif()
