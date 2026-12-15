"""Classes tools may import, subclass and read constants of, but not use: plugin classes, data handles, rendering and the like."""

from .core import Api, NoUse, PluginClass, ns1, ns2, unsupported

kUnknownParameter = "unknown"

_PLUGIN = """
MPxCommand MPxNode MPxDeformerNode MPxGeometryFilter MPxSkinCluster MPxBlendShape MPxSurfaceShape MPxComponentShape MPxTransform
MPxTransformationMatrix MPxData MPxGeometryData MPxGeometryIterator MPxFileTranslator MPxConstraint MPxConstraintCommand MPxEmitterNode
MPxFieldNode MPxSpringNode MPxIkSolverNode MPxIkSolver MPxHwShaderNode MPxHardwareShader MPxImagePlane MPxMotionPathNode MPxObjectSet
MPxManipContainer MPxManipulatorNode MPxParticleAttributeMapperNode MPxPolyTrg MPxPolyTweakUVCommand MPxPolyTweakUVInteractiveCommand
MPxCameraSet MPxCacheFormat MPxAttributePatternFactory MPxModelEditorCommand MPxControlCommand MPxContext MPxContextCommand MPxToolCommand
MPxSelectionContext MPxTexContext MPxDragAndDropBehavior MPxMidiInputDevice MPxUITableControl MPxGlBuffer MPxMayaAsciiFilter
MPxFluidEmitterNode MPxLocatorNode MPxTransformPreRotation MPxTransform_BoundingBox MPxPolyTweakUVCommand_ MPxAssembly MPxRepresentation MPxClientDeviceNode MPxThreadedDeviceNode MPxMultiPolyTweakUVCommand MPxAccessory MPxAnimCurveInterpolator
"""

_OTHER = """
MFnCameraSet MFnStandardSurfaceShader MFnUInt64ArrayData MFnPlugin MSyntax MArgDatabase MArgParser MArgList MUserData MDataBlock MDataHandle MArrayDataHandle MArrayDataBuilder
MFnNurbsSurface MItSurfaceCV MNurbsIntersector MFnSubd MFnSubdData MFnSubdNames MFnLattice MFnLatticeData MFnLight MFnNonAmbientLight
MFnNonExtendedLight MFnAmbientLight MFnDirectionalLight MFnPointLight MFnSpotLight MFnAreaLight MFnVolumeLight MFnLambertShader
MFnReflectShader MFnBlinnShader MFnPhongShader MFnPhongEShader MFnAnisotropyShader MFnLayeredShader MFnRenderLayer MFnPartition
MFnExpression MFnPluginData MFnGenericData MFnDynSweptGeometryData MFnArrayAttrsData MFnSphereData MFnNObjectData MFnNIdData
MFnAssembly MFnContainerDagNode MFnUint64SingleIndexedComponent MMeshSmoothOptions MMeshIsectAccelParams MTesselationParams
MTrimBoundaryArray MRampAttribute MCurveAttribute MPlane MPolyMessageUtil MRenderUtil MRenderView MSwatchRenderBase MTextureManager
MFnToolContext MToolsInfo MExternalContentInfoTable MExternalContentLocationTable MAttributeSpec MAttributeIndex MAttributePattern
MAttributePatternArray MEvaluationNode MEvaluationNodeIterator MEvaluationManager MCacheConfigRuleRegistry MEvaluatorRegistry
MAutoCLEvent MCacheFormatDescription MCommandResult MComputation MProfiler MProfilingScope MStreamUtils MCreatorFunction
MPointOnNurbs MItInstancer MItSubdVertex MItSubdEdge MItSubdFace MItMeshFaceVertexTangents MQuadrangulation MUintSelection
MFnVolumeAxisField MObjectListFilter MMeshIntersectorCache MNodeClass MPolyMessageIds MParentingEdit MConnectDisconnectAttrEdit
MAddRemoveAttrEdit MSetAttrEdit MFcurveEdit MEdit MItEdits MAssetManager MColorManagementUtilities MOpenCLInfo MSharedPtr
MTransformMatrix MFnCompoundData MFnFalloffFunction MIffFile MIffTag MCurveParamData MTypeDescriptor MUiMessageBase
"""

