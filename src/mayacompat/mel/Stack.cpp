#include "mayacompat/mel/Runtime.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace lila::mayacompat::mel
{
bool stackLow()
{
    char here = 0;
    const auto at = reinterpret_cast<uintptr_t>(&here);
#ifdef _WIN32
    ULONG_PTR low = 0, high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    return at - low < 192 * 1024;
#else
    // The main thread's stack is at least this deep everywhere Lila runs.
    static const uintptr_t top = at;
    return top > at && top - at > 4 * 1024 * 1024;
#endif
}

void checkStack()
{
    if (stackLow())
        throw CommandError("Too much recursion.");
}
} // namespace lila::mayacompat::mel
