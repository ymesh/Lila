lila_module(lila_scene Scene
    AnimCommands.cpp
    AnimCurve.cpp
    AnimLayer.cpp
    AnimInterpolator.cpp
    RotationCurve.cpp
    CurveModifiers.cpp
    AnimKeyOps.cpp
    RotationCommands.cpp
    Repeat.cpp
    ArrayGroup.cpp ArrayGroup.h
    AutoBevel.cpp
    Debevel.cpp
    BooleanModifier.cpp
    Booleans.cpp
    BoundingMesh.cpp
    Camera.cpp
    CenterInMesh.cpp
    ComponentPick.cpp
    ComponentQuery.cpp
    ContactCheck.cpp ContactCheck.h
    Targets.cpp Targets.h
    ConformCommands.cpp
    Components.cpp
    SelectPaths.cpp
    Constraint.cpp
    Pin.cpp Pin.h
    Deformers.cpp
    Lattice.cpp Lattice.h
    ShapeDeformers.cpp ShapeDeformers.h
    SurfaceDeformers.cpp SurfaceDeformers.h
    TextureDeformers.cpp TextureDeformers.h
    DeformEval.cpp DeformEval.h
    DeformWeights.cpp DeformWeights.h
    CorrectionDeformer.cpp
    Fields.cpp Fields.h
    Drivers.cpp
    Duplicate.cpp
    DisplayLayers.cpp
    ObjectDisplay.cpp ObjectDisplay.h
    ObjectNotes.cpp ObjectNotes.h
    EditSkeleton.cpp
    ExtrudeModifier.cpp ExtrudeModifier.h
    SplitRingsModifier.cpp SplitRingsModifier.h
    Pieces.cpp Pieces.h
    AutoPose.cpp AutoPose.h
    FullBodyIk.cpp FullBodyIk.h
    Grapple.cpp Grapple.h
    Strings.cpp Strings.h
    BendBonesDeformer.cpp BendBonesDeformer.h
    Fracture.cpp Fracture.h
    DominantInfluence.cpp
    Ghosts.cpp
    Graph.cpp
    HudStats.cpp HudStats.h
    SceneIndex.cpp SceneIndex.h
    Ik.cpp
    Instancing.cpp
    IkSolverRegistry.cpp
    ImagePlane.cpp
    ImagePlaneCut.cpp
    Diagnostics.cpp
    Isolation.cpp
    LastOp.cpp
    Light.cpp Light.h
    PostProcess.cpp PostProcess.h
    Ink.cpp Ink.h
    SkyAtmosphere.cpp SkyAtmosphere.h
    FloatPrecision.cpp FloatPrecision.h
    ManifoldInput.cpp ManifoldInput.h
    ColorManagement.cpp ColorManagement.h
    LodGroup.cpp LodGroup.h
    MaterialInstances.cpp
    Materials.cpp
    MathNodes.cpp MathNodes.h
    Expression.cpp Expression.h
    MeshCache.cpp MeshCache.h
    Measure.cpp
    MeasureMath.cpp
    MeasureSelection.cpp
    MeshData.cpp
    MeshEdit.cpp
    MeshEditComponentOps.cpp
    MeshEditKnife.cpp
    MeshEditMeshOps.cpp
    MeshEditNormals.cpp
    MeshEditSymmetry.cpp
    MeshEditTransform.cpp
    MeshBoolean.cpp
    MeshFileCommands.cpp
    MeshNodes.cpp
    MeshPaging.cpp
    ModifierCommands.cpp
    Morphs.cpp
    MorphTransfer.cpp
    Modifiers.cpp
    Naming.cpp
    NodeBounds.cpp NodeBounds.h
    ObjectOps.cpp
    ObjectSets.cpp
    Offsets.cpp
    OrientPivot.cpp OrientPivot.h
    Node.cpp
    Plug.cpp
    Picker.cpp
    Poses.cpp
    Relocate.cpp Relocate.h
    ProxySet.cpp ProxySet.h StandIns.cpp StandIns.h
    RenderSettings.cpp
    PerObject.cpp
    Rig.cpp
    RigElements.cpp
    RigElementCommands.cpp
    UnrealCheck.cpp UnrealCheck.h
    SplineChain.cpp SplineChain.h SplineChainSolve.h
    RubberHose.cpp
    SceneCommands.cpp
    AttrCommands.cpp AttrComponents.cpp AttrComponents.h
    ComponentValues.cpp ComponentValues.h
    LightingChannels.cpp LightingChannels.h
    SceneGraphCommands.cpp SceneGraph.h
    SceneData.cpp
    Georef.cpp
    GeoSidecar.cpp
    SceneScripts.cpp
    SelectAs.cpp
    Simulation.cpp
    Skin.cpp
    SkinBake.cpp SkinBake.h
    SkinMethods.cpp SkinMethods.h
    SkinPaint.cpp SkinPaint.h
    WeightProxy.cpp WeightProxy.h WeightProxyCage.cpp WeightProxyCage.h WeightProxyFill.cpp WeightProxyFill.h SkinWeightsIo.cpp SkinWeightsIo.h
    Jiggle.cpp Jiggle.h
    SmartJoin.cpp
    SplitMesh.cpp SplitMesh.h
    BatchRename.cpp
    SoftSelect.cpp
    Spaces.cpp
    SpecSteps.cpp SpecSteps.h
    Overlap.cpp Overlap.h
    Take.cpp
    TextureFolders.cpp
    TransferAttributes.cpp
    ProxyNormalsModifier.cpp
    Transform.cpp
    TransformCommands.cpp
    TransformOps.cpp
    Turntable.cpp Turntable.h
    ViewState.cpp ViewState.h)

find_package(Eigen3 CONFIG REQUIRED)
find_package(meshoptimizer CONFIG REQUIRED)
find_package(manifold CONFIG REQUIRED)
find_package(PROJ CONFIG REQUIRED)
target_link_libraries(lila_scene PUBLIC lila_ops lila_geo PRIVATE lila_deform lila_retopo lila_uv meshoptimizer::meshoptimizer manifold::manifold Eigen3::Eigen PROJ::proj)
