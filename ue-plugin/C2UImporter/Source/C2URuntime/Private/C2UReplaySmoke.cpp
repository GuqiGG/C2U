#include "C2UReplaySmoke.h"

#include "C2USceneData.h"
#include "Algo/BinarySearch.h"
#include "Components/HeterogeneousVolumeComponent.h"
#include "Components/LocalFogVolumeComponent.h"
#include "Engine/VolumeTexture.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstanceDynamic.h"
#if WITH_EDITOR
#include "Materials/MaterialExpressionAdd.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionMultiply.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionTextureSampleParameterVolume.h"
#endif
#include "GameFramework/Actor.h"
#include "Engine/World.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformProcess.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"

DEFINE_LOG_CATEGORY_STATIC(LogC2USourceVisuals, Log, All);

namespace
{
constexpr double SourceInch = 2.54;
constexpr double SmokeLifetime = 20.0;
constexpr int32 MaxClouds = 8;

FString SourceViewerPath()
{
	FString Tool = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_SOURCE2VIEWER"));
	if (FPaths::FileExists(Tool))
	{
		return FPaths::ConvertRelativePathToFull(Tool);
	}
	for (const FString& Start : {FPaths::ProjectDir(), FString(FPlatformProcess::BaseDir())})
	{
		FString Dir = FPaths::ConvertRelativePathToFull(Start);
		FPaths::NormalizeDirectoryName(Dir);
		for (int32 Depth = 0; Depth < 7 && !Dir.IsEmpty(); ++Depth)
		{
			Tool = FPaths::Combine(Dir, TEXT("tools/source2viewer/Source2Viewer-CLI.exe"));
			if (FPaths::FileExists(Tool))
			{
				return Tool;
			}
			const FString Parent = FPaths::GetPath(Dir);
			if (Parent == Dir)
			{
				break;
			}
			Dir = Parent;
		}
	}
	return {};
}

constexpr int32 DensityX = 64, DensityY = 64, DensityZ = 40;
// The volume ray marcher integrates extinction over local voxel distance.
// A mature cloud should block sight through its dense core and keep a soft edge.
constexpr float VoxelSmokeExtinction = 0.235f;
constexpr float LocalFogSmokeExtinction = 7.0f;
const FName ExtinctionParameter(TEXT("ReplaySmokeExtinction"));

#if WITH_EDITOR
// Source2Viewer KV3: named parallel streams, with one vector per line or four
// scalars per line. Reject malformed streams rather than shifting the sample indices.
TArray<FString> ReadSnapshotStream(const TArray<FString>& Lines, const TCHAR* Name)
{
	TArray<FString> Result;
	const FString Key = FString::Printf(TEXT("name = \"%s\""), Name);
	bool bFound = false;
	for (const FString& Line : Lines)
	{
		if (!bFound)
		{
			bFound = Line.Contains(Key);
			continue;
		}
		FString Value = Line.TrimStartAndEnd();
		if (Value.StartsWith(TEXT("]")))
		{
			return Result;
		}
		if (Value == TEXT("[") || Value == TEXT("values =") || Value.StartsWith(TEXT("type =")))
		{
			continue;
		}
		Value.ReplaceInline(TEXT("["), TEXT(""));
		Value.ReplaceInline(TEXT("]"), TEXT(""));
		TArray<FString> Tokens;
		Value.ParseIntoArray(Tokens, TEXT(","), true);
		for (FString& Token : Tokens)
		{
			Token.TrimStartAndEndInline();
			if (!Token.IsNumeric() && !Token.Contains(TEXT("e"), ESearchCase::IgnoreCase))
			{
				return {};
			}
			Result.Add(MoveTemp(Token));
		}
		if (Result.Num() > 4800)
		{
			return {};
		}
	}
	return {};
}

template <typename T>
T* AddSmokeExpression(UMaterial* Material)
{
	T* Node = NewObject<T>(Material);
	Node->Material = Material;
	Material->GetExpressionCollection().AddExpression(Node);
	return Node;
}

UMaterial* MakeSmokeVolumeMaterial(UObject* Outer, UVolumeTexture* Texture, const FLinearColor& Color)
{
	UMaterial* Material = NewObject<UMaterial>(Outer, NAME_None, RF_Transient);
	Material->MaterialDomain = MD_Volume;
	Material->BlendMode = BLEND_Additive;
	Material->SetShadingModel(MSM_DefaultLit);
	Material->bUsedWithHeterogeneousVolumes = true;
	// The heterogeneous ray marcher supplies the absolute position and LWC world-to-local
	// matrix, but does not initialize WorldPosition_NoOffsets or a mesh primitive ID.
	auto* Local = AddSmokeExpression<UMaterialExpressionCustom>(Material);
	Local->OutputType = CMOT_Float3;
	Local->Code = TEXT("return WSMultiplyDemote(GetWorldPosition(Parameters), Parameters.LWCData.WorldToLocal);");
	auto* InverseResolution = AddSmokeExpression<UMaterialExpressionConstant3Vector>(Material);
	InverseResolution->Constant = FLinearColor(1.0f / DensityX, 1.0f / DensityY, 1.0f / DensityZ);
	auto* Normalize = AddSmokeExpression<UMaterialExpressionMultiply>(Material);
	Normalize->A.Connect(0, Local);
	Normalize->B.Connect(0, InverseResolution);
	auto* UVW = AddSmokeExpression<UMaterialExpressionAdd>(Material);
	UVW->A.Connect(0, Normalize);
	UVW->ConstB = 0.5f; // UHeterogeneousVolume is pivoted at its centroid.
	auto* Density = AddSmokeExpression<UMaterialExpressionTextureSampleParameterVolume>(Material);
	Density->ParameterName = TEXT("ReplaySmokeDensity");
	Density->Texture = Texture;
	Density->AutoSetSampleType();
	Density->MipValueMode = TMVM_MipLevel;
	Density->ConstMipValue = 0;
	Density->Coordinates.Connect(0, UVW);
	auto* Extinction = AddSmokeExpression<UMaterialExpressionScalarParameter>(Material);
	Extinction->ParameterName = ExtinctionParameter;
	Extinction->DefaultValue = VoxelSmokeExtinction;
	auto* Weighted = AddSmokeExpression<UMaterialExpressionMultiply>(Material);
	Weighted->A.Connect(1, Density); // Red channel: density in [0, 1].
	Weighted->B.Connect(0, Extinction);
	auto* Albedo = AddSmokeExpression<UMaterialExpressionConstant3Vector>(Material);
	Albedo->Constant = Color * 0.75f;
	Material->GetEditorOnlyData()->BaseColor.Connect(0, Albedo);
	// MD_Volume's legacy Extinction input is represented by SubsurfaceColor.
	Material->GetEditorOnlyData()->SubsurfaceColor.Connect(0, Weighted);
	Material->PostEditChange();
	return Material;
}
#endif
}

