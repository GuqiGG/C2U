// Renders snapshots of a loaded map + demo to PNG so a person can eyeball them:
//  - C2U.Render.MapSnapshots: unlit base colour (albedo), top-down + first person,
//    to check geometry and textures on their own.
//  - C2U.Render.SkySnapshots: the lit result with C2U's sky at several times of day.
//  - C2U.Render.NormalSnapshots and ParallaxSnapshots: paired material detail shots.
//
// Needs a GPU: skipped when running with -nullrhi. Images go to target/ue-snapshots/.

#include "Misc/AutomationTest.h"

#if WITH_EDITOR && WITH_DEV_AUTOMATION_TESTS

#include "C2UMapActor.h"
#include "C2UCombatEffects.h"
#include "C2UReplaySmoke.h"
#include "Components/HeterogeneousVolumeComponent.h"
#include "Engine/VolumeTexture.h"
#include "C2ULocomotion.h"
#include "Engine/SkinnedAsset.h"
#include "C2URagdoll.h"
#include "C2UWeaponModel.h"
#include "Components/PoseableMeshComponent.h"
#include "C2UViewCapture.h"
#include "EngineUtils.h"
#include <algorithm>
#include "C2UPlayerProxy.h"
#include "C2UReplayActor.h"
#include "C2USceneFile.h"
#include "C2USkyActor.h"
#include "C2UStormRain.h"
#include "Camera/CameraComponent.h"
#include "Components/DirectionalLightComponent.h"
#include "Components/LocalLightComponent.h"
#include "Components/SkyLightComponent.h"
#include "Misc/ScopeExit.h"
#include "Components/SceneCaptureComponent2D.h"
#include "Engine/DirectionalLight.h"
#include "Engine/Engine.h"
#include "Engine/SceneCapture2D.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Engine/StaticMesh.h"
#include "Engine/PointLight.h"
#include "Materials/Material.h"
#include "Components/PointLightComponent.h"
#include "TextureResource.h"
#include "Engine/World.h"
#include "SceneInterface.h"
#include "Components/BoxComponent.h"
#include "Engine/Texture2D.h"
#include "Components/StaticMeshComponent.h"
#include "Materials/MaterialInstance.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialParameterCollection.h"
#include "Materials/MaterialParameterCollectionInstance.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformMemory.h"
#include "RHICommandList.h"
#include "RenderingThread.h"
#include "ImageUtils.h"
#include "Misc/App.h"
#include "Misc/FileHelper.h"
#include "HAL/PlatformProcess.h"
#include "Misc/Paths.h"
#include "UObject/GarbageCollection.h"
#if PLATFORM_WINDOWS
#include "Windows/WindowsHWrapper.h"
#else
#include <cstdio>
#endif
#if WITH_EDITOR
#include "AssetCompilingManager.h"
#include "ShaderCompiler.h"
#endif

namespace
{
	FString ProjectRelative(const TCHAR* Path)
	{
		return FPaths::ConvertRelativePathToFull(FPaths::ProjectDir() / Path);
	}

	int32 CountColorChanges(const TArray<FColor>& Before, const TArray<FColor>& After, int32 Threshold)
	{
		int32 Changed = 0;
		for (int32 Index = 0; Index < FMath::Min(Before.Num(), After.Num()); ++Index)
		{
			const FColor A = Before[Index];
			const FColor B = After[Index];
			const int32 Difference = FMath::Abs(int32(A.R) - B.R) + FMath::Abs(int32(A.G) - B.G) + FMath::Abs(int32(A.B) - B.B);
			Changed += Difference >= Threshold;
		}
		return Changed;
	}

