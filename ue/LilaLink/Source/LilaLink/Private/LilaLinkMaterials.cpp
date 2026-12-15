#include "LilaLinkMaterials.h"

#include "LilaLinkLog.h"
#include "LilaLinkMaterialFunction.h"
#include "LilaLinkMaterialMaster.h"
#include "LilaLinkMaterialState.h"
#include "LilaLinkOutline.h"

#include "AssetImportTask.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "AssetToolsModule.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "Engine/Texture.h"
#include "Engine/Texture2D.h"
#include "Factories/MaterialFactoryNew.h"
#include "Factories/MaterialInstanceConstantFactoryNew.h"
#include "Factories/TextureFactory.h"
#include "IAssetTools.h"
#include "MaterialEditingLibrary.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpressionCameraVectorWS.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionLinearInterpolate.h"
#include "Materials/MaterialExpressionLocalPosition.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionSkyAtmosphereLightDirection.h"
#include "Materials/MaterialExpressionTextureSampleParameter2D.h"
#include "Materials/MaterialExpressionTime.h"
#include "Materials/MaterialExpressionTransform.h"
#include "Materials/MaterialExpressionVectorParameter.h"
#include "Materials/MaterialExpressionVertexNormalWS.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialInterface.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "ObjectTools.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "UObject/StrongObjectPtr.h"

namespace
{
using LilaLink::FMaterialRequest;
using LilaLink::FSlotResult;

enum class ETextureUse : uint8
{
	Color,
	Linear,
	Normal,
	/** Single channel, kept at 16 bits: heights. */
	Height,
};

double Number(const TSharedPtr<FJsonObject>& In, const TCHAR* Field, double Default)
{
	double V = Default;
	return In.IsValid() && In->TryGetNumberField(Field, V) ? V : Default;
}

FLinearColor Color(const TSharedPtr<FJsonObject>& In, const TCHAR* Field, const FLinearColor& Default)
{
	const TArray<TSharedPtr<FJsonValue>>* Values = nullptr;
	if (!In.IsValid() || !In->TryGetArrayField(Field, Values) || Values->Num() < 3)
	{
		return Default;
	}
	return FLinearColor(float((*Values)[0]->AsNumber()), float((*Values)[1]->AsNumber()), float((*Values)[2]->AsNumber()));
}

FString String(const TSharedPtr<FJsonObject>& In, const TCHAR* Field)
{
	FString S;
	return In.IsValid() && In->TryGetStringField(Field, S) ? S : FString();
}

FString AssetNameFor(FName Slot)
{
	return ObjectTools::SanitizeObjectName(Slot.ToString());
}

UMaterialInterface* MaterialAt(const FString& Folder, const FString& Name)
{
	FAssetData Data = IAssetRegistry::GetChecked().GetAssetByObjectPath(FSoftObjectPath(Folder / Name + TEXT(".") + Name));
	return Data.IsValid() && Data.IsInstanceOf(UMaterialInterface::StaticClass()) ? Cast<UMaterialInterface>(Data.GetAsset()) : nullptr;
}

/** Every material and material instance under /Game, by asset name; gathered once per import. */
struct FProjectMaterials
{
	bool bGathered = false;
	TMultiMap<FName, FAssetData> ByName;

	TArray<FAssetData> Find(FName Name)
	{
		Gather();
		TArray<FAssetData> Out;
		ByName.MultiFind(Name, Out);
		return Out;
	}

	TArray<FAssetData> All()
	{
		Gather();
		TArray<FAssetData> Out;
		ByName.GenerateValueArray(Out);
		return Out;
	}

	void Gather()
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkMaterials::Gather);

		if (!bGathered)
		{
			bGathered = true;
			FARFilter Filter;
			Filter.PackagePaths.Add(TEXT("/Game"));
			Filter.bRecursivePaths = true;
			Filter.ClassPaths.Add(UMaterialInterface::StaticClass()->GetClassPathName());
			Filter.bRecursiveClasses = true;
			TArray<FAssetData> Assets;
			IAssetRegistry::GetChecked().GetAssets(Filter, Assets);
			for (const FAssetData& A : Assets)
			{
				ByName.Add(A.AssetName, A);
			}
		}
	}
};

UTexture* ImportTexture(const FString& File, const FString& Folder, ETextureUse Use, bool bFlipGreen, TArray<FString>& OutCreated,
	TArray<FString>& OutWarnings)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkMaterials::ImportTexture);

	const FString Name = ObjectTools::SanitizeObjectName(FPaths::GetBaseFilename(File));
	FAssetData Existing = IAssetRegistry::GetChecked().GetAssetByObjectPath(FSoftObjectPath(Folder / Name + TEXT(".") + Name));
	if (Existing.IsValid())
	{
		if (UTexture* Texture = Cast<UTexture>(Existing.GetAsset()))
		{
			// One texture asset per file, so the latest send decides its green convention and sRGB.
			if (Use == ETextureUse::Normal && Texture->bFlipGreenChannel != bFlipGreen)
			{
				Texture->Modify();
				Texture->bFlipGreenChannel = bFlipGreen;
				Texture->PostEditChange();
			}
			if ((Use == ETextureUse::Color || Use == ETextureUse::Linear) && Texture->SRGB != (Use == ETextureUse::Color))
			{
				Texture->Modify();
				Texture->SRGB = Use == ETextureUse::Color;
				Texture->PostEditChange();
			}
			return Texture;
		}
	}
	if (!FPaths::FileExists(File))
	{
		OutWarnings.Add(FString::Printf(TEXT("Texture %s not found, so the material is made without it"), *File));
		return nullptr;
	}

	TStrongObjectPtr<UAssetImportTask> Task(NewObject<UAssetImportTask>(GetTransientPackage()));
	Task->Filename = File;
	Task->DestinationPath = Folder;
	Task->DestinationName = Name;
	Task->bReplaceExisting = false;
	Task->bAutomated = true;
	Task->bSave = false;
	// An explicit factory imports synchronously, without going through Interchange.
	Task->Factory = NewObject<UTextureFactory>(GetTransientPackage());
	FAssetToolsModule::GetModule().Get().ImportAssetTasks({Task.Get()});

	UTexture* Texture = nullptr;
	for (UObject* Object : Task->GetObjects())
	{
		Texture = Texture ? Texture : Cast<UTexture>(Object);
	}
	if (!Texture)
	{
		OutWarnings.Add(FString::Printf(TEXT("Could not import texture %s"), *File));
		return nullptr;
	}
	Texture->Modify();
	Texture->SRGB = Use == ETextureUse::Color;
	Texture->CompressionSettings = Use == ETextureUse::Normal ? TC_Normalmap : Use == ETextureUse::Height ? TC_Grayscale : TC_Default;
	LilaLink::KeepGrayscale16(Texture);
	Texture->bFlipGreenChannel = bFlipGreen;
	Texture->PostEditChange();
	LilaLink::WarnIfCapped(Texture, OutWarnings);
	OutCreated.AddUnique(Texture->GetPathName());
	return Texture;
}

/**
 * A texture's address modes and filter from Lila's sampling of the map in Field (<Field>WrapU, WrapV, Filter). Unreal
 * has no black border, so black clamps. One texture asset per file, so the latest send decides them.
 */
/** A map's use with its <map>ColorSpace from Lila applied: sRGB reads it as colour, linear as data. Normal maps stay normal. */
ETextureUse UseFor(const TSharedPtr<FJsonObject>& In, const TCHAR* Field, ETextureUse Default)
{
	const FString Space = String(In, *(FString(Field) + TEXT("ColorSpace")));
	if (Default == ETextureUse::Normal || Default == ETextureUse::Height)
	{
		return Default;
	}
	return Space == TEXT("sRGB") ? ETextureUse::Color : Space == TEXT("linear") ? ETextureUse::Linear : Default;
}

void ApplySampling(UTexture* Texture, const TSharedPtr<FJsonObject>& In, const TCHAR* Field)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkMaterials::ApplySampling);

	UTexture2D* Texture2D = Cast<UTexture2D>(Texture);
	if (!Texture2D)
	{
		return;
	}
	auto Address = [&](const TCHAR* Suffix) {
		const FString Wrap = String(In, *(FString(Field) + Suffix));
		return Wrap == TEXT("clamp") || Wrap == TEXT("black") ? TA_Clamp : Wrap == TEXT("mirror") ? TA_Mirror : TA_Wrap;
	};
	const TextureAddress X = Address(TEXT("WrapU")), Y = Address(TEXT("WrapV"));
	const TextureFilter Filter = String(In, *(FString(Field) + TEXT("Filter"))) == TEXT("nearest") ? TF_Nearest : TF_Default;
	if (Texture2D->AddressX == X && Texture2D->AddressY == Y && Texture2D->Filter == Filter)
	{
		return;
	}
	Texture2D->Modify();
	Texture2D->AddressX = X;
	Texture2D->AddressY = Y;
	Texture2D->Filter = Filter;
	Texture2D->PostEditChange();
}

/** Where the generated stylised master materials live; every Lila material of that model is an instance of one. */
const TCHAR* MastersFolder = TEXT("/Game/LilaLink/Masters");

/** Triplanar stroke sheets bending the object-space normal, RNM-blended (Lila's mesh.slang painterly normal). */
const TCHAR* PainterlyNormalCode = TEXT(R"(
float3 nb = normalize(LocalNormal);
float3 an = abs(nb);
float3 w = pow(an, 4.0);
w /= max(w.x + w.y + w.z, 1e-6);
float scale = 1.0 / max(StrokeScale, 0.01);
float2 boil = 0;
if (Boil > 0.5)
{
    float frame = floor(Time * max(BoilFps, 0.1));
    boil = frac(sin(float2(frame * 12.9898, frame * 78.233)) * 43758.5453);
}
float tilt = saturate(Strength * StrokeNormal);
float3 result = 0;
for (int i = 0; i < 3; i++)
{
    float2 uv = (i == 0 ? LocalPos.zy : (i == 1 ? LocalPos.xz : LocalPos.xy)) * scale;
    float4 a = Texture2DSample(Strokes, StrokesSampler, uv + boil);
    float4 b = Texture2DSample(Strokes, StrokesSampler, uv * Ratio + float2(0.37, 0.71) + boil * 1.7);
    float2 ta = (a.xy * 2 - 1) * tilt;
    float2 tb = (b.xy * 2 - 1) * tilt * 0.6;
    float3 n1 = float3(ta, sqrt(saturate(1 - dot(ta, ta)))) + float3(0, 0, 1);
    float3 n2 = float3(tb, sqrt(saturate(1 - dot(tb, tb)))) * float3(-1, -1, 1);
    float3 t = normalize(n1 * dot(n1, n2) / n1.z - n2);
    float3 s = i == 0 ? float3(nb.zy, an.x) : (i == 1 ? float3(nb.xz, an.y) : float3(nb.xy, an.z));
    n1 = s + float3(0, 0, 1);
    n2 = t * float3(-1, -1, 1);
    float3 r = n1 * dot(n1, n2) / n1.z - n2;
    r.z *= (i == 0 ? nb.x : (i == 1 ? nb.y : nb.z)) < 0 ? -1 : 1;
    float3 o = i == 0 ? r.zyx : (i == 1 ? r.xzy : r.xyz);
    result += o * (i == 0 ? w.x : (i == 1 ? w.y : w.z));
}
return normalize(result);
)");

