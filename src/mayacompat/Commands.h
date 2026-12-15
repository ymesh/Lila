#pragma once

/** The built-in command groups, one per source file. Internal to src/mayacompat. */
namespace lila::mayacompat
{
void registerNodeCommands();
void registerAttrCommands();
void registerTransformCommands();
} // namespace lila::mayacompat
