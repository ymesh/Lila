#include "LilaLinkMaterialMaster.h"

#include "LilaLinkHeightNormal.h"
#include "LilaLinkMaterialFunction.h"

#include "Engine/Texture.h"
#include "MaterialEditingLibrary.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpressionAdd.h"
#include "Materials/MaterialExpressionAppendVector.h"
#include "Materials/MaterialExpressionComponentMask.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionConstant4Vector.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionLinearInterpolate.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionMultiply.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionStaticBool.h"
#include "Materials/MaterialExpressionStaticBoolParameter.h"
#include "Materials/MaterialExpressionStaticSwitch.h"
#include "Materials/MaterialExpressionTextureCoordinate.h"
#include "Materials/MaterialExpressionTextureObject.h"
#include "Materials/MaterialExpressionTextureObjectParameter.h"
#include "Materials/MaterialExpressionTextureProperty.h"
#include "Materials/MaterialExpressionTextureSampleParameter2D.h"
#include "Materials/MaterialExpressionUtils.h"
#include "Materials/MaterialExpressionVectorParameter.h"
#include "Materials/MaterialFunction.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "UObject/Package.h"

namespace
{
constexpr int32 Version = 2;
const TCHAR* const VersionKey = TEXT("LilaLinkVersion");
const TCHAR* const White = TEXT("/Engine/EngineResources/WhiteSquareTexture.WhiteSquareTexture");
const TCHAR* const FlatNormal = TEXT("/Engine/EngineMaterials/DefaultNormal.DefaultNormal");
const TCHAR* const Black = TEXT("/Engine/EngineResources/Black.Black");

/** The nodes of the core's graph, named for what they do. */
struct FCoreGraph
{
	LilaLink::FFunctionGraph& G;

	UMaterialExpression* Value(float V)
	{
		auto* E = G.New<UMaterialExpressionConstant>(-1500);
		E->R = V;
		return E;
	}

	UMaterialExpression* Value(const FLinearColor& V)
	{
		auto* E = G.New<UMaterialExpressionConstant3Vector>(-1500);
		E->Constant = V;
		return E;
	}

	UMaterialExpression* Scalar(const TCHAR* Name, float V, const TCHAR* Description) { return G.Input(Name, FunctionInput_Scalar, Value(V), Description); }

	UMaterialExpression* Vector(const TCHAR* Name, const FLinearColor& V, const TCHAR* Description)
	{
		return G.Input(Name, FunctionInput_Vector3, Value(V), Description);
	}

	UMaterialExpression* Sample(const TCHAR* Name, const TCHAR* Description)
	{
		auto* E = G.New<UMaterialExpressionConstant4Vector>(-1500);
		E->Constant = FLinearColor::White;
		return G.Input(Name, FunctionInput_Vector4, E, Description);
	}

	UMaterialExpression* Switch(const TCHAR* Name, const TCHAR* Description)
	{
		return G.Input(Name, FunctionInput_StaticBool, G.New<UMaterialExpressionStaticBool>(-1500), Description);
	}

	UMaterialExpression* Pick(UMaterialExpression* On, UMaterialExpression* A, UMaterialExpression* B)
	{
		auto* E = G.New<UMaterialExpressionStaticSwitch>(0);
		E->A.Connect(0, A);
		E->B.Connect(0, B);
		E->Value.Connect(0, On);
		return E;
	}

	UMaterialExpression* Mask(UMaterialExpression* In, bool R, bool Green, bool B, bool A)
	{
		auto* E = G.New<UMaterialExpressionComponentMask>(-600);
		E->R = R;
		E->G = Green;
		E->B = B;
		E->A = A;
		E->Input.Connect(0, In);
		return E;
	}

	UMaterialExpression* Lerp(UMaterialExpression* A, UMaterialExpression* B, UMaterialExpression* Alpha)
	{
		auto* E = G.New<UMaterialExpressionLinearInterpolate>(-300);
		E->A.Connect(0, A);
		E->B.Connect(0, B);
		E->Alpha.Connect(0, Alpha);
		return E;
	}

	UMaterialExpression* Multiply(UMaterialExpression* A, UMaterialExpression* B)
	{
		auto* E = G.New<UMaterialExpressionMultiply>(-300);
		E->A.Connect(0, A);
		E->B.Connect(0, B);
		return E;
	}