	// Captures the current view and writes it as PNG; returns the share of pixels that aren't empty.
	double CaptureToPng(USceneCaptureComponent2D* Capture, const FString& File, bool* bSaved = nullptr, TArray<FColor>* SavedPixels = nullptr)
	{
		Capture->CaptureScene();
		TArray<FColor> Pixels;
		UTextureRenderTarget2D* Target = Capture->TextureTarget;
		if (bSaved)
		{
			*bSaved = false;
		}
		if (!Target->GameThread_GetRenderTargetResource()->ReadPixels(Pixels) || Pixels.IsEmpty())
		{
			return 0.0;
		}
		int64 Filled = 0;
		for (FColor& P : Pixels)
		{
			Filled += (P.R | P.G | P.B) > 8 ? 1 : 0;
			P.A = 255;
		}
		FImageView Image(Pixels.GetData(), Target->SizeX, Target->SizeY);
		const bool bWritten = FImageUtils::SaveImageAutoFormat(*File, Image);
		if (bSaved)
		{
			*bSaved = bWritten;
		}
		if (SavedPixels)
		{
			*SavedPixels = MoveTemp(Pixels);
		}
		return static_cast<double>(Filled) / (Target->SizeX * Target->SizeY);
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UXRayPixelsTest, "C2U.Render.XRayPixels",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UXRayPixelsTest::RunTest(const FString& Parameters)
{
	if (!FApp::CanEverRender()) { return false; }
	UWorld* World = UWorld::CreateWorld(EWorldType::Game, false, TEXT("C2UXRayWorld"));
	GEngine->CreateNewWorldContext(EWorldType::Game).SetCurrentWorld(World);
	ON_SCOPE_EXIT { GEngine->DestroyWorldContext(World); World->DestroyWorld(false); FlushRenderingCommands(); };
	ASceneCapture2D* Camera = World->SpawnActor<ASceneCapture2D>();
	Camera->SetActorLocation(FVector(-400, 0, 85));
	auto* Capture = Camera->GetCaptureComponent2D();
	Capture->bCaptureEveryFrame = Capture->bCaptureOnMovement = false;
	Capture->CaptureSource = SCS_FinalColorLDR;
	Capture->ShowFlags.SetEyeAdaptation(false);
	Capture->TextureTarget = NewObject<UTextureRenderTarget2D>(Camera);
	Capture->TextureTarget->InitAutoFormat(640, 480);
	AActor* Wall = World->SpawnActor<AActor>();
	auto* Surface = NewObject<UStaticMeshComponent>(Wall);
	Wall->SetRootComponent(Surface);
	Surface->SetStaticMesh(LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube")));
	Surface->SetWorldLocation(FVector(0, 0, 85));
	Surface->SetWorldScale3D(FVector(0.2, 6, 5));
	Surface->RegisterComponent();
	for (uint8 Team : {uint8(2), uint8(3)})
	{
		AC2UPlayerProxy* Player = World->SpawnActor<AC2UPlayerProxy>();
		C2U::FPlayerSample Sample;
		Sample.bValid = Sample.bAlive = true;
		Sample.Team = Team;
		Sample.Position = {90.f, Team == 2 ? -93.f : 93.f, 0.f};
		Player->ApplySample(Sample);
		Player->SetReplayXRayEnabled(true);
	}
	auto* Outline = LoadObject<UMaterialInterface>(nullptr, TEXT("/Game/C2U/Materials/M_C2U_ReplayXRay.M_C2U_ReplayXRay"));
	if (!TestNotNull(TEXT("Replay x-ray material"), Outline)) { return false; }
	const FString Output = ProjectRelative(TEXT("../target/ue-snapshots"));
	IFileManager::Get().MakeDirectory(*Output, true);
	TArray<FColor> On, Off;
	CaptureToPng(Capture, Output / TEXT("replay_xray_off.png"), nullptr, &Off);
	Capture->PostProcessSettings.AddBlendable(Outline, 1.0f);
	Capture->PostProcessBlendWeight = 1.f;
	Capture->bAlwaysPersistRenderingState = true;
	World->Tick(LEVELTICK_All, 1.f / 30.f);
	Capture->CaptureScene();
	FlushRenderingCommands();
#if WITH_EDITOR
	if (GShaderCompilingManager) { GShaderCompilingManager->FinishAllCompilation(); }
#endif
	CaptureToPng(Capture, Output / TEXT("replay_xray_on.png"), nullptr, &On);
	int32 Yellow = 0, Blue = 0;
	for (int32 I = 0; I < FMath::Min(On.Num(), Off.Num()); ++I)
	{
		const FColor C = On[I];
		if (C == Off[I]) { continue; }
		Yellow += C.R > C.B + 35 && C.G > C.B + 28;
		Blue += C.B > C.R + 35 && C.G > C.R + 15;
	}
	AddInfo(FString::Printf(TEXT("Occluded silhouettes: %d yellow, %d blue pixels"), Yellow, Blue));
	return TestTrue(TEXT("Both team colors appear through an opaque wall"), Yellow > 40 && Blue > 40);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UWallImpactTest, "C2U.Render.WallImpact",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UWallImpactTest::RunTest(const FString& Parameters)
{
	if (!FApp::CanEverRender()) { AddError(TEXT("Wall-impact regression needs a renderer")); return false; }
	UWorld* World = UWorld::CreateWorld(EWorldType::Game, false, TEXT("C2UWallImpactWorld"));
	GEngine->CreateNewWorldContext(EWorldType::Game).SetCurrentWorld(World);
	ON_SCOPE_EXIT
	{
		GEngine->DestroyWorldContext(World);
		World->DestroyWorld(false);
		FlushRenderingCommands();
	};
	AC2UCombatEffects* Effects = World->SpawnActor<AC2UCombatEffects>();
	ASceneCapture2D* Camera = World->SpawnActor<ASceneCapture2D>();
	USceneCaptureComponent2D* Capture = Camera->GetCaptureComponent2D();
	Capture->bCaptureEveryFrame = false;
	Capture->bCaptureOnMovement = false;
	Capture->CaptureSource = SCS_FinalColorLDR;
	Capture->ShowFlags.SetLighting(false);
	Capture->ShowFlags.SetEyeAdaptation(false);
	Capture->ShowFlags.SetTemporalAA(false);
	UTextureRenderTarget2D* Target = NewObject<UTextureRenderTarget2D>(Camera);
	Target->InitAutoFormat(640, 480);
	Capture->TextureTarget = Target;
	const FVector Position(0, 0, 120);
	const FVector Normal = FVector::BackwardVector;
	const FVector Eye(-125, 30, 146);
	Camera->SetActorLocationAndRotation(Eye, (Position - Eye).Rotation());
	AActor* Wall = World->SpawnActor<AActor>();
	UStaticMeshComponent* Surface = NewObject<UStaticMeshComponent>(Wall);
	Wall->SetRootComponent(Surface);
	Surface->SetStaticMesh(LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube")));
	Surface->SetWorldLocation(Position + FVector(10, 0, 0));
	Surface->SetWorldScale3D(FVector(0.2, 4, 4));
	Surface->RegisterComponent();
	Effects->AddImpact(1.0, Position, Normal, 7);
	Effects->EvaluateAt(1.09, Camera);
	const FString Output = ProjectRelative(TEXT("../target/ue-snapshots"));
	IFileManager::Get().MakeDirectory(*Output, true);
	Capture->CaptureScene();
	FlushRenderingCommands();
#if WITH_EDITOR
	if (GShaderCompilingManager) { GShaderCompilingManager->FinishAllCompilation(); }
#endif
	TArray<FColor> Both, NoDust, NoImpact;
	CaptureToPng(Capture, Output / TEXT("wall-impact.png"), nullptr, &Both);
	int32 DustComponents = 0, MarkComponents = 0;
	for (UPrimitiveComponent* Component : TInlineComponentArray<UPrimitiveComponent*>(Effects))
	{
		if (Component->ComponentHasTag(TEXT("C2U.ImpactDust")))
		{
			++DustComponents;
			Capture->HideComponent(Component);
		}
		MarkComponents += Component->ComponentHasTag(TEXT("C2U.WallMark"));
	}
	CaptureToPng(Capture, Output / TEXT("wall-mark-only.png"), nullptr, &NoDust);
	Capture->HideActorComponents(Effects);
	CaptureToPng(Capture, Output / TEXT("wall-impact-off.png"), nullptr, &NoImpact);
	const int32 DustPixels = CountColorChanges(Both, NoDust, 15);
	const int32 MarkPixels = CountColorChanges(NoDust, NoImpact, 15);
	AddInfo(FString::Printf(TEXT("Wall hit: dust changed %d pixels, mark changed %d pixels"), DustPixels, MarkPixels));
	TestTrue(TEXT("Original white dust is visible"), DustComponents > 0 && DustPixels > 20);
	TestTrue(TEXT("Original bullet hole is visible on the wall"), MarkComponents > 0 && MarkPixels > 8);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UMapSnapshotTest, "C2U.Render.MapSnapshots",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UMapSnapshotTest::RunTest(const FString& Parameters)
{
	if (!FApp::CanEverRender())
	{
		AddInfo(TEXT("Skipped: no renderer (-nullrhi)"));
		return true;
	}
	FString ScenePath = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_TEST_SCENE"));
	if (ScenePath.IsEmpty()) ScenePath = ProjectRelative(TEXT("../target/ue-plugin-tests/scene.c2u"));
	FString MapPath = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_TEST_MAP"));
	if (MapPath.IsEmpty()) MapPath = ProjectRelative(TEXT("../target/ue-plugin-tests/maps/de_mirage/de_mirage.gltf"));
	if (!FPaths::FileExists(ScenePath) || !FPaths::FileExists(MapPath))
	{
		AddWarning(TEXT("Test scene or map missing; run run_tests.ps1 and run_ue_tests.ps1"));
		return true;
	}
	const FString OutDir = ProjectRelative(TEXT("../target/ue-snapshots"));

	UWorld* World = UWorld::CreateWorld(EWorldType::Game, false, TEXT("C2USnapshotWorld"));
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
	FString Error;
	if (!Replay->LoadScene(ScenePath, Error))
	{
		AddError(Error);
		return false;
	}
	Replay->MapFile.FilePath = MapPath;
	AC2UMapActor* Map = Replay->LoadMapForScene(false, Error);
	if (!Map)
	{
		AddError(Error);
		return false;
	}

	const int32 Size = 1600;
	UTextureRenderTarget2D* Target = NewObject<UTextureRenderTarget2D>();
	Target->RenderTargetFormat = RTF_RGBA8;
	Target->InitAutoFormat(Size, Size);
	Target->UpdateResourceImmediate(true);

	ASceneCapture2D* CaptureActor = World->SpawnActor<ASceneCapture2D>();
	USceneCaptureComponent2D* Capture = CaptureActor->GetCaptureComponent2D();
	Capture->TextureTarget = Target;
	Capture->CaptureSource = ESceneCaptureSource::SCS_BaseColor;
	Capture->bCaptureEveryFrame = false;
	Capture->bCaptureOnMovement = false;


	// A moment mid-round so players are spread over the map.
	const C2U::FScene& Scene = *Replay->GetScene();
	Replay->SetPlaybackTick(Scene.Meta.FirstTick + (Scene.Meta.LastTick - Scene.Meta.FirstTick) * 0.37);

	// 1. Top-down overview, +X (scene forward) pointing up in the image.
	const FBox Bounds = Map->GetMapBounds();
	Capture->ProjectionType = ECameraProjectionMode::Orthographic;
	Capture->OrthoWidth = FMath::Max(Bounds.GetSize().X, Bounds.GetSize().Y) * 1.05;
	CaptureActor->SetActorLocationAndRotation(
		FVector(Bounds.GetCenter().X, Bounds.GetCenter().Y, Bounds.Max.Z + 1000.0), FRotator(-90.0, 0.0, 0.0));
#if WITH_EDITOR
	// The editor only starts compiling a material's shaders the first time it is drawn,
	// and draws a checkerboard placeholder until then. Render a few warm-up frames from
	// the overview and wait for compilation so the snapshots show the real materials.
	const double CompileStart = FPlatformTime::Seconds();
	for (int32 WarmUp = 0; WarmUp < 5; ++WarmUp)
	{
		Capture->CaptureScene();
		FlushRenderingCommands();
		if (!GShaderCompilingManager || !GShaderCompilingManager->IsCompiling())
		{
			break;
		}
		GShaderCompilingManager->FinishAllCompilation();
		FAssetCompilingManager::Get().FinishAllCompilation();
	}
	AddInfo(FString::Printf(TEXT("Shader warm-up took %.1fs"), FPlatformTime::Seconds() - CompileStart));
#endif
	const double OverviewFill = CaptureToPng(Capture, OutDir / TEXT("overview.png"));
	AddInfo(FString::Printf(TEXT("overview.png: %.0f%% of pixels show geometry"), OverviewFill * 100.0));
	TestTrue(TEXT("Overview shows the map"), OverviewFill > 0.2);

	// 2. First-person views of a few living players.
	Capture->ProjectionType = ECameraProjectionMode::Perspective;
	Capture->FOVAngle = 90.f;
	int32 Shots = 0;
	for (AC2UPlayerProxy* Proxy : Replay->GetProxies())
	{
		if (Shots >= 4 || Proxy->IsHidden())
		{
			continue;
		}
		Capture->HiddenActors.Reset();
		Capture->HiddenActors.Add(Proxy);
		CaptureActor->SetActorTransform(Proxy->PovCamera->GetComponentTransform());
		const FString File = OutDir / FString::Printf(TEXT("pov_%d.png"), Shots);
		const double Fill = CaptureToPng(Capture, File);
		AddInfo(FString::Printf(TEXT("%s: %s, %.0f%% filled"), *FPaths::GetCleanFilename(File), *Proxy->PlayerName, Fill * 100.0));
		TestTrue(TEXT("First-person view sees the map"), Fill > 0.5);
		++Shots;
	}
	TestTrue(TEXT("Took first-person shots"), Shots > 0);
	return true;
}

// The lit result: C2U's sky actor at several times of day, seen from one player's
// position looking slightly up (sky, clouds, sun light and shadows), plus a high
// oblique view of the whole map. Images: target/ue-snapshots/sky_*.png.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2USkySnapshotTest, "C2U.Render.SkySnapshots",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2USkySnapshotTest::RunTest(const FString& Parameters)
{
	if (!FApp::CanEverRender())
	{
		AddInfo(TEXT("Skipped: no renderer (-nullrhi)"));
		return true;
	}
	const FString ScenePath = ProjectRelative(TEXT("../target/ue-plugin-tests/scene.c2u"));
	FString MapPath = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_TEST_SKY_MAP"));
	if (MapPath.IsEmpty()) { MapPath = ProjectRelative(TEXT("../target/ue-plugin-tests/maps/de_mirage/de_mirage.gltf")); }
	if (!FPaths::FileExists(ScenePath) || !FPaths::FileExists(MapPath))
	{
		AddWarning(TEXT("Test scene or map missing; run run_tests.ps1 and run_ue_tests.ps1"));
		return true;
	}
	const bool bWeatherOnly = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_TEST_WEATHER")) == TEXT("1");
	const FString OutDir = ProjectRelative(TEXT("../target/ue-snapshots"));
	IFileManager::Get().MakeDirectory(*OutDir, true);

	UWorld* World = UWorld::CreateWorld(EWorldType::Game, false, TEXT("C2USkyWorld"));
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
	FString Error;
	if (!Replay->LoadScene(ScenePath, Error))
	{
		AddError(Error);
		return false;
	}
	Replay->MapFile.FilePath = MapPath;
	AC2UMapActor* Map = Replay->LoadMapForScene(/*bBuildCollision=*/true, Error); // collision: to find indoor spots
	if (!Map)
	{
		AddError(Error);
		return false;
	}
	AC2USkyActor* Sky = World->SpawnActor<AC2USkyActor>();
	if (!TestNotNull(TEXT("Sky spawns"), Sky))
	{
		return false;
	}
	// Nothing renders a main view here, which real-time sky capture relies on.
	Sky->bRealTimeSkyCapture = false;
	Sky->UpdateSky();

	UTextureRenderTarget2D* Target = NewObject<UTextureRenderTarget2D>();
	Target->RenderTargetFormat = RTF_RGBA8_SRGB;
	Target->InitAutoFormat(bWeatherOnly ? 1280 : 1600, bWeatherOnly ? 720 : 900);
	Target->UpdateResourceImmediate(true);

	ASceneCapture2D* CaptureActor = World->SpawnActor<ASceneCapture2D>();
	USceneCaptureComponent2D* Capture = CaptureActor->GetCaptureComponent2D();
	Capture->TextureTarget = Target;
	Capture->CaptureSource = ESceneCaptureSource::SCS_FinalToneCurveHDR;
	Capture->bCaptureEveryFrame = false;
	Capture->bCaptureOnMovement = false;
	Capture->bUseRayTracingIfEnabled = true;
	Capture->PostProcessSettings.bOverride_ReflectionMethod = true;
	Capture->PostProcessSettings.ReflectionMethod = EReflectionMethod::Lumen;
	Capture->bAlwaysPersistRenderingState = true; // keep exposure / Lumen / TAA history between captures
	Capture->FOVAngle = 90.f;
	Capture->ShowFlags.SetEyeAdaptation(true);
	Capture->ShowFlags.SetTemporalAA(true);
	Capture->ShowFlags.SetGlobalIllumination(true);
	Capture->ShowFlags.SetLumenGlobalIllumination(true);
	Capture->ShowFlags.SetLumenReflections(true);
	// Adapt quickly: each time of day gets a burst of warm-up frames, not real seconds.
	Capture->PostProcessSettings.bOverride_AutoExposureSpeedUp = true;
	Capture->PostProcessSettings.AutoExposureSpeedUp = 50.f;
	Capture->PostProcessSettings.bOverride_AutoExposureSpeedDown = true;
	Capture->PostProcessSettings.AutoExposureSpeedDown = 50.f;

	// Viewpoint: a living player mid-round, looking 20 degrees up.
	const C2U::FScene& Scene = *Replay->GetScene();
	Replay->SetPlaybackTick(Scene.Meta.FirstTick + (Scene.Meta.LastTick - Scene.Meta.FirstTick) * 0.37);
	const AC2UPlayerProxy* Viewer = nullptr;
	for (AC2UPlayerProxy* Proxy : Replay->GetProxies())
	{
		if (!Proxy->IsHidden())
		{
			Viewer = Proxy;
			break;
		}
	}
	if (!TestNotNull(TEXT("A living player to look from"), Viewer))
	{
		return false;
	}
	const FVector Eye = Viewer->PovCamera->GetComponentLocation();
	const float ViewYaw = Viewer->GetActorRotation().Yaw;

	auto Render = [&](const FString& Name, int32 Frames, TArray<FColor>* Pixels = nullptr)
	{
		const auto CaptureFrames = [&]
		{
			for (int32 I = 0; I < Frames; ++I)
			{
				constexpr float Step = 1.f / 30.f;
				// One engine frame runs all captures: give each its own frame (as the video
				// export does), or tick functions such as Niagara's run only once.
				++GFrameCounter;
				if (World->Scene)
				{
					World->Scene->IncrementFrameNumber();
				}
				World->Tick(LEVELTICK_All, Step);
				Sky->AdvanceStormForView(Capture->GetComponentLocation(), Capture->GetForwardVector(), Step);
				USkyLightComponent::UpdateSkyCaptureContents(World);
				Capture->CaptureScene();
				if (bWeatherOnly && I % 4 == 3)
				{
					FlushRenderingCommands();
				}
			}
		};
		CaptureFrames();
#if WITH_EDITOR
		if (GShaderCompilingManager && GShaderCompilingManager->IsCompiling())
		{
			GShaderCompilingManager->FinishAllCompilation();
			FAssetCompilingManager::Get().FinishAllCompilation();
			CaptureFrames();
		}
#endif
		const double Fill = CaptureToPng(Capture, OutDir / Name, nullptr, Pixels);
		AddInfo(FString::Printf(TEXT("%s: time %05.2f, sun elevation %.1f, azimuth %.1f"), *Name, Sky->TimeOfDay,
			Sky->GetSunElevation(), Sky->GetSunAzimuth()));
		return Fill;
	};

	if (!bWeatherOnly)
	{
		struct FShot { float Hours; const TCHAR* Name; double MinFill; };
		const FShot Shots[] = {
			{7.0f, TEXT("sky_0700_morning.png"), 0.5},
			{12.0f, TEXT("sky_1200_noon.png"), 0.5},
			{17.0f, TEXT("sky_1700_afternoon.png"), 0.5},
			{19.0f, TEXT("sky_1900_sunset.png"), 0.5},
			{23.0f, TEXT("sky_2300_night.png"), 0.05}, // a moonlit night is mostly dark
		};
		CaptureActor->SetActorLocationAndRotation(Eye, FRotator(15.0, ViewYaw, 0.0));
		for (const FShot& Shot : Shots)
		{
			Sky->SetTimeOfDay(Shot.Hours);
			TestTrue(FString::Printf(TEXT("%s rendered"), Shot.Name), Render(Shot.Name, 40) >= Shot.MinFill);
		}

		// Indoors: players standing under a ceiling (geometry within 3 m above their eyes) in
		// the late afternoon. Sunlight must not leak through roofs and ceilings.
		{
			FCollisionQueryParams Query(TEXT("C2UIndoorSearch"), /*bTraceComplex=*/true);
			int32 Found = 0;
			for (const C2U::FPlayerTrack& Track : Scene.Players)
			{
				for (size_t I = 0; I < Track.Num() && Found < 3; I += 997)
				{
					if (!Track.Alive[I] || Track.Airborne[I])
					{
						continue;
					}
					const FVector At(Track.Position[I].X, Track.Position[I].Y, Track.Position[I].Z + AC2UPlayerProxy::StandEyeCm);
					FHitResult Ceiling;
					if (!World->LineTraceSingleByChannel(Ceiling, At, At + FVector(0, 0, 300), ECC_Visibility, Query))
					{
						continue;
					}
					CaptureActor->SetActorLocationAndRotation(At, FRotator(-5.0, Track.Yaw[I], 0.0));
					Sky->SetTimeOfDay(17.0f);
					Render(FString::Printf(TEXT("sky_1700_indoor_%d.png"), Found), 40);
					++Found;
					I += 9000; // spread the shots over the match
				}
			}
			TestTrue(TEXT("Found indoor viewpoints"), Found > 0);
		}

		// Sample the imported lamp intensities and a lamp surface before and after dawn.
		TestTrue(TEXT("Map light fixtures were loaded"), Map->GetNumLights() > 0);
		AddInfo(FString::Printf(TEXT("Map lights: %d"), Map->GetNumLights()));
		Sky->SetTimeOfDay(22.f);
		if (Map->GetNumLights() > 0)
		{
			const ULocalLightComponent* Light = Map->GetLights()[0];
			const float NightIntensity = Light->Intensity;
			const FName EmissiveStrength(TEXT("emissiveStrength"));
			UMaterialInstanceDynamic* LampMaterial = nullptr;
			float NightEmissive = 0.f;
			TInlineComponentArray<UStaticMeshComponent*> MapMeshes(Map);
			for (const UStaticMeshComponent* Mesh : MapMeshes)
			{
				for (UMaterialInterface* Surface : Mesh->GetMaterials())
				{
					UMaterialInstanceDynamic* Material = Cast<UMaterialInstanceDynamic>(Surface);
					if (Material && Material->GetScalarParameterValue(EmissiveStrength, NightEmissive, true)
						&& FMath::IsNearlyEqual(NightEmissive, 100.f))
					{
						LampMaterial = Material;
						break;
					}
				}
				if (LampMaterial)
				{
					break;
				}
			}
			TestTrue(TEXT("Night fixture has its original power"), NightIntensity > 0.f);
			TestNotNull(TEXT("Found a map MID with capped night emissive strength"), LampMaterial);
			Sky->SetTimeOfDay(19.0f);
			TestTrue(TEXT("Sunset fixture remains near its authored power"),
				Light->Intensity <= NightIntensity * 1.1f);
			Sky->SetTimeOfDay(6.f);
			const float DawnIntensity = Light->Intensity;
			Sky->SetTimeOfDay(12.f);
			const float DayIntensity = Light->Intensity;
			TestTrue(TEXT("Local light gains smoothly from night through dawn to noon"),
				NightIntensity < DawnIntensity && DawnIntensity < DayIntensity);
			Map->SetLightIntensityScale(0.5f);
			TestTrue(TEXT("Viewer slider multiplies the compensated power"), FMath::IsNearlyEqual(Light->Intensity, DayIntensity * 0.5f));
			Map->SetLightIntensityScale(0.f);
			TestEqual(TEXT("Viewer slider can turn off a compensated local light"), Light->Intensity, 0.f);
			if (LampMaterial)
			{
				TestTrue(TEXT("Noon lamp surface is brighter than night"), LampMaterial->K2_GetScalarParameterValue(EmissiveStrength) > NightEmissive);
			}
			Map->SetLightIntensityScale(1.f);
			Sky->SetTimeOfDay(22.f);
			TestEqual(TEXT("Night restores the original fixture power"), Light->Intensity, NightIntensity);
			if (LampMaterial)
			{
				TestEqual(TEXT("Night restores the capped emissive strength"), LampMaterial->K2_GetScalarParameterValue(EmissiveStrength), NightEmissive);
			}
		}

		// Measure the center of a traced map wall at fixed exposure, changing only sky fill.
		if (USkyLightComponent* SkyLight = Sky->FindComponentByClass<USkyLightComponent>())
		{
			const FVector WallEye(-186, 3773, -358);
			const FVector TowardWall(-1, 0, 0);
			const FCollisionQueryParams Query(TEXT("C2UNightWall"), /*bTraceComplex=*/true);
			FHitResult Wall;
			const bool bHitWall = World->LineTraceSingleByObjectType(Wall, WallEye, WallEye + TowardWall * 440.0,
				FCollisionObjectQueryParams(ECC_WorldStatic), Query)
				&& Wall.GetActor() == Map && FMath::Abs(Wall.ImpactNormal.Z) < 0.15;
			if (TestTrue(TEXT("Found a map building wall for the night exposure comparison"), bHitWall))
			{
				Sky->SetTimeOfDay(19.5f);
				CaptureActor->SetActorLocationAndRotation(WallEye, TowardWall.Rotation());
				FPostProcessSettings& Exposure = Capture->PostProcessSettings;
				Exposure.bOverride_AutoExposureMinBrightness = true;
				Exposure.bOverride_AutoExposureMaxBrightness = true;
				Exposure.bOverride_AutoExposureBias = true;
				Exposure.AutoExposureMinBrightness = -2.f;
				Exposure.AutoExposureMaxBrightness = -2.f;
				Exposure.AutoExposureBias = 0.f;
				Exposure.bOverride_DynamicGlobalIlluminationMethod = true;
				Exposure.DynamicGlobalIlluminationMethod = EDynamicGlobalIlluminationMethod::Lumen;
				TArray<FColor> NightWall, PreviousFillWall;
				Render(TEXT("sky_1930_wall.png"), 40, &NightWall);
				const float PreviousFill = FMath::Lerp(0.20f, 1.f, FMath::SmoothStep(-16.f, 1.f, Sky->GetSunElevation()));
				TestTrue(TEXT("The night sky light sends less fill to the map"), SkyLight->Intensity < PreviousFill);
				SkyLight->SetIntensity(PreviousFill);
				SkyLight->RecaptureSky();
				Render(TEXT("sky_1930_wall_previous_sky_fill.png"), 60, &PreviousFillWall);
				Sky->UpdateSky();
				Exposure.bOverride_AutoExposureMinBrightness = false;
				Exposure.bOverride_AutoExposureMaxBrightness = false;
				Exposure.bOverride_AutoExposureBias = false;
				Exposure.bOverride_DynamicGlobalIlluminationMethod = false;
				if (TestTrue(TEXT("Captured both fixed-exposure wall frames"),
					NightWall.Num() == Target->SizeX * Target->SizeY && PreviousFillWall.Num() == NightWall.Num()))
				{
					auto CenterLuma = [Target](const TArray<FColor>& Pixels)
					{
						int64 Luma = 0;
						constexpr int32 HalfSize = 24;
						for (int32 Y = Target->SizeY / 2 - HalfSize; Y < Target->SizeY / 2 + HalfSize; ++Y)
						{
							for (int32 X = Target->SizeX / 2 - HalfSize; X < Target->SizeX / 2 + HalfSize; ++X)
							{
								const FColor Pixel = Pixels[Y * Target->SizeX + X];
								Luma += 54 * Pixel.R + 183 * Pixel.G + 19 * Pixel.B;
							}
						}
						return double(Luma) / (256 * FMath::Square(2 * HalfSize));
					};
					const double NightLuma = CenterLuma(NightWall);
					const double PreviousFillLuma = CenterLuma(PreviousFillWall);
					AddInfo(FString::Printf(TEXT("Wall luminance at fixed night exposure: %.2f (previous sky fill %.2f)"), NightLuma, PreviousFillLuma));
					TestTrue(TEXT("Lower sky fill reduces wall brightness at the same night exposure"), NightLuma < PreviousFillLuma);
				}
			}
		}

		// Compare the same fixtures from 4 m away with an unobstructed line of sight.
		{
			FCollisionQueryParams Query(TEXT("C2ULampView"), /*bTraceComplex=*/true);
			int32 LampShots = 0;
			int32 StrongestNoonDifference = 0;
			for (int32 L = 0; L < Map->GetLights().Num() && LampShots < 3; L += 7)
			{
				const FVector Lamp = Map->GetLights()[L]->GetComponentLocation();
				for (int32 A = 0; A < 8; ++A)
				{
					const FVector Cam = Lamp + FRotator(0.0, A * 45.0, 0.0).Vector() * 400.0 - FVector(0, 0, 100);
					FHitResult Blocked;
					if (World->LineTraceSingleByChannel(Blocked, Cam, Lamp, ECC_Visibility, Query))
					{
						continue;
					}
					CaptureActor->SetActorLocationAndRotation(Cam, (Lamp - FVector(0, 0, 150) - Cam).Rotation());
					Sky->SetTimeOfDay(22.f);
					Render(FString::Printf(TEXT("sky_2200_lamp_%d.png"), LampShots), 40);
					Sky->SetTimeOfDay(12.f);
					Capture->PostProcessSettings.bOverride_AutoExposureMinBrightness = true;
					Capture->PostProcessSettings.bOverride_AutoExposureMaxBrightness = true;
					Capture->PostProcessSettings.AutoExposureMinBrightness = 14.5f;
					Capture->PostProcessSettings.AutoExposureMaxBrightness = 14.5f;
					TArray<FColor> On, Off;
					Render(FString::Printf(TEXT("sky_1200_lamp_%d.png"), LampShots), 40, &On);
					Map->SetLightIntensityScale(0.f);
					Render(FString::Printf(TEXT("sky_1200_lamp_off_%d.png"), LampShots), 40, &Off);
					Map->SetLightIntensityScale(1.f);
					Capture->PostProcessSettings.bOverride_AutoExposureMinBrightness = false;
					Capture->PostProcessSettings.bOverride_AutoExposureMaxBrightness = false;
					int32 BrighterPixels = 0;
					for (int32 Pixel = 0; Pixel < FMath::Min(On.Num(), Off.Num()); ++Pixel)
					{
						const int32 Gain = 54 * (int32(On[Pixel].R) - int32(Off[Pixel].R))
							+ 183 * (int32(On[Pixel].G) - int32(Off[Pixel].G)) + 19 * (int32(On[Pixel].B) - int32(Off[Pixel].B));
						BrighterPixels += Gain >= 12 * 256;
					}
					StrongestNoonDifference = FMath::Max(StrongestNoonDifference, BrighterPixels);
					++LampShots;
					break;
				}
			}
			TestTrue(TEXT("Found lamp viewpoints at night and noon"), LampShots > 0);
			AddInfo(FString::Printf(TEXT("Noon fixture increased luminance by at least 12 levels in %d pixels"), StrongestNoonDifference));
			TestTrue(TEXT("Noon fixture visibly lights nearby surfaces"), StrongestNoonDifference >= 300);
		}

		// Looking up at the sky (clouds) at noon and towards the setting sun.
		CaptureActor->SetActorLocationAndRotation(Eye + FVector(0, 0, 3000), FRotator(35.0, ViewYaw, 0.0));
		Sky->SetTimeOfDay(13.0f);
		Render(TEXT("sky_1300_clouds.png"), 40);
		Sky->SetTimeOfDay(18.8f);
		CaptureActor->SetActorRotation(FRotator(8.0, Sky->GetSunAzimuth() + Sky->NorthYaw + 30.0, 0.0));
		Render(TEXT("sky_1850_sunset_clouds.png"), 40);

		// High oblique view over the map in the afternoon: shadows, aerial perspective, clouds.
		Sky->SetTimeOfDay(16.0f);
		const FBox Bounds = Map->GetMapBounds();
		const FVector Center = Bounds.GetCenter();
		const double Span = FMath::Max(Bounds.GetSize().X, Bounds.GetSize().Y);
		CaptureActor->SetActorLocationAndRotation(Center + FVector(-Span * 0.55, -Span * 0.35, Span * 0.45),
			(Center - (Center + FVector(-Span * 0.55, -Span * 0.35, Span * 0.45))).Rotation());
		TestTrue(TEXT("Aerial view rendered"), Render(TEXT("sky_1600_aerial.png"), 40) > 0.5);
	}

	if (bWeatherOnly)
	{
		const FName WetnessName(TEXT("C2UWetness"));
		UMaterialParameterCollection* Weather = LoadObject<UMaterialParameterCollection>(nullptr,
			TEXT("/Game/C2U/Materials/MPC_C2U_Weather.MPC_C2U_Weather"));
		UMaterialParameterCollectionInstance* Wetness = Weather ? World->GetParameterCollectionInstance(Weather) : nullptr;
		const auto HasWetness = [&](float Expected)
		{
			float Value = -1.f;
			return Wetness && Wetness->GetScalarParameterValue(WetnessName, Value) && FMath::IsNearlyEqual(Value, Expected);
		};
		int32 GroundSlots = 0;
		for (const UStaticMeshComponent* Mesh : TInlineComponentArray<UStaticMeshComponent*>(Map))
		{
			for (const UMaterialInterface* Surface : Mesh->GetMaterials())
			{
				const UMaterialInstance* Instance = Cast<UMaterialInstance>(Surface);
				GroundSlots += Instance && Instance->Parent && Instance->Parent->GetName().StartsWith(TEXT("M_C2U_WetGround"));
			}
		}
		TestTrue(TEXT("Mirage floor slots have the wetness shader"), GroundSlots > 0);
		Sky->SetTimeOfDay(13.f);
		FVector FloorEye = Eye;
		FRotator FloorView(-22.0, ViewYaw, 0.0);
		FCollisionQueryParams GroundQuery(SCENE_QUERY_STAT(C2UWeatherGround), true);
		GroundQuery.bReturnFaceIndex = true;
		const FCollisionObjectQueryParams StaticGeometry(ECC_WorldStatic);
		bool bOverWetGround = false;
		for (const C2U::FPlayerTrack& Track : Scene.Players)
		{
			for (size_t SampleIndex = 1000; SampleIndex < Track.Num(); SampleIndex += 173)
			{
				if (!Track.Alive[SampleIndex] || Track.Airborne[SampleIndex])
				{
					continue;
				}
				const C2U::FVec3f& Feet = Track.Position[SampleIndex];
				const FVector At(Feet.X, Feet.Y, Feet.Z + 170.0);
				const FVector Ahead = FRotator(0, Track.Yaw[SampleIndex], 0).Vector();
				const FVector GroundProbe = At + Ahead * 190.0;
				FHitResult Hit;
				if (World->LineTraceTestByObjectType(At + FVector(0, 0, 4200), At, StaticGeometry, GroundQuery)
					|| !World->LineTraceSingleByObjectType(Hit, GroundProbe, GroundProbe - FVector(0, 0, 320), StaticGeometry, GroundQuery)
					|| Hit.ImpactNormal.Z < 0.92 || Hit.GetActor() != Map)
				{
					continue;
				}
				const UPrimitiveComponent* Ground = Hit.GetComponent();
				int32 Section = INDEX_NONE;
				const UMaterialInterface* Surface = Ground->GetMaterialFromCollisionFaceIndex(Hit.FaceIndex, Section);
				if (!Surface && Ground->GetNumMaterials() == 1)
				{
					Surface = Ground->GetMaterial(0);
				}
				const UMaterialInstance* GroundInstance = Cast<UMaterialInstance>(Surface);
				if (GroundInstance && GroundInstance->Parent && GroundInstance->Parent->GetName().StartsWith(TEXT("M_C2U_WetGround")))
				{
					FloorEye = At;
					FloorView = (Hit.ImpactPoint - At).Rotation();
					bOverWetGround = true;
					break;
				}
			}
			if (bOverWetGround)
			{
				break;
			}
		}
		TestTrue(TEXT("Found a roof-free Mirage viewpoint over a wettable floor"), bOverWetGround);
		CaptureActor->SetActorLocationAndRotation(FloorEye, FRotator(-5.0, FloorView.Yaw, 0.0));
		TArray<FColor> Dry, Rain, DryUnderStorm;
		Render(TEXT("weather_dry.png"), 30, &Dry);
		TestTrue(TEXT("Clear weather starts with dry materials"), HasWetness(0.f));
		if (UC2UWetnessSubsystem* WetSurface = World->GetSubsystem<UC2UWetnessSubsystem>())
		{
			Map->PrepareWetReflectionMaterials();
			WetSurface->SetWaxyWetReflectionsEnabled(true);
			Sky->SetWetReflectionQuality(true);
			TArray<FColor> Waxy;
			Render(TEXT("weather_waxy_reflections.png"), 40, &Waxy);
			const int32 Changed = CountColorChanges(Dry, Waxy, 12);
			AddInfo(FString::Printf(TEXT("Waxy reflections change %d pixels in clear weather"), Changed));
			TestTrue(TEXT("Waxy reflections change the map surface without rain"), HasWetness(0.f) && Changed >= 300);
			Capture->ShowFlags.SetLumenReflections(false);
			Capture->ShowFlags.SetScreenSpaceReflections(false);
			TArray<FColor> NoReflections;
			Render(TEXT("weather_waxy_reflections_off.png"), 35, &NoReflections);
			const int32 ReflectionPixels = CountColorChanges(Waxy, NoReflections, 12);
			AddInfo(FString::Printf(TEXT("Reflection pass changes %d pixels on waxy surfaces"), ReflectionPixels));
			Capture->ShowFlags.SetLumenReflections(true);
			Capture->ShowFlags.SetScreenSpaceReflections(true);
			TestTrue(TEXT("The reflection render pass contributes visible pixels"), ReflectionPixels >= 300);
			// Reuse the wall positions verified by NormalSnapshots and ParallaxSnapshots.
			const TPair<FVector, FVector> WallViews[] = {
				{FVector(-186, 3773, -358), FVector(-326, 3773, -358)},
				{FVector(4140, -1545, -360), FVector(4000, -1463, -360)},
			};
			bool bFoundWall = false;
			for (const auto& View : WallViews)
			{
				const FVector Forward = (View.Value - View.Key).GetSafeNormal();
				FHitResult WallHit;
				if (!World->LineTraceSingleByObjectType(WallHit, View.Key, View.Key + Forward * 440.0, StaticGeometry, GroundQuery)
					|| WallHit.GetActor() != Map || FMath::Abs(WallHit.ImpactNormal.Z) > 0.15)
				{
					continue;
				}
				bFoundWall = true;
				const UPrimitiveComponent* Wall = WallHit.GetComponent();
				int32 Section = INDEX_NONE;
				const UMaterialInterface* Surface = Wall->GetMaterialFromCollisionFaceIndex(WallHit.FaceIndex, Section);
				if (!Surface && Wall->GetNumMaterials() == 1)
				{
					Surface = Wall->GetMaterial(0);
				}
				const UMaterial* Master = Surface ? Surface->GetMaterial() : nullptr;
				const FString MasterName = GetNameSafe(Master);
				AddInfo(FString::Printf(TEXT("The Mirage wall uses %s"), *MasterName));
				TestTrue(TEXT("The sampled wall uses an opaque wax-capable master"),
					MasterName == TEXT("M_C2U_Opaque") || MasterName == TEXT("M_C2U_WaxyOpaque")
					|| MasterName.StartsWith(TEXT("M_C2U_WetGround")));

				CaptureActor->SetActorLocationAndRotation(View.Key, Forward.Rotation());
				Capture->FOVAngle = 48.f;
				// Put a lit target behind the camera. It can only be seen through the wall reflection.
				AActor* ReflectionTarget = World->SpawnActor<AActor>();
				UStaticMeshComponent* Marker = NewObject<UStaticMeshComponent>(ReflectionTarget);
				ReflectionTarget->SetRootComponent(Marker);
				Marker->SetStaticMesh(LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube")));
				Marker->SetCollisionEnabled(ECollisionEnabled::NoCollision);
				Marker->SetCastShadow(false);
				const FVector MirrorDirection = Forward.MirrorByVector(WallHit.ImpactNormal);
				Marker->SetWorldLocation(WallHit.ImpactPoint + MirrorDirection * (WallHit.Distance + 85.0));
				Marker->SetWorldScale3D(FVector(0.75));
				Marker->RegisterComponent();
				APointLight* TargetLight = World->SpawnActor<APointLight>();
				TargetLight->SetActorLocation(View.Key - Forward * 15.0);
				CastChecked<UPointLightComponent>(TargetLight->GetLightComponent())->SetIntensity(1800.f);
				CastChecked<UPointLightComponent>(TargetLight->GetLightComponent())->SetAttenuationRadius(210.f);
				FPostProcessSettings& Exposure = Capture->PostProcessSettings;
				Exposure.bOverride_AutoExposureMinBrightness = true;
				Exposure.bOverride_AutoExposureMaxBrightness = true;
				Exposure.AutoExposureMinBrightness = 12.f;
				Exposure.AutoExposureMaxBrightness = 12.f;
				TArray<FColor> WallOn, WallOff, WallDry;
				Render(TEXT("wall_reflections.png"), 35, &WallOn);
				Capture->ShowFlags.SetLumenReflections(false);
				Capture->ShowFlags.SetScreenSpaceReflections(false);
				Render(TEXT("wall_reflections_off.png"), 35, &WallOff);
				WetSurface->SetWaxyWetReflectionsEnabled(false);
				Render(TEXT("wall_dry.png"), 35, &WallDry);
				WetSurface->SetWaxyWetReflectionsEnabled(true);
				Capture->ShowFlags.SetLumenReflections(true);
				Capture->ShowFlags.SetScreenSpaceReflections(true);
				TargetLight->Destroy();
				ReflectionTarget->Destroy();
				Exposure.bOverride_AutoExposureMinBrightness = false;
				Exposure.bOverride_AutoExposureMaxBrightness = false;
				Capture->FOVAngle = 90.f;
				CaptureActor->SetActorLocationAndRotation(FloorEye, FRotator(-5.0, FloorView.Yaw, 0.0));

				const int32 Width = Target->SizeX;
				const int32 Height = Target->SizeY;
				if (TestTrue(TEXT("Captured all three wall frames"), WallOn.Num() == Width * Height
					&& WallOff.Num() == WallOn.Num() && WallDry.Num() == WallOn.Num()))
				{
					int32 ReflectedPixels = 0;
					int64 WetBrightness = 0;
					int64 DryBrightness = 0;
					for (int32 Y = 3 * Height / 8; Y < 5 * Height / 8; ++Y)
					{
						for (int32 X = 3 * Width / 8; X < 5 * Width / 8; ++X)
						{
							const int32 Pixel = Y * Width + X;
							const FColor On = WallOn[Pixel];
							const FColor Off = WallOff[Pixel];
							const FColor DryPixel = WallDry[Pixel];
							ReflectedPixels += FMath::Abs(int32(On.R) - Off.R) + FMath::Abs(int32(On.G) - Off.G)
								+ FMath::Abs(int32(On.B) - Off.B) >= 12;
							WetBrightness += int32(Off.R) + Off.G + Off.B;
							DryBrightness += int32(DryPixel.R) + DryPixel.G + DryPixel.B;
						}
					}
					AddInfo(FString::Printf(TEXT("Wall center: %d reflected pixels, wet/dry brightness %.3f"),
						ReflectedPixels, double(WetBrightness) / FMath::Max<int64>(1, DryBrightness)));
					TestTrue(TEXT("The waxed wall retains visible diffuse color"), DryBrightness > 0 && WetBrightness * 2 >= DryBrightness);
							if (FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_TEST_WALL_REFLECTION")) == TEXT("1"))
					{
						TestTrue(TEXT("The reflection pass visibly contributes on the wall"), ReflectedPixels >= 100);
					}
				}
				break;
			}
			TestTrue(TEXT("Found a vertical surface at a known Mirage wall position"), bFoundWall);
			if (IsRayTracingEnabled())
			{
				const FVector Forward = FRotator(0, FloorView.Yaw, 0).Vector();
				const FVector Up = FVector::UpVector;
				const FVector Feet = FloorEye - Up * 170.0;
				// The camera sees the floor around the reflection point. The character is above the frame.
				CaptureActor->SetActorLocationAndRotation(FloorEye, FRotator(-46, FloorView.Yaw, 0));
				Capture->FOVAngle = 61.f;
				AC2UPlayerProxy* Subject = nullptr;
				for (AC2UPlayerProxy* Player : Replay->GetProxies())
				{
					if (!Player->IsHidden() && !TInlineComponentArray<UPoseableMeshComponent*>(Player).IsEmpty())
					{
						Subject = Player;
						break;
					}
				}
				if (Subject)
				{
					const FTransform Previous = Subject->GetActorTransform();
					Subject->SetActorLocation(Feet + Forward * 235.0);
					TArray<FColor> WithSubject, WithoutSubject;
					Render(TEXT("floor_character_reflection.png"), 35, &WithSubject);
					Subject->SetActorHiddenInGame(true);
					Render(TEXT("floor_character_reflection_hidden.png"), 35, &WithoutSubject);
					Subject->SetActorHiddenInGame(false);
					Subject->SetActorTransform(Previous);
					AddInfo(FString::Printf(TEXT("Off-camera character contributes %d changed pixels"),
						CountColorChanges(WithSubject, WithoutSubject, 16)));
				}
				Capture->FOVAngle = 90.f;
				CaptureActor->SetActorLocationAndRotation(FloorEye, FRotator(-5.0, FloorView.Yaw, 0.0));
			}
			WetSurface->SetWaxyWetReflectionsEnabled(false);
			Sky->SetWetReflectionQuality(false);
		}
		Sky->SetStormEnabled(true);
		Render(TEXT("weather_heavy_rain.png"), 40, &Rain);
		TestTrue(TEXT("Heavy rain switches the world material parameter"), HasWetness(1.f));
		TestTrue(TEXT("Heavy rain changes the outdoor rendering"), Sky->IsStormEnabled() && CountColorChanges(Dry, Rain, 24) > 3000);
		// Keep the storm lighting and camera fixed to isolate the wet ground response.
		if (Wetness)
		{
			int32 DropCount = 0;
			for (UC2UStormRainComponent* Drops : TInlineComponentArray<UC2UStormRainComponent*>(Sky))
			{
				DropCount += Drops->GetActiveDropCount();
				Capture->HideComponent(Drops);
			}
			TestTrue(TEXT("An outdoor storm runs the Niagara rain"), DropCount > 16);
			AddInfo(FString::Printf(TEXT("Outdoor storm contains %d live rain streaks"), DropCount));
			TArray<FColor> WithoutStreaks;
			CaptureToPng(Capture, OutDir / TEXT("weather_rain_streaks_off.png"), nullptr, &WithoutStreaks);
			const int32 RainChanged = CountColorChanges(WithoutStreaks, Rain, 42);
			AddInfo(FString::Printf(TEXT("Outdoor rain streaks change %d pixels"), RainChanged));
			TestTrue(TEXT("Outdoor rain streaks are visible under the storm sky"), RainChanged >= 80);

			CaptureActor->SetActorLocationAndRotation(FloorEye, FloorView);
			// Storms default to night; compare wet and dry ground under overcast daylight.
			Sky->SetTimeOfDay(13.f);
			TArray<FColor> WetUnderStorm;
			Render(TEXT("weather_ground_wet.png"), 25, &WetUnderStorm);
			Wetness->SetScalarParameterValue(WetnessName, 0.f);
			Render(TEXT("weather_ground_dry.png"), 25, &DryUnderStorm);
			const int32 WetChanged = CountColorChanges(DryUnderStorm, WetUnderStorm, 18);
			AddInfo(FString::Printf(TEXT("Wet ground changes %d pixels under the same storm lighting"), WetChanged));
			TestTrue(TEXT("Wet ground changes the rendered floor"), WetChanged > 2500);
			Capture->ClearHiddenComponents();
		}
		Sky->SetStormEnabled(false);
		World->Tick(LEVELTICK_All, 1.f / 30.f);
		TestTrue(TEXT("Disabling heavy rain restores dry materials"), !Sky->IsStormEnabled() && HasWetness(0.f));
		Sky->SetTimeOfDay(19.5f);
		CaptureActor->SetActorLocationAndRotation(FloorEye, FRotator(-8.0, FloorView.Yaw, 0.0));
		Sky->SetStormEnabled(true);
		// Let the live flood water run for 1.5 s (rain rings) before the shot.
		for (int32 Frame = 0; Frame < 90; ++Frame)
		{
			Map->Tick(1.f / 60.f);
		}
		FlushRenderingCommands();
		// Rain is night rain: dark, but lamps and their reflections keep parts of the frame lit.
		const double NightFill = Render(TEXT("weather_evening_rain.png"), 32);
		AddInfo(FString::Printf(TEXT("Night rain fill %.3f"), NightFill));
		TestTrue(TEXT("Night rain is not a black frame"), NightFill > 0.05);
		const float SavedLift = Sky->NightLift;
		Sky->SetTimeOfDay(0.f);
		Sky->SetNightLift(0.f);
		TArray<FColor> LowLift, HighLift;
		Render(TEXT("weather_night_lift_0.png"), 60, &LowLift);
		Sky->SetNightLift(1.f);
		Render(TEXT("weather_night_lift_100.png"), 60, &HighLift);
		const auto Mean = [](const TArray<FColor>& Pixels)
		{
			double Sum = 0.0;
			for (const FColor& P : Pixels) { Sum += 0.2126 * P.R + 0.7152 * P.G + 0.0722 * P.B; }
			return Sum / FMath::Max(1, Pixels.Num());
		};
		AddInfo(FString::Printf(TEXT("Night lift mean luma: %.2f to %.2f"), Mean(LowLift), Mean(HighLift)));
		TestTrue(TEXT("Raising the night slider brightens the same rainy view"), Mean(HighLift) > Mean(LowLift) + 4.0);
		Sky->SetNightLift(SavedLift);
		Sky->SetStormEnabled(false);
		Sky->SetTimeOfDay(13.f);

		const auto SmokeEvent = std::find_if(Scene.Events.begin(), Scene.Events.end(), [](const C2U::FEvent& Event)
		{
			const C2U::FValue* Position = Event.Find("position");
			return Event.Name == "smokegrenade_detonate" && Position && Position->Kind == C2U::FValue::EKind::Vec3;
		});
		if (TestTrue(TEXT("The recording has a located smoke event"), SmokeEvent != Scene.Events.end()))
		{
			const auto& P = SmokeEvent->Find("position")->Vec3;
			const FVector CenterOfSmoke(P.X, P.Y, P.Z + 110.0);
			const FVector SmokeCamera = CenterOfSmoke + FVector(420, 0, 30);
			CaptureActor->SetActorLocationAndRotation(SmokeCamera, (CenterOfSmoke - SmokeCamera).Rotation());
			Replay->SetPlaybackTick(SmokeEvent->Tick + Scene.Meta.TickRate * 2.0);
			TInlineComponentArray<UHeterogeneousVolumeComponent*> SmokeVolumes(Replay);
#if WITH_EDITOR
			FAssetCompilingManager::Get().FinishAllCompilation();
			TestTrue(TEXT("Recorded smoke uses a registered 3D density texture"), SmokeVolumes.ContainsByPredicate([](const UHeterogeneousVolumeComponent* Volume)
			{
				const UMaterialInterface* Material = Volume->GetMaterial(0);
				UTexture* Texture = nullptr;
				if (!Volume->IsRegistered() || !Material || !Material->GetTextureParameterValue(
					FHashedMaterialParameterInfo(FName(TEXT("ReplaySmokeDensity"))), Texture))
				{
					return false;
				}
				const UVolumeTexture* Density = Cast<UVolumeTexture>(Texture);
				return Density && FIntVector(Density->GetSizeX(), Density->GetSizeY(), Density->GetSizeZ()) == Volume->VolumeResolution;
			}));
#endif
			TArray<FColor> SmokePixels, ClearPixels;
			Render(TEXT("weather_replay_smoke.png"), 30, &SmokePixels);
			C2U::ResetReplaySmoke(*Replay);
			Render(TEXT("weather_replay_smoke_off.png"), 30, &ClearPixels);
			const int32 Changed = CountColorChanges(ClearPixels, SmokePixels, 30);
			AddInfo(FString::Printf(TEXT("Smoke changes %d pixels by at least 30 RGB levels"), Changed));
			TestTrue(TEXT("Dense smoke changes the rendered scene"), Changed > 20000);
			TestFalse(TEXT("Reset removes smoke from the renderer"), SmokeVolumes.ContainsByPredicate([](const UHeterogeneousVolumeComponent* Volume)
			{
				return Volume->IsRegistered();
			}));
		}
	}
	if (bWeatherOnly)
	{
		const auto Burn = std::find_if(Scene.Events.begin(), Scene.Events.end(), [](const C2U::FEvent& Event)
		{
			const C2U::FValue* Position = Event.Find("position");
			return Event.Name == "inferno_startburn" && Position && Position->Kind == C2U::FValue::EKind::Vec3;
		});
		if (TestTrue(TEXT("The recording has a located ground fire"), Burn != Scene.Events.end()))
		{
			const auto& P = Burn->Find("position")->Vec3;
			FVector Ground(P.X, P.Y, P.Z);
			FCollisionQueryParams Query(SCENE_QUERY_STAT(C2UFireSnapshot), true);
			const FCollisionObjectQueryParams StaticWorld(ECC_WorldStatic);
			FHitResult Floor;
			if (World->LineTraceSingleByObjectType(Floor, Ground + FVector(0, 0, 45), Ground - FVector(0, 0, 120), StaticWorld, Query) && Floor.ImpactNormal.Z > 0.5)
			{
				Ground = Floor.ImpactPoint;
			}
			const FVector Focus = Ground + FVector(0, 0, 50);
			FVector EyePoint = Ground + FVector(0, 0, 230);
			bool bClear = false;
			for (int32 Angle = 0; Angle < 360; Angle += 30)
			{
				const FVector Candidate = Ground + FRotator(0, Angle, 0).Vector() * 245.0 + FVector(0, 0, 135);
				FHitResult Blocker;
				if (!World->LineTraceSingleByObjectType(Blocker, Focus, Candidate, StaticWorld, Query)
					&& !World->OverlapAnyTestByObjectType(Candidate, FQuat::Identity, StaticWorld, FCollisionShape::MakeSphere(14.f), Query))
				{
					EyePoint = Candidate;
					bClear = true;
					break;
				}
			}
			TestTrue(TEXT("Ground fire snapshot has an unobstructed camera"), bClear);
			CaptureActor->SetActorLocationAndRotation(EyePoint, (Focus - EyePoint).Rotation());
			Replay->SetPlaybackTick(Burn->Tick + Scene.Meta.TickRate * 1.4);
			TArray<FColor> FirePixels, NoFirePixels;
			Render(TEXT("weather_replay_inferno.png"), 56, &FirePixels);
			for (AC2UCombatEffects* Effects : TActorRange<AC2UCombatEffects>(World))
			{
				Capture->HideActorComponents(Effects);
			}
			CaptureToPng(Capture, OutDir / TEXT("weather_replay_inferno_off.png"), nullptr, &NoFirePixels);
			Capture->ClearHiddenComponents();
			const int32 Changed = CountColorChanges(FirePixels, NoFirePixels, 18);
			AddInfo(FString::Printf(TEXT("Ground-fire capture changes %d pixels"), Changed));
			TestTrue(TEXT("Replay ground fire is visible at an unobstructed camera"), Changed > 1200);
		}
	}
	// The sun moves the way the solar model says (east in the morning, west in the evening).
	Sky->SetTimeOfDay(9.0f);
	const float MorningAzimuth = Sky->GetSunAzimuth();
	Sky->SetTimeOfDay(15.0f);
	TestTrue(TEXT("Morning sun in the east, afternoon sun in the west"), MorningAzimuth < 180.f && Sky->GetSunAzimuth() > 180.f);
	Sky->SetTimeOfDay(23.0f);
	TestFalse(TEXT("Sun is off at night"), Sky->GetSunLight()->IsVisible());
	TestTrue(TEXT("Moon is on at night"), Sky->GetMoonLight()->IsVisible());
	return true;
}

// Detail shots from the same transforms and lighting with each material configuration.
static bool RunMaterialSnapshots(FAutomationTestBase& Test, bool bCompareParallax)
{
	if (!FApp::CanEverRender())
	{
		Test.AddInfo(TEXT("Skipped: no renderer (-nullrhi)"));
		return true;
	}

	struct FMapVariant { const TCHAR* Label; const TCHAR* Path; bool bUseParallax; };
	const FMapVariant Variants[] = {
		{TEXT("before"), bCompareParallax ? TEXT("../target/ue-plugin-tests/maps/de_mirage/de_mirage.gltf")
			: TEXT("../target/ue-plugin-tests/maps-flat/de_mirage/de_mirage.gltf"), false},
		{TEXT("after"), TEXT("../target/ue-plugin-tests/maps/de_mirage/de_mirage.gltf"), bCompareParallax},
	};
	for (const FMapVariant& Variant : Variants)
	{
		const FString Path = ProjectRelative(Variant.Path);
		if (!FPaths::FileExists(Path))
		{
			Test.AddError(FString::Printf(TEXT("Missing %s map for material snapshots: %s. Export the before map with --normal-strength 0."),
				Variant.Label, *Path));
			return false;
		}
	}
	const FString OutDir = ProjectRelative(TEXT("../target/ue-snapshots"));
	if (!IFileManager::Get().MakeDirectory(*OutDir, true))
	{
		Test.AddError(FString::Printf(TEXT("Could not create snapshot directory: %s"), *OutDir));
		return false;
	}

	UWorld* World = UWorld::CreateWorld(EWorldType::Game, false, TEXT("C2UNormalWorld"));
	FWorldContext& Context = GEngine->CreateNewWorldContext(EWorldType::Game);
	Context.SetCurrentWorld(World);
	ON_SCOPE_EXIT
	{
		GEngine->DestroyWorldContext(World);
		World->DestroyWorld(false);
		CollectGarbage(RF_NoFlags, true);
		FlushRenderingCommands();
	};
	ADirectionalLight* Light = World->SpawnActor<ADirectionalLight>();
	Light->GetComponent()->SetMobility(EComponentMobility::Movable);
	Light->GetComponent()->SetIntensity(7500.f);
	Light->GetComponent()->SetCastShadows(false); // isolate surface shading from large occluders

	ADirectionalLight* FillLight = World->SpawnActor<ADirectionalLight>();
	FillLight->GetComponent()->SetMobility(EComponentMobility::Movable);
	FillLight->GetComponent()->SetIntensity(700.f);
	FillLight->GetComponent()->SetCastShadows(false);

	UTextureRenderTarget2D* Target = NewObject<UTextureRenderTarget2D>();
	Target->RenderTargetFormat = RTF_RGBA8_SRGB;
	Target->InitAutoFormat(1600, 900);
	Target->UpdateResourceImmediate(true);
	ASceneCapture2D* CaptureActor = World->SpawnActor<ASceneCapture2D>();
	USceneCaptureComponent2D* Capture = CaptureActor->GetCaptureComponent2D();
	Capture->TextureTarget = Target;
	Capture->CaptureSource = ESceneCaptureSource::SCS_FinalToneCurveHDR;
	Capture->bCaptureEveryFrame = false;
	Capture->bCaptureOnMovement = false;
	Capture->bAlwaysPersistRenderingState = true; // manual exposure requires a view state
	Capture->FOVAngle = 54.f;
	Capture->ShowFlags.SetEyeAdaptation(true);
	Capture->ShowFlags.SetGlobalIllumination(false);
	Capture->ShowFlags.SetLumenGlobalIllumination(false);
	Capture->ShowFlags.SetLumenReflections(false);
	Capture->ShowFlags.SetScreenSpaceReflections(false);
	Capture->ShowFlags.SetTemporalAA(false);
	Capture->ShowFlags.SetMotionBlur(false);
	Capture->ShowFlags.SetLocalExposure(false);
	Capture->ShowFlags.SetBloom(false);
	Capture->PostProcessBlendWeight = 1.f;
	FPostProcessSettings& Exposure = Capture->PostProcessSettings;
	Exposure.bOverride_AutoExposureMethod = true;
	Exposure.AutoExposureMethod = AEM_Manual;
	Exposure.bOverride_AutoExposureApplyPhysicalCameraExposure = true;
	Exposure.AutoExposureApplyPhysicalCameraExposure = true;
	Exposure.bOverride_AutoExposureBias = true;
	Exposure.AutoExposureBias = 0.f;
	Exposure.bOverride_CameraISO = true;
	Exposure.CameraISO = 100.f;
	Exposure.bOverride_CameraShutterSpeed = true;
	Exposure.CameraShutterSpeed = 100.f;
	Exposure.bOverride_DepthOfFieldFstop = true;
	Exposure.DepthOfFieldFstop = 4.f;

	struct FShot
	{
		const TCHAR* Name;
		FVector Camera;
		FVector LookAt;
		FVector ToLight;
	};
	// UE centimetres. These frames predominantly show material slots whose original normals
	// are flat. The key light is nearly tangent to each tested surface.
	const FShot Shots[] = {
		{TEXT("floor_tiles"), FVector(-996, 4836, -316), FVector(-836, 4836, -441), FVector(0.75, 0.62, 0.22)},
		{TEXT("stone_steps"), FVector(-709, -1981, -129), FVector(-709, -1776, -264), FVector(0.95, -0.22, 0.22)},
		{TEXT("block_wall"), FVector(-186, 3773, -358), FVector(-326, 3773, -358), FVector(0.22, 0.78, 0.58)},
		// de_mirage_brick_ver1_diffuse has an original normal map.
		{TEXT("native_brick"), FVector(4140, -1545, -360), FVector(4000, -1463, -360), FVector(0.75, -0.28, 0.60)},
	};

	TArray<FColor> BeforePixels[UE_ARRAY_COUNT(Shots)];
	for (const FMapVariant& Variant : Variants)
	{
		AC2UMapActor* Map = World->SpawnActor<AC2UMapActor>();
		Map->bLoadLights = false;
		Map->bBuildLumenCards = false;
		Map->bUseParallaxMaterials = bCompareParallax;
		if (bCompareParallax && !Variant.bUseParallax)
		{
			Map->ParallaxHeightRatio = 0.0f;
		}
		FString Error;
		if (!Map->LoadMap(ProjectRelative(Variant.Path), Error))
		{
			Test.AddError(Error);
			return false;
		}
		if (Variant.bUseParallax)
		{
			TSet<FName> Parents;
			TInlineComponentArray<UStaticMeshComponent*> Meshes(Map);
			for (const UStaticMeshComponent* Mesh : Meshes)
			{
				for (UMaterialInterface* Material : Mesh->GetMaterials())
				{
					const UMaterialInstanceDynamic* Instance = Cast<UMaterialInstanceDynamic>(Material);
					if (Instance && Instance->Parent && Instance->Parent->GetPathName().StartsWith(TEXT("/Game/C2U/Materials/")))
					{
						Parents.Add(Instance->Parent->GetFName());
					}
				}
			}
			Test.TestTrue(TEXT("Map loads opaque, masked and translucent POM masters"),
				Parents.Contains(TEXT("M_C2U_Opaque")) && Parents.Contains(TEXT("M_C2U_Translucent"))
				&& (Parents.Contains(TEXT("M_C2U_Masked")) || Parents.Contains(TEXT("M_C2U_Masked_TwoSided"))));
		}
		const int32 ShotCount = bCompareParallax ? UE_ARRAY_COUNT(Shots) : UE_ARRAY_COUNT(Shots) - 1;
		for (int32 ShotIndex = 0; ShotIndex < ShotCount; ++ShotIndex)
		{
			const FShot& Shot = Shots[ShotIndex];
			CaptureActor->SetActorLocationAndRotation(Shot.Camera, (Shot.LookAt - Shot.Camera).Rotation());
			Light->SetActorRotation((-Shot.ToLight).Rotation());
			FillLight->SetActorRotation((Shot.LookAt - Shot.Camera).Rotation());
			const FString Name = FString::Printf(TEXT("%s_%s_%s.png"), bCompareParallax ? TEXT("pom") : TEXT("normal"), Shot.Name, Variant.Label);
#if WITH_EDITOR
			for (int32 WarmUp = 0; WarmUp < 5; ++WarmUp)
			{
				Capture->CaptureScene();
				FlushRenderingCommands();
				if (!GShaderCompilingManager || !GShaderCompilingManager->IsCompiling())
				{
					break;
				}
				GShaderCompilingManager->FinishAllCompilation();
				FAssetCompilingManager::Get().FinishAllCompilation();
			}
#endif
			bool bSaved = false;
			TArray<FColor> Pixels;
			const double Fill = CaptureToPng(Capture, OutDir / Name, &bSaved, bCompareParallax ? &Pixels : nullptr);
			Test.TestTrue(FString::Printf(TEXT("%s saved and shows geometry (%.0f%% non-black pixels)"), *Name, Fill * 100.0),
				bSaved && Fill > 0.5);
			if (bCompareParallax && !Variant.bUseParallax)
			{
				BeforePixels[ShotIndex] = MoveTemp(Pixels);
			}
			else if (Variant.bUseParallax)
			{
				if (!Test.TestTrue(Name + TEXT(" has matching before/after buffers"),
					!Pixels.IsEmpty() && Pixels.Num() == BeforePixels[ShotIndex].Num()))
				{
					continue;
				}
				int64 Changed = 0;
				for (int32 Index = 0; Index < Pixels.Num(); ++Index)
				{
					const FColor A = BeforePixels[ShotIndex][Index];
					const FColor B = Pixels[Index];
					Changed += FMath::Abs(int32(A.R) - B.R) + FMath::Abs(int32(A.G) - B.G) + FMath::Abs(int32(A.B) - B.B) > 9;
				}
				Test.TestTrue(Name + TEXT(" has visible parallax changes"), Changed > Pixels.Num() / 100);
			}
		}
		// Release this variant before uploading another complete map.
		Map->Destroy();
		CollectGarbage(RF_NoFlags, true);
		FlushRenderingCommands();
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UNormalSnapshotTest, "C2U.Render.NormalSnapshots",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UNormalSnapshotTest::RunTest(const FString& Parameters)
{
	return RunMaterialSnapshots(*this, false);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UParallaxSnapshotTest, "C2U.Render.ParallaxSnapshots",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UParallaxSnapshotTest::RunTest(const FString& Parameters)
{
	return RunMaterialSnapshots(*this, true);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UPlayerSnapshotsTest, "C2U.Render.PlayerSnapshots",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UPlayerSnapshotsTest::RunTest(const FString& Parameters)
{
	if (!FApp::CanEverRender())
	{
		return true;
	}
	const FString OutDir = ProjectRelative(TEXT("../target/ue-snapshots"));
	IFileManager::Get().MakeDirectory(*OutDir, true);
	UWorld* World = UWorld::CreateWorld(EWorldType::Game, false, TEXT("C2UPlayerSnapshotWorld"));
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
	Replay->MapFile.FilePath = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_TEST_MAP"));
	if (Replay->MapFile.FilePath.IsEmpty())
	{
		Replay->MapFile.FilePath = ProjectRelative(TEXT("../target/ue-plugin-tests/maps/de_mirage/de_mirage.gltf"));
	}
	FString Error;
	FString SceneFile = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_PLAYER_SNAPSHOT_SCENE"));
	if (SceneFile.IsEmpty())
	{
		SceneFile = ProjectRelative(TEXT("../target/ue-plugin-tests/scene.c2u"));
	}
	if (!Replay->LoadScene(SceneFile, Error) || !Replay->LoadMapForScene(true, Error))
	{
		AddError(Error);
		return false;
	}
	const C2U::FScene& Scene = *Replay->GetScene();
	ADirectionalLight* Key = World->SpawnActor<ADirectionalLight>();
	Key->GetComponent()->SetMobility(EComponentMobility::Movable);
	Key->GetComponent()->SetIntensity(19000.f);
	Key->GetComponent()->SetCastShadows(false);
	Key->SetActorRotation(FRotator(-48.0, 20.0, 0.0));
	ADirectionalLight* FillLight = World->SpawnActor<ADirectionalLight>();
	FillLight->GetComponent()->SetMobility(EComponentMobility::Movable);
	FillLight->GetComponent()->SetIntensity(4200.f);
	FillLight->GetComponent()->SetCastShadows(false);
	UTextureRenderTarget2D* Target = NewObject<UTextureRenderTarget2D>();
	Target->RenderTargetFormat = RTF_RGBA8_SRGB;
	Target->InitAutoFormat(1600, 900);
	Target->UpdateResourceImmediate(true);
	ASceneCapture2D* Camera = World->SpawnActor<ASceneCapture2D>();
	UC2UViewCapture* Capture = NewObject<UC2UViewCapture>(Camera);
	Capture->SetupAttachment(Camera->GetRootComponent());
	Capture->TextureTarget = Target;
	Capture->CaptureSource = ESceneCaptureSource::SCS_FinalToneCurveHDR;
	Capture->bCaptureEveryFrame = false;
	Capture->bCaptureOnMovement = false;
	Capture->bAlwaysPersistRenderingState = true;
	Capture->FOVAngle = 58.f;
	Capture->ShowFlags.SetGlobalIllumination(false);
	Capture->ShowFlags.SetLumenReflections(false);
	Capture->ShowFlags.SetLocalExposure(false);
	Capture->ShowFlags.SetMotionBlur(false);
	Capture->ShowFlags.SetTemporalAA(false);
	Capture->PostProcessBlendWeight = 1.f;
	Capture->PostProcessSettings.bOverride_AutoExposureMethod = true;
	Capture->PostProcessSettings.AutoExposureMethod = AEM_Manual;
	Capture->PostProcessSettings.bOverride_AutoExposureApplyPhysicalCameraExposure = true;
	Capture->PostProcessSettings.AutoExposureApplyPhysicalCameraExposure = true;
	Capture->PostProcessSettings.bOverride_CameraISO = true;
	Capture->PostProcessSettings.CameraISO = 100.f;
	Capture->PostProcessSettings.bOverride_DepthOfFieldFstop = true;
	Capture->PostProcessSettings.DepthOfFieldFstop = 4.f;
	Capture->PostProcessSettings.bOverride_CameraShutterSpeed = true;
	Capture->PostProcessSettings.CameraShutterSpeed = 100.f;
	Capture->PostProcessSettings.bOverride_AutoExposureBias = true;
	Capture->PostProcessSettings.AutoExposureBias = 0.f;
	Capture->RegisterComponent();

	// GPU skinning picks its current bone buffer by frame number and the test never advances
	// frames: pose twice after a seek so snapshots show this pose, not the previous one.
	const auto Seek = [&](double Tick)
	{
		Replay->SetPlaybackTick(Tick);
		Replay->SetPlaybackTick(Tick);
	};
	if (FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_TEST_RECORDED_GLOVES")) == TEXT("1"))
	{
		const auto Players = Replay->GetProxies();
		if (!TestTrue(TEXT("Recorded cosmetic fixtures have players"), Players.IsValidIndex(2)))
		{
			return false;
		}
		AC2UPlayerProxy* Player = Players[2];
		Replay->SetCaptureViewPlayer(Player);
		Seek(8);
		bool bGloveTexture = false;
		for (const UPoseableMeshComponent* Mesh : TInlineComponentArray<UPoseableMeshComponent*>(Player))
		{
			if (!Mesh->bOnlyOwnerSee || !Mesh->IsVisible()) { continue; }
			for (UMaterialInterface* Material : Mesh->GetMaterials())
			{
				auto* Instance = Cast<UMaterialInstanceDynamic>(Material);
				const auto* Texture = Instance ? Instance->K2_GetTextureParameterValue(FName(TEXT("baseColorTexture"))) : nullptr;
				bGloveTexture |= Texture && Mesh->ComponentHasTag(TEXT("C2U.POV.RecordedGloves"));
			}
		}
		Capture->ViewOwner = Player;
		Capture->FOVAngle = Player->PovCamera->FieldOfView;
		Capture->bEnableFirstPersonScale = true;
		Capture->FirstPersonScale = 0.8f;
		Camera->SetActorLocationAndRotation(Player->PovCamera->GetComponentLocation(), Player->PovCamera->GetComponentRotation());
		bool bSaved = false;
		CaptureToPng(Capture, OutDir / TEXT("recorded_gloves_knife.png"), &bSaved);
		TestTrue(TEXT("The recorded glove texture is bound to the POV material"), bGloveTexture);
		TestTrue(TEXT("Recorded POV capture saved"), bSaved);
		return true;
	}
	if (FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_TEST_KARAMBIT")) == TEXT("1"))
	{
		const auto Players = Replay->GetProxies();
		if (!TestTrue(TEXT("The fixture contains the recorded Karambit POV"), Players.IsValidIndex(0))) { return false; }
		AC2UPlayerProxy* Player = Players[0];
		Replay->SetCaptureViewPlayer(Player);
		Seek(96116);
		const auto WorldGrip = Player->GetHandTargets(false);
		const auto ViewGrip = Player->GetHandTargets(true);
		TestTrue(TEXT("Both Karambit models have the authored right-hand grip"), WorldGrip.Right.IsSet() && ViewGrip.Right.IsSet());
		TestTrue(TEXT("The Karambit grip includes the original index finger"), WorldGrip.Grip && WorldGrip.Grip->Fingers.Contains(TEXT("finger_index_1_R")));
		Capture->ViewOwner = Player;
		Capture->FOVAngle = Player->PovCamera->FieldOfView;
		Capture->bEnableFirstPersonScale = Player->PovCamera->bEnableFirstPersonScale;
		Capture->FirstPersonScale = Player->PovCamera->FirstPersonScale;
		Capture->bEnableFirstPersonFieldOfView = Player->PovCamera->bEnableFirstPersonFieldOfView;
		Capture->FirstPersonFieldOfView = Player->PovCamera->FirstPersonFieldOfView;
		Camera->SetActorLocationAndRotation(Player->PovCamera->GetComponentLocation(), Player->PovCamera->GetComponentRotation());
		bool bSaved = false;
		CaptureToPng(Capture, OutDir / TEXT("karambit_pov.png"), &bSaved);
		return TestTrue(TEXT("Karambit POV screenshot saved"), bSaved) && !HasAnyErrors();
	}
	if (FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_TEST_POV_BODY")) == TEXT("1"))
	{
		const auto Players = Replay->GetProxies();
		if (!TestTrue(TEXT("The Mirage fixture contains donk"), Players.IsValidIndex(3))) { return false; }
		AC2UPlayerProxy* Player = Players[3];
		Replay->SetCaptureViewPlayer(Player);
		Seek(77298);
		const TInlineComponentArray<UPoseableMeshComponent*> Meshes(Player);
		const bool bHasBody = Meshes.ContainsByPredicate([](const UPoseableMeshComponent* Mesh)
		{
			return Mesh->IsVisible() && Mesh->bOnlyOwnerSee && Mesh->ComponentHasTag(TEXT("C2U.POV.Body"));
		});
		TestTrue(TEXT("Steep downward POV shows original legs"), bHasBody);
		Capture->ViewOwner = Player;
		Capture->FOVAngle = Player->PovCamera->FieldOfView;
		Capture->bEnableFirstPersonScale = true;
		Capture->FirstPersonScale = 0.8f;
		Camera->SetActorLocationAndRotation(Player->PovCamera->GetComponentLocation(), Player->PovCamera->GetComponentRotation());
		bool bSaved = false;
		CaptureToPng(Capture, OutDir / TEXT("pov_legs_donk.png"), &bSaved);
		TestTrue(TEXT("Recorded legs screenshot saved"), bSaved);
		return true;
	}
	const auto Snap = [&](const TCHAR* Name, const FVector& Feet, const FVector& Direction, double Height,
		double Distance = 280.0, double EyeRise = 60.0)
	{
		const FVector LookAt = Feet + FVector(0, 0, Height);
		// Try several unobstructed viewing directions around the actor.
		bool bPlaced = false;
		for (double Angle : {75.0, -75.0, 115.0, -115.0, 145.0, -145.0, 0.0, 180.0})
		{
			const FVector View = Direction.RotateAngleAxis(Angle, FVector::UpVector);
			const FVector Eye = LookAt + View * Distance + FVector(0, 0, EyeRise);
			FCollisionQueryParams Query(SCENE_QUERY_STAT(C2UPlayerSnapshot), true);
			FHitResult Hit;
			if (!World->LineTraceSingleByChannel(Hit, LookAt, Eye, ECC_Visibility, Query))
			{
				Camera->SetActorLocationAndRotation(Eye, (LookAt - Eye).Rotation());
				FillLight->SetActorRotation((LookAt - Eye).Rotation());
				bPlaced = true;
				break;
			}
		}
		if (!TestTrue(FString(Name) + TEXT(" has an unobstructed camera"), bPlaced))
		{
			return;
		}
#if WITH_EDITOR
		Capture->CaptureScene();
		FlushRenderingCommands();
		if (GShaderCompilingManager)
		{
			GShaderCompilingManager->FinishAllCompilation();
			FAssetCompilingManager::Get().FinishAllCompilation();
		}
#endif
		bool bSaved = false;
		const double Fill = CaptureToPng(Capture, OutDir / Name, &bSaved);
		TestTrue(Name, bSaved && Fill > 0.4);
	};
	const auto PlayerIndex = [&Scene](const C2U::FEvent& Event)
	{
		const C2U::FValue* Id = Event.Find("user_steamid");
		const uint64 SteamId = Id && Id->Kind == C2U::FValue::EKind::Str
			? FCStringAnsi::Strtoui64(Id->Str.c_str(), nullptr, 10) : Id && Id->Kind == C2U::FValue::EKind::Int ? Id->Int : 0;
		const auto It = std::find_if(Scene.Players.begin(), Scene.Players.end(), [SteamId](const auto& Player) { return Player.SteamId == SteamId; });
		return It == Scene.Players.end() ? INDEX_NONE : int32(It - Scene.Players.begin());
	};
	const auto Fire = std::find_if(Scene.Events.begin(), Scene.Events.end(), [&](const auto& Event)
	{
		const C2U::FValue* Silenced = Event.Find("silenced");
		const C2U::FValue* Weapon = Event.Find("weapon");
		return Event.Name == "weapon_fire" && PlayerIndex(Event) != INDEX_NONE
			&& (!Silenced || !Silenced->Bool) && Weapon && Weapon->Str == "weapon_p250";
	});
	const auto Death = std::find_if(Scene.Events.begin(), Scene.Events.end(), [&](const auto& Event)
	{
		return Event.Name == "player_death" && PlayerIndex(Event) != INDEX_NONE;
	});
	if (!TestTrue(TEXT("Replay contains a shot and death with player tracks"), Fire != Scene.Events.end() && Death != Scene.Events.end()))
	{
		return false;
	}
	const TArray<AC2UPlayerProxy*> Proxies = Replay->GetProxies();
	Seek(Fire->Tick + 0.8);
	if (FPaths::FileExists(SceneFile + TEXT(".agents.json")))
	{
		int32 OriginalAgents = 0;
		for (const AC2UPlayerProxy* Proxy : Proxies)
		{
			TInlineComponentArray<UPoseableMeshComponent*> Meshes(Proxy);
			OriginalAgents += Meshes.ContainsByPredicate([](const UPoseableMeshComponent* Mesh)
			{
				return Mesh->IsVisible() && Mesh->GetSkinnedAsset() && !Mesh->bOnlyOwnerSee;
			}) ? 1 : 0;
		}
		TestTrue(TEXT("Local original agent models appear on the recorded players"), OriginalAgents > 0);
	}
	AC2UPlayerProxy* Shooter = Proxies[PlayerIndex(*Fire)];
	TInlineComponentArray<UPoseableMeshComponent*> OriginalMeshes(Shooter);
	TestTrue(TEXT("Original first-person arms are posed"), OriginalMeshes.ContainsByPredicate([](const auto* Mesh)
	{
		return Mesh->IsVisible() && Mesh->bOnlyOwnerSee;
	}));
	TInlineComponentArray<UC2UWeaponModel*> Weapons(Shooter);
	TestTrue(TEXT("At least one original weapon mesh is registered"), Weapons.ContainsByPredicate([](const auto* Weapon)
	{
		return Weapon->GetAttachChildren().ContainsByPredicate([](const USceneComponent* Child)
		{
			return Child->IsA<UMeshComponent>() && Child->IsRegistered();
		});
	}));
	Snap(TEXT("player_shot.png"), Shooter->GetActorLocation(), Shooter->GetActorForwardVector(), 88.0);
	Capture->ViewOwner = Shooter;
	Replay->SetCaptureViewPlayer(Shooter);
	Capture->FOVAngle = Shooter->PovCamera->FieldOfView;
	Capture->bEnableFirstPersonScale = true;
	Capture->FirstPersonScale = 0.8f;
	Camera->SetActorLocationAndRotation(Shooter->PovCamera->GetComponentLocation(), Shooter->PovCamera->GetComponentRotation());
	bool bPovSaved = false;
	const double PovFill = CaptureToPng(Capture, OutDir / TEXT("player_pov.png"), &bPovSaved);
	TestTrue(TEXT("First-person view renders the replay scene"), bPovSaved && PovFill > 0.4);
	const bool bTestWeather = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_TEST_WEATHER")) == TEXT("1");
	if (bTestWeather)
	{
		const TOptional<FTransform> Barrel = Shooter->GetVisualMuzzle(true);
		const auto* ViewModel = Weapons.FindByPredicate([](const UC2UWeaponModel* Model)
		{
			return Model->GetName() == TEXT("OriginalViewWeapon");
		});
		if (TestTrue(TEXT("The original P250 has a barrel socket ahead of the first-person camera"), Barrel && ViewModel
			&& FVector::DotProduct(Barrel->GetLocation() - Shooter->PovCamera->GetComponentLocation(), Shooter->PovCamera->GetForwardVector()) > 30.0))
		{
			const TOptional<FTransform> Grip = (*ViewModel)->GetHandGripWorld();
			TestTrue(TEXT("Barrel socket lies forward of the P250 hand"), Grip
				&& FVector::DotProduct(Barrel->GetLocation() - Grip->GetLocation(), Barrel->GetUnitAxis(EAxis::X)) > 7.0);
		}
		TActorIterator<AC2UCombatEffects> Effects(World);
		if (TestTrue(TEXT("A replay owns the shot effects"), bool(Effects)))
		{
			bool bAligned = false;
			for (const UStaticMeshComponent* Plane : TInlineComponentArray<UStaticMeshComponent*>(*Effects))
			{
				bAligned |= Barrel && Plane->IsVisible() && Plane->IsFirstPersonRelevant()
					&& FVector::DistSquared(Plane->GetComponentLocation(), Barrel->GetLocation()) < FMath::Square(20.0);
			}
			TestTrue(TEXT("The visible POV muzzle flash follows the actual barrel socket"), bAligned);
			TArray<FColor> Fired, Clean;
			CaptureToPng(Capture, OutDir / TEXT("weather_muzzle_pov.png"), nullptr, &Fired);
			Capture->HideActorComponents(*Effects);
			CaptureToPng(Capture, OutDir / TEXT("weather_muzzle_pov_off.png"), nullptr, &Clean);
			TestTrue(TEXT("The first-person muzzle flash is visible in the rendered view"), CountColorChanges(Clean, Fired, 30) >= 16);
			Capture->ClearHiddenComponents();
		}
		bool bTexturedWetGlove = false;
		for (const UPoseableMeshComponent* Mesh : OriginalMeshes)
		{
			if (!Mesh->bOnlyOwnerSee)
			{
				continue;
			}
			for (UMaterialInterface* Surface : Mesh->GetMaterials())
			{
				UMaterialInstanceDynamic* Instance = Cast<UMaterialInstanceDynamic>(Surface);
				bTexturedWetGlove |= Instance && Instance->Parent && Instance->Parent->GetName().StartsWith(TEXT("M_C2U_WetGlove"))
					&& Instance->K2_GetTextureParameterValue(FName(TEXT("baseColorTexture"))) != nullptr;
			}
		}
		TestTrue(TEXT("Original first-person gloves have a textured wet material"), bTexturedWetGlove);
		UMaterialParameterCollection* Weather = LoadObject<UMaterialParameterCollection>(nullptr,
			TEXT("/Game/C2U/Materials/MPC_C2U_Weather.MPC_C2U_Weather"));
		if (Weather)
		{
			UMaterialParameterCollectionInstance* Wetness = World->GetParameterCollectionInstance(Weather);
			const FName Parameter(TEXT("C2UWetness"));
			Seek(Fire->Tick - 3.0);
			Camera->SetActorLocationAndRotation(Shooter->PovCamera->GetComponentLocation(), Shooter->PovCamera->GetComponentRotation());
			TArray<FColor> DryGloves, WetGloves;
			CaptureToPng(Capture, OutDir / TEXT("weather_gloves_dry.png"), nullptr, &DryGloves);
			Wetness->SetScalarParameterValue(Parameter, 1.f);
			World->SendAllEndOfFrameUpdates();
			CaptureToPng(Capture, OutDir / TEXT("weather_gloves_wet.png"), nullptr, &WetGloves);
			Wetness->SetScalarParameterValue(Parameter, 0.f);
			World->SendAllEndOfFrameUpdates();
			TestTrue(TEXT("Wet glove shading changes the first-person frame"), CountColorChanges(DryGloves, WetGloves, 12) >= 32);
			Seek(Fire->Tick + 0.8);
		}
	}
	Replay->SetCaptureViewPlayer(nullptr);
	const bool bTestNativeView = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_TEST_NATIVE_VIEW")) == TEXT("1");
	if (bTestNativeView)
	{
		Shooter->ApplyWeaponAppearance(TEXT("P250"), FString());
		const auto* ViewWeapon = Weapons.FindByPredicate([](const UC2UWeaponModel* Model)
		{
			return Model->GetName() == TEXT("OriginalViewWeapon");
		});
		if (TestNotNull(TEXT("Has the original first-person weapon component"), ViewWeapon))
		{
			const auto* BodyMesh = OriginalMeshes.FindByPredicate([](const UPoseableMeshComponent* Mesh)
			{
				return !Mesh->bOnlyOwnerSee && Mesh->GetSkinnedAsset();
			});
			if (TestNotNull(TEXT("Has the original worldmodel skeleton"), BodyMesh))
			{
				const FReferenceSkeleton& Skeleton = (*BodyMesh)->GetSkinnedAsset()->GetRefSkeleton();
				C2U::FLocomotionState State;
				State.WeaponSet = TEXT("pistol");
				State.LocalVelocity = FVector2D(250.0, 0.0);
				TArray<FTransform> Walk, Draw;
				const bool bWalk = C2U::SampleLocomotion(Skeleton, State, Walk);
				State.DrawAge = 0.12;
				State.DrawWeaponSet = TEXT("p250");
				const bool bDraw = C2U::SampleLocomotion(Skeleton, State, Draw);
				if (TestTrue(TEXT("Samples worldmodel P250 draw over walking"), bWalk && bDraw))
				{
					const int32 Hand = Skeleton.FindBoneIndex(FName(TEXT("hand_R")));
					const int32 Leg = Skeleton.FindBoneIndex(FName(TEXT("leg_upper_R")));
					TestTrue(TEXT("Third-person draw moves the hand"), Hand != INDEX_NONE && !Walk[Hand].Equals(Draw[Hand], 0.01));
					TestTrue(TEXT("Third-person draw preserves the walking leg"), Leg != INDEX_NONE && Walk[Leg].Equals(Draw[Leg], 0.001));
				}
				State = C2U::FLocomotionState();
				TArray<FTransform> IdlePose, TurnPose, AirPose, CrouchAirPose;
				const bool bIdle = C2U::SampleLocomotion(Skeleton, State, IdlePose);
				State.TurnDegrees = 45.f;
				State.TurnAge = 0.18;
				const bool bTurn = C2U::SampleLocomotion(Skeleton, State, TurnPose);
				State.TurnAge = -1.0;
				State.bInAir = true;
				State.AirAge = 0.16;
				State.VerticalVelocity = 145.f;
				const bool bAir = C2U::SampleLocomotion(Skeleton, State, AirPose);
				State.CrouchAlpha = 1.f;
				const bool bCrouchAir = C2U::SampleLocomotion(Skeleton, State, CrouchAirPose);
				const int32 Foot = Skeleton.FindBoneIndex(FName(TEXT("ankle_L")));
				const int32 Thigh = Skeleton.FindBoneIndex(FName(TEXT("leg_upper_L")));
				if (TestTrue(TEXT("Samples idle, turn, jump and crouch jump"), bIdle && bTurn && bAir && bCrouchAir
					&& Foot != INDEX_NONE && Thigh != INDEX_NONE))
				{
					TestTrue(TEXT("Turn in place animates a planted idle leg"),
						!IdlePose[Foot].Equals(TurnPose[Foot], 0.01) || !IdlePose[Thigh].Equals(TurnPose[Thigh], 0.01));
					TestTrue(TEXT("Airborne crouch bends the legs differently"),
						!AirPose[Thigh].Equals(CrouchAirPose[Thigh], 0.01));
				}
			}
			for (const TCHAR* Pistol : { TEXT("USP-S"), TEXT("Desert Eagle") })
			{
				Shooter->ApplyWeaponAppearance(Pistol, FString());
				FC2UFirstPersonPose Start, Mid;
				const double Length = (*ViewWeapon)->GetFirstPersonDuration(EC2UFirstPersonAction::Reload);
				if (TestTrue(FString::Printf(TEXT("%s has an original reload"), Pistol), Length > 0.0
					&& (*ViewWeapon)->SampleFirstPersonPose(EC2UFirstPersonAction::Reload, 0.0, Start)
					&& (*ViewWeapon)->SampleFirstPersonPose(EC2UFirstPersonAction::Reload, Length * 0.25, Mid)))
				{
					const FTransform* ClipStart = Start.WeaponBoneLocals.Find(FName(TEXT("clip")));
					const FTransform* ClipMid = Mid.WeaponBoneLocals.Find(FName(TEXT("clip")));
					TestTrue(FString::Printf(TEXT("%s reload animates its magazine bone"), Pistol),
						ClipStart && ClipMid && !ClipStart->Equals(*ClipMid, 0.01));
				}
			}
			Shooter->ApplyWeaponAppearance(TEXT("P250"), FString());
			FC2UFirstPersonPose Idle;
			TestTrue(TEXT("P250 samples official idle"), (*ViewWeapon)->SampleFirstPersonPose(EC2UFirstPersonAction::Idle, 0.0, Idle));
			TestTrue(TEXT("P250 idle includes two hands and finger animation"),
				Idle.BonesInCamera.Contains(FName(TEXT("hand_L"))) && Idle.BonesInCamera.Contains(FName(TEXT("hand_R")))
				&& Idle.FingerRotations.Num() >= 10);
			for (const EC2UFirstPersonAction Action : {EC2UFirstPersonAction::Fire, EC2UFirstPersonAction::Reload, EC2UFirstPersonAction::Draw})
			{
				const double Duration = (*ViewWeapon)->GetFirstPersonDuration(Action);
				FC2UFirstPersonPose Active;
				TestTrue(TEXT("P250 samples the recorded action's original clip"), Duration > 0.0
					&& (*ViewWeapon)->SampleFirstPersonPose(Action, Duration * 0.35, Active));
				TestTrue(TEXT("Original action moves the weapon relative to idle"), !Active.WeaponInCamera.Equals(Idle.WeaponInCamera, 0.05));
			}
		}
		Shooter->PreviewInspect(-1.0);
		Shooter->PreviewInspect(-1.0);
		CaptureToPng(Capture, OutDir / TEXT("native_p250_idle.png"));
		const float IdlePitch = Shooter->PovCamera->GetRelativeRotation().Pitch;
		Shooter->ApplyViewAnimation(-1.0, 0.0, -1.0, -1.0, 0.0, 0.0, FVector::ZeroVector, FVector::ZeroVector, 0.0, false, false);
		TestTrue(TEXT("First-person shot adds a visible view kick"), Shooter->PovCamera->GetRelativeRotation().Pitch > IdlePitch + 0.5f);
		Shooter->PreviewInspect(-1.0);
		TestTrue(TEXT("View kick returns to the recorded view angle"), FMath::IsNearlyEqual(Shooter->PovCamera->GetRelativeRotation().Pitch, IdlePitch));
	}
	const FString PaintKey = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_TEST_WEAPON_SKIN"));
	if (!PaintKey.IsEmpty())
	{
		Shooter->ApplyWeaponAppearance(TEXT("P250"), FString());
		TArray<FColor> DefaultPixels;
		CaptureToPng(Capture, OutDir / TEXT("appearance_weapon_default.png"), nullptr, &DefaultPixels);
		Shooter->ApplyWeaponAppearance(TEXT("P250"), PaintKey);
		TArray<FColor> PaintedPixels;
		CaptureToPng(Capture, OutDir / TEXT("appearance_weapon_paint.png"), nullptr, &PaintedPixels);
		int32 Changed = 0;
		if (DefaultPixels.Num() == PaintedPixels.Num())
		{
			for (int32 I = 0; I < DefaultPixels.Num(); ++I)
			{
				Changed += DefaultPixels[I] != PaintedPixels[I] ? 1 : 0;
			}
		}
		TestTrue(TEXT("Original weapon finish changes the rendered first-person pixels"), Changed > 128);
	}
	if (FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_TEST_INSPECT")) == TEXT("1"))
	{
		const double Duration = Shooter->InspectDuration();
		if (TestTrue(TEXT("P250 has an original inspect clip"), Duration > 1.0))
		{
			TArray<FColor> IdlePixels;
			Shooter->PreviewInspect(-1.0);
			CaptureToPng(Capture, OutDir / TEXT("inspect_idle.png"), nullptr, &IdlePixels);
			TArray<FColor> InspectPixels;
			Shooter->PreviewInspect(Duration * 0.45);
			CaptureToPng(Capture, OutDir / TEXT("inspect_p250.png"), nullptr, &InspectPixels);
			int32 Changed = 0;
			for (int32 I = 0; I < FMath::Min(IdlePixels.Num(), InspectPixels.Num()); ++I)
			{
				Changed += IdlePixels[I] != InspectPixels[I] ? 1 : 0;
			}
			TestTrue(TEXT("The original inspect clip changes the rendered weapon and arms"), Changed > 128);
			const auto* ViewWeapon = Weapons.FindByPredicate([](const UC2UWeaponModel* ThisWeapon)
			{
				return ThisWeapon->GetName() == TEXT("OriginalViewWeapon");
			});
			if (TestNotNull(TEXT("Has a first-person weapon for the restart test"), ViewWeapon))
			{
				const auto Pose = [&](double Age, TArrayView<const double> Previous)
				{
					Shooter->ApplyViewAnimation(Age, -1.0, -1.0, -1.0, 0.0, 0.0,
						FVector::ZeroVector, FVector::ZeroVector, 0.0, false, false, false, Previous);
					return (*ViewWeapon)->GetComponentTransform();
				};
				const double DrawDuration = (*ViewWeapon)->GetFirstPersonDuration(EC2UFirstPersonAction::Draw);
				if (TestTrue(TEXT("P250 has an original draw for inspect handoff"), DrawDuration > 0.0))
				{
					const double DrawTime = DrawDuration * 0.25;
					const auto DrawPose = [&](double InspectAge, double DrawAge)
					{
						Shooter->ApplyViewAnimation(InspectAge, -1.0, -1.0, DrawAge, 0.0, 0.0,
							FVector::ZeroVector, FVector::ZeroVector, 0.0, false, false);
						return (*ViewWeapon)->GetComponentTransform();
					};
					const FTransform BeforeInspect = DrawPose(-1.0, DrawTime);
					TestTrue(TEXT("Inspect starts at the pose of the current draw"),
						BeforeInspect.Equals(DrawPose(0.0, DrawTime), 0.01));
					TestTrue(TEXT("Inspect moves beyond the initial draw pose through the handoff"),
						!BeforeInspect.Equals(DrawPose(0.12, DrawTime + 0.12), 0.01));
				}
				const double FirstGap = Duration * 0.45;
				const double FirstPress[] = { FirstGap };
				TestTrue(TEXT("Repressing inspect preserves the current weapon pose"),
					Pose(FirstGap, {}).Equals(Pose(0.0, MakeArrayView(FirstPress)), 0.01));
				const double BeforeSecondPress[] = { FirstGap + 0.1 };
				const double SecondPress[] = { 0.1, FirstGap + 0.1 };
				const FTransform Before = Pose(0.1, MakeArrayView(BeforeSecondPress));
				TestTrue(TEXT("Repressing during the restart preserves the blended weapon pose"),
					Before.Equals(Pose(0.0, MakeArrayView(SecondPress)), 0.01));
				const double End = AC2UPlayerProxy::InspectRestartDuration;
				const double AfterSecondPress[] = { 0.1 + End, FirstGap + 0.1 + End };
				TestTrue(TEXT("Reinspect blends back to the new clip within 0.3 seconds"),
					Pose(End, {}).Equals(Pose(End, MakeArrayView(AfterSecondPress)), 0.01));
			}
			Shooter->PreviewInspect(-1.0);
		}
	}
	if (bTestNativeView)
	{
		// A real knife-to-P250 switch from the Mirage fixture. Compare the sample at
		// the switch with the same recorded tick after intentionally sampling idle.
		bool bFoundDraw = false;
		for (int32 Player = 0; Player < Proxies.Num(); ++Player)
		{
			const C2U::FPlayerTrack& Track = Scene.Players[Player];
			const auto It = std::lower_bound(Track.Ticks.begin(), Track.Ticks.end(), 2549);
			if (It == Track.Ticks.end() || It == Track.Ticks.begin() || *It != 2549)
			{
				continue;
			}
			const size_t I = It - Track.Ticks.begin();
			const int32 Weapon = Track.Weapon[I];
			if (Weapon < 0 || Weapon == Track.Weapon[I - 1] || Scene.Weapons[Weapon] != "P250")
			{
				continue;
			}
			bFoundDraw = true;
			Seek(2549.0 + Scene.Meta.TickRate * 0.12);
			AC2UPlayerProxy* PlayerProxy = Proxies[Player];
			TInlineComponentArray<UC2UWeaponModel*> Models(PlayerProxy);
			const auto* Model = Models.FindByPredicate([](const UC2UWeaponModel* WeaponModel)
			{
				return WeaponModel->GetName() == TEXT("OriginalViewWeapon");
			});
			if (TestNotNull(TEXT("Switcher has a first-person weapon model"), Model))
			{
				const FTransform DrawPose = (*Model)->GetComponentTransform();
				PlayerProxy->PreviewInspect(-1.0);
				TestTrue(TEXT("Recorded weapon change actually selects draw"),
					!DrawPose.Equals((*Model)->GetComponentTransform(), 0.1));
			}
			Seek(2549.0 + Scene.Meta.TickRate * 0.12);
			Capture->ViewOwner = PlayerProxy;
			Camera->SetActorLocationAndRotation(PlayerProxy->PovCamera->GetComponentLocation(), PlayerProxy->PovCamera->GetComponentRotation());
			CaptureToPng(Capture, OutDir / TEXT("native_p250_draw.png"));
			break;
		}
		TestTrue(TEXT("The recording contains the P250 switch fixture"), bFoundDraw);
	}
	Capture->ViewOwner.Reset();
	Capture->FOVAngle = 58.f;
	Capture->bEnableFirstPersonFieldOfView = false;
	Capture->bEnableFirstPersonScale = false;
	Seek(Fire->Tick - 4.0);
	Snap(TEXT("player_move.png"), Shooter->GetActorLocation(), Shooter->GetActorForwardVector(), 88.0);
	AC2UPlayerProxy* Victim = Proxies[PlayerIndex(*Death)];
	Seek(Death->Tick + 4.0);
	Snap(TEXT("player_blood.png"), Victim->GetActorLocation(), Victim->GetActorForwardVector(), 95.0);
	if (bTestWeather)
	{
		for (AC2UCombatEffects* Effects : TActorRange<AC2UCombatEffects>(World))
		{
			TArray<FColor> WithBlood, WithoutBlood;
			CaptureToPng(Capture, OutDir / TEXT("weather_blood_hit.png"), nullptr, &WithBlood);
			Capture->HideActorComponents(Effects);
			CaptureToPng(Capture, OutDir / TEXT("weather_blood_off.png"), nullptr, &WithoutBlood);
			Capture->ClearHiddenComponents();
			int32 BloodPixels = 0;
			for (int32 Index = 0; Index < FMath::Min(WithBlood.Num(), WithoutBlood.Num()); ++Index)
			{
				const FColor A = WithBlood[Index], B = WithoutBlood[Index];
				BloodPixels += (2 * int32(A.R) - A.G - A.B) - (2 * int32(B.R) - B.G - B.B) > 30;
			}
			AddInfo(FString::Printf(TEXT("The recorded hit adds red spray in %d pixels"), BloodPixels));
			TestTrue(TEXT("The recorded hit renders visible blood spray"), BloodPixels >= 30);
			break;
		}
	}
	Seek(Death->Tick + 39.0);
	TestTrue(TEXT("A death snapshot has a ragdoll"), bool(TActorIterator<AC2URagdoll>(World)));
	Snap(TEXT("player_death.png"), Victim->GetActorLocation(), Victim->GetActorForwardVector(), 65.0);

	// A rifle held just before a shot, side on to the barrel and through the shooter's eyes:
	// right hand on the pistol grip, left hand under the handguard (player_rifle*.png).
	const auto RifleFire = std::find_if(Scene.Events.begin(), Scene.Events.end(), [&](const auto& Event)
	{
		const C2U::FValue* Weapon = Event.Find("weapon");
		return Event.Name == "weapon_fire" && PlayerIndex(Event) != INDEX_NONE && Weapon
			&& (Weapon->Str == "weapon_ak47" || Weapon->Str == "weapon_m4a1" || Weapon->Str == "weapon_m4a1_silencer"
				|| Weapon->Str == "weapon_galilar" || Weapon->Str == "weapon_famas");
	});
	if (RifleFire != Scene.Events.end())
	{
		AC2UPlayerProxy* Rifleman = Proxies[PlayerIndex(*RifleFire)];
		Seek(RifleFire->Tick - 6.0);
		// Aim direction turned 15 degrees, so the first camera Snap tries is square to the barrel.
		const FVector Aim = FRotator(0, Rifleman->PovCamera->GetComponentRotation().Yaw + 15.0, 0).Vector();
		Snap(TEXT("player_rifle.png"), Rifleman->GetActorLocation(), Aim, 110.0, 260.0, 10.0);
		const UC2UAgentModel::FHandTargets Hands = Rifleman->GetHandTargets(false);
		TestTrue(TEXT("A held rifle puts both hands on its original grip"), Hands.Right.IsSet() && Hands.Left.IsSet());
		if (Hands.Right && Hands.Left)
		{
			TestTrue(TEXT("The support hand reaches forward to the handguard"),
				FVector::Dist(Hands.Right->GetLocation(), Hands.Left->GetLocation()) > 20.0);
		}
		Capture->ViewOwner = Rifleman;
		Capture->FOVAngle = Rifleman->PovCamera->FieldOfView;
		Capture->bEnableFirstPersonScale = true;
		Capture->FirstPersonScale = 0.8f;
		Camera->SetActorLocationAndRotation(Rifleman->PovCamera->GetComponentLocation(), Rifleman->PovCamera->GetComponentRotation());
		CaptureToPng(Capture, OutDir / TEXT("player_rifle_pov.png"));
		if (bTestNativeView)
		{
			for (const TCHAR* Weapon : { TEXT("AK-47"), TEXT("knife_t") })
			{
				Rifleman->ApplyWeaponAppearance(Weapon, FString());
				Rifleman->PreviewInspect(-1.0);
				Rifleman->PreviewInspect(-1.0);
				TInlineComponentArray<UPoseableMeshComponent*> Meshes(Rifleman);
				int32 ArmMeshes = 0;
				for (const UPoseableMeshComponent* Mesh : Meshes)
				{
					if (!Mesh->bOnlyOwnerSee || Mesh->ComponentHasTag(TEXT("C2U.POV.Body")) || Mesh->GetBoneIndex(FName(TEXT("clavicle_L"))) == INDEX_NONE)
					{
						continue;
					}
					++ArmMeshes;
					for (const TCHAR* Side : {TEXT("L"), TEXT("R")})
					{
						const auto Location = [Mesh, Side](const TCHAR* Stem)
						{
							return Mesh->GetBoneTransform(FName(*FString::Printf(TEXT("%s_%s"), Stem, Side)), RTS_Component).GetLocation();
						};
						TestTrue(TEXT("First-person sleeve remains attached to the shoulder"),
							FVector::Dist(Location(TEXT("clavicle")), Location(TEXT("arm_upper"))) < 26.0);
						const double Forearm = FVector::Dist(Location(TEXT("arm_lower")), Location(TEXT("hand")));
						TestTrue(TEXT("First-person forearm keeps its source length"), Forearm > 25.0 && Forearm < 31.0);
					}
				}
				TestTrue(TEXT("Tested the original arms and sleeves"), ArmMeshes >= 2);
				CaptureToPng(Capture, OutDir / FString::Printf(TEXT("player_arms_%s.png"), Weapon));
			}
		}
		Capture->ViewOwner.Reset();
		Capture->FOVAngle = 58.f;
		Capture->bEnableFirstPersonScale = false;
	}

	if (bTestNativeView)
	{
		const AC2UPlayerProxy* TestPlayer = Proxies[0];
		const auto CapturePose = [&](int32 Tick, const TCHAR* Name)
		{
			Seek(Tick);
			Snap(Name, TestPlayer->GetActorLocation(), TestPlayer->GetActorForwardVector(), 95.0, 315.0, 10.0);
		};
		const auto HeadPitchFromChest = [&]() -> TOptional<double>
		{
			TInlineComponentArray<UPoseableMeshComponent*> Models(TestPlayer);
			for (const UPoseableMeshComponent* Mesh : Models)
			{
				if (!Mesh->bOnlyOwnerSee && Mesh->IsVisible() && Mesh->GetBoneIndex(FName(TEXT("head_0"))) != INDEX_NONE)
				{
					const FVector Head = Mesh->GetBoneTransform(FName(TEXT("head_0"))).GetLocation();
					const FVector Chest = Mesh->GetBoneTransform(FName(TEXT("spine_3"))).GetLocation();
					return FVector::DotProduct(Head - Chest, TestPlayer->GetActorForwardVector());
				}
			}
			return {};
		};
		CapturePose(23612, TEXT("pose_look_up.png"));
		const TOptional<double> Up = HeadPitchFromChest();
		CapturePose(31645, TEXT("pose_look_down.png"));
		const TOptional<double> Down = HeadPitchFromChest();
		TestTrue(TEXT("Looking down and up place the head differently relative to the chest"),
			Up && Down && FMath::Abs(*Up - *Down) > 3.0);
		CapturePose(9318, TEXT("pose_jump.png"));
		CapturePose(9350, TEXT("pose_crouch_jump.png"));
		const UC2UAgentModel* PlayerAgent = TestPlayer->FindComponentByClass<UC2UAgentModel>();
		TestTrue(TEXT("Crouch jump uses the original agent animation"), PlayerAgent && PlayerAgent->IsUsingOriginalLocomotion());
	}

	if (FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_TEST_M4")) == TEXT("1"))
	{
		const struct { int32 Player; int32 Tick; const TCHAR* Name; } Cases[] = {
			{1, 55055, TEXT("m4a4_grip.png")}, {5, 39050, TEXT("m4a1s_grip.png")}
		};
		for (const auto& Case : Cases)
		{
			Seek(Case.Tick);
			AC2UPlayerProxy* Rifleman = Proxies[Case.Player];
			const auto Grip = Rifleman->GetHandTargets(false);
			const TInlineComponentArray<UPoseableMeshComponent*> FirstPersonMeshes(Rifleman);
			TestTrue(TEXT("The original rifle view includes a visible sleeve"), FirstPersonMeshes.ContainsByPredicate([](const UPoseableMeshComponent* Mesh)
			{
				return Mesh->IsVisible() && Mesh->bOnlyOwnerSee && Mesh->ComponentHasTag(TEXT("C2U.POV.Sleeve"));
			}));
			TInlineComponentArray<UPoseableMeshComponent*> Meshes(Rifleman);
			const auto* Body = Meshes.FindByPredicate([](const UPoseableMeshComponent* Mesh)
			{
				return !Mesh->bOnlyOwnerSee && Mesh->IsVisible() && Mesh->GetBoneIndex(TEXT("hand_L")) != INDEX_NONE;
			});
			if (TestTrue(TEXT("Recorded M4 has a body and two original grip points"), Body && Grip.Left && Grip.Right))
			{
				const double LeftError = FVector::Dist((*Body)->GetBoneTransform(TEXT("hand_L")).GetLocation(), Grip.Left->GetLocation());
				const double RightError = FVector::Dist((*Body)->GetBoneTransform(TEXT("hand_R")).GetLocation(), Grip.Right->GetLocation());
				AddInfo(FString::Printf(TEXT("%s left/right grip error %.3f / %.3f cm"), Case.Name, LeftError, RightError));
				TestTrue(TEXT("Both hands remain on the M4 while looking down"), LeftError < 0.5 && RightError < 0.3);
			}
			const auto Bore = Rifleman->GetVisualMuzzle(false);
			const C2U::FPlayerSample Recorded = C2U::SamplePlayer(Scene.Players[Case.Player], Case.Tick);
			const FVector Aim = FRotator(Recorded.Pitch, Recorded.Yaw, 0).Vector();
			if (TestTrue(TEXT("Recorded rifle has a world muzzle"), Bore.IsSet()))
			{
				const double Alignment = FVector::DotProduct(Bore->GetUnitAxis(EAxis::X), Aim);
				AddInfo(FString::Printf(TEXT("%s barrel versus recorded view cosine %.5f"), Case.Name, Alignment));
				TestTrue(TEXT("The rifle barrel points along the recorded view"), Alignment > 0.995);
			}
			Snap(Case.Name, Rifleman->GetActorLocation(), Rifleman->GetActorForwardVector(), 128.0, 200.0, 12.0);
		}
	}

	if (FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_TEST_BREAKABLES")) == TEXT("1"))
	{
		const FName IntactTag(TEXT("C2U.Breakable.Intact"));
		const FName FragmentTag(TEXT("C2U.Breakable.Fragment"));
		AC2UMapActor* Map = Replay->GetMap();
		const auto Count = [&](FName Tag, const FVector& Center)
		{
			int32 Visible = 0;
			for (const UStaticMeshComponent* Mesh : TInlineComponentArray<UStaticMeshComponent*>(Map))
			{
				Visible += Mesh->IsVisible() && Mesh->ComponentHasTag(Tag)
					&& FVector::DistSquared(Mesh->Bounds.Origin, Center) < FMath::Square(650.0);
			}
			return Visible;
		};
		const auto RecordedBreak = [&](const FVector& Origin) -> int32
		{
			for (const C2U::FEvent& Event : Scene.Events)
			{
				const C2U::FValue* Evidence = Event.Find("evidence");
				const C2U::FValue* Position = Event.Find("position");
				if (Event.Name == "break_prop" && Evidence && Evidence->Kind == C2U::FValue::EKind::Str
					&& Evidence->Str == "entity_removed" && Position && Position->Kind == C2U::FValue::EKind::Vec3
					&& FVector(Position->Vec3.X, Position->Vec3.Y, Position->Vec3.Z).Equals(Origin, 8.0))
				{
					return Event.Tick;
				}
			}
			return INDEX_NONE;
		};
		const int32 MarketBreak = RecordedBreak(FVector(-4874.26, 685.48, -182.88));
		const int32 VipBreak = RecordedBreak(FVector(-3393.44, 2473.96, -335.28));
		if (FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_TEST_ENTITY_BREAK")) == TEXT("1"))
		{
			TestEqual(TEXT("The market shutter uses the recorded entity replacement tick"), MarketBreak, 2384);
			TestEqual(TEXT("The VIP panel uses the recorded deletion tick"), VipBreak, 1996);
		}
		const struct { int32 Tick; FVector Center; FVector Side; const TCHAR* Name; } Panels[] = {
			{VipBreak, FVector(-3369, 2470, -329), FVector(1, 0, 0), TEXT("vip")},
			{MarketBreak, FVector(-4834, 693, -183), FVector(0.199, -0.980, 0), TEXT("market")}
		};
		for (const auto& Panel : Panels)
		{
			if (Panel.Tick == INDEX_NONE)
			{
				continue;
			}
			const FVector EyePoint = Panel.Center + Panel.Side * 170.0 + FVector(0, 0, 24);
			Camera->SetActorLocationAndRotation(EyePoint, (Panel.Center - EyePoint).Rotation());
			Seek(Panel.Tick - 3);
			const int32 Intact = Count(IntactTag, Panel.Center);
			TestTrue(TEXT("The original panel is visible before it breaks"), Intact > 0);
			CaptureToPng(Capture, OutDir / FString::Printf(TEXT("breakable_%s_before.png"), Panel.Name));
			Seek(Panel.Tick + 8);
			TestTrue(TEXT("The original panel is replaced by separate fragments"),
				Count(IntactTag, Panel.Center) < Intact && Count(FragmentTag, Panel.Center) >= 5);
			CaptureToPng(Capture, OutDir / FString::Printf(TEXT("breakable_%s_after.png"), Panel.Name));
			Seek(Panel.Tick - 3);
			TestTrue(TEXT("Rewinding restores the original panel"), Count(IntactTag, Panel.Center) == Intact);
		}
	}

	// Locomotion from the recording, seen from the side: running, shift-walking, crouch-walking
	// and crouched still, each at two moments half a step apart (gait_<state>_<n>.png).
	struct FGaitCase { const TCHAR* Name; TFunction<bool(const C2U::FPlayerSample&)> Match; };
	const FGaitCase Cases[] = {
		{TEXT("run"), [](const C2U::FPlayerSample& S) { return S.DuckAmount < 0.05f && !S.bWalking && FVector(S.Velocity.X, S.Velocity.Y, 0).Size() > 560.0; }},
		{TEXT("strafe"), [](const C2U::FPlayerSample& S)
		{
			const FVector Velocity(S.Velocity.X, S.Velocity.Y, 0.0);
			const FVector Right = FRotator(0.0, S.Yaw + 90.0, 0.0).Vector();
			return S.DuckAmount < 0.05f && Velocity.SizeSquared() > FMath::Square(160.0)
				&& FMath::Abs(Right.Dot(Velocity.GetSafeNormal())) > 0.70;
		}},
		{TEXT("walk"), [](const C2U::FPlayerSample& S) { const double V = FVector(S.Velocity.X, S.Velocity.Y, 0).Size(); return S.DuckAmount < 0.05f && S.bWalking && V > 220.0 && V < 360.0; }},
		{TEXT("crouchwalk"), [](const C2U::FPlayerSample& S) { return S.DuckAmount > 0.95f && FVector(S.Velocity.X, S.Velocity.Y, 0).Size() > 150.0; }},
		{TEXT("crouch"), [](const C2U::FPlayerSample& S) { return S.DuckAmount > 0.95f && FVector(S.Velocity.X, S.Velocity.Y, 0).Size() < 5.0; }},
	};
	for (const FGaitCase& Case : Cases)
	{
		int32 Found = INDEX_NONE;
		double FoundTick = 0.0;
		for (int32 P = 0; P < Proxies.Num() && Found == INDEX_NONE; ++P)
		{
			const C2U::FPlayerTrack& Track = Scene.Players[P];
			// Need the state held for 0.6 s, so both shots show the same gait.
			for (size_t I = 0; I + 40 < Track.Num(); I += 7)
			{
				bool bHeld = true;
				for (size_t J = I; J <= I + 40 && bHeld; J += 8)
				{
					const C2U::FPlayerSample S = C2U::SamplePlayer(Track, Track.Ticks[J]);
					bHeld = S.bAlive && !S.bAirborne && Case.Match(S);
				}
				if (bHeld)
				{
					Found = P;
					FoundTick = Track.Ticks[I + 20];
					break;
				}
			}
		}
		if (!TestTrue(FString::Printf(TEXT("Recording has a %s segment"), Case.Name), Found != INDEX_NONE))
		{
			continue;
		}
		const C2U::FPlayerSample S = C2U::SamplePlayer(Scene.Players[Found], FoundTick);
		const double Speed = FVector(S.Velocity.X, S.Velocity.Y, 0).Size();
		const double HalfStepTicks = Speed > 5.0 ? Scene.Meta.TickRate / AC2UPlayerProxy::GaitCadence(Speed, S.DuckAmount) * 0.5 : 16.0;
		AddInfo(FString::Printf(TEXT("gait %s: player %d tick %.0f, %.0f cm/s, %.2f steps/s, duck %.2f"), Case.Name, Found,
			FoundTick, Speed, Speed > 5.0 ? AC2UPlayerProxy::GaitCadence(Speed, S.DuckAmount) : 0.0, S.DuckAmount));
		for (int32 Shot = 0; Shot < 2; ++Shot)
		{
			Seek(FoundTick + Shot * HalfStepTicks);
			AC2UPlayerProxy* Walker = Proxies[Found];
			const UC2UAgentModel* Agent = Walker->FindComponentByClass<UC2UAgentModel>();
			if (FPaths::FileExists(SceneFile + TEXT(".agents.json")))
			{
				TestTrue(FString::Printf(TEXT("%s uses original third-person locomotion"), Case.Name),
					Agent && Agent->IsUsingOriginalLocomotion());
			}
			const C2U::FPlayerSample Now = C2U::SamplePlayer(Scene.Players[Found], Replay->GetPlaybackTick());
			const FVector Heading = Speed > 5.0 ? FVector(Now.Velocity.X, Now.Velocity.Y, 0).GetSafeNormal() : Walker->GetActorForwardVector();
			// Snap starts 75 degrees off the given direction: close to a side view of the stride.
			// Pulled back and level with the chest so the whole body, head included, shows the posture.
			Snap(*FString::Printf(TEXT("gait_%s_%d.png"), Case.Name, Shot), Walker->GetActorLocation(), Heading, 95.0, 400.0, 15.0);
		}
	}
	return true;
}

namespace
{
	UWorld* CreateMovieWorld(FName Name)
	{
		const UWorld::InitializationValues Init = UWorld::InitializationValues()
			.ShouldSimulatePhysics(true).EnableTraceCollision(true).AllowAudioPlayback(false)
			.CreateNavigation(false).CreateAISystem(false);
		return UWorld::CreateWorld(EWorldType::Game, false, Name, nullptr, true, ERHIFeatureLevel::Num, &Init);
	}

	void BeginMovieFrame(UWorld& World, int32 Frame, float Step)
	{
		// All exports run inside one engine tick. Give each capture its own skinning revision
		// and rendering frame, as a normal viewport frame would have.
		++GFrameCounter;
		if (World.Scene)
		{
			World.Scene->IncrementFrameNumber();
		}
		if (Frame > 0)
		{
			// Step from the previous pose, then let the caller publish post-physics skins.
			World.Tick(LEVELTICK_All, Step);
		}
	}

	void EnqueueMovieFrameEnd(UWorld& World)
	{
		FSceneInterface* Scene = World.Scene;
		ENQUEUE_RENDER_COMMAND(C2UOfflineFrameEnd)([Scene](FRHICommandListImmediate& RHICmdList)
		{
			if (Scene)
			{
				Scene->EndFrame(RHICmdList);
			}
			// This loop runs within one engine tick, so the normal game loop cannot
			// retire D3D12 upload pages and deferred resource deletions per capture.
			RHICmdList.EndFrame();
		});
	}

	void UpdateMovieCamera(UC2UViewCapture& Capture, AC2UPlayerProxy& Player)
	{
		const UCameraComponent& Pov = *Player.PovCamera;
		Capture.SetWorldLocationAndRotation(Pov.GetComponentLocation(), Pov.GetComponentRotation());
		Capture.ViewOwner = &Player;
		Capture.FOVAngle = Pov.FieldOfView;
		Capture.bEnableFirstPersonScale = Pov.bEnableFirstPersonScale;
		Capture.FirstPersonScale = Pov.FirstPersonScale;
		Capture.bEnableFirstPersonFieldOfView = Pov.bEnableFirstPersonFieldOfView;
		Capture.FirstPersonFieldOfView = Pov.FirstPersonFieldOfView;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UMovieFrameStateTest, "C2U.Runtime.MovieFrameState",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UMovieFrameStateTest::RunTest(const FString& Parameters)
{
	UWorld* World = CreateMovieWorld(TEXT("C2UMovieFrameStateWorld"));
	FWorldContext& Context = GEngine->CreateNewWorldContext(EWorldType::Game);
	Context.SetCurrentWorld(World);
	ON_SCOPE_EXIT
	{
		GEngine->DestroyWorldContext(World);
		World->DestroyWorld(false);
	};
	AC2UPlayerProxy* Player = World->SpawnActor<AC2UPlayerProxy>();
	ASceneCapture2D* Camera = World->SpawnActor<ASceneCapture2D>();
	UC2UViewCapture* Capture = NewObject<UC2UViewCapture>(Camera);
	Capture->SetupAttachment(Camera->GetRootComponent());
	Capture->bCaptureEveryFrame = false;
	Capture->bCaptureOnMovement = false;
	Capture->RegisterComponent();

	AActor* BodyActor = World->SpawnActor<AActor>();
	UBoxComponent* Body = NewObject<UBoxComponent>(BodyActor);
	BodyActor->SetRootComponent(Body);
	Body->SetCollisionEnabled(ECollisionEnabled::QueryAndPhysics);
	Body->SetCollisionObjectType(ECC_PhysicsBody);
	Body->SetWorldLocation(FVector(0, 0, 1000));
	Body->RegisterComponent();
	Body->SetSimulatePhysics(true);
	const double StartZ = Body->GetComponentLocation().Z;

	constexpr float Step = 1.0f / 30.0f;
	const uint64 FirstFrame = GFrameCounter;
	const double FirstTime = World->GetTimeSeconds();
	BeginMovieFrame(*World, 0, Step);
	UpdateMovieCamera(*Capture, *Player);
	TestEqual(TEXT("Frame zero leaves physics at the seek pose"), Body->GetComponentLocation().Z, StartZ);
	TestTrue(TEXT("First-person visibility uses the recorded player"), Capture->GetViewOwner() == Player);
	TestEqual(TEXT("Unscoped POV uses its current FOV"), Capture->FOVAngle, 90.0f);
	TestFalse(TEXT("Offline world never plays audio"), World->AllowAudioPlayback());

	for (int32 Frame = 1; Frame <= 4; ++Frame)
	{
		BeginMovieFrame(*World, Frame, Step);
	}
	Player->SetReplayScope(40.0f, true);
	Player->PovCamera->SetEnableFirstPersonFieldOfView(true);
	Player->PovCamera->SetFirstPersonFieldOfView(68.0f);
	UpdateMovieCamera(*Capture, *Player);
	TestEqual(TEXT("Each capture advances the skeletal frame counter once"), GFrameCounter, FirstFrame + 5);
	TestTrue(TEXT("The capture world advances by four fixed steps"), FMath::IsNearlyEqual(World->GetTimeSeconds() - FirstTime, 4.0 * Step, 0.0001));
	TestTrue(TEXT("A simulated body falls between captured frames"), Body->GetComponentLocation().Z < StartZ);
	TestEqual(TEXT("The capture updates FOV on scope changes"), Capture->FOVAngle, 40.0f);
	TestTrue(TEXT("First-person scale follows the POV camera"), Capture->bEnableFirstPersonScale && Capture->FirstPersonScale == Player->PovCamera->FirstPersonScale);
	TestTrue(TEXT("The separate viewmodel FOV follows the POV camera"), Capture->bEnableFirstPersonFieldOfView && Capture->FirstPersonFieldOfView == 68.0f);
	Player->SetReplayScope(90.0f, false);
	UpdateMovieCamera(*Capture, *Player);
	TestEqual(TEXT("The capture restores the unscoped FOV"), Capture->FOVAngle, 90.0f);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UPlayerMovieTest, "C2U.Export.PlayerMovie",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UPlayerMovieTest::RunTest(const FString& Parameters)
{
	const FString Output = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_MOVIE_DIR"));
	if (Output.IsEmpty())
	{
		return true;
	}
	const FString SceneFile = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_MOVIE_SCENE"));
	const FString MapFile = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_MOVIE_MAP"));
	const int32 Slot = FCString::Atoi(*FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_MOVIE_PLAYER"))) - 1;
	const double StartSeconds = FMath::Max(0.0, FCString::Atod(*FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_MOVIE_START"))));
	const double MaxSeconds = FCString::Atod(*FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_MOVIE_SECONDS")));
	if (!FApp::CanEverRender() || SceneFile.IsEmpty() || Slot < 0
		|| !IFileManager::Get().MakeDirectory(*Output, true))
	{
		AddError(TEXT("Movie capture requires a renderer, output directory, scene and positive player slot"));
		return false;
	}

	UWorld* World = CreateMovieWorld(TEXT("C2UPlayerMovieWorld"));
	FWorldContext& Context = GEngine->CreateNewWorldContext(EWorldType::Game);
	Context.SetCurrentWorld(World);
	ON_SCOPE_EXIT
	{
		GEngine->DestroyWorldContext(World);
		World->DestroyWorld(false);
		CollectGarbage(RF_NoFlags, true);
		FlushRenderingCommands();
	};
	AC2USkyActor* Sky = World->SpawnActor<AC2USkyActor>();
	Sky->bRealTimeSkyCapture = false;
	const FString TimeText = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_MOVIE_TIME"));
	Sky->SetTimeOfDay(TimeText.IsEmpty() ? 12.f : FCString::Atof(*TimeText));
	Sky->SetStormEnabled(FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_MOVIE_STORM")) == TEXT("1"));
	AC2UReplayActor* Replay = World->SpawnActor<AC2UReplayActor>();
	Replay->MapFile.FilePath = MapFile;
	FString Error;
	const bool bBoundMapMemory = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_MOVIE_MAP_BUDGET")) == TEXT("1");
	if (!Replay->LoadSceneDeferred(SceneFile, Error, StartSeconds, Slot) || !Replay->LoadMapForScene(true, Error, bBoundMapMemory))
	{
		AddError(Error);
		return false;
	}
	const TArray<AC2UPlayerProxy*> Proxies = Replay->GetProxies();
	if (!Proxies.IsValidIndex(Slot))
	{
		AddError(TEXT("Movie capture player slot is out of range"));
		return false;
	}
	AC2UPlayerProxy* Player = Proxies[Slot];
	Replay->SetCaptureViewPlayer(Player);
	Replay->SetActorTickEnabled(false); // The export, not the actor tick, advances the replay.
	if (bBoundMapMemory)
	{
		UEngine::TrimMemory(); // Reclaim the released glTF source and import staging before allocating capture targets.
	}
	const C2U::FScene& Scene = *Replay->GetScene();
	constexpr int32 Fps = 30;
	constexpr int32 Width = 1920;
	constexpr int32 Height = 1080;
	const double Remaining = (Scene.Meta.LastTick - Scene.Meta.FirstTick) / Scene.Meta.TickRate - StartSeconds;
	const int32 FrameCount = FMath::CeilToInt(FMath::Max(0.0, FMath::Min(Remaining, MaxSeconds > 0.0 ? MaxSeconds : Remaining)) * Fps);
	if (FrameCount == 0)
	{
		AddError(TEXT("Movie capture range is empty"));
		return false;
	}

	UTextureRenderTarget2D* Target = NewObject<UTextureRenderTarget2D>();
	Target->RenderTargetFormat = RTF_RGBA8_SRGB;
	Target->InitAutoFormat(Width, Height);
	Target->UpdateResourceImmediate(true);
	ASceneCapture2D* Camera = World->SpawnActor<ASceneCapture2D>();
	UC2UViewCapture* Capture = NewObject<UC2UViewCapture>(Camera);
	Capture->SetupAttachment(Camera->GetRootComponent());
	Capture->TextureTarget = Target;
	Capture->CaptureSource = ESceneCaptureSource::SCS_FinalToneCurveHDR;
	Capture->bCaptureEveryFrame = false;
	Capture->bCaptureOnMovement = false;
	Capture->bAlwaysPersistRenderingState = true;
	UpdateMovieCamera(*Capture, *Player);
	Capture->ShowFlags.SetEyeAdaptation(true);
	Capture->ShowFlags.SetLumenGlobalIllumination(true);
	Capture->ShowFlags.SetLumenReflections(true);
	Capture->ShowFlags.SetMotionBlur(false);
	Capture->RegisterComponent();
	USkyLightComponent::UpdateSkyCaptureContents(World);

	constexpr float Step = 1.0f / Fps;
	const double StartTick = Scene.Meta.FirstTick + StartSeconds * Scene.Meta.TickRate;
	for (int32 Warmup = 0; Warmup < 16; ++Warmup)
	{
		// Advance render/exposure time while the replay and its corpses are still paused.
		BeginMovieFrame(*World, Warmup + 1, Step);
		Replay->AdvanceCaptureTick(StartTick);
		UpdateMovieCamera(*Capture, *Player);
		Sky->AdvanceStormForView(Capture->GetComponentLocation(), Capture->GetForwardVector(), Step);
		Capture->CaptureScene();
		EnqueueMovieFrameEnd(*World);
		FlushRenderingCommands();
	}
#if WITH_EDITOR
	if (GShaderCompilingManager)
	{
		GShaderCompilingManager->FinishAllCompilation();
	}
	FAssetCompilingManager::Get().FinishAllCompilation();
#endif
	const FString ProgressPath = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_MOVIE_PROGRESS"));
	const FString ProgressTemp = ProgressPath + TEXT(".tmp");
	const auto PublishProgress = [&](int32 FramesDone)
	{
		if (ProgressPath.IsEmpty())
		{
			return;
		}
		const FString Snapshot = FString::Printf(TEXT("v1 rendering %d %d\n"), FramesDone, FrameCount);
		// Close the temporary file before replacing the public snapshot. Never truncate it in place.
		if (FFileHelper::SaveStringToFile(Snapshot, *ProgressTemp, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
		{
#if PLATFORM_WINDOWS
			if (!::ReplaceFileW(*ProgressPath, *ProgressTemp, nullptr, 0, nullptr, nullptr)
				&& ::GetLastError() == ERROR_FILE_NOT_FOUND)
			{
				::MoveFileExW(*ProgressTemp, *ProgressPath, 0);
			}
#else
			std::rename(TCHAR_TO_UTF8(*ProgressTemp), TCHAR_TO_UTF8(*ProgressPath));
#endif
		}
	};
	ON_SCOPE_EXIT
	{
		if (!ProgressPath.IsEmpty())
		{
			IFileManager::Get().Delete(*ProgressTemp, false, false, true);
		}
	};
	UE_LOG(LogTemp, Display, TEXT("C2U movie: player %d %s, %d frames at %d fps"), Slot + 1, *Player->PlayerName, FrameCount, Fps);
	PublishProgress(0);
	Replay->SetPlaying(true); // Let ragdolls simulate without running the replay actor tick or audio.
	double NextProgress = FPlatformTime::Seconds() + 0.25;
	TArray<FColor> Pixels;
	TArray64<uint8> Compressed;
	for (int32 Frame = 0; Frame < FrameCount; ++Frame)
	{
		BeginMovieFrame(*World, Frame, Step);
		Replay->AdvanceCaptureTick(StartTick + (static_cast<double>(Frame) / Fps) * Scene.Meta.TickRate);
		UpdateMovieCamera(*Capture, *Player);
		if (Frame > 0)
		{
			Sky->AdvanceStormForView(Capture->GetComponentLocation(), Capture->GetForwardVector(), Step);
		}
		Capture->CaptureScene();
		if (!Target->GameThread_GetRenderTargetResource()->ReadPixels(Pixels) || Pixels.Num() != Width * Height
			|| !FImageUtils::CompressImage(Compressed, TEXT("jpg"), FImageView(Pixels.GetData(), Width, Height), 92)
			|| !FFileHelper::SaveArrayToFile(Compressed, *(Output / FString::Printf(TEXT("frame-%06d.jpg"), Frame))))
		{
			AddError(FString::Printf(TEXT("Movie capture failed on frame %d"), Frame));
			return false;
		}
		EnqueueMovieFrameEnd(*World);
		const int32 FramesDone = Frame + 1;
		if (Frame % 120 == 0 || FramesDone == FrameCount)
		{
			constexpr uint64 MiB = 1024 * 1024;
			const FPlatformMemoryStats Memory = FPlatformMemory::GetStats();
			UE_LOG(LogTemp, Display, TEXT("C2U movie memory at frame %d: process commit %llu MiB, system commit remaining %llu MiB"),
				FramesDone, static_cast<unsigned long long>(Memory.UsedVirtual / MiB), static_cast<unsigned long long>(Memory.AvailableVirtual / MiB));
		}
		const double Now = FPlatformTime::Seconds();
		if (FramesDone == 1 || FramesDone == FrameCount || Now >= NextProgress)
		{
			PublishProgress(FramesDone);
			NextProgress = Now + 0.25;
		}
		if (Frame % 900 == 0 || Frame == FrameCount - 1)
		{
			UE_LOG(LogTemp, Display, TEXT("C2U movie frame %d / %d"), Frame + 1, FrameCount);
		}
	}
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