FString C2U::LoadReplayVisualAsset(const TCHAR* RelativePath, const TCHAR* Filters)
{
	FString Cache;
	if (!FParse::Value(FCommandLine::Get(), TEXT("C2USourceFxCache="), Cache) || Cache.IsEmpty())
	{
		const FString Local = FPlatformMisc::GetEnvironmentVariable(TEXT("LOCALAPPDATA"));
		Cache = FPaths::Combine(Local.IsEmpty() ? FPaths::ProjectSavedDir() : Local, TEXT("C2U/sourcefx-v1"));
	}
	Cache = FPaths::ConvertRelativePathToFull(Cache);
	const FString Path = FPaths::Combine(Cache, RelativePath);
	if (FPaths::FileExists(Path))
	{
		return Path;
	}
	const FString Tool = SourceViewerPath();
	if (!Tool.IsEmpty() && !Cache.Contains(TEXT("\"")) && IFileManager::Get().MakeDirectory(*Cache, true))
	{
		const FString Args = FString::Printf(TEXT("-i steam:730/game/csgo/pak01_dir.vpk -d -q -o \"%s\" -f \"%s\""), *Cache, Filters);
		int32 Status = INDEX_NONE;
		FString Error;
		if (FPlatformProcess::ExecProcess(*Tool, *Args, &Status, nullptr, &Error) && Status == 0 && FPaths::FileExists(Path))
		{
			return Path;
		}
		UE_LOG(LogC2USourceVisuals, Warning, TEXT("Local Source 2 export failed for %s (%d): %s"), RelativePath, Status, *Error.Left(512));
	}
	else
	{
		UE_LOG(LogC2USourceVisuals, Warning, TEXT("Missing local Source 2 visual: %s. Use -C2USourceFxCache= or C2U_SOURCE2VIEWER."), RelativePath);
	}
	return {};
}