	UMaterialExpression* Add(UMaterialExpression* A, UMaterialExpression* B)
	{
		auto* E = G.New<UMaterialExpressionAdd>(-300);
		E->A.Connect(0, A);
		E->B.Connect(0, B);
		return E;
	}
};

/** MF_LilaHeightNormal's maths on plain inputs: its own parameters would hide the caller's defaults. */
UMaterialExpression* HeightNormal(FCoreGraph& C, UMaterialExpression* Detail)
{
	LilaLink::FFunctionGraph& G = C.G;
	auto* Object = G.New<UMaterialExpressionTextureObject>(-1500);
	Object->Texture = LoadObject<UTexture>(nullptr, Black);
	Object->SamplerType = SAMPLERTYPE_LinearGrayscale;
	UMaterialExpression* Height = G.Input(TEXT("HeightMap"), FunctionInput_Texture2D, Object, TEXT("The height map, 16 bit, with 0.5 at the surface."));
	UMaterialExpression* Uvs = G.Input(TEXT("UVs"), FunctionInput_Vector2, G.New<UMaterialExpressionTextureCoordinate>(-1500), TEXT("The height map's UVs."));
	UMaterialExpression* Depth = C.Scalar(TEXT("HeightDepth"), 5.0f, TEXT("cm from height 0 to height 1."));
	auto* Size = G.New<UMaterialExpressionAppendVector>(-800);
	Size->A.Connect(0, C.Scalar(TEXT("HeightUVWidth"), 100.0f, TEXT("World size of the UV square along U, cm.")));
	Size->B.Connect(0, C.Scalar(TEXT("HeightUVHeight"), 100.0f, TEXT("World size of the UV square along V, cm.")));
	auto* Texel = G.New<UMaterialExpressionTextureProperty>(-800);
	Texel->Property = TMTM_TexelSize;
	Texel->TextureObject.Connect(0, Height);

	auto* E = G.New<UMaterialExpressionCustom>(-400);
	E->Description = TEXT("Lila Height Normal");
	E->Code = LilaLink::HeightNormalHlsl(TEXT("HeightTex"), TEXT("UV"), TEXT("Texel"), TEXT("Depth / max(Size, 1e-3)"), TEXT("Detail")) +
			  TEXT("return heightNormal;");
	E->OutputType = CMOT_Float3;
	E->Inputs.Reset();
	const TPair<const TCHAR*, UMaterialExpression*> Wires[] = {
		{TEXT("HeightTex"), Height}, {TEXT("UV"), Uvs}, {TEXT("Texel"), Texel}, {TEXT("Depth"), Depth}, {TEXT("Size"), Size}, {TEXT("Detail"), Detail}};
	for (const TPair<const TCHAR*, UMaterialExpression*>& W : Wires)
	{
		E->Inputs.AddDefaulted_GetRef().InputName = W.Key;
	}
	for (const TPair<const TCHAR*, UMaterialExpression*>& W : Wires)
	{
		UMaterialEditingLibrary::ConnectMaterialExpressions(W.Value, TEXT(""), E, W.Key);
	}
	return E;
}

void BuildCore(UMaterialFunction* Function)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkMaterialMaster::BuildCore);

	LilaLink::FFunctionGraph G(Function, TEXT("Lila Material core: Lila's material inputs on sampled values. MF_LilaMaterial adds the parameters."));
	FCoreGraph C{G};
	UMaterialExpression* Base = C.Vector(TEXT("BaseColor"), FLinearColor(0.5f, 0.5f, 0.5f), TEXT("Used without a base color map."));
	UMaterialExpression* BaseMap = C.Sample(TEXT("BaseColorMap"), TEXT("The base color sample. Its alpha is opacity."));
	UMaterialExpression* UseBase = C.Switch(TEXT("UseBaseColorMap"), TEXT("The map replaces BaseColor."));
	UMaterialExpression* TintBase = C.Switch(TEXT("TintBaseColorMap"), TEXT("Multiplies the map by BaseColor instead of replacing it."));
	UMaterialExpression* Metallic = C.Scalar(TEXT("Metallic"), 0.0f, TEXT("Used without a metallic or packed map."));
	UMaterialExpression* MetallicMap = C.Sample(TEXT("MetallicMap"), TEXT("The metallic sample (red)."));
	UMaterialExpression* UseMetallic = C.Switch(TEXT("UseMetallicMap"), TEXT("The map replaces Metallic."));
	UMaterialExpression* Specular = C.Scalar(TEXT("Specular"), 0.5f, TEXT("Dielectric reflectance."));
	UMaterialExpression* Roughness = C.Scalar(TEXT("Roughness"), 0.4f, TEXT("Used without a roughness or packed map."));
	UMaterialExpression* RoughnessMap = C.Sample(TEXT("RoughnessMap"), TEXT("The roughness sample (red)."));
	UMaterialExpression* UseRoughness = C.Switch(TEXT("UseRoughnessMap"), TEXT("The map replaces Roughness."));
	UMaterialExpression* AoMap = C.Sample(TEXT("AmbientOcclusionMap"), TEXT("The occlusion sample (red)."));
	UMaterialExpression* UseAo = C.Switch(TEXT("UseAmbientOcclusionMap"), TEXT("Uses the occlusion sample."));
	UMaterialExpression* Packed = C.Sample(TEXT("ORMMap"), TEXT("The packed sample: occlusion, roughness, metallic."));
	UMaterialExpression* UsePacked = C.Switch(TEXT("UseORMMap"), TEXT("The packed map wins over the separate ones."));
	UMaterialExpression* Mro = C.Scalar(TEXT("PackedMRO"), 0.0f, TEXT("1 when the packed map is metallic, roughness, occlusion."));
	UMaterialExpression* NormalMap = C.Vector(TEXT("NormalMap"), FLinearColor(0.0f, 0.0f, 1.0f), TEXT("The tangent-space normal sample."));
	UMaterialExpression* UseNormal = C.Switch(TEXT("UseNormalMap"), TEXT("Uses the normal sample."));
	UMaterialExpression* UseHeight = C.Switch(TEXT("UseHeightNormal"), TEXT("Rebuilds normals from the height map, with the normal map as detail."));
	UMaterialExpression* Emissive = C.Vector(TEXT("EmissiveColor"), FLinearColor::Black, TEXT("Used without an emissive map."));
	UMaterialExpression* EmissiveMap = C.Sample(TEXT("EmissiveMap"), TEXT("The emissive sample."));
	UMaterialExpression* UseEmissive = C.Switch(TEXT("UseEmissiveMap"), TEXT("The map replaces EmissiveColor."));
	UMaterialExpression* Intensity = C.Scalar(TEXT("EmissiveIntensity"), 1.0f, TEXT("Scales the emissive color or map."));
	UMaterialExpression* Opacity = C.Scalar(TEXT("Opacity"), 1.0f, TEXT("Multiplies the base color map's alpha."));
	UMaterialExpression* Unlit = C.Switch(TEXT("Unlit"), TEXT("Adds the base color to emissive, for the Unlit shading model."));

	UMaterialExpression* BaseRgb = C.Mask(BaseMap, true, true, true, false);
	UMaterialExpression* BaseOut = C.Pick(UseBase, C.Pick(TintBase, C.Multiply(BaseRgb, Base), BaseRgb), Base);
	UMaterialExpression* Alpha = C.Pick(UseBase, C.Multiply(C.Mask(BaseMap, false, false, false, true), Opacity), Opacity);
	UMaterialExpression* PackedR = C.Mask(Packed, true, false, false, false);
	UMaterialExpression* PackedB = C.Mask(Packed, false, false, true, false);
	UMaterialExpression* MetallicOut = C.Pick(UsePacked, C.Lerp(PackedB, PackedR, Mro), C.Pick(UseMetallic, C.Mask(MetallicMap, true, false, false, false), Metallic));
	UMaterialExpression* RoughnessOut =
		C.Pick(UsePacked, C.Mask(Packed, false, true, false, false), C.Pick(UseRoughness, C.Mask(RoughnessMap, true, false, false, false), Roughness));
	UMaterialExpression* AoOut = C.Pick(UsePacked, C.Lerp(PackedR, PackedB, Mro), C.Pick(UseAo, C.Mask(AoMap, true, false, false, false), C.Value(1.0f)));
	UMaterialExpression* Surface = C.Pick(UseNormal, NormalMap, C.Value(FLinearColor(0.0f, 0.0f, 1.0f)));
	UMaterialExpression* NormalOut = C.Pick(UseHeight, HeightNormal(C, Surface), Surface);
	UMaterialExpression* Glow = C.Multiply(C.Pick(UseEmissive, C.Mask(EmissiveMap, true, true, true, false), Emissive), Intensity);
	UMaterialExpression* EmissiveOut = C.Pick(Unlit, C.Add(Glow, BaseOut), Glow);

	G.Output(BaseOut, TEXT("BaseColor"), TEXT("Base Color."));
	G.Output(MetallicOut, TEXT("Metallic"), TEXT("Metallic."));
	G.Output(Specular, TEXT("Specular"), TEXT("Specular."));
	G.Output(RoughnessOut, TEXT("Roughness"), TEXT("Roughness."));
	G.Output(NormalOut, TEXT("Normal"), TEXT("Tangent-space normal."));
	G.Output(AoOut, TEXT("AmbientOcclusion"), TEXT("Ambient Occlusion."));
	G.Output(EmissiveOut, TEXT("EmissiveColor"), TEXT("Emissive Color."));
	G.Output(Alpha, TEXT("Opacity"), TEXT("Opacity, or Opacity Mask on a masked material."));
	G.Finish();
}

