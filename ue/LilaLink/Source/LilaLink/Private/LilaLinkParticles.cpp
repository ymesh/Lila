#include "LilaLinkParticles.h"
#include "LilaLinkLog.h"
#include "LilaLinkMaterialFunction.h"
#include "LilaLinkMethods.h"

#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetToolsModule.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Editor.h"
#include "EditorFramework/AssetImportData.h"
#include "Engine/StaticMesh.h"
#include "Engine/Texture2D.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "Factories/MaterialInstanceConstantFactoryNew.h"
#include "IAssetTools.h"
#include "ImageCore.h"
#include "ImageUtils.h"
#include "MaterialEditingLibrary.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpressionCameraPositionWS.h"
#include "Materials/MaterialExpressionComponentMask.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionLocalPosition.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionTextureCoordinate.h"
#include "Materials/MaterialExpressionTransform.h"
#include "Materials/MaterialExpressionTransformPosition.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialInstanceConstant.h"
#include "MeshDescription.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "NiagaraActor.h"
#include "NiagaraComponent.h"
#include "NiagaraEditorUtilities.h"
#include "NiagaraEmitter.h"
#include "NiagaraMeshRendererProperties.h"
#include "NiagaraScript.h"
#include "NiagaraSpriteRendererProperties.h"
#include "NiagaraSystem.h"
#include "NiagaraSystemFactoryNew.h"
#include "PhysicsEngine/BodySetup.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "StaticMeshAttributes.h"

namespace LilaLink
{
namespace
{
const TCHAR* FunctionName = TEXT("MF_LilaParticleCache");
const TCHAR* MaterialName = TEXT("M_LilaParticleCache");
const TCHAR* VersionTag = TEXT("Lila Particle Cache v");
constexpr int32 Version = 2;

/**
 * The shared part of both custom nodes: which two texels a row and time read, and how far between them. Positions are
 * fetched exactly (Load), so the textures' filtering never blends neighbouring particles.
 */
const TCHAR* LookupHlsl = TEXT(R"(
float fr = max(Frames, 1.0);
float f = (TimeOffset + Age * PlayRate) * Fps;
f = Loop > 0.5 ? f - fr * floor(f / fr) : clamp(f, 0.0, fr - 1.0);
float f0 = floor(f);
float f1 = Loop > 0.5 ? (f0 + 1.0 >= fr ? 0.0 : f0 + 1.0) : min(f0 + 1.0, fr - 1.0);
float t = f - f0;
float row = floor(Row + 0.5);
float block = floor(row / max(RowsPerBlock, 1.0));
int y = int(row - block * RowsPerBlock);
int x0 = int(block * fr + f0);
int x1 = int(block * fr + f1);
)");

/** WorldPositionOffset in the mesh's space: the card's centre from the cache, its corner turned to face the camera. */
const TCHAR* PlaceHlsl = TEXT(R"(
float4 a = PosTex.Load(int3(x0, y, 0));
float4 b = PosTex.Load(int3(x1, y, 0));
// A particle born or dying between the two frames shows only where it is alive.
if (a.w <= 0.0) { a = b; t = 1.0; }
if (b.w <= 0.0) { b = a; t = 0.0; }
float4 p = lerp(a, b, t);
float3 centre = BoundsMin + p.xyz * BoundsSize;
float radius = (a.w > 0.0 ? p.w : 0.0) * RadiusScale;
float3 d = centre - Cam;
float dist = max(length(d), 1e-3);
d /= dist;
float3 helper = abs(d.z) < 0.95 ? float3(0, 0, 1) : float3(1, 0, 0);
float3 r = normalize(cross(helper, d));
float3 u = cross(d, r);
return centre + (Corner.x * r + Corner.y * u) * radius - Local;
)");

/** Cd and Alpha at the row and time, the alpha cut to a round drop across the card. */
const TCHAR* ColorHlsl = TEXT(R"(
float4 a = ColTex.Load(int3(x0, y, 0));
float4 b = ColTex.Load(int3(x1, y, 0));
float4 c = lerp(a, b, t);
float edge = saturate((1.0 - length(Corner)) * 4.0);
Opacity = saturate(c.a * edge);
return c.rgb;
)");

UMaterialExpressionCustom* Custom(FFunctionGraph& G, const FString& Description, ECustomMaterialOutputType Type, const FString& Code,
	TArrayView<const TPair<const TCHAR*, UMaterialExpression*>> Inputs, int32 X = -900)
{
	auto* E = G.New<UMaterialExpressionCustom>(X);
	E->Description = Description;
	E->OutputType = Type;
	E->Code = Code;
	E->Inputs.Reset();
	for (const TPair<const TCHAR*, UMaterialExpression*>& In : Inputs)
	{
		FCustomInput& Added = E->Inputs.AddDefaulted_GetRef();
		Added.InputName = In.Key;
		Added.Input.Connect(0, In.Value);
	}
	E->RebuildOutputs();
	return E;
}

UMaterialExpression* TexCoord(FFunctionGraph& G, int32 Index)
{
	auto* E = G.New<UMaterialExpressionTextureCoordinate>(-1500);
	E->CoordinateIndex = Index;
	return E;
}

/** T_LilaParticleCacheBlank: one transparent float texel, the function's default cache, which shows no particles. */
UTexture2D* BlankTexture(TArray<FString>& Created)
{
	const FString Folder = MastersFolderPath();
	const TCHAR* Name = TEXT("T_LilaParticleCacheBlank");
	if (UTexture2D* Existing = LoadObject<UTexture2D>(nullptr, *(Folder / Name + TEXT(".") + Name), nullptr, LOAD_NoWarn | LOAD_Quiet))
	{
		return Existing;
	}
	UPackage* Package = CreatePackage(*(Folder / Name));
	UTexture2D* Texture = NewObject<UTexture2D>(Package, Name, RF_Public | RF_Standalone | RF_Transactional);
	const float Zero[4] = {0.f, 0.f, 0.f, 0.f};
	Texture->Source.Init(1, 1, 1, 1, TSF_RGBA32F, reinterpret_cast<const uint8*>(Zero));
	Texture->SRGB = false;
	Texture->CompressionSettings = TC_HDR_F32;
	Texture->MipGenSettings = TMGS_NoMipmaps;
	Texture->Filter = TF_Nearest;
	Texture->PostEditChange();
	FAssetRegistryModule::AssetCreated(Texture);
	Package->MarkPackageDirty();
	Created.AddUnique(Texture->GetPathName());
	return Texture;
}

/**
 * MF_LilaParticleCache: plays a particle cache Lila baked. Each quad of a card mesh (UV0 its corner from -1 to 1, UV1.x its
 * row) goes to its particle's position at the time, faces the camera and takes its radius; Color and Opacity come from
 * the colour texture. Time is TimeOffset + Age * PlayRate seconds, wrapped when Loop is 1.
 */
void BuildFunction(UMaterialFunction* Function, UTexture* Blank)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkParticles::BuildFunction);