/** The base colour pushed through the palette by the light and the strokes (Lila's painterlySurface). */
const TCHAR* PainterlyColorCode = TEXT(R"(
float3 nb = normalize(LocalNormal);
float3 w = pow(abs(nb), 4.0);
w /= max(w.x + w.y + w.z, 1e-6);
float scale = 1.0 / max(StrokeScale, 0.01);
float2 boil = 0;
if (Boil > 0.5)
{
    float frame = floor(Time * max(BoilFps, 0.1));
    boil = frac(sin(float2(frame * 12.9898, frame * 78.233)) * 43758.5453);
}
float shade = 0, rnd = 0.5, best = -1;
for (int i = 0; i < 3; i++)
{
    float2 uv = (i == 0 ? LocalPos.zy : (i == 1 ? LocalPos.xz : LocalPos.xy)) * scale;
    float4 a = Texture2DSample(Strokes, StrokesSampler, uv + boil);
    float4 b = Texture2DSample(Strokes, StrokesSampler, uv * Ratio + float2(0.37, 0.71) + boil * 1.7);
    float wi = i == 0 ? w.x : (i == 1 ? w.y : w.z);
    shade += lerp(a.z, b.z, 0.35) * wi;
    if (wi > best)
    {
        best = wi;
        rnd = a.w;
    }
}
float3 l = dot(LightDir, LightDir) > 1e-6 ? normalize(LightDir) : normalize(FallbackLight);
float t = dot(normalize(Normal), l) * 0.5 + 0.5;
t += (shade - 0.5) * 2 * Spread;
float band = lerp(0.5, 0.02, saturate(Contrast));
t = smoothstep(0.5 - band, 0.5 + band, t);
float3 pal = t < 0.5 ? lerp(Shadow, Base, t * 2) : (Count >= 2.5 ? lerp(Base, Light, (t - 0.5) * 1.2) : Base);
if (Count >= 3.5)
    pal = lerp(pal, Accent, smoothstep(0.82, 0.9, rnd) * 0.7);
return lerp(Base, pal, saturate(Strength) * 0.75);
)");

/**
 * Stepped light and tinted shadow, an outer band, a hard highlight, a rim and the hair highlight band along Strand
 * (Lila's toonShade). Unlit: this is the colour.
 */
const TCHAR* ToonCode = TEXT(R"(
float3 n = normalize(Normal);
float3 v = normalize(CameraVec);
float3 l = dot(LightDir, LightDir) > 1e-6 ? normalize(LightDir) : normalize(FallbackLight);
float nl = dot(n, l);
float soft = max(Softness, 1e-3);
float lit = smoothstep(Threshold - soft, Threshold + soft, nl);
float3 shade = ShadowColor;
if (OuterOffset > 0)
{
    float edge = Threshold - OuterOffset;
    shade = lerp(OuterColor, ShadowColor, smoothstep(edge - soft * 0.25, edge + soft * 0.25, nl));
}
float3 c = Base * lerp(shade, LightTint, lit);
float3 h = normalize(v + l);
float gloss = 1 - Roughness;
float hl = smoothstep(0.5, 0.55, pow(saturate(dot(n, h)), lerp(8.0, 256.0, gloss * gloss)));
c += hl * lit * gloss * Specular * 0.6 * LightTint;
float rimLine = 1 - saturate(RimWidth);
float rim = smoothstep(rimLine, rimLine + 0.06, 1 - saturate(dot(n, v)));
c += RimColor * rim * RimStrength * (0.3 + 0.7 * lit);
if (HairBand > 0)
{
    float3 t = normalize(normalize(Strand) + n * BandShift);
    float th = dot(t, h);
    float sinTH = sqrt(saturate(1 - th * th));
    float w = max(BandWidth, 1e-3) * 0.25;
    c += lerp(Base, 1, 0.6) * smoothstep(1 - w, 1 - w * 0.6, sinTH) * HairBand * lit * LightTint;
}
return c;
)");

const TCHAR* const WhiteSquarePath = TEXT("/Engine/EngineResources/WhiteSquareTexture.WhiteSquareTexture");

UMaterialExpressionCustom* StylisedCustom(LilaLink::FFunctionGraph& G, const TCHAR* Description, const TCHAR* Code,
	std::initializer_list<TPair<const TCHAR*, UMaterialExpression*>> Inputs)
{
	auto* E = G.New<UMaterialExpressionCustom>(-300);
	E->Description = Description;
	E->Code = Code;
	E->OutputType = CMOT_Float3;
	E->Inputs.Reset();
	for (const TPair<const TCHAR*, UMaterialExpression*>& In : Inputs)
	{
		E->Inputs.AddDefaulted_GetRef().InputName = In.Key;
	}
	for (const TPair<const TCHAR*, UMaterialExpression*>& In : Inputs)
	{
		UMaterialEditingLibrary::ConnectMaterialExpressions(In.Value, TEXT(""), E, In.Key);
	}
	return E;
}

/** The inputs both stylised functions share: BaseColor, Normal, LightDirection and FallbackLightDirection. */
struct FStylisedInputs
{
	UMaterialExpression* Base = nullptr;
	UMaterialExpression* Normal = nullptr;
	UMaterialExpression* Light = nullptr;
	UMaterialExpression* Fallback = nullptr;
};

FStylisedInputs StylisedInputs(LilaLink::FFunctionGraph& G)
{
	// BaseColor's default: the constant, or the map when the instance turns UseBaseColorMap on (Lila's map replaces the constant).
	auto* BaseMap = G.New<UMaterialExpressionTextureSampleParameter2D>(-1900);
	BaseMap->ParameterName = TEXT("BaseColorMap");
	BaseMap->Texture = LoadObject<UTexture>(nullptr, WhiteSquarePath);
	auto* BaseValue = G.New<UMaterialExpressionVectorParameter>(-1900);
	BaseValue->ParameterName = TEXT("BaseColor");
	BaseValue->DefaultValue = FLinearColor(0.5f, 0.5f, 0.5f);
	auto* UseMap = G.New<UMaterialExpressionScalarParameter>(-1900);
	UseMap->ParameterName = TEXT("UseBaseColorMap");
	UseMap->DefaultValue = 0.0f;
	auto* BaseLerp = G.New<UMaterialExpressionLinearInterpolate>(-1500);
	UMaterialEditingLibrary::ConnectMaterialExpressions(BaseValue, TEXT(""), BaseLerp, TEXT("A"));
	UMaterialEditingLibrary::ConnectMaterialExpressions(BaseMap, TEXT("RGB"), BaseLerp, TEXT("B"));
	UMaterialEditingLibrary::ConnectMaterialExpressions(UseMap, TEXT(""), BaseLerp, TEXT("Alpha"));

	auto* Light = G.New<UMaterialExpressionSkyAtmosphereLightDirection>(-1500);
	Light->LightIndex = 0;
	FStylisedInputs Out;
	Out.Base = G.Input(TEXT("BaseColor"), FunctionInput_Vector3, BaseLerp,
		TEXT("The surface colour. Unconnected: BaseColor, or BaseColorMap when UseBaseColorMap is 1."));
	Out.Normal = G.Input(TEXT("Normal"), FunctionInput_Vector3, G.New<UMaterialExpressionVertexNormalWS>(-1500),
		TEXT("World-space normal. Uses the vertex normal when unconnected."));
	Out.Light = G.Input(TEXT("LightDirection"), FunctionInput_Vector3, Light,
		TEXT("World-space direction to the light. Uses the sky atmosphere's sun when unconnected."));
	Out.Fallback = G.VectorInput(TEXT("FallbackLightDirection"), FLinearColor(0.3f, 0.3f, 0.9f), TEXT(""),
		TEXT("Used when LightDirection is zero, as it is with no sky atmosphere light."));
	return Out;
}

/** The mesh's V direction in world space: down the texture's V, as Unreal flips Lila's V-up UVs on import. */
UMaterialExpression* StrandDirection(LilaLink::FFunctionGraph& G)
{
	auto* Along = G.New<UMaterialExpressionConstant3Vector>(-1500);
	Along->Constant = FLinearColor(0.0f, -1.0f, 0.0f);
	auto* ToWorld = G.New<UMaterialExpressionTransform>(-1200);
	ToWorld->TransformSourceType = TRANSFORMSOURCE_Tangent;
	ToWorld->TransformType = TRANSFORM_World;
	ToWorld->Input.Connect(0, Along);
	return ToWorld;
}

/** MF_LilaToon: Lila's toon shade (ToonCode) as one colour output, for Emissive Color on an Unlit material. */
void BuildToonFunction(UMaterialFunction* Function)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkMaterials::BuildToonFunction);

	LilaLink::FFunctionGraph G(Function, TEXT("Lila Toon: stepped light, tinted shadow, an outer band, a hard highlight and a rim."));
	const FStylisedInputs In = StylisedInputs(G);
	auto* Toon = StylisedCustom(G, TEXT("Lila Toon"), ToonCode,
		{{TEXT("Base"), In.Base}, {TEXT("Normal"), In.Normal}, {TEXT("CameraVec"), G.New<UMaterialExpressionCameraVectorWS>(-900)},
			{TEXT("LightDir"), In.Light}, {TEXT("FallbackLight"), In.Fallback},
			{TEXT("ShadowColor"), G.VectorInput(TEXT("ToonShadowColor"), FLinearColor(0.35f, 0.38f, 0.55f), TEXT(""), TEXT("Colour of the shadowed side."))},
			{TEXT("LightTint"), G.VectorInput(TEXT("ToonLightTint"), FLinearColor(1.0f, 0.97f, 0.92f), TEXT(""), TEXT("Colour of the lit side."))},
			{TEXT("OuterColor"), G.VectorInput(TEXT("ToonOuterColor"), FLinearColor(0.2f, 0.2f, 0.35f), TEXT(""), TEXT("Colour of the outer shadow band."))},
			{TEXT("RimColor"), G.VectorInput(TEXT("RimColor"), FLinearColor::White, TEXT(""), TEXT("Colour of the rim light."))},
			{TEXT("Threshold"), G.ScalarInput(TEXT("ToonThreshold"), 0.0f, TEXT(""), TEXT("Where light turns to shadow, as N dot L."))},
			{TEXT("Softness"), G.ScalarInput(TEXT("ToonSoftness"), 0.08f, TEXT(""), TEXT("Width of the light to shadow step."))},
			{TEXT("OuterOffset"), G.ScalarInput(TEXT("ToonOuterOffset"), 0.45f, TEXT(""), TEXT("How far past the threshold the outer band starts; 0 turns it off."))},
			{TEXT("RimWidth"), G.ScalarInput(TEXT("RimWidth"), 0.3f, TEXT(""), TEXT("Width of the rim, 0 to 1."))},
			{TEXT("RimStrength"), G.ScalarInput(TEXT("RimStrength"), 0.4f, TEXT(""), TEXT("Brightness of the rim."))},
			{TEXT("Roughness"), G.ScalarInput(TEXT("Roughness"), 0.5f, TEXT(""), TEXT("Size of the highlight: rougher is larger and dimmer."))},
			{TEXT("Specular"), G.ScalarInput(TEXT("Specular"), 0.5f, TEXT(""), TEXT("Brightness of the highlight."))},
			{TEXT("HairBand"), G.ScalarInput(TEXT("ToonHairBand"), 0.0f, TEXT(""), TEXT("Brightness of the hair highlight band (angel ring); 0 is off."))},
			{TEXT("BandWidth"), G.ScalarInput(TEXT("ToonBandWidth"), 0.15f, TEXT(""), TEXT("Width of the hair highlight band, 0 to 1."))},
			{TEXT("BandShift"), G.ScalarInput(TEXT("ToonBandShift"), 0.0f, TEXT(""), TEXT("Slides the hair highlight band along the strands."))},
			{TEXT("Strand"), G.Input(TEXT("StrandDirection"), FunctionInput_Vector3, StrandDirection(G),
				TEXT("World-space direction along the strands. Uses the UV V direction when unconnected, as Lila's lock UVs run root to tip."))}});
	G.Output(Toon, TEXT("Color"), TEXT("The shaded colour: connect to Emissive Color on an Unlit material."));
	G.Finish();
}