const TCHAR* const CoreOutputs[] = {TEXT("BaseColor"), TEXT("Metallic"), TEXT("Specular"), TEXT("Roughness"),
	TEXT("Normal"), TEXT("AmbientOcclusion"), TEXT("EmissiveColor"), TEXT("Opacity")};

/** The parameters and samples, in a material's graph or a function's, wired into a call of the core. */
struct FParameters
{
	UMaterial* Material = nullptr;
	UMaterialFunction* Function = nullptr;
	int32 Row = 0;
	UMaterialExpression* Uvs = nullptr;
	UMaterialExpressionMaterialFunctionCall* Call = nullptr;

	template <class T> T* New(int32 X)
	{
		const int32 Y = (Row++) * 140;
		return Cast<T>(Material ? UMaterialEditingLibrary::CreateMaterialExpression(Material, T::StaticClass(), X, Y)
								: UMaterialEditingLibrary::CreateMaterialExpressionInFunction(Function, T::StaticClass(), X, Y));
	}

	template <class T> T* Parameter(const TCHAR* Name, const TCHAR* Group, int32 X = -900)
	{
		T* E = New<T>(X);
		E->ParameterName = Name;
		E->Group = Group;
		return E;
	}

	void Wire(UMaterialExpression* From, const TCHAR* Output, const TCHAR* Input) { UMaterialEditingLibrary::ConnectMaterialExpressions(From, Output, Call, Input); }