	FFunctionGraph G(Function, TEXT("Lila Particle Cache: plays a particle simulation baked in Lila on the card mesh Lila sent with it. UV0 is "
									"a card's corner, UV1.x its row in the cache textures."));
	const TCHAR* Play = TEXT("Playback");
	const TCHAR* Cache = TEXT("Cache");
	UMaterialExpression* Age = G.ScalarInput(TEXT("Age"), 0.0f, Play, TEXT("Seconds played, usually the Niagara emitter's age."));
	UMaterialExpression* Offset = G.ScalarInput(TEXT("TimeOffset"), 0.0f, Play, TEXT("Seconds added to the time (the system's Time)."));
	UMaterialExpression* Rate = G.ScalarInput(TEXT("PlayRate"), 1.0f, Play, TEXT("Speed of playback."));
	UMaterialExpression* Loop = G.ScalarInput(TEXT("Loop"), 1.0f, Play, TEXT("1 wraps to the start after the last frame, 0 holds it."));
	UMaterialExpression* RadiusScale = G.ScalarInput(TEXT("RadiusScale"), 1.0f, Play, TEXT("Scales every particle's radius."));
	UMaterialExpression* Frames = G.ScalarInput(TEXT("Frames"), 1.0f, Cache, TEXT("Frames in the cache."));
	UMaterialExpression* Fps = G.ScalarInput(TEXT("Fps"), 24.0f, Cache, TEXT("The cache's frames per second."));
	UMaterialExpression* RowsPerBlock = G.ScalarInput(TEXT("RowsPerBlock"), 1.0f, Cache, TEXT("Rows before the cache wraps into the next block of columns."));
	UMaterialExpression* BoundsMin = G.VectorInput(TEXT("BoundsMin"), FLinearColor::Black, Cache, TEXT("The cache's lowest corner, cm."));
	UMaterialExpression* BoundsSize = G.VectorInput(TEXT("BoundsSize"), FLinearColor::White, Cache, TEXT("The cache's size, cm."));
	UMaterialExpression* PosTex = G.TextureInput(TEXT("PositionTexture"), Blank, SAMPLERTYPE_LinearColor, Cache, TEXT("T_<name>_Pos."));
	UMaterialExpression* ColTex = G.TextureInput(TEXT("ColorTexture"), Blank, SAMPLERTYPE_LinearColor, Cache, TEXT("T_<name>_Col."));

