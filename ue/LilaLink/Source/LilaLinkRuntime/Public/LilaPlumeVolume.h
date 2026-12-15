#pragma once

#include "CoreMinimal.h"
#include "Components/StaticMeshComponent.h"
#include "GameFramework/Actor.h"
#include "Subsystems/WorldSubsystem.h"

#include "LilaPlumeVolume.generated.h"

class UMaterialParameterCollection;

DECLARE_DYNAMIC_MULTICAST_DELEGATE(FLilaPlumeFinished);

/**
 * A Plume simulation from Lila drawn as a ray-marched box: works with forward shading and on platforms without
 * Heterogeneous Volumes. Plays the frames of its material's volume by writing the frame to custom primitive data 0.
 */
UCLASS(ClassGroup = (Lila), meta = (BlueprintSpawnableComponent))
class LILALINKRUNTIME_API ULilaPlumeVolumeComponent : public UStaticMeshComponent
{
	GENERATED_BODY()

public:
	ULilaPlumeVolumeComponent();

	/** Frames in the volume texture. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Plume", meta = (ClampMin = "1"))
	int32 FrameCount = 1;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plume", meta = (ClampMin = "0"))
	float FrameRate = 24.0f;

	/** The frame shown, fractional between two frames. */
	UPROPERTY(EditAnywhere, Interp, BlueprintReadOnly, Category = "Plume", meta = (ClampMin = "0"))
	float Frame = 0.0f;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Plume")
	bool bPlaying = true;

	/** Off: stops on the last frame and broadcasts OnFinished. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Plume")
	bool bLooping = true;

	/** Hide the box when a one-shot finishes. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plume")
	bool bHideWhenFinished = false;

	UPROPERTY(BlueprintAssignable, Category = "Plume")
	FLilaPlumeFinished OnFinished;

	/** From the first frame. */
	UFUNCTION(BlueprintCallable, Category = "Plume")
	void Play();

	UFUNCTION(BlueprintCallable, Category = "Plume")
	void Stop();

	UFUNCTION(BlueprintCallable, Category = "Plume")
	void SetPlaying(bool bNewPlaying);

	UFUNCTION(BlueprintCallable, Category = "Plume")
	void SetLooping(bool bNewLooping);

	UFUNCTION(BlueprintCallable, Category = "Plume")
	void SetFrame(float NewFrame);

	virtual void TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) override;

protected:
	virtual void OnRegister() override;
#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& Event) override;
#endif

private:
	void PushFrame();
};

/** An actor holding one ULilaPlumeVolumeComponent, as Lila's Box to Unreal places it. */
UCLASS(ClassGroup = (Lila))
class LILALINKRUNTIME_API ALilaPlumeVolume : public AActor
{
	GENERATED_BODY()

public:
	ALilaPlumeVolume();

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Plume")
	TObjectPtr<ULilaPlumeVolumeComponent> Volume;
};

/**
 * Feeds the scene's main directional light and sky light to MPC_LilaPlumeLight (LightDirection, LightColor,
 * AmbientColor), which Lila's ray-marched volumes and six-way flipbooks light themselves from. Without such a light the
 * collection keeps its own values, which you can edit.
 */
UCLASS()
class LILALINKRUNTIME_API ULilaPlumeLighting : public UTickableWorldSubsystem
{
	GENERATED_BODY()

public:
	/** Where LilaLink creates the collection. */
	static const TCHAR* CollectionPath;

	/** Off: the collection keeps the values written last or set by hand. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plume")
	bool bFollowSceneLights = true;

	virtual void Tick(float DeltaTime) override;
	virtual TStatId GetStatId() const override;
	virtual bool IsTickableInEditor() const override { return true; }

protected:
	virtual bool DoesSupportWorldType(const EWorldType::Type WorldType) const override;

private:
	TWeakObjectPtr<UMaterialParameterCollection> Collection;
	double NextLookup = 0.0;
};