	void Scalar(const TCHAR* Name, float Value, const TCHAR* Group)
	{
		auto* E = Parameter<UMaterialExpressionScalarParameter>(Name, Group);
		E->DefaultValue = Value;
		Wire(E, TEXT(""), Name);
	}

	void Vector(const TCHAR* Name, const FLinearColor& Value, const TCHAR* Group)
	{
		auto* E = Parameter<UMaterialExpressionVectorParameter>(Name, Group);
		E->DefaultValue = Value;
		Wire(E, TEXT(""), Name);
	}

	void Switch(const TCHAR* Name, const TCHAR* Group) { Wire(Parameter<UMaterialExpressionStaticBoolParameter>(Name, Group), TEXT(""), Name); }

	void Map(const TCHAR* Name, const TCHAR* Default, const TCHAR* Output, const TCHAR* Group)
	{
		auto* E = Parameter<UMaterialExpressionTextureSampleParameter2D>(Name, Group);
		E->Texture = LoadObject<UTexture>(nullptr, Default);
		E->SamplerType = MaterialExpressionUtils::GetSamplerTypeForTexture(E->Texture);
		E->Coordinates.Connect(0, Uvs);
		Wire(E, Output, Name);
		Switch(*(FString(TEXT("Use")) + Name), Group);
	}

