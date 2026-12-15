// SPDX-License-Identifier: Apache-2.0
#include "groomlab/brush_catalog.h"

#include <algorithm>
#include <set>

namespace groomlab {

namespace {

// The settings a sculpting brush's card always shows.
const std::vector<std::string> kBrushCommon = {"radius", "strength", "falloff", "falloffProfile", "symmetry", "selectedOnly",
                                               "pressure", "collide", "frontFacingOnly"};
// The shaping brushes' too: their strength from root to tip.
const std::vector<std::string> kShaping = {"radius", "strength", "falloff", "falloffProfile", "strengthProfile", "symmetry",
                                           "selectedOnly", "pressure", "collide", "frontFacingOnly"};

std::vector<std::string> with(std::vector<std::string> base, std::initializer_list<const char*> more) {
    for (const char* s : more) base.emplace_back(s);
    return base;
}

std::vector<std::string> without(std::vector<std::string> base, std::initializer_list<const char*> less) {
    for (const char* s : less) base.erase(std::remove(base.begin(), base.end(), s), base.end());
    return base;
}

std::vector<BrushEntry> makeCatalog() {
    using C = BrushCategory;
    std::vector<BrushEntry> entries = {
        // Create: the tools that make guides, parts and flow.
        {"place", "Place", C::Create, 0, "place", 1.0f, false,
         "Click the scalp for a guide, or drag to place many, spaced. New guides copy their neighbors' shape. "
         "With a child group picked, places children by hand (each follows the nearest parent).",
         {"symmetry", "collide", "newGuides", "spacing", "soloNewGuides", "tube"}},
        {"draw", "Draw", C::Create, 0, "draw", 1.0f, false, "Press on the scalp and draw a guide's shape.",
         {"symmetry", "collide", "newGuides", "soloNewGuides", "tube"}},
        {"part", "Part", C::Create, 0, "part", 1.0f, false,
         "Draw a part freehand on the scalp: hair does not mix across it, and the Part node opens it.", {"symmetry", "parts"}},
        {"flow", "Flow", C::Create, 0, "flow", 1.0f, false,
         "Drag on the scalp to lay direction arrows. Drag over arrows to comb them (Ctrl to erase). You can also place whorls and "
         "other sinks hair turns around. The Flow node lays short hair (vellus, fur, brows) along them without guides.",
         {"radius", "strength", "falloff", "falloffProfile", "pressure", "frontFacingOnly", "flow"}},
        // Shape.
        {"comb", "Comb", C::Shape, 0, "comb", 1.0f, false,
         "Drag guides along the stroke, roots pinned (Stretch: they get longer or shorter as you pull).",
         with(kShaping, {"stretch", "targets"})},
        {"slide", "Slide", C::Shape, 0, "slide", 1.0f, false,
         "Move roots along the scalp. Guides keep their shape (fix a root without redrawing).", kBrushCommon},
        {"smooth", "Smooth", C::Shape, 0, "smooth", 0.5f, false,
         "Take kinks out, lengths kept (Straighten: relax guides toward the straight line along their root direction).",
         with(kShaping, {"straighten", "targets"})},
        {"lift", "Lift", C::Shape, 0, "lift", 0.5f, true, "Stand guides up toward their root normal (negative: lay them down).",
         kShaping},
        {"twist", "Swing", C::Shape, 0, "twist", 0.5f, true, "Swing guides around their root (negative: the other way).",
         with(kShaping, {"targets"})},
        {"attract", "Attract", C::Shape, 0, "attract", 0.5f, true,
         "Pull tips together toward the brush center (negative: push apart).", with(kShaping, {"targets"})},
        {"shape", "Tube", C::Shape, 0, "shape", 0.5f, true,
         "Paint guides' tubes near the brush: Width grows them (Ctrl shrinks), Flatness flattens them toward a "
         "ribbon (Ctrl rounds them), Twist turns them about the guide (Ctrl the other way); Shift smooths what it "
         "paints along the guides. Children and Fill Tubes strands follow.",
         with(without(kShaping, {"collide"}), {"tubeChannel", "tube"})},
        // Trim.
        {"cut", "Cut", C::Trim, 0, "cut", 1.0f, false, "Trim guides where the brush touches them.",
         with(kBrushCommon, {"targets"})},
        {"length", "Length", C::Trim, 0, "length", 1.0f, true, "Grow guides evenly (negative: shorten).",
         with(kBrushCommon, {"targets"})},
        {"lengths", "Length Keys", C::Trim, 0, "lengths", 1.0f, false,
         "Click on the scalp to place keys and drag them to move them. Right-drag a key up or down (Maya: middle-drag) "
         "to scale the lengths of the guides round it. The scale blends smoothly between keys over the scalp and eases "
         "back to x1 away from them (a key left at x1 doesn't change its guides). Ctrl+click deletes a key. "
         "Apply sets the guides, and the keys are kept with the groom to place again.",
         {"symmetry", "lengthKeys"}},
        {"erase", "Erase", C::Trim, 0, "erase", 1.0f, false,
         "Remove the guides (with their children), parts and flow arrows the brush touches (choose below). It doesn't remove the "
         "scattered hair itself. To take hair away, paint the density map holding Ctrl (Paint tab > + New Map > for a "
         "setting > Density).",
         with(kBrushCommon, {"erases"})},
        // Paint.
        {"paint", "Paint", C::Paint, 0, "paint", 0.5f, false,
         "Paint the map picked in the list toward the value, or a color map toward the color in the channels ticked. "
         "Ctrl paints a gray map toward 0 (or 1 when the value is 0) and a color map toward the inverse color. Shift+drag "
         "smooths. Guide maps paint over the guides, scalp maps over the scalp. + New Map > for a setting makes a map "
         "a setting reads (Density, Width, Length...). Ctrl on the density map removes hair.",
         with(without(kBrushCommon, {"collide"}), {"map", "alpha", "smoothStrength"})},
        // Guides: picking and protecting them.
        {"select", "Select", C::Guides, 0, "select", 1.0f, false,
         "Lasso guides (Shift to toggle, Ctrl to deselect, Ctrl+Shift to add). The rest freeze, so brushes work on the "
         "selection. Picking nothing unfreezes all guides. With symmetry, the mirror guides are picked too.",
         {"symmetry", "selection"}},
        {"freeze", "Freeze", C::Guides, 0, "freeze", 1.0f, false,
         "Paint the freeze mask: brushes leave frozen guides alone (they draw blue). Ctrl: unfreeze.",
         with(without(kBrushCommon, {"collide"}), {"freezeMask"})},
    };
    for (std::size_t i = 0; i < entries.size(); ++i) entries[i].order = static_cast<int>(i);
    for (BrushEntry& e : entries) {
        static const std::set<std::string> kCorrective = {"comb", "slide", "smooth", "lift", "twist", "attract",
                                                         "cut", "length", "select"};
        e.corrective = kCorrective.count(e.id) > 0;
    }
    return entries;
}

}  // namespace

const char* brushCategoryName(BrushCategory category) {
    switch (category) {
        case BrushCategory::Create: return "Create";
        case BrushCategory::Shape: return "Shape";
        case BrushCategory::Trim: return "Trim";
        case BrushCategory::Paint: return "Paint";
        case BrushCategory::Guides: return "Guides";
    }
    return "";
}

const std::vector<BrushCategory>& brushCategories() {
    static const std::vector<BrushCategory> order = {BrushCategory::Create, BrushCategory::Shape, BrushCategory::Trim,
                                                     BrushCategory::Paint, BrushCategory::Guides};
    return order;
}

bool BrushEntry::hasSetting(const std::string& setting) const {
    return std::find(settings.begin(), settings.end(), setting) != settings.end();
}

const std::vector<BrushEntry>& brushCatalog() {
    static const std::vector<BrushEntry> catalog = makeCatalog();
    return catalog;
}

const BrushEntry* brushEntry(const std::string& id) {
    for (const BrushEntry& e : brushCatalog()) {
        if (e.id == id) return &e;
    }
    return nullptr;
}

const std::vector<BrushSettingSpec>& brushSettingSpecs() {
    static const std::vector<BrushSettingSpec> specs = {
        {"radius", "Radius", "The brush circle (middle-drag, or B held + drag, sets it)"},
        {"strength", "Strength", "How much each stamp does (Comb: the fraction of the drag). Negative reverses "
                                 "brushes with two directions (Shift+middle-drag, or M held + drag, sets it)"},
        {"falloff", "Falloff", "How the brush fades toward its edge: 0 not at all (hard to the edge), 1 from the center out (soft)"},
        {"falloffProfile", "Falloff curve", "The falloff drawn as a curve instead. It is the weight from the brush's center (left) "
                                            "to its edge (right). With none, the Falloff slider's is used"},
        {"strengthProfile", "Root to tip", "How much of the strength each part of a guide gets, root (left) to tip (right). "
                                           "Give tips more than roots, or the reverse. Flat treats the whole guide alike"},
        {"symmetry", "Symmetry", "Mirror every stroke across world X, or across the scalp's own topology (its left "
                                 "and right, whatever its pose, for heads turned or not quite symmetric)"},
        {"selectedOnly", "Selected only", "Only the selected guides, scaled by the soft selection"},
        {"pressure", "Pen pressure", "A tablet's pressure scales the strength"},
        {"collide", "Keep off scalp", "Guides never dip into the scalp"},
        {"frontFacingOnly", "Front facing only", "What the scalp hides from the camera gets no weight: a stroke never reaches "
                                                 "guides, parts, flow arrows or paint on the far side of the head"},
        {"stretch", "Stretch", "On: guides get longer (or shorter) as you pull them. Off: they keep their length"},
        {"straighten", "Straighten", "When on, guides relax toward the straight line along their root direction. When off, only "
                                     "their kinks are taken out"},
        {"targets", "Acts on", "What the brush shapes: guides, part lines, flow arrows"},
        {"erases", "Erases", "What Erase removes: guides (with their children), parts, flow arrows"},
        {"newGuides", "New guides", "Match nearby guides' shape and maps, or the length and segments of a standing guide"},
        {"spacing", "Spacing", "The distance between the guides a drag places"},
        {"soloNewGuides", "Solo new guides", "New guides stay unfrozen and every other guide is frozen, so the brushes "
                                             "work on the new ones at once (the Select tool solos others, "
                                             "Unfreeze All frees them all)"},
        {"parts", "Parts", "The next part's name, and the parts drawn so far"},
        {"flow", "Flow", "What a click or drag lays: arrows, or a sink (brush-sized) hair turns around"},
        {"map", "Map", "The map painted, the value (or color and channels) it is painted toward"},
        {"smoothStrength", "Smooth", "How much Shift+drag smooths a map per stamp (past 1: several passes)"},
        {"alpha", "Alpha", "An image stamped inside the brush on scalp maps (speckles, noise, streaks): white paints, black "
                           "does not. Rotation turns it (fixed, along the stroke, random per stamp), Spacing sets how far "
                           "apart the stamps fall. Add your own images to the library (right-click)"},
        {"selection", "Selection", "How the lasso adds to or replaces the selection, and the soft radius"},
        {"freezeMask", "Freeze mask", "The frozen guides draw blue; Unfreeze All clears the mask"},
        {"tubeChannel", "Paints", "What the Tube brush paints on the tubes near it: their width, their flatness (toward "
                                  "a flat ribbon) or their twist about the guide. A negative strength does the opposite"},
        {"tube", "Tube", "The shape, width, flatness and twist of the selected (or soloed) guides' tubes as a whole. "
                         "The groom's shape library has custom outlines from the shape editor, and the shape new guides "
                         "take (Place, Draw) is set here too. Fill Tubes makes the groom's strands fill the tubes, and Tube Blend is the "
                         "soft edge round them"},
        {"lengthKeys", "Keys", "The selected key's scale and the length it gives the guide nearest it. A new length either scales "
                               "the shape and keeps the curls, or trims (cuts or extends) the guide at the tip. "
                               "You can Delete Key or Clear, then Apply (sets the guides, one undo step) or Cancel. Only the "
                               "selected guides change, else the soloed ones (those not frozen)"},
    };
    return specs;
}

const BrushSettingSpec* brushSettingSpec(const std::string& id) {
    for (const BrushSettingSpec& s : brushSettingSpecs()) {
        if (s.id == id) return &s;
    }
    return nullptr;
}

std::vector<const BrushEntry*> brushesInCategory(BrushCategory category) {
    std::vector<const BrushEntry*> out;
    for (const BrushEntry& e : brushCatalog()) {
        if (e.category == category) out.push_back(&e);
    }
    return out;
}

}  // namespace groomlab