/**
 * MF_LilaPainterly: the base colour pushed through the palette by the light and the strokes (PainterlyColorCode), and the
 * normal bent by triplanar stroke sheets in object space (PainterlyNormalCode), handed back in world space. Strokes is the
 * StrokeMap default (a linear texture); without one the engine's white square stands in.
 */
void BuildPainterlyFunction(UMaterialFunction* Function, UTexture* Strokes)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkMaterials::BuildPainterlyFunction);

	LilaLink::FFunctionGraph G(Function, TEXT("Lila Painterly: palette shading and stroke-bent normals from a triplanar stroke sheet."));
	const FStylisedInputs In = StylisedInputs(G);
	UMaterialExpression* StrokeMap = G.TextureInput(TEXT("StrokeMap"), Strokes ? Strokes : LoadObject<UTexture>(nullptr, WhiteSquarePath),
		Strokes ? SAMPLERTYPE_LinearColor : SAMPLERTYPE_Color, TEXT(""), TEXT("The stroke sheet: tilt in RG, shade in B, a random per stroke in A."));
	UMaterialExpression* Strength = G.ScalarInput(TEXT("PainterlyStrength"), 1.0f, TEXT(""), TEXT("How much of the palette and strokes show."));
	UMaterialExpression* Scale = G.ScalarInput(TEXT("StrokeScale"), 20.0f, TEXT(""), TEXT("Stroke sheet size in object-space units."));
	UMaterialExpression* Ratio = G.ScalarInput(TEXT("StrokeLayerRatio"), 2.7f, TEXT(""), TEXT("Scale of the second stroke layer against the first."));
	UMaterialExpression* StrokeNormal = G.ScalarInput(TEXT("StrokeNormal"), 0.6f, TEXT(""), TEXT("How far the strokes tilt the normal."));
	UMaterialExpression* Boil = G.ScalarInput(TEXT("Boil"), 0.0f, TEXT(""), TEXT("1 jumps the strokes BoilFps times a second."));
	UMaterialExpression* BoilFps = G.ScalarInput(TEXT("BoilFps"), 10.0f, TEXT(""), TEXT("Stroke jumps per second when Boil is 1."));

	auto* LocalPos = G.New<UMaterialExpressionLocalPosition>(-900);
	auto* ToLocal = G.New<UMaterialExpressionTransform>(-600);
	ToLocal->TransformSourceType = TRANSFORMSOURCE_World;
	ToLocal->TransformType = TRANSFORM_Local;
	ToLocal->Input.Connect(0, In.Normal);
	auto* Time = G.New<UMaterialExpressionTime>(-900);

	auto* Bent = StylisedCustom(G, TEXT("Lila Painterly Normal"), PainterlyNormalCode,
		{{TEXT("Strokes"), StrokeMap}, {TEXT("LocalPos"), LocalPos}, {TEXT("LocalNormal"), ToLocal}, {TEXT("StrokeScale"), Scale}, {TEXT("Ratio"), Ratio},
			{TEXT("Strength"), Strength}, {TEXT("StrokeNormal"), StrokeNormal}, {TEXT("Boil"), Boil}, {TEXT("BoilFps"), BoilFps}, {TEXT("Time"), Time}});
	auto* ToWorld = G.New<UMaterialExpressionTransform>(-100);
	ToWorld->TransformSourceType = TRANSFORMSOURCE_Local;
	ToWorld->TransformType = TRANSFORM_World;
	ToWorld->Input.Connect(0, Bent);

	auto* Color = StylisedCustom(G, TEXT("Lila Painterly Palette"), PainterlyColorCode,
		{{TEXT("Base"), In.Base}, {TEXT("Normal"), In.Normal}, {TEXT("LightDir"), In.Light}, {TEXT("FallbackLight"), In.Fallback},
			{TEXT("Strokes"), StrokeMap}, {TEXT("LocalPos"), LocalPos}, {TEXT("LocalNormal"), ToLocal}, {TEXT("StrokeScale"), Scale},
			{TEXT("Ratio"), Ratio}, {TEXT("Boil"), Boil}, {TEXT("BoilFps"), BoilFps}, {TEXT("Time"), Time},
			{TEXT("Shadow"), G.VectorInput(TEXT("PaletteShadow"), FLinearColor(0.10f, 0.12f, 0.25f), TEXT(""), TEXT("Palette colour of the shadows."))},
			{TEXT("Light"), G.VectorInput(TEXT("PaletteLight"), FLinearColor(0.95f, 0.80f, 0.55f), TEXT(""), TEXT("Palette colour of the lights (3 or more colours)."))},
			{TEXT("Accent"), G.VectorInput(TEXT("PaletteAccent"), FLinearColor(0.60f, 0.30f, 0.35f), TEXT(""), TEXT("Accent dabbed onto some strokes (4 colours)."))},
			{TEXT("Count"), G.ScalarInput(TEXT("PaletteCount"), 3.0f, TEXT(""), TEXT("Palette colours, 2 to 4."))},
			{TEXT("Contrast"), G.ScalarInput(TEXT("PaletteContrast"), 0.5f, TEXT(""), TEXT("Sharpness of the steps between palette colours."))},
			{TEXT("Spread"), G.ScalarInput(TEXT("PaletteSpread"), 0.35f, TEXT(""), TEXT("How far the strokes push the light across the palette."))},
			{TEXT("Strength"), Strength}});
	G.Output(Color, TEXT("BaseColor"), TEXT("The painted base colour."));
	G.Output(ToWorld, TEXT("Normal"), TEXT("The stroke-bent normal, world space: connect to Normal with Tangent Space Normal off."));
	G.Finish();
}

/**
 * The master material of a stylised model on its function, in the masters folder: M_LilaToon is Unlit with MF_LilaToon's
 * colour as emissive, M_LilaPainterly takes MF_LilaPainterly's base colour and world-space normal and adds Metallic,
 * Roughness and Specular parameters. Both are built when either is missing or bRebuild is set. Strokes is the Painterly
 * stroke sheet's default.
 */
UMaterial* StylisedMaster(bool bToon, UTexture* Strokes, bool bRebuild, TArray<FString>& OutCreated, TArray<FString>& OutWarnings)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkMaterials::StylisedMaster);

	FString Error;
	const LilaLink::FMaterialPair Pair = bToon ? LilaLink::FindOrCreateMaterialPair(MastersFolder, TEXT("MF_LilaToon"), TEXT("M_LilaToon"), Error)
											   : LilaLink::FindOrCreateMaterialPair(MastersFolder, TEXT("MF_LilaPainterly"), TEXT("M_LilaPainterly"), Error);
	if (!Pair.Material)
	{
		OutWarnings.Add(Error);
		return nullptr;
	}
	if (!Pair.bCreated && !bRebuild)
	{
		return Pair.Material;
	}
	UMaterial* Material = Pair.Material;
	OutCreated.AddUnique(Pair.Function->GetPathName());
	OutCreated.AddUnique(Material->GetPathName());
	bool bWired = false;
	if (bToon)
	{
		BuildToonFunction(Pair.Function);
		// Toon meshes often carry an inverted hull outline; its material comes with the toon master.
		LilaLink::OutlineMaterial(bRebuild, OutCreated, OutWarnings);
		UMaterialExpressionMaterialFunctionCall* Call = LilaLink::ResetToFunctionCall(Material, Pair.Function);
		Material->SetShadingModel(MSM_Unlit);
		bWired = LilaLink::ConnectFunctionOutputs(Call, {{TEXT("Color"), MP_EmissiveColor}});
	}
	else
	{
		BuildPainterlyFunction(Pair.Function, Strokes);
		UMaterialExpressionMaterialFunctionCall* Call = LilaLink::ResetToFunctionCall(Material, Pair.Function);
		Material->bTangentSpaceNormal = false;
		bWired = LilaLink::ConnectFunctionOutputs(Call, {{TEXT("BaseColor"), MP_BaseColor}, {TEXT("Normal"), MP_Normal}});
		int32 Row = 0;
		auto Scalar = [&](const TCHAR* Param, float Value, EMaterialProperty Property) {
			auto* E = Cast<UMaterialExpressionScalarParameter>(
				UMaterialEditingLibrary::CreateMaterialExpression(Material, UMaterialExpressionScalarParameter::StaticClass(), -400, 200 + (Row++) * 120));
			E->ParameterName = Param;
			E->DefaultValue = Value;
			UMaterialEditingLibrary::ConnectMaterialProperty(E, TEXT(""), Property);
		};
		Scalar(TEXT("Metallic"), 0.0f, MP_Metallic);
		Scalar(TEXT("Roughness"), 0.5f, MP_Roughness);
		Scalar(TEXT("Specular"), 0.5f, MP_Specular);
	}
	if (!bWired)
	{
		OutWarnings.Add(FString::Printf(TEXT("Could not wire the outputs of %s into %s"), *Pair.Function->GetName(), *Material->GetName()));
	}
	Material->PostEditChange();
	Material->MarkPackageDirty();
	return Material;
}

