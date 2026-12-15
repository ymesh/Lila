#include "ui/QtLayoutState.h"

// The private header writes `signals:`, which QT_NO_KEYWORDS takes away.
#define signals Q_SIGNALS
#include <QtWidgets/private/qmainwindowlayout_p.h>
#undef signals

#include <QMainWindow>

namespace lila::ui
{
void forgetRestoredState(QMainWindow* window)
{
    // Let go of rather than deleted: Qt does not export the destructor. It is a few hundred bytes, once a run.
    (void)static_cast<QMainWindowLayout*>(window->layout())->restoredState.release();
}
} // namespace lila::ui
