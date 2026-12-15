#include "LilaLinkMaterialState.h"

#include "Dom/JsonObject.h"
#include "Engine/Texture.h"
#include "MaterialEditingLibrary.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpressionParameter.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionStaticBoolParameter.h"
#include "Materials/MaterialExpressionTextureObjectParameter.h"
#include "Materials/MaterialExpressionTextureSampleParameter2D.h"
#include "Materials/MaterialExpressionUtils.h"
#include "Materials/MaterialExpressionVectorParameter.h"
#include "Materials/MaterialInstanceConstant.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "UObject/Package.h"

namespace
{
const FString BlendKey(TEXT("p:BlendMode"));
const FString TwoSidedKey(TEXT("p:TwoSided"));
const FString ClipKey(TEXT("p:MaskClip"));
const FString ShadingKey(TEXT("p:ShadingModel"));
const FString ParentKey(TEXT("parent"));

FString BlendText(EBlendMode Mode)
{
	return Mode == BLEND_Opaque ? TEXT("opaque") : Mode == BLEND_Masked ? TEXT("masked") : Mode == BLEND_Translucent ? TEXT("translucent")
																													  : FString::FromInt(int32(Mode));
}

EBlendMode BlendFrom(const FString& Text)
{
	return Text == TEXT("masked") ? BLEND_Masked : Text == TEXT("translucent") ? BLEND_Translucent : BLEND_Opaque;
}

FString ShadingText(EMaterialShadingModel Model)
{
	return Model == MSM_DefaultLit ? TEXT("lit") : Model == MSM_Unlit ? TEXT("unlit") : FString::FromInt(int32(Model));
}

FString BoolText(bool bOn) { return bOn ? TEXT("1") : TEXT("0"); }

FLinearColor VectorFrom(const FString& Text)
{
	TArray<FString> Parts;
	Text.ParseIntoArray(Parts, TEXT(","));
	return Parts.Num() < 3 ? FLinearColor::Black : FLinearColor(FCString::Atof(*Parts[0]), FCString::Atof(*Parts[1]), FCString::Atof(*Parts[2]));
}

/** The expression holding the parameter, of its type, in a material's own graph. */
template <class T> T* FindParameter(const UMaterial* Material, const FString& Name)
{
	for (UMaterialExpression* E : Material->GetExpressions())
	{
		T* P = Cast<T>(E);
		if (P && P->ParameterName == FName(*Name))
		{
			return P;
		}
	}
	return nullptr;
}

EMaterialParameterType TypeOf(const FString& Key)
{
	return Key.StartsWith(TEXT("s:")) ? EMaterialParameterType::Scalar : Key.StartsWith(TEXT("v:")) ? EMaterialParameterType::Vector
		: Key.StartsWith(TEXT("t:")) ? EMaterialParameterType::Texture : Key.StartsWith(TEXT("b:")) ? EMaterialParameterType::StaticSwitch
																									  : EMaterialParameterType::None;
}

FString TextOf(const FMaterialParameterMetadata& Meta)
{
	switch (Meta.Value.Type)
	{
	case EMaterialParameterType::Scalar: return LilaLink::ScalarText(Meta.Value.AsScalar());
	case EMaterialParameterType::Vector: return LilaLink::VectorText(Meta.Value.AsLinearColor());
	case EMaterialParameterType::Texture: return Meta.Value.Texture ? Meta.Value.Texture->GetPathName() : FString();
	case EMaterialParameterType::StaticSwitch: return BoolText(Meta.Value.AsStaticSwitch());
	default: return FString();
	}
}
} // namespace

FString LilaLink::ScalarText(double Value) { return FString::Printf(TEXT("%.6g"), double(float(Value))); }

FString LilaLink::VectorText(const FLinearColor& Value)
{
	return FString::Printf(TEXT("%.6g,%.6g,%.6g"), double(Value.R), double(Value.G), double(Value.B));
}

LilaLink::FMaterialState::FMaterialState(UMaterialInterface* InAsset)
	: Material(Cast<UMaterial>(InAsset)), Instance(Cast<UMaterialInstanceConstant>(InAsset))
{
}