/** The Painterly stroke sheet a material names, imported next to the masters; null for Toon or without one. */
UTexture* StylisedStrokes(bool bToon, const TSharedPtr<FJsonObject>& In, TArray<FString>& OutCreated, TArray<FString>& OutWarnings)
{
	const FString StrokeFile = String(In, TEXT("strokeMap"));
	return bToon || StrokeFile.IsEmpty() ? nullptr : ImportTexture(StrokeFile, MastersFolder, ETextureUse::Linear, false, OutCreated, OutWarnings);
}

struct FSlotView
{
	FName Name;
	TObjectPtr<UMaterialInterface>* Material = nullptr;
};

TArray<FSlotView> SlotsOf(UObject* Asset)
{
	TArray<FSlotView> Out;
	if (UStaticMesh* Mesh = Cast<UStaticMesh>(Asset))
	{
		for (FStaticMaterial& M : Mesh->GetStaticMaterials())
		{
			Out.Add({M.MaterialSlotName, &M.MaterialInterface});
		}
	}
	else if (USkeletalMesh* Skel = Cast<USkeletalMesh>(Asset))
	{
		for (FSkeletalMaterial& M : Skel->GetMaterials())
		{
			Out.Add({M.MaterialSlotName, &M.MaterialInterface});
		}
	}
	return Out;
}

/** One of Lila's inputs and the parameter (or property) of a generated material it sets. */
struct FInputKey
{
	const TCHAR* Field;
	const TCHAR* Key;
	double Default = 0.0;
	FLinearColor ColorDefault = FLinearColor::Black;
};

const FInputKey LitInputs[] = {
	{TEXT("baseColor"), TEXT("v:BaseColor"), 0.0, FLinearColor(0.5f, 0.5f, 0.5f)},
	{TEXT("metallic"), TEXT("s:Metallic"), 0.0},
	{TEXT("specular"), TEXT("s:Specular"), 0.5},
	{TEXT("roughness"), TEXT("s:Roughness"), 0.55},
	{TEXT("opacity"), TEXT("s:Opacity"), 1.0},
	{TEXT("emissiveColor"), TEXT("v:EmissiveColor")},
	{TEXT("emissiveIntensity"), TEXT("s:EmissiveIntensity"), 1.0},
	{TEXT("heightDepth"), TEXT("s:HeightDepth"), 5.0},
	{TEXT("heightUvWidth"), TEXT("s:HeightUVWidth"), 100.0},
	{TEXT("heightUvHeight"), TEXT("s:HeightUVHeight"), 100.0},
};

const FInputKey ToonInputs[] = {
	{TEXT("baseColor"), TEXT("v:BaseColor"), 0.0, FLinearColor(0.5f, 0.5f, 0.5f)},
	{TEXT("roughness"), TEXT("s:Roughness"), 0.5},
	{TEXT("specular"), TEXT("s:Specular"), 0.5},
	{TEXT("toonShadowColor"), TEXT("v:ToonShadowColor"), 0.0, FLinearColor(0.35f, 0.38f, 0.55f)},
	{TEXT("toonLightTint"), TEXT("v:ToonLightTint"), 0.0, FLinearColor(1.0f, 0.97f, 0.92f)},
	{TEXT("toonOuterColor"), TEXT("v:ToonOuterColor"), 0.0, FLinearColor(0.2f, 0.2f, 0.35f)},
	{TEXT("rimColor"), TEXT("v:RimColor"), 0.0, FLinearColor::White},
	{TEXT("toonThreshold"), TEXT("s:ToonThreshold"), 0.0},
	{TEXT("toonSoftness"), TEXT("s:ToonSoftness"), 0.08},
	{TEXT("toonOuterOffset"), TEXT("s:ToonOuterOffset"), 0.45},
	{TEXT("rimWidth"), TEXT("s:RimWidth"), 0.3},
	{TEXT("rimStrength"), TEXT("s:RimStrength"), 0.4},
	{TEXT("toonHairBand"), TEXT("s:ToonHairBand"), 0.0},
	{TEXT("toonBandWidth"), TEXT("s:ToonBandWidth"), 0.15},
	{TEXT("toonBandShift"), TEXT("s:ToonBandShift"), 0.0},
};

const FInputKey PainterlyInputs[] = {
	{TEXT("baseColor"), TEXT("v:BaseColor"), 0.0, FLinearColor(0.5f, 0.5f, 0.5f)},
	{TEXT("roughness"), TEXT("s:Roughness"), 0.5},
	{TEXT("specular"), TEXT("s:Specular"), 0.5},
	{TEXT("metallic"), TEXT("s:Metallic"), 0.0},
	{TEXT("painterlyStrength"), TEXT("s:PainterlyStrength"), 1.0},
	{TEXT("strokeNormal"), TEXT("s:StrokeNormal"), 0.6},
	{TEXT("strokeScale"), TEXT("s:StrokeScale"), 20.0},
	{TEXT("strokeLayerRatio"), TEXT("s:StrokeLayerRatio"), 2.7},
	{TEXT("paletteCount"), TEXT("s:PaletteCount"), 3.0},
	{TEXT("paletteContrast"), TEXT("s:PaletteContrast"), 0.5},
	{TEXT("paletteSpread"), TEXT("s:PaletteSpread"), 0.35},
	{TEXT("boilFps"), TEXT("s:BoilFps"), 10.0},
	{TEXT("boil"), TEXT("s:Boil"), 0.0},
	{TEXT("paletteShadow"), TEXT("v:PaletteShadow"), 0.0, FLinearColor(0.10f, 0.12f, 0.25f)},
	{TEXT("paletteLight"), TEXT("v:PaletteLight"), 0.0, FLinearColor(0.95f, 0.80f, 0.55f)},
	{TEXT("paletteAccent"), TEXT("v:PaletteAccent"), 0.0, FLinearColor(0.60f, 0.30f, 0.35f)},
};

struct FMapKey
{
	const TCHAR* Field;
	const TCHAR* Parameter;
	ETextureUse Use;
};

const FMapKey LitMaps[] = {
	{TEXT("baseColorMap"), TEXT("BaseColorMap"), ETextureUse::Color},
	{TEXT("metallicMap"), TEXT("MetallicMap"), ETextureUse::Linear},
	{TEXT("roughnessMap"), TEXT("RoughnessMap"), ETextureUse::Linear},
	{TEXT("ambientOcclusionMap"), TEXT("AmbientOcclusionMap"), ETextureUse::Linear},
	{TEXT("ormMap"), TEXT("ORMMap"), ETextureUse::Linear},
	{TEXT("normalMap"), TEXT("NormalMap"), ETextureUse::Normal},
	{TEXT("emissiveMap"), TEXT("EmissiveMap"), ETextureUse::Color},
	{TEXT("heightMap"), TEXT("HeightMap"), ETextureUse::Height},
};

/** The graph a material is drawn by: one master for every lit and unlit model, and one each for the stylised ones. */
enum class EFamily : uint8
{
	Lit,
	Painterly,
	Toon,
};

EFamily FamilyOf(const TSharedPtr<FJsonObject>& In)
{
	const FString Model = String(In, TEXT("shadingModel"));
	return Model == TEXT("painterly") ? EFamily::Painterly : Model == TEXT("toon") ? EFamily::Toon : EFamily::Lit;
}

TConstArrayView<FInputKey> InputsOf(EFamily Family)
{
	return Family == EFamily::Painterly ? TConstArrayView<FInputKey>(PainterlyInputs)
		: Family == EFamily::Toon		? TConstArrayView<FInputKey>(ToonInputs)
										: TConstArrayView<FInputKey>(LitInputs);
}

bool Flag(const TSharedPtr<FJsonObject>& In, const TCHAR* Field)
{
	return In.IsValid() && In->HasTypedField<EJson::Boolean>(Field) && In->GetBoolField(Field);
}

FString ValueText(const TSharedPtr<FJsonObject>& In, const FInputKey& Input)
{
	if (FString(Input.Key).StartsWith(TEXT("v:")))
	{
		return LilaLink::VectorText(Color(In, Input.Field, Input.ColorDefault));
	}
	return LilaLink::ScalarText(Flag(In, Input.Field) ? 1.0 : Number(In, Input.Field, Input.Default));
}

TSharedPtr<FJsonObject> ParentOf(const TSharedPtr<FJsonObject>& In)
{
	const TSharedPtr<FJsonObject>* Parent = nullptr;
	return In.IsValid() && In->TryGetObjectField(TEXT("parent"), Parent) ? *Parent : nullptr;
}

TSharedPtr<FJsonObject> RootOf(TSharedPtr<FJsonObject> In)
{
	while (const TSharedPtr<FJsonObject> Parent = ParentOf(In))
	{
		In = Parent;
	}
	return In;
}

TSet<FString> Names(const TSharedPtr<FJsonObject>& In, const TCHAR* Field)
{
	TSet<FString> Out;
	const TArray<TSharedPtr<FJsonValue>>* Values = nullptr;
	if (In.IsValid() && In->TryGetArrayField(Field, Values))
	{
		for (const TSharedPtr<FJsonValue>& V : *Values)
		{
			Out.Add(V->AsString());
		}
	}
	return Out;
}

/** The inputs an instance doesn't take from its parent, with the maps a texture set draws on only one of the two. */
TSet<FString> OverriddenBy(const TSharedPtr<FJsonObject>& In)
{
	TSet<FString> Out = Names(In, TEXT("overrides"));
	const TSet<FString> Own = Names(In, TEXT("setMaps"));
	for (const FString& Map : Names(ParentOf(In), TEXT("setMaps")))
	{
		if (!Own.Contains(Map))
		{
			Out.Add(Map);
		}
	}
	return Out;
}

/** Whether a material's map is drawn at all: a height map only counts while normals are rebuilt from it. */
bool DrawsMap(const TSharedPtr<FJsonObject>& In, const FMapKey& Map)
{
	return Map.Use != ETextureUse::Height ? !String(In, Map.Field).IsEmpty()
										  : !String(In, Map.Field).IsEmpty() && Flag(In, TEXT("normalFromHeight"));
}

FString SwitchOf(const FMapKey& Map)
{
	return Map.Use == ETextureUse::Height ? FString(TEXT("b:UseHeightNormal")) : FString(TEXT("b:Use")) + Map.Parameter;
}

FString PlainName(const FString& Key) { return Key.Len() > 2 && Key[1] == TEXT(':') ? Key.RightChop(2) : Key; }

/**
 * Turns Lila's materials into Unreal's, for one request: finds or creates the asset of each, parents before children, and
 * sends what changed. Every path that makes a material's own asset comes through here.
 */
class FMaterialMaker
{
public:
	FMaterialMaker(const FMaterialRequest& InRequest, TArray<FString>& InCreated, TArray<FString>& InWarnings)
		: R(InRequest), Created(InCreated), Warnings(InWarnings)
	{
		for (const auto& [Slot, In] : R.Inputs)
		{
			NoteIds(In);
		}
	}

