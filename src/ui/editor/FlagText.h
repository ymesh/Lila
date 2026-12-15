#pragma once

#include "core/Export.h"

#include <QString>

namespace lila
{
struct FlagDef;
}

/** How completion lists describe a command flag: its type column and its one-line description. */
namespace lila::ui::flagText
{
/**
 * The flag's Python type, with its bounds and default for numbers and switches: `bool = False`, `int = 512`,
 * `float 0–1 = 0.5`, `enum`, `str`, `vec3`, `list`. Empty for a flag that takes anything.
 */
LILA_UI_API QString spec(const FlagDef& f);

/** The flag's choices joined (`active · persp · front`), or the first sentence of its doc. */
LILA_UI_API QString summary(const FlagDef& f);

/** A doc string's first sentence. */
LILA_UI_API QString firstSentence(const QString& doc);
} // namespace lila::ui::flagText
