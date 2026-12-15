#include "LilaLinkInk.h"

#include "LilaLinkLog.h"
#include "LilaLinkMaterialFunction.h"
#include "LilaLinkMethods.h"

#include "AssetToolsModule.h"
#include "Components/PrimitiveComponent.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Editor.h"
#include "Engine/PostProcessVolume.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "Factories/MaterialInstanceConstantFactoryNew.h"
#include "HAL/IConsoleManager.h"
#include "IAssetTools.h"
#include "MaterialEditingLibrary.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionFunctionInput.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionSceneTexture.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialInstanceConstant.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "ScopedTransaction.h"

#define LOCTEXT_NAMESPACE "LilaLinkInk"

namespace LilaLink
{
namespace
{
// Lila's ink.slang in one post process pass: for each edge between neighbouring pixels within reach, whether it is an
// outline (against the sky), a contour (a depth jump the surface's own slope does not explain) or a crease (normals
// turning past CreaseAngle), and the distance to it, for an anti-aliased line of Width pixels.
const TCHAR* InkCode = TEXT(R"(
float2 uv = GetDefaultSceneTextureUV(Parameters, 14);
float2 texel = View.BufferSizeAndInvSize.zw;
float keep = (Depth.r + Normal.r + Stencil.r + Scene.r) * 0;
float creaseCos = cos(radians(CreaseAngle));
float pxPerCm = 0.5 * View.ViewSizeAndInvSize.y * View.ViewToClip[1][1];
int reach = clamp((int)ceil((WorldWidth > 0.5 ? MaxWidth : Width) * max(1, InnerWidth) * 0.5) + 1, 1, 6);
float sky = 1e7;
float best = 0;
float2 c = uv / texel;
for (int y = -reach; y <= reach; ++y)
{
    for (int x = -reach; x <= reach; ++x)
    {
        float2 a = uv + float2(x, y) * texel;
        for (int k = 0; k < 2; ++k)
        {
            float2 dir = k == 0 ? float2(1, 0) : float2(0, 1);
            float2 b = a + dir * texel;
            float da = SceneTextureLookup(a, 1, false).r, db = SceneTextureLookup(b, 1, false).r;
            bool ha = da < sky, hb = db < sky;
            if (!ha && !hb)
                continue;
            float2 owner = (!ha || (hb && db < da)) ? b : a;
            if (UseStencil > 0.5)
            {
                uint s = (uint)round(SceneTextureLookup(owner, 25, false).r);
                bool member = s == 0 ? DefaultMember > 0.5 : (s & (uint)StencilMask) != 0;
                if (!member)
                    continue;
            }
            float strength = 0;
            bool inner = false;
            if (!ha || !hb)
                strength = Outline;
            else
            {
                float pa = SceneTextureLookup(a - dir * texel, 1, false).r, pb = SceneTextureLookup(b + dir * texel, 1, false).r;
                float jump = min(abs(db - (2 * da - pa)), abs(da - (2 * db - pb))) / max(min(da, db), 1e-3);
                if (jump > ContourThreshold)
                    strength = Contour;
                else
                {
                    float3 na = normalize(SceneTextureLookup(a, 8, false).xyz), nb = normalize(SceneTextureLookup(b, 8, false).xyz);
                    if (dot(na, nb) < creaseCos)
                    {
                        strength = Crease;
                        inner = true;
                    }
                }
            }
            if (strength <= 0)
                continue;
            float w = Width;
            if (WorldWidth > 0.5)
                w = min(w * pxPerCm / max(!ha ? db : (!hb ? da : min(da, db)), 1), MaxWidth);
            w *= inner ? InnerWidth : 1;
            float2 along = k == 0 ? float2(0, 1) : float2(1, 0);
            float2 start = a / texel + dir * 0.5 - along * 0.5;
            float t = saturate(dot(c - start, along));
            float d = length(c - (start + along * t));
            best = max(best, saturate(w * 0.5 - d + 0.5) * strength);
        }
    }
}
float3 scene = SceneTextureLookup(uv, 14, false).rgb;
return lerp(scene, LineColor.rgb, best * Opacity) + keep;
)");

UMaterialExpression* SceneTexture(FFunctionGraph& G, ESceneTextureId Id)
{
	auto* T = G.New<UMaterialExpressionSceneTexture>(-1200);
	T->SceneTextureId = Id;
	return T;
}

void BuildInkFunction(UMaterialFunction* Function)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkInk::BuildInkFunction);