	/** The asset a Lila material has in Unreal, updated; null when there is none and none may be made. */
	UMaterialInterface* Make(const FString& LilaName, const TSharedPtr<FJsonObject>& In, FString& OutHow)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkMaterials::Make);

		if (const FMade* Done = Made.Find(LilaName))
		{
			OutHow = Done->How;
			return Done->Material;
		}
		FMade M;
		M.Material = MakeNew(LilaName, In, M.How);
		Made.Add(LilaName, M);
		OutHow = M.How;
		return M.Material;
	}

	/** What the user put on the slot in Unreal in place of the material's own asset; null when they didn't. */
	UMaterialInterface* Kept(const FString& LilaName, const FString& Id) const
	{
		const FSoftObjectPath* Previous = R.bKeep ? R.Previous.Find(FName(*LilaName)) : nullptr;
		UMaterialInterface* Now = Previous ? Cast<UMaterialInterface>(Previous->TryLoad()) : nullptr;
		if (!Now || Now == UMaterial::GetDefaultMaterial(MD_Surface))
		{
			return nullptr;
		}
		// A material named after the slot is found again by name, so only real reassignments count.
		const LilaLink::FMaterialOwner Owner = LilaLink::MaterialOwner(Now);
		const bool bThisOne = Now->GetName() == AssetNameFor(FName(*LilaName)) ? !IsAnothers(Owner, LilaName, Id) : !Id.IsEmpty() && Owner.Id == Id;
		return bThisOne ? nullptr : Now;
	}

	/** Textures another sender made, set on the material's asset by parameter. */
	UMaterialInterface* SetTextures(const TSharedPtr<FJsonObject>& In, const TMap<FName, UTexture*>& Textures)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkMaterials::SetTextures);

		FString How;
		const FString Name = String(In, TEXT("name"));
		UMaterialInterface* Asset = Make(Name, In, How);
		if (!Asset)
		{
			return nullptr;
		}
		if (!LilaLink::MaterialOwner(Asset).IsLila())
		{
			Warnings.Add(FString::Printf(TEXT("%s is %s, which Lila didn't make, so its textures were not set"), *Name, *Asset->GetPathName()));
			return Asset;
		}
		const EFamily Family = FamilyOf(RootOf(In));
		LilaLink::FMaterialValues Wanted;
		for (const auto& [Param, Texture] : Textures)
		{
			const bool bMro = Param == TEXT("MROMap");
			const FString Key = bMro ? FString(TEXT("ORMMap")) : Param.ToString();
			// The stylised masters only sample a base color map.
			if (Family != EFamily::Lit && Key != TEXT("BaseColorMap"))
			{
				continue;
			}
			Wanted.Add(TEXT("t:") + Key, Texture->GetPathName());
			if (Family != EFamily::Lit)
			{
				Wanted.Add(TEXT("s:Use") + Key, TEXT("1"));
				continue;
			}
			if (Key == TEXT("ORMMap"))
			{
				Wanted.Add(TEXT("s:PackedMRO"), bMro ? TEXT("1") : TEXT("0"));
			}
			if (Key != TEXT("HeightMap"))
			{
				Wanted.Add(TEXT("x:") + Key, TEXT("1"));
				Wanted.Add(TEXT("b:Use") + Key, TEXT("1"));
			}
			else if (Flag(In, TEXT("normalFromHeight")))
			{
				Wanted.Add(TEXT("b:UseHeightNormal"), TEXT("1"));
			}
		}
		DropInheritedSwitches(Asset, Wanted, true);
		Finish(Name, Asset, LilaLink::Reconcile(Asset, Wanted, false, true, [](const FString&) { return false; }));
		return Asset;
	}