	void Build(UMaterialFunction* Core)
	{
		const TCHAR* Surface = TEXT("Surface");
		const TCHAR* Height = TEXT("Height");
		const TCHAR* Glow = TEXT("Emissive");
		auto* Uv0 = New<UMaterialExpressionTextureCoordinate>(-1500);
		auto* Uv1 = New<UMaterialExpressionTextureCoordinate>(-1500);
		Uv1->CoordinateIndex = 1;
		auto* Second = Parameter<UMaterialExpressionStaticBoolParameter>(TEXT("UseUV1"), Surface, -1500);
		auto* Pick = New<UMaterialExpressionStaticSwitch>(-1200);
		Pick->A.Connect(0, Uv1);
		Pick->B.Connect(0, Uv0);
		Pick->Value.Connect(0, Second);
		Uvs = Pick;
		Call = New<UMaterialExpressionMaterialFunctionCall>(-300);
		Call->SetMaterialFunction(Core);

		Vector(TEXT("BaseColor"), FLinearColor(0.5f, 0.5f, 0.5f), Surface);
		Map(TEXT("BaseColorMap"), White, TEXT("RGBA"), Surface);
		Switch(TEXT("TintBaseColorMap"), Surface);
		Scalar(TEXT("Metallic"), 0.0f, Surface);
		Map(TEXT("MetallicMap"), White, TEXT("RGBA"), Surface);
		Scalar(TEXT("Specular"), 0.5f, Surface);
		Scalar(TEXT("Roughness"), 0.4f, Surface);
		Map(TEXT("RoughnessMap"), White, TEXT("RGBA"), Surface);
		Map(TEXT("AmbientOcclusionMap"), White, TEXT("RGBA"), Surface);
		Map(TEXT("ORMMap"), White, TEXT("RGBA"), Surface);
		Scalar(TEXT("PackedMRO"), 0.0f, Surface);
		Map(TEXT("NormalMap"), FlatNormal, TEXT("RGB"), Surface);
		Scalar(TEXT("Opacity"), 1.0f, Surface);
		Switch(TEXT("Unlit"), Surface);
		Vector(TEXT("EmissiveColor"), FLinearColor::Black, Glow);
		Map(TEXT("EmissiveMap"), White, TEXT("RGBA"), Glow);
		Scalar(TEXT("EmissiveIntensity"), 1.0f, Glow);
		auto* HeightMap = Parameter<UMaterialExpressionTextureObjectParameter>(TEXT("HeightMap"), Height);
		HeightMap->Texture = LoadObject<UTexture>(nullptr, Black);
		HeightMap->SamplerType = SAMPLERTYPE_LinearGrayscale;
		Wire(HeightMap, TEXT(""), TEXT("HeightMap"));
		Wire(Uvs, TEXT(""), TEXT("UVs"));
		Switch(TEXT("UseHeightNormal"), Height);
		Scalar(TEXT("HeightDepth"), 5.0f, Height);
		Scalar(TEXT("HeightUVWidth"), 100.0f, Height);
		Scalar(TEXT("HeightUVHeight"), 100.0f, Height);
	}
};

/** A function call whose function was deleted. */
UMaterialExpressionMaterialFunctionCall* LostCall(TConstArrayView<TObjectPtr<UMaterialExpression>> Expressions)
{
	for (UMaterialExpression* E : Expressions)
	{
		auto* Call = Cast<UMaterialExpressionMaterialFunctionCall>(E);
		if (Call && !Call->MaterialFunction)
		{
			return Call;
		}
	}
	return nullptr;
}

int32 VersionOf(UMaterialFunction* Function)
{
	return FCString::Atoi(*Function->GetPackage()->GetMetaData().GetValue(Function, VersionKey));
}

UMaterialFunction* CoreFunction(bool bRebuild, TArray<FString>& OutCreated)
{
	bool bCreated = false;
	UMaterialFunction* Core = LilaLink::FindOrCreateMaterialFunction(LilaLink::MastersFolderPath(), TEXT("MF_LilaMaterialCore"), bCreated);
	if (Core && (bCreated || bRebuild || VersionOf(Core) < Version))
	{
		BuildCore(Core);
		Core->GetPackage()->GetMetaData().SetValue(Core, VersionKey, *FString::FromInt(Version));
		OutCreated.AddUnique(Core->GetPathName());
	}
	return Core;
}
} // namespace

