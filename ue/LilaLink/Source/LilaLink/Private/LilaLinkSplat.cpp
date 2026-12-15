#include "LilaLinkSplat.h"

#include "LilaLinkLog.h"
#include "LilaLinkMaterialFunction.h"
#include "LilaLinkMethods.h"

#include "AssetRegistry/AssetRegistryModule.h"
#include "Components/StaticMeshComponent.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Editor.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "HAL/FileManager.h"
#include "MaterialEditingLibrary.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionCameraPositionWS.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionLocalPosition.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionTextureCoordinate.h"
#include "Materials/MaterialExpressionTransform.h"
#include "Materials/MaterialExpressionTransformPosition.h"
#include "Materials/MaterialExpressionVertexColor.h"
#include "Materials/MaterialFunction.h"
#include "MeshDescription.h"
#include "Misc/FileHelper.h"
#include "PhysicsEngine/BodySetup.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "ScopedTransaction.h"
#include "StaticMeshAttributes.h"

#define LOCTEXT_NAMESPACE "LilaLinkSplat"

namespace
{
/** Raised when the graph changes; an older function is rebuilt on the next send. */
constexpr int32 Version = 5;
const TCHAR* VersionTag = TEXT("Lila Gaussian Splat v");
const TCHAR* FunctionName = TEXT("MF_LilaGaussianSplat");
const TCHAR* MaterialName = TEXT("M_LilaGaussianSplat");
/** How far each quad corner sits from its splat's centre in the mesh, cm: the material moves it out to the splat's ellipse. */
constexpr float CornerOffset = 0.05f;

TSharedPtr<FJsonValue> Str(const FString& S) { return MakeShared<FJsonValueString>(S); }

int32 VersionOf(const UMaterialFunction* Function)
{
	for (UMaterialExpression* E : Function->GetExpressions())
	{
		if (const UMaterialExpressionCustom* C = Cast<UMaterialExpressionCustom>(E); C && C->Description.StartsWith(VersionTag))
		{
			return FCString::Atoi(*C->Description.RightChop(FCString::Strlen(VersionTag)));
		}
	}
	return 0;
}

UMaterialExpressionCustom* Custom(LilaLink::FFunctionGraph& G, const FString& Description, ECustomMaterialOutputType Type, const FString& Code,
	TArrayView<const TPair<const TCHAR*, UMaterialExpression*>> Inputs)
{
	auto* E = G.New<UMaterialExpressionCustom>(-900);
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

UMaterialExpression* TexCoord(LilaLink::FFunctionGraph& G, int32 Index)
{
	auto* E = G.New<UMaterialExpressionTextureCoordinate>(-1500);
	E->CoordinateIndex = Index;
	return E;
}

/**
 * The WorldPositionOffset that turns a splat's quad into its Gaussian's footprint: the covariance (UV1-3, mesh space)
 * projected onto the plane across the view ray, its two axes three standard deviations out. Works in the mesh's space,
 * so the actor can move, turn and scale.
 */
const TCHAR* FootprintHlsl = TEXT(R"(
float3 centre = Local - float3(Corner.x, Corner.y, 0.0) * Eps;
float3x3 S = float3x3(C1.x, C1.y, C2.x, C1.y, C2.y, C3.x, C2.x, C3.x, C3.y);
float3 d = centre - Cam;
float dist = max(length(d), 1e-3);
d /= dist;
float3 helper = abs(d.z) < 0.95 ? float3(0, 0, 1) : float3(1, 0, 0);
float3 r = normalize(cross(helper, d));
float3 u = cross(d, r);
float a = dot(r, mul(S, r));
float b = dot(r, mul(S, u));
float c = dot(u, mul(S, u));
// At least about a thousandth of the distance across, so distant splats cover a pixel instead of shimmering.
float least = dist * 0.0007;
a += least * least;
c += least * least;
float mid = 0.5 * (a + c);
float root = sqrt(max(mid * mid - (a * c - b * b), 0.0));
float l1 = mid + root;
float l2 = max(mid - root, 0.0);
float2 e1 = abs(b) > 1e-8 ? normalize(float2(b, l1 - a)) : (a >= c ? float2(1, 0) : float2(0, 1));
float3 ax1 = e1.x * r + e1.y * u;
float3 ax2 = cross(d, ax1);
float3 corner = centre + (Corner.x * ax1 * sqrt(l1) + Corner.y * ax2 * sqrt(l2)) * 3.0 * Scale;
return corner - Local;
)");

/**
 * The scene colour that Unreal's film tonemapper turns into this display colour: FilmToneMapInverse from TonemapCommon.ush
 * for the default film settings, so a splat shows the colour it was trained to show. Rgb is the vertex colour.
 */
const TCHAR* UntonemapHlsl = TEXT(R"(
const float3x3 SrgbToAp1 = float3x3(0.61319, 0.33951, 0.04737, 0.07021, 0.91634, 0.01345, 0.02062, 0.10957, 0.86961);
const float3x3 Ap1ToSrgb = float3x3(1.70505, -0.62179, -0.08326, -0.13026, 1.14080, -0.01055, -0.02400, -0.12897, 1.15297);
const float3 Ap1Luma = float3(0.2722287168, 0.6740817658, 0.0536895174);
// The rest of Unreal's post chain darkens shadows past what the film curve's inverse undoes. This lifts them back by a
// grey ramp measured through it (Unreal 5.8, default post process).
const float Lift[17] = {0.0, 0.2128, 0.2569, 0.2911, 0.3224, 0.3596, 0.4016, 0.4483, 0.5020, 0.5637, 0.6322, 0.6971, 0.7668, 0.8355, 0.9017, 0.9572, 1.0};
float3 c = saturate(Rgb.rgb) * 16.0;
int3 i = min(int3(c), 15);
c = lerp(float3(Lift[i.x], Lift[i.y], Lift[i.z]), float3(Lift[i.x + 1], Lift[i.y + 1], Lift[i.z + 1]), c - float3(i));
// Vertex colours reach the shader as the mesh stores them, sRGB encoded: decode to the linear value the tonemapper ends on.
c = lerp(pow((c + 0.055) / 1.055, 2.4), c / 12.92, step(c, 0.04045));
float3 w = max(0.0, mul(SrgbToAp1, c));
w = clamp(lerp(dot(w, Ap1Luma), w, 1.0 / 0.93), 1e-4, 1.0);
float3 toe = 0.374816 * pow(0.9 / min(w, 0.8) - 1.0, -0.588729);
float3 shoulder = 0.227986 * pow(1.56 / (1.04 - w) - 1.0, 1.02046);
float3 t = saturate((w - 0.35) / (0.45 - 0.35));
t = (3.0 - 2.0 * t) * t * t;
float3 linearColor = lerp(toe, shoulder, t);
linearColor = lerp(dot(linearColor, Ap1Luma), linearColor, 1.0 / 0.96);
return max(0.0, mul(Ap1ToSrgb, linearColor));
)");

/** Opacity of the Gaussian at the pixel: UV0 runs -1 to 1 across three standard deviations. */
const TCHAR* FalloffHlsl = TEXT(R"(
return saturate(Alpha * OpacityScale * exp(-4.5 * dot(Corner, Corner)));
)");

/**
 * MF_LilaGaussianSplat: WorldPositionOffset turns each quad of a splat mesh Lila sent into its splat's footprint facing the
 * camera; EmissiveColor is the splat's colour and OpacityMask its Gaussian falloff. For an unlit, masked material with
 * Dither Opacity Mask on, as M_LilaGaussianSplat is.
 */
void BuildFunction(UMaterialFunction* Function)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkSplat::BuildFunction);