void C2U::UpdateReplaySmoke(AActor& Replay, const FScene& Scene, double Tick)
{
	UC2UReplaySmoke* Smoke = Replay.FindComponentByClass<UC2UReplaySmoke>();
	if (!Smoke)
	{
		Smoke = NewObject<UC2UReplaySmoke>(&Replay);
		Replay.AddInstanceComponent(Smoke);
		Smoke->RegisterComponent();
	}
	Smoke->Update(Scene, Tick);
}

void C2U::ResetReplaySmoke(AActor& Replay)
{
	if (UC2UReplaySmoke* Smoke = Replay.FindComponentByClass<UC2UReplaySmoke>())
	{
		Smoke->Reset();
	}
}

void UC2UReplaySmoke::LoadSourceShape()
{
	bTriedSourceShape = true;
#if WITH_EDITOR
	const FString Snapshot = C2U::LoadReplayVisualAsset(
		TEXT("particles/explosions_fx/smokegrenade/weapon_smokegrenade_pointcloud_col.vsnap"),
		TEXT("particles/explosions_fx/smokegrenade/weapon_smokegrenade_pointcloud_col.vsnap_c,materials/dev/smoke_volume_cs.vmat_c"));
	TArray<FString> Lines;
	if (Snapshot.IsEmpty() || !FFileHelper::LoadFileToStringArray(Lines, *Snapshot))
	{
		return;
	}
	const TArray<FString> Positions = ReadSnapshotStream(Lines, TEXT("position"));
	const TArray<FString> Radii = ReadSnapshotStream(Lines, TEXT("radius"));
	const TArray<FString> Opacities = ReadSnapshotStream(Lines, TEXT("opacity"));
	if (Radii.IsEmpty() || Positions.Num() != Radii.Num() * 3 || Opacities.Num() != Radii.Num())
	{
		UE_LOG(LogC2USourceVisuals, Warning, TEXT("Malformed smoke snapshot: position/radius/opacity streams do not match"));
		return;
	}

	struct FDensitySample { FVector Position; double Radius; double Opacity; };
	TArray<FDensitySample> Samples;
	FBox Bounds(ForceInit);
	for (int32 Index = 0; Index < Radii.Num(); ++Index)
	{
		const FVector Position(FCString::Atod(*Positions[Index * 3]), -FCString::Atod(*Positions[Index * 3 + 1]),
			FCString::Atod(*Positions[Index * 3 + 2]));
		const double Radius = FCString::Atod(*Radii[Index]);
		const double Opacity = FCString::Atod(*Opacities[Index]);
		if (Position.ContainsNaN() || Position.GetAbsMax() > 512.0 || !(Radius > 0.0 && Radius <= 128.0)
			|| !(Opacity >= 0.0 && Opacity <= 4.0))
		{
			UE_LOG(LogC2USourceVisuals, Warning, TEXT("Invalid smoke snapshot sample %d"), Index);
			return;
		}
		Samples.Add({Position, Radius, Opacity});
		Bounds += Position - FVector(Radius);
		Bounds += Position + FVector(Radius);
	}

	// The preview is a point cloud, not a dense field. Rasterize all authored
	// position/radius/opacity samples with compact kernels into one R8 3D mip.
	// A padding ring leaves the texture edge empty; the UE volume ray marches it.
	Bounds = Bounds.ExpandBy(10.0);
	const FVector CellSize = Bounds.GetSize() / FVector(DensityX, DensityY, DensityZ);
	TArray<float> Density;
	Density.SetNumZeroed(DensityX * DensityY * DensityZ);
	for (const FDensitySample& Sample : Samples)
	{
		const FVector Min = (Sample.Position - FVector(Sample.Radius) - Bounds.Min) / CellSize;
		const FVector Max = (Sample.Position + FVector(Sample.Radius) - Bounds.Min) / CellSize;
		const double InvRadiusSquared = 1.0 / FMath::Square(Sample.Radius);
		for (int32 Z = FMath::Max(0, FMath::FloorToInt32(Min.Z)); Z <= FMath::Min(DensityZ - 1, FMath::FloorToInt32(Max.Z)); ++Z)
		{
			for (int32 Y = FMath::Max(0, FMath::FloorToInt32(Min.Y)); Y <= FMath::Min(DensityY - 1, FMath::FloorToInt32(Max.Y)); ++Y)
			{
				for (int32 X = FMath::Max(0, FMath::FloorToInt32(Min.X)); X <= FMath::Min(DensityX - 1, FMath::FloorToInt32(Max.X)); ++X)
				{
					const FVector P = Bounds.Min + CellSize * FVector(X + 0.5, Y + 0.5, Z + 0.5);
					const double Kernel = FMath::Max(0.0, 1.0 - FVector::DistSquared(Sample.Position, P) * InvRadiusSquared);
					Density[(Z * DensityY + Y) * DensityX + X] += Sample.Opacity * FMath::Square(Kernel);
				}
			}
		}
	}
	UVolumeTexture* Texture = UVolumeTexture::CreateTransient(DensityX, DensityY, DensityZ, PF_G8);
	if (!Texture)
	{
		return;
	}
	Texture->SRGB = false;
	Texture->AddressMode = TA_Clamp;
	Texture->Filter = TF_Bilinear;
	Texture->NeverStream = true;
	FTexture2DMipMap& Mip = Texture->GetPlatformData()->Mips[0];
	uint8* Texels = static_cast<uint8*>(Mip.BulkData.Lock(LOCK_READ_WRITE));
	int32 NonEmpty = 0;
	for (int32 Index = 0; Index < Density.Num(); ++Index)
	{
		Texels[Index] = static_cast<uint8>(FMath::RoundToInt(255.0f * (1.0f - FMath::Exp(-0.5f * Density[Index]))));
		NonEmpty += Texels[Index] != 0;
	}
	Mip.BulkData.Unlock();
	if (NonEmpty == 0)
	{
		UE_LOG(LogC2USourceVisuals, Warning, TEXT("Smoke snapshot produced no density"));
		return;
	}
	Texture->UpdateResource();
	ShapeCenter = Bounds.GetCenter() * SourceInch;
	ShapeVoxelSize = CellSize * SourceInch;
	const FString Material = C2U::LoadReplayVisualAsset(TEXT("materials/dev/smoke_volume_cs.vmat"), TEXT("materials/dev/smoke_volume_cs.vmat_c"));
	if (!Material.IsEmpty() && FFileHelper::LoadFileToStringArray(Lines, *Material))
	{
		for (FString Line : Lines)
		{
			Line.ReplaceInline(TEXT("\""), TEXT(""));
			Line = Line.TrimStartAndEnd();
			if (Line.RemoveFromStart(TEXT("g_flDensity")))
			{
				const float MaterialDensity = FCString::Atof(*Line);
				if (FMath::IsFinite(MaterialDensity) && MaterialDensity > 0.0f)
				{
					SourceDensity = FMath::Clamp(MaterialDensity, 0.1f, 1.0f);
				}
			}
			else if (Line.RemoveFromStart(TEXT("g_vSmokeColor")))
			{
				TArray<FString> Channels;
				Line.ReplaceInline(TEXT("["), TEXT(""));
				Line.ReplaceInline(TEXT("]"), TEXT(""));
				Line.ParseIntoArrayWS(Channels);
				if (Channels.Num() >= 3)
				{
					const FLinearColor Color(FCString::Atof(*Channels[0]), FCString::Atof(*Channels[1]), FCString::Atof(*Channels[2]));
					if (FMath::IsFinite(Color.R) && FMath::IsFinite(Color.G) && FMath::IsFinite(Color.B))
					{
						SmokeColor = Color.GetClamped();
					}
				}
			}
		}
	}
	VolumeMaterial = MakeSmokeVolumeMaterial(this, Texture, SmokeColor);
	UE_LOG(LogC2USourceVisuals, Display, TEXT("Replay smoke: %d snapshot samples -> %dx%dx%d density texture (%d nonzero voxels)"),
		Samples.Num(), DensityX, DensityY, DensityZ, NonEmpty);
#else
	UE_LOG(LogC2USourceVisuals, Display, TEXT("Cooked replay smoke uses the local fog fallback; the voxel material requires an editor target (-game supported)"));
#endif
}

