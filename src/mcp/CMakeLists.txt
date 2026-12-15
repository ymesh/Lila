lila_module(lila_mcp Scene
    AgentIntegration.cpp AgentIntegration.h
    AgentResources.cpp
    BuiltinTools.cpp
    SceneDelta.cpp SceneDelta.h
    DocSearch.cpp DocSearch.h
    AgentHelpers.cpp AgentHelpers.h
    ReferenceImage.cpp ReferenceImage.h
    McpServer.cpp
    TextureTools.cpp)

target_link_libraries(lila_mcp PUBLIC lila_python lila_tex httplib::httplib)
if(WIN32)
    target_link_libraries(lila_mcp PRIVATE ole32)
endif()
