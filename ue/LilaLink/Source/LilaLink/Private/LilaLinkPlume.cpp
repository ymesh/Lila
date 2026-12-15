#include "LilaLinkPlume.h"

#include "LilaLinkLog.h"
#include "LilaLinkMaterialFunction.h"
#include "LilaLinkMethods.h"
#include "LilaPlumeVolume.h"

#include "AssetImportTask.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetToolsModule.h"
#include "Components/HeterogeneousVolumeComponent.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Editor.h"
#include "EditorFramework/AssetImportData.h"
#include "Engine/Texture2D.h"
#include "Engine/Texture2DArray.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "Factories/MaterialInstanceConstantFactoryNew.h"
#include "HAL/IConsoleManager.h"
#include "IAssetTools.h"
#include "ImageCore.h"
#include "ImageUtils.h"
#include "MaterialEditingLibrary.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpressionBlackBody.h"
#include "Materials/MaterialExpressionCameraPositionWS.h"
#include "Materials/MaterialExpressionCameraVectorWS.h"
#include "Materials/MaterialExpressionCollectionParameter.h"
#include "Materials/MaterialExpressionComponentMask.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionConstant4Vector.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionDepthFade.h"
#include "Materials/MaterialExpressionDistance.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionNormalize.h"
#include "Materials/MaterialExpressionParticleColor.h"
#include "Materials/MaterialExpressionParticleRandom.h"
#include "Materials/MaterialExpressionParticleRelativeTime.h"
#include "Materials/MaterialExpressionPixelDepth.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionSceneDepth.h"
#include "Materials/MaterialExpressionSparseVolumeTextureSample.h"
#include "Materials/MaterialExpressionTextureCoordinate.h"
#include "Materials/MaterialExpressionTextureObjectParameter.h"
#include "Materials/MaterialExpressionTime.h"
#include "Materials/MaterialExpressionTransform.h"
#include "Materials/MaterialExpressionTransformPosition.h"
#include "Materials/MaterialExpressionTwoSidedSign.h"
#include "Materials/MaterialExpressionVectorParameter.h"
#include "Materials/MaterialExpressionWorldPosition.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialParameterCollection.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "NiagaraEditorUtilities.h"
#include "NiagaraEmitter.h"
#include "NiagaraScript.h"
#include "NiagaraSpriteRendererProperties.h"
#include "NiagaraSystem.h"
#include "NiagaraSystemFactoryNew.h"
#include "OpenVDBImportOptions.h"
#include "RenderUtils.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "ScopedTransaction.h"
#include "SparseVolumeTexture/SparseVolumeTexture.h"
#include "SparseVolumeTextureFactory.h"
#include "UObject/StrongObjectPtr.h"

#define LOCTEXT_NAMESPACE "LilaLinkPlume"

namespace LilaLink
{
namespace
{
constexpr int32 PlumeVersion = 1;
const TCHAR* PlumeTag = TEXT("Lila Plume v");
constexpr int32 MotionVersion = 4;
const TCHAR* MotionTag = TEXT("Lila Flipbook Motion v");
constexpr int32 BoxVersion = 1;
const TCHAR* BoxTag = TEXT("Lila Plume Box v");
const TCHAR* DefaultFolder = TEXT("/Game/Lila/Plume");

double Num(const TSharedPtr<FJsonObject>& O, const TCHAR* Key, double Fallback)
{
	double V = Fallback;
	O->TryGetNumberField(Key, V);
	return V;
}

bool ReadVec(const TArray<TSharedPtr<FJsonValue>>* A, FVector& Out)
{
	if (!A || A->Num() < 3)
	{
		return false;
	}
	Out = FVector((*A)[0]->AsNumber(), (*A)[1]->AsNumber(), (*A)[2]->AsNumber());
	return true;
}

bool ReadVec(const TSharedPtr<FJsonObject>& O, const TCHAR* Key, FVector& Out)
{
	const TArray<TSharedPtr<FJsonValue>>* A = nullptr;
	return O->TryGetArrayField(Key, A) && ReadVec(A, Out);
}

FLinearColor Color(const TSharedPtr<FJsonObject>& O, const TCHAR* Key, const FLinearColor& Fallback)
{
	FVector V;
	return ReadVec(O, Key, V) ? FLinearColor(float(V.X), float(V.Y), float(V.Z)) : Fallback;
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

template <class T> T* AssetAt(const FString& Folder, const FString& Name)
{
	return LoadObject<T>(nullptr, *(Folder / Name + TEXT(".") + Name), nullptr, LOAD_NoWarn | LOAD_Quiet);
}

UMaterialInstanceConstant* InstanceOf(UMaterialInterface* Parent, const FString& Folder, const FString& Name)
{
	UMaterialInstanceConstant* Instance = AssetAt<UMaterialInstanceConstant>(Folder, Name);
	if (!Instance)
	{
		UMaterialInstanceConstantFactoryNew* Factory = NewObject<UMaterialInstanceConstantFactoryNew>(GetTransientPackage());
		Factory->InitialParent = Parent;
		Instance = Cast<UMaterialInstanceConstant>(FAssetToolsModule::GetModule().Get().CreateAsset(Name, Folder, UMaterialInstanceConstant::StaticClass(), Factory));
	}
	else if (Instance->Parent != Parent)
	{
		Instance->SetParentEditorOnly(Parent);
	}
	return Instance;
}

int32 VersionOf(const UMaterialFunction* Function, const TCHAR* Tag)
{
	for (UMaterialExpression* E : Function->GetExpressions())
	{
		if (const UMaterialExpressionCustom* C = Cast<UMaterialExpressionCustom>(E); C && C->Description.StartsWith(Tag))
		{
			return FCString::Atoi(*C->Description.RightChop(FCString::Strlen(Tag)));
		}
	}
	return 0;
}

FCustomOutput ExtraOutput(const TCHAR* Name, ECustomMaterialOutputType Type)
{
	FCustomOutput O;
	O.OutputName = Name;
	O.OutputType = Type;
	return O;
}

UMaterialExpressionCustom* CustomNode(FFunctionGraph& G, ECustomMaterialOutputType Type, const TCHAR* Code,
	std::initializer_list<TPair<const TCHAR*, UMaterialExpression*>> Wires, int32 X, std::initializer_list<FCustomOutput> Extra = {})
{
	auto* E = G.New<UMaterialExpressionCustom>(X);
	E->Code = Code;
	E->OutputType = Type;
	E->Inputs.Reset();
	for (const TPair<const TCHAR*, UMaterialExpression*>& W : Wires)
	{
		FCustomInput& In = E->Inputs.AddDefaulted_GetRef();
		In.InputName = W.Key;
		In.Input.Connect(0, W.Value);
	}
	E->AdditionalOutputs = TArray<FCustomOutput>(Extra);
	E->RebuildOutputs();
	return E;
}

/**
 * MF_LilaPlume: Lila's smoke and fire in Unreal's Volume domain terms. Attributes is a plume texture's sample: density,
 * flame and temperature. Heat h (the flame, or the temperature over TemperatureRange) gives off
 * FireTint * FireIntensity * blackbody(h * FireTemperature) * h^4.
 */
void BuildPlumeFunction(UMaterialFunction* Function)
{
	FFunctionGraph G(Function, TEXT("Lila Plume: smoke and fire from Lila as the Albedo, Extinction and Emissive a Volume-domain material takes, for "
									"Heterogeneous Volumes. Sample the plume's Sparse Volume Texture into Attributes."));
	const TCHAR* Smoke = TEXT("Smoke");
	const TCHAR* Fire = TEXT("Fire");
	auto* Zero = G.New<UMaterialExpressionConstant4Vector>(-1500);
	Zero->Constant = FLinearColor(0.0f, 0.0f, 0.0f, 0.0f);
	UMaterialExpression* Attributes = G.Input(TEXT("Attributes"), FunctionInput_Vector4, Zero, TEXT("The plume texture's Attributes A: R density, G flame, B temperature."));
	UMaterialExpression* Scale = G.ScalarInput(TEXT("DensityScale"), 0.01f, Smoke, TEXT("Extinction per cm at density 1."));
	UMaterialExpression* Voxel = G.ScalarInput(TEXT("VoxelSize"), 1.0f, Smoke, TEXT("A voxel's size in cm: Heterogeneous Volumes march in voxels, not cm."));
	UMaterialExpression* Scatter = G.VectorInput(TEXT("ScatterColor"), FLinearColor(0.8f, 0.8f, 0.8f), Smoke, TEXT("Light scattered, per unit of density."));
	UMaterialExpression* Absorb = G.VectorInput(TEXT("AbsorptionColor"), FLinearColor::Black, Smoke, TEXT("Light absorbed, per unit of density."));
	UMaterialExpression* Source = G.ScalarInput(TEXT("FireSource"), 0.0f, Fire, TEXT("0 burns by the flame channel, 1 by the temperature channel."));
	UMaterialExpression* Range = G.ScalarInput(TEXT("TemperatureRange"), 1.0f, Fire, TEXT("The temperature that is full heat, when FireSource is 1."));
	UMaterialExpression* Intensity = G.ScalarInput(TEXT("FireIntensity"), 1.0f, Fire, TEXT("Light given off per cm at full heat."));
	UMaterialExpression* Kelvin = G.ScalarInput(TEXT("FireTemperature"), 1800.0f, Fire, TEXT("Kelvin at full heat."));
	UMaterialExpression* Tint = G.VectorInput(TEXT("FireTint"), FLinearColor::White, Fire, TEXT("Multiplies the fire's colour."));

	UMaterialExpressionCustom* Heat = CustomNode(G, CMOT_Float1, TEXT("return saturate(Source > 0.5 ? Attr.b / max(Range, 1e-5) : Attr.g);"),
		{{TEXT("Attr"), Attributes}, {TEXT("Source"), Source}, {TEXT("Range"), Range}}, -900);
	Heat->Description = FString::Printf(TEXT("%s%d"), PlumeTag, PlumeVersion);
	UMaterialExpressionCustom* HeatKelvin = CustomNode(G, CMOT_Float1, TEXT("return H * T;"), {{TEXT("H"), Heat}, {TEXT("T"), Kelvin}}, -650);
	auto* BlackBody = G.New<UMaterialExpressionBlackBody>(-400);
	BlackBody->Temp.Connect(0, HeatKelvin);
	// BlackBody carries (0.0004 * h * T)^4; dividing by (0.0004 * T)^4 leaves its colour times h^4.
	UMaterialExpressionCustom* Emissive = CustomNode(G, CMOT_Float3, TEXT("return Voxel * Tint * Intensity * Body / pow(0.0004 * max(T, 1.0), 4.0);"),
		{{TEXT("Voxel"), Voxel}, {TEXT("Tint"), Tint}, {TEXT("Intensity"), Intensity}, {TEXT("Body"), BlackBody}, {TEXT("T"), Kelvin}}, -150);
	UMaterialExpressionCustom* Albedo = CustomNode(G, CMOT_Float3, TEXT("return S / max(S + A, 1e-5);"), {{TEXT("S"), Scatter}, {TEXT("A"), Absorb}}, -400);
	UMaterialExpressionCustom* Extinction = CustomNode(G, CMOT_Float3, TEXT("return max(Attr.r, 0.0) * K * Voxel * (S + A);"),
		{{TEXT("Attr"), Attributes}, {TEXT("K"), Scale}, {TEXT("Voxel"), Voxel}, {TEXT("S"), Scatter}, {TEXT("A"), Absorb}}, -400);
	G.Output(Albedo, TEXT("Albedo"), TEXT("To Base Color."));
	G.Output(Extinction, TEXT("Extinction"), TEXT("To Subsurface Color (a Volume-domain material's extinction)."));
	G.Output(Emissive, TEXT("Emissive"), TEXT("To Emissive Color."));
	G.Finish();
}

/** M_LilaPlume: Volume domain for Heterogeneous Volumes, the Plume texture parameter sampled into MF_LilaPlume. */
void BuildPlumeMaterial(UMaterial* Material, UMaterialFunction* Function, USparseVolumeTexture* Default, TArray<FString>& OutWarnings)
{
	Material->MaterialDomain = MD_Volume;
	Material->SetUsageByFlag(MATUSAGE_HeterogeneousVolumes, true);
	Material->BlendMode = BLEND_Additive;
	// Unlit would drop the extinction.
	Material->SetShadingModel(MSM_DefaultLit);
	UMaterialExpressionMaterialFunctionCall* Call = ResetToFunctionCall(Material, Function);
	if (!ConnectFunctionOutputs(Call, {{TEXT("Albedo"), MP_BaseColor}, {TEXT("Extinction"), MP_SubsurfaceColor}, {TEXT("Emissive"), MP_EmissiveColor}}))
	{
		OutWarnings.Add(TEXT("Could not wire MF_LilaPlume's outputs into M_LilaPlume"));
	}
	auto* Grid = Cast<UMaterialExpressionSparseVolumeTextureSampleParameter>(
		UMaterialEditingLibrary::CreateMaterialExpression(Material, UMaterialExpressionSparseVolumeTextureSampleParameter::StaticClass(), -900, -200));
	Grid->ParameterName = TEXT("Plume");
	Grid->SparseVolumeTexture = Default;
	if (!UMaterialEditingLibrary::ConnectMaterialExpressions(Grid, TEXT(""), Call, TEXT("Attributes")))
	{
		OutWarnings.Add(TEXT("Could not wire the plume texture into MF_LilaPlume"));
	}
	Material->PostEditChange();
	Material->MarkPackageDirty();
}

USparseVolumeTexture* MasterTexture(const UMaterial* Material)
{
	for (UMaterialExpression* E : Material->GetExpressions())
	{
		if (const auto* P = Cast<UMaterialExpressionSparseVolumeTextureSampleParameter>(E))
		{
			return P->SparseVolumeTexture;
		}
	}
	return nullptr;
}

FMaterialPair PlumeMaterials(USparseVolumeTexture* Default, TArray<FString>& OutCreated, TArray<FString>& OutWarnings)
{
	FString Error;
	const FMaterialPair Pair = FindOrCreateMaterialPair(MastersFolderPath(), TEXT("MF_LilaPlume"), TEXT("M_LilaPlume"), Error);
	if (!Pair.Material)
	{
		OutWarnings.Add(Error);
		return Pair;
	}
	USparseVolumeTexture* Current = MasterTexture(Pair.Material);
	if (Pair.bCreated || VersionOf(Pair.Function, PlumeTag) < PlumeVersion || !Current)
	{
		BuildPlumeFunction(Pair.Function);
		BuildPlumeMaterial(Pair.Material, Pair.Function, Current ? Current : Default, OutWarnings);
		OutCreated.AddUnique(Pair.Function->GetPathName());
		OutCreated.AddUnique(Pair.Material->GetPathName());
	}
	return Pair;
}

struct FPlumeImport
{
	UAnimatedSparseVolumeTexture* Texture = nullptr;
	/** Lowest voxel of the sequence's active bounds: where the texture starts in the grid. */
	FVector BoundsMin = FVector::ZeroVector;
	TSharedRef<FJsonObject> Channels = MakeShared<FJsonObject>();
};

bool ImportSequence(const TArray<FString>& Files, const FString& Folder, const FString& AssetName, const TSharedPtr<FJsonObject>& Grids,
	FPlumeImport& Out, TArray<FString>& OutWarnings, FString& OutError)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkPlume::ImportSequence);

