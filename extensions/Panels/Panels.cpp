// Panels: plates, fasteners and patterns built on Panel Layouts. Node types and commands; the Layout Pencil is their UI.

#include "Panels.h"

#include <lila/Extension.h>

LILA_EXTENSION_EXPORT int lilaExtensionInit(lila::ext::Context& ctx)
{
    if (!panels::registerNodes(ctx) || !panels::registerFastenerNodes(ctx) || !panels::registerPatternNodes(ctx))
        return 1;
    panels::registerCommands(ctx);
    panels::registerFastenerCommands(ctx);
    panels::registerPatternCommands(ctx);
    return 0;
}
