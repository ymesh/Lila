#pragma once

#include "core/Export.h"

namespace lila::particles
{
/** Adds the Particles category of geometry nodes (Emit, Age and Kill, forces, Solver, Collide, Stick and Slide, ...). */
LILA_SCENE_API void registerParticleNodes();
} // namespace lila::particles