private:
	struct FMade
	{
		UMaterialInterface* Material = nullptr;
		FString How;
	};

	const FMaterialRequest& R;
	TArray<FString>& Created;
	TArray<FString>& Warnings;
	FProjectMaterials Project;
	TMap<FString, FMade> Made;
	/** Lila material name per id, over the whole request. */
	TMap<FString, FString> NameOfId;
	/** Texture asset to the material that decided its settings, and the settings. */
	TMap<FString, TPair<FString, FString>> TextureSettings;

	void NoteIds(const TSharedPtr<FJsonObject>& In)
	{
		for (TSharedPtr<FJsonObject> At = In; At.IsValid(); At = ParentOf(At))
		{
			if (const FString Id = String(At, TEXT("id")); !Id.IsEmpty())
			{
				NameOfId.Add(Id, String(At, TEXT("name")));
			}
		}
	}

	/** Whether an asset Lila made belongs to another Lila material, one that was renamed away from this name. */
	bool IsAnothers(const LilaLink::FMaterialOwner& Owner, const FString& LilaName, const FString& Id) const
	{
		if (!Owner.IsLila() || Id.IsEmpty() || Owner.Id.IsEmpty() || Owner.Id == Id)
		{
			return false;
		}
		const FString* Now = NameOfId.Find(Owner.Id);
		return Owner.Name != LilaName || (Now && *Now != LilaName);
	}

	UMaterialInterface* MakeNew(const FString& LilaName, const TSharedPtr<FJsonObject>& In, FString& OutHow)
	{
		const FString Name = AssetNameFor(FName(*LilaName));
		const FString Id = String(In, TEXT("id"));
		if (UMaterialInterface* Reassigned = Kept(LilaName, Id))
		{
			OutHow = TEXT("kept");
			return Reassigned;
		}
		if (UMaterialInterface* Master = MaterialAt(MastersFolder, TEXT("M_") + Name))
		{
			// Slots Lila names after one of its own materials (LilaSkirtBlend, LilaSeamStrip) take that master once it is built.
			OutHow = TEXT("master");
			return Master;
		}
		UMaterialInterface* Found = nullptr;
		for (const FString& Folder : {R.MaterialFolder, R.AssetFolder})
		{
			UMaterialInterface* At = Folder.IsEmpty() ? nullptr : MaterialAt(Folder, Name);
			Found = Found || !At || IsAnothers(LilaLink::MaterialOwner(At), LilaName, Id) ? Found : At;
		}
		if (!Found)
		{
			TArray<FAssetData> Matches = Project.Find(FName(*Name));
			Matches.RemoveAll([&](const FAssetData& A) { return IsAnothers(OwnerOf(A), LilaName, Id); });
			if (Matches.Num() > 1)
			{
				TArray<FString> Paths;
				for (const FAssetData& M : Matches)
				{
					Paths.Add(M.PackageName.ToString());
				}
				Warnings.Add(FString::Printf(TEXT("Slot %s: %d materials named %s (%s). Put the one to use in %s"), *LilaName, Matches.Num(), *Name,
					*FString::Join(Paths, TEXT(", ")), *R.MaterialFolder));
				OutHow = TEXT("ambiguous");
				return nullptr;
			}
			Found = Matches.Num() == 1 ? Cast<UMaterialInterface>(Matches[0].GetAsset()) : FindById(Id);
		}
		const bool bOurs = LilaLink::MaterialOwner(Found).IsLila();
		// A slot whose material node is gone sends only its name, which is no reason to reset the asset.
		const bool bUpdates = R.bCreate && In.IsValid() && In->HasField(TEXT("baseColor"));
		if (Found && (!bOurs || !bUpdates))
		{
			if (bUpdates && !bOurs && Found->IsA<UMaterial>() && ParentOf(In))
			{
				SayPlain(LilaName, String(ParentOf(In), TEXT("name")), Found);
			}
			OutHow = TEXT("found");
			return Found;
		}
		if (!Found && !R.bCreate)
		{
			OutHow = TEXT("none");
			return nullptr;
		}
		OutHow = Found ? TEXT("found") : TEXT("created");
		return Build(LilaName, Name, In, Found);
	}

	/** Read from the registry when the asset isn't loaded; the registry is behind for one made or sent since the last save. */
	static LilaLink::FMaterialOwner OwnerOf(const FAssetData& A)
	{
		if (const auto* Loaded = Cast<UMaterialInterface>(A.FastGetAsset(false)))
		{
			return LilaLink::MaterialOwner(Loaded);
		}
		LilaLink::FMaterialOwner Owner;
		A.GetTagValue(FName(LilaLink::MaterialTag), Owner.Name);
		A.GetTagValue(FName(LilaLink::MaterialIdTag), Owner.Id);
		return Owner;
	}

	/** The asset made for a material that had another name then. */
	UMaterialInterface* FindById(const FString& Id)
	{
		if (Id.IsEmpty())
		{
			return nullptr;
		}
		for (const FAssetData& A : Project.All())
		{
			UMaterialInterface* Asset = OwnerOf(A).Id == Id ? Cast<UMaterialInterface>(A.GetAsset()) : nullptr;
			if (Asset && LilaLink::MaterialOwner(Asset).Id == Id)
			{
				return Asset;
			}
		}
		return nullptr;
	}

	/** What an instance is made on: its Lila parent's asset, a stylised master or the project's own parent material. */
	UMaterialInterface* ParentFor(const FString& LilaName, const TSharedPtr<FJsonObject>& In, EFamily Family)
	{
		if (const TSharedPtr<FJsonObject> ParentIn = ParentOf(In))
		{
			FString How;
			const FString ParentName = String(ParentIn, TEXT("name"));
			UMaterialInterface* Parent = Make(ParentName, ParentIn, How);
			if (!Parent)
			{
				Warnings.Add(FString::Printf(TEXT("%s has no parent in Unreal, since %s has no material there, so it is made as a material of its own"), *LilaName, *ParentName));
			}
			return Parent;
		}
		if (const FString Path = String(In, TEXT("unrealParent")); !Path.IsEmpty())
		{
			if (auto* Parent = Cast<UMaterialInterface>(FSoftObjectPath(Path.Contains(TEXT(".")) ? Path : Path + TEXT(".") + FPackageName::GetShortName(Path)).TryLoad()))
			{
				return Parent;
			}
			Warnings.Add(FString::Printf(TEXT("No parent material at '%s' (the materialParent preference), so %s is made on Lila's own"), *Path, *LilaName));
		}
		if (Family == EFamily::Lit)
		{
			return nullptr;
		}
		UTexture* Strokes = R.bImportTextures ? StylisedStrokes(Family == EFamily::Toon, In, Created, Warnings) : nullptr;
		return StylisedMaster(Family == EFamily::Toon, Strokes, R.bRebuildMaterial, Created, Warnings);
	}

	template <class T> T* CreateAsset(const FString& LilaName, const FString& Wanted, UFactory* Factory)
	{
		// The name is free unless another Lila material's asset has it.
		FString Name = Wanted;
		for (int32 I = 1; MaterialAt(R.MaterialFolder, Name); ++I)
		{
			Name = FString::Printf(TEXT("%s_%d"), *Wanted, I);
		}
		if (Name != Wanted)
		{
			Warnings.Add(FString::Printf(TEXT("%s is made as %s, since %s belongs to a material renamed in Lila"), *LilaName, *Name, *Wanted));
		}
		T* Asset = Cast<T>(FAssetToolsModule::GetModule().Get().CreateAsset(Name, R.MaterialFolder, T::StaticClass(), Factory));
		if (!Asset)
		{
			Warnings.Add(FString::Printf(TEXT("Could not create material %s in %s"), *Name, *R.MaterialFolder));
			return nullptr;
		}
		Created.AddUnique(Asset->GetPathName());
		return Asset;
	}

	UMaterialInterface* Build(const FString& LilaName, const FString& Name, const TSharedPtr<FJsonObject>& In, UMaterialInterface* Found)
	{
		const TSharedPtr<FJsonObject> ParentIn = ParentOf(In);
		const EFamily Family = FamilyOf(RootOf(In));
		UMaterialInterface* Parent = ParentFor(LilaName, In, Family);
		const bool bFresh = Found == nullptr;
		UMaterialInterface* Asset = Found;
		if (!Asset && Parent)
		{
			UMaterialInstanceConstantFactoryNew* Factory = NewObject<UMaterialInstanceConstantFactoryNew>(GetTransientPackage());
			Factory->InitialParent = Parent;
			Asset = CreateAsset<UMaterialInstanceConstant>(LilaName, Name, Factory);
		}
		else if (!Asset)
		{
			UMaterial* Material = CreateAsset<UMaterial>(LilaName, Name, NewObject<UMaterialFactoryNew>(GetTransientPackage()));
			if (Material && !LilaLink::BuildMaster(Material, Created))
			{
				Warnings.Add(FString::Printf(TEXT("Could not wire %s's graph"), *Material->GetName()));
			}
			Asset = Material;
		}
		if (!Asset)
		{
			return nullptr;
		}

		auto* Instance = Cast<UMaterialInstanceConstant>(Asset);
		// A parent that can't be told apart now is no reason to move an instance off the one it has.
		if (ParentIn && !Parent && Instance && !bFresh)
		{
			Parent = Instance->Parent;
		}
		const bool bOwn = !ParentIn || !Parent || !Instance;
		if (Parent && !Instance)
		{
			SayPlain(LilaName, ParentIn ? String(ParentIn, TEXT("name")) : Parent->GetName(), Asset);
		}
		if (auto* Master = Cast<UMaterial>(Asset); Master && !bFresh && LilaLink::RestoreCore(Master, Created))
		{
			Warnings.Add(FString::Printf(TEXT("%s had lost MF_LilaMaterialCore, which was deleted from the project. It was made again"), *Master->GetName()));
		}
		if (auto* Master = Cast<UMaterial>(Asset); Master && !bFresh && LilaLink::UpgradeMaster(Master, Created))
		{
			Created.AddUnique(Master->GetPathName());
		}
		LilaLink::FMaterialValues Wanted;
		if (Instance)
		{
			if (!Parent)
			{
				Parent = Instance->GetMaterial();
			}
			Wanted.Add(TEXT("parent"), Parent->GetPathName());
		}
		const FString Folder = FPackageName::GetLongPackagePath(Asset->GetPackage()->GetName());
		const TSet<FString> Overridden = OverriddenBy(In);
		auto Has = [&](const TCHAR* Field) { return bOwn || Overridden.Contains(Field); };
		AddValues(Wanted, In, Family, Has);
		AddMaps(Wanted, LilaName, In, Family, Has, Folder, Asset, Instance != nullptr);
		if (!bOwn && FamilyOf(In) != Family && Overridden.Contains(TEXT("shadingModel")))
		{
			Warnings.Add(FString::Printf(TEXT("%s overrides the shading model with %s, which an instance of %s can't have in Unreal, so it keeps its parent's"), *LilaName,
				*String(In, TEXT("shadingModel")), *String(ParentIn, TEXT("name"))));
		}

		// What an instance sets before it has the parent's parameters would be refused, so the parent is set first (see Reconcile).
		if (Instance && bFresh)
		{
			UMaterialEditingLibrary::SetMaterialInstanceParent(Instance, Parent);
		}
		if (Instance && ParentIn)
		{
			DropInheritedSwitches(Asset, Wanted, false);
		}
		const TSet<FString> SetMaps = Names(In, TEXT("setMaps"));
		TSet<FString> LeftAlone = SetMaps;
		for (const FMapKey& Map : LitMaps)
		{
			if (!R.bImportTextures)
			{
				LeftAlone.Add(Map.Field);
			}
		}
		auto Skip = [&](const FString& Key) { return SkipsMap(Key, LeftAlone) || (!R.bImportTextures && Key == TEXT("t:StrokeMap")); };
		const LilaLink::FMaterialOwner Owner{LilaName, String(In, TEXT("id"))};
		const LilaLink::FMaterialOwner Before = LilaLink::MaterialOwner(Asset);
		if (Before.Name != Owner.Name || Before.Id != Owner.Id)
		{
			LilaLink::SetMaterialOwner(Asset, Owner);
			if (!bFresh && Before.Name != Owner.Name)
			{
				Warnings.Add(FString::Printf(TEXT("%s was %s in Lila when %s was made. The asset keeps its name and path"), *LilaName, *Before.Name, *Asset->GetPathName()));
			}
		}
		LilaLink::FReconcileResult Result = LilaLink::Reconcile(Asset, Wanted, bFresh, false, Skip);
		if (!bOwn)
		{
			AddUnmapped(Result, Overridden, In, Family);
			SayWhyNot(Result, Wanted, ParentIn);
		}
		Finish(LilaName, Asset, Result);
		return Asset;
	}

	void SayPlain(const FString& LilaName, const FString& ParentName, const UMaterialInterface* Asset)
	{
		Warnings.Add(FString::Printf(TEXT("%s is a plain material in Unreal, so it doesn't follow %s there. To make it an instance, delete or rename %s and send again"),
			*LilaName, *ParentName, *Asset->GetPathName()));
	}

	void AddValues(LilaLink::FMaterialValues& Wanted, const TSharedPtr<FJsonObject>& In, EFamily Family, TFunctionRef<bool(const TCHAR*)> Has) const
	{
		for (const FInputKey& Input : InputsOf(Family))
		{
			if (Has(Input.Field))
			{
				Wanted.Add(Input.Key, ValueText(In, Input));
			}
		}
		if (Family != EFamily::Lit)
		{
			return;
		}
		const bool bUnlit = String(In, TEXT("shadingModel")) == TEXT("unlit");
		if (Has(TEXT("shadingModel")) && FamilyOf(In) == EFamily::Lit)
		{
			Wanted.Add(TEXT("p:ShadingModel"), bUnlit ? TEXT("unlit") : TEXT("lit"));
			Wanted.Add(TEXT("b:Unlit"), bUnlit ? TEXT("1") : TEXT("0"));
		}
		if (Has(TEXT("blendMode")))
		{
			const FString Blend = String(In, TEXT("blendMode"));
			Wanted.Add(TEXT("p:BlendMode"), Blend.IsEmpty() ? TEXT("opaque") : *Blend);
		}
		if (Has(TEXT("twoSided")))
		{
			Wanted.Add(TEXT("p:TwoSided"), Flag(In, TEXT("twoSided")) ? TEXT("1") : TEXT("0"));
		}
		if (Has(TEXT("opacityMaskClipValue")))
		{
			Wanted.Add(TEXT("p:MaskClip"), LilaLink::ScalarText(Number(In, TEXT("opacityMaskClipValue"), 0.3333)));
		}
		if (Has(TEXT("tintBaseColorMap")))
		{
			Wanted.Add(TEXT("b:TintBaseColorMap"), Flag(In, TEXT("tintBaseColorMap")) ? TEXT("1") : TEXT("0"));
		}
		if (Has(TEXT("uvSet")))
		{
			Wanted.Add(TEXT("b:UseUV1"), Number(In, TEXT("uvSet"), 0.0) > 0.5 ? TEXT("1") : TEXT("0"));
		}
		if (Has(TEXT("packedLayout")))
		{
			Wanted.Add(TEXT("s:PackedMRO"), String(In, TEXT("packedLayout")) == TEXT("mro") ? TEXT("1") : TEXT("0"));
		}
	}

	void AddMaps(LilaLink::FMaterialValues& Wanted, const FString& LilaName, const TSharedPtr<FJsonObject>& In, EFamily Family,
		TFunctionRef<bool(const TCHAR*)> Has, const FString& Folder, UMaterialInterface* Asset, bool bInstance)
	{
		if (!R.bImportTextures)
		{
			return;
		}
		if (Family == EFamily::Painterly && Has(TEXT("strokeMap")))
		{
			if (UTexture* Strokes = StylisedStrokes(false, In, Created, Warnings))
			{
				Wanted.Add(TEXT("t:StrokeMap"), Strokes->GetPathName());
			}
		}
		for (const FMapKey& Map : LitMaps)
		{
			const bool bHeight = Map.Use == ETextureUse::Height;
			if (Family != EFamily::Lit && Map.Use != ETextureUse::Color)
			{
				continue;
			}
			if (Family != EFamily::Lit && FString(Map.Field) != TEXT("baseColorMap"))
			{
				continue;
			}
			if (!Has(Map.Field) && !(bHeight && Has(TEXT("normalFromHeight"))))
			{
				ReportTextureOnly(LilaName, In, Map);
				continue;
			}
			UTexture* Texture = Has(Map.Field) && DrawsMap(In, Map) ? MapTexture(LilaName, In, Map, Folder, Asset) : nullptr;
			if (Texture)
			{
				Wanted.Add(FString(TEXT("t:")) + Map.Parameter, Texture->GetPathName());
			}
			const bool bOn = Texture || (!Has(Map.Field) && DrawsMap(In, Map));
			if (Family != EFamily::Lit)
			{
				Wanted.Add(FString(TEXT("s:Use")) + Map.Parameter, bOn ? TEXT("1") : TEXT("0"));
				if (bOn && UseFor(In, Map.Field, Map.Use) != ETextureUse::Color)
				{
					Warnings.Add(FString::Printf(TEXT("%s is marked linear in Lila, but the stylised material samples its base colour map as sRGB colour"), *String(In, Map.Field)));
				}
				continue;
			}
			Wanted.Add(SwitchOf(Map), bOn ? TEXT("1") : TEXT("0"));
			if (bInstance)
			{
				Wanted.Add(FString(TEXT("x:")) + Map.Parameter, bOn ? TEXT("1") : TEXT("0"));
			}
		}
	}

	/** The settings a map's texture asset carries for a material: how the texture is read, rather than which one. */
	static FString SettingsText(const TSharedPtr<FJsonObject>& In, const FMapKey& Map)
	{
		FString Out = Map.Use == ETextureUse::Normal ? String(In, TEXT("normalFormat")) : FString();
		for (const TCHAR* Suffix : {TEXT("WrapU"), TEXT("WrapV"), TEXT("Filter"), TEXT("ColorSpace")})
		{
			Out += TEXT("|") + String(In, *(FString(Map.Field) + Suffix));
		}
		return Out;
	}

	UTexture* MapTexture(const FString& LilaName, const TSharedPtr<FJsonObject>& In, const FMapKey& Map, const FString& Folder, UMaterialInterface* Asset)
	{
		const FString File = String(In, Map.Field);
		// The asset keeps the texture it was sent before, wherever that was imported, as long as it is this file's.
		UTexture* Texture = nullptr;
		if (const FString Last = LilaLink::SentValues(Asset).FindRef(FString(TEXT("t:")) + Map.Parameter); !Last.IsEmpty())
		{
			UTexture* Sent = Cast<UTexture>(FSoftObjectPath(Last).TryLoad());
			Texture = Sent && Sent->GetName() == ObjectTools::SanitizeObjectName(FPaths::GetBaseFilename(File)) ? Sent : nullptr;
		}
		const FString In0 = Texture ? FPackageName::GetLongPackagePath(Texture->GetPackage()->GetName()) : Folder;
		const FString Path = In0 / ObjectTools::SanitizeObjectName(FPaths::GetBaseFilename(File));
		const FString Settings = SettingsText(In, Map);
		const TPair<FString, FString>* Decided = TextureSettings.Find(Path);
		if (Decided && Decided->Value != Settings)
		{
			Warnings.Add(FString::Printf(TEXT("%s reads %s with other wrap, filter, colour space or Flip Green settings than %s. Unreal keeps those on the texture, so %s's are used"),
				*LilaName, *FPaths::GetCleanFilename(File), *Decided->Key, *Decided->Key));
			return Texture ? Texture : Cast<UTexture>(FSoftObjectPath(Path + TEXT(".") + FPackageName::GetShortName(Path)).TryLoad());
		}
		if (Map.Use == ETextureUse::Normal || Map.Use == ETextureUse::Height)
		{
			Texture = ImportTexture(File, In0, Map.Use, Map.Use == ETextureUse::Normal && String(In, TEXT("normalFormat")) == TEXT("opengl"), Created, Warnings);
		}
		else
		{
			Texture = ImportTexture(File, In0, UseFor(In, Map.Field, Map.Use), false, Created, Warnings);
		}
		if (Texture)
		{
			ApplySampling(Texture, In, Map.Field);
			TextureSettings.Add(Path, {LilaName, Settings});
		}
		return Texture;
	}

	/** An instance that changes only how an inherited map is read can't: Unreal keeps that on the texture. */
	void ReportTextureOnly(const FString& LilaName, const TSharedPtr<FJsonObject>& In, const FMapKey& Map)
	{
		TArray<FString> Fields;
		for (const FString& O : OverriddenBy(In))
		{
			if ((O.StartsWith(Map.Field) && O != Map.Field && !O.EndsWith(TEXT("OcioSpace"))) || (Map.Use == ETextureUse::Normal && O == TEXT("normalFormat")))
			{
				Fields.Add(O);
			}
		}
		if (!Fields.IsEmpty() && !String(In, Map.Field).IsEmpty())
		{
			Fields.Sort();
			Warnings.Add(FString::Printf(TEXT("%s overrides %s, which Unreal keeps on the texture it shares with its parent, so it has no effect there. Give %s its own map"),
				*LilaName, *FString::Join(Fields, TEXT(", ")), *LilaName));
		}
	}

	static bool SkipsMap(const FString& Key, const TSet<FString>& SetMaps)
	{
		const FString Name = PlainName(Key);
		for (const FMapKey& Map : LitMaps)
		{
			if (SetMaps.Contains(Map.Field) && (Name == Map.Parameter || Name == PlainName(SwitchOf(Map)) || Name == FString(TEXT("Use")) + Map.Parameter))
			{
				return true;
			}
		}
		return Name == TEXT("PackedMRO") && SetMaps.Contains(TEXT("ormMap"));
	}

	/**
	 * Leaves out the static switches that have the parent's value already: an instance that swaps one map for another then
	 * shares its parent's shaders. PinSwitches sets them if the parent's change later.
	 */
	static void DropInheritedSwitches(UMaterialInterface* Asset, LilaLink::FMaterialValues& Wanted, bool bKeepOverridden)
	{
		const LilaLink::FMaterialState State(Asset);
		const auto* Instance = Cast<UMaterialInstanceConstant>(Asset);
		FMaterialParameterMetadata Meta;
		UMaterialInterface* Parent = Instance ? Instance->Parent.Get() : nullptr;
		if (const FString* Path = Wanted.Find(TEXT("parent")))
		{
			Parent = Cast<UMaterialInterface>(FSoftObjectPath(*Path).TryLoad());
		}
		for (auto It = Wanted.CreateIterator(); It && Parent; ++It)
		{
			if (It.Key().StartsWith(TEXT("b:")) && !(bKeepOverridden && State.Get(It.Key()).IsSet()) && Parent->GetParameterValue(EMaterialParameterType::StaticSwitch, FMaterialParameterInfo(FName(*PlainName(It.Key()))), Meta) &&
				Meta.Value.AsStaticSwitch() == (It.Value() == TEXT("1")))
			{
				It.RemoveCurrent();
			}
		}
	}

	/** Instances that override a map without their own switch, since it had the parent's value, get one now the parent's changed. */
	void PinSwitches(UMaterialInterface* Parent, const TArray<FString>& Switches)
	{
		TArray<FAssetData> Children;
		UMaterialEditingLibrary::GetChildInstances(Parent, Children);
		for (const FAssetData& Data : Children)
		{
			auto* Child = Cast<UMaterialInstanceConstant>(Data.GetAsset());
			if (!Child || !LilaLink::MaterialOwner(Child).IsLila())
			{
				continue;
			}
			const LilaLink::FMaterialValues Sent = LilaLink::SentValues(Child);
			LilaLink::FMaterialValues Wanted;
			TArray<FString> Inherited;
			for (const FString& Switch : Switches)
			{
				const FString Map = Switch == TEXT("b:UseHeightNormal") ? FString(TEXT("HeightMap")) : PlainName(Switch).RightChop(3);
				const FString* On = Sent.Find(TEXT("x:") + Map);
				if (On)
				{
					Wanted.Add(Switch, *On);
				}
				else if (!Sent.Contains(Switch))
				{
					Inherited.Add(Switch);
				}
			}
			if (!Wanted.IsEmpty())
			{
				LilaLink::Reconcile(Child, Wanted, false, true, [](const FString&) { return false; });
				Created.AddUnique(Child->GetPathName());
			}
			if (!Inherited.IsEmpty())
			{
				PinSwitches(Child, Inherited);
			}
		}
	}

	/** Overridden inputs Unreal's material has nothing for at all. */
	static void AddUnmapped(LilaLink::FReconcileResult& Result, const TSet<FString>& Overridden, const TSharedPtr<FJsonObject>& In, EFamily Family)
	{
		TSet<FString> Known = {TEXT("shadingModel"), TEXT("textureSet"), TEXT("textureSetMaps"), TEXT("normalFormat"), TEXT("instanceColor"), TEXT("instanceColor2")};
		for (const FInputKey& Input : InputsOf(Family))
		{
			Known.Add(Input.Field);
		}
		if (Family == EFamily::Lit)
		{
			Known.Append({TEXT("blendMode"), TEXT("twoSided"), TEXT("opacityMaskClipValue"), TEXT("uvSet"), TEXT("packedLayout"), TEXT("normalFromHeight")});
		}
		for (const FMapKey& Map : LitMaps)
		{
			if (Family == EFamily::Lit || FString(Map.Field) == TEXT("baseColorMap"))
			{
				Known.Add(Map.Field);
			}
		}
		if (Family == EFamily::Painterly)
		{
			Known.Add(TEXT("strokeMap"));
		}
		for (const FString& Field : Overridden)
		{
			// Inputs of shading models this material isn't drawn by change nothing in Lila either.
			const bool bOtherModels = Field.StartsWith(TEXT("painterly")) || Field.StartsWith(TEXT("stroke")) || Field.StartsWith(TEXT("palette")) || Field.StartsWith(TEXT("toon")) ||
									  Field.StartsWith(TEXT("rim")) || Field.StartsWith(TEXT("boil")) || Field.StartsWith(TEXT("volume")) ||
									  (Field.StartsWith(TEXT("foliage")) && String(In, TEXT("shadingModel")) != TEXT("foliage"));
			const bool bTextureSetting = Field.EndsWith(TEXT("WrapU")) || Field.EndsWith(TEXT("WrapV")) || Field.EndsWith(TEXT("Filter")) || Field.EndsWith(TEXT("ColorSpace"));
			if (!Known.Contains(Field) && !bOtherModels && !bTextureSetting)
			{
				Result.Unsupported.Emplace(Field, FString());
			}
		}
	}

	/** Reasons for the switches a parent of the user's own lacks, where that changes the look. */
	static void SayWhyNot(LilaLink::FReconcileResult& Result, const LilaLink::FMaterialValues& Wanted, const TSharedPtr<FJsonObject>& ParentIn)
	{
		for (auto& [Key, Why] : Result.Unsupported)
		{
			const FString Value = Wanted.FindRef(Key);
			for (const FMapKey& Map : LitMaps)
			{
				if (Key == SwitchOf(Map) && Value == TEXT("0") && DrawsMap(ParentIn, Map))
				{
					Why = TEXT("the parent has no switch that turns its map off");
				}
			}
			if (Key == TEXT("s:PackedMRO") && Value == TEXT("1"))
			{
				Why = TEXT("the parent reads packed maps as occlusion, roughness, metallic");
			}
			if (Key == TEXT("b:Unlit") && Value == TEXT("1"))
			{
				Why = TEXT("the parent doesn't send its base color to emissive");
			}
		}
	}

	void Finish(const FString& LilaName, UMaterialInterface* Asset, const LilaLink::FReconcileResult& Result)
	{
		if (Result.bChanged)
		{
			Created.AddUnique(Asset->GetPathName());
		}
		for (const auto& [Key, Value] : Result.Kept)
		{
			Warnings.Add(FString::Printf(TEXT("%s: %s was changed in Unreal since the last send, so it keeps %s"), *LilaName, *PlainName(Key), *Value));
		}
		TArray<FString> Missing;
		for (const auto& [Key, Why] : Result.Unsupported)
		{
			if (!Why.IsEmpty())
			{
				Warnings.Add(FString::Printf(TEXT("%s: %s was not set: %s"), *LilaName, *PlainName(Key), *Why));
			}
			else if (!Key.StartsWith(TEXT("b:Use")) && Key != TEXT("b:Unlit") && Key != TEXT("s:PackedMRO"))
			{
				// A parent without Lila's switches reads the map whether or not it is used, so only an input it lacks is worth saying.
				Missing.Add(PlainName(Key));
			}
			else if (Key == TEXT("b:UseUV1"))
			{
				Missing.Add(TEXT("uvSet"));
			}
		}
		if (!Missing.IsEmpty())
		{
			Missing.Sort();
			Warnings.Add(FString::Printf(TEXT("%s: %s in Unreal has no parameter for %s, so %s not set"), *LilaName, *Asset->GetName(), *FString::Join(Missing, TEXT(", ")),
				Missing.Num() == 1 ? TEXT("it is") : TEXT("they are")));
		}
		if (!Result.Switches.IsEmpty())
		{
			PinSwitches(Asset, Result.Switches);
		}
	}
};