	auto* CameraWorld = G.New<UMaterialExpressionCameraPositionWS>(-1700);
	auto* Camera = G.New<UMaterialExpressionTransformPosition>(-1500);
	Camera->TransformSourceType = TRANSFORMPOSSOURCE_World;
	Camera->TransformType = TRANSFORMPOSSOURCE_Local;
	Camera->Input.Connect(0, CameraWorld);
	auto* Local = G.New<UMaterialExpressionLocalPosition>(-1500);
	Local->IncludedOffsets = EPositionIncludedOffsets::ExcludeOffsets;
	UMaterialExpression* Corner = TexCoord(G, 0);
	auto* Row = G.New<UMaterialExpressionComponentMask>(-1300);
	Row->R = true;
	Row->Input.Connect(0, TexCoord(G, 1));

	const TPair<const TCHAR*, UMaterialExpression*> PlaceInputs[] = {{TEXT("Corner"), Corner}, {TEXT("Row"), Row}, {TEXT("Age"), Age},
		{TEXT("TimeOffset"), Offset}, {TEXT("PlayRate"), Rate}, {TEXT("Loop"), Loop}, {TEXT("Frames"), Frames}, {TEXT("Fps"), Fps},
		{TEXT("RowsPerBlock"), RowsPerBlock}, {TEXT("BoundsMin"), BoundsMin}, {TEXT("BoundsSize"), BoundsSize},
		{TEXT("RadiusScale"), RadiusScale}, {TEXT("PosTex"), PosTex}, {TEXT("Cam"), Camera}, {TEXT("Local"), Local}};
	UMaterialExpressionCustom* Place = Custom(G, FString::Printf(TEXT("%s%d place"), VersionTag, Version), CMOT_Float3,
		FString(LookupHlsl) + PlaceHlsl, PlaceInputs);
	auto* Offset3 = G.New<UMaterialExpressionTransform>(-600);
	Offset3->TransformSourceType = TRANSFORMSOURCE_Local;
	Offset3->TransformType = TRANSFORM_World;
	Offset3->Input.Connect(0, Place);
	G.Output(Offset3, TEXT("WorldPositionOffset"), TEXT("Connect to World Position Offset."));

	const TPair<const TCHAR*, UMaterialExpression*> ColorInputs[] = {{TEXT("Corner"), Corner}, {TEXT("Row"), Row}, {TEXT("Age"), Age},
		{TEXT("TimeOffset"), Offset}, {TEXT("PlayRate"), Rate}, {TEXT("Loop"), Loop}, {TEXT("Frames"), Frames}, {TEXT("Fps"), Fps},
		{TEXT("RowsPerBlock"), RowsPerBlock}, {TEXT("ColTex"), ColTex}};
	UMaterialExpressionCustom* Color = Custom(G, TEXT("Lila particle colour"), CMOT_Float3, FString(LookupHlsl) + ColorHlsl, ColorInputs);
	FCustomOutput Opacity;
	Opacity.OutputName = TEXT("Opacity");
	Opacity.OutputType = CMOT_Float1;
	Color->AdditionalOutputs.Add(Opacity);
	Color->RebuildOutputs();
	G.Output(Color, TEXT("Color"), TEXT("The particle's Cd: connect to Emissive Color (unlit) or Base Color."));
	G.Output(Color, TEXT("Opacity"), TEXT("Alpha, cut round across the card: connect to Opacity Mask or Opacity."), 1);
	G.Finish();
}

/** M_LilaParticleCache: the function on an unlit, masked, two-sided material whose mask dithers, so no sorting is needed. */
void BuildMaterial(UMaterial* Material, UMaterialFunction* Function, TArray<FString>& Warnings)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkParticles::BuildMaterial);

	UMaterialExpressionMaterialFunctionCall* Call = ResetToFunctionCall(Material, Function);
	if (!ConnectFunctionOutputs(Call, {{TEXT("WorldPositionOffset"), MP_WorldPositionOffset}, {TEXT("Color"), MP_EmissiveColor},
			{TEXT("Opacity"), MP_OpacityMask}}))
	{
		Warnings.Add(FString::Printf(TEXT("Could not wire %s into %s"), FunctionName, MaterialName));
	}
	Material->SetShadingModel(MSM_Unlit);
	Material->BlendMode = BLEND_Masked;
	Material->OpacityMaskClipValue = 0.5f;
	Material->DitherOpacityMask = true;
	Material->TwoSided = true;
	Material->SetUsageByFlag(MATUSAGE_NiagaraMeshParticles, true);
	Material->SetUsageByFlag(MATUSAGE_StaticLighting, false);
	Material->PostEditChange();
	Material->MarkPackageDirty();
	UMaterialEditingLibrary::RecompileMaterial(Material);
}