_ANIM = """
MFnLattice MFnWireDeformer MFnBlendShapeDeformer MFnClip MFnCharacter MFnHikEffector MFnIkEffector MFnIkHandle MFnIkJoint MFnIkSolver MFnLatticeDeformer
MFnMotionPath MFnWeightGeometryFilter MFnKeyframeDelta MFnKeyframeDeltaAddRemove MFnKeyframeDeltaBlockAddRemove MFnKeyframeDeltaMove
MFnKeyframeDeltaScale MFnKeyframeDeltaTangent MFnKeyframeDeltaWeighted MFnKeyframeDeltaInfType MFnKeyframeDeltaBreakdown
MAnimCurveClipboard MAnimCurveClipboardItem MAnimCurveClipboardItemArray MAnimMessage MIkSystem MIkHandleGroup MItKeyframe
MRotateAxisUtil MTimeSliderCustomDrawManager MSkinClusterUtil
"""

_RENDER = """
MRenderer MDrawRegistry MGeometry MGeometryExtractor MGeometryRequirements MVertexBuffer MIndexBuffer MVertexBufferArray
MVertexBufferDescriptor MVertexBufferDescriptorList MIndexBufferDescriptor MIndexBufferDescriptorList MRenderItem MRenderItemList
MShaderInstance MShaderManager MShaderCompileMacro MTexture MTextureArgument MTextureDescription MTextureManager MTextureUpdateRegion
MRenderTarget MRenderTargetManager MRenderTargetDescription MRenderTargetAssignment MDepthStencilTargetAssignment MRenderOperation
MRenderOverride MSceneRender MQuadRender MPresentTarget MHUDRender MClearOperation MUserRenderOperation MUIDrawManager MFrameContext
MDrawContext MPassContext MStateManager MBlendState MBlendStateDesc MRasterizerState MRasterizerStateDesc MDepthStencilState
MDepthStencilStateDesc MSamplerState MSamplerStateDesc MDrawData MAttributeParameterMapping MAttributeParameterMappingList
MComponentDataIndexing MComponentDataIndexingList MFragmentManager MCameraOverride MHWGeometryUtilities MGeometryUtilities
MPxDrawOverride MPxGeometryOverride MPxSubSceneOverride MPxShaderOverride MPxSurfaceShadingNodeOverride MPxShadingNodeOverride
MPxComponentConverter MPxIndexBufferMutator MPxPrimitiveGenerator MPxVertexBufferGenerator MPxVertexBufferMutator MPxImagePlaneOverride
MSelectionContext MSelectionInfo MSubSceneContainer MVaryingParameter MVaryingParameterList MUniformParameter MUniformParameterList
MInitContext MInitFeedback MLightParameterInformation MPassContextNames MRenderProfile MRenderParameters MRenderSetup MInstancerRender
MRampTexture MIntersection MTargetBlendDesc MGeometryIndexMapping MPolyGeometryOverride MRenderUtilities MSwatchRender
MCommonRenderSettingsData MFxInstance MGLFunctionTable MGLMatrixStack MHardwareRenderer MHwrCallback MLightLinks MRenderCallback
MRenderData MRenderShadowData MRenderingInfo MRenderUtil MRenderView MSwatchRenderBase MSwatchRenderRegister MViewportRenderer
MHwTextureManager MGLdefinitions MFnRenderPass MFnRenderLayer MFnImageSource MLightLinksInfo MHardwareRendererGlobals MRenderLine
MRenderLineArray MRenderFlag MD3D9Renderer MVaryingParameterInfo
"""

# For maya.OpenMayaUI and maya.api.OpenMayaUI, which have working classes of their own beside these.
_UI = """
MPxLocatorNode MPxSurfaceShapeUI MPx3dModelView MPxHwShaderNode MPxManipContainer MPxManipulatorNode MPxContext MPxContextCommand
MPxDragAndDropBehavior MPxModelEditorCommand MPxControlCommand MPxUITableControl MPxSelectionContext MPxTexContext MPxToolCommand
MPxGlBuffer MPxMultiPolyTweakUVCommand MPxPolyTweakUVCommand MPxPolyTweakUVInteractiveCommand MPxUIControl MPxWindowPane
"""

UI = _UI.split()
PLUGIN, OTHER, ANIM, RENDER = (t.split() for t in (_PLUGIN, _OTHER, _ANIM, _RENDER))