TOptional<FString> LilaLink::FMaterialState::Get(const FString& Key) const
{
	const FString Name = Key.RightChop(2);
	if (Key == ParentKey)
	{
		return Instance && Instance->Parent ? TOptional<FString>(Instance->Parent->GetPathName()) : TOptional<FString>();
	}
	if (Instance)
	{
		const FMaterialInstanceBasePropertyOverrides& O = Instance->BasePropertyOverrides;
		if (Key == BlendKey)
		{
			return O.bOverride_BlendMode ? TOptional<FString>(BlendText(O.BlendMode)) : TOptional<FString>();
		}
		if (Key == TwoSidedKey)
		{
			return O.bOverride_TwoSided ? TOptional<FString>(BoolText(O.TwoSided)) : TOptional<FString>();
		}
		if (Key == ClipKey)
		{
			return O.bOverride_OpacityMaskClipValue ? TOptional<FString>(ScalarText(O.OpacityMaskClipValue)) : TOptional<FString>();
		}
		if (Key == ShadingKey)
		{
			return O.bOverride_ShadingModel ? TOptional<FString>(ShadingText(O.ShadingModel)) : TOptional<FString>();
		}
		FMaterialParameterMetadata Meta;
		const EMaterialParameterType Type = TypeOf(Key);
		if (Type != EMaterialParameterType::None && Instance->GetParameterOverrideValue(Type, FMaterialParameterInfo(FName(*Name)), Meta))
		{
			return TextOf(Meta);
		}
		return {};
	}
	if (!Material)
	{
		return {};
	}
	if (Key == BlendKey)
	{
		return BlendText(Material->BlendMode);
	}
	if (Key == TwoSidedKey)
	{
		return BoolText(Material->TwoSided);
	}
	if (Key == ClipKey)
	{
		return ScalarText(Material->OpacityMaskClipValue);
	}
	if (Key == ShadingKey)
	{
		return ShadingText(Material->GetShadingModels().HasShadingModel(MSM_Unlit) ? MSM_Unlit : Material->GetShadingModels().GetFirstShadingModel());
	}
	if (Key.StartsWith(TEXT("s:")))
	{
		const auto* E = FindParameter<UMaterialExpressionScalarParameter>(Material, Name);
		return E ? TOptional<FString>(ScalarText(E->DefaultValue)) : TOptional<FString>();
	}
	if (Key.StartsWith(TEXT("v:")))
	{
		const auto* E = FindParameter<UMaterialExpressionVectorParameter>(Material, Name);
		return E ? TOptional<FString>(VectorText(E->DefaultValue)) : TOptional<FString>();
	}
	if (Key.StartsWith(TEXT("b:")))
	{
		const auto* E = FindParameter<UMaterialExpressionStaticBoolParameter>(Material, Name);
		return E ? TOptional<FString>(BoolText(E->DefaultValue)) : TOptional<FString>();
	}
	if (Key.StartsWith(TEXT("t:")))
	{
		const auto* E = FindParameter<UMaterialExpressionTextureSampleParameter>(Material, Name);
		return E ? TOptional<FString>(E->Texture ? E->Texture->GetPathName() : FString()) : TOptional<FString>();
	}
	return {};
}

bool LilaLink::FMaterialState::Has(const FString& Key) const
{
	if (Material || Key.StartsWith(TEXT("p:")) || Key == ParentKey)
	{
		return true;
	}
	FMaterialParameterMetadata Meta;
	const EMaterialParameterType Type = TypeOf(Key);
	return Instance && Instance->Parent && Type != EMaterialParameterType::None &&
		   Instance->Parent->GetParameterValue(Type, FMaterialParameterInfo(FName(*Key.RightChop(2))), Meta);
}

void LilaLink::FMaterialState::Begin()
{
	if (!bChanged)
	{
		bChanged = true;
		(Material ? static_cast<UObject*>(Material) : Instance)->Modify();
		if (Material)
		{
			Material->PreEditChange(nullptr);
		}
	}
}

bool LilaLink::FMaterialState::Set(const FString& Key, const FString& Value, FString& OutWhy)
{
	return Material ? SetOnMaterial(Key, Value) : Instance && SetOnInstance(Key, Value, OutWhy);
}

bool LilaLink::FMaterialState::SetOnMaterial(const FString& Key, const FString& Value)
{
	const FString Name = Key.RightChop(2);
	if (!Get(Key).IsSet())
	{
		return false;
	}
	Begin();
	if (Key == BlendKey)
	{
		Material->BlendMode = BlendFrom(Value);
	}
	else if (Key == TwoSidedKey)
	{
		Material->TwoSided = Value == TEXT("1");
	}
	else if (Key == ClipKey)
	{
		Material->OpacityMaskClipValue = FCString::Atof(*Value);
	}
	else if (Key == ShadingKey)
	{
		Material->SetShadingModel(Value == TEXT("unlit") ? MSM_Unlit : MSM_DefaultLit);
	}
	else if (Key.StartsWith(TEXT("s:")))
	{
		FindParameter<UMaterialExpressionScalarParameter>(Material, Name)->DefaultValue = FCString::Atof(*Value);
	}
	else if (Key.StartsWith(TEXT("v:")))
	{
		FindParameter<UMaterialExpressionVectorParameter>(Material, Name)->DefaultValue = VectorFrom(Value);
	}
	else if (Key.StartsWith(TEXT("b:")))
	{
		FindParameter<UMaterialExpressionStaticBoolParameter>(Material, Name)->DefaultValue = Value == TEXT("1");
	}
	else if (auto* E = FindParameter<UMaterialExpressionTextureSampleParameter>(Material, Name))
	{
		E->Texture = Cast<UTexture>(FSoftObjectPath(Value).TryLoad());
		E->SamplerType = MaterialExpressionUtils::GetSamplerTypeForTexture(E->Texture);
	}
	return true;
}