int32 VersionOf(const UMaterialFunction* Function)
{
	for (const UMaterialExpression* E : Function->GetExpressions())
	{
		if (const auto* C = Cast<UMaterialExpressionCustom>(E); C && C->Description.StartsWith(VersionTag))
		{
			return FCString::Atoi(*C->Description.Mid(FCString::Strlen(VersionTag)));
		}
	}
	return 0;
}

template <class T> T* AssetAt(const FString& Folder, const FString& Name)
{
	return LoadObject<T>(nullptr, *(Folder / Name + TEXT(".") + Name), nullptr, LOAD_NoWarn | LOAD_Quiet);
}

/** A float EXR as an uncompressed 32-bit float texture read texel by texel: no mips, no streaming, no sRGB. */
UTexture2D* ImportCacheTexture(const FString& File, const FString& Folder, const FString& Name, bool bHalf, TArray<FString>& Created, FString& OutError)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkParticles::ImportCacheTexture);

	FImage Image;
	if (!FImageUtils::LoadImage(*File, Image))
	{
		OutError = TEXT("importParticleCache: could not read ") + File;
		return nullptr;
	}
	Image.ChangeFormat(ERawImageFormat::RGBA32F, EGammaSpace::Linear);
	UTexture2D* Texture = AssetAt<UTexture2D>(Folder, Name);
	const bool bCreated = !Texture;
	if (bCreated)
	{
		UPackage* Package = CreatePackage(*(Folder / Name));
		Texture = NewObject<UTexture2D>(Package, FName(*Name), RF_Public | RF_Standalone | RF_Transactional);
	}
	Texture->Modify();
	Texture->PreEditChange(nullptr);
	Texture->Source.Init(Image);
	Texture->SRGB = false;
	Texture->CompressionSettings = bHalf ? TC_HDR : TC_HDR_F32;
	Texture->MipGenSettings = TMGS_NoMipmaps;
	Texture->Filter = TF_Nearest;
	Texture->NeverStream = true;
	Texture->LODGroup = TEXTUREGROUP_Effects;
	Texture->AddressX = TA_Clamp;
	Texture->AddressY = TA_Clamp;
	Texture->PowerOfTwoMode = ETexturePowerOfTwoSetting::None;
	if (!Texture->AssetImportData)
	{
		Texture->AssetImportData = NewObject<UAssetImportData>(Texture, TEXT("AssetImportData"));
	}
	Texture->AssetImportData->Update(File);
	Texture->PostEditChange();
	Texture->MarkPackageDirty();
	if (bCreated)
	{
		FAssetRegistryModule::AssetCreated(Texture);
	}
	Created.AddUnique(Texture->GetPathName());
	return Texture;
}

