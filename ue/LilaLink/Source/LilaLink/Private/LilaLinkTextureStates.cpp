#include "LilaLinkTextureStates.h"

#include "LilaLinkLog.h"
#include "LilaLinkMaterialFunction.h"
#include "LilaLinkMethods.h"

#include "Animation/Skeleton.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/Texture.h"
#include "MaterialEditingLibrary.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpressionComponentMask.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionTextureCoordinate.h"
#include "Materials/MaterialExpressionTextureSample.h"
#include "Materials/MaterialFunction.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"

namespace
{
TSharedPtr<FJsonValue> Str(const FString& S) { return MakeShared<FJsonValueString>(S); }

struct FState
{
	FString Name;
	FVector4f Uv;
	FVector4f Atlas;
};

struct FMap
{
	FString Map;
	UTexture* Base = nullptr;
	UTexture* Atlas = nullptr;
	FString Compression;
	bool bSRGB = false;
};

FVector4f Rect(const TSharedPtr<FJsonObject>& O, const TCHAR* Field)
{
	const TArray<TSharedPtr<FJsonValue>>* A = nullptr;
	if (!O->TryGetArrayField(Field, A) || A->Num() != 4)
	{
		return FVector4f(0.f);
	}
	return FVector4f(float((*A)[0]->AsNumber()), float((*A)[1]->AsNumber()), float((*A)[2]->AsNumber()), float((*A)[3]->AsNumber()));
}

EMaterialSamplerType SamplerFor(const FMap& M)
{
	if (M.Compression == TEXT("normalmap"))
	{
		return SAMPLERTYPE_Normal;
	}
	if (M.Compression == TEXT("masks"))
	{
		return SAMPLERTYPE_Masks;
	}
	if (M.Compression == TEXT("grayscale"))
	{
		return M.bSRGB ? SAMPLERTYPE_Grayscale : SAMPLERTYPE_LinearGrayscale;
	}
	return M.bSRGB ? SAMPLERTYPE_Color : SAMPLERTYPE_LinearColor;
}

/** "baseColor" -> "BaseColor": the function's pin names. */
FString Pin(const FString& Map)
{
	FString P = Map;
	if (!P.IsEmpty())
	{
		P[0] = FChar::ToUpper(P[0]);
	}
	return P;
}

/**
 * The blend for one map: base + sum(w * (atlas - base)) over the states whose rect holds the UV, each sampled only inside
 * its rect. Normals renormalise; a normal or grayscale atlas is decoded as the matching sampler would.
 */
FString BlendCode(const FMap& M, const TArray<FState>& States)
{
	const bool bNormal = M.Compression == TEXT("normalmap");
	const bool bGray = M.Compression == TEXT("grayscale");
	FString Code = TEXT("float3 r = Base;\nfloat2 dx = ddx(UV);\nfloat2 dy = ddy(UV);\n");
	for (int32 i = 0; i < States.Num(); ++i)
	{
		const FState& S = States[i];
		const FVector2f Scale((S.Atlas.Z - S.Atlas.X) / FMath::Max(S.Uv.Z - S.Uv.X, 1e-6f), (S.Atlas.W - S.Atlas.Y) / FMath::Max(S.Uv.W - S.Uv.Y, 1e-6f));
		Code += FString::Printf(TEXT("if (W%d > 0.0 && UV.x >= %.7f && UV.y >= %.7f && UV.x < %.7f && UV.y < %.7f)\n{\n"), i, S.Uv.X, S.Uv.Y, S.Uv.Z, S.Uv.W);
		Code += FString::Printf(TEXT("    float2 s = float2(%.7f, %.7f);\n    float2 a = float2(%.7f, %.7f) + (UV - float2(%.7f, %.7f)) * s;\n"), Scale.X, Scale.Y,
			S.Atlas.X, S.Atlas.Y, S.Uv.X, S.Uv.Y);
		Code += TEXT("    float4 t = Texture2DSampleGrad(Atlas, AtlasSampler, a, dx * s, dy * s);\n");
		if (bNormal)
		{
			Code += TEXT("    t.xy = t.xy * 2.0 - 1.0;\n    t.z = sqrt(saturate(1.0 - dot(t.xy, t.xy)));\n");
		}
		else if (bGray)
		{
			Code += TEXT("    t.rgb = t.rrr;\n");
		}
		Code += FString::Printf(TEXT("    r += W%d * (t.rgb - Base);\n}\n"), i);
	}
	Code += bNormal ? TEXT("return normalize(r);\n") : TEXT("return r;\n");
	return Code;
}

/**
 * MF_<Set>_States: per map, an input for your own value of it (the set's base texture sampled when left empty) and an
 * output with the states blended on, each state's weight a parameter named after the state.
 */
void BuildFunction(UMaterialFunction* Function, const FString& Set, const TArray<FMap>& Maps, const TArray<FState>& States)
{
	LilaLink::FFunctionGraph G(Function,
		*FString::Printf(TEXT("Lila texture states of %s: blends each state's region of the states atlas onto your maps by its weight "
							  "parameter. Morph curves of the same names drive the weights when the skeleton marks them as material curves."),
			*Set));
	auto* UV0 = G.New<UMaterialExpressionTextureCoordinate>(-1600);
	UMaterialExpression* Uvs = G.Input(TEXT("UVs"), FunctionInput_Vector2, UV0, TEXT("The set's UVs; UV channel 0 when unconnected."));
	TArray<UMaterialExpression*> Weights;
	for (const FState& S : States)
	{
		Weights.Add(G.ScalarInput(*S.Name, 0.0f, TEXT("Texture States"), TEXT("How much of the state shows, 0 to 1. A morph curve of this name drives it.")));
	}
	for (const FMap& M : Maps)
	{
		const EMaterialSamplerType Sampler = SamplerFor(M);
		UMaterialExpression* BaseTex = G.TextureInput(*Pin(M.Map), M.Base, Sampler, TEXT("Texture States"), TEXT("The set's own map."));
		auto* Sample = G.New<UMaterialExpressionTextureSample>(-900);
		Sample->SamplerType = Sampler;
		Sample->TextureObject.Connect(0, BaseTex);
		Sample->Coordinates.Connect(0, Uvs);
		auto* Rgb = G.New<UMaterialExpressionComponentMask>(-750);
		Rgb->R = Rgb->G = Rgb->B = true;
		Rgb->Input.Connect(0, Sample);
		UMaterialExpression* Base = G.Input(*(Pin(M.Map) + TEXT("In")), FunctionInput_Vector3, Rgb,
			TEXT("Your value of this map, before the states. The set's own map when unconnected."));
		UMaterialExpression* Atlas = G.TextureInput(*(Pin(M.Map) + TEXT("States")), M.Atlas, Sampler, TEXT("Texture States"), TEXT("The states atlas."));

		auto* Custom = G.New<UMaterialExpressionCustom>(-300);
		Custom->Description = FString::Printf(TEXT("Lila texture states: %s"), *M.Map);
		Custom->Code = BlendCode(M, States);
		Custom->OutputType = CMOT_Float3;
		Custom->Inputs.Reset();
		TArray<TPair<FString, UMaterialExpression*>> Wires = {{TEXT("Base"), Base}, {TEXT("UV"), Uvs}, {TEXT("Atlas"), Atlas}};
		for (int32 i = 0; i < Weights.Num(); ++i)
		{
			Wires.Add({FString::Printf(TEXT("W%d"), i), Weights[i]});
		}
		for (const TPair<FString, UMaterialExpression*>& W : Wires)
		{
			Custom->Inputs.AddDefaulted_GetRef().InputName = FName(W.Key);
		}
		for (const TPair<FString, UMaterialExpression*>& W : Wires)
		{
			UMaterialEditingLibrary::ConnectMaterialExpressions(W.Value, TEXT(""), Custom, W.Key);
		}
		G.Output(Custom, *Pin(M.Map), TEXT("The map with the states blended on."));
	}
	G.Finish();
}

/** A component of a function output wired to a material property. */
void WireComponent(UMaterial* Material, UMaterialExpressionMaterialFunctionCall* Call, const FString& Output, int32 Component, EMaterialProperty Property)
{
	auto* Mask = Cast<UMaterialExpressionComponentMask>(
		UMaterialEditingLibrary::CreateMaterialExpression(Material, UMaterialExpressionComponentMask::StaticClass(), -150, 200 * Component));
	Mask->R = Component == 0;
	Mask->G = Component == 1;
	Mask->B = Component == 2;
	Mask->A = false;
	UMaterialEditingLibrary::ConnectMaterialExpressions(Call, Output, Mask, TEXT(""));
	UMaterialEditingLibrary::ConnectMaterialProperty(Mask, TEXT(""), Property);
}

/** M_<Set>_States: the function's outputs on a plain lit surface, packed maps split into their properties. */
void BuildMaterial(UMaterial* Material, UMaterialFunction* Function, const TArray<FMap>& Maps, TArray<FString>& OutWarnings)
{
	UMaterialExpressionMaterialFunctionCall* Call = LilaLink::ResetToFunctionCall(Material, Function);
	for (const FMap& M : Maps)
	{
		const FString Out = Pin(M.Map);
		if (M.Map == TEXT("baseColor"))
		{
			UMaterialEditingLibrary::ConnectMaterialProperty(Call, Out, MP_BaseColor);
		}
		else if (M.Map == TEXT("normal"))
		{
			UMaterialEditingLibrary::ConnectMaterialProperty(Call, Out, MP_Normal);
		}
		else if (M.Map == TEXT("emissive"))
		{
			UMaterialEditingLibrary::ConnectMaterialProperty(Call, Out, MP_EmissiveColor);
		}
		else if (M.Map == TEXT("orm"))
		{
			WireComponent(Material, Call, Out, 0, MP_AmbientOcclusion);
			WireComponent(Material, Call, Out, 1, MP_Roughness);
			WireComponent(Material, Call, Out, 2, MP_Metallic);
		}
		else if (M.Map == TEXT("mro"))
		{
			WireComponent(Material, Call, Out, 0, MP_Metallic);
			WireComponent(Material, Call, Out, 1, MP_Roughness);
			WireComponent(Material, Call, Out, 2, MP_AmbientOcclusion);
		}
		else if (M.Map == TEXT("roughness"))
		{
			WireComponent(Material, Call, Out, 0, MP_Roughness);
		}
		else if (M.Map == TEXT("metallic"))
		{
			WireComponent(Material, Call, Out, 0, MP_Metallic);
		}
		else if (M.Map == TEXT("ao"))
		{
			WireComponent(Material, Call, Out, 0, MP_AmbientOcclusion);
		}
		else
		{
			OutWarnings.Add(FString::Printf(TEXT("%s: the %s output isn't wired. Connect it from the function yourself."), *Material->GetName(), *M.Map));
		}
	}
	Material->SetMaterialUsage(MATUSAGE_SkeletalMesh);
	Material->PostEditChange();
	Material->MarkPackageDirty();
}

/**
 * textureStates {set, folder, states: [{name, uv, atlas}], maps: [{map, base, atlas, compression, srgb}], material?,
 * skeletalMeshes?: [paths]}: builds MF_<set>_States (and M_<set>_States with material) in folder, and marks the states'
 * curves on the meshes' skeletons as material curves. Returns {function, material, curves, warnings}.
 */
TSharedPtr<FJsonValue> TextureStates(const TSharedPtr<FJsonObject>& Params, FString& OutError)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkTextureStates::TextureStates);

	const FString Set = Params->GetStringField(TEXT("set"));
	const FString Folder = Params->HasField(TEXT("folder")) ? Params->GetStringField(TEXT("folder")) : FString(TEXT("/Game/Textures"));
	TArray<FString> Warnings;
	TArray<FState> States;
	for (const TSharedPtr<FJsonValue>& V : Params->GetArrayField(TEXT("states")))
	{
		const TSharedPtr<FJsonObject> O = V->AsObject();
		States.Add({O->GetStringField(TEXT("name")), Rect(O, TEXT("uv")), Rect(O, TEXT("atlas"))});
	}
	TArray<FMap> Maps;
	for (const TSharedPtr<FJsonValue>& V : Params->GetArrayField(TEXT("maps")))
	{
		const TSharedPtr<FJsonObject> O = V->AsObject();
		FMap M;
		M.Map = O->GetStringField(TEXT("map"));
		M.Base = LoadObject<UTexture>(nullptr, *O->GetStringField(TEXT("base")));
		M.Atlas = LoadObject<UTexture>(nullptr, *O->GetStringField(TEXT("atlas")));
		O->TryGetStringField(TEXT("compression"), M.Compression);
		O->TryGetBoolField(TEXT("srgb"), M.bSRGB);
		if (!M.Base || !M.Atlas)
		{
			Warnings.Add(FString::Printf(TEXT("%s: the base or states texture isn't in the project, skipped"), *M.Map));
			continue;
		}
		Maps.Add(M);
	}
	if (States.IsEmpty() || Maps.IsEmpty())
	{
		OutError = TEXT("textureStates: no states or no maps to blend them on");
		return nullptr;
	}

	FString Error;
	const LilaLink::FMaterialPair Pair = LilaLink::FindOrCreateMaterialPair(Folder, TEXT("MF_") + Set + TEXT("_States"), TEXT("M_") + Set + TEXT("_States"), Error);
	if (!Pair.Function)
	{
		OutError = TEXT("textureStates: ") + Error;
		return nullptr;
	}
	BuildFunction(Pair.Function, Set, Maps, States);
	TArray<FString> Changed{Pair.Function->GetPathName()};
	TSharedRef<FJsonObject> Out = MakeShared<FJsonObject>();
	Out->SetStringField(TEXT("function"), Pair.Function->GetPathName());
	bool bMaterial = true;
	Params->TryGetBoolField(TEXT("material"), bMaterial);
	if (bMaterial && Pair.Material)
	{
		BuildMaterial(Pair.Material, Pair.Function, Maps, Warnings);
		UMaterialEditingLibrary::RecompileMaterial(Pair.Material);
		Changed.Add(Pair.Material->GetPathName());
		Out->SetStringField(TEXT("material"), Pair.Material->GetPathName());
	}

	TArray<TSharedPtr<FJsonValue>> Curves;
	const TArray<TSharedPtr<FJsonValue>>* Meshes = nullptr;
	if (Params->TryGetArrayField(TEXT("skeletalMeshes"), Meshes))
	{
		TSet<USkeleton*> Done;
		for (const TSharedPtr<FJsonValue>& V : *Meshes)
		{
			USkeletalMesh* Mesh = LoadObject<USkeletalMesh>(nullptr, *V->AsString());
			USkeleton* Skeleton = Mesh ? Mesh->GetSkeleton() : nullptr;
			if (!Skeleton)
			{
				Warnings.Add(FString::Printf(TEXT("%s: no skeletal mesh with a skeleton there"), *V->AsString()));
				continue;
			}
			if (Done.Contains(Skeleton))
			{
				continue;
			}
			Done.Add(Skeleton);
			// Material curves set the parameter of the same name on the mesh's materials every frame.
			for (const FState& S : States)
			{
				Skeleton->AccumulateCurveMetaData(FName(*S.Name), true, false);
				Curves.Add(Str(S.Name));
			}
			Skeleton->MarkPackageDirty();
			Changed.Add(Skeleton->GetPathName());
		}
	}
	TArray<FString> SaveErrors;
	LilaLink::SaveAssetPaths(Changed, SaveErrors);
	Warnings.Append(SaveErrors);
	TArray<TSharedPtr<FJsonValue>> W;
	for (const FString& S : Warnings)
	{
		W.Add(Str(S));
		UE_LOG(LogLilaLink, Warning, TEXT("textureStates: %s"), *S);
	}
	Out->SetArrayField(TEXT("curves"), Curves);
	Out->SetArrayField(TEXT("warnings"), W);
	return MakeShared<FJsonValueObject>(Out);
}
} // namespace

void LilaLink::AddTextureStatesMethods(TMap<FString, FLilaLinkMethod>& Methods)
{
	Methods.Add(TEXT("textureStates"), LilaLink::Sync(&TextureStates));
}
