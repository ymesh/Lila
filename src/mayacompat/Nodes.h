#pragma once

/**
 * Curve nodes rigs wire by Maya's names, beside the utility nodes Lila already has (MathNodes.h): curveInfo,
 * pointOnCurveInfo, nearestPointOnCurve and motionPath. Internal to src/mayacompat.
 */
namespace lila::mayacompat
{
void registerNodeTypes();
} // namespace lila::mayacompat