	TStrongObjectPtr<UOpenVDBImportOptionsObject> Options(NewObject<UOpenVDBImportOptionsObject>(GetTransientPackage()));
	FOpenVDBPreviewData& Preview = Options->PreviewData;
	if (!LoadOpenVDBPreviewData(Files[0], &Preview))
	{
		OutError = TEXT("placePlume: cannot read ") + Files[0];
		return false;
	}
	Preview.LoadedFile.Empty();
	Preview.SequenceFilenames = Files;
	FOpenVDBImportOptions& Import = Preview.DefaultImportOptions;
	Import.bIsSequence = true;
	for (FOpenVDBSparseVolumeAttributesDesc& A : Import.Attributes)
	{
		A.Format = ESparseVolumeAttributesFormat::Float16;
		for (FOpenVDBSparseVolumeComponentMapping& M : A.Mappings)
		{
			M = FOpenVDBSparseVolumeComponentMapping();
		}
	}
	struct FSlot
	{
		const TCHAR* Key;
		const TCHAR* Grid;
		const TCHAR* Channel;
	};
	const FSlot Slots[] = {{TEXT("density"), TEXT("density"), TEXT("A.R")}, {TEXT("flame"), TEXT("flames"), TEXT("A.G")},
		{TEXT("temperature"), TEXT("temperature"), TEXT("A.B")}};
	const FOpenVDBGridInfo* First = nullptr;
	for (int32 K = 0; K < 3; ++K)
	{
		const FSlot& S = Slots[K];
		FString Wanted = S.Grid;
		if (Grids)
		{
			Grids->TryGetStringField(S.Key, Wanted);
		}
		const FOpenVDBGridInfo* Found = Preview.GridInfo.FindByPredicate(
			[&Wanted](const FOpenVDBGridInfo& G) { return G.Name == Wanted && G.NumComponents == 1 && G.Type != EOpenVDBGridType::Unknown; });
		if (!Found)
		{
			OutWarnings.Add(FString::Printf(TEXT("%s has no %s grid named %s"), *Files[0], S.Key, *Wanted));
			continue;
		}
		Import.Attributes[0].Mappings[K].SourceGridIndex = int32(Found->Index);
		Import.Attributes[0].Mappings[K].SourceComponentIndex = 0;
		Out.Channels->SetStringField(S.Key, S.Channel);
		First = First ? First : Found;
	}
	if (!First)
	{
		OutError = TEXT("placePlume: none of the named grids are in ") + Files[0];
		return false;
	}
	const FTransform GridTransform = First->Transform;

	TStrongObjectPtr<UAssetImportTask> Task(NewObject<UAssetImportTask>(GetTransientPackage()));
	Task->Filename = Files[0];
	Task->bAutomated = true;
	Task->Options = Options.Get();
	TStrongObjectPtr<USparseVolumeTextureFactory> Factory(NewObject<USparseVolumeTextureFactory>(GetTransientPackage()));
	Factory->SetAssetImportTask(Task.Get());

