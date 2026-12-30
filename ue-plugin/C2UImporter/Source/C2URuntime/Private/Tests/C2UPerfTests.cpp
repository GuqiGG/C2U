// Memory and seek cost of a full replay, loaded the way the standalone viewer loads it.
//
//   C2U_PERF_SCENE=<scene.c2u> (default: target/play/spirit-vs-heroic-m2-mirage.c2u)
//   C2U_PERF_MAP=<map.gltf>    (default: the scene's map in %LOCALAPPDATA%/C2U/maps)
//
// Logs process memory after each stage, what the textures and meshes hold, and the time
// of random seeks (the timeline drag). Results: target/ue-automation/<group>/index.json.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "C2UMapActor.h"
#include "C2UReplayActor.h"
#include "C2UWeaponModel.h"
#include "C2UPlayerProxy.h"
#include "C2UPlayerController.h"
#include "Camera/PlayerCameraManager.h"
#include "Components/PoseableMeshComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "C2USceneFile.h"
#include "Engine/Engine.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "Engine/Texture2D.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Engine/World.h"
#include "Async/TaskGraphInterfaces.h"
#include "HAL/PlatformMemory.h"
#include "HAL/PlatformProcess.h"
#include "HAL/LowLevelMemTracker.h"
#include "Math/RandomStream.h"
#include "Misc/App.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "RenderingThread.h"
#include "RHI.h"
#include "UObject/UObjectIterator.h"
#include "UObject/ReferenceChainSearch.h"