	FFunctionGraph G(Function, TEXT("Lila Ink: outlines, contours and creases from scene depth and normals, as Lila's Line Sets draw them. "
									"Use in a Post Process material (Scene Color After DOF)."));
	const TPair<const TCHAR*, UMaterialExpression*> Wires[] = {
		{TEXT("Width"), G.ScalarInput(TEXT("Width"), 0.5f, TEXT("Ink"), TEXT("Line width: cm with WorldWidth, else pixels."))},
		{TEXT("WorldWidth"), G.ScalarInput(TEXT("WorldWidth"), 1.0f, TEXT("Ink"), TEXT("1: Width is cm, so lines thin out with distance. 0: pixels."))},
		{TEXT("MaxWidth"), G.ScalarInput(TEXT("MaxWidth"), 6.0f, TEXT("Ink"), TEXT("WorldWidth lines: the widest they draw up close, pixels."))},
		{TEXT("InnerWidth"), G.ScalarInput(TEXT("InnerWidth"), 0.6f, TEXT("Ink"), TEXT("Width of crease lines, as a fraction of Width."))},
		{TEXT("Outline"), G.ScalarInput(TEXT("Outline"), 1.0f, TEXT("Ink"), TEXT("1 draws lines against the sky."))},
		{TEXT("Contour"), G.ScalarInput(TEXT("Contour"), 1.0f, TEXT("Ink"), TEXT("1 draws lines where a surface passes in front of another."))},
		{TEXT("Crease"), G.ScalarInput(TEXT("Crease"), 1.0f, TEXT("Ink"), TEXT("1 draws lines where the surface folds past CreaseAngle."))},
		{TEXT("CreaseAngle"), G.ScalarInput(TEXT("CreaseAngle"), 50.0f, TEXT("Ink"), TEXT("Fold, degrees, that draws a crease."))},
		{TEXT("ContourThreshold"), G.ScalarInput(TEXT("ContourThreshold"), 0.04f, TEXT("Ink"),
			TEXT("Depth gap that draws a contour, as a fraction of distance. Lower finds more."))},
		{TEXT("LineColor"), G.VectorInput(TEXT("LineColor"), FLinearColor(0.01f, 0.01f, 0.01f), TEXT("Ink"), TEXT("Line colour."))},
		{TEXT("Opacity"), G.ScalarInput(TEXT("Opacity"), 1.0f, TEXT("Ink"), TEXT("How much the lines cover."))},
		{TEXT("UseStencil"), G.ScalarInput(TEXT("UseStencil"), 0.0f, TEXT("Ink Objects"),
			TEXT("1 draws only on objects whose custom stencil has a bit of StencilMask (Lila sets it on objects in Line Sets with include lists)."))},
		{TEXT("StencilMask"), G.ScalarInput(TEXT("StencilMask"), 127.0f, TEXT("Ink Objects"), TEXT("Stencil bits of this Line Set."))},
		{TEXT("DefaultMember"), G.ScalarInput(TEXT("DefaultMember"), 1.0f, TEXT("Ink Objects"), TEXT("1 draws on objects with stencil 0."))},
		{TEXT("Depth"), SceneTexture(G, PPI_SceneDepth)},
		{TEXT("Normal"), SceneTexture(G, PPI_WorldNormal)},
		{TEXT("Stencil"), SceneTexture(G, PPI_CustomStencil)},
		{TEXT("Scene"), SceneTexture(G, PPI_PostProcessInput0)},
	};
	auto* Ink = G.New<UMaterialExpressionCustom>(-300);
	Ink->Description = TEXT("Lila Ink");
	Ink->Code = InkCode;
	Ink->OutputType = CMOT_Float3;
	Ink->Inputs.Reset();
	for (const TPair<const TCHAR*, UMaterialExpression*>& W : Wires)
	{
		Ink->Inputs.AddDefaulted_GetRef().InputName = W.Key;
	}
	for (const TPair<const TCHAR*, UMaterialExpression*>& W : Wires)
	{
		UMaterialEditingLibrary::ConnectMaterialExpressions(W.Value, TEXT(""), Ink, W.Key);
	}
	G.Output(Ink, TEXT("Color"), TEXT("The scene with its lines: connect to Emissive Color of a Post Process material."));
	G.Finish();
}

