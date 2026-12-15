# Soft Bodies, built as <bin>/<config>/extensions/SoftBody.lilaext next to lila.exe, which loads it by default.
lila_add_extension(lila_softbody_extension ID SoftBody MANIFEST extension.json UI
    SOURCES SoftBody.cpp)
foreach(_host lila lilabatch)
    if(TARGET ${_host})
        add_dependencies(${_host} lila_softbody_extension)
    endif()
endforeach()
