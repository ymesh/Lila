#pragma once

#include "CoreMinimal.h"

class UMaterial;
class UMaterialInstanceConstant;
class UMaterialInterface;

/** A generated material's values as text, and the record of what Lila last sent, so a later send knows what the user changed. */
namespace LilaLink
{
/** Package metadata on every material asset Lila made: the Lila material's name and id, and the values last sent (JSON). */
inline const TCHAR* const MaterialTag = TEXT("LilaLinkMaterial");
inline const TCHAR* const MaterialIdTag = TEXT("LilaLinkMaterialId");
inline const TCHAR* const MaterialSentTag = TEXT("LilaLinkSent");

/**
 * Keys name one value of a material or an instance: "s:" scalar, "v:" vector, "t:" texture (object path), "b:" static
 * switch, "p:" property (BlendMode, TwoSided, MaskClip, ShadingModel), "parent" (an instance's, object path). "x:" keys
 * are only recorded.
 */
using FMaterialValues = TMap<FString, FString>;

FString ScalarText(double Value);
FString VectorText(const FLinearColor& Value);

/** One asset's values by key. An instance only has the ones it overrides. */
class FMaterialState
{
public:
	explicit FMaterialState(UMaterialInterface* InAsset);

	/** Unset for a parameter the asset doesn't have, or an instance doesn't override. */
	TOptional<FString> Get(const FString& Key) const;
	/** False when the asset has no such parameter, or it can't take the value; OutWhy then says why, if there is more to say. */
	bool Set(const FString& Key, const FString& Value, FString& OutWhy);
	/** An instance follows its parent in it again. */
	void Clear(const FString& Key);
	/** Whether an instance's parent has the parameter at all. */
	bool Has(const FString& Key) const;
	/** Compiles and refreshes what Set and Clear changed. */
	void Finish();

private:
	UMaterial* Material = nullptr;
	UMaterialInstanceConstant* Instance = nullptr;
	bool bChanged = false;

	bool SetOnMaterial(const FString& Key, const FString& Value);
	bool SetOnInstance(const FString& Key, const FString& Value, FString& OutWhy);
	void Begin();
};

/** Whether Lila made the asset, and for which material. */
struct FMaterialOwner
{
	FString Name;
	FString Id;
	bool IsLila() const { return !Name.IsEmpty(); }
};
FMaterialOwner MaterialOwner(const UMaterialInterface* Asset);
void SetMaterialOwner(UMaterialInterface* Asset, const FMaterialOwner& Owner);

FMaterialValues SentValues(const UMaterialInterface* Asset);
void SetSentValues(UMaterialInterface* Asset, const FMaterialValues& Values);

/** What a reconcile left alone, for the warnings. */
struct FReconcileResult
{
	bool bChanged = false;
	/** Keys whose value the user changed in Unreal since the last send, with the value kept. */
	TArray<TPair<FString, FString>> Kept;
	/** Keys the asset has no parameter for (or can't take), with the reason when there is more to say. */
	TArray<TPair<FString, FString>> Unsupported;
	/** Static switches that changed. */
	TArray<FString> Switches;
};

/**
 * Sets Wanted on the asset and clears what the last send set that Wanted leaves out, except where the value isn't the one
 * last sent: the user changed it, so it stays. bFresh is an asset made just now, where nothing is the user's. Skip names
 * keys another sender owns. bPartial clears nothing.
 */
FReconcileResult Reconcile(UMaterialInterface* Asset, const FMaterialValues& Wanted, bool bFresh, bool bPartial, TFunctionRef<bool(const FString&)> Skip);
} // namespace LilaLink