bool LilaLink::FMaterialState::SetOnInstance(const FString& Key, const FString& Value, FString& OutWhy)
{
	if (!Has(Key))
	{
		return false;
	}
	const FMaterialParameterInfo Info(FName(*Key.RightChop(2)));
	FMaterialInstanceBasePropertyOverrides& O = Instance->BasePropertyOverrides;
	UTexture* Texture = nullptr;
	if (Key.StartsWith(TEXT("t:")))
	{
		Texture = Cast<UTexture>(FSoftObjectPath(Value).TryLoad());
		FMaterialParameterMetadata Meta;
		Instance->Parent->GetParameterValue(EMaterialParameterType::Texture, Info, Meta);
		const UTexture* Default = Meta.Value.Texture;
		if (!Texture || (Default && Default->VirtualTextureStreaming != Texture->VirtualTextureStreaming))
		{
			OutWhy = !Texture ? FString(TEXT("the texture is missing"))
							  : FString::Printf(TEXT("%s %s a virtual texture and the parent's map %s, which one material can't mix"), *Texture->GetName(),
									Texture->VirtualTextureStreaming ? TEXT("is") : TEXT("isn't"), Texture->VirtualTextureStreaming ? TEXT("isn't") : TEXT("is"));
			return false;
		}
	}
	Begin();
	if (Key == ParentKey)
	{
		UMaterialEditingLibrary::SetMaterialInstanceParent(Instance, Cast<UMaterialInterface>(FSoftObjectPath(Value).TryLoad()));
	}
	else if (Key == BlendKey)
	{
		O.bOverride_BlendMode = true;
		O.BlendMode = BlendFrom(Value);
	}
	else if (Key == TwoSidedKey)
	{
		O.bOverride_TwoSided = true;
		O.TwoSided = Value == TEXT("1");
	}
	else if (Key == ClipKey)
	{
		O.bOverride_OpacityMaskClipValue = true;
		O.OpacityMaskClipValue = FCString::Atof(*Value);
	}
	else if (Key == ShadingKey)
	{
		O.bOverride_ShadingModel = true;
		O.ShadingModel = Value == TEXT("unlit") ? MSM_Unlit : MSM_DefaultLit;
	}
	else if (Key.StartsWith(TEXT("s:")))
	{
		Instance->SetScalarParameterValueEditorOnly(Info, FCString::Atof(*Value));
	}
	else if (Key.StartsWith(TEXT("v:")))
	{
		Instance->SetVectorParameterValueEditorOnly(Info, VectorFrom(Value));
	}
	else if (Key.StartsWith(TEXT("b:")))
	{
		UMaterialEditingLibrary::SetMaterialInstanceStaticSwitchParameterValue(Instance, Info.Name, Value == TEXT("1"), EMaterialParameterAssociation::GlobalParameter, false);
	}
	else
	{
		Instance->SetTextureParameterValueEditorOnly(Info, Texture);
	}
	return true;
}

void LilaLink::FMaterialState::Clear(const FString& Key)
{
	if (!Instance)
	{
		return;
	}
	Begin();
	FMaterialInstanceBasePropertyOverrides& O = Instance->BasePropertyOverrides;
	if (Key == BlendKey)
	{
		O.bOverride_BlendMode = false;
	}
	else if (Key == TwoSidedKey)
	{
		O.bOverride_TwoSided = false;
	}
	else if (Key == ClipKey)
	{
		O.bOverride_OpacityMaskClipValue = false;
	}
	else if (Key == ShadingKey)
	{
		O.bOverride_ShadingModel = false;
	}
	else
	{
		UMaterialEditingLibrary::SetMaterialInstanceParameterOverride(Instance, FName(*Key.RightChop(2)), false);
	}
}

void LilaLink::FMaterialState::Finish()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkMaterialState::Finish);

	if (!bChanged)
	{
		return;
	}
	bChanged = false;
	if (Material)
	{
		Material->PostEditChange();
		Material->MarkPackageDirty();
		UMaterialEditingLibrary::RebuildMaterialInstanceEditors(Material);
		return;
	}
	UMaterialEditingLibrary::UpdateMaterialInstance(Instance);
}