	LilaLink::FFunctionGraph G(Function, TEXT("Lila Gaussian Splat: draws the splat meshes Lila sends. UV0 is the quad corner, UV1-3 the "
											  "splat's covariance and vertex colour its colour and opacity."));
	const TCHAR* Group = TEXT("Splats");
	UMaterialExpression* Scale = G.ScalarInput(TEXT("SplatScale"), 1.0f, Group, TEXT("Scales every splat's size."));
	UMaterialExpression* OpacityScale = G.ScalarInput(TEXT("OpacityScale"), 1.0f, Group, TEXT("Scales every splat's opacity."));
	UMaterialExpression* Brightness = G.ScalarInput(TEXT("Brightness"), 1.0f, Group, TEXT("Scales the colour."));

	auto* CameraWorld = G.New<UMaterialExpressionCameraPositionWS>(-1700);
	auto* Camera = G.New<UMaterialExpressionTransformPosition>(-1500);
	Camera->TransformSourceType = TRANSFORMPOSSOURCE_World;
	Camera->TransformType = TRANSFORMPOSSOURCE_Local;
	Camera->Input.Connect(0, CameraWorld);
	auto* Local = G.New<UMaterialExpressionLocalPosition>(-1500);
	Local->IncludedOffsets = EPositionIncludedOffsets::ExcludeOffsets;
	UMaterialExpression* Corner = TexCoord(G, 0);
	auto* Eps = G.New<UMaterialExpressionConstant3Vector>(-1500);
	Eps->Constant = FLinearColor(CornerOffset, CornerOffset, CornerOffset);
	const TPair<const TCHAR*, UMaterialExpression*> FootprintInputs[] = {{TEXT("Corner"), Corner}, {TEXT("C1"), TexCoord(G, 1)},
		{TEXT("C2"), TexCoord(G, 2)}, {TEXT("C3"), TexCoord(G, 3)}, {TEXT("Cam"), Camera}, {TEXT("Local"), Local}, {TEXT("Scale"), Scale},
		{TEXT("Eps"), Eps}};
	UMaterialExpressionCustom* Footprint =
		Custom(G, FString::Printf(TEXT("%s%d footprint"), VersionTag, Version), CMOT_Float3, FootprintHlsl, FootprintInputs);
	auto* Offset = G.New<UMaterialExpressionTransform>(-600);
	Offset->TransformSourceType = TRANSFORMSOURCE_Local;
	Offset->TransformType = TRANSFORM_World;
	Offset->Input.Connect(0, Footprint);
	G.Output(Offset, TEXT("WorldPositionOffset"), TEXT("Connect to World Position Offset."));