UMaterialFunction* LilaLink::MaterialFunction(bool bRebuild, TArray<FString>& OutCreated)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkMaterialMaster::MaterialFunction);

	UMaterialFunction* Core = CoreFunction(bRebuild, OutCreated);
	bool bCreated = false;
	UMaterialFunction* Function = Core ? FindOrCreateMaterialFunction(MastersFolderPath(), TEXT("MF_LilaMaterial"), bCreated) : nullptr;
	if (!Function || (!bCreated && !bRebuild && VersionOf(Function) >= Version && !LostCall(Function->GetExpressions())))
	{
		return Function;
	}
	FFunctionGraph G(Function, TEXT("Lila Material: the surface Lila's materials have, with their parameters. Connect the outputs to your own "
									"material and make it the parent of Lila's instances."));
	FParameters P;
	P.Function = Function;
	P.Build(Core);
	for (int32 I = 0; I < UE_ARRAY_COUNT(CoreOutputs); ++I)
	{
		G.Output(P.Call, CoreOutputs[I], TEXT(""), I);
	}
	G.Finish();
	Function->GetPackage()->GetMetaData().SetValue(Function, VersionKey, *FString::FromInt(Version));
	OutCreated.AddUnique(Function->GetPathName());
	return Function;
}

bool LilaLink::BuildMaster(UMaterial* Material, TArray<FString>& OutCreated)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkMaterialMaster::BuildMaster);

	// The drop-in function ships with the first master, so users find it next to the rest.
	MaterialFunction(false, OutCreated);
	UMaterialFunction* Core = CoreFunction(false, OutCreated);
	if (!Core)
	{
		return false;
	}
	Material->Modify();
	DeleteAllExpressions(Material);
	FParameters P;
	P.Material = Material;
	P.Build(Core);
	return ConnectFunctionOutputs(P.Call,
		{{TEXT("BaseColor"), MP_BaseColor}, {TEXT("Metallic"), MP_Metallic}, {TEXT("Specular"), MP_Specular}, {TEXT("Roughness"), MP_Roughness},
			{TEXT("Normal"), MP_Normal}, {TEXT("AmbientOcclusion"), MP_AmbientOcclusion}, {TEXT("EmissiveColor"), MP_EmissiveColor},
			{TEXT("Opacity"), MP_Opacity}, {TEXT("Opacity"), MP_OpacityMask}});
}

bool LilaLink::RestoreCore(UMaterial* Material, TArray<FString>& OutCreated)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkMaterialMaster::RestoreCore);

	UMaterialExpressionMaterialFunctionCall* Call = LostCall(Material->GetExpressions());
	UMaterialFunction* Core = Call ? CoreFunction(false, OutCreated) : nullptr;
	if (!Core)
	{
		return false;
	}
	Material->Modify();
	Material->PreEditChange(nullptr);
	Call->SetMaterialFunction(Core);
	Material->PostEditChange();
	Material->MarkPackageDirty();
	return true;
}

bool LilaLink::UpgradeMaster(UMaterial* Material, TArray<FString>& OutCreated)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkMaterialMaster::UpgradeMaster);

	UMaterialFunction* Core = CoreFunction(false, OutCreated);
	UMaterialExpressionMaterialFunctionCall* Call = nullptr;
	bool bHasTint = false;
	for (UMaterialExpression* E : Material->GetExpressions())
	{
		if (auto* C = Cast<UMaterialExpressionMaterialFunctionCall>(E); C && Core && C->MaterialFunction == Core)
		{
			Call = C;
		}
		if (auto* B = Cast<UMaterialExpressionStaticBoolParameter>(E); B && B->ParameterName == TEXT("TintBaseColorMap"))
		{
			bHasTint = true;
		}
	}
	if (!Call || bHasTint)
	{
		return false;
	}
	Material->Modify();
	Material->PreEditChange(nullptr);
	Call->UpdateFromFunctionResource();
	FParameters P;
	P.Material = Material;
	P.Call = Call;
	P.Row = Material->GetExpressions().Num();
	P.Switch(TEXT("TintBaseColorMap"), TEXT("Surface"));
	Material->PostEditChange();
	Material->MarkPackageDirty();
	return true;
}