namespace
{
FString MemoryLine(const TCHAR* Stage)
{
	const FPlatformMemoryStats Stats = FPlatformMemory::GetStats();
	FTextureMemoryStats Gpu;
	RHIGetTextureMemoryStats(Gpu);
	return FString::Printf(TEXT("memory %-14s physical %6.0f MB (peak %6.0f)  commit %6.0f MB (peak %6.0f)  textures(RHI) %6.0f MB  system commit free %6.0f MB"),
		Stage, Stats.UsedPhysical / 1048576.0, Stats.PeakUsedPhysical / 1048576.0,
		Stats.UsedVirtual / 1048576.0, Stats.PeakUsedVirtual / 1048576.0,
		Gpu.StreamingMemorySize / 1048576.0 + Gpu.NonStreamingMemorySize / 1048576.0,
		Stats.AvailableVirtual / 1048576.0);
}

FString TextureOwners()
{
	// Who holds the textures: outer chain class (first non-package outer) and a name sample.
	TMap<FString, TPair<int32, double>> ByOwner;
	for (TObjectIterator<UTexture2D> It; It; ++It)
	{
		const UObject* Outer = It->GetOuter();
		FString Key = Outer ? Outer->GetClass()->GetName() : FString(TEXT("none"));
		if (Outer && Outer->GetOuter() && !Outer->GetOuter()->IsA<UPackage>())
		{
			Key += TEXT("<") + Outer->GetOuter()->GetClass()->GetName();
		}
		Key += It->HasAnyFlags(RF_Transient) ? TEXT(" transient") : TEXT("");
		auto& Entry = ByOwner.FindOrAdd(Key);
		++Entry.Key;
		Entry.Value += It->GetResourceSizeBytes(EResourceSizeMode::EstimatedTotal) / 1048576.0;
	}
	ByOwner.ValueSort([](const auto& A, const auto& B) { return A.Value > B.Value; });
	// Material textures by the owning MID's parent material and by size.
	TMap<FString, TPair<int32, double>> ByParent;
	TMap<int32, int32> BySize;
	for (TObjectIterator<UTexture2D> It; It; ++It)
	{
		const UMaterialInstanceDynamic* Mid = Cast<UMaterialInstanceDynamic>(It->GetOuter());
		if (!Mid)
		{
			continue;
		}
		const FString Parent = Mid->Parent ? Mid->Parent->GetName() : FString(TEXT("none"));
		auto& Entry = ByParent.FindOrAdd(Parent);
		++Entry.Key;
		Entry.Value += It->GetResourceSizeBytes(EResourceSizeMode::EstimatedTotal) / 1048576.0;
		++BySize.FindOrAdd(FMath::Max(It->GetSizeX(), It->GetSizeY()));
	}
	ByParent.ValueSort([](const auto& A, const auto& B) { return A.Value > B.Value; });
	FString Parents = TEXT("  | MID parents:");
	for (const auto& Pair : ByParent)
	{
		Parents += FString::Printf(TEXT("  [%s: %d tex, %.0f MB]"), *Pair.Key, Pair.Value.Key, Pair.Value.Value);
	}
	BySize.KeySort([](int32 A, int32 B) { return A > B; });
	Parents += TEXT("  | sizes:");
	for (const auto& Pair : BySize)
	{
		Parents += FString::Printf(TEXT(" %d:%d"), Pair.Key, Pair.Value);
	}
	// Which meshes the material textures belong to (outer chain), and how many copies.
	TMap<FString, TPair<int32, double>> ByMesh;
	TMap<FString, TSet<const UObject*>> MeshInstances;
	for (TObjectIterator<UTexture2D> It; It; ++It)
	{
		const UObject* Owner = It->GetOuter();
		while (Owner && !Owner->IsA<UStaticMesh>() && !Owner->IsA<USkeletalMesh>() && !Owner->IsA<UPackage>())
		{
			Owner = Owner->GetOuter();
		}
		FString Name = Owner ? Owner->GetName() : FString(TEXT("?"));
		// Strip glTFRuntime's numeric suffixes so copies of one model group together.
		int32 Cut = Name.Len();
		while (Cut > 0 && (FChar::IsDigit(Name[Cut - 1]) || Name[Cut - 1] == TEXT('_'))) { --Cut; }
		Name = (Owner ? Owner->GetClass()->GetName() + TEXT(":") : FString()) + Name.Left(Cut);
		auto& Entry = ByMesh.FindOrAdd(Name);
		++Entry.Key;
		Entry.Value += It->GetResourceSizeBytes(EResourceSizeMode::EstimatedTotal) / 1048576.0;
		MeshInstances.FindOrAdd(Name).Add(Owner);
	}
	ByMesh.ValueSort([](const auto& A, const auto& B) { return A.Value > B.Value; });
	FString Meshes = TEXT("  | by mesh:");
	int32 MeshShown = 0;
	for (const auto& Pair : ByMesh)
	{
		if (MeshShown++ == 12) break;
		Meshes += FString::Printf(TEXT("  [%s x%d: %d tex, %.0f MB]"), *Pair.Key, MeshInstances[Pair.Key].Num(), Pair.Value.Key, Pair.Value.Value);
	}
	FString Out = TEXT("texture owners:");
	int32 Shown = 0;
	for (const auto& Pair : ByOwner)
	{
		if (Shown++ == 8) break;
		Out += FString::Printf(TEXT("  [%s: %d, %.0f MB]"), *Pair.Key, Pair.Value.Key, Pair.Value.Value);
	}
	return Out + Parents;
}

FString AssetLines()
{
	int32 Textures = 0, Uncompressed = 0, Streaming = 0;
	double TextureMB = 0.0, UncompressedMB = 0.0;
	TMap<FString, double> ByFormat;
	for (TObjectIterator<UTexture2D> It; It; ++It)
	{
		const double MB = It->GetResourceSizeBytes(EResourceSizeMode::EstimatedTotal) / 1048576.0;
		++Textures;
		TextureMB += MB;
		const EPixelFormat Format = It->GetPixelFormat();
		ByFormat.FindOrAdd(GetPixelFormatString(Format)) += MB;
		if (Format == PF_B8G8R8A8 || Format == PF_R8G8B8A8 || Format == PF_FloatRGBA || Format == PF_A32B32G32R32F)
		{
			++Uncompressed;
			UncompressedMB += MB;
		}
		Streaming += It->IsStreamable() ? 1 : 0;
	}
	int32 Meshes = 0, CpuMeshes = 0;
	double MeshMB = 0.0;
	for (TObjectIterator<UStaticMesh> It; It; ++It)
	{
		++Meshes;
		CpuMeshes += It->bAllowCPUAccess ? 1 : 0;
		MeshMB += It->GetResourceSizeBytes(EResourceSizeMode::EstimatedTotal) / 1048576.0;
	}
	int32 Skeletal = 0;
	double SkeletalMB = 0.0;
	for (TObjectIterator<USkeletalMesh> It; It; ++It)
	{
		++Skeletal;
		SkeletalMB += It->GetResourceSizeBytes(EResourceSizeMode::EstimatedTotal) / 1048576.0;
	}
	FString Formats;
	ByFormat.ValueSort([](double A, double B) { return A > B; });
	for (const auto& Pair : ByFormat)
	{
		Formats += FString::Printf(TEXT(" %s=%.0fMB"), *Pair.Key, Pair.Value);
	}
	return FString::Printf(TEXT("assets: %d textures %.0f MB (%d uncompressed %.0f MB, %d streamable) by format:%s | %d static meshes %.0f MB (%d with CPU copy) | %d skeletal %.0f MB"),
		Textures, TextureMB, Uncompressed, UncompressedMB, Streaming, *Formats, Meshes, MeshMB, CpuMeshes, Skeletal, SkeletalMB);
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UPerfReplayTest, "C2U.Perf.Replay",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UPerfReplayTest::RunTest(const FString& Parameters)
{
	FString ScenePath = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_PERF_SCENE"));
	if (ScenePath.IsEmpty())
	{
		ScenePath = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir() / TEXT("../target/play/spirit-vs-heroic-m2-mirage.c2u"));
	}
	if (!FPaths::FileExists(ScenePath))
	{
		AddWarning(TEXT("No perf scene: ") + ScenePath);
		return true;
	}
	AddInfo(MemoryLine(TEXT("start")));

	UWorld* World = UWorld::CreateWorld(EWorldType::Game, false, TEXT("C2UPerfWorld"));
	FWorldContext& Context = GEngine->CreateNewWorldContext(EWorldType::Game);
	Context.SetCurrentWorld(World);
	ON_SCOPE_EXIT
	{
		GEngine->DestroyWorldContext(World);
		World->DestroyWorld(false);
		CollectGarbage(RF_NoFlags, true);
		FlushRenderingCommands();
	};

	AC2UReplayActor* Replay = World->SpawnActor<AC2UReplayActor>();
	Replay->MapFile.FilePath = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_PERF_MAP"));
	FString Error;
	double T0 = FPlatformTime::Seconds();
	if (!Replay->LoadScene(ScenePath, Error))
	{
		AddError(Error);
		return false;
	}
	AddInfo(FString::Printf(TEXT("scene loaded in %.1f s"), FPlatformTime::Seconds() - T0));
	AddInfo(MemoryLine(TEXT("scene")));

	// As the viewer: collision for the camera, reduced textures (C2UPreview / switching).
	T0 = FPlatformTime::Seconds();
	if (!Replay->LoadMapForScene(true, Error, /*bUseSwitchMemoryBudget=*/true))
	{
		AddError(Error);
		return false;
	}
	FlushRenderingCommands();
	AddInfo(FString::Printf(TEXT("map loaded in %.1f s"), FPlatformTime::Seconds() - T0));
	AddInfo(MemoryLine(TEXT("map")));
	AddInfo(AssetLines());
	AddInfo(TextureOwners());

	const C2U::FScene& Scene = *Replay->GetScene();
	FRandomStream Random(1234);
	TArray<double> Times;
	for (int32 Seek = 0; Seek < 20; ++Seek)
	{
		const double Tick = Random.FRandRange(Scene.Meta.FirstTick, Scene.Meta.LastTick);
		const double Start = FPlatformTime::Seconds();
		Replay->SetPlaybackTick(Tick);
		Times.Add((FPlatformTime::Seconds() - Start) * 1000.0);
		if (Seek % 5 == 4)
		{
			FlushRenderingCommands();
			AddInfo(MemoryLine(*FString::Printf(TEXT("seek %d"), Seek + 1)));
		}
	}
	// A timeline drag across a quarter of the match: 60 steps while scrubbing, then release.
	TArray<double> Drag;
	const double DragStart = FMath::Lerp(double(Scene.Meta.FirstTick), double(Scene.Meta.LastTick), 0.4);
	const double DragStep = (Scene.Meta.LastTick - Scene.Meta.FirstTick) * 0.25 / 60.0;
	Replay->SetPlaying(true);
	Replay->SetScrubbing(true);
	for (int32 Step = 0; Step < 60; ++Step)
	{
		const double Start = FPlatformTime::Seconds();
		Replay->SetPlaybackTick(DragStart + Step * DragStep);
		Drag.Add((FPlatformTime::Seconds() - Start) * 1000.0);
	}
	const double ReleaseStart = FPlatformTime::Seconds();
	Replay->SetScrubbing(false);
	AddInfo(FString::Printf(TEXT("drag release (load final appearance + GC): %.0f ms"), (FPlatformTime::Seconds() - ReleaseStart) * 1000.0));
	FlushRenderingCommands();
	AddInfo(MemoryLine(TEXT("after drag")));
	const auto Summary = [](TArray<double> Values)
	{
		Values.Sort();
		double Sum = 0.0;
		for (double V : Values) Sum += V;
		return FString::Printf(TEXT("mean %.1f ms  median %.1f  p90 %.1f  max %.1f"), Sum / Values.Num(),
			Values[Values.Num() / 2], Values[Values.Num() * 9 / 10], Values.Last());
	};
	AddInfo(TEXT("random seeks: ") + Summary(Times));
	{
		// Components that hold models on each player: are old ones left behind?
		FString Line = TEXT("components per player (poseable total/visible, skeletal, static):");
		for (const AC2UPlayerProxy* Proxy : Replay->GetProxies())
		{
			TInlineComponentArray<UPoseableMeshComponent*> Poseable(Proxy);
			TInlineComponentArray<USkeletalMeshComponent*> Skeletal(Proxy);
			TInlineComponentArray<UStaticMeshComponent*> Static(Proxy);
			int32 Visible = 0;
			TSet<const USkinnedAsset*> Assets;
			for (const UPoseableMeshComponent* Mesh : Poseable)
			{
				Visible += Mesh->IsVisible() ? 1 : 0;
				Assets.Add(Mesh->GetSkinnedAsset());
			}
			Line += FString::Printf(TEXT(" [%d/%d %d assets, %d, %d]"), Poseable.Num(), Visible, Assets.Num(), Skeletal.Num(), Static.Num());
		}
		AddInfo(Line);
	}
	AddInfo(TEXT("after seeks ") + AssetLines());
	AddInfo(TextureOwners());
	CollectGarbage(RF_NoFlags, true);
	FlushRenderingCommands();
	AddInfo(MemoryLine(TEXT("after GC")));
	// Textures finish destroying only after the render thread released them: a second pass.
	CollectGarbage(RF_NoFlags, true);
	FlushRenderingCommands();
	CollectGarbage(RF_NoFlags, true);
	AddInfo(MemoryLine(TEXT("after GC x3")));
	FMemory::Trim(true);
	AddInfo(MemoryLine(TEXT("after Trim")));
#if ENABLE_LOW_LEVEL_MEM_TRACKER
	// With -llm on the command line: per-tag memory breakdown in the log.
	if (FLowLevelMemTracker::IsEnabled())
	{
		FLowLevelMemTracker::Get().UpdateStatsPerFrame();
		FLowLevelMemTracker::Get().DumpToLog();
	}
#endif
	AddInfo(TEXT("after GC x3 ") + AssetLines());
	{
		// Who keeps the biggest material textures alive: print their reference chains to the log.
		TArray<UTexture2D*> Big;
		for (TObjectIterator<UTexture2D> It; It; ++It)
		{
			if (It->GetOuter() && It->GetOuter()->IsA<UMaterialInstanceDynamic>() && It->GetSizeX() >= 2048)
			{
				Big.Add(*It);
			}
		}
		Big.Sort([](const UTexture2D& A, const UTexture2D& B) { return A.GetSizeX() > B.GetSizeX(); });
		for (int32 I = 0; I < FMath::Min(3, Big.Num()); ++I)
		{
			const UObject* Target = Big[I * FMath::Max(1, Big.Num() / 3)];
			FReferenceChainSearch Search(const_cast<UObject*>(Target), EReferenceChainSearchMode::Shortest | EReferenceChainSearchMode::PrintResults);
			AddInfo(FString::Printf(TEXT("reference chain for %s (%dx%d) printed to the log (LogReferenceChain)"), *Target->GetName(), Big[I]->GetSizeX(), Big[I]->GetSizeY()));
		}
	}
	AddInfo(TEXT("after GC ") + AssetLines());
	AddInfo(TEXT("timeline drag steps: ") + Summary(Drag));

	// Normal playback over weapon switches, as the viewer does it: background imports, with the
	// game-thread callbacks pumped each frame. 1200 frames at 60 fps (20 s of match time).
	UC2UWeaponModel::SetAsyncImports(true);
	TArray<double> Frames;
	const double PlayStart = FMath::Lerp(double(Scene.Meta.FirstTick), double(Scene.Meta.LastTick), 0.15);
	Replay->SetPlaybackTick(PlayStart);
	for (int32 Frame = 0; Frame < 1200; ++Frame)
	{
		const double Start = FPlatformTime::Seconds();
		FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
		Replay->Tick(1.f / 60.f);
		Frames.Add((FPlatformTime::Seconds() - Start) * 1000.0);
		if (Frames.Last() > 150.0)
		{
			UE_LOG(LogTemp, Display, TEXT("[perf] slow frame %d: %.0f ms"), Frame, Frames.Last());
		}
	}
	UC2UWeaponModel::SetAsyncImports(false);
	AddInfo(TEXT("playback frames (async imports, replay update): ") + Summary(Frames));
	FlushRenderingCommands();
	AddInfo(MemoryLine(TEXT("end")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UColdSwitchTest, "C2U.Perf.ColdSwitch",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UColdSwitchTest::RunTest(const FString& Parameters)
{
	const FString ScenePath = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_PERF_SCENE"));
	if (ScenePath.IsEmpty()) { AddError(TEXT("Set C2U_PERF_SCENE to a recorded replay")); return false; }
	UWorld* World = UWorld::CreateWorld(EWorldType::Game, false, TEXT("C2UColdSwitchWorld"));
	GEngine->CreateNewWorldContext(EWorldType::Game).SetCurrentWorld(World);
	ON_SCOPE_EXIT
	{
		UC2UWeaponModel::SetAsyncImports(false);
		GEngine->DestroyWorldContext(World);
		World->DestroyWorld(false);
	};
	AC2UPlayerController* Control = World->SpawnActor<AC2UPlayerController>();
	if (World->GetFirstPlayerController() != Control) { World->AddController(Control); }
	if (!Control->PlayerCameraManager)
	{
		Control->PlayerCameraManager = World->SpawnActor<APlayerCameraManager>();
		Control->PlayerCameraManager->InitializeFor(Control);
	}
	Control->SetViewTarget(Control);
	AC2UReplayActor* Replay = World->SpawnActor<AC2UReplayActor>();
	FString Error;
	if (!Replay->LoadScene(ScenePath, Error)) { AddError(Error); return false; }
	const auto Players = Replay->GetProxies();
	const auto& Scene = *Replay->GetScene();
	Replay->SetPlaybackTick(Scene.Meta.FirstTick + Scene.Meta.TickRate * 62.0);
	const bool bSync = FParse::Param(FCommandLine::Get(), TEXT("C2USyncAgentView"));
	UC2UWeaponModel::SetAsyncImports(!bSync);
	TArray<int32> Alive;
	double ColdViewMs = 0.0, WarmViewMs = 0.0;
	for (int32 Index = 0; Index < Players.Num(); ++Index)
	{
		if (!Replay->CanSpectate(Index)) { continue; }
		Alive.Add(Index);
		const double Start = FPlatformTime::Seconds();
		TestTrue(TEXT("Switch immediately selects the requested living player"), Replay->ViewPlayer(Index) && Control->GetViewTarget() == Players[Index]);
		ColdViewMs = FMath::Max(ColdViewMs, (FPlatformTime::Seconds() - Start) * 1000.0);
	}
	TestTrue(TEXT("The recorded interval contains multiple living POVs"), Alive.Num() >= 2);
	const double Deadline = FPlatformTime::Seconds() + 2.0;
	while (FPlatformTime::Seconds() < Deadline)
	{
		FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
		Replay->Tick(0.f);
		FPlatformProcess::Sleep(0.005f);
	}
	if (!Alive.IsEmpty())
	{
		TestTrue(TEXT("Async completions do not change the last selected POV"), Control->GetViewTarget() == Players[Alive.Last()]);
	}
	for (int32 Index : Alive)
	{
		const double Start = FPlatformTime::Seconds();
		Replay->ViewPlayer(Index);
		WarmViewMs = FMath::Max(WarmViewMs, (FPlatformTime::Seconds() - Start) * 1000.0);
	}
	// Use a separate model to time a rapid weapon request sequence and exercise path replacement.
	AC2UPlayerProxy* WeaponOwner = World->SpawnActor<AC2UPlayerProxy>();
	UC2UWeaponModel* Probe = NewObject<UC2UWeaponModel>(WeaponOwner);
	WeaponOwner->AddInstanceComponent(Probe);
	Probe->RegisterComponent();
	double WeaponRequestMs = 0.0;
	for (const TCHAR* Name : {TEXT("AWP"), TEXT("P250"), TEXT("AK-47")})
	{
		const double Start = FPlatformTime::Seconds();
		Probe->LoadWeapon(Name);
		Probe->GetFirstPersonDuration(EC2UFirstPersonAction::Idle);
		WeaponRequestMs = FMath::Max(WeaponRequestMs, (FPlatformTime::Seconds() - Start) * 1000.0);
	}
	const double WeaponDeadline = FPlatformTime::Seconds() + 10.0;
	while (Probe->IsModelPending() && FPlatformTime::Seconds() < WeaponDeadline)
	{
		FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
		FPlatformProcess::Sleep(0.005f);
	}
	TestFalse(TEXT("Latest weapon request completes after rapid switches"), Probe->IsModelPending());
	AddInfo(FString::Printf(TEXT("Weapon requests including first action lookup: max %.2f ms"), WeaponRequestMs));
	AddInfo(FString::Printf(TEXT("%s, %d POVs: cold switch max %.2f ms, second pass max %.2f ms"),
		bSync ? TEXT("synchronous") : TEXT("asynchronous"), Alive.Num(), ColdViewMs, WarmViewMs));
	return !HasAnyErrors();
}

#endif