/** The material a slot should have, and how it was chosen. */
UMaterialInterface* Resolve(FName Slot, const FMaterialRequest& R, FMaterialMaker& Maker, FString& OutHow)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkMaterials::Resolve);

	if (Slot == LilaLink::DefaultSlotName)
	{
		UMaterialInterface* Kept = Maker.Kept(Slot.ToString(), FString());
		OutHow = Kept ? TEXT("kept") : TEXT("default");
		return Kept ? Kept : UMaterial::GetDefaultMaterial(MD_Surface);
	}
	const TSharedPtr<FJsonObject>* In = R.Inputs.Find(Slot);
	UMaterialInterface* Material = Maker.Make(Slot.ToString(), In ? *In : nullptr, OutHow);
	return Material ? Material : UMaterial::GetDefaultMaterial(MD_Surface);
}
} // namespace

bool LilaLink::ParseMaterialRequest(const TSharedPtr<FJsonObject>& Params, const TSharedPtr<FJsonObject>& Options, const FString& AssetFolder,
	FMaterialRequest& Out, FString& OutError)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkMaterials::ParseMaterialRequest);

	Out.AssetFolder = AssetFolder;
	Options->TryGetBoolField(TEXT("importMaterials"), Out.bCreate);
	Options->TryGetBoolField(TEXT("importTextures"), Out.bImportTextures);
	Options->TryGetBoolField(TEXT("keepMaterials"), Out.bKeep);
	Options->TryGetBoolField(TEXT("rebuildMaterial"), Out.bRebuildMaterial);

	FString Folder;
	Options->TryGetStringField(TEXT("materialFolder"), Folder);
	Folder.TrimStartAndEndInline();
	while (Folder.EndsWith(TEXT("/")))
	{
		Folder.LeftChopInline(1);
	}
	Out.MaterialFolder = Folder.IsEmpty() ? AssetFolder / TEXT("Materials") : Folder.StartsWith(TEXT("/")) ? Folder : AssetFolder / Folder;
	FText Reason;
	if (!FPackageName::IsValidLongPackageName(Out.MaterialFolder / TEXT("M"), false, &Reason))
	{
		OutError = FString::Printf(TEXT("importAsset: bad materialFolder %s: %s"), *Out.MaterialFolder, *Reason.ToString());
		return false;
	}

	const TArray<TSharedPtr<FJsonValue>>* Materials = nullptr;
	Out.bManaged = Params->TryGetArrayField(TEXT("materials"), Materials);
	if (Materials)
	{
		for (const TSharedPtr<FJsonValue>& V : *Materials)
		{
			const TSharedPtr<FJsonObject>* M = nullptr;
			FString Name;
			if (V.IsValid() && V->TryGetObject(M) && (*M)->TryGetStringField(TEXT("name"), Name) && !Name.IsEmpty())
			{
				Out.Inputs.Add(FName(*Name), *M);
			}
		}
	}
	return true;
}

