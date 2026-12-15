# Panels, built as <bin>/<config>/extensions/Panels.lilaext next to lila.exe, which loads it by default.
lila_add_extension(lila_panels_extension ID Panels MANIFEST extension.json UI
    SOURCES Panels.cpp Plates.cpp PlatesNode.cpp Fasteners.cpp FastenersNode.cpp Patterns.cpp PatternsNode.cpp Panels.h Plates.h Fasteners.h Patterns.h)
foreach(_host lila lilabatch)
    if(TARGET ${_host})
        add_dependencies(${_host} lila_panels_extension)
    endif()
endforeach()
