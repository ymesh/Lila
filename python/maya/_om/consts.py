"""Enumerations: MFn types, spaces, data types and the node types MFn types stand for."""

from .core import Api, unsupported_name

# The numbers are ours: code compares MFn types by name, and Maya renumbers them between versions.
_MFN = """
kInvalid kBase kNamedObject kModel kDependencyNode kAddDoubleLinear kAffect kAnimCurve kAnimCurveTimeToAngular
kAnimCurveTimeToDistance kAnimCurveTimeToTime kAnimCurveTimeToUnitless kAnimCurveUnitlessToAngular
kAnimCurveUnitlessToDistance kAnimCurveUnitlessToTime kAnimCurveUnitlessToUnitless kResampledCurve kKeyingGroup kCharacter
kAnimBlend kAnimBlendInOut kTrimWithBoundaries kAttachCurve kAttachSurface kAlignCurve kAlignSurface kAvgCurves kAvgSurfacePoints
kAvgNurbsSurfacePoints kBevel kBirailSrf kDPbirailSrf kMPbirailSrf kSPbirailSrf kBoundary kCircle kCloseCurve kClosestPointOnSurface
kCloseSurface kCurveFromSurface kCurveFromSurfaceBnd kCurveFromSurfaceCoS kCurveFromSurfaceIso kCurveInfo kDetachCurve kDetachSurface
kExtendCurve kExtendSurface kExtrude kFFblendSrf kFFfilletSrf kFilletCurve kFitBspline kFlow kHardenPointCurve kInsertKnotCrv
kInsertKnotSrf kIntersectSurface kNurbsTesselate kNurbsPlane kNurbsCube kNurbsSphere kNurbsCylinder kNurbsCone kNurbsTorus
kOffsetCos kOffsetCurve kPlanarTrimSrf kPointOnCurveInfo kPointOnSurfaceInfo kPrimitive kProjectCurve kProjectTangent kRBFsurface
kRebuildCurve kRebuildSurface kReverse kReverseCurve kReverseSurface kRevolve kRevolvedPrimitive kSkin kStitchSrf kSubCurve
kSurfaceInfo kTextCurves kTrim kUntrim kDagNode kProxy kUnderWorld kTransform kAimConstraint kLookAt kGeometryConstraint
kGeometryVarGroup kAnyGeometryVarGroup kPointGeometryVarGroup kEllipseGeometryVarGroup kNormalConstraint kOldGeometryConstraint
kOrientConstraint kOldNormalConstraint kOldTangentConstraint kParentConstraint kPointConstraint kPolyConstraint
kPointOnPolyConstraint kPoleVectorConstraint kScaleConstraint kTangentConstraint kSymmetryConstraint kConstraint kRigidConstraint
kJoint kIkHandle kIkEffector kShape kBaseLattice kCamera kCluster kSoftMod kFlexor kPolyMesh kMeshGeom kMesh kCurve kNurbsCurve
kNurbsCurveGeom kNurbsSurface kNurbsSurfaceGeom kSurface kSubdiv kLattice kLatticeGeom kLocator kImplicitSphere kImplicitCone
kGeometric kDeformBend kDeformFlare kDeformSine kDeformSquash kDeformTwist kDeformWave kDeformBendManip kRenderBox kRenderCone
kRenderSphere kLight kAmbientLight kNonAmbientLight kDirectionalLight kNonExtendedLight kAreaLight kLinearLight kPointLight
kSpotLight kVolumeLight kParticle kSketchPlane kGroundPlane kOrthoGrid kSprite kArcLength kAnnotation kDimension kImagePlane
kPluginShape kPluginLocatorNode kPluginTransformNode kPluginConstraintNode kPluginIkSolver kPluginDependNode kPluginDeformerNode
kPluginHardwareShader kPluginHwShaderNode kPluginImagePlaneNode kPluginEmitterNode kPluginFieldNode kPluginSpringNode
kPluginObjectSet kPluginManipContainer kPluginManipulatorNode kPluginCameraSet kPluginThreadedDevice kPluginClientDevice
kPluginGeometryFilter kPluginSkinCluster kPluginBlendShape kPluginMotionPathNode kPluginParticleAttributeMapperNode kPluginData
kPluginGeometryData kWorld kSet kEntity kShadingEngine kPartition kObjectSet kDisplayLayer kDisplayLayerManager kRenderLayer
kRenderLayerManager kRenderSetup kAnimLayer kDagContainer kContainer kContainerBase kAsset kDagPose kBlendNodeBase kBlendNodeAdditiveRotation
kBlendNodeAdditiveScale kBlendNodeBoolean kBlendNodeDouble kBlendNodeDoubleAngle kBlendNodeDoubleLinear kBlendNodeEnum kBlendNodeFloat
kBlendNodeFloatAngle kBlendNodeFloatLinear kBlendNodeInt16 kBlendNodeInt32 kBlendNodeTime kGeometryFilt kSkinClusterFilter kBlendShape
kClusterFilter kSoftModFilter kFFD kTweak kNonLinear kWire kWrapFilter kSculpt kJointCluster kBoneLattice kDeltaMush kTension
kDeltaMushFilter kProximityWrap kShrinkWrapFilter kTextureDeformer kTextureDeformerHandle kMorph kSolidify kUVPin kProximityPin
kHistorySwitch kUnitConversion kUnitToTimeConversion kTimeToUnitConversion kTime kChoice kExpression kPairBlend kMotionPath kMatrixAdd
kMatrixHold kMatrixMult kMatrixPass kMatrixWtAdd kMatrixFloatMult kDecomposeMatrix kComposeMatrix kInverseMatrix kPassMatrix
kAimMatrix kBlendMatrix kPickMatrix kParentMatrix kMultDoubleLinear kMultiplyDivide kPlusMinusAverage kReverseNode kClamp kCondition
kBlendColors kBlend kBlendDevice kBlendWeighted kRemapValue kRemapColor kRemapHsv kSetRange kSamplerInfo kDistanceBetween kAngleBetween
kVectorProduct kPointMatrixMult kFourByFourMatrix kNetwork kScript kScriptManager kIkSolver kIkSystem kMCsolver kPASolver kRPsolver
kSCsolver kSplineSolver kIk2Bsolver kHikSolver kHikHandle kHikEffector kHikIKEffector kHikFKJoint kHikFloorContactMarker kGroupId
kGroupParts kTransformGeometry kTransferAttributes kToonLineAttributes kCreaseSet kControl kController kShaderList kPostProcessList
kRenderGlobals kRenderGlobalsList kRenderQuality kResolution kHardwareRenderGlobals kDefaultLightList kGlobalStitch kSequenceManager
kSequencer kShot kReference kUnknown kUnknownDag kUnknownTransform kHyperView kHyperLayout kHyperGraphInfo kNodeGraphEditorInfo
kEnvironment kLightList kLightLink kMaterial kLambert kReflect kBlinn kPhong kPhongExplorer kAnisotropy kLayeredShader kShadingMap
kSurfaceShader kUseBackground kStandardSurface kRampShader kHairTubeShader kOceanShader kVolumeShader kTexture2d kTexture3d
kTextureEnv kFileTexture kPsdFileTexture kBulge kChecker kCloth kFractal kGrid kMountain kNoise kOcean kRamp kWater kMovie kMandelbrot
kBrownian kCloud kCrater kGranite kLeather kMarble kRock kSnow kSolidFractal kStucco kVolumeNoise kWood kMandelbrot3D kEnvBall
kEnvChrome kEnvCube kEnvFacade kEnvSky kEnvSphere kLayeredTexture kPlace2dTexture kPlace3dTexture kProjection kStencil kBump kBump3d
kBrightness kContrast kGammaCorrect kHsvToRgb kRgbToHsv kLuminance kSurfaceLuminance kSmear kLightInfo kArrayMapper kPosDisplacement
kDisplacementShader kDoubleShadingSwitch kQuadShadingSwitch kSingleShadingSwitch kTripleShadingSwitch kHwShaderGlobals
kFluid kFluidGeom kFluidTexture2D kFluidTexture3D kField kAir kDrag kGravity kNewton kRadial kTurbulence kUniform kVortex
kVolumeAxis kDynBase kDynGlobals kDynEmitterManager kDynFieldsManager kDynParticleSetComponent kEmitter kSpring kRigid kRigidSolver
kPfxGeometry kPfxHair kPfxToon kStroke kStrokeGlobals kStyleCurve kBrush kHairSystem kFollicle kNucleus kNCloth kNRigid kNParticle
kNObject kNObjectData kNId kNIdData kDynamicConstraint kNComponent kCacheBase kCacheFile kCacheBlend kCacheTrack kCacheableNode
kSnapshot kSnapshotShape kMotionPathAttrs kClip kClipScheduler kClipLibrary kClipGhostShape kCharacterMap kCharacterMappingData
kPolyCreator kPolyCube kPolySphere kPolyCylinder kPolyCone kPolyTorus kPolyPlane kPolyPyramid kPolyPipe kPolyPrism kPolyPrimitive
kPolyHelix kPolyPlatonicSolid kPolySoccerBall kPolyPrimitiveMisc kPolyCreateFacet kPolyModifier kPolyTweak kPolyTweakUV kPolyExtrudeFacet
kPolyExtrudeEdge kPolyExtrudeVertex kPolyBevel kPolyBevel2 kPolyBevel3 kPolySmooth kPolySmoothFacet kPolySoftEdge kPolyNormal
kPolyNormalPerVertex kPolyMergeVert kPolyMergeEdge kPolyMergeFacet kPolyDelEdge kPolyDelFacet kPolyDelVertex kPolySplit
kPolySplitRing kPolySubdEdge kPolySubdFacet kPolyTriangulate kPolyQuad kPolyReduce kPolyUnite kPolySeparate kPolyBoolOp kPolyMirror
kPolyMapCut kPolyMapSew kPolyMapSewMove kPolyMapDel kPolyLayoutUV kPolyMoveUV kPolyMoveVertex kPolyMoveEdge kPolyMoveFacet
kPolyPlanarProj kPolyCylProj kPolySphProj kPolyAutoProj kPolyProj kPolyFlipUV kPolyNormalizeUV kPolyAutoProj2 kPolyCollapseEdge
kPolyCollapseF kPolyChipOff kPolyBridgeEdge kPolyCloseBorder kPolyCut kPolyPoke kPolyWedgeFacet kPolyDuplicateEdge kPolyFlipEdge
kPolyCircularize kPolyRemesh kPolyRetopo kPolyTransfer kPolyColorPerVertex kPolyColorMod kPolyColorDel kPolyCopyUV kPolyCreateUVSet
kPolyCrease kPolyHoleFace kPolyToSubdiv kPolySpinEdge kPolyPinUV kPolyUVRectangle kPolyStraightenUVBorder kPolyMergeUV kPolyPrimitiveMisc
kPolyContourProj kPolySewEdge kPolySelectEditFeedbackManip kPolyOnlyCorrespondence kSubdToPoly kCopyColorSet kCopyUVSet kCreateColorSet kCreateUVSet
kDeleteColorSet kDeleteUVSet kUvChooser kData kData2Double kData2Float kData2Int kData2Long kData2Short kData3Double kData3Float kData3Int kData3Long
kData3Short kData4Double kComponentListData kDoubleArrayData kIntArrayData kFloatArrayData kInt64ArrayData kUInt64ArrayData kUintArrayData
kLatticeData kMatrixData kMatrixArrayData kMeshData kNumericData kNurbsCurveData kNurbsSurfaceData kPointArrayData kFloatVectorArrayData
kFloatMatrixArrayData kSphereData kStringData kStringArrayData kSubdivData kVectorArrayData kDynArrayAttrsData kDynSweptGeometryData
kGeometryData kGenericData kFalloffFunction kAttribute kNumericAttribute kDoubleAngleAttribute kFloatAngleAttribute
kDoubleLinearAttribute kFloatLinearAttribute kTimeAttribute kUnitAttribute kEnumAttribute kMatrixAttribute kFloatMatrixAttribute kMessageAttribute
kTypedAttribute kCompoundAttribute kGenericAttribute kLightDataAttribute kAttribute2Double kAttribute2Float kAttribute2Int
kAttribute2Long kAttribute2Short kAttribute3Double kAttribute3Float kAttribute3Int kAttribute3Long kAttribute3Short kAttribute4Double
kDivisionsAttribute kComponent kCurveCVComponent kCurveEPComponent kCurveKnotComponent kCurveParamComponent kIsoparmComponent
kPivotComponent kSurfaceCVComponent kSurfaceEPComponent kSurfaceKnotComponent kSurfaceRangeComponent kTransformBoxComponent
kEdgeComponent kMeshEdgeComponent kMeshPolygonComponent kMeshFrEdgeComponent kMeshVertComponent kMeshMapComponent kMeshFaceVertComponent
kMeshVtxFaceComponent kSubdivCVComponent kSubdivEdgeComponent kSubdivFaceComponent kSubdivMapComponent kLatticeComponent
kSingleIndexedComponent kDoubleIndexedComponent kTripleIndexedComponent kUint64SingleIndexedComponent kSetGroupComponent kParticleComponent
kDynParticleSetComponent kDecayRegionCapComponent kDecayRegionComponent kTexturePlacement kLastComponent kManipulator kManip3D kTranslateManip
kTranslateManip2D kRotateManip kScaleManip kFreePointTriadManip kDirectionManip kDistanceManip kDiscManip kCurveSegmentManip
kPointOnCurveManip kPointOnSurfaceManip kToggleManip kStateManip kManipContainer kSelectionItem kSelectionList kMessage
kPolyEdgeComponent kGuide kGuideLine kLayeredTexture kLightProjectionGeometry kHeightField kBinaryData kGenericAttribute
kMeshComponent kCharacterOffset kObjectFilter kObjectMultiFilter kObjectNameFilter kObjectTypeFilter kObjectScriptFilter
kAttributeFilter kSelectionListOperator kSelectionListFilter kRenderUtilityList kRenderedImageSource kRenderPass kRenderPassSet
kRenderTarget kAISEnvFacade kDiskCache kCameraSet kCameraView kMute kPolySplitVert kAssembly kCurveNormalizerAngle kCurveNormalizerLinear
kTrackInfoManager kTransferFalloff kComponentFalloff kPrimitiveFalloff kUniformFalloff kBlendFalloff kSubsetFalloff kProximityFalloff
kNurbsToSubdiv kSubdivGeom kSubdivToNurbs kMultilisterLight kNurbsCircular2PtArc kNurbsCircular3PtArc kCreateBPManip
kColorMgtGlobals kShapeFragment kGreasePlane kGreasePlaneRenderShape kGreasePencilSequence kBezierCurve kBezierCurveData
kBezierCurveToNurbs kNurbsCurveToBezier kSmoothCurve kSmoothTangentSrf kFosterParent kMeshMapComponent kTextureList kTextureBakeSet
kVertexBakeSet kBakeSet kUVManip2D kMultDiv kAddMatrix kXformManip kLast kTimeEditor kTimeEditorClip kTimeEditorClipBase
kTimeEditorInterpolator kTimeEditorTracks kTimeEditorAnimSource kTimeWarp kTimeFunction kTimeEditorClipEvaluator kRenderSetupOverride
kEvaluator kJointClusterManip kIkSplineManip kWeightGeometryFilt kSelectionListData kQuadPtOnLineManip
"""


