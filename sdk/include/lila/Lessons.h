#pragma once

/**
 * Apprentice lessons (learn::). An extension ships lessons as package folders in its own lessons folder, which Lila
 * reads when the extension loads; library::addSource adds any other folder. Lessons are data: see learn/Lesson.h for
 * the format, learn/Runner.h to drive one, learn/Checks.h for the check types.
 */
#include "learn/Checks.h"
#include "learn/Lesson.h"
#include "learn/Library.h"
#include "learn/Runner.h"