	const FString PackageName = Folder / AssetName;
	UObject* Existing = AssetAt<UObject>(Folder, AssetName);
	if (Existing && !Existing->IsA<UAnimatedSparseVolumeTexture>())
	{
		OutError = FString::Printf(TEXT("placePlume: %s exists and is no animated Sparse Volume Texture"), *Existing->GetPathName());
		return false;
	}
	if (UAnimatedSparseVolumeTexture* Old = Cast<UAnimatedSparseVolumeTexture>(Existing))
	{
		Old->AssetImportData->UpdateFilenameOnly(Files[0]);
		if (Factory->Reimport(Old) != EReimportResult::Succeeded)
		{
			OutError = TEXT("placePlume: Unreal could not reimport ") + PackageName + TEXT("; see the editor log");
			return false;
		}
		Out.Texture = AssetAt<UAnimatedSparseVolumeTexture>(Folder, AssetName);
	}
	else
	{
		UPackage* Package = CreatePackage(*PackageName);
		bool bCancelled = false;
		// The factory names the asset after the file it is given; the frames come from the options, so this one is never read.
		const FString Alias = FPaths::GetPath(Files[0]) / AssetName + TEXT("_0000.vdb");
		Out.Texture = Cast<UAnimatedSparseVolumeTexture>(Factory->FactoryCreateFile(UAnimatedSparseVolumeTexture::StaticClass(), Package, FName(*AssetName),
			RF_Public | RF_Standalone | RF_Transactional, Alias, nullptr, GWarn, bCancelled));
		if (Out.Texture)
		{
			Out.Texture->AssetImportData->UpdateFilenameOnly(Files[0]);
			FAssetRegistryModule::AssetCreated(Out.Texture);
		}
	}
	if (!Out.Texture)
	{
		OutError = TEXT("placePlume: Unreal made no animated Sparse Volume Texture from ") + Files[0] + TEXT("; see the editor log");
		return false;
	}
	// Hands the frames to the streaming manager; until then the texture samples as empty.
	Out.Texture->PostEditChange();
	Out.Texture->MarkPackageDirty();
	// The frame transform is the grid's, moved to the lowest active voxel.
	const FVector Offset = Out.Texture->GetFrameTransform().GetTranslation() - GridTransform.GetTranslation();
	const FVector Scale = GridTransform.GetScale3D();
	for (int32 K = 0; K < 3; ++K)
	{
		Out.BoundsMin[K] = FMath::IsNearlyZero(Scale[K]) ? 0.0 : FMath::RoundToDouble(Offset[K] / Scale[K]);
	}
	return true;
}

FString HeterogeneousVolumesBlocked();
UMaterialParameterCollection* PlumeLightCollection(TArray<FString>& OutCreated);

TSharedPtr<FJsonValue> PlacePlume(const TSharedPtr<FJsonObject>& Params, FString& OutError)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkPlume::PlacePlume);

	TArray<FString> Files;
	FString Name;
	Params->TryGetStringArrayField(TEXT("files"), Files);
	if (Files.IsEmpty() || !Params->TryGetStringField(TEXT("name"), Name))
	{
		OutError = TEXT("placePlume: give files and name");
		return nullptr;
	}
	for (FString& File : Files)
	{
		FPaths::NormalizeFilename(File);
		if (!FPaths::FileExists(File))
		{
			OutError = TEXT("placePlume: no file ") + File;
			return nullptr;
		}
	}
	FString Folder, Label = Name, FireGrid = TEXT("flames");
	if (!Params->TryGetStringField(TEXT("folder"), Folder) || Folder.IsEmpty())
	{
		Folder = DefaultFolder;
	}
	Params->TryGetStringField(TEXT("label"), Label);
	Params->TryGetStringField(TEXT("fireGrid"), FireGrid);
	FVector Centre, Resolution;
	const TArray<TSharedPtr<FJsonValue>>* Axes = nullptr;
	FMatrix GridToWorld = FMatrix::Identity;
	bool bPlaced = ReadVec(Params, TEXT("centre"), Centre) && ReadVec(Params, TEXT("resolution"), Resolution)
		&& Params->TryGetArrayField(TEXT("axes"), Axes) && Axes->Num() == 3;
	for (int32 K = 0; bPlaced && K < 3; ++K)
	{
		FVector Axis = FVector::ZeroVector;
		const TArray<TSharedPtr<FJsonValue>>* Values = nullptr;
		bPlaced = (*Axes)[K]->TryGetArray(Values) && ReadVec(Values, Axis);
		GridToWorld.SetAxis(K, Axis);
	}
	if (!bPlaced)
	{
		OutError = TEXT("placePlume: give centre, resolution and three axes");
		return nullptr;
	}
	UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	if (!World)
	{
		OutError = TEXT("placePlume: no level is open");
		return nullptr;
	}

	TArray<FString> Created, Warnings;
	const TSharedPtr<FJsonObject>* Grids = nullptr;
	Params->TryGetObjectField(TEXT("grids"), Grids);
	FPlumeImport Import;
	if (!ImportSequence(Files, Folder, TEXT("SVT_") + Name, Grids ? *Grids : nullptr, Import, Warnings, OutError))
	{
		return nullptr;
	}
	Created.AddUnique(Import.Texture->GetPathName());
	const FMaterialPair Pair = PlumeMaterials(Import.Texture, Created, Warnings);
	UMaterialInstanceConstant* Instance = Pair.Material ? InstanceOf(Pair.Material, Folder, TEXT("MI_") + Name) : nullptr;
	if (!Instance)
	{
		OutError = TEXT("placePlume: no material for the plume: ") + FString::Join(Warnings, TEXT("; "));
		return nullptr;
	}
	auto Scalar = [&](const TCHAR* Parameter, double Value) {
		Instance->SetScalarParameterValueEditorOnly(FMaterialParameterInfo(Parameter), float(Value));
	};
	auto Vector = [&](const TCHAR* Parameter, const FLinearColor& Value) {
		Instance->SetVectorParameterValueEditorOnly(FMaterialParameterInfo(Parameter), Value);
	};
	Instance->SetSparseVolumeTextureParameterValueEditorOnly(FMaterialParameterInfo(TEXT("Plume")), Import.Texture);
	Scalar(TEXT("DensityScale"), Num(Params, TEXT("densityScale"), 0.01));
	Scalar(TEXT("VoxelSize"), FMath::Pow(FMath::Abs(GridToWorld.RotDeterminant()), 1.0 / 3.0));
	Vector(TEXT("ScatterColor"), Color(Params, TEXT("scatterColor"), FLinearColor(0.8f, 0.8f, 0.8f)));
	Vector(TEXT("AbsorptionColor"), Color(Params, TEXT("absorptionColor"), FLinearColor::Black));
	Scalar(TEXT("FireSource"), FireGrid == TEXT("temperature") ? 1.0 : 0.0);
	Scalar(TEXT("FireIntensity"), Num(Params, TEXT("fireIntensity"), 1.0));
	Scalar(TEXT("FireTemperature"), Num(Params, TEXT("fireTemperature"), 1800.0));
	Vector(TEXT("FireTint"), Color(Params, TEXT("fireTint"), FLinearColor::White));
	Scalar(TEXT("TemperatureRange"), Num(Params, TEXT("temperatureRange"), 1.0));
	Instance->PostEditChange();
	Instance->MarkPackageDirty();
	Created.AddUnique(Instance->GetPathName());
	// Blocked, the component neither draws nor advances its frame.
	if (const FString Blocked = HeterogeneousVolumesBlocked(); !Blocked.IsEmpty())
	{
		Warnings.Add(TEXT("The volume will not draw or play: ") + Blocked + TEXT(". Send it as a box instead"));
	}
	if (Num(Params, TEXT("anisotropy"), 0.0) != 0.0)
	{
		Warnings.Add(TEXT("Heterogeneous Volumes scatter evenly in every direction, so anisotropy is not applied"));
	}

	const FScopedTransaction Transaction(LOCTEXT("PlacePlume", "Lila Plume"));
	AHeterogeneousVolume* Actor = nullptr;
	for (TActorIterator<AHeterogeneousVolume> It(World); It; ++It)
	{
		if (It->GetActorLabel() == Label)
		{
			Actor = *It;
			break;
		}
	}
	if (!Actor)
	{
		Actor = World->SpawnActor<AHeterogeneousVolume>();
		if (Actor)
		{
			Actor->SetActorLabel(Label);
		}
	}
	UHeterogeneousVolumeComponent* C = Actor ? Actor->FindComponentByClass<UHeterogeneousVolumeComponent>() : nullptr;
	if (!C)
	{
		OutError = TEXT("placePlume: the level took no HeterogeneousVolume");
		return nullptr;
	}
	Actor->Modify();
	C->Modify();
	// The component applies the texture's frame transform before the actor's, so the actor's divides it out.
	const FTransform Frame = Import.Texture->GetFrameTransform();
	GridToWorld.SetOrigin(Centre + FVector(GridToWorld.TransformVector(Import.BoundsMin - Resolution * 0.5)));
	Actor->SetActorTransform(FTransform(Frame.ToMatrixWithScale().Inverse() * GridToWorld));
	C->bPivotAtCentroid = false;
	C->SetMaterial(0, Instance);
	C->StartFrame = 0.0f;
	C->EndFrame = float(Import.Texture->GetNumFrames() - 1);
	C->Frame = 0.0f;
	C->FrameRate = float(Num(Params, TEXT("frameRate"), 24.0));
	C->bPlaying = true;
	C->bLooping = true;
	C->FrameTransform = Frame;
	C->VolumeResolution = Import.Texture->GetVolumeResolution();
	C->UpdateBounds();
	C->MarkRenderStateDirty();

	TArray<FString> SaveErrors;
	SaveAssetPaths(Created, SaveErrors);
	Warnings.Append(SaveErrors);
	for (const FString& W : Warnings)
	{
		UE_LOG(LogLilaLink, Warning, TEXT("placePlume: %s"), *W);
	}
	TSharedRef<FJsonObject> Out = MakeShared<FJsonObject>();
	Out->SetStringField(TEXT("actor"), Actor->GetActorLabel());
	Out->SetStringField(TEXT("texture"), Import.Texture->GetPathName());
	Out->SetStringField(TEXT("material"), Instance->GetPathName());
	Out->SetNumberField(TEXT("frames"), Import.Texture->GetNumFrames());
	Out->SetNumberField(TEXT("startFrame"), Num(Params, TEXT("startFrame"), 0.0));
	Out->SetObjectField(TEXT("channels"), Import.Channels);
	Out->SetField(TEXT("warnings"), Strings(Warnings));
	return MakeShared<FJsonValueObject>(Out);
}

UTexture2D* SmallTexture(const TCHAR* Name, uint8 Level, uint8 Alpha, bool bSrgb, TArray<FString>& OutCreated)
{
	const FString Folder = MastersFolderPath();
	if (UTexture2D* Existing = AssetAt<UTexture2D>(Folder, Name))
	{
		return Existing;
	}
	UPackage* Package = CreatePackage(*(Folder / Name));
	UTexture2D* Texture = NewObject<UTexture2D>(Package, Name, RF_Public | RF_Standalone | RF_Transactional);
	TArray<uint8> Pixels;
	Pixels.Init(Level, 4 * 4 * 4);
	for (int32 K = 3; K < Pixels.Num(); K += 4)
	{
		Pixels[K] = Alpha;
	}
	Texture->Source.Init(4, 4, 1, 1, TSF_BGRA8, Pixels.GetData());
	Texture->SRGB = bSrgb;
	Texture->CompressionSettings = bSrgb ? TC_Default : TC_VectorDisplacementmap;
	Texture->PostEditChange();
	FAssetRegistryModule::AssetCreated(Texture);
	Package->MarkPackageDirty();
	OutCreated.AddUnique(Texture->GetPathName());
	return Texture;
}

UTexture2D* ImportSheet(const FString& File, const FString& Folder, const FString& Name, bool bSrgb, TArray<FString>& OutCreated, FString& OutError)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkPlume::ImportSheet);

	FImage Image;
	if (!FImageUtils::LoadImage(*File, Image))
	{
		OutError = TEXT("plumeFlipbook: could not read ") + File;
		return nullptr;
	}
	const bool bFloat = ERawImageFormat::IsHDR(Image.Format);
	if (bSrgb && bFloat)
	{
		Image.ChangeFormat(ERawImageFormat::BGRA8, EGammaSpace::sRGB);
	}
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
	Texture->SRGB = bSrgb;
	Texture->CompressionSettings = bSrgb ? TC_Default : bFloat ? TC_HDR : TC_VectorDisplacementmap;
	Texture->LODGroup = TEXTUREGROUP_Effects;
	Texture->AddressX = TA_Clamp;
	Texture->AddressY = TA_Clamp;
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
	OutCreated.AddUnique(Texture->GetPathName());
	return Texture;
}

/**
 * MF_LilaFlipbookMotion: plays a Lila plume sheet with motion vector blending. Each frame is pushed along its own motion
 * before the crossfade, so smoke flows between frames instead of ghosting.
 */
