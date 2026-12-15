lila_module(lila_tex Scene
    BrushPresets.cpp
    Commands.cpp
    Evaluate.cpp
    Expressions.cpp
    Generators.cpp
    Graph.cpp
    Natives.cpp
    GraphFiles.cpp
    GraphGroups.cpp
    GraphParams.cpp
    GraphProfile.cpp
    GraphProfile.h
    Interop.cpp
    Interop.h
    LayerCommands.cpp
    Layers.cpp
    Library.cpp
    LibraryCommands.cpp
    GraphLayout.cpp
    GraphLayout.h
    MaterialFromMaps.cpp
    Lint.cpp
    NodeDef.cpp
    PageStore.cpp
    PainterFile.cpp
    PainterImport.cpp
    PaintBuffer.cpp
    PaintParticles.cpp
    PaintStrokes.cpp
    PaintStrokes.h
    PaintSurface.cpp
    PaintSymmetry.cpp
    PatchFill.cpp
    Ptex.cpp
    PaintSurface.h
    OpticalFlow.cpp
    Plan.cpp
    Ports.cpp
    Sequence.cpp
    SetOps.cpp
    States.cpp
    ShadingChannels.cpp
    Snapshots.cpp
    SlangRt.cpp
    SmartMaterial.cpp
    TextImage.cpp
    TextRaster.cpp
    TextureSet.cpp
    Types.cpp)

find_package(slang CONFIG REQUIRED)
find_package(zstd CONFIG REQUIRED)
find_package(ptex CONFIG REQUIRED)
if(WIN32)
    target_link_libraries(lila_tex PUBLIC lila_scene lila_geo PRIVATE slang::slang zstd::libzstd Ptex::Ptex_dynamic lila_uv lila_curve lila_rigmath)
else()
    # The Linux triplets build ptex static, so vcpkg exports only Ptex::Ptex_static.
    target_link_libraries(lila_tex PUBLIC lila_scene lila_geo PRIVATE slang::slang zstd::libzstd Ptex::Ptex_static lila_uv lila_curve lila_rigmath)
endif()

# The CPU evaluator JIT-compiles through slang-llvm, which Slang loads at runtime (so app-local deployment misses it),
# along with its standard modules. Copy them beside the binaries.
if(WIN32)
    set(_slang_bin ${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/bin)
    set(_slang_files ${_slang_bin}/slang.dll ${_slang_bin}/slang-compiler.dll ${_slang_bin}/slang-llvm.dll
        ${_slang_bin}/slang-glslang.dll ${_slang_bin}/slang-glsl-module.dll ${_slang_bin}/slang-rt.dll)
else()
    set(_slang_bin ${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/lib)
    file(GLOB _slang_files ${_slang_bin}/libslang*.so ${_slang_bin}/libslang*.so.*)
    # Split debug info, not needed at runtime.
    list(FILTER _slang_files EXCLUDE REGEX "\.dwarf$")
endif()
file(GLOB _slang_modules LIST_DIRECTORIES true ${_slang_bin}/slang-standard-module-*)
add_custom_target(lila_slang_runtime
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/$<CONFIG>
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${_slang_files} ${_slang_bin}/slang.slang ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/$<CONFIG>
    COMMENT "Copying the Slang runtime")
foreach(_m ${_slang_modules})
    get_filename_component(_mn ${_m} NAME)
    add_custom_command(TARGET lila_slang_runtime POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory ${_m} ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/$<CONFIG>/${_mn})
endforeach()
add_dependencies(lila_tex lila_slang_runtime)