def _make(name):
    if hasattr(ns2, name):
        return
    if name.startswith("MPx"):
        made = type(name, (PluginClass,), {"__module__": __name__})
        setattr(ns2, name, made)
    else:
        made = type(Api)(name, (NoUse,), {"__module__": __name__})
    setattr(ns1, name, made)


for _n in PLUGIN + OTHER + ANIM + RENDER + UI:
    _make(_n)


def _constants(cls, names, start=0):
    for i, n in enumerate(names.split(), start):
        setattr(getattr(ns2, cls), n, i)


def unused(name):
    """A 1.0 class tools may name and subclass but not use."""
    _make(name)
    return getattr(ns1, name)


# What class bodies and module-level code read before anything is used.
_constants(
    "MPxNode",
    "kDependNode kLocatorNode kDeformerNode kManipContainer kSurfaceShape kFieldNode kEmitterNode kSpringNode kIkSolverNode "
    "kHardwareShader kHwShaderNode kTransformNode kObjectSet kFluidEmitterNode kImagePlaneNode kParticleAttributeMapperNode "
    "kCameraSetNode kConstraintNode kManipulatorNode kMotionPathNode kClientDeviceNode kThreadedDeviceNode kAssembly kGeometryFilter "
    "kSkinCluster kBlendShape kLast",
)
_constants("MSyntax", "kInvalidArgType kNoArg kBoolean kLong kDouble kString kUnsigned kDistance kAngle kTime kSelectionItem kLastArgType")
_constants("MSyntax", "kNone kStringObjects kSelectionList kLastObjectFormat")
_constants("MRenderer", "kOpenGL kDirectX11 kOpenGLCoreProfile")
setattr(ns2.MRenderer, "kOpenGL", 1)
setattr(ns2.MRenderer, "kDirectX11", 2)
setattr(ns2.MRenderer, "kOpenGLCoreProfile", 4)
setattr(ns2.MRenderer, "kAllDevices", 7)
_constants("MGeometry", "kInvalidPrimitive kPoints kLines kLineStrip kTriangles kTriangleStrip kAdjacentTriangles kAdjacentTriangleStrip")
_constants("MGeometry", "kInvalidType kFloat kDouble kChar kUnsignedChar kInt16 kUnsignedInt16 kInt32 kUnsignedInt32")
_constants("MGeometry", "kInvalidSemantic kPosition kNormal kTexture kColor kTangent kBitangent kTangentWithSign")
_constants("MPxDeformerNode", "kDefault")
for _c in ("MPxDeformerNode", "MPxGeometryFilter", "MPxSkinCluster", "MPxBlendShape"):
    for _a in ("input", "inputGeom", "envelope", "groupId", "outputGeom", "weights", "weightList", "matrix", "bindPreMatrix"):
        setattr(getattr(ns2, _c), _a, None)
for _c in ("MPxManipContainer", "MPxManipulatorNode"):
    getattr(ns2, _c).addToManipConnectTable = classmethod(lambda cls, *a: None)


class _Manager:
    """A renderer manager, which tools fetch at import. Using it raises unsupported."""

    def __init__(self, name):
        self._name = name

    def __getattr__(self, name):
        if name.startswith("_"):
            raise AttributeError(name)
        raise unsupported(f"{self._name}.{name}")


for _a in ("Texture", "Shader", "Fragment", "RenderTarget"):
    _manager = _Manager(f"M{_a}Manager")
    setattr(ns2.MRenderer, f"get{_a}Manager", staticmethod(lambda m=_manager: m))


def _refused(what):
    def call(*args, **kw):
        raise unsupported(what)

    return staticmethod(call)


for _a in ("addAttribute", "attributeAffects", "inheritAttributesFrom", "addExistingAttribute"):
    for _c in PLUGIN:
        if _c.endswith(("Node", "Container", "Filter", "Cluster", "Shape", "Transform", "Constraint", "Solver", "Plane", "Set")):
            setattr(getattr(ns2, _c), _a, _refused(f"{_c}.{_a}"))
for _a in ("displayInfo", "displayWarning", "displayError", "setResult", "clearResult", "isCurrentResultArray", "currentResult"):
    setattr(ns2.MPxCommand, _a, _refused(f"MPxCommand.{_a}"))
del _n, _c, _a
