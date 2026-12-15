// Plume: smoke, fire and explosions.

#include "Plume.h"
#include "Program.h"

#include <lila/Extension.h>

LILA_EXTENSION_EXPORT int lilaExtensionInit(lila::ext::Context& ctx)
{
    if (!plume::registerTypes(ctx))
        return 1;
    plume::registerDriver(ctx);
    plume::registerCommands(ctx);
    plume::registerGraphCommands(ctx);
    plume::registerDisplay(ctx);
    plume::registerUi(ctx);
    plume::registerToolkit(ctx);
    plume::registerLink(ctx);
    plume::registerGnNodes(ctx);
    plume::registerGraphNodes(ctx);
    return 0;
}