void BuildMotionFunction(UMaterialFunction* Function, UTexture* Black, UTexture* Grey)
{
	FFunctionGraph G(Function, TEXT("Lila Flipbook Motion: plays a flipbook sheet from Lila (frames left to right, then top to bottom) with motion vector "
									"blending. Set Columns, Rows, Frames and MotionScale to what the export reported."));
	const TCHAR* Sheets = TEXT("Sheets");
	const TCHAR* Play = TEXT("Flipbook");
	UMaterialExpression* ColorTex = G.TextureInput(TEXT("ColorSheet"), Black, SAMPLERTYPE_Color, Sheets, TEXT("Lit colour, straight alpha."));
	UMaterialExpression* EmissiveTex = G.TextureInput(TEXT("EmissiveSheet"), Black, SAMPLERTYPE_Color, Sheets, TEXT("Fire colour."));
	UMaterialExpression* NormalTex = G.TextureInput(TEXT("NormalSheet"), Grey, SAMPLERTYPE_LinearColor, Sheets, TEXT("View normals, 0.5 flat."));
	UMaterialExpression* MotionTex = G.TextureInput(TEXT("MotionSheet"), Grey, SAMPLERTYPE_LinearColor, Sheets, TEXT("Motion to the next frame, 0.5 still."));
	UMaterialExpression* LightATex = G.TextureInput(TEXT("LightASheet"), Black, SAMPLERTYPE_Color, Sheets,
		TEXT("Six-way light: R lit from the right, G from above, B from the front (the camera's side), A coverage."));
	UMaterialExpression* LightBTex = G.TextureInput(TEXT("LightBSheet"), Black, SAMPLERTYPE_Color, Sheets,
		TEXT("Six-way light: R lit from the left, G from below, B from behind."));
	UMaterialExpression* Columns = G.ScalarInput(TEXT("Columns"), 8.0f, Play, TEXT("Frames per row of the sheet."));
	UMaterialExpression* Rows = G.ScalarInput(TEXT("Rows"), 8.0f, Play, TEXT("Rows of the sheet."));
	UMaterialExpression* Frames = G.ScalarInput(TEXT("Frames"), 0.0f, Play, TEXT("Frames that play; 0 plays every cell."));
	UMaterialExpression* Fps = G.ScalarInput(TEXT("FPS"), 30.0f, Play, TEXT("Frames per second, when Phase is below 0."));
	UMaterialExpression* Phase = G.ScalarInput(TEXT("Phase"), -1.0f, Play, TEXT("0 to 1 plays the sheet once. Below 0 loops over time at FPS."));
	UMaterialExpression* Motion = G.ScalarInput(TEXT("MotionScale"), 0.0f, Play, TEXT("The motion sheet's scale, in cells; 0 crossfades without motion."));
	UMaterialExpression* Glow = G.ScalarInput(TEXT("EmissiveIntensity"), 1.0f, Play, TEXT("Multiplies the emissive sheet."));
	auto* UV0 = G.New<UMaterialExpressionTextureCoordinate>(-1600);
	UMaterialExpression* Uvs = G.Input(TEXT("UVs"), FunctionInput_Vector2, UV0, TEXT("UVs of one frame, 0 to 1; UV channel 0 when unconnected."));
	UMaterialExpression* Clock = G.Make(UMaterialExpressionTime::StaticClass(), -1600);
	UMaterialExpression* Time = G.Input(TEXT("Time"), FunctionInput_Scalar, Clock, TEXT("Seconds. The game's time when unconnected."));

	const TCHAR* Code = TEXT(R"(
float fbCount = max(Frames > 0.5 ? Frames : Columns * Rows, 1.0);
bool fbOnce = Phase >= 0.0;
float fbPos = fbOnce ? saturate(Phase) * (fbCount - 1.0) : Time * Fps;
float fbA = floor(fbPos);
float fbT = fbPos - fbA;
float fbB = fbA + 1.0;
if (fbOnce)
{
    fbB = min(fbB, fbCount - 1.0);
}
else
{
    fbA = fmod(fmod(fbA, fbCount) + fbCount, fbCount);
    fbB = fmod(fmod(fbB, fbCount) + fbCount, fbCount);
}
float2 fbCell = 1.0 / max(float2(Columns, Rows), 1.0);
float2 fbUv = saturate(UV);
float2 fbDx = ddx(UV) * fbCell;
float2 fbDy = ddy(UV) * fbCell;
float2 fbOrgA = float2(fmod(fbA, Columns), floor(fbA / Columns));
float2 fbOrgB = float2(fmod(fbB, Columns), floor(fbB / Columns));
float2 fbMvA = (Texture2DSampleGrad(MotionTex, MotionTexSampler, (fbOrgA + fbUv) * fbCell, fbDx, fbDy).rg * 2.0 - 1.0) * Motion;
float2 fbMvB = (Texture2DSampleGrad(MotionTex, MotionTexSampler, (fbOrgB + fbUv) * fbCell, fbDx, fbDy).rg * 2.0 - 1.0) * Motion;
float2 fbUvA = (fbOrgA + saturate(fbUv - fbMvA * fbT)) * fbCell;
float2 fbUvB = (fbOrgB + saturate(fbUv + fbMvB * (1.0 - fbT))) * fbCell;
EmissiveOut = lerp(Texture2DSampleGrad(EmissiveTex, EmissiveTexSampler, fbUvA, fbDx, fbDy).rgb,
    Texture2DSampleGrad(EmissiveTex, EmissiveTexSampler, fbUvB, fbDx, fbDy).rgb, fbT) * Glow;
float3 fbN = lerp(Texture2DSampleGrad(NormalTex, NormalTexSampler, fbUvA, fbDx, fbDy).rgb,
    Texture2DSampleGrad(NormalTex, NormalTexSampler, fbUvB, fbDx, fbDy).rgb, fbT) * 2.0 - 1.0;
NormalOut = dot(fbN, fbN) > 1e-3 ? normalize(fbN) : float3(0.0, 0.0, 1.0);
LightAOut = lerp(Texture2DSampleGrad(LightATex, LightATexSampler, fbUvA, fbDx, fbDy),
    Texture2DSampleGrad(LightATex, LightATexSampler, fbUvB, fbDx, fbDy), fbT);
LightBOut = lerp(Texture2DSampleGrad(LightBTex, LightBTexSampler, fbUvA, fbDx, fbDy).rgb,
    Texture2DSampleGrad(LightBTex, LightBTexSampler, fbUvB, fbDx, fbDy).rgb, fbT);
return lerp(Texture2DSampleGrad(ColorTex, ColorTexSampler, fbUvA, fbDx, fbDy),
    Texture2DSampleGrad(ColorTex, ColorTexSampler, fbUvB, fbDx, fbDy), fbT);
)");
	UMaterialExpressionCustom* Blend = CustomNode(G, CMOT_Float4, Code,
		{{TEXT("ColorTex"), ColorTex}, {TEXT("EmissiveTex"), EmissiveTex}, {TEXT("NormalTex"), NormalTex}, {TEXT("MotionTex"), MotionTex},
			{TEXT("LightATex"), LightATex}, {TEXT("LightBTex"), LightBTex}, {TEXT("UV"), Uvs},
			{TEXT("Time"), Time}, {TEXT("Phase"), Phase}, {TEXT("Columns"), Columns}, {TEXT("Rows"), Rows}, {TEXT("Frames"), Frames}, {TEXT("Fps"), Fps},
			{TEXT("Motion"), Motion}, {TEXT("Glow"), Glow}},
		-600, {ExtraOutput(TEXT("EmissiveOut"), CMOT_Float3), ExtraOutput(TEXT("NormalOut"), CMOT_Float3), ExtraOutput(TEXT("LightAOut"), CMOT_Float4),
				  ExtraOutput(TEXT("LightBOut"), CMOT_Float3)});
	Blend->Description = FString::Printf(TEXT("%s%d"), MotionTag, MotionVersion);
	auto* Rgb = G.New<UMaterialExpressionComponentMask>(-150);
	Rgb->R = Rgb->G = Rgb->B = true;
	Rgb->A = false;
	Rgb->Input.Connect(0, Blend);
	auto* Alpha = G.New<UMaterialExpressionComponentMask>(-150);
	Alpha->R = Alpha->G = Alpha->B = false;
	Alpha->A = true;
	Alpha->Input.Connect(0, Blend);
	G.Output(Rgb, TEXT("Color"), TEXT("The frame's colour."));
	G.Output(Alpha, TEXT("Alpha"), TEXT("The frame's coverage: to Opacity."));
	G.Output(Blend, TEXT("Emissive"), TEXT("The frame's fire."), 1);
	G.Output(Blend, TEXT("Normal"), TEXT("The frame's normal."), 2);
	G.Output(Blend, TEXT("LightA"), TEXT("The frame's six-way light from the right, above and front, and its coverage."), 3);
	G.Output(Blend, TEXT("LightB"), TEXT("The frame's six-way light from the left, below and behind."), 4);
	G.Finish();
}

/**
 * M_LilaPlumeFlipbook: unlit premultiplied sprites lit in the material from MPC_LilaPlumeLight through the six-way sheets
 * (SixWay 1), else showing the lit colour sheet. Particle relative time plays the sheet once over the particle's life;
 * with Layers above 1 the particles of one effect each mirror or shrink the sheet a little and share its opacity.
 */
void BuildFlipbookMaterial(UMaterial* Material, UMaterialFunction* Function, UMaterialParameterCollection* Light, TArray<FString>& OutWarnings)
{
	Material->MaterialDomain = MD_Surface;
	// Premultiplied: a flame with no smoke around it has no opacity and must still add its light.
	Material->BlendMode = BLEND_AlphaComposite;
	Material->SetShadingModel(MSM_Unlit);
	Material->SetUsageByFlag(MATUSAGE_NiagaraSprites, true);
	UMaterialExpressionMaterialFunctionCall* Call = ResetToFunctionCall(Material, Function);
	auto Make = [Material](UClass* Class, int32 X, int32 Y) { return UMaterialEditingLibrary::CreateMaterialExpression(Material, Class, X, Y); };
	bool bWired = true;
	auto Connect = [&bWired](UMaterialExpression* From, const TCHAR* Output, UMaterialExpression* To, const TCHAR* Input) {
		bWired &= UMaterialEditingLibrary::ConnectMaterialExpressions(From, Output, To, Input);
	};
	auto Scalar = [&Make](const TCHAR* Name, float Value, int32 Y) {
		auto* P = Cast<UMaterialExpressionScalarParameter>(Make(UMaterialExpressionScalarParameter::StaticClass(), -1200, Y));
		P->ParameterName = Name;
		P->DefaultValue = Value;
		return P;
	};
	auto Collection = [&Make, Light](const TCHAR* Name, int32 Y) {
		auto* P = Cast<UMaterialExpressionCollectionParameter>(Make(UMaterialExpressionCollectionParameter::StaticClass(), -1200, Y));
		P->Collection = Light;
		P->ParameterName = Name;
		P->ParameterId = Light->GetParameterId(Name);
		return P;
	};
	auto Custom = [&Make](const TCHAR* Code, ECustomMaterialOutputType Type, std::initializer_list<const TCHAR*> Inputs,
					  std::initializer_list<FCustomOutput> Extra, int32 X, int32 Y) {
		auto* C = Cast<UMaterialExpressionCustom>(Make(UMaterialExpressionCustom::StaticClass(), X, Y));
		C->Code = Code;
		C->OutputType = Type;
		C->Inputs.Reset();
		for (const TCHAR* Input : Inputs)
		{
			C->Inputs.AddDefaulted_GetRef().InputName = Input;
		}
		C->AdditionalOutputs = TArray<FCustomOutput>(Extra);
		C->RebuildOutputs();
		return C;
	};

	UMaterialExpression* Layers = Scalar(TEXT("Layers"), 1.0f, 600);
	UMaterialExpression* Random = Make(UMaterialExpressionParticleRandom::StaticClass(), -1200, -300);
	// Layers mirror the sheet or shrink it towards its bottom centre, so they differ while the base stays put and up stays up.
	UMaterialExpressionCustom* Spin = Custom(TEXT(R"(
MirrorOut = 1.0;
if (Layers <= 1.0)
    return UV;
MirrorOut = frac(R * 7.31) < 0.5 ? -1.0 : 1.0;
float s = lerp(saturate(Smallest), 1.0, frac(R * 13.7));
float2 d = (UV - float2(0.5, 1.0)) / max(s, 0.05);
return float2(0.5 + d.x * MirrorOut, 1.0 + d.y);
)"),
		CMOT_Float2, {TEXT("UV"), TEXT("R"), TEXT("Smallest"), TEXT("Layers")}, {ExtraOutput(TEXT("MirrorOut"), CMOT_Float1)}, -900, -300);
	Connect(Make(UMaterialExpressionTextureCoordinate::StaticClass(), -1200, -400), TEXT(""), Spin, TEXT("UV"));
	Connect(Random, TEXT(""), Spin, TEXT("R"));
	Connect(Scalar(TEXT("LayerScale"), 0.85f, -200), TEXT(""), Spin, TEXT("Smallest"));
	Connect(Layers, TEXT(""), Spin, TEXT("Layers"));
	Connect(Spin, TEXT("return"), Call, TEXT("UVs"));
	Connect(Make(UMaterialExpressionParticleRelativeTime::StaticClass(), -900, 0), TEXT(""), Call, TEXT("Phase"));

	auto* LightView = Cast<UMaterialExpressionTransform>(Make(UMaterialExpressionTransform::StaticClass(), -900, 300));
	LightView->TransformSourceType = TRANSFORMSOURCE_World;
	LightView->TransformType = TRANSFORM_View;
	Connect(Collection(TEXT("LightDirection"), 300), TEXT(""), LightView, TEXT(""));
	auto* Right = Cast<UMaterialExpressionConstant3Vector>(Make(UMaterialExpressionConstant3Vector::StaticClass(), -1200, 400));
	Right->Constant = FLinearColor(1.0f, 0.0f, 0.0f);
	auto* RightView = Cast<UMaterialExpressionTransform>(Make(UMaterialExpressionTransform::StaticClass(), -900, 400));
	RightView->TransformSourceType = TRANSFORMSOURCE_Tangent;
	RightView->TransformType = TRANSFORM_View;
	Connect(Right, TEXT(""), RightView, TEXT(""));

	UMaterialExpression* Particle = Make(UMaterialExpressionParticleColor::StaticClass(), -300, 200);
	UMaterialExpressionCustom* Shade = Custom(TEXT(R"(
float a = saturate(A * PA * F);
// Layers stacked over each other reach the coverage one sprite would have.
float k = Layers > 1.0 ? (1.0 - pow(1.0 - min(a, 0.999), 1.0 / Layers)) / max(a, 1e-4) : 1.0;
float fade = PA * F * k;
OpacityOut = a * k;
float3 c = C * PC * OpacityOut;
if (SixWay > 0.5)
{
    float2 r = dot(RightV.xy, RightV.xy) > 1e-8 ? normalize(RightV.xy) : float2(1.0, 0.0);
    float2 u = float2(-r.y, r.x);
    r *= Mirror;
    float3 l = dot(LightV, LightV) > 1e-8 ? normalize(LightV) : float3(0.0, 1.0, 0.0);
    float3 s = float3(dot(l.xy, r), dot(l.xy, u), -l.z);
    float lit = LA.r * max(s.x, 0.0) + LB.r * max(-s.x, 0.0) + LA.g * max(s.y, 0.0) + LB.g * max(-s.y, 0.0) + LA.b * max(s.z, 0.0) + LB.b * max(-s.z, 0.0);
    float around = (LA.r + LA.g + LA.b + LB.r + LB.g + LB.b) / 6.0;
    c = Albedo * (LightC * LightScale * lit * 0.31830989 + Amb * AmbientScale * around) * PC * fade;
}
return c + E * PC * fade;
)"),
		CMOT_Float3,
		{TEXT("C"), TEXT("A"), TEXT("E"), TEXT("LA"), TEXT("LB"), TEXT("PC"), TEXT("PA"), TEXT("F"), TEXT("Layers"), TEXT("SixWay"), TEXT("Albedo"),
			TEXT("Mirror"), TEXT("LightV"), TEXT("RightV"), TEXT("LightC"), TEXT("Amb"), TEXT("LightScale"), TEXT("AmbientScale")},
		{ExtraOutput(TEXT("OpacityOut"), CMOT_Float1)}, 0, 0);
	Connect(Call, TEXT("Color"), Shade, TEXT("C"));
	Connect(Call, TEXT("Alpha"), Shade, TEXT("A"));
	Connect(Call, TEXT("Emissive"), Shade, TEXT("E"));
	Connect(Call, TEXT("LightA"), Shade, TEXT("LA"));
	Connect(Call, TEXT("LightB"), Shade, TEXT("LB"));
	Connect(Particle, TEXT("RGB"), Shade, TEXT("PC"));
	Connect(Particle, TEXT("A"), Shade, TEXT("PA"));
	auto* Fade = Cast<UMaterialExpressionDepthFade>(Make(UMaterialExpressionDepthFade::StaticClass(), -300, 400));
	Fade->FadeDistance.Connect(0, Scalar(TEXT("SoftDistance"), 50.0f, 450));
	Connect(Fade, TEXT(""), Shade, TEXT("F"));
	Connect(Layers, TEXT(""), Shade, TEXT("Layers"));
	Connect(Scalar(TEXT("SixWay"), 0.0f, 700), TEXT(""), Shade, TEXT("SixWay"));
	auto* Albedo = Cast<UMaterialExpressionVectorParameter>(Make(UMaterialExpressionVectorParameter::StaticClass(), -1200, 800));
	Albedo->ParameterName = TEXT("SmokeColor");
	Albedo->DefaultValue = FLinearColor(0.6f, 0.6f, 0.6f);
	Connect(Albedo, TEXT(""), Shade, TEXT("Albedo"));
	Connect(Spin, TEXT("MirrorOut"), Shade, TEXT("Mirror"));
	Connect(LightView, TEXT(""), Shade, TEXT("LightV"));
	Connect(RightView, TEXT(""), Shade, TEXT("RightV"));
	Connect(Collection(TEXT("LightColor"), 900), TEXT(""), Shade, TEXT("LightC"));
	Connect(Collection(TEXT("AmbientColor"), 1000), TEXT(""), Shade, TEXT("Amb"));
	Connect(Scalar(TEXT("LightScale"), 1.0f, 1100), TEXT(""), Shade, TEXT("LightScale"));
	Connect(Scalar(TEXT("AmbientScale"), 1.0f, 1200), TEXT(""), Shade, TEXT("AmbientScale"));
	bWired &= UMaterialEditingLibrary::ConnectMaterialProperty(Shade, TEXT("return"), MP_EmissiveColor);
	bWired &= UMaterialEditingLibrary::ConnectMaterialProperty(Shade, TEXT("OpacityOut"), MP_Opacity);
	if (!bWired)
	{
		OutWarnings.Add(TEXT("Could not wire all of M_LilaPlumeFlipbook"));
	}
	Material->PostEditChange();
	Material->MarkPackageDirty();
}