	UMaterialExpression* Match = G.ScalarInput(TEXT("MatchCapture"), 1.0f, Group,
		TEXT("1 shows the capture's colours as it was trained to look, whatever the exposure and tonemapper do. 0 lets the scene's "
			 "exposure and tonemapper act on them like any emissive."));
	auto* Vertex = G.New<UMaterialExpressionVertexColor>(-1500);
	const TPair<const TCHAR*, UMaterialExpression*> UntoneInputs[] = {{TEXT("Rgb"), Vertex}};
	UMaterialExpressionCustom* Untone = Custom(G, TEXT("Lila splat untonemap"), CMOT_Float3, UntonemapHlsl, UntoneInputs);
	// Eye Adaptation Inverse undoes the exposure. Its class isn't exported from Engine, so it is found and wired by name.
	UMaterialExpression* Unexpose = Untone;
	if (UClass* Inverse = FindObject<UClass>(nullptr, TEXT("/Script/Engine.MaterialExpressionEyeAdaptationInverse")))
	{
		UMaterialExpression* E = G.Make(Inverse, -700);
		if (FStructProperty* In = FindFProperty<FStructProperty>(Inverse, TEXT("LightValueInput")))
		{
			In->ContainerPtrToValuePtr<FExpressionInput>(E)->Connect(0, Untone);
			Unexpose = E;
		}
	}
	const TPair<const TCHAR*, UMaterialExpression*> ColorInputs[] = {
		{TEXT("Raw"), Vertex}, {TEXT("Matched"), Unexpose}, {TEXT("Match"), Match}, {TEXT("Brightness"), Brightness}};
	UMaterialExpressionCustom* Color =
		Custom(G, TEXT("Lila splat colour"), CMOT_Float3,
			TEXT(R"(float3 c = saturate(Raw.rgb);
float3 raw = lerp(pow((c + 0.055) / 1.055, 2.4), c / 12.92, step(c, 0.04045));
return lerp(raw, Matched, saturate(Match)) * Brightness;)"),
			ColorInputs);
	G.Output(Color, TEXT("EmissiveColor"), TEXT("Connect to Emissive Color on an unlit material."));

	const TPair<const TCHAR*, UMaterialExpression*> FalloffInputs[] = {{TEXT("Corner"), Corner}, {TEXT("OpacityScale"), OpacityScale}};
	UMaterialExpressionCustom* Falloff = Custom(G, TEXT("Lila splat falloff"), CMOT_Float1, FalloffHlsl, FalloffInputs);
	FCustomInput& AlphaIn = Falloff->Inputs.AddDefaulted_GetRef();
	AlphaIn.InputName = TEXT("Alpha");
	AlphaIn.Input.Connect(4, Vertex);
	G.Output(Falloff, TEXT("OpacityMask"), TEXT("Connect to Opacity Mask, with Dither Opacity Mask on."));
	G.Finish();
}

