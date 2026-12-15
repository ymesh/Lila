"""maya.OpenMayaFX: fluids, fields, particles and hair. Its classes import and raise unsupported when used."""

from maya import _om
from maya._om import stubs

NAMES = """
MFnAirField MFnDragField MFnField MFnGravityField MFnNewtonField MFnRadialField MFnTurbulenceField MFnUniformField MFnVortexField
MFnVolumeAxisField MFnFluid MFnParticleSystem MFnInstancer MFnPfxGeometry MItInstancer MDynSweptLine MDynSweptTriangle MDynamicsUtil
MFnDynSweptGeometryData MFnNIdData MFnNObjectData MFnNgParticle MRenderLine MRenderLineArray MHairSystem MnCloth MnObject MnParticle
MnRigid MnSolver MFnArrayAttrsData MRampAttribute MFnFluidData
""".split()
for _name in NAMES:
    globals()[_name] = stubs.unused(_name)
__getattr__ = _om.missing("OpenMayaFX")