/** Sets a module's float, vector2 or int constant wherever the emitter's scripts keep it. False when none of them has it. */
bool SetModuleConstant(UNiagaraSystem* System, FVersionedNiagaraEmitterData* Data, const FString& Suffix, const FVector2f& Value)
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
			if (!V.GetName().ToString().EndsWith(Suffix, ESearchCase::IgnoreCase))
			{
				continue;
			}
			if (V.GetType() == FNiagaraTypeDefinition::GetFloatDef())
			{
				bSet |= Script->RapidIterationParameters.SetParameterValue(Value.X, V);
			}
			else if (V.GetType() == FNiagaraTypeDefinition::GetVec2Def())
			{
				bSet |= Script->RapidIterationParameters.SetParameterValue(Value, V);
			}
			else if (V.GetType() == FNiagaraTypeDefinition::GetIntDef())
			{
				bSet |= Script->RapidIterationParameters.SetParameterValue(int32(Value.X), V);
			}
		}
	}
	return bSet;
}

/**
 * NS_<name>: Layers looping sprites stacked as wide as the effect, living as long as the sheet plays. Left alone when it
 * exists. OutLayers is the sprites per burst it was made with, -1 when it existed.
 */
UNiagaraSystem* FlipbookSystem(const FString& Folder, const FString& Name, UMaterialInterface* Material, double Width, double Seconds, int32 Layers,
	int32& OutLayers, TArray<FString>& Created, TArray<FString>& Warnings)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkPlume::FlipbookSystem);

	const FString AssetName = TEXT("NS_") + Name;
	OutLayers = -1;
	if (UNiagaraSystem* Existing = AssetAt<UNiagaraSystem>(Folder, AssetName))
	{
		return Existing;
	}
	UNiagaraEmitter* Template = LoadObject<UNiagaraEmitter>(nullptr, TEXT("/Niagara/DefaultAssets/Templates/Emitters/SingleLoopingParticle.SingleLoopingParticle"));
	if (!Template)
	{
		Warnings.Add(TEXT("Niagara's SingleLoopingParticle template is missing, so no system was made"));
		return nullptr;
	}
	UPackage* Package = CreatePackage(*(Folder / AssetName));
	UNiagaraSystem* System = NewObject<UNiagaraSystem>(Package, *AssetName, RF_Public | RF_Standalone | RF_Transactional);
	UNiagaraSystemFactoryNew::InitializeSystem(System, true);
	FNiagaraEditorUtilities::AddEmitterToSystem(*System, *Template, Template->GetExposedVersion().VersionGuid);
	FVersionedNiagaraEmitterData* Data = System->GetNumEmitters() > 0 ? System->GetEmitterHandle(0).GetEmitterData() : nullptr;
	if (!Data)
	{
		Warnings.Add(TEXT("Niagara added no emitter to ") + AssetName);
		return nullptr;
	}
	bool bSprite = false;
	for (UNiagaraRendererProperties* Renderer : Data->GetRenderers())
	{
		if (UNiagaraSpriteRendererProperties* Sprite = Cast<UNiagaraSpriteRendererProperties>(Renderer))
		{
			Sprite->Material = Material;
			bSprite = true;
		}
	}
	if (!bSprite)
	{
		Warnings.Add(TEXT("The template emitter has no sprite renderer"));
	}
	// Both ends of the template's random lifetime, and no pause before it loops.
	const FVector2f Life = FVector2f(float(Seconds));
	const bool bLife = SetModuleConstant(System, Data, TEXT("InitializeParticle.Lifetime Min"), Life)
		&& SetModuleConstant(System, Data, TEXT("InitializeParticle.Lifetime Max"), Life);
	SetModuleConstant(System, Data, TEXT("EmitterState.Loop Delay"), FVector2f::ZeroVector);
	if (!bLife)
	{
		Warnings.Add(TEXT("Set the particle lifetime yourself: ") + FString::SanitizeFloat(Seconds) + TEXT(" s"));
	}
	const FVector2f Size = FVector2f(float(Width));
	if (!SetModuleConstant(System, Data, TEXT("InitializeParticle.Uniform Sprite Size"), Size)
		&& !SetModuleConstant(System, Data, TEXT("InitializeParticle.Sprite Size"), Size))
	{
		Warnings.Add(TEXT("Set the sprite size yourself: ") + FString::SanitizeFloat(Width) + TEXT(" cm"));
	}
	SetModuleConstant(System, Data, TEXT("EmitterState.Loop Duration"), FVector2f(float(Seconds)));
	OutLayers = 1;
	if (Layers > 1)
	{
		if (SetModuleConstant(System, Data, TEXT(".Spawn Count"), FVector2f(float(Layers))))
		{
			OutLayers = Layers;
		}
		else
		{
			Warnings.Add(FString::Printf(TEXT("Could not set the spawn count, so the system draws one sprite: raise its burst to %d and set the "
											  "material instance's Layers to match"),
				Layers));
		}
	}
	System->RequestCompile(true);
	System->WaitForCompilationComplete();
	FAssetRegistryModule::AssetCreated(System);
	System->MarkPackageDirty();
	Created.AddUnique(System->GetPathName());
	return System;
}