/** M_LilaGaussianSplat: the function on an unlit, masked, two-sided material whose opacity mask dithers, so no sorting is needed. */
void BuildMaterial(UMaterial* Material, UMaterialFunction* Function, TArray<FString>& Warnings)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkSplat::BuildMaterial);

	UMaterialExpressionMaterialFunctionCall* Call = LilaLink::ResetToFunctionCall(Material, Function);
	if (!LilaLink::ConnectFunctionOutputs(Call, {{TEXT("WorldPositionOffset"), MP_WorldPositionOffset}, {TEXT("EmissiveColor"), MP_EmissiveColor},
			{TEXT("OpacityMask"), MP_OpacityMask}}))
	{
		Warnings.Add(FString::Printf(TEXT("Could not wire %s into %s"), FunctionName, MaterialName));
	}
	Material->SetShadingModel(MSM_Unlit);
	Material->BlendMode = BLEND_Masked;
	Material->OpacityMaskClipValue = 0.5f;
	Material->DitherOpacityMask = true;
	// Forward renderers with MSAA (VR) cover by alpha instead of dithering.
	Material->bUseAlphaToCoverage = true;
	Material->TwoSided = true;
	Material->PostEditChange();
	Material->MarkPackageDirty();
	UMaterialEditingLibrary::RecompileMaterial(Material);
}

struct FSplatRecord
{
	float P[3];
	float Cov[6];
	uint32 Rgba;
};
static_assert(sizeof(FSplatRecord) == 40);

struct FTile
{
	int32 X = 0, Y = 0;
	FVector Origin = FVector::ZeroVector;
	TArray<TArray<FSplatRecord>> Lods;
};

bool ReadTiles(const FString& File, TArray<FTile>& Out, FString& Error)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkSplat::ReadTiles);

	TArray<uint8> Bytes;
	if (!FFileHelper::LoadFileToArray(Bytes, *File))
	{
		Error = TEXT("can't read ") + File;
		return false;
	}
	int64 At = 0;
	auto Take = [&](void* Dest, int64 Size) {
		if (At + Size > Bytes.Num())
		{
			return false;
		}
		FMemory::Memcpy(Dest, Bytes.GetData() + At, Size);
		At += Size;
		return true;
	};
	uint32 Header[3];
	if (!Take(Header, sizeof(Header)) || Header[0] != 0x4c50534cu || Header[1] != 1u)
	{
		Error = File + TEXT(" is not a Lila splat file this plugin can read. Rebuild LilaLink from Lila's ue/LilaLink");
		return false;
	}
	for (uint32 T = 0; T < Header[2]; ++T)
	{
		FTile& Tile = Out.AddDefaulted_GetRef();
		int32 Ids[2];
		double Origin[3];
		uint32 LodCount = 0;
		if (!Take(Ids, sizeof(Ids)) || !Take(Origin, sizeof(Origin)) || !Take(&LodCount, 4) || LodCount == 0 || LodCount > 8)
		{
			Error = File + TEXT(" is cut short");
			return false;
		}
		Tile.X = Ids[0];
		Tile.Y = Ids[1];
		Tile.Origin = FVector(Origin[0], Origin[1], Origin[2]);
		for (uint32 L = 0; L < LodCount; ++L)
		{
			uint32 Count = 0;
			if (!Take(&Count, 4))
			{
				Error = File + TEXT(" is cut short");
				return false;
			}
			TArray<FSplatRecord>& Lod = Tile.Lods.AddDefaulted_GetRef();
			Lod.SetNumUninitialized(int32(Count));
			if (!Take(Lod.GetData(), int64(Count) * int64(sizeof(FSplatRecord))))
			{
				Error = File + TEXT(" is cut short");
				return false;
			}
		}
	}
	return true;
}