void UC2UReplaySmoke::DrawVolume(int32& Used, const FVector& Center, const FQuat& Rotation, double Expansion, float Fade)
{
	if (!VolumeMaterial)
	{
		// Preserve visible smoke when the local snapshot is unavailable or running
		// a cooked target without a precompiled voxel material.
		if (!FallbackVolumes.IsValidIndex(Used))
		{
			ULocalFogVolumeComponent* Fog = NewObject<ULocalFogVolumeComponent>(GetOwner(), NAME_None, RF_Transient);
			GetOwner()->AddInstanceComponent(Fog);
			Fog->SetFogAlbedo(SmokeColor);
			Fog->SetFogPhaseG(0.15f);
			Fog->SetHeightFogFalloff(60.0f);
			FallbackVolumes.Add(Fog);
		}
		ULocalFogVolumeComponent* Fog = FallbackVolumes[Used++];
		Fog->SetWorldLocation(Center + FVector(0.0, 0.0, 170.0 * Expansion));
		Fog->SetWorldScale3D(FVector(355.0 * Expansion / ULocalFogVolumeComponent::GetBaseVolumeSize()));
		const float Density = LocalFogSmokeExtinction * SourceDensity * Fade;
		if (!FMath::IsNearlyEqual(Fog->RadialFogExtinction, Density, 0.03f))
		{
			Fog->SetRadialFogExtinction(Density);
			Fog->SetHeightFogExtinction(Density * 0.8f);
		}
		if (!Fog->IsRegistered())
		{
			Fog->RegisterComponent();
		}
		return;
	}
	if (!Volumes.IsValidIndex(Used))
	{
		UHeterogeneousVolumeComponent* Volume = NewObject<UHeterogeneousVolumeComponent>(GetOwner(), NAME_None, RF_Transient);
		GetOwner()->AddInstanceComponent(Volume);
		Volume->bPivotAtCentroid = true;
		// The volume proxy uses CastShadow to enter the native volumetric shadow pass.
		Volume->SetCastShadow(true);
		Volume->SetMaterial(0, UMaterialInstanceDynamic::Create(VolumeMaterial, Volume));
		Volume->SetVolumeResolution(FIntVector(DensityX, DensityY, DensityZ));
		Volumes.Add(Volume);
	}
	UHeterogeneousVolumeComponent* Volume = Volumes[Used++];
	Volume->SetWorldLocationAndRotation(Center, Rotation);
	Volume->SetWorldScale3D(ShapeVoxelSize * Expansion);
	// Match fade to the replay tick, not the render clock; seeking is deterministic.
	if (UMaterialInstanceDynamic* Instance = Cast<UMaterialInstanceDynamic>(Volume->GetMaterial(0)))
	{
		Instance->SetScalarParameterValue(ExtinctionParameter, VoxelSmokeExtinction * SourceDensity * Fade);
	}
	if (!Volume->IsRegistered())
	{
		Volume->RegisterComponent();
	}
}