/** One quad per row at the cache's centre: the material moves each to its particle. UV0 the corner, UV1.x the row. */
UStaticMesh* BuildCards(const FString& Folder, const FString& Name, int32 Rows, const FVector& Centre, const FVector& HalfSize, UMaterialInterface* Material,
	TArray<FString>& Created)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkParticles::BuildCards);

	UStaticMesh* Mesh = AssetAt<UStaticMesh>(Folder, Name);
	if (!Mesh)
	{
		UPackage* Package = CreatePackage(*(Folder / Name));
		Mesh = NewObject<UStaticMesh>(Package, *Name, RF_Public | RF_Standalone | RF_Transactional);
		FAssetRegistryModule::AssetCreated(Mesh);
	}
	Created.AddUnique(Mesh->GetPathName());
	Mesh->Modify();
	Mesh->SetNumSourceModels(1);
	FStaticMeshSourceModel& Source = Mesh->GetSourceModel(0);
	Source.BuildSettings.bRecomputeNormals = false;
	Source.BuildSettings.bRecomputeTangents = false;
	Source.BuildSettings.bRemoveDegenerates = false;
	Source.BuildSettings.bUseFullPrecisionUVs = true;
	Source.BuildSettings.bGenerateLightmapUVs = false;
	FMeshDescription* Desc = Mesh->CreateMeshDescription(0);
	FStaticMeshAttributes Attributes(*Desc);
	Attributes.Register();
	TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
	TVertexInstanceAttributesRef<FVector2f> Uvs = Attributes.GetVertexInstanceUVs();
	Uvs.SetNumChannels(2);
	TVertexInstanceAttributesRef<FVector3f> Normals = Attributes.GetVertexInstanceNormals();
	TVertexInstanceAttributesRef<FVector3f> Tangents = Attributes.GetVertexInstanceTangents();
	TVertexInstanceAttributesRef<float> Signs = Attributes.GetVertexInstanceBinormalSigns();
	Desc->ReserveNewVertices(Rows * 4);
	Desc->ReserveNewVertexInstances(Rows * 4);
	Desc->ReserveNewTriangles(Rows * 2);
	const FPolygonGroupID Group = Desc->CreatePolygonGroup();
	Attributes.GetPolygonGroupMaterialSlotNames()[Group] = TEXT("Particles");
	const FVector2f Corners[4] = {{-1.f, -1.f}, {1.f, -1.f}, {1.f, 1.f}, {-1.f, 1.f}};
	for (int32 R = 0; R < Rows; ++R)
	{
		FVertexInstanceID Ids[4];
		for (int32 K = 0; K < 4; ++K)
		{
			const FVertexID V = Desc->CreateVertex();
			// A hair apart, so the quad isn't degenerate before the material moves it.
			Positions[V] = FVector3f(Centre) + FVector3f(Corners[K].X, Corners[K].Y, 0.f) * 0.01f;
			const FVertexInstanceID I = Desc->CreateVertexInstance(V);
			Uvs.Set(I, 0, Corners[K]);
			Uvs.Set(I, 1, FVector2f(float(R), 0.f));
			Normals[I] = FVector3f::UpVector;
			Tangents[I] = FVector3f::ForwardVector;
			Signs[I] = 1.f;
			Ids[K] = I;
		}
		Desc->CreateTriangle(Group, {Ids[0], Ids[1], Ids[2]});
		Desc->CreateTriangle(Group, {Ids[0], Ids[2], Ids[3]});
	}
	Mesh->CommitMeshDescription(0);
	FMeshNaniteSettings Nanite = Mesh->GetNaniteSettings();
	Nanite.bEnabled = false;
	Mesh->SetNaniteSettings(Nanite);
	// The cards sit at the centre; the bounds have to cover everywhere the particles go.
	Mesh->SetPositiveBoundsExtension(HalfSize);
	Mesh->SetNegativeBoundsExtension(HalfSize);
	Mesh->GetStaticMaterials().Reset();
	Mesh->GetStaticMaterials().Add(FStaticMaterial(Material, TEXT("Particles"), TEXT("Particles")));
	Mesh->CreateBodySetup();
	Mesh->GetBodySetup()->CollisionTraceFlag = CTF_UseSimpleAsComplex;
	Mesh->GetBodySetup()->AggGeom.EmptyElements();
	Mesh->SetCustomizedCollision(true);
	Mesh->Build(true);
	Mesh->PostEditChange();
	Mesh->MarkPackageDirty();
	return Mesh;
}

UMaterialInstanceConstant* FindOrCreateInstance(UMaterialInterface* Parent, const FString& Folder, const FString& Name, TArray<FString>& Created)
{
	UMaterialInstanceConstant* Instance = AssetAt<UMaterialInstanceConstant>(Folder, Name);
	if (!Instance)
	{
		auto* Factory = NewObject<UMaterialInstanceConstantFactoryNew>();
		Factory->InitialParent = Parent;
		Instance = Cast<UMaterialInstanceConstant>(FAssetToolsModule::GetModule().Get().CreateAsset(Name, Folder, UMaterialInstanceConstant::StaticClass(), Factory));
	}
	if (Instance)
	{
		Instance->SetParentEditorOnly(Parent);
		Created.AddUnique(Instance->GetPathName());
	}
	return Instance;
}

/** Sets a module's float constant wherever the emitter's scripts keep it. False when none of them has it. */
bool SetModuleFloat(UNiagaraSystem* System, FVersionedNiagaraEmitterData* Data, const FString& Suffix, float Value)
{
	bool bSet = false;
	TArray<UNiagaraScript*> Scripts;
	Data->GetScripts(Scripts, false);
	Scripts.Add(System->GetSystemSpawnScript());
	Scripts.Add(System->GetSystemUpdateScript());
	for (UNiagaraScript* Script : Scripts)
	{
		TArray<FNiagaraVariable> Variables;
		Script->RapidIterationParameters.GetParameters(Variables);
		for (const FNiagaraVariable& V : Variables)
		{
			if (V.GetName().ToString().EndsWith(Suffix, ESearchCase::IgnoreCase))
			{
				if (V.GetType() == FNiagaraTypeDefinition::GetFloatDef())
				{
					bSet |= Script->RapidIterationParameters.SetParameterValue(Value, V);
				}
				else if (V.GetType() == FNiagaraTypeDefinition::GetVec2Def())
				{
					bSet |= Script->RapidIterationParameters.SetParameterValue(FVector2f(Value), V);
				}
			}
		}
	}
	return bSet;
}