class _FnMeta(type(Api)):
    """A type of object Lila has none of still has a number, which nothing in the scene answers to."""

    def __getattr__(cls, name):
        if len(name) > 1 and name[0] == "k" and name[1].isupper():
            value = 5000 + len(_others)
            _others.append(name)
            setattr(cls, name, value)
            return value
        raise AttributeError(f"type object 'MFn' has no attribute {name!r}")


_others = []


class MFn(Api, metaclass=_FnMeta):
    """Function set types. Every object's type is one of these."""


_names = []
for _n in _MFN.split():
    if _n not in MFn.__dict__:
        setattr(MFn, _n, len(_names))
        _names.append(_n)


def fn_name(value):
    return _names[value] if 0 <= value < len(_names) else "kInvalid"


# Maya's names for node types, as function set types.
_NODE_FN = {
    "dependNode": "kDependencyNode", "dagNode": "kDagNode", "entity": "kEntity", "transform": "kTransform", "joint": "kJoint",
    "shape": "kShape", "mesh": "kMesh", "nurbsCurve": "kNurbsCurve", "bezierCurve": "kBezierCurve", "nurbsSurface": "kNurbsSurface",
    "lattice": "kLattice", "baseLattice": "kBaseLattice", "camera": "kCamera", "locator": "kLocator", "imagePlane": "kImagePlane",
    "light": "kLight", "ambientLight": "kAmbientLight", "nonAmbientLightShapeNode": "kNonAmbientLight",
    "nonExtendedLightShapeNode": "kNonExtendedLight", "directionalLight": "kDirectionalLight", "pointLight": "kPointLight",
    "spotLight": "kSpotLight", "areaLight": "kAreaLight", "volumeLight": "kVolumeLight", "clusterHandle": "kCluster",
    "softModHandle": "kSoftMod", "subdiv": "kSubdiv", "follicle": "kFollicle", "hairSystem": "kHairSystem", "nucleus": "kNucleus",
    "nCloth": "kNCloth", "nRigid": "kNRigid", "pfxHair": "kPfxHair", "pfxToon": "kPfxToon", "annotationShape": "kAnnotation",
    "renderBox": "kRenderBox", "renderCone": "kRenderCone", "renderSphere": "kRenderSphere", "geometryShape": "kGeometric",
    "arcLengthDimension": "kArcLength", "distanceDimShape": "kDimension", "fluidShape": "kFluid", "stroke": "kStroke",
    "sketchPlane": "kSketchPlane", "snapshotShape": "kSnapshotShape", "deformBend": "kDeformBend", "deformFlare": "kDeformFlare",
    "deformSine": "kDeformSine", "deformSquash": "kDeformSquash", "deformTwist": "kDeformTwist", "deformWave": "kDeformWave",
    "ikHandle": "kIkHandle", "ikEffector": "kIkEffector", "constraint": "kConstraint", "parentConstraint": "kParentConstraint",
    "pointConstraint": "kPointConstraint", "orientConstraint": "kOrientConstraint", "scaleConstraint": "kScaleConstraint",
    "aimConstraint": "kAimConstraint", "poleVectorConstraint": "kPoleVectorConstraint", "geometryConstraint": "kGeometryConstraint",
    "normalConstraint": "kNormalConstraint", "tangentConstraint": "kTangentConstraint", "pointOnPolyConstraint": "kPointOnPolyConstraint",
    "place3dTexture": "kPlace3dTexture", "dagContainer": "kDagContainer", "container": "kContainer", "containerBase": "kContainerBase",
    "objectSet": "kSet", "shadingEngine": "kShadingEngine", "displayLayer": "kDisplayLayer", "renderLayer": "kRenderLayer",
    "displayLayerManager": "kDisplayLayerManager", "renderLayerManager": "kRenderLayerManager", "animLayer": "kAnimLayer",
    "partition": "kPartition", "dagPose": "kDagPose", "creaseSet": "kCreaseSet", "character": "kCharacter", "keyingGroup": "kKeyingGroup",
    "animCurve": "kAnimCurve", "animCurveTL": "kAnimCurveTimeToDistance", "animCurveTA": "kAnimCurveTimeToAngular",
    "animCurveTU": "kAnimCurveTimeToUnitless", "animCurveTT": "kAnimCurveTimeToTime", "animCurveUL": "kAnimCurveUnitlessToDistance",
    "animCurveUA": "kAnimCurveUnitlessToAngular", "animCurveUU": "kAnimCurveUnitlessToUnitless", "animCurveUT": "kAnimCurveUnitlessToTime",
    "geometryFilter": "kGeometryFilt", "skinCluster": "kSkinClusterFilter", "blendShape": "kBlendShape", "cluster": "kClusterFilter",
    "softMod": "kSoftModFilter", "ffd": "kFFD", "tweak": "kTweak", "nonLinear": "kNonLinear", "wire": "kWire", "wrap": "kWrapFilter",
    "sculpt": "kSculpt", "deltaMush": "kDeltaMush", "tension": "kTension", "proximityWrap": "kProximityWrap",
    "shrinkWrap": "kShrinkWrapFilter", "textureDeformer": "kTextureDeformer", "weightGeometryFilter": "kWeightGeometryFilt",
    "addDoubleLinear": "kAddDoubleLinear", "multDoubleLinear": "kMultDoubleLinear", "multiplyDivide": "kMultiplyDivide",
    "plusMinusAverage": "kPlusMinusAverage", "reverse": "kReverse", "clamp": "kClamp", "condition": "kCondition",
    "blendColors": "kBlendColors", "blendWeighted": "kBlendWeighted", "remapValue": "kRemapValue", "remapColor": "kRemapColor",
    "remapHsv": "kRemapHsv", "setRange": "kSetRange", "samplerInfo": "kSamplerInfo", "distanceBetween": "kDistanceBetween",
    "angleBetween": "kAngleBetween", "vectorProduct": "kVectorProduct", "pointMatrixMult": "kPointMatrixMult",
    "fourByFourMatrix": "kFourByFourMatrix", "addMatrix": "kMatrixAdd", "holdMatrix": "kMatrixHold", "multMatrix": "kMatrixMult",
    "passMatrix": "kMatrixPass", "wtAddMatrix": "kMatrixWtAdd", "decomposeMatrix": "kDecomposeMatrix", "composeMatrix": "kComposeMatrix",
    "inverseMatrix": "kInverseMatrix", "aimMatrix": "kAimMatrix", "blendMatrix": "kBlendMatrix", "pickMatrix": "kPickMatrix",
    "parentMatrix": "kParentMatrix", "unitConversion": "kUnitConversion", "unitToTimeConversion": "kUnitToTimeConversion",
    "timeToUnitConversion": "kTimeToUnitConversion", "time": "kTime", "choice": "kChoice", "expression": "kExpression",
    "pairBlend": "kPairBlend", "motionPath": "kMotionPath", "network": "kNetwork", "script": "kScript", "controller": "kController",
    "groupId": "kGroupId", "groupParts": "kGroupParts", "transformGeometry": "kTransformGeometry", "reference": "kReference",
    "unknown": "kUnknown", "unknownDag": "kUnknownDag", "unknownTransform": "kUnknownTransform", "ikSolver": "kIkSolver",
    "ikRPsolver": "kRPsolver", "ikSCsolver": "kSCsolver", "ikSplineSolver": "kSplineSolver", "ikSystem": "kIkSystem",
    "lambert": "kLambert", "blinn": "kBlinn", "phong": "kPhong", "phongE": "kPhongExplorer", "anisotropic": "kAnisotropy",
    "layeredShader": "kLayeredShader", "surfaceShader": "kSurfaceShader", "useBackground": "kUseBackground", "rampShader": "kRampShader",
    "standardSurface": "kStandardSurface", "shadingMap": "kShadingMap", "reflect": "kReflect", "displacementShader": "kDisplacementShader",
    "texture2d": "kTexture2d", "texture3d": "kTexture3d", "textureEnv": "kTextureEnv", "file": "kFileTexture",
    "psdFileTex": "kPsdFileTexture", "checker": "kChecker", "noise": "kNoise", "ramp": "kRamp", "fractal": "kFractal", "grid": "kGrid",
    "bulge": "kBulge", "cloth": "kCloth", "mountain": "kMountain", "ocean": "kOcean", "water": "kWater", "movie": "kMovie",
    "layeredTexture": "kLayeredTexture", "place2dTexture": "kPlace2dTexture", "projection": "kProjection", "bump2d": "kBump",
    "bump3d": "kBump3d", "gammaCorrect": "kGammaCorrect", "hsvToRgb": "kHsvToRgb", "rgbToHsv": "kRgbToHsv", "luminance": "kLuminance",
    "contrast": "kContrast", "lightInfo": "kLightInfo", "lightLinker": "kLightLink", "lightList": "kLightList",
    "defaultShaderList": "kShaderList", "renderGlobals": "kRenderGlobals", "resolution": "kResolution", "renderQuality": "kRenderQuality",
    "polyModifier": "kPolyModifier", "polyCreator": "kPolyCreator", "polyPrimitive": "kPolyPrimitive", "polyCube": "kPolyCube",
    "polySphere": "kPolySphere", "polyCylinder": "kPolyCylinder", "polyCone": "kPolyCone", "polyTorus": "kPolyTorus",
    "polyPlane": "kPolyPlane", "polyPyramid": "kPolyPyramid", "polyPipe": "kPolyPipe", "polyPrism": "kPolyPrism", "polyHelix": "kPolyHelix",
    "polyTweak": "kPolyTweak", "polyExtrudeFace": "kPolyExtrudeFacet", "polyExtrudeEdge": "kPolyExtrudeEdge", "polyBevel3": "kPolyBevel3",
    "polySmoothFace": "kPolySmoothFacet", "polySoftEdge": "kPolySoftEdge", "polyNormal": "kPolyNormal", "polySplit": "kPolySplit",
    "polyMergeVert": "kPolyMergeVert", "polyTriangulate": "kPolyTriangulate", "polyReduce": "kPolyReduce", "polyUnite": "kPolyUnite",
    "polySeparate": "kPolySeparate", "polyMirror": "kPolyMirror", "deleteComponent": "kPolyModifier", "polySplitRing": "kPolySplitRing",
    "makeNurbCircle": "kCircle", "makeNurbSphere": "kNurbsSphere", "makeNurbPlane": "kNurbsPlane", "makeNurbCylinder": "kNurbsCylinder",
    "curveInfo": "kCurveInfo", "pointOnCurveInfo": "kPointOnCurveInfo", "pointOnSurfaceInfo": "kPointOnSurfaceInfo",
    "closestPointOnSurface": "kClosestPointOnSurface", "loft": "kSkin", "rebuildCurve": "kRebuildCurve", "attachCurve": "kAttachCurve",
    "detachCurve": "kDetachCurve", "revolve": "kRevolve", "extrude": "kExtrude", "offsetCurve": "kOffsetCurve",
    "reverseCurve": "kReverseCurve", "uvPin": "kUVPin", "proximityPin": "kProximityPin", "hyperLayout": "kHyperLayout",
    "animBlendNodeBase": "kBlendNodeBase", "animBlendNodeAdditiveRotation": "kBlendNodeAdditiveRotation",
    "animBlendNodeAdditiveScale": "kBlendNodeAdditiveScale", "animBlendNodeBoolean": "kBlendNodeBoolean",
    "animBlendNodeAdditive": "kBlendNodeDouble", "animBlendNodeAdditiveDA": "kBlendNodeDoubleAngle",
    "animBlendNodeAdditiveDL": "kBlendNodeDoubleLinear", "animBlendNodeEnum": "kBlendNodeEnum", "animBlendNodeAdditiveF": "kBlendNodeFloat",
    "animBlendNodeAdditiveFA": "kBlendNodeFloatAngle", "animBlendNodeAdditiveFL": "kBlendNodeFloatLinear",
    "animBlendNodeAdditiveI16": "kBlendNodeInt16", "animBlendNodeAdditiveI32": "kBlendNodeInt32", "animBlendNodeTime": "kBlendNodeTime",
    "shot": "kShot", "sequencer": "kSequencer", "sequenceManager": "kSequenceManager", "mute": "kMute", "snapshot": "kSnapshot",
    "polyMoveVertex": "kPolyMoveVertex", "polyColorPerVertex": "kPolyColorPerVertex", "gpuCache": "kPluginShape",
}  # fmt: skip