void BuildInkMaterial(UMaterial* Material, UMaterialFunction* Function, TArray<FString>& OutWarnings)
{
	UMaterialExpressionMaterialFunctionCall* Call = ResetToFunctionCall(Material, Function);
	Material->MaterialDomain = MD_PostProcess;
	Material->BlendableLocation = BL_SceneColorAfterDOF;
	if (!ConnectFunctionOutputs(Call, {{TEXT("Color"), MP_EmissiveColor}}))
	{
		OutWarnings.Add(TEXT("Could not wire MF_LilaInk's output into ") + Material->GetName());
	}
	Material->PostEditChange();
	Material->MarkPackageDirty();
}

/** A function made before an input it needs now existed, so a project that has one gets it rebuilt. */
bool IsOutdated(const UMaterialFunction* Function)
{
	for (UMaterialExpression* E : Function->GetExpressions())
	{
		if (const auto* Input = Cast<UMaterialExpressionFunctionInput>(E); Input && Input->InputName == TEXT("WorldWidth"))
		{
			return false;
		}
	}
	return true;
}

FMaterialPair InkMaterials(bool bRebuild, TArray<FString>& OutCreated, TArray<FString>& OutWarnings)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkInk::InkMaterials);

	FString Error;
	FMaterialPair Pair = FindOrCreateMaterialPair(MastersFolderPath(), TEXT("MF_LilaInk"), TEXT("M_LilaInk"), Error);
	if (!Pair.Material)
	{
		OutWarnings.Add(Error);
		return Pair;
	}
	if (!Pair.bCreated && !bRebuild && !IsOutdated(Pair.Function))
	{
		return Pair;
	}
	OutCreated.AddUnique(Pair.Function->GetPathName());
	OutCreated.AddUnique(Pair.Material->GetPathName());
	BuildInkFunction(Pair.Function);
	BuildInkMaterial(Pair.Material, Pair.Function, OutWarnings);
	return Pair;
}

/**
 * The parent material for Line Set Index: M_LilaInk for the first, M_LilaInk_2 and on for the rest. Unreal blends post
 * process instances of one parent into a single set of parameters, so each Line Set needs a parent of its own.
 */
UMaterial* InkMaterialFor(int32 Index, const FMaterialPair& First, bool bRebuild, TArray<FString>& OutCreated, TArray<FString>& OutWarnings)
{
	if (Index == 0)
	{
		return First.Material;
	}
	bool bCreated = false;
	UMaterial* Material = FindOrCreateMaterial(MastersFolderPath(), FString::Printf(TEXT("M_LilaInk_%d"), Index + 1), bCreated);
	if (Material && (bCreated || bRebuild || First.bCreated))
	{
		BuildInkMaterial(Material, First.Function, OutWarnings);
		OutCreated.AddUnique(Material->GetPathName());
	}
	return Material;
}

TSharedPtr<FJsonValue> InkStrings(const TArray<FString>& List)
{
	TArray<TSharedPtr<FJsonValue>> Out;
	for (const FString& S : List)
	{
		Out.Add(MakeShared<FJsonValueString>(S));
	}
	return MakeShared<FJsonValueArray>(Out);
}

float InkNum(const TSharedPtr<FJsonObject>& O, const TCHAR* Key, double Fallback)
{
	double V = Fallback;
	O->TryGetNumberField(Key, V);
	return float(V);
}

FLinearColor InkColor(const TSharedPtr<FJsonObject>& O, const TCHAR* Key, const FLinearColor& Fallback)
{
	const TArray<TSharedPtr<FJsonValue>>* A = nullptr;
	if (!O->TryGetArrayField(Key, A) || A->Num() < 3)
	{
		return Fallback;
	}
	return FLinearColor(float((*A)[0]->AsNumber()), float((*A)[1]->AsNumber()), float((*A)[2]->AsNumber()));
}

UMaterialInstanceConstant* InkInstance(UMaterial* Parent, const FString& Folder, const FString& Name, TArray<FString>& OutCreated)
{
	const FString Path = Folder + TEXT("/") + Name + TEXT(".") + Name;
	UMaterialInstanceConstant* Instance = LoadObject<UMaterialInstanceConstant>(nullptr, *Path, nullptr, LOAD_NoWarn | LOAD_Quiet);
	if (!Instance)
	{
		UMaterialInstanceConstantFactoryNew* Factory = NewObject<UMaterialInstanceConstantFactoryNew>(GetTransientPackage());
		Factory->InitialParent = Parent;
		Instance = Cast<UMaterialInstanceConstant>(FAssetToolsModule::GetModule().Get().CreateAsset(Name, Folder, UMaterialInstanceConstant::StaticClass(), Factory));
	}
	if (Instance)
	{
		OutCreated.AddUnique(Instance->GetPathName());
	}
	return Instance;
}

