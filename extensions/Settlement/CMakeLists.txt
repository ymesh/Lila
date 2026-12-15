# Clipper2 (vendored under src/curve) for the street gap booleans, built into the extension and its tests.
set(_clipper ${CMAKE_SOURCE_DIR}/src/curve/third_party/clipper2)
add_library(lila_settlement_clipper STATIC ${_clipper}/clipper.engine.cpp ${_clipper}/clipper.offset.cpp ${_clipper}/clipper.rectclip.cpp)
target_include_directories(lila_settlement_clipper PUBLIC ${_clipper}/include)
set_target_properties(lila_settlement_clipper PROPERTIES UNITY_BUILD OFF POSITION_INDEPENDENT_CODE ON)
if(MSVC)
    get_target_property(_clipperOptions lila_settlement_clipper COMPILE_OPTIONS)
    if(_clipperOptions)
        list(REMOVE_ITEM _clipperOptions /W4)
    else()
        set(_clipperOptions)
    endif()
    set_target_properties(lila_settlement_clipper PROPERTIES COMPILE_OPTIONS "${_clipperOptions};/W0")
endif()

# Settlement, built as <bin>/<config>/extensions/Settlement.lilaext next to lila.exe, which loads it by default.
lila_add_extension(lila_settlement_extension ID Settlement MANIFEST extension.json UI RESOURCES resources
    SOURCES Settlement.cpp Geometry.cpp StreetGraph.cpp Profiles.cpp Generate.cpp Output.cpp Region.cpp Footprint.cpp Walk.cpp Edits.cpp Commands.cpp Unreal.cpp Ui.cpp
            Names.cpp RoadMesh.cpp StreetGaps.cpp StreetClear.cpp Furniture.cpp Lanes.cpp StreetscapeCommands.cpp
            Blocks.cpp Parcels.cpp Envelopes.cpp LotCommands.cpp
            Siting.cpp Plan.cpp Inspect.cpp TerrainLink.cpp
            GenUtil.cpp GenSpec.cpp Tensor.cpp Eras.cpp Fortify.cpp OsmStreets.cpp OsmBuildings.cpp ContourStreets.cpp Levels.cpp Verify.cpp GenCommands.cpp
            Settlement.h SettlementCore.h Streetscape.h Parcels.h SettlementTerrain.h Generators.h)
foreach(_host lila lilabatch)
    if(TARGET ${_host})
        add_dependencies(${_host} lila_settlement_extension)
    endif()
endforeach()
find_package(zstd CONFIG REQUIRED)
target_link_libraries(lila_settlement_extension PRIVATE lila_settlement_clipper zstd::libzstd)
# Export: files, engine folders and the Unreal cell sync.
target_sources(lila_settlement_extension PRIVATE Export.cpp ExportCommands.cpp Export.h)