/** Each splat as a quad: four corners a hair from its centre, the corner and covariance in UVs, the colour in vertex colour. */
void FillSplatMesh(FMeshDescription& Desc, const TArray<FSplatRecord>& Splats)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkSplat::FillSplatMesh);

	FStaticMeshAttributes Attributes(Desc);
	Attributes.Register();
	TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
	TVertexInstanceAttributesRef<FVector2f> Uvs = Attributes.GetVertexInstanceUVs();
	Uvs.SetNumChannels(4);
	TVertexInstanceAttributesRef<FVector4f> Colors = Attributes.GetVertexInstanceColors();
	TVertexInstanceAttributesRef<FVector3f> Normals = Attributes.GetVertexInstanceNormals();
	TVertexInstanceAttributesRef<FVector3f> Tangents = Attributes.GetVertexInstanceTangents();
	TVertexInstanceAttributesRef<float> Signs = Attributes.GetVertexInstanceBinormalSigns();
	const int32 N = Splats.Num();
	Desc.ReserveNewVertices(N * 4);
	Desc.ReserveNewVertexInstances(N * 4);
	Desc.ReserveNewTriangles(N * 2);
	Desc.ReserveNewEdges(N * 5);
	const FPolygonGroupID Group = Desc.CreatePolygonGroup();
	Attributes.GetPolygonGroupMaterialSlotNames()[Group] = TEXT("Splat");
	const FVector2f Corners[4] = {{-1.f, -1.f}, {1.f, -1.f}, {1.f, 1.f}, {-1.f, 1.f}};
	for (const FSplatRecord& S : Splats)
	{
		const FVector3f Centre(S.P[0], S.P[1], S.P[2]);
		const FColor Srgb(uint8(S.Rgba & 0xff), uint8((S.Rgba >> 8) & 0xff), uint8((S.Rgba >> 16) & 0xff), uint8(S.Rgba >> 24));
		FLinearColor Linear = FLinearColor::FromSRGBColor(Srgb);
		Linear.A = Srgb.A / 255.0f;
		FVertexInstanceID Ids[4];
		for (int32 K = 0; K < 4; ++K)
		{
			const FVertexID V = Desc.CreateVertex();
			Positions[V] = Centre + FVector3f(Corners[K].X, Corners[K].Y, 0.f) * CornerOffset;
			const FVertexInstanceID I = Desc.CreateVertexInstance(V);
			Uvs.Set(I, 0, Corners[K]);
			Uvs.Set(I, 1, FVector2f(S.Cov[0], S.Cov[1]));
			Uvs.Set(I, 2, FVector2f(S.Cov[2], S.Cov[3]));
			Uvs.Set(I, 3, FVector2f(S.Cov[4], S.Cov[5]));
			Colors[I] = FVector4f(Linear);
			Normals[I] = FVector3f::UpVector;
			Tangents[I] = FVector3f::ForwardVector;
			Signs[I] = 1.f;
			Ids[K] = I;
		}
		Desc.CreateTriangle(Group, {Ids[0], Ids[1], Ids[2]});
		Desc.CreateTriangle(Group, {Ids[0], Ids[2], Ids[3]});
	}
}

/** Three standard deviations of the widest splat: how far the material can move a corner past the mesh's own bounds. */
float Reach(const TArray<FSplatRecord>& Splats)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkSplat::Reach);

	float Largest = 0.f;
	for (const FSplatRecord& S : Splats)
	{
		Largest = FMath::Max(Largest, FMath::Max3(S.Cov[0], S.Cov[3], S.Cov[5]));
	}
	return 3.f * FMath::Sqrt(Largest) + 1.f;
}

UStaticMesh* FindOrCreateMesh(const FString& Folder, const FString& Name, TArray<FString>& Created)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkSplat::FindOrCreateMesh);

	if (UStaticMesh* Existing = LoadObject<UStaticMesh>(nullptr, *(Folder / Name + TEXT(".") + Name), nullptr, LOAD_NoWarn | LOAD_Quiet))
	{
		return Existing;
	}
	UPackage* Package = CreatePackage(*(Folder / Name));
	UStaticMesh* Mesh = NewObject<UStaticMesh>(Package, *Name, RF_Public | RF_Standalone | RF_Transactional);
	FAssetRegistryModule::AssetCreated(Mesh);
	Created.AddUnique(Mesh->GetPathName());
	return Mesh;
}

void BuildTileMesh(UStaticMesh* Mesh, const FTile& Tile, UMaterialInterface* Material)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkSplat::BuildTileMesh);

	Mesh->Modify();
	Mesh->SetNumSourceModels(Tile.Lods.Num());
	static const float ScreenSizes[] = {1.0f, 0.25f, 0.08f, 0.03f};
	float Extent = 0.f;
	for (int32 L = 0; L < Tile.Lods.Num(); ++L)
	{
		FStaticMeshSourceModel& Source = Mesh->GetSourceModel(L);
		Source.BuildSettings.bRecomputeNormals = false;
		Source.BuildSettings.bRecomputeTangents = false;
		Source.BuildSettings.bRemoveDegenerates = false;
		Source.BuildSettings.bUseFullPrecisionUVs = true;
		Source.BuildSettings.bGenerateLightmapUVs = false;
		Source.BuildSettings.bBuildReversedIndexBuffer = false;
		Source.ScreenSize.Default = ScreenSizes[FMath::Min(L, 3)];
		FMeshDescription* Desc = Mesh->CreateMeshDescription(L);
		FillSplatMesh(*Desc, Tile.Lods[L]);
		Mesh->CommitMeshDescription(L);
		Extent = FMath::Max(Extent, Reach(Tile.Lods[L]));
	}
	Mesh->SetAutoComputeLODScreenSize(false);
	FMeshNaniteSettings Nanite = Mesh->GetNaniteSettings();
	Nanite.bEnabled = false;
	Mesh->SetNaniteSettings(Nanite);
	Mesh->SetPositiveBoundsExtension(FVector(Extent));
	Mesh->SetNegativeBoundsExtension(FVector(Extent));
	Mesh->GetStaticMaterials().Reset();
	Mesh->GetStaticMaterials().Add(FStaticMaterial(Material, TEXT("Splat"), TEXT("Splat")));
	// The splats never collide: the collision actor does.
	Mesh->CreateBodySetup();
	Mesh->GetBodySetup()->CollisionTraceFlag = CTF_UseSimpleAsComplex;
	Mesh->GetBodySetup()->AggGeom.EmptyElements();
	Mesh->SetCustomizedCollision(true);
	Mesh->Build(true);
	Mesh->PostEditChange();
	Mesh->MarkPackageDirty();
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

