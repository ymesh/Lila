lila_module(lila_io Scene
    Examples.cpp
    Samples.cpp
    References.cpp
    ReferenceStates.cpp
    ReferenceReaders.cpp
    Recovery.cpp
    SceneFile.cpp
    SceneTemplate.cpp
    SceneHistory.cpp
    SceneFormats.cpp
    ScenePreview.cpp
    ExportOnSave.cpp
    FileTranslators.cpp
    FileTypes.cpp
    UndoRecord.cpp)

find_package(zstd CONFIG REQUIRED)
target_link_libraries(lila_io PUBLIC lila_scene PRIVATE zstd::libzstd)