void LilaLink::SnapshotMaterials(UObject* Asset, FMaterialRequest& Request)
{
	for (const FSlotView& S : SlotsOf(Asset))
	{
		if (*S.Material)
		{
			Request.Previous.Add(S.Name, FSoftObjectPath(S.Material->Get()));
		}
	}
}

void LilaLink::ApplyMaterials(const FMaterialRequest& Request, const TArray<FString>& ImportedAssets, TArray<FString>& OutCreated,
	TArray<FString>& OutWarnings, TArray<FSlotResult>& OutSlots)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLink::ApplyMaterials);

	FMaterialMaker Maker(Request, OutCreated, OutWarnings);
	for (const FString& Path : ImportedAssets)
	{
		UObject* Asset = FSoftObjectPath(Path).ResolveObject();
		TArray<FSlotView> Slots = SlotsOf(Asset);
		if (Slots.IsEmpty())
		{
			continue;
		}
		bool bChanged = false;
		for (const FSlotView& S : Slots)
		{
			FString How;
			UMaterialInterface* Material = Resolve(S.Name, Request, Maker, How);
			if (S.Material->Get() != Material)
			{
				if (!bChanged)
				{
					Asset->Modify();
					bChanged = true;
				}
				*S.Material = Material;
			}
			OutSlots.Add({Asset->GetPathName(), S.Name, Material ? Material->GetPathName() : FString(), How});
			UE_LOG(LogLilaLink, Log, TEXT("%s slot %s -> %s (%s)"), *Asset->GetName(), *S.Name.ToString(), Material ? *Material->GetPathName() : TEXT("none"), *How);
		}
		if (bChanged)
		{
			Asset->PostEditChange();
			Asset->MarkPackageDirty();
		}
	}
}

TArray<UMaterialInterface*> LilaLink::ResolveSlotMaterials(const FMaterialRequest& Request, const FString& Asset, const TArray<FName>& Slots,
	TArray<FString>& OutCreated, TArray<FString>& OutWarnings, TArray<FSlotResult>& OutSlots)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLink::ResolveSlotMaterials);

	FMaterialMaker Maker(Request, OutCreated, OutWarnings);
	TArray<UMaterialInterface*> Out;
	Out.Reserve(Slots.Num());
	for (const FName Slot : Slots)
	{
		FString How;
		UMaterialInterface* Material = Resolve(Slot, Request, Maker, How);
		Out.Add(Material);
		OutSlots.Add({Asset, Slot, Material ? Material->GetPathName() : FString(), How});
		UE_LOG(LogLilaLink, Log, TEXT("%s slot %s -> %s (%s)"), *Asset, *Slot.ToString(), Material ? *Material->GetPathName() : TEXT("none"), *How);
	}
	return Out;
}

UMaterialInterface* LilaLink::StylisedParent(const FString& Model, bool bRebuild, TArray<FString>& OutCreated, TArray<FString>& OutWarnings)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkMaterials::StylisedParent);

	const bool bToon = Model == TEXT("toon");
	if (!bToon && Model != TEXT("painterly"))
	{
		OutWarnings.Add(FString::Printf(TEXT("No stylised master for shading model '%s'"), *Model));
		return nullptr;
	}
	return StylisedMaster(bToon, nullptr, bRebuild, OutCreated, OutWarnings);
}

const TCHAR* LilaLink::MastersFolderPath() { return MastersFolder; }

void LilaLink::WarnIfCapped(const UTexture* Texture, TArray<FString>& OutWarnings)
{
	if (!Texture || Texture->VirtualTextureStreaming || !Texture->Source.IsValid())
	{
		return;
	}
	const int32 Largest = FMath::Max(Texture->Source.GetSizeX(), Texture->Source.GetSizeY());
	if (Largest > UTexture::GetMaximumDimensionOfNonVT())
	{
		OutWarnings.Add(FString::Printf(TEXT("%s is %d px, over Unreal's %d limit for textures that aren't virtual, so it shows at %d. Turn on Virtual Texture "
		                                      "Support in Project Settings > Rendering and send it again for full size, or use UDIM tiles."),
		                                 *Texture->GetName(), Largest, UTexture::GetMaximumDimensionOfNonVT(), UTexture::GetMaximumDimensionOfNonVT()));
	}
}

void LilaLink::KeepGrayscale16(UTexture* Texture)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkMaterials::KeepGrayscale16);

	if (!Texture || Texture->CompressionSettings != TC_Grayscale || Texture->Source.GetFormat() != TSF_RGBA16 || Texture->Source.GetNumBlocks() != 1 ||
		Texture->Source.GetNumLayers() != 1)
	{
		return;
	}
	const int32 Width = Texture->Source.GetSizeX(), Height = Texture->Source.GetSizeY();
	TArray64<uint8> Rgba;
	if (!Texture->Source.GetMipData(Rgba, 0) || Rgba.Num() < int64(Width) * Height * 8)
	{
		return;
	}
	TArray<uint16> Red;
	Red.SetNumUninitialized(Width * Height);
	const uint16* Src = reinterpret_cast<const uint16*>(Rgba.GetData());
	for (int64 I = 0; I < Red.Num(); ++I)
	{
		Red[I] = Src[I * 4];
	}
	Texture->Source.Init(Width, Height, 1, 1, TSF_G16, reinterpret_cast<const uint8*>(Red.GetData()));
}

UTexture* LilaLink::ImportTextureFile(const FString& File, const FString& Folder, bool bColor, bool bNormal, bool bFlipGreen,
	TArray<FString>& OutCreated, TArray<FString>& OutWarnings)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkMaterials::ImportTextureFile);

	const ETextureUse Use = bNormal ? ETextureUse::Normal : bColor ? ETextureUse::Color : ETextureUse::Linear;
	return ImportTexture(File, Folder, Use, bFlipGreen, OutCreated, OutWarnings);
}

void LilaLink::ApplyStylised(UMaterialInstanceConstant* Instance, const TSharedPtr<FJsonObject>& In, TArray<FString>& OutCreated,
	TArray<FString>& OutWarnings)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkMaterials::ApplyStylised);

	const FString Model = String(In, TEXT("shadingModel"));
	const bool bToon = Model == TEXT("toon");
	if (!Instance || (!bToon && Model != TEXT("painterly")))
	{
		return;
	}
	UTexture* Strokes = StylisedStrokes(bToon, In, OutCreated, OutWarnings);
	FMaterialState State(Instance);
	FString Why;
	for (const FInputKey& Input : InputsOf(bToon ? EFamily::Toon : EFamily::Painterly))
	{
		State.Set(Input.Key, ValueText(In, Input), Why);
	}
	if (Strokes)
	{
		State.Set(TEXT("t:StrokeMap"), Strokes->GetPathName(), Why);
	}
	State.Finish();
}

TArray<UMaterialInterface*> LilaLink::SetMaterialTextures(const FString& Folder, bool bRebuild, const TArray<FMaterialTextures>& Materials,
	TArray<FString>& OutCreated, TArray<FString>& OutWarnings)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkMaterials::SetMaterialTextures);

	FMaterialRequest Request;
	Request.MaterialFolder = Folder;
	Request.bRebuildMaterial = bRebuild;
	for (const FMaterialTextures& M : Materials)
	{
		Request.Inputs.Add(FName(*String(M.Material, TEXT("name"))), M.Material);
	}
	FMaterialMaker Maker(Request, OutCreated, OutWarnings);
	TArray<UMaterialInterface*> Out;
	for (const FMaterialTextures& M : Materials)
	{
		Out.Add(Maker.SetTextures(M.Material, M.Textures));
	}
	return Out;
}