/** The collision shapes as simple collision on a mesh whose own triangles show where they are in the editor. */
int32 BuildCollisionMesh(UStaticMesh* Mesh, const TArray<TSharedPtr<FJsonValue>>& Shapes, TArray<FString>& Warnings)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkSplat::BuildCollisionMesh);

	Mesh->Modify();
	Mesh->SetNumSourceModels(1);
	FMeshDescription* Desc = Mesh->CreateMeshDescription(0);
	FStaticMeshAttributes Attributes(*Desc);
	Attributes.Register();
	TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
	const FPolygonGroupID Group = Desc->CreatePolygonGroup();
	Attributes.GetPolygonGroupMaterialSlotNames()[Group] = TEXT("Collision");
	Mesh->CreateBodySetup();
	UBodySetup* Body = Mesh->GetBodySetup();
	Body->Modify();
	Body->AggGeom.EmptyElements();
	auto AddHull = [&](const TArray<FVector>& Points) {
		// The editor view of a shape: a fan over its points is enough to see it.
		TArray<FVertexInstanceID> Ids;
		for (const FVector& P : Points)
		{
			const FVertexID V = Desc->CreateVertex();
			Positions[V] = FVector3f(P);
			Ids.Add(Desc->CreateVertexInstance(V));
		}
		for (int32 K = 1; K + 1 < Ids.Num(); ++K)
		{
			Desc->CreateTriangle(Group, {Ids[0], Ids[K], Ids[K + 1]});
		}
	};
	int32 Count = 0;
	for (const TSharedPtr<FJsonValue>& V : Shapes)
	{
		const TSharedPtr<FJsonObject> S = V->AsObject();
		if (!S.IsValid())
		{
			continue;
		}
		if (S->GetBoolField(TEXT("box")))
		{
			FVector Center, X, Y, Z, Size;
			if (!ReadVector(S, TEXT("center"), Center) || !ReadVector(S, TEXT("x"), X) || !ReadVector(S, TEXT("y"), Y) || !ReadVector(S, TEXT("z"), Z) ||
				!ReadVector(S, TEXT("size"), Size))
			{
				Warnings.Add(TEXT("A collision box was missing a value and was skipped"));
				continue;
			}
			FKBoxElem Box(float(Size.X), float(Size.Y), float(Size.Z));
			Box.Center = Center;
			Box.Rotation = FMatrix(X.GetSafeNormal(), Y.GetSafeNormal(), Z.GetSafeNormal(), FVector::ZeroVector).Rotator();
			Body->AggGeom.BoxElems.Add(Box);
			TArray<FVector> Corners;
			for (int32 C = 0; C < 8; ++C)
			{
				Corners.Add(Center + X * Size.X * ((C & 1) ? 0.5 : -0.5) + Y * Size.Y * ((C & 2) ? 0.5 : -0.5) + Z * Size.Z * ((C & 4) ? 0.5 : -0.5));
			}
			// Two faces' worth of triangles per box mark it in the editor.
			AddHull({Corners[0], Corners[1], Corners[3], Corners[2]});
			AddHull({Corners[4], Corners[5], Corners[7], Corners[6]});
			++Count;
			continue;
		}
		const TArray<TSharedPtr<FJsonValue>>* Points = nullptr;
		if (!S->TryGetArrayField(TEXT("points"), Points) || Points->Num() < 4)
		{
			continue;
		}
		FKConvexElem Hull;
		for (const TSharedPtr<FJsonValue>& P : *Points)
		{
			const TArray<TSharedPtr<FJsonValue>>& A = P->AsArray();
			if (A.Num() >= 3)
			{
				Hull.VertexData.Add(FVector(A[0]->AsNumber(), A[1]->AsNumber(), A[2]->AsNumber()));
			}
		}
		Hull.UpdateElemBox();
		AddHull(Hull.VertexData);
		Body->AggGeom.ConvexElems.Add(MoveTemp(Hull));
		++Count;
	}
	Mesh->CommitMeshDescription(0);
	FStaticMeshSourceModel& Source = Mesh->GetSourceModel(0);
	Source.BuildSettings.bGenerateLightmapUVs = false;
	Source.BuildSettings.bRecomputeNormals = true;
	Body->CollisionTraceFlag = CTF_UseSimpleAsComplex;
	Mesh->SetCustomizedCollision(true);
	FMeshNaniteSettings Nanite = Mesh->GetNaniteSettings();
	Nanite.bEnabled = false;
	Mesh->SetNaniteSettings(Nanite);
	Mesh->Build(true);
	Body->InvalidatePhysicsData();
	Body->CreatePhysicsMeshes();
	Mesh->PostEditChange();
	Mesh->MarkPackageDirty();
	return Count;
}

