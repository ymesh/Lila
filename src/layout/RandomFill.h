#pragma once

#include "core/Export.h"

#include "layout/Edit.h"

#include <cstdint>

namespace lila::layout
{
struct RandomFillOptions
{
    /** Edges sharper than this (degrees) and open borders get a line, so each flat side is its own set of panels. */
    double sharpAngle = 30.0;
    bool outlineSharpEdges = true;
    /** How many times a side is cut in two, at most, down each branch. */
    int levels = 3;
    /** The smallest panel side, as a share of the side's extent along that direction. */
    double minPanel = 0.2;
    /** Chance that a panel above the smallest size is cut again. */
    double splitChance = 0.85;
    uint32_t seed = 0;
    /** Line set for the new lines; 0 is the "Panels" set, made when missing, whose lines only divide panels. */
    uint32_t set = 0;
};

/** The set random fills use by default: lines that divide panels (for plates) without cutting grooves. */
inline constexpr const char* kPanelLineSet = "Panels";

/** The layout's "Panels" line set, added (output None) when it has none. */
LILA_SCENE_API uint32_t panelLineSet(PanelLayout& layout);

/**
 * Adds lines that cut the surface into random rectangular panels. The surface is split into sides at sharp edges; each
 * side is cut along its own main directions, again and again, with every cut running from one bounding line to the
 * other. Sides that bend too far to lay flat (a whole cylinder) are left uncut, and the note says how many. With the
 * layout's mirror on, lines go only on the drawn half and the mirror makes the rest.
 */
LILA_SCENE_API EditResult fillRandom(PanelLayout& layout, const EditContext& ctx, const RandomFillOptions& opts = {});
} // namespace lila::layout
