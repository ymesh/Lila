#pragma once

#include "core/Export.h"
#include "learn/Lesson.h"

#include <functional>
#include <string>
#include <vector>

/**
 * Checks: what ticks a step. Each type reads its params; "node" names a mesh, and when it is empty or names nothing in
 * the learner's scene every mesh is tried and the best one counts, since learners name and order things their own way.
 *
 *   meshExists        {node?, min=1}                       at least min meshes (or the named one)
 *   faceCount         {node?, min, max}                    faces within [min, max]
 *   hasUVs            {node?, uvSet?}                      a uv set with area in it
 *   uvStretch         {node?, uvSet?, max=0.25}            area-weighted mean angle distortion at most max
 *   uvOverlap         {node?, uvSet?, maxFaces=0}          overlapping faces at most maxFaces
 *   materialAssigned  {node?, material?}                   a material (that one) on some faces
 *   attribute         {plug, value, tolerance=1e-3}        getAttr(plug) equals value (numbers within tolerance)
 *   nodeExists        {type, min=1}                        nodes of a type
 *   texelDensity      {node?, min, max, resolution=1024}    px per cm on a texture of that size, world scale
 *   validation        {validators?, severity="warning"}      the validators (all when none) report nothing at that
 *                                                           severity or worse, as Validation shows it
 *   shape             {node?, tolerance=0.05, anywhere=true} the mesh's form matches the step's ghost of that mesh:
 *                     95% of points (sampled along edges, both ways) within tolerance x the ghost's bounding diagonal;
 *                     anywhere compares them centred, so the learner can build it elsewhere in the scene
 */
namespace lila::learn::checks
{
struct Result
{
    std::string id;
    bool pass = false;
    /** 0 to 1, how close; 1 when passed. */
    double score = 0.0;
    std::string detail; // "faces 412, wanted 300 to 600"
    std::string node;   // the node that passed, or the best try
    bool error = false; // the check couldn't run (unknown type, bad params)
};

LILA_SCENE_API std::vector<std::string> types();
/** A check type as people read it: "faceCount" -> "Face count". */
LILA_SCENE_API std::string typeLabel(const std::string& type);
/** A short label for the author and learner: "Face count 300 to 600". */
LILA_SCENE_API std::string label(const Check& check);

LILA_SCENE_API Result evaluate(const Check& check);
/** Whether a check only asks that the work exists (a mesh, UVs, a material), not how close it is. */
LILA_SCENE_API bool structural(const Check& check);
/** The step's accepted checks; only the structural ones for Make It Yours. Shape checks need the step's lesson. */
LILA_SCENE_API std::vector<Result> evaluate(const Step& step, bool structuralOnly = false, const Lesson* lesson = nullptr);
LILA_SCENE_API bool allPass(const std::vector<Result>& results);
/**
 * For a check too heavy to run on the main thread while the learner works (shape): prepares it here and returns the rest
 * as a function that runs on any thread. Empty for checks that are cheap enough to run in place.
 */
LILA_SCENE_API std::function<Result()> deferred(const Check& check, const Lesson* lesson, const Step* step);

/** The scene's meshes, materials and counts, as the recorder stores at each marker: {meshes: {name: {...}}}. */
LILA_SCENE_API json summarize();
/** summarize, with the scene read here and the per-mesh measuring (hashes, UV overlap and stretch) left to the returned
 *  function, which runs on any thread. */
LILA_SCENE_API std::function<json()> summarizeDeferred();

/**
 * Checks for a step from what it changed: before and after summaries and the commands it ran. All come back in state
 * "suggested", for the author to accept or reject.
 */
LILA_SCENE_API std::vector<Check> suggest(const json& before, const json& after, const std::vector<Call>& calls);
} // namespace lila::learn::checks