LilaLink::FMaterialOwner LilaLink::MaterialOwner(const UMaterialInterface* Asset)
{
	FMaterialOwner Owner;
	if (Asset)
	{
		FMetaData& Meta = Asset->GetPackage()->GetMetaData();
		Owner.Name = Meta.GetValue(Asset, MaterialTag);
		Owner.Id = Meta.GetValue(Asset, MaterialIdTag);
	}
	return Owner;
}

void LilaLink::SetMaterialOwner(UMaterialInterface* Asset, const FMaterialOwner& Owner)
{
	FMetaData& Meta = Asset->GetPackage()->GetMetaData();
	Meta.SetValue(Asset, MaterialTag, *Owner.Name);
	Meta.SetValue(Asset, MaterialIdTag, *Owner.Id);
	Asset->MarkPackageDirty();
}

LilaLink::FMaterialValues LilaLink::SentValues(const UMaterialInterface* Asset)
{
	FMaterialValues Out;
	TSharedPtr<FJsonObject> Json;
	const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Asset->GetPackage()->GetMetaData().GetValue(Asset, MaterialSentTag));
	if (FJsonSerializer::Deserialize(Reader, Json) && Json.IsValid())
	{
		for (const auto& [Key, Value] : Json->Values)
		{
			FString Text;
			if (Value.IsValid() && Value->TryGetString(Text))
			{
				Out.Add(FString(Key), Text);
			}
		}
	}
	return Out;
}

void LilaLink::SetSentValues(UMaterialInterface* Asset, const FMaterialValues& Values)
{
	const TSharedRef<FJsonObject> Json = MakeShared<FJsonObject>();
	for (const auto& [Key, Value] : Values)
	{
		Json->SetStringField(Key, Value);
	}
	FString Text;
	const auto Writer = TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Text);
	FJsonSerializer::Serialize(Json, Writer);
	Asset->GetPackage()->GetMetaData().SetValue(Asset, MaterialSentTag, *Text);
	Asset->MarkPackageDirty();
}

LilaLink::FReconcileResult LilaLink::Reconcile(UMaterialInterface* Asset, const FMaterialValues& Wanted, bool bFresh, bool bPartial,
	TFunctionRef<bool(const FString&)> Skip)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkMaterialState::Reconcile);

	FReconcileResult Out;
	FMaterialState State(Asset);
	const FMaterialValues Before = SentValues(Asset);
	FMaterialValues Sent = Before;

	auto Apply = [&](const FString& Key, const FString& Value) {
		if (Key.StartsWith(TEXT("x:")))
		{
			Sent.Add(Key, Value);
			return;
		}
		const TOptional<FString> Now = State.Get(Key);
		const FString* Last = Before.Find(Key);
		if (Now.IsSet() && *Now == Value)
		{
			Sent.Add(Key, Value);
			return;
		}
		const bool bUsers = !bFresh && (Last ? !Now.IsSet() || *Now != *Last : Now.IsSet() && Cast<UMaterialInstanceConstant>(Asset) != nullptr);
		if (bUsers && State.Has(Key))
		{
			Out.Kept.Emplace(Key, Now.Get(TEXT("the parent's value")));
			return;
		}
		FString Why;
		if (!State.Set(Key, Value, Why))
		{
			Out.Unsupported.Emplace(Key, Why);
			Sent.Remove(Key);
			return;
		}
		Sent.Add(Key, Value);
		Out.bChanged = true;
		if (Key.StartsWith(TEXT("b:")))
		{
			Out.Switches.Add(Key);
		}
	};

	// The parent first: it decides which parameters there are.
	if (const FString* Parent = Wanted.Find(TEXT("parent")))
	{
		Apply(TEXT("parent"), *Parent);
	}
	for (const auto& [Key, Value] : Wanted)
	{
		if (Key != TEXT("parent") && !Skip(Key))
		{
			Apply(Key, Value);
		}
	}
	if (!bPartial)
	{
		for (const auto& [Key, Last] : Before)
		{
			if (Wanted.Contains(Key) || Skip(Key) || Key == TEXT("parent"))
			{
				continue;
			}
			const TOptional<FString> Now = State.Get(Key);
			if (!Key.StartsWith(TEXT("x:")) && Now.IsSet() && Cast<UMaterialInstanceConstant>(Asset))
			{
				if (*Now != Last)
				{
					Out.Kept.Emplace(Key, *Now);
					continue;
				}
				State.Clear(Key);
				Out.bChanged = true;
				if (Key.StartsWith(TEXT("b:")))
				{
					Out.Switches.Add(Key);
				}
			}
			Sent.Remove(Key);
		}
	}
	State.Finish();
	if (!Sent.OrderIndependentCompareEqual(Before))
	{
		SetSentValues(Asset, Sent);
	}
	return Out;
}