void AddUserFloat(UNiagaraSystem* System, const TCHAR* Name, float Value)
{
	FNiagaraVariable Var(FNiagaraTypeDefinition::GetFloatDef(), FName(FString(TEXT("User.")) + Name));
	FNiagaraUserRedirectionParameterStore& Store = System->GetExposedParameters();
	Store.AddParameter(Var, true);
	Store.SetParameterValue(Value, Var);
}

FNiagaraMaterialAttributeBinding Binding(const TCHAR* MaterialParameter, const TCHAR* Variable)
{
	FNiagaraMaterialAttributeBinding B;
	B.MaterialParameterName = MaterialParameter;
	B.NiagaraVariable = FNiagaraVariableBase(FNiagaraTypeDefinition::GetFloatDef(), Variable);
	return B;
}

/**
 * NS_<name>: one mesh particle drawing the cards, alive as long as the emitter runs. Material parameters Age (the
 * emitter's age), TimeOffset, PlayRate and Loop (the user parameters Time, PlayRate and Loop) drive the playback. Made
 * again each send so it always matches the cache.
 */
UNiagaraSystem* BuildSystem(const FString& Folder, const FString& Name, UStaticMesh* Cards, UMaterialInterface* Material, TArray<FString>& Created,
	TArray<FString>& Warnings)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkParticles::BuildSystem);

	const FString AssetName = TEXT("NS_") + Name;
	UNiagaraEmitter* Template = LoadObject<UNiagaraEmitter>(nullptr, TEXT("/Niagara/DefaultAssets/Templates/Emitters/SingleLoopingParticle.SingleLoopingParticle"));
	if (!Template)
	{
		Warnings.Add(TEXT("Niagara's SingleLoopingParticle template is missing, so no system was made"));
		return nullptr;
	}
	UNiagaraSystem* System = AssetAt<UNiagaraSystem>(Folder, AssetName);
	const bool bCreated = !System;
	if (bCreated)
	{
		UPackage* Package = CreatePackage(*(Folder / AssetName));
		System = NewObject<UNiagaraSystem>(Package, *AssetName, RF_Public | RF_Standalone | RF_Transactional);
		UNiagaraSystemFactoryNew::InitializeSystem(System, true);
		FNiagaraEditorUtilities::AddEmitterToSystem(*System, *Template, Template->GetExposedVersion().VersionGuid);
		AddUserFloat(System, TEXT("Time"), 0.0f);
		AddUserFloat(System, TEXT("PlayRate"), 1.0f);
		AddUserFloat(System, TEXT("Loop"), 1.0f);
	}
	if (System->GetNumEmitters() == 0)
	{
		Warnings.Add(TEXT("Niagara added no emitter to ") + AssetName);
		return nullptr;
	}
	const FVersionedNiagaraEmitter Instance = System->GetEmitterHandle(0).GetInstance();
	FVersionedNiagaraEmitterData* Data = Instance.GetEmitterData();
	if (!Data || !Instance.Emitter)
	{
		Warnings.Add(TEXT("Niagara added no emitter to ") + AssetName);
		return nullptr;
	}
	UNiagaraMeshRendererProperties* MeshRenderer = nullptr;
	for (UNiagaraRendererProperties* Renderer : Data->GetRenderers())
	{
		if (auto* Sprite = Cast<UNiagaraSpriteRendererProperties>(Renderer))
		{
			Sprite->SetIsEnabled(false);
		}
		else if (auto* M = Cast<UNiagaraMeshRendererProperties>(Renderer))
		{
			MeshRenderer = M;
		}
	}
	if (!MeshRenderer)
	{
		MeshRenderer = NewObject<UNiagaraMeshRendererProperties>(Instance.Emitter, NAME_None, RF_Transactional);
		Instance.Emitter->AddRenderer(MeshRenderer, Instance.Version);
	}
	MeshRenderer->Modify();
	MeshRenderer->Meshes.SetNum(1);
	MeshRenderer->Meshes[0].Mesh = Cards;
	MeshRenderer->bOverrideMaterials = true;
	MeshRenderer->OverrideMaterials.SetNum(1);
	MeshRenderer->OverrideMaterials[0].ExplicitMat = Material;
	MeshRenderer->MaterialParameters.AttributeBindings = {Binding(TEXT("Age"), TEXT("Emitter.Age")), Binding(TEXT("TimeOffset"), TEXT("User.Time")),
		Binding(TEXT("PlayRate"), TEXT("User.PlayRate")), Binding(TEXT("Loop"), TEXT("User.Loop"))};
	MeshRenderer->PostEditChange();
	// The one particle lives as long as the emitter, which never loops back, so the age keeps counting.
	const float Forever = 1.0e6f;
	if (!SetModuleFloat(System, Data, TEXT("InitializeParticle.Lifetime Min"), Forever) || !SetModuleFloat(System, Data, TEXT("InitializeParticle.Lifetime Max"), Forever))
	{
		SetModuleFloat(System, Data, TEXT("InitializeParticle.Lifetime"), Forever);
	}
	SetModuleFloat(System, Data, TEXT("EmitterState.Loop Duration"), Forever);
	SetModuleFloat(System, Data, TEXT("EmitterState.Loop Delay"), 0.0f);
	System->RequestCompile(true);
	System->WaitForCompilationComplete();
	if (bCreated)
	{
		FAssetRegistryModule::AssetCreated(System);
	}
	System->MarkPackageDirty();
	Created.AddUnique(System->GetPathName());
	return System;
}

