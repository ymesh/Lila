#include "LilaLinkOutline.h"

#include "LilaLinkMaterialFunction.h"

#include "MaterialEditingLibrary.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpressionCameraPositionWS.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionTransform.h"
#include "Materials/MaterialExpressionVertexColor.h"
#include "Materials/MaterialExpressionWorldPosition.h"
#include "Materials/MaterialFunction.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"

namespace
{
const TCHAR* OffsetCode = TEXT(R"(
float3 n = normalize(Normal + 1e-6);
float dist = distance(Camera, Position);
float grow = lerp(1, dist / 1000, saturate(ScaleWithDistance));
// cm per pixel at this distance, so ScreenWidth holds its size on screen.
float perPixel = dist * 2 / (View.ViewToClip[1][1] * View.ViewSizeAndInvSize.y);
return n * (Width * grow + ScreenWidth * perPixel);
)");

void BuildOutlineFunction(UMaterialFunction* Function)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkOutline::BuildOutlineFunction);

	LilaLink::FFunctionGraph G(Function, TEXT("Lila Outline: an inverted hull outline pushed along Lila's outline normals (vertex colour), "
											"so it stays closed where the shading normals split. Use on an Unlit material."));
	auto* Vc = G.New<UMaterialExpressionVertexColor>(-1500);
	auto* Decode = G.New<UMaterialExpressionCustom>(-1200);
	Decode->Description = TEXT("Lila Outline Normal");
	Decode->Code = TEXT("return Encoded.rgb * 2 - 1;");
	Decode->OutputType = CMOT_Float3;
	Decode->Inputs.Reset();
	Decode->Inputs.AddDefaulted_GetRef().InputName = TEXT("Encoded");
	UMaterialEditingLibrary::ConnectMaterialExpressions(Vc, TEXT(""), Decode, TEXT("Encoded"));
	auto* ToWorld = G.New<UMaterialExpressionTransform>(-900);
	ToWorld->TransformSourceType = TRANSFORMSOURCE_Local;
	ToWorld->TransformType = TRANSFORM_World;
	ToWorld->Input.Connect(0, Decode);
	UMaterialExpression* Normal = G.Input(TEXT("OutlineNormal"), FunctionInput_Vector3, ToWorld,
		TEXT("World-space direction to push the hull. Uses Lila's outline normals in the vertex colour when unconnected."));
	UMaterialExpression* Width = G.ScalarInput(TEXT("OutlineWidth"), 0.0f, TEXT("Outline"), TEXT("Extra width, cm, on top of what Lila built in."));
	UMaterialExpression* Scale = G.ScalarInput(TEXT("ScaleWithDistance"), 0.0f, TEXT("Outline"),
		TEXT("1 grows the extra width with camera distance (1x at 10 m), so the line keeps its size on screen."));
	UMaterialExpression* ScreenWidth = G.ScalarInput(TEXT("ScreenWidth"), 0.0f, TEXT("Outline"),
		TEXT("Extra width in pixels, the same on screen at any distance, as Lila's Ink lines are."));
	UMaterialExpression* Color = G.VectorInput(TEXT("OutlineColor"), FLinearColor(0.02f, 0.02f, 0.03f), TEXT("Outline"), TEXT("Colour of the line."));

	auto* Offset = G.New<UMaterialExpressionCustom>(-400);
	Offset->Description = TEXT("Lila Outline Offset");
	Offset->Code = OffsetCode;
	Offset->OutputType = CMOT_Float3;
	Offset->Inputs.Reset();
	const TPair<const TCHAR*, UMaterialExpression*> Wires[] = {{TEXT("Normal"), Normal}, {TEXT("Width"), Width}, {TEXT("ScaleWithDistance"), Scale}, {TEXT("ScreenWidth"), ScreenWidth},
		{TEXT("Camera"), G.New<UMaterialExpressionCameraPositionWS>(-900)}, {TEXT("Position"), G.New<UMaterialExpressionWorldPosition>(-900)}};
	for (const TPair<const TCHAR*, UMaterialExpression*>& W : Wires)
	{
		Offset->Inputs.AddDefaulted_GetRef().InputName = W.Key;
	}
	for (const TPair<const TCHAR*, UMaterialExpression*>& W : Wires)
	{
		UMaterialEditingLibrary::ConnectMaterialExpressions(W.Value, TEXT(""), Offset, W.Key);
	}
	G.Output(Color, TEXT("Color"), TEXT("The line colour: connect to Emissive Color on an Unlit material."));
	G.Output(Offset, TEXT("WorldPositionOffset"), TEXT("Connect to World Position Offset."));
	G.Finish();
}
} // namespace

UMaterial* LilaLink::OutlineMaterial(bool bRebuild, TArray<FString>& OutCreated, TArray<FString>& OutWarnings)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LilaLinkOutline::OutlineMaterial);

	FString Error;
	const FMaterialPair Pair = FindOrCreateMaterialPair(MastersFolderPath(), TEXT("MF_LilaOutline"), TEXT("M_LilaOutline"), Error);
	if (!Pair.Material)
	{
		OutWarnings.Add(Error);
		return nullptr;
	}
	if (!Pair.bCreated && !bRebuild)
	{
		return Pair.Material;
	}
	OutCreated.AddUnique(Pair.Function->GetPathName());
	OutCreated.AddUnique(Pair.Material->GetPathName());
	BuildOutlineFunction(Pair.Function);
	UMaterialExpressionMaterialFunctionCall* Call = ResetToFunctionCall(Pair.Material, Pair.Function);
	Pair.Material->SetShadingModel(MSM_Unlit);
	if (!ConnectFunctionOutputs(Call, {{TEXT("Color"), MP_EmissiveColor}, {TEXT("WorldPositionOffset"), MP_WorldPositionOffset}}))
	{
		OutWarnings.Add(TEXT("Could not wire MF_LilaOutline's outputs into M_LilaOutline"));
	}
	Pair.Material->PostEditChange();
	Pair.Material->MarkPackageDirty();
	return Pair.Material;
}