AStaticMeshActor* PlaceActor(UWorld* World, const FString& ActorLabel, const FString& Group, UStaticMesh* Mesh, const FVector& Location)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkSplat::PlaceActor);

	AStaticMeshActor* Actor = nullptr;
	for (TActorIterator<AStaticMeshActor> It(World); It; ++It)
	{
		if (It->GetActorLabel() == ActorLabel)
		{
			Actor = *It;
			break;
		}
	}
	if (!Actor)
	{
		Actor = World->SpawnActor<AStaticMeshActor>(AStaticMeshActor::StaticClass(), FTransform(Location));
		Actor->SetActorLabel(ActorLabel);
	}
	Actor->Modify();
	Actor->SetActorLocation(Location);
	Actor->SetFolderPath(*(TEXT("Lila/") + Group));
	Actor->Tags.AddUnique(*(TEXT("LilaSplat:") + Group));
	UStaticMeshComponent* Component = Actor->GetStaticMeshComponent();
	Component->Modify();
	Component->SetMobility(EComponentMobility::Static);
	Component->SetStaticMesh(Mesh);
	return Actor;
}

FString TileId(int32 V)
{
	return V < 0 ? FString::Printf(TEXT("m%d"), -V) : FString::FromInt(V);
}

void ImportGaussianSplat(const TSharedPtr<FJsonObject>& Params, const FLilaLinkCallRef& Call)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkSplat::ImportGaussianSplat);

	FString File, Folder = TEXT("/Game/Lila/Splats"), Name, Label;
	if (!Params->TryGetStringField(TEXT("file"), File) || !FPaths::FileExists(File))
	{
		Call->Reply(nullptr, TEXT("importGaussianSplat: no file ") + File);
		return;
	}
	Params->TryGetStringField(TEXT("folder"), Folder);
	if (!Params->TryGetStringField(TEXT("name"), Name) || Name.IsEmpty())
	{
		Name = FPaths::GetBaseFilename(File);
	}
	if (!Params->TryGetStringField(TEXT("label"), Label) || Label.IsEmpty())
	{
		Label = Name;
	}
	UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	if (!World)
	{
		Call->Reply(nullptr, TEXT("importGaussianSplat: no level is open"));
		return;
	}
	Call->Progress(TEXT("reading the splats"));
	TArray<FTile> Tiles;
	FString Error;
	if (!ReadTiles(File, Tiles, Error))
	{
		Call->Reply(nullptr, TEXT("importGaussianSplat: ") + Error);
		return;
	}

	TArray<FString> Created, Warnings;
	const LilaLink::FMaterialPair Pair = LilaLink::FindOrCreateMaterialPair(LilaLink::MastersFolderPath(), FunctionName, MaterialName, Error);
	if (!Pair.Material)
	{
		Call->Reply(nullptr, TEXT("importGaussianSplat: ") + Error);
		return;
	}
	if (Pair.bCreated || VersionOf(Pair.Function) < Version)
	{
		BuildFunction(Pair.Function);
		BuildMaterial(Pair.Material, Pair.Function, Warnings);
		Created.AddUnique(Pair.Function->GetPathName());
		Created.AddUnique(Pair.Material->GetPathName());
	}

	FScopedTransaction Transaction(LOCTEXT("SendSplat", "Send Gaussian Splat"));
	TSet<FString> Placed;
	int64 SplatCount = 0;
	for (int32 T = 0; T < Tiles.Num(); ++T)
	{
		const FTile& Tile = Tiles[T];
		Call->Progress(FString::Printf(TEXT("building tile %d of %d"), T + 1, Tiles.Num()));
		const FString Suffix = TileId(Tile.X) + TEXT("_") + TileId(Tile.Y);
		UStaticMesh* Mesh = FindOrCreateMesh(Folder, TEXT("SM_") + Name + TEXT("_") + Suffix, Created);
		BuildTileMesh(Mesh, Tile, Pair.Material);
		Created.AddUnique(Mesh->GetPathName());
		AStaticMeshActor* Actor = PlaceActor(World, Label + TEXT("_") + Suffix, Label, Mesh, Tile.Origin);
		Actor->GetStaticMeshComponent()->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		Actor->GetStaticMeshComponent()->SetCastShadow(false);
		Placed.Add(Actor->GetActorLabel());
		SplatCount += Tile.Lods.Num() ? Tile.Lods[0].Num() : 0;
	}

	int32 ShapeCount = 0;
	const TArray<TSharedPtr<FJsonValue>>* Shapes = nullptr;
	if (Params->TryGetArrayField(TEXT("collision"), Shapes) && Shapes->Num() > 0)
	{
		Call->Progress(TEXT("building the collision"));
		FVector Origin = FVector::ZeroVector;
		ReadVector(Params, TEXT("collisionOrigin"), Origin);
		UStaticMesh* Mesh = FindOrCreateMesh(Folder, TEXT("SM_") + Name + TEXT("_Collision"), Created);
		ShapeCount = BuildCollisionMesh(Mesh, *Shapes, Warnings);
		Created.AddUnique(Mesh->GetPathName());
		AStaticMeshActor* Actor = PlaceActor(World, Label + TEXT("_Collision"), Label, Mesh, Origin);
		Actor->SetActorHiddenInGame(true);
		UStaticMeshComponent* Component = Actor->GetStaticMeshComponent();
		Component->SetCollisionProfileName(UCollisionProfile::BlockAll_ProfileName);
		Component->SetCastShadow(false);
		Placed.Add(Actor->GetActorLabel());
	}

	// Tiles (and collision) an earlier send placed that this one did not.
	const FName Tag(*(TEXT("LilaSplat:") + Label));
	TArray<AActor*> Stale;
	for (TActorIterator<AStaticMeshActor> It(World); It; ++It)
	{
		if (It->Tags.Contains(Tag) && !Placed.Contains(It->GetActorLabel()))
		{
			Stale.Add(*It);
		}
	}
	for (AActor* A : Stale)
	{
		World->EditorDestroyActor(A, true);
	}

	TArray<FString> SaveErrors;
	LilaLink::SaveAssetPaths(Created, SaveErrors);
	Warnings.Append(SaveErrors);
	UE_LOG(LogLilaLink, Log, TEXT("importGaussianSplat %s: %d tiles, %lld splats, %d collision shapes"), *Label, Tiles.Num(), SplatCount, ShapeCount);

	TSharedRef<FJsonObject> Out = MakeShared<FJsonObject>();
	Out->SetNumberField(TEXT("tiles"), Tiles.Num());
	Out->SetNumberField(TEXT("splats"), double(SplatCount));
	Out->SetNumberField(TEXT("collisionShapes"), ShapeCount);
	Out->SetNumberField(TEXT("removed"), Stale.Num());
	TArray<TSharedPtr<FJsonValue>> AssetList, WarningList;
	for (const FString& P : Created)
	{
		AssetList.Add(Str(P));
	}
	for (const FString& W : Warnings)
	{
		WarningList.Add(Str(W));
		UE_LOG(LogLilaLink, Warning, TEXT("importGaussianSplat: %s"), *W);
	}
	Out->SetArrayField(TEXT("assets"), AssetList);
	Out->SetArrayField(TEXT("warnings"), WarningList);
	Call->Reply(MakeShared<FJsonValueObject>(Out));
}
} // namespace

void LilaLink::AddSplatMethods(TMap<FString, FLilaLinkMethod>& Methods)
{
	Methods.Add(TEXT("importGaussianSplat"), &ImportGaussianSplat);
}

#undef LOCTEXT_NAMESPACE