TSharedPtr<FJsonValue> PlumeFlipbook(const TSharedPtr<FJsonObject>& Params, FString& OutError)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkPlume::PlumeFlipbook);

	const TSharedPtr<FJsonObject>* Textures = nullptr;
	FString Name, Folder;
	if (!Params->TryGetObjectField(TEXT("textures"), Textures) || !Params->TryGetStringField(TEXT("name"), Name))
	{
		OutError = TEXT("plumeFlipbook: give textures and name");
		return nullptr;
	}
	if (!Params->TryGetStringField(TEXT("folder"), Folder) || Folder.IsEmpty())
	{
		Folder = DefaultFolder;
	}
	struct FSheet
	{
		const TCHAR* Key;
		const TCHAR* Parameter;
		const TCHAR* Suffix;
		bool bSrgb;
	};
	const FSheet Sheets[] = {{TEXT("color"), TEXT("ColorSheet"), TEXT("_Color"), true}, {TEXT("emissive"), TEXT("EmissiveSheet"), TEXT("_Emissive"), true},
		{TEXT("normal"), TEXT("NormalSheet"), TEXT("_Normal"), false}, {TEXT("motion"), TEXT("MotionSheet"), TEXT("_Motion"), false},
		{TEXT("lightA"), TEXT("LightASheet"), TEXT("_LightA"), true}, {TEXT("lightB"), TEXT("LightBSheet"), TEXT("_LightB"), true}};
	TArray<FString> Created, Warnings;
	TMap<FString, UTexture*> Imported;
	for (const FSheet& S : Sheets)
	{
		FString File;
		if (!(*Textures)->TryGetStringField(S.Key, File) || File.IsEmpty())
		{
			continue;
		}
		UTexture2D* Texture = ImportSheet(File, Folder, TEXT("T_") + Name + S.Suffix, S.bSrgb, Created, OutError);
		if (!Texture)
		{
			return nullptr;
		}
		Imported.Add(S.Key, Texture);
	}
	if (Imported.IsEmpty())
	{
		OutError = TEXT("plumeFlipbook: textures names no sheet (color, emissive, normal, motion, lightA, lightB)");
		return nullptr;
	}
	FString Error;
	const FMaterialPair Pair = FindOrCreateMaterialPair(MastersFolderPath(), TEXT("MF_LilaFlipbookMotion"), TEXT("M_LilaPlumeFlipbook"), Error);
	if (!Pair.Material)
	{
		OutError = TEXT("plumeFlipbook: ") + Error;
		return nullptr;
	}
	UTexture2D* Black = SmallTexture(TEXT("T_LilaPlumeBlack"), 0, 0, true, Created);
	UTexture2D* Grey = SmallTexture(TEXT("T_LilaPlumeNeutral"), 128, 255, false, Created);
	UMaterialParameterCollection* Light = PlumeLightCollection(Created);
	if (Pair.bCreated || VersionOf(Pair.Function, MotionTag) < MotionVersion)
	{
		BuildMotionFunction(Pair.Function, Black, Grey);
		BuildFlipbookMaterial(Pair.Material, Pair.Function, Light, Warnings);
		Created.AddUnique(Pair.Function->GetPathName());
		Created.AddUnique(Pair.Material->GetPathName());
	}
	UMaterialInstanceConstant* Instance = InstanceOf(Pair.Material, Folder, TEXT("MI_") + Name);
	if (!Instance)
	{
		OutError = TEXT("plumeFlipbook: could not create MI_") + Name;
		return nullptr;
	}
	TSharedRef<FJsonObject> Paths = MakeShared<FJsonObject>();
	for (const FSheet& S : Sheets)
	{
		UTexture* const* Texture = Imported.Find(S.Key);
		UTexture* Value = Texture ? *Texture : S.bSrgb ? Black : Grey;
		Instance->SetTextureParameterValueEditorOnly(FMaterialParameterInfo(S.Parameter), Value);
		if (Texture)
		{
			Paths->SetStringField(S.Key, Value->GetPathName());
		}
	}
	const double Columns = Num(Params, TEXT("columns"), 1.0);
	const double Rows = Num(Params, TEXT("rows"), 1.0);
	auto Scalar = [&](const TCHAR* Parameter, double Value) { Instance->SetScalarParameterValueEditorOnly(FMaterialParameterInfo(Parameter), float(Value)); };
	Scalar(TEXT("Columns"), Columns);
	Scalar(TEXT("Rows"), Rows);
	Scalar(TEXT("Frames"), Num(Params, TEXT("frames"), Columns * Rows));
	Scalar(TEXT("FPS"), Num(Params, TEXT("frameRate"), 30.0));
	Scalar(TEXT("MotionScale"), Imported.Contains(TEXT("motion")) ? Num(Params, TEXT("motionScale"), 0.0) : 0.0);
	Scalar(TEXT("EmissiveIntensity"), Num(Params, TEXT("emissiveScale"), 1.0));
	Scalar(TEXT("SixWay"), Imported.Contains(TEXT("lightA")) && Imported.Contains(TEXT("lightB")) ? 1.0 : 0.0);
	Instance->SetVectorParameterValueEditorOnly(FMaterialParameterInfo(TEXT("SmokeColor")), Color(Params, TEXT("smokeColor"), FLinearColor(0.6f, 0.6f, 0.6f)));
	const double Frames = Num(Params, TEXT("frames"), Columns * Rows);
	int32 Layers = -1;
	const UNiagaraSystem* System = FlipbookSystem(Folder, Name, Instance, Num(Params, TEXT("worldWidth"), 100.0),
		FMath::Max(Frames / FMath::Max(Num(Params, TEXT("frameRate"), 30.0), 1.0), 0.01), FMath::Max(int32(Num(Params, TEXT("layers"), 3.0)), 1), Layers,
		Created, Warnings);
	if (Layers > 0)
	{
		Scalar(TEXT("Layers"), Layers);
	}
	Instance->PostEditChange();
	Instance->MarkPackageDirty();
	Created.AddUnique(Instance->GetPathName());

	TArray<FString> SaveErrors;
	SaveAssetPaths(Created, SaveErrors);
	Warnings.Append(SaveErrors);
	for (const FString& W : Warnings)
	{
		UE_LOG(LogLilaLink, Warning, TEXT("plumeFlipbook: %s"), *W);
	}
	TSharedRef<FJsonObject> Out = MakeShared<FJsonObject>();
	Out->SetStringField(TEXT("material"), Instance->GetPathName());
	Out->SetStringField(TEXT("function"), Pair.Function->GetPathName());
	if (System)
	{
		Out->SetStringField(TEXT("system"), System->GetPathName());
	}
	Out->SetObjectField(TEXT("textures"), Paths);
	Out->SetField(TEXT("warnings"), Strings(Warnings));
	return MakeShared<FJsonValueObject>(Out);
}

// Box: a ray-marched volume on a cube, for forward shading and platforms without Heterogeneous Volumes ----------------

/** Why this project can't draw Heterogeneous Volumes; empty when it can. */
FString HeterogeneousVolumesBlocked()
{
	if (IsForwardShadingEnabled(GMaxRHIShaderPlatform))
	{
		return TEXT("this project uses forward shading, which Heterogeneous Volumes don't support");
	}
	const IConsoleVariable* Enabled = IConsoleManager::Get().FindConsoleVariable(TEXT("r.HeterogeneousVolumes"));
	if (!Enabled || Enabled->GetInt() <= 0)
	{
		return TEXT("Heterogeneous Volumes are off in this project (Project Settings > Rendering > Heterogeneous Volumes)");
	}
	return {};
}

TSharedPtr<FJsonValue> PlumeSupport(const TSharedPtr<FJsonObject>&, FString&)
{
	const FString Blocked = HeterogeneousVolumesBlocked();
	TSharedRef<FJsonObject> Out = MakeShared<FJsonObject>();
	Out->SetBoolField(TEXT("heterogeneousVolumes"), Blocked.IsEmpty());
	Out->SetStringField(TEXT("reason"), Blocked);
	return MakeShared<FJsonValueObject>(Out);
}

/** MPC_LilaPlumeLight: the light ULilaPlumeLighting copies from the scene for boxes and six-way flipbooks. */
UMaterialParameterCollection* PlumeLightCollection(TArray<FString>& OutCreated)
{
	const FString Folder = MastersFolderPath();
	const TCHAR* Name = TEXT("MPC_LilaPlumeLight");
	UMaterialParameterCollection* Collection = AssetAt<UMaterialParameterCollection>(Folder, Name);
	bool bChanged = false;
	if (!Collection)
	{
		UPackage* Package = CreatePackage(*(Folder / Name));
		Collection = NewObject<UMaterialParameterCollection>(Package, Name, RF_Public | RF_Standalone | RF_Transactional);
		FAssetRegistryModule::AssetCreated(Collection);
		bChanged = true;
	}
	const TPair<const TCHAR*, FLinearColor> Wanted[] = {{TEXT("LightDirection"), FLinearColor(0.38f, -0.32f, 0.87f, 0.0f)},
		{TEXT("LightColor"), FLinearColor(3.0f, 3.0f, 3.0f, 0.0f)}, {TEXT("AmbientColor"), FLinearColor(0.3f, 0.35f, 0.45f, 0.0f)}};
	for (const auto& W : Wanted)
	{
		if (!Collection->VectorParameters.ContainsByPredicate([&W](const FCollectionVectorParameter& P) { return P.ParameterName == W.Key; }))
		{
			FCollectionVectorParameter P;
			P.ParameterName = W.Key;
			P.DefaultValue = W.Value;
			Collection->VectorParameters.Add(P);
			bChanged = true;
		}
	}
	if (bChanged)
	{
		Collection->PostEditChange();
		Collection->MarkPackageDirty();
		OutCreated.AddUnique(Collection->GetPathName());
	}
	return Collection;
}

/** A collection vector's RGB, as a function input's default. */
UMaterialExpression* CollectionRgb(FFunctionGraph& G, UMaterialParameterCollection* Collection, const TCHAR* Name)
{
	auto* P = G.New<UMaterialExpressionCollectionParameter>(-1700);
	P->Collection = Collection;
	P->ParameterName = Name;
	P->ParameterId = Collection->GetParameterId(Name);
	auto* Rgb = G.New<UMaterialExpressionComponentMask>(-1500);
	Rgb->R = Rgb->G = Rgb->B = true;
	Rgb->A = false;
	Rgb->Input.Connect(0, P);
	return Rgb;
}

UTexture2DArray* EmptyVolume(TArray<FString>& OutCreated)
{
	const FString Folder = MastersFolderPath();
	const TCHAR* Name = TEXT("T_LilaPlumeEmptyVolume");
	if (UTexture2DArray* Existing = AssetAt<UTexture2DArray>(Folder, Name))
	{
		return Existing;
	}
	UPackage* Package = CreatePackage(*(Folder / Name));
	UTexture2DArray* Texture = NewObject<UTexture2DArray>(Package, Name, RF_Public | RF_Standalone | RF_Transactional);
	FImage Image(4, 4, 1, ERawImageFormat::BGRA8, EGammaSpace::Linear);
	FMemory::Memzero(Image.RawData.GetData(), Image.RawData.Num());
	Texture->Source.Init(Image);
	Texture->SRGB = false;
	Texture->MipGenSettings = TMGS_NoMipmaps;
	Texture->PostEditChange();
	FAssetRegistryModule::AssetCreated(Texture);
	Package->MarkPackageDirty();
	OutCreated.AddUnique(Texture->GetPathName());
	return Texture;
}

/**
 * MF_LilaPlumeBox: marches a Plume volume atlas through the box of the mesh it is on, lit by one directional light with
 * self-shadowing, an ambient term and the fire's own light. The mesh is a 100 cm cube centred on its pivot; the volume
 * fills it. Frame and Loop come from custom primitive data 0 and 1, which ULilaPlumeVolumeComponent writes.
 */
