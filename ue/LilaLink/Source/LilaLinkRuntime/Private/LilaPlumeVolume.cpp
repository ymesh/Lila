#include "LilaPlumeVolume.h"

#include "Components/DirectionalLightComponent.h"
#include "Components/SkyLightComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "Kismet/KismetMaterialLibrary.h"
#include "Materials/MaterialParameterCollection.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "UObject/ConstructorHelpers.h"
#include "UObject/UObjectIterator.h"

ULilaPlumeVolumeComponent::ULilaPlumeVolumeComponent()
{
	PrimaryComponentTick.bCanEverTick = true;
	PrimaryComponentTick.TickGroup = TG_PostUpdateWork;
	bTickInEditor = true;
	CastShadow = false;
	SetCollisionEnabled(ECollisionEnabled::NoCollision);
	SetGenerateOverlapEvents(false);
	static ConstructorHelpers::FObjectFinder<UStaticMesh> Cube(TEXT("/Engine/BasicShapes/Cube.Cube"));
	if (Cube.Succeeded())
	{
		SetStaticMesh(Cube.Object);
	}
}

void ULilaPlumeVolumeComponent::Play()
{
	Frame = 0.0f;
	bPlaying = true;
	SetVisibility(true);
	PushFrame();
}

void ULilaPlumeVolumeComponent::Stop()
{
	bPlaying = false;
}

void ULilaPlumeVolumeComponent::SetPlaying(bool bNewPlaying)
{
	bPlaying = bNewPlaying;
}

void ULilaPlumeVolumeComponent::SetLooping(bool bNewLooping)
{
	bLooping = bNewLooping;
}

void ULilaPlumeVolumeComponent::SetFrame(float NewFrame)
{
	Frame = NewFrame;
	PushFrame();
}

void ULilaPlumeVolumeComponent::OnRegister()
{
	Super::OnRegister();
	PushFrame();
}

#if WITH_EDITOR
void ULilaPlumeVolumeComponent::PostEditChangeProperty(FPropertyChangedEvent& Event)
{
	Super::PostEditChangeProperty(Event);
	PushFrame();
}
#endif

void ULilaPlumeVolumeComponent::TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaPlumeVolumeComponent::TickComponent);

	Super::TickComponent(DeltaTime, TickType, ThisTickFunction);
	if (!bPlaying || FrameCount < 1)
	{
		return;
	}
	const float Last = float(FrameCount - 1);
	Frame += DeltaTime * FrameRate;
	if (bLooping)
	{
		// The material blends the last frame into the first, so a loop spans FrameCount whole frames.
		Frame = FMath::Fmod(FMath::Max(Frame, 0.0f), float(FrameCount));
	}
	else if (Frame >= Last)
	{
		Frame = Last;
		bPlaying = false;
		if (bHideWhenFinished)
		{
			SetVisibility(false);
		}
		OnFinished.Broadcast();
	}
	PushFrame();
}

void ULilaPlumeVolumeComponent::PushFrame()
{
	SetCustomPrimitiveDataFloat(0, Frame);
	SetCustomPrimitiveDataFloat(1, bLooping ? 1.0f : 0.0f);
}

ALilaPlumeVolume::ALilaPlumeVolume()
{
	Volume = CreateDefaultSubobject<ULilaPlumeVolumeComponent>(TEXT("Volume"));
	RootComponent = Volume;
	PrimaryActorTick.bCanEverTick = false;
}

const TCHAR* ULilaPlumeLighting::CollectionPath = TEXT("/Game/LilaLink/Masters/MPC_LilaPlumeLight.MPC_LilaPlumeLight");

bool ULilaPlumeLighting::DoesSupportWorldType(const EWorldType::Type WorldType) const
{
	return WorldType == EWorldType::Game || WorldType == EWorldType::PIE || WorldType == EWorldType::Editor;
}

TStatId ULilaPlumeLighting::GetStatId() const
{
	RETURN_QUICK_DECLARE_CYCLE_STAT(ULilaPlumeLighting, STATGROUP_Tickables);
}

void ULilaPlumeLighting::Tick(float DeltaTime)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaPlumeLighting::Tick);

	UWorld* World = GetWorld();
	if (!bFollowSceneLights || !World)
	{
		return;
	}
	if (!Collection.IsValid())
	{
		// LilaLink makes the collection with the first volume or flipbook; until then there is nothing to feed.
		const double Now = FPlatformTime::Seconds();
		if (Now < NextLookup)
		{
			return;
		}
		NextLookup = Now + 2.0;
		// In a game it comes with the materials that read it, and looking on disk for one that isn't there makes a frame late
		Collection = GIsEditor ? LoadObject<UMaterialParameterCollection>(nullptr, CollectionPath, nullptr, LOAD_NoWarn | LOAD_Quiet) : FindObject<UMaterialParameterCollection>(nullptr, CollectionPath);
		if (!Collection.IsValid())
		{
			return;
		}
	}

	const UDirectionalLightComponent* Sun = nullptr;
	float SunScore = -1.0f;
	for (const UDirectionalLightComponent* Light : TObjectRange<UDirectionalLightComponent>())
	{
		if (Light->GetWorld() != World || !Light->IsVisible() || !Light->IsRegistered())
		{
			continue;
		}
		const float Score = Light->Intensity + (Light->IsUsedAsAtmosphereSunLight() ? 1e9f : 0.0f);
		if (Score > SunScore)
		{
			Sun = Light;
			SunScore = Score;
		}
	}
	if (Sun)
	{
		const FVector ToLight = -Sun->GetDirection();
		UKismetMaterialLibrary::SetVectorParameterValue(World, Collection.Get(), TEXT("LightDirection"), FLinearColor(ToLight.X, ToLight.Y, ToLight.Z, 0.0f));
		UKismetMaterialLibrary::SetVectorParameterValue(World, Collection.Get(), TEXT("LightColor"), Sun->GetColoredLightBrightness());
	}
	for (USkyLightComponent* Sky : TObjectRange<USkyLightComponent>())
	{
		if (Sky->GetWorld() != World || !Sky->IsVisible() || !Sky->IsRegistered())
		{
			continue;
		}
		// The captured sky's average radiance: the constant term of its irradiance SH.
		const FSHVectorRGB3 Sh = Sky->GetIrradianceEnvironmentMap();
		const FLinearColor Average(Sh.R.V[0], Sh.G.V[0], Sh.B.V[0]);
		FLinearColor Ambient = Average * 0.282095f * Sky->GetLightColor() * Sky->Intensity;
		Ambient.A = 0.0f;
		// A sky light that hasn't captured yet has no SH; the collection keeps its own value until it does.
		if (Ambient.GetMax() > 0.0f)
		{
			UKismetMaterialLibrary::SetVectorParameterValue(World, Collection.Get(), TEXT("AmbientColor"), Ambient);
		}
		break;
	}
}