# Function sets a type also answers to, beyond its node type's ancestors.
_ALSO = {
    "kMesh": ("kMeshGeom", "kPolyMesh"), "kNurbsCurve": ("kNurbsCurveGeom", "kCurve"), "kNurbsSurface": ("kNurbsSurfaceGeom", "kSurface"),
    "kBezierCurve": ("kNurbsCurve", "kNurbsCurveGeom", "kCurve"), "kLattice": ("kLatticeGeom",), "kSet": ("kEntity", "kObjectSet"),
    "kShadingEngine": ("kSet", "kEntity", "kObjectSet"), "kDagContainer": ("kContainerBase", "kContainer"),
    "kLambert": ("kMaterial",), "kSurfaceShader": ("kMaterial",), "kShape": ("kNamedObject",),
}  # fmt: skip


def node_fn(type_name, chain):
    """A node type's own function set type, by name."""
    for t in [type_name] + list(reversed(chain)):
        if t in _NODE_FN:
            return _NODE_FN[t]
    return "kDependencyNode"


def node_fns(type_name, chain):
    """Every function set type a node type answers to, as numbers."""
    names = {"kBase", "kNamedObject", "kDependencyNode"}
    for t in list(chain) + [type_name]:
        n = _NODE_FN.get(t)
        if n:
            names.add(n)
            names.update(_ALSO.get(n, ()))
    return frozenset(getattr(MFn, n) for n in names if n in MFn.__dict__)