void BuildBoxFunction(UMaterialFunction* Function, UTexture* Empty, UMaterialParameterCollection* Light)
{
	FFunctionGraph G(Function, TEXT("Lila Plume Box: a Plume simulation from Lila ray marched through a 100 cm cube, for forward shading and platforms "
									"without Heterogeneous Volumes. Emissive and Opacity go to an unlit, alpha-composite, two-sided material with "
									"depth test off."));
	const TCHAR* Volume = TEXT("Volume");
	const TCHAR* Smoke = TEXT("Smoke");
	const TCHAR* Fire = TEXT("Fire");
	const TCHAR* Lighting = TEXT("Lighting");
	const TCHAR* Quality = TEXT("Quality");
	auto* Atlas = G.New<UMaterialExpressionTextureObjectParameter>(-1500);
	Atlas->ParameterName = TEXT("Volume");
	Atlas->Texture = Empty;
	Atlas->SamplerType = SAMPLERTYPE_LinearColor;
	Atlas->Group = Volume;
	UMaterialExpression* Tex = G.Input(TEXT("Volume"), FunctionInput_Texture2DArray, Atlas,
		TEXT("The plume's frames, one layer each: Z slices tiled across the layer, R the square root of density over PeakDensity, G heat."));
	auto PrimitiveData = [&G, Volume](const TCHAR* Name, uint8 Index) {
		auto* P = G.New<UMaterialExpressionScalarParameter>(-1500);
		P->ParameterName = Name;
		P->bUseCustomPrimitiveData = true;
		P->PrimitiveDataIndex = Index;
		P->Group = Volume;
		return P;
	};
	UMaterialExpression* Frame = G.Input(TEXT("Frame"), FunctionInput_Scalar, PrimitiveData(TEXT("Frame"), 0), TEXT("The frame, fractional between two."));
	UMaterialExpression* Loop = G.Input(TEXT("Loop"), FunctionInput_Scalar, PrimitiveData(TEXT("Loop"), 1), TEXT("1 blends the last frame into the first."));
	UMaterialExpression* Frames = G.ScalarInput(TEXT("Frames"), 1.0f, Volume, TEXT("Layers in the volume."));
	UMaterialExpression* Dims = G.VectorInput(TEXT("VolumeDims"), FLinearColor(1.0f, 1.0f, 1.0f), Volume, TEXT("Voxels along the box's X, Y and Z."));
	UMaterialExpression* Columns = G.ScalarInput(TEXT("AtlasColumns"), 1.0f, Volume, TEXT("Z slices per row of a layer."));
	UMaterialExpression* Flip = G.ScalarInput(TEXT("FlipX"), 0.0f, Volume, TEXT("1 reads the volume's X backwards."));
	UMaterialExpression* Peak = G.ScalarInput(TEXT("PeakDensity"), 1.0f, Volume, TEXT("The density a full R channel stands for."));
	UMaterialExpression* Scale = G.ScalarInput(TEXT("DensityScale"), 0.1f, Smoke, TEXT("Extinction per cm at density 1."));
	UMaterialExpression* Scatter = G.VectorInput(TEXT("ScatterColor"), FLinearColor(0.8f, 0.8f, 0.8f), Smoke, TEXT("Light scattered, per unit of density."));
	UMaterialExpression* Absorb = G.VectorInput(TEXT("AbsorptionColor"), FLinearColor(0.2f, 0.2f, 0.2f), Smoke, TEXT("Light absorbed, per unit of density."));
	UMaterialExpression* Aniso = G.ScalarInput(TEXT("Anisotropy"), 0.2f, Smoke, TEXT("-1 to 1: above 0 the smoke glows when you look towards the light."));
	UMaterialExpression* Intensity = G.ScalarInput(TEXT("FireIntensity"), 0.05f, Fire, TEXT("Light given off per cm at full heat."));
	UMaterialExpression* Kelvin = G.ScalarInput(TEXT("FireTemperature"), 1800.0f, Fire, TEXT("Kelvin at full heat."));
	UMaterialExpression* Tint = G.VectorInput(TEXT("FireTint"), FLinearColor::White, Fire, TEXT("Multiplies the fire's colour."));
	UMaterialExpression* LightDir = G.Input(TEXT("LightDirection"), FunctionInput_Vector3, CollectionRgb(G, Light, TEXT("LightDirection")),
		TEXT("World direction towards the light. MPC_LilaPlumeLight's when unconnected."));
	UMaterialExpression* LightColor = G.Input(TEXT("LightColor"), FunctionInput_Vector3, CollectionRgb(G, Light, TEXT("LightColor")),
		TEXT("The light's illuminance. MPC_LilaPlumeLight's when unconnected."));
	UMaterialExpression* Ambient = G.Input(TEXT("AmbientColor"), FunctionInput_Vector3, CollectionRgb(G, Light, TEXT("AmbientColor")),
		TEXT("The sky's average radiance. MPC_LilaPlumeLight's when unconnected."));
	UMaterialExpression* LightScale = G.ScalarInput(TEXT("LightScale"), 1.0f, Lighting, TEXT("Multiplies the light."));
	UMaterialExpression* AmbientScale = G.ScalarInput(TEXT("AmbientScale"), 1.0f, Lighting, TEXT("Multiplies the ambient light."));
	UMaterialExpression* Steps = G.ScalarInput(TEXT("Steps"), 48.0f, Quality, TEXT("Samples across the box's diagonal. Cost grows with it."));
	UMaterialExpression* ShadowSteps = G.ScalarInput(TEXT("ShadowSteps"), 4.0f, Quality, TEXT("Samples towards the light from each sample; 0 turns self-shadowing off."));
	UMaterialExpression* ShadowLength = G.ScalarInput(TEXT("ShadowLength"), 0.4f, Quality, TEXT("How far self-shadowing looks, as a share of the box."));
	UMaterialExpression* Jitter = G.ScalarInput(TEXT("Jitter"), 1.0f, Quality, TEXT("0 to 1: offsets each pixel's samples, trading banding for grain."));

	auto Position = [&G](UMaterialExpression* World) {
		auto* T = G.New<UMaterialExpressionTransformPosition>(-1300);
		T->TransformSourceType = TRANSFORMPOSSOURCE_World;
		T->TransformType = TRANSFORMPOSSOURCE_Local;
		T->Input.Connect(0, World);
		return T;
	};
	UMaterialExpression* WorldPos = G.Make(UMaterialExpressionWorldPosition::StaticClass(), -1500);
	UMaterialExpression* CameraPos = G.Make(UMaterialExpressionCameraPositionWS::StaticClass(), -1500);
	auto* PixelDistance = G.New<UMaterialExpressionDistance>(-1300);
	PixelDistance->A.Connect(0, WorldPos);
	PixelDistance->B.Connect(0, CameraPos);
	auto* LightUnit = G.New<UMaterialExpressionNormalize>(-1300);
	LightUnit->VectorInput.Connect(0, LightDir);
	auto* LightLocal = G.New<UMaterialExpressionTransform>(-1100);
	LightLocal->TransformSourceType = TRANSFORMSOURCE_World;
	LightLocal->TransformType = TRANSFORM_Local;
	LightLocal->Input.Connect(0, LightUnit);

	const TCHAR* Code = TEXT(R"(
OpacityOut = 0.0;
// Only back faces march, so the box draws once from outside and from inside.
if (Face > 0.0)
    return 0.0;
float3 o = CamL * 0.01 + 0.5;
float3 p = PixL * 0.01 + 0.5;
float3 lu = LightL * 0.01;
if (Flip > 0.5)
{
    o.x = 1.0 - o.x;
    p.x = 1.0 - p.x;
    lu.x = -lu.x;
}
float3 seg = p - o;
float uvLen = max(length(seg), 1e-6);
float3 dir = seg / uvLen;
float cmPerUv = PixDist / uvLen;
float3 inv;
inv.x = 1.0 / (abs(dir.x) > 1e-6 ? dir.x : 1e-6);
inv.y = 1.0 / (abs(dir.y) > 1e-6 ? dir.y : 1e-6);
inv.z = 1.0 / (abs(dir.z) > 1e-6 ? dir.z : 1e-6);
float3 ta = -o * inv;
float3 tb = (1.0 - o) * inv;
float3 tn = min(ta, tb);
float3 tf = max(ta, tb);
float tIn = max(max(tn.x, tn.y), max(tn.z, 0.0));
float tOut = min(min(tf.x, tf.y), tf.z);
tOut = min(tOut, uvLen * SceneZ / max(PixZ, 1e-3));
if (tOut <= tIn)
    return 0.0;

struct FPlumeAtlas
{
    float3 Dims;
    float Cols;
    float2 Size;
    float2 Fetch(Texture2DArray T, SamplerState S, float3 uvw, float layer)
    {
        float z = clamp(uvw.z * Dims.z - 0.5, 0.0, Dims.z - 1.0);
        float z0 = floor(z);
        float z1 = min(z0 + 1.0, Dims.z - 1.0);
        float2 xy = clamp(uvw.xy * Dims.xy, 0.5, Dims.xy - 0.5);
        float2 a = T.SampleLevel(S, float3((float2(fmod(z0, Cols), floor(z0 / Cols)) * Dims.xy + xy) / Size, layer), 0).rg;
        float2 b = T.SampleLevel(S, float3((float2(fmod(z1, Cols), floor(z1 / Cols)) * Dims.xy + xy) / Size, layer), 0).rg;
        return lerp(a, b, z - z0);
    }
};
FPlumeAtlas A;
A.Dims = max(Dims, 1.0);
A.Cols = max(Cols, 1.0);
A.Size = float2(A.Cols * A.Dims.x, ceil(A.Dims.z / A.Cols) * A.Dims.y);

float n = max(Frames, 1.0);
float fa = clamp(floor(Frame), 0.0, n - 1.0);
float ft = saturate(Frame - fa);
float fb = Loop > 0.5 ? fmod(fa + 1.0, n) : min(fa + 1.0, n - 1.0);
float fs = ft < 0.5 ? fa : fb;

float dt = 1.7320508 / clamp(Steps, 4.0, 256.0);
float jit = frac(52.9829189 * frac(dot(Parameters.SvPosition.xy, float2(0.06711056, 0.00583715))));
float3 ext = max(Scatter + Absorb, 1e-4);
float3 albedo = Scatter / ext;
float luLen = max(length(lu), 1e-6);
float3 ldir = lu / luLen;
int shadowSteps = (int)clamp(ShadowSteps, 0.0, 16.0);
float sdt = ShadowLen / max((float)shadowSteps, 1.0);
float sdtCm = sdt / luLen;
float g = clamp(Aniso, -0.95, 0.95);
float mu = dot(normalize(CamVec), -normalize(LightW));
float phase = (1.0 - g * g) / (12.5663706 * pow(max(1.0 + g * g - 2.0 * g * mu, 1e-4), 1.5));
float3 sun = LightC * LightScale * phase;
float3 amb = Amb * AmbientScale;
float3 fire = Tint * FireI / pow(0.0004 * max(Kelvin, 1.0), 4.0);

float3 T = 1.0;
float3 L = 0.0;
float t = tIn + dt * (0.5 + (jit - 0.5) * saturate(Jitter));
[loop]
for (int i = 0; i < 512 && t < tOut; ++i, t += dt)
{
    float3 q = o + dir * t;
    float2 s = lerp(A.Fetch(Vol, VolSampler, q, fa), A.Fetch(Vol, VolSampler, q, fb), ft);
    float rho = s.r * s.r * Peak;
    float h = s.g;
    if (rho < 1e-5 && h < 1e-3)
        continue;
    float stepCm = min(dt, tOut - t + dt * 0.5) * cmPerUv;
    float3 segT = exp(-rho * K * ext * stepCm);
    float od = 0.0;
    float3 r = q;
    [loop]
    for (int k = 0; k < shadowSteps; ++k)
    {
        r += ldir * sdt;
        if (any(r < 0.0) || any(r > 1.0))
            break;
        float d = A.Fetch(Vol, VolSampler, r, fs).r;
        od += d * d * Peak;
    }
    float3 shadow = exp(-od * K * ext * sdtCm);
    L += T * (1.0 - segT) * albedo * (sun * shadow + amb);
    if (h > 1e-3)
        L += T * fire * MaterialExpressionBlackBody(h * Kelvin) * stepCm;
    T *= segT;
    if (max(T.r, max(T.g, T.b)) < 0.01)
        break;
}
OpacityOut = saturate(1.0 - dot(T, 1.0 / 3.0));
return L;
)");
	UMaterialExpressionCustom* March = CustomNode(G, CMOT_Float3, Code,
		{{TEXT("Vol"), Tex}, {TEXT("Frame"), Frame}, {TEXT("Loop"), Loop}, {TEXT("Frames"), Frames}, {TEXT("Dims"), Dims}, {TEXT("Cols"), Columns},
			{TEXT("Flip"), Flip}, {TEXT("Peak"), Peak}, {TEXT("K"), Scale}, {TEXT("Scatter"), Scatter}, {TEXT("Absorb"), Absorb}, {TEXT("Aniso"), Aniso},
			{TEXT("FireI"), Intensity}, {TEXT("Kelvin"), Kelvin}, {TEXT("Tint"), Tint}, {TEXT("LightW"), LightUnit}, {TEXT("LightL"), LightLocal},
			{TEXT("LightC"), LightColor}, {TEXT("Amb"), Ambient}, {TEXT("LightScale"), LightScale}, {TEXT("AmbientScale"), AmbientScale},
			{TEXT("Steps"), Steps}, {TEXT("ShadowSteps"), ShadowSteps}, {TEXT("ShadowLen"), ShadowLength}, {TEXT("Jitter"), Jitter},
			{TEXT("CamL"), Position(CameraPos)}, {TEXT("PixL"), Position(WorldPos)}, {TEXT("PixDist"), PixelDistance},
			{TEXT("SceneZ"), G.Make(UMaterialExpressionSceneDepth::StaticClass(), -1300)}, {TEXT("PixZ"), G.Make(UMaterialExpressionPixelDepth::StaticClass(), -1300)},
			{TEXT("Face"), G.Make(UMaterialExpressionTwoSidedSign::StaticClass(), -1300)}, {TEXT("CamVec"), G.Make(UMaterialExpressionCameraVectorWS::StaticClass(), -1300)}},
		-600, {ExtraOutput(TEXT("OpacityOut"), CMOT_Float1)});
	March->Description = FString::Printf(TEXT("%s%d"), BoxTag, BoxVersion);
	G.Output(March, TEXT("Emissive"), TEXT("To Emissive Color: the light the smoke and fire send towards the camera."));
	G.Output(March, TEXT("Opacity"), TEXT("To Opacity: how much of what is behind the smoke it hides."), 1);
	G.Finish();
}

