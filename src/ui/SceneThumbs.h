#pragma once

#include "core/Export.h"

#include <QString>

#include <filesystem>

/** Small pictures of saved scenes for the welcome page's recent list, kept in the user cache rather than beside the scene. */
namespace lila::ui::sceneThumbs
{
/** The thumbnail file for a scene; it may not exist. */
LILA_UI_API std::filesystem::path file(const std::filesystem::path& scene);

/** The thumbnail's path when it exists, else empty. */
LILA_UI_API QString existing(const std::filesystem::path& scene);

/** Renders a three-quarter view framing the scene as its thumbnail. Failures are logged at debug level and leave any old one. */
LILA_UI_API void capture(const std::filesystem::path& scene);

/** Captures once the view has settled when the scene has no thumbnail or one older than the file, as after an open. */
LILA_UI_API void captureIfStale(const std::filesystem::path& scene);
} // namespace lila::ui::sceneThumbs