/** The unbound post process volume carrying the Line Sets, made when the level has none labelled LilaInk. */
APostProcessVolume* InkVolume(UWorld* World)
{
	for (TActorIterator<APostProcessVolume> It(World); It; ++It)
	{
		if (It->GetActorLabel() == TEXT("LilaInk"))
		{
			return *It;
		}
	}
	APostProcessVolume* Volume = World->SpawnActor<APostProcessVolume>();
	if (Volume)
	{
		Volume->SetActorLabel(TEXT("LilaInk"));
		Volume->bUnbound = true;
	}
	return Volume;
}

TSharedPtr<FJsonValue> SetInk(const TSharedPtr<FJsonObject>& Params, FString& OutError)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkInk::SetInk);

	UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	if (!World)
	{
		OutError = TEXT("setInk: no level is open");
		return nullptr;
	}
	TArray<FString> Created, Warnings;
	const FMaterialPair Pair = InkMaterials(false, Created, Warnings);
	if (!Pair.Material)
	{
		OutError = TEXT("setInk: no M_LilaInk: ") + FString::Join(Warnings, TEXT("; "));
		return nullptr;
	}
	FString Folder = TEXT("/Game/Lila/Ink");
	Params->TryGetStringField(TEXT("folder"), Folder);

	const FScopedTransaction Transaction(LOCTEXT("SetInk", "Lila Ink"));
	APostProcessVolume* Volume = InkVolume(World);
	if (!Volume)
	{
		OutError = TEXT("setInk: could not place a post process volume");
		return nullptr;
	}
	Volume->Modify();
	Volume->Settings.WeightedBlendables.Array.Reset();
	TArray<FString> Instances;
	const TArray<TSharedPtr<FJsonValue>>* Sets = nullptr;
	if (Params->TryGetArrayField(TEXT("sets"), Sets))
	{
		for (const TSharedPtr<FJsonValue>& V : *Sets)
		{
			const TSharedPtr<FJsonObject> S = V->AsObject();
			if (!S)
			{
				continue;
			}
			FString Name = TEXT("LineSet");
			S->TryGetStringField(TEXT("name"), Name);
			UMaterial* Parent = InkMaterialFor(Instances.Num(), Pair, false, Created, Warnings);
			UMaterialInstanceConstant* Instance = Parent ? InkInstance(Parent, Folder, TEXT("MI_LilaInk_") + Name, Created) : nullptr;
			if (Instance && Instance->Parent != Parent)
			{
				Instance->SetParentEditorOnly(Parent);
			}
			if (!Instance)
			{
				Warnings.Add(TEXT("could not create MI_LilaInk_") + Name);
				continue;
			}
			const auto Scalar = [&](const TCHAR* Param, const TCHAR* Key, double Fallback) {
				Instance->SetScalarParameterValueEditorOnly(FMaterialParameterInfo(Param), InkNum(S, Key, Fallback));
			};
			Scalar(TEXT("Width"), TEXT("width"), 0.5);
			Scalar(TEXT("WorldWidth"), TEXT("worldWidth"), 1.0);
			Scalar(TEXT("MaxWidth"), TEXT("maxWidth"), 6.0);
			Scalar(TEXT("InnerWidth"), TEXT("innerWidth"), 0.6);
			Scalar(TEXT("Outline"), TEXT("outline"), 1.0);
			Scalar(TEXT("Contour"), TEXT("contour"), 1.0);
			Scalar(TEXT("Crease"), TEXT("crease"), 1.0);
			Scalar(TEXT("CreaseAngle"), TEXT("creaseAngle"), 50.0);
			Scalar(TEXT("ContourThreshold"), TEXT("contourThreshold"), 0.04);
			Scalar(TEXT("Opacity"), TEXT("opacity"), 1.0);
			Scalar(TEXT("UseStencil"), TEXT("useStencil"), 0.0);
			Scalar(TEXT("StencilMask"), TEXT("stencilMask"), 127.0);
			Scalar(TEXT("DefaultMember"), TEXT("defaultMember"), 1.0);
			Instance->SetVectorParameterValueEditorOnly(FMaterialParameterInfo(TEXT("LineColor")), InkColor(S, TEXT("color"), FLinearColor(0.01f, 0.01f, 0.01f)));
			Instance->PostEditChange();
			Instance->MarkPackageDirty();
			Volume->Settings.WeightedBlendables.Array.Add(FWeightedBlendable(1.0f, Instance));
			Instances.Add(Instance->GetPathName());
		}
	}
	Volume->PostEditChange();

	int32 Objects = 0;
	TMap<FName, int32> Stencils;
	const TArray<TSharedPtr<FJsonValue>>* List = nullptr;
	if (Params->TryGetArrayField(TEXT("objects"), List))
	{
		for (const TSharedPtr<FJsonValue>& V : *List)
		{
			const TSharedPtr<FJsonObject> O = V->AsObject();
			FString Id;
			if (O && O->TryGetStringField(TEXT("id"), Id))
			{
				Stencils.Add(FName(*(TEXT("LilaNode:") + Id)), int32(InkNum(O, TEXT("stencil"), 0.0)));
			}
		}
	}
	if (Stencils.Num() > 0)
	{
		for (TActorIterator<AActor> It(World); It; ++It)
		{
			for (const FName& Tag : It->Tags)
			{
				const int32* Stencil = Stencils.Find(Tag);
				if (!Stencil)
				{
					continue;
				}
				TArray<UPrimitiveComponent*> Primitives;
				It->GetComponents(Primitives);
				for (UPrimitiveComponent* P : Primitives)
				{
					P->Modify();
					P->SetRenderCustomDepth(true);
					P->SetCustomDepthStencilValue(*Stencil);
				}
				++Objects;
				break;
			}
		}
		static IConsoleVariable* CustomDepth = IConsoleManager::Get().FindConsoleVariable(TEXT("r.CustomDepth"));
		if (CustomDepth && CustomDepth->GetInt() != 3)
		{
			Warnings.Add(TEXT("Line Sets with include lists need Project Settings > Rendering > Custom Depth-Stencil Pass set to Enabled with Stencil"));
		}
	}

	TArray<FString> SaveErrors;
	SaveAssetPaths(Created, SaveErrors);
	Warnings.Append(SaveErrors);
	for (const FString& W : Warnings)
	{
		UE_LOG(LogLilaLink, Warning, TEXT("setInk: %s"), *W);
	}
	TSharedRef<FJsonObject> Out = MakeShared<FJsonObject>();
	Out->SetStringField(TEXT("volume"), Volume->GetActorLabel());
	Out->SetField(TEXT("instances"), InkStrings(Instances));
	Out->SetNumberField(TEXT("objects"), Objects);
	Out->SetField(TEXT("warnings"), InkStrings(Warnings));
	return MakeShared<FJsonValueObject>(Out);
}