/** M_LilaPlumeBox: unlit, alpha composite, two-sided with depth test off (the march stops at scene depth itself). */
void BuildBoxMaterial(UMaterial* Material, UMaterialFunction* Function, TArray<FString>& OutWarnings)
{
	Material->MaterialDomain = MD_Surface;
	Material->BlendMode = BLEND_AlphaComposite;
	Material->SetShadingModel(MSM_Unlit);
	Material->TwoSided = true;
	Material->bDisableDepthTest = true;
	Material->SetUsageByFlag(MATUSAGE_StaticLighting, false);
	UMaterialExpressionMaterialFunctionCall* Call = ResetToFunctionCall(Material, Function);
	if (!ConnectFunctionOutputs(Call, {{TEXT("Emissive"), MP_EmissiveColor}, {TEXT("Opacity"), MP_Opacity}}))
	{
		OutWarnings.Add(TEXT("Could not wire MF_LilaPlumeBox's outputs into M_LilaPlumeBox"));
	}
	Material->PostEditChange();
	Material->MarkPackageDirty();
}

UTexture2DArray* ImportVolumeAtlas(const FString& File, int32 Width, int32 Height, int32 Frames, const FString& Folder, const FString& Name,
	TArray<FString>& OutCreated, FString& OutError)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkPlume::ImportVolumeAtlas);

	TArray<uint8> Bytes;
	if (!FFileHelper::LoadFileToArray(Bytes, *File))
	{
		OutError = TEXT("plumeBox: could not read ") + File;
		return nullptr;
	}
	const int64 Expected = int64(Width) * Height * Frames * 4;
	if (Bytes.Num() != Expected)
	{
		OutError = FString::Printf(TEXT("plumeBox: %s holds %d bytes, not the %lld of %d frames of %d x %d"), *File, Bytes.Num(), Expected, Frames, Width, Height);
		return nullptr;
	}
	UTexture2DArray* Texture = AssetAt<UTexture2DArray>(Folder, Name);
	const bool bCreated = !Texture;
	if (bCreated)
	{
		if (AssetAt<UObject>(Folder, Name))
		{
			OutError = FString::Printf(TEXT("plumeBox: %s/%s exists and is no texture array"), *Folder, *Name);
			return nullptr;
		}
		UPackage* Package = CreatePackage(*(Folder / Name));
		Texture = NewObject<UTexture2DArray>(Package, FName(*Name), RF_Public | RF_Standalone | RF_Transactional);
	}
	Texture->Modify();
	Texture->PreEditChange(nullptr);
	FImage Image(Width, Height, Frames, ERawImageFormat::BGRA8, EGammaSpace::Linear);
	FMemory::Memcpy(Image.RawData.GetData(), Bytes.GetData(), Bytes.Num());
	Texture->Source.Init(Image);
	Texture->SRGB = false;
	Texture->CompressionSettings = TC_BC7;
	Texture->MipGenSettings = TMGS_NoMipmaps;
	Texture->LODGroup = TEXTUREGROUP_Effects;
	Texture->Filter = TF_Bilinear;
	Texture->AddressX = TA_Clamp;
	Texture->AddressY = TA_Clamp;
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
	OutCreated.AddUnique(Texture->GetPathName());
	return Texture;
}

TSharedPtr<FJsonValue> PlumeBox(const TSharedPtr<FJsonObject>& Params, FString& OutError)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkPlume::PlumeBox);

	FString File, Name, Folder, Label;
	if (!Params->TryGetStringField(TEXT("file"), File) || !Params->TryGetStringField(TEXT("name"), Name))
	{
		OutError = TEXT("plumeBox: give file and name");
		return nullptr;
	}
	if (!Params->TryGetStringField(TEXT("folder"), Folder) || Folder.IsEmpty())
	{
		Folder = DefaultFolder;
	}
	Label = Name;
	Params->TryGetStringField(TEXT("label"), Label);
	FVector Dims, Corner;
	const TArray<TSharedPtr<FJsonValue>>* Axes = nullptr;
	if (!ReadVec(Params, TEXT("dims"), Dims) || !ReadVec(Params, TEXT("corner"), Corner) || !Params->TryGetArrayField(TEXT("axes"), Axes) || Axes->Num() != 3)
	{
		OutError = TEXT("plumeBox: give dims, corner and three axes");
		return nullptr;
	}
	FVector Axis[3];
	for (int32 K = 0; K < 3; ++K)
	{
		const TArray<TSharedPtr<FJsonValue>>* Values = nullptr;
		if (!(*Axes)[K]->TryGetArray(Values) || !ReadVec(Values, Axis[K]))
		{
			OutError = TEXT("plumeBox: an axis is not three numbers");
			return nullptr;
		}
	}
	const int32 Columns = FMath::Max(int32(Num(Params, TEXT("columns"), 1.0)), 1);
	const int32 Frames = FMath::Max(int32(Num(Params, TEXT("frames"), 1.0)), 1);
	const int32 Width = Columns * int32(Dims.X);
	const int32 Height = FMath::DivideAndRoundUp(int32(Dims.Z), Columns) * int32(Dims.Y);
	UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	if (!World)
	{
		OutError = TEXT("plumeBox: no level is open");
		return nullptr;
	}

	TArray<FString> Created, Warnings;
	FPaths::NormalizeFilename(File);
	UTexture2DArray* Atlas = ImportVolumeAtlas(File, Width, Height, Frames, Folder, TEXT("T_") + Name + TEXT("_Volume"), Created, OutError);
	if (!Atlas)
	{
		return nullptr;
	}
	UMaterialParameterCollection* Light = PlumeLightCollection(Created);
	UTexture2DArray* Empty = EmptyVolume(Created);
	FString Error;
	const FMaterialPair Pair = FindOrCreateMaterialPair(MastersFolderPath(), TEXT("MF_LilaPlumeBox"), TEXT("M_LilaPlumeBox"), Error);
	if (!Pair.Material)
	{
		OutError = TEXT("plumeBox: ") + Error;
		return nullptr;
	}
	if (Pair.bCreated || VersionOf(Pair.Function, BoxTag) < BoxVersion)
	{
		BuildBoxFunction(Pair.Function, Empty, Light);
		BuildBoxMaterial(Pair.Material, Pair.Function, Warnings);
		Created.AddUnique(Pair.Function->GetPathName());
		Created.AddUnique(Pair.Material->GetPathName());
	}
	UMaterialInstanceConstant* Instance = InstanceOf(Pair.Material, Folder, TEXT("MI_") + Name + TEXT("_Box"));
	if (!Instance)
	{
		OutError = TEXT("plumeBox: could not create MI_") + Name + TEXT("_Box");
		return nullptr;
	}
	// Unreal's axes are left-handed: a mirrored box flips X in the material instead of giving the actor a negative scale.
	const bool bMirrored = FVector::DotProduct(Axis[0], FVector::CrossProduct(Axis[1], Axis[2])) < 0.0;
	const FVector Centre = Corner + (Axis[0] + Axis[1] + Axis[2]) * 0.5;
	if (bMirrored)
	{
		Axis[0] = -Axis[0];
	}
	auto Scalar = [&](const TCHAR* Parameter, double Value) { Instance->SetScalarParameterValueEditorOnly(FMaterialParameterInfo(Parameter), float(Value)); };
	auto Vector = [&](const TCHAR* Parameter, const FLinearColor& Value) { Instance->SetVectorParameterValueEditorOnly(FMaterialParameterInfo(Parameter), Value); };
	Instance->SetTextureParameterValueEditorOnly(FMaterialParameterInfo(TEXT("Volume")), Atlas);
	Scalar(TEXT("Frames"), Frames);
	Vector(TEXT("VolumeDims"), FLinearColor(float(Dims.X), float(Dims.Y), float(Dims.Z)));
	Scalar(TEXT("AtlasColumns"), Columns);
	Scalar(TEXT("FlipX"), bMirrored ? 1.0 : 0.0);
	Scalar(TEXT("PeakDensity"), Num(Params, TEXT("peakDensity"), 1.0));
	Scalar(TEXT("DensityScale"), Num(Params, TEXT("densityScale"), 0.1));
	Vector(TEXT("ScatterColor"), Color(Params, TEXT("scatterColor"), FLinearColor(0.8f, 0.8f, 0.8f)));
	Vector(TEXT("AbsorptionColor"), Color(Params, TEXT("absorptionColor"), FLinearColor(0.2f, 0.2f, 0.2f)));
	Scalar(TEXT("Anisotropy"), Num(Params, TEXT("anisotropy"), 0.2));
	Scalar(TEXT("FireIntensity"), Num(Params, TEXT("fireIntensity"), 0.05));
	Scalar(TEXT("FireTemperature"), Num(Params, TEXT("fireTemperature"), 1800.0));
	Vector(TEXT("FireTint"), Color(Params, TEXT("fireTint"), FLinearColor::White));
	Instance->PostEditChange();
	Instance->MarkPackageDirty();
	Created.AddUnique(Instance->GetPathName());

	FScopedTransaction Transaction(LOCTEXT("PlacePlumeBox", "Place Plume Box"));
	ALilaPlumeVolume* Actor = nullptr;
	for (TActorIterator<ALilaPlumeVolume> It(World); It; ++It)
	{
		if (It->GetActorLabel() == Label)
		{
			Actor = *It;
			break;
		}
	}
	if (!Actor)
	{
		Actor = World->SpawnActor<ALilaPlumeVolume>();
		if (!Actor)
		{
			OutError = TEXT("plumeBox: the level took no LilaPlumeVolume");
			return nullptr;
		}
		Actor->SetActorLabel(Label);
	}
	ULilaPlumeVolumeComponent* C = Actor->Volume;
	Actor->Modify();
	C->Modify();
	FMatrix M = FMatrix::Identity;
	M.SetAxes(&Axis[0], &Axis[1], &Axis[2], &Centre);
	// The cube is 100 cm across.
	M = FScaleMatrix(0.01) * M;
	Actor->SetActorTransform(FTransform(M));
	C->SetMaterial(0, Instance);
	C->FrameCount = Frames;
	C->FrameRate = float(Num(Params, TEXT("frameRate"), 24.0));
	C->Frame = 0.0f;
	C->bPlaying = true;
	C->bLooping = true;
	C->SetFrame(0.0f);
	C->MarkRenderStateDirty();

	TArray<FString> SaveErrors;
	SaveAssetPaths(Created, SaveErrors);
	Warnings.Append(SaveErrors);
	for (const FString& W : Warnings)
	{
		UE_LOG(LogLilaLink, Warning, TEXT("plumeBox: %s"), *W);
	}
	TSharedRef<FJsonObject> Out = MakeShared<FJsonObject>();
	Out->SetStringField(TEXT("actor"), Actor->GetActorLabel());
	Out->SetStringField(TEXT("texture"), Atlas->GetPathName());
	Out->SetStringField(TEXT("material"), Instance->GetPathName());
	Out->SetStringField(TEXT("function"), Pair.Function->GetPathName());
	Out->SetNumberField(TEXT("frames"), Frames);
	Out->SetField(TEXT("warnings"), Strings(Warnings));
	return MakeShared<FJsonValueObject>(Out);
}
} // namespace

void AddPlumeMethods(TMap<FString, FLilaLinkMethod>& Methods)
{
	Methods.Add(TEXT("placePlume"), LilaLink::Sync(&PlacePlume));
	Methods.Add(TEXT("plumeFlipbook"), LilaLink::Sync(&PlumeFlipbook));
	Methods.Add(TEXT("plumeBox"), LilaLink::Sync(&PlumeBox));
	Methods.Add(TEXT("plumeSupport"), LilaLink::Sync(&PlumeSupport));
}
} // namespace LilaLink

#undef LOCTEXT_NAMESPACE
