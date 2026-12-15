find_package(Alembic CONFIG REQUIRED)

lila_module(lila_particles Scene
    ParticleCache.cpp
    ParticleCache.h
    ParticleCommands.cpp
    ParticleExport.cpp
    ParticleExport.h
    ParticleNodes.cpp
    ParticlePresets.cpp
    ParticlePresets.h
    ParticleNodes.h
    Particles.cpp
    Particles.h)
target_link_libraries(lila_particles PUBLIC lila_gn lila_scene lila_geo lila_link PRIVATE TBB::tbb Alembic::Alembic)