def types_of(fn):
    """The node types that are exactly an MFn type."""
    name = fn_name(fn)
    return [t for t, n in _NODE_FN.items() if n == name]


class MSpace(Api):
    kInvalid, kTransform, kPreTransform, kPostTransform, kWorld, kLast = range(6)
    kObject = 2


class MIteratorType(Api):
    kMObject, kMDagPath, kMPlugObject = range(3)

    def __init__(self):
        self._filter, self._list, self.objectType = [0], False, 0

    def setObjectType(self, t):
        self.objectType = t

    @property
    def filterType(self):
        return self._filter[0]

    @filterType.setter
    def filterType(self, t):
        self._filter, self._list = [t], False

    @property
    def filterList(self):
        return list(self._filter)

    @filterList.setter
    def filterList(self, types):
        self._filter, self._list = list(types), True

    @property
    def filterListEnabled(self):
        return self._list


# Built-in node type ids are four letters.
TYPE_IDS = {
    "transform": "XFRM", "joint": "JOIN", "mesh": "DMSH", "nurbsCurve": "NCRV", "nurbsSurface": "NSRF", "camera": "DCAM",
    "locator": "LOCT", "skinCluster": "FSCL", "objectSet": "OBST", "shadingEngine": "SHAD", "blendShape": "FBLS", "cluster": "FCLS",
    "animCurveTL": "PCTL", "animCurveTA": "PCTA", "animCurveTU": "PCTU", "animCurveTT": "PCTT", "animCurveUL": "PCUL",
    "animCurveUA": "PCUA", "animCurveUU": "PCUU", "animCurveUT": "PCUT", "lambert": "RLAM", "blinn": "RBLN", "phong": "RPHO",
    "file": "RTFT", "place2dTexture": "RPL2", "multiplyDivide": "RMDI", "plusMinusAverage": "RPMA", "reverse": "RRVS",
    "condition": "RCND", "blendColors": "RBL2", "network": "NTWK", "multMatrix": "DMTM", "parentConstraint": "DPAR",
    "pointConstraint": "DPTC", "orientConstraint": "DORC", "scaleConstraint": "DSCC", "aimConstraint": "DAMC", "displayLayer": "DSPL",
    "groupId": "GPID", "dagPose": "FPOS", "tweak": "FMPT", "ikHandle": "KHDL", "ikEffector": "KEFF", "unitConversion": "DUNT",
    "expression": "DEXP", "reference": "REFN", "script": "SCRP", "animLayer": "ANLR",
}  # fmt: skip


def type_id(name):
    """A built-in type's id, None when we do not know it."""
    code = TYPE_IDS.get(name)
    return int.from_bytes(code.encode(), "big") if code else None
