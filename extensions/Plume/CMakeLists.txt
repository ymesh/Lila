# Plume, built as <bin>/<config>/extensions/Plume.lilaext next to lila.exe: smoke, fire and explosion simulation.
find_package(OpenVDB CONFIG REQUIRED)
lila_add_extension(lila_plume_extension ID Plume MANIFEST extension.json UI RESOURCES resources
    SOURCES Plume.cpp Types.cpp Solver.cpp SolverGpu.cpp Inputs.cpp Sim.cpp Display.cpp Vdb.cpp Flipbook.cpp Box.cpp Presets.cpp Commands.cpp Ui.cpp
            Link.cpp GnNodes.cpp Program.cpp GraphNodes.cpp GraphCommands.cpp Toolkit.cpp Plume.h Solver.h Program.h)
lila_add_shaders(lila_plume_extension FILES shaders/plume_solver.slang)
target_link_libraries(lila_plume_extension PRIVATE OpenVDB::openvdb)
if(NOT WIN32)
    find_package(blosc CONFIG REQUIRED)
    target_link_libraries(lila_plume_extension PRIVATE blosc_static)
endif()
foreach(_host lila lilabatch)
    if(TARGET ${_host})
        add_dependencies(${_host} lila_plume_extension)
    endif()
endforeach()
# OpenVDB calls log() unqualified, which clashes with lila::log once another file in the batch says using namespace lila.
set_source_files_properties(Vdb.cpp PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