bool ReadVector(const TSharedPtr<FJsonObject>& O, const TCHAR* Key, FVector& Out)
{
	const TArray<TSharedPtr<FJsonValue>>* A = nullptr;
	if (!O->TryGetArrayField(Key, A) || A->Num() < 3)
	{
		return false;
	}
	Out = FVector((*A)[0]->AsNumber(), (*A)[1]->AsNumber(), (*A)[2]->AsNumber());
	return true;
}

TSharedPtr<FJsonValue> Strings(const TArray<FString>& List)
{
	TArray<TSharedPtr<FJsonValue>> Out;
	for (const FString& S : List)
	{
		Out.Add(MakeShared<FJsonValueString>(S));
	}
	return MakeShared<FJsonValueArray>(Out);
}

TSharedPtr<FJsonValue> ImportParticleCache(const TSharedPtr<FJsonObject>& Params, FString& OutError)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkParticles::ImportParticleCache);

	FString PosFile, ColFile, LayoutFile, Name, Folder = TEXT("/Game/Lila/Particles");
	if (!Params->TryGetStringField(TEXT("position"), PosFile) || !Params->TryGetStringField(TEXT("color"), ColFile)
		|| !Params->TryGetStringField(TEXT("layout"), LayoutFile) || !Params->TryGetStringField(TEXT("name"), Name))
	{
		OutError = TEXT("importParticleCache: give position, color, layout and name");
		return nullptr;
	}
	Params->TryGetStringField(TEXT("folder"), Folder);
	FString LayoutText;
	TSharedPtr<FJsonObject> Layout;
	if (!FFileHelper::LoadFileToString(LayoutText, *LayoutFile) || !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(LayoutText), Layout) || !Layout)
	{
		OutError = TEXT("importParticleCache: could not read ") + LayoutFile;
		return nullptr;
	}
	FString Axes;
	if (Layout->TryGetStringField(TEXT("axes"), Axes) && Axes != TEXT("unreal"))
	{
		OutError = TEXT("importParticleCache: the cache isn't in Unreal's axes. Bake it with unrealAxes on");
		return nullptr;
	}
	const int32 Rows = int32(Layout->GetNumberField(TEXT("rows")));
	const int32 Frames = int32(Layout->GetNumberField(TEXT("frames")));
	FVector Lo, Hi;
	if (Rows <= 0 || Frames <= 0 || !ReadVector(Layout, TEXT("boundsMin"), Lo) || !ReadVector(Layout, TEXT("boundsMax"), Hi))
	{
		OutError = TEXT("importParticleCache: the layout holds no particles");
		return nullptr;
	}
	TArray<FString> Created, Warnings;
	UTexture2D* Pos = ImportCacheTexture(PosFile, Folder, TEXT("T_") + Name + TEXT("_Pos"), false, Created, OutError);
	UTexture2D* Col = Pos ? ImportCacheTexture(ColFile, Folder, TEXT("T_") + Name + TEXT("_Col"), true, Created, OutError) : nullptr;
	if (!Col)
	{
		return nullptr;
	}
	FString Error;
	const FMaterialPair Pair = FindOrCreateMaterialPair(MastersFolderPath(), FunctionName, MaterialName, Error);
	if (!Pair.Function || !Pair.Material)
	{
		OutError = TEXT("importParticleCache: ") + Error;
		return nullptr;
	}
	if (Pair.bCreated || VersionOf(Pair.Function) < Version)
	{
		BuildFunction(Pair.Function, BlankTexture(Created));
		BuildMaterial(Pair.Material, Pair.Function, Warnings);
		Created.AddUnique(Pair.Function->GetPathName());
		Created.AddUnique(Pair.Material->GetPathName());
	}
	UMaterialInstanceConstant* Instance = FindOrCreateInstance(Pair.Material, Folder, TEXT("MI_") + Name, Created);
	if (!Instance)
	{
		OutError = TEXT("importParticleCache: could not make MI_") + Name;
		return nullptr;
	}
	const double MaxRadius = Layout->HasField(TEXT("maxRadius")) ? Layout->GetNumberField(TEXT("maxRadius")) : 0.0;
	const FVector Size = (Hi - Lo).ComponentMax(FVector(1e-6));
	Instance->SetScalarParameterValueEditorOnly(TEXT("Frames"), float(Frames));
	Instance->SetScalarParameterValueEditorOnly(TEXT("Fps"), float(Layout->GetNumberField(TEXT("fps"))));
	Instance->SetScalarParameterValueEditorOnly(TEXT("RowsPerBlock"), float(Layout->GetNumberField(TEXT("rowsPerBlock"))));
	Instance->SetVectorParameterValueEditorOnly(TEXT("BoundsMin"), FLinearColor(float(Lo.X), float(Lo.Y), float(Lo.Z)));
	Instance->SetVectorParameterValueEditorOnly(TEXT("BoundsSize"), FLinearColor(float(Size.X), float(Size.Y), float(Size.Z)));
	Instance->SetTextureParameterValueEditorOnly(TEXT("PositionTexture"), Pos);
	Instance->SetTextureParameterValueEditorOnly(TEXT("ColorTexture"), Col);
	Instance->PostEditChange();
	Instance->MarkPackageDirty();
	const FVector Centre = (Lo + Hi) * 0.5;
	UStaticMesh* Cards = BuildCards(Folder, TEXT("SM_") + Name + TEXT("_Cards"), Rows, Centre, Size * 0.5 + FVector(MaxRadius + 1.0), Instance, Created);
	UNiagaraSystem* System = BuildSystem(Folder, Name, Cards, Instance, Created, Warnings);

	TSharedPtr<FJsonObject> Out = MakeShared<FJsonObject>();
	bool bPlace = true;
	Params->TryGetBoolField(TEXT("place"), bPlace);
	UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	if (bPlace && System && World)
	{
		const FString Label = TEXT("NS_") + Name;
		ANiagaraActor* Actor = nullptr;
		for (TActorIterator<ANiagaraActor> It(World); It; ++It)
		{
			if (It->GetActorLabel() == Label)
			{
				Actor = *It;
				break;
			}
		}
		if (!Actor)
		{
			Actor = World->SpawnActor<ANiagaraActor>(ANiagaraActor::StaticClass(), FTransform::Identity);
			Actor->SetActorLabel(Label);
		}
		// The cache is in the level's space already: the system sits at the origin.
		Actor->SetActorTransform(FTransform::Identity);
		if (UNiagaraComponent* Component = Actor->GetNiagaraComponent())
		{
			Component->SetAsset(System);
			Component->Activate(true);
		}
		Out->SetStringField(TEXT("actor"), Label);
	}
	Out->SetStringField(TEXT("system"), System ? System->GetPathName() : FString());
	Out->SetStringField(TEXT("material"), Instance->GetPathName());
	Out->SetStringField(TEXT("mesh"), Cards ? Cards->GetPathName() : FString());
	Out->SetNumberField(TEXT("rows"), Rows);
	Out->SetNumberField(TEXT("frames"), Frames);
	Out->SetField(TEXT("created"), Strings(Created));
	Out->SetField(TEXT("warnings"), Strings(Warnings));
	UE_LOG(LogLilaLink, Log, TEXT("importParticleCache: %s, %d particles over %d frames"), *Name, Rows, Frames);
	return MakeShared<FJsonValueObject>(Out);
}
} // namespace

void AddParticleMethods(TMap<FString, FLilaLinkMethod>& Methods)
{
	Methods.Add(TEXT("importParticleCache"), LilaLink::Sync(&ImportParticleCache));
}
} // namespace LilaLink