void UC2UReplaySmoke::Reset()
{
	IndexedScene = nullptr;
	Windows.Reset();
	for (ULocalFogVolumeComponent* Fog : FallbackVolumes)
	{
		if (Fog->IsRegistered())
		{
			Fog->UnregisterComponent();
		}
	}
	for (UHeterogeneousVolumeComponent* Volume : Volumes)
	{
		if (Volume->IsRegistered())
		{
			Volume->UnregisterComponent();
		}
	}
}

void UC2UReplaySmoke::Update(const C2U::FScene& Scene, double Tick)
{
	if (IndexedScene != &Scene)
	{
		IndexedScene = &Scene;
		Windows.Reset();
		TMap<int64, int32> Active;
		for (const C2U::FEvent& Event : Scene.Events)
		{
			if (Event.Name == "round_start")
			{
				for (const auto& Pair : Active)
				{
					Windows[Pair.Value].End = FMath::Min(Windows[Pair.Value].End, static_cast<double>(Event.Tick));
				}
				Active.Reset();
				continue;
			}
			if (Event.Name != "smokegrenade_detonate" && Event.Name != "smokegrenade_expired")
			{
				continue;
			}
			const C2U::FValue* Entity = Event.Find("entityid");
			const int64 Id = Entity && Entity->Kind == C2U::FValue::EKind::Int ? Entity->Int : -1;
			if (const int32* Index = Active.Find(Id))
			{
				Windows[*Index].End = FMath::Min(Windows[*Index].End, static_cast<double>(Event.Tick));
				Active.Remove(Id);
			}
			if (Event.Name != "smokegrenade_detonate")
			{
				continue;
			}
			const C2U::FValue* Position = Event.Find("position");
			if (Position && Position->Kind == C2U::FValue::EKind::Vec3)
			{
				const FVector Center(Position->Vec3.X, Position->Vec3.Y, Position->Vec3.Z);
				if (!Center.ContainsNaN())
				{
					const int32 Index = Windows.Add({Event.Tick, Event.Tick + SmokeLifetime * Scene.Meta.TickRate, Center});
					if (Id >= 0)
					{
						Active.Add(Id, Index);
					}
				}
			}
		}
		if (!Windows.IsEmpty() && !bTriedSourceShape)
		{
			LoadSourceShape();
		}
	}

	int32 Used = 0;
	const int32 Last = Algo::UpperBoundBy(Windows, Tick, &FWindow::Start);
	const double EarliestTick = Tick - SmokeLifetime * Scene.Meta.TickRate;
	for (int32 Index = Last - 1; Index >= 0 && Used < MaxClouds; --Index)
	{
		const FWindow& Window = Windows[Index];
		if (Window.Start < EarliestTick)
		{
			break;
		}
		if (Tick >= Window.End)
		{
			continue;
		}
		const double Age = (Tick - Window.Start) / Scene.Meta.TickRate;
		const double Remaining = (Window.End - Tick) / Scene.Meta.TickRate;
		const float Fade = FMath::SmoothStep(0.0, 0.6, Age) * FMath::SmoothStep(0.0, 1.1, Remaining);
		if (Fade < 0.01f)
		{
			continue;
		}
		// Only the event time and origin are recorded; the growing cloud uses the
		// static Source 2 preview field, not the game's live voxel simulation.
		const double Expansion = FMath::Lerp(0.25, 1.0, FMath::SmoothStep(0.0, 2.0, Age));
		const FQuat Yaw(FVector::UpVector, FMath::Fmod(static_cast<uint32>(Window.Start) * 2.3999632297, UE_DOUBLE_TWO_PI));
		DrawVolume(Used, Window.Position + Yaw.RotateVector(ShapeCenter * Expansion), Yaw, Expansion, Fade);
	}
	for (int32 Index = Used; Index < FallbackVolumes.Num(); ++Index)
	{
		if (FallbackVolumes[Index]->IsRegistered())
		{
			FallbackVolumes[Index]->UnregisterComponent();
		}
	}
	for (int32 Index = Used; Index < Volumes.Num(); ++Index)
	{
		if (Volumes[Index]->IsRegistered())
		{
			Volumes[Index]->UnregisterComponent();
		}
	}
}