TSharedPtr<FJsonValue> InkMaterialsMethod(const TSharedPtr<FJsonObject>& Params, FString& OutError)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkInk::InkMaterialsMethod);

	bool bRegenerate = false;
	Params->TryGetBoolField(TEXT("regenerate"), bRegenerate);
	TArray<FString> Created, Warnings;
	const FMaterialPair Pair = InkMaterials(bRegenerate, Created, Warnings);
	TArray<FString> SaveErrors;
	SaveAssetPaths(Created, SaveErrors);
	Warnings.Append(SaveErrors);
	TSharedRef<FJsonObject> Out = MakeShared<FJsonObject>();
	Out->SetStringField(TEXT("function"), Pair.Function ? Pair.Function->GetPathName() : FString());
	Out->SetStringField(TEXT("material"), Pair.Material ? Pair.Material->GetPathName() : FString());
	Out->SetField(TEXT("created"), InkStrings(Created));
	Out->SetField(TEXT("warnings"), InkStrings(Warnings));
	return MakeShared<FJsonValueObject>(Out);
}
} // namespace

void AddInkMethods(TMap<FString, FLilaLinkMethod>& Methods)
{
	Methods.Add(TEXT("setInk"), Sync(&SetInk));
	Methods.Add(TEXT("inkMaterials"), Sync(&InkMaterialsMethod));
}
} // namespace LilaLink

#undef LOCTEXT_NAMESPACE
