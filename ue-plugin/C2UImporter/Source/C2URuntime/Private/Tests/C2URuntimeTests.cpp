// Automation tests for the C2U runtime. Run headless with ue-plugin/tests/run_ue_tests.ps1,
// or in the editor via Tools > Session Frontend > Automation, filter "C2U".

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "C2UMapActor.h"
#include "C2UGameMode.h"
#include "C2UHudAssets.h"
#include "GameFramework/WorldSettings.h"
#include "C2UFreeCameraPawn.h"
#include "Components/SphereComponent.h"
#include "C2URagdoll.h"
#include "C2UCombatEffects.h"
#include "EngineUtils.h"
#include "C2UPlayerProxy.h"
#include "C2UWeaponModel.h"
#include "Components/PoseableMeshComponent.h"
#include "C2UReplayActor.h"
#include "C2USceneFile.h"
#include "Camera/CameraComponent.h"
#include "Camera/CameraActor.h"
#include "Camera/PlayerCameraManager.h"
#include "GameFramework/PlayerController.h"
#include "Components/StaticMeshComponent.h"
#include "Components/BoxComponent.h"
#include "Components/CapsuleComponent.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "HAL/PlatformMisc.h"
#include "Misc/Paths.h"

#include <algorithm>

namespace
{
	// The scene run_tests.ps1 converts from the test demo, unless C2U_TEST_SCENE says otherwise.
	FString TestScenePath()
	{
		const FString FromEnv = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_TEST_SCENE"));
		if (!FromEnv.IsEmpty())
		{
			return FromEnv;
		}
		return FPaths::ConvertRelativePathToFull(FPaths::ProjectDir() / TEXT("../target/ue-plugin-tests/scene.c2u"));
	}

	// The map run_ue_tests.ps1 exports, unless C2U_TEST_MAP says otherwise.
	FString TestMapPath()
	{
		const FString FromEnv = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_TEST_MAP"));
		if (!FromEnv.IsEmpty())
		{
			return FromEnv;
		}
		return FPaths::ConvertRelativePathToFull(
			FPaths::ProjectDir() / TEXT("../target/ue-plugin-tests/maps/de_mirage/de_mirage.gltf"));
	}

	// A throwaway game world, torn down when this goes out of scope.
	struct FScopedTestWorld
	{
		UWorld* World = nullptr;

		FScopedTestWorld()
		{
			World = UWorld::CreateWorld(EWorldType::Game, false, TEXT("C2UTestWorld"));
			FWorldContext& Context = GEngine->CreateNewWorldContext(EWorldType::Game);
			Context.SetCurrentWorld(World);
		}

		~FScopedTestWorld()
		{
			GEngine->DestroyWorldContext(World);
			World->DestroyWorld(false);
		}
	};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UFreeFlightTest, "C2U.Runtime.FreeFlight",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UFreeFlightTest::RunTest(const FString& Parameters)
{
	FScopedTestWorld TestWorld;
	AActor* Wall = TestWorld.World->SpawnActor<AActor>();
	UBoxComponent* Box = NewObject<UBoxComponent>(Wall);
	Wall->SetRootComponent(Box);
	Box->SetBoxExtent(FVector(10, 200, 200));
	Box->SetCollisionProfileName(TEXT("BlockAll"));
	Box->RegisterComponent();
	Wall->SetActorLocation(FVector(150, 0, 0));
	AC2UFreeCameraPawn* Camera = TestWorld.World->SpawnActor<AC2UFreeCameraPawn>();
	if (!TestNotNull(TEXT("Free camera spawns"), Camera))
	{
		return false;
	}
	FHitResult Hit;
	TestTrue(TEXT("The wall still blocks scene traces"), TestWorld.World->LineTraceSingleByChannel(
		Hit, FVector::ZeroVector, FVector(300, 0, 0), ECC_Visibility));
	Camera->SetActorLocation(FVector(300, 0, 0), true, &Hit);
	TestTrue(TEXT("Free camera's swept movement passes through the wall"),
		Camera->GetActorLocation().Equals(FVector(300, 0, 0)) && !Hit.bBlockingHit);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2USceneFileTest, "C2U.Runtime.LoadSceneFile",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2USceneFileTest::RunTest(const FString& Parameters)
{
	C2U::FScene Scene;
	FString Error;
	AddExpectedMessage(TEXT("Failed to read file 'Z:/does/not/exist.c2u'"), ELogVerbosity::Warning,
		EAutomationExpectedMessageFlags::Contains, 1, false);
	TestFalse(TEXT("Missing file is rejected"), C2U::LoadSceneFile(TEXT("Z:/does/not/exist.c2u"), Scene, Error));
	TestFalse(TEXT("Error message is set"), Error.IsEmpty());

	const FString Path = TestScenePath();
	if (!FPaths::FileExists(Path))
	{
		AddWarning(FString::Printf(TEXT("No test scene at %s; run ue-plugin/tests/run_tests.ps1 first"), *Path));
		return true;
	}
	Error.Reset();
	if (!TestTrue(TEXT("Test scene loads"), C2U::LoadSceneFile(Path, Scene, Error)))
	{
		AddError(Error);
		return false;
	}
	TestTrue(TEXT("Scene has players"), Scene.Players.size() > 0);
	TestTrue(TEXT("Scene has events"), Scene.Events.size() > 0);
	TestEqual(TEXT("Tick rate"), Scene.Meta.TickRate, 64.f);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UReplayActorTest, "C2U.Runtime.ReplayActor",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UReplayActorTest::RunTest(const FString& Parameters)
{
	const FString Path = TestScenePath();
	if (!FPaths::FileExists(Path))
	{
		AddWarning(FString::Printf(TEXT("No test scene at %s; run ue-plugin/tests/run_tests.ps1 first"), *Path));
		return true;
	}

	FScopedTestWorld TestWorld;
	AC2UReplayActor* Replay = TestWorld.World->SpawnActor<AC2UReplayActor>();
	if (!TestNotNull(TEXT("Replay actor spawns"), Replay))
	{
		return false;
	}

	FString Error;
	if (!TestTrue(TEXT("LoadScene succeeds"), Replay->LoadScene(Path, Error)))
	{
		AddError(Error);
		return false;
	}
	const C2U::FScene& Scene = *Replay->GetScene();
	const TArray<AC2UPlayerProxy*> Proxies = Replay->GetProxies();
	TestEqual(TEXT("One proxy per player"), Proxies.Num(), static_cast<int32>(Scene.Players.size()));

	// Check a few points in time, including a fractional tick between samples.
	const double Span = Scene.Meta.LastTick - Scene.Meta.FirstTick;
	for (const double Fraction : {0.0, 0.1, 0.37, 0.5, 0.9, 1.0})
	{
		const double Tick = Scene.Meta.FirstTick + Span * Fraction + 0.5;
		Replay->SetPlaybackTick(Tick);
		for (int32 I = 0; I < Proxies.Num(); ++I)
		{
			const C2U::FPlayerSample Expected = C2U::SamplePlayer(Scene.Players[I], Replay->GetPlaybackTick());
			const AC2UPlayerProxy* Proxy = Proxies[I];
			const FString What = FString::Printf(TEXT("%s @ tick %.1f"), *Proxy->PlayerName, Replay->GetPlaybackTick());

			TestTrue(What + TEXT(": location"), Proxy->GetActorLocation().Equals(
				FVector(Expected.Position.X, Expected.Position.Y, Expected.Position.Z), 0.01));
			TestTrue(What + TEXT(": yaw"), FMath::IsNearlyEqual(
				FRotator::NormalizeAxis(Proxy->GetActorRotation().Yaw), FRotator::NormalizeAxis(Expected.Yaw), 0.01));
			TestEqual(What + TEXT(": hidden when dead"), Proxy->IsHidden(), !Expected.bAlive);

			const float EyeZ = Proxy->PovCamera->GetRelativeLocation().Z;
			TestTrue(What + TEXT(": eye height"),
				EyeZ >= AC2UPlayerProxy::CrouchEyeCm - 0.01f && EyeZ <= AC2UPlayerProxy::StandEyeCm + 0.01f);
			// POV shot kick is layered over the recorded camera (up to 1.6 degrees).
			const double PitchOffset = FRotator::NormalizeAxis(Proxy->PovCamera->GetRelativeRotation().Pitch - Expected.Pitch);
			TestTrue(What + TEXT(": recorded pitch with visual shot kick"), PitchOffset >= -0.01 && PitchOffset <= 1.61);
		}
	}

	// Playing advances time at TickRate * PlaybackRate.
	Replay->SetPlaybackTick(Scene.Meta.FirstTick);
	Replay->PlaybackRate = 2.f;
	Replay->SetPlaying(true);
	Replay->Tick(0.5f);
	TestTrue(TEXT("Tick advances playback"), FMath::IsNearlyEqual(
		Replay->GetPlaybackTick(), Scene.Meta.FirstTick + 0.5 * Scene.Meta.TickRate * 2.0, 1e-6));

	// Reloading replaces the proxies instead of adding more. (`Scene` refers to the
	// old scene, which the reload frees, so take the count first.)
	const int32 PlayerCount = static_cast<int32>(Scene.Players.size());
	TestTrue(TEXT("Reload succeeds"), Replay->LoadScene(Path, Error));
	TestEqual(TEXT("Reload keeps one proxy per player"), Replay->GetProxies().Num(), PlayerCount);
	int32 Live = 0;
	for (AC2UPlayerProxy* Proxy : Proxies)
	{
		Live += IsValid(Proxy) ? 1 : 0;
	}
	TestEqual(TEXT("Old proxies are destroyed on reload"), Live, 0);
	return true;
}

// Loads the exported map with the demo and checks the two line up: players must be
// inside the map and, when on the ground, standing on its geometry. A wrong axis,
// scale or handedness in either conversion makes this fail.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UMapAlignmentTest, "C2U.Runtime.MapAlignment",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UMapAlignmentTest::RunTest(const FString& Parameters)
{
	const FString ScenePath = TestScenePath();
	const FString MapPath = TestMapPath();
	if (!FPaths::FileExists(ScenePath) || !FPaths::FileExists(MapPath))
	{
		AddWarning(FString::Printf(TEXT("Need %s and %s; run run_tests.ps1 and run_ue_tests.ps1"), *ScenePath, *MapPath));
		return true;
	}

	FScopedTestWorld TestWorld;
	AC2UReplayActor* Replay = TestWorld.World->SpawnActor<AC2UReplayActor>();
	FString Error;
	if (!TestTrue(TEXT("LoadScene succeeds"), Replay->LoadScene(ScenePath, Error)))
	{
		AddError(Error);
		return false;
	}
	Replay->MapFile.FilePath = MapPath;
	const double LoadStart = FPlatformTime::Seconds();
	AC2UMapActor* Map = Replay->LoadMapForScene(/*bBuildCollision=*/true, Error);
	if (!TestNotNull(TEXT("Map loads"), Map))
	{
		AddError(Error);
		return false;
	}
	AddInfo(FString::Printf(TEXT("Map: %d mesh components, loaded with collision in %.1fs"),
		Map->GetNumMeshComponents(), FPlatformTime::Seconds() - LoadStart));
	TestTrue(TEXT("Map has geometry"), Map->GetNumMeshComponents() > 100);

	const FBox Bounds = Map->GetMapBounds();
	AddInfo(FString::Printf(TEXT("Map bounds: %s"), *Bounds.ToString()));

	// Players walk on the game's collision hulls, not the render meshes, so they can float a
	// little above the visible floor (e.g. on the invisible ramps over stairs). Require:
	//  - most grounded samples to be on the visible floor (within 16 cm), and
	//  - nearly all to have a floor at most 64 cm below and never sunk more than 16 cm into it.
	// A wrong axis or scale fails both by a wide margin (it measured 11-16% when the map was turned).
	const C2U::FScene& Scene = *Replay->GetScene();
	int32 Samples = 0, Inside = 0, Grounded = 0, OnFloor = 0, Supported = 0;
	FCollisionQueryParams Query(TEXT("C2UFloorCheck"), /*bTraceComplex=*/true);
	for (const C2U::FPlayerTrack& Track : Scene.Players)
	{
		for (size_t I = 0; I < Track.Num(); I += 509)
		{
			if (!Track.Alive[I])
			{
				continue;
			}
			const FVector Feet(Track.Position[I].X, Track.Position[I].Y, Track.Position[I].Z);
			++Samples;
			Inside += Bounds.ExpandBy(1.0).IsInside(Feet) ? 1 : 0;
			if (Track.Airborne[I])
			{
				continue;
			}
			++Grounded;
			FHitResult Hit;
			if (TestWorld.World->LineTraceSingleByChannel(Hit, Feet + FVector(0, 0, 16), Feet - FVector(0, 0, 64), ECC_Visibility, Query))
			{
				const double FloorBelowFeet = Feet.Z - Hit.ImpactPoint.Z; // -16 .. 64
				++Supported;
				OnFloor += FMath::Abs(FloorBelowFeet) < 16.0 ? 1 : 0;
			}
		}
	}
	AddInfo(FString::Printf(TEXT("%d samples: %d inside map bounds; %d grounded: %d on the visible floor, %d supported"),
		Samples, Inside, Grounded, OnFloor, Supported));
	TestTrue(TEXT("Enough samples"), Samples >= 100 && Grounded >= 50);
	TestTrue(TEXT("Players are inside the map"), Inside >= Samples * 99 / 100);
	TestTrue(TEXT("Grounded players mostly stand on the visible floor"), OnFloor >= Grounded * 80 / 100);
	TestTrue(TEXT("Grounded players have a floor just below them"), Supported >= Grounded * 97 / 100);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UMapSwitchTest, "C2U.Runtime.MapSwitch",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UMapSwitchTest::RunTest(const FString& Parameters)
{
	const FString SecondMap = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_TEST_SECOND_MAP"));
	if (SecondMap.IsEmpty())
	{
		AddInfo(TEXT("Set C2U_TEST_SECOND_MAP to exercise repeated map switching."));
		return true;
	}
	const FString FirstMap = TestMapPath();
	if (!TestTrue(TEXT("Both maps are available"), FPaths::FileExists(FirstMap) && FPaths::FileExists(SecondMap)))
	{
		return false;
	}
	FScopedTestWorld TestWorld;
	TestWorld.World->GetWorldSettings()->NotifyBeginPlay();
	AC2UGameMode* Mode = TestWorld.World->SpawnActor<AC2UGameMode>();
	FString Error;
	if (!TestTrue(TEXT("Initial replay loads"), Mode && Mode->OpenReplay(TestScenePath(), FirstMap, true, Error)))
	{
		AddError(Error);
		return false;
	}
	for (const FString& Path : {SecondMap, FirstMap, SecondMap})
	{
		const TWeakObjectPtr<AC2UMapActor> Previous = Mode->GetMap();
		Mode->PendingMapPath = Path;
		Mode->PendingMap = FPaths::GetBaseFilename(Path);
		Mode->CompleteContentSwitch();
		if (Mode->GetImportStatus().StartsWith(TEXT("Not enough Windows commit headroom")))
		{
			TestTrue(TEXT("A low-memory refusal preserves the current map"), Previous.IsValid() && Mode->GetMap() == Previous.Get());
			AddInfo(TEXT("Switch deferred under low system commit headroom."));
			return true;
		}
		TestFalse(TEXT("Previous map is released"), Previous.IsValid());
		if (!TestTrue(TEXT("Replacement map contains geometry"), Mode->GetMap() && Mode->GetMap()->GetNumMeshComponents() > 100))
		{
			AddError(Mode->GetImportStatus());
			return false;
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UReplayScopeTest, "C2U.Runtime.ReplayScope",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UReplayScopeTest::RunTest(const FString& Parameters)
{
	C2U::FScene Scene;
	FString Error;
	if (!TestTrue(TEXT("Replay sample loads"), C2U::LoadSceneFile(TestScenePath(), Scene, Error)))
	{
		AddError(Error);
		return false;
	}
	if (Scene.Meta.MapName != "de_mirage" || Scene.Players.size() <= 7 || Scene.Meta.LastTick != 57985)
	{
		return true;
	}
	const TPair<int32, float> Frames[] = {{11110, 90.f}, {11111, 40.f}, {11130, 15.f}, {11110, 90.f}};
	for (const auto& Frame : Frames)
	{
		const auto Scope = C2U::SampleReplayScope(Scene, 6, Frame.Key, C2U::SamplePlayer(Scene.Players[6], Frame.Key));
		TestEqual(FString::Printf(TEXT("Recorded scope FOV at %d"), Frame.Key), Scope.FieldOfView, Frame.Value);
		TestEqual(TEXT("Sniper zoom uses the scope mask"), Scope.HasOverlay(), Frame.Value < 90.f);
	}
	const FString Images = C2U::LoadLocalHudImages();
	if (FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_TEST_HUD_ASSETS")) == TEXT("1"))
	{
		TestTrue(TEXT("Original scope mask is installed"), !Images.IsEmpty() && FPaths::FileExists(Images / TEXT("hud/scope/scope_circle_png.png")));
		TestTrue(TEXT("Original headshot SVG is installed"), !Images.IsEmpty() && FPaths::FileExists(Images / TEXT("hud/deathnotice/icon_headshot.svg")));
	}
	const auto Headshot = std::find_if(Scene.Events.begin(), Scene.Events.end(), [](const C2U::FEvent& Event)
	{
		const auto* Flag = Event.Find("headshot");
		return Event.Name == "player_death" && Flag && Flag->Kind == C2U::FValue::EKind::Bool && Flag->Bool;
	});
	if (TestTrue(TEXT("Replay contains a headshot"), Headshot != Scene.Events.end()))
	{
		const auto AtDeath = C2U::SampleReplayKillFeed(Scene, Headshot->Tick, INDEX_NONE);
		const auto Before = C2U::SampleReplayKillFeed(Scene, Headshot->Tick - 1, INDEX_NONE);
		const auto AfterRewind = C2U::SampleReplayKillFeed(Scene, Headshot->Tick, INDEX_NONE);
		TestTrue(TEXT("The headshot has a weapon icon"), !AtDeath.IsEmpty() && AtDeath[0].bHeadshot && !AtDeath[0].WeaponIcon.IsEmpty());
		TestTrue(TEXT("The feed reconstructs after rewinding"), (Before.IsEmpty() || !Before[0].bHeadshot) &&
			!AtDeath.IsEmpty() && AtDeath.Num() == AfterRewind.Num() && AtDeath[0].Victim == AfterRewind[0].Victim);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UReplayAudioTest, "C2U.Runtime.ReplayAudio",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UReplayAudioTest::RunTest(const FString& Parameters)
{
	FScopedTestWorld TestWorld;
	AC2UReplayActor* Replay = TestWorld.World->SpawnActor<AC2UReplayActor>();
	FString Error;
	if (!Replay->LoadScene(TestScenePath(), Error))
	{
		AddError(Error);
		return false;
	}
	const auto LastTick = Replay->GetScene()->Meta.LastTick;
	if (Replay->GetScene()->Meta.MapName != "de_mirage" || (LastTick != 57985 && LastTick != 179645))
	{
		return true;
	}
	const auto Players = Replay->GetProxies();
	if (!TestTrue(TEXT("Replay has test camera owners"), Players.IsValidIndex(9)))
	{
		return false;
	}
	const TArray<TPair<int32, int32>> AudioWindows = LastTick == 179645
		? TArray<TPair<int32, int32>>{{2, 4559}, {1, 3166}, {0, 95801}}
		: TArray<TPair<int32, int32>>{{9, 18336}, {2, 17459}};
	for (const auto& Entry : AudioWindows)
	{
		Replay->SetCaptureViewPlayer(Players[Entry.Key]);
		Replay->SetPlaybackTick(Entry.Value);
		Replay->SetPlaying(true);
		for (int32 Frame = 0; Frame < 40; ++Frame)
		{
			Replay->Tick(1.f / 32.f);
		}
		TestTrue(TEXT("Only forward playback crosses cue windows"), Replay->GetPlaybackTick() > Entry.Value + 50);
		Replay->SetPlaying(false);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UPlayerPresentationTest, "C2U.Runtime.PlayerPresentation",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UPlayerPresentationTest::RunTest(const FString& Parameters)
{
	FScopedTestWorld TestWorld;
	AC2UReplayActor* Replay = TestWorld.World->SpawnActor<AC2UReplayActor>();
	FString Error;
	if (!Replay->LoadScene(TestScenePath(), Error))
	{
		AddError(Error);
		return false;
	}
	const auto& Events = Replay->GetScene()->Events;
	const auto Death = std::find_if(Events.begin(), Events.end(), [](const C2U::FEvent& Event)
	{
		return Event.Name == "player_death";
	});
	if (!TestTrue(TEXT("Demo has a recorded death"), Death != Events.end()))
	{
		return false;
	}
	AC2UPlayerProxy* Proxy = Replay->GetProxies()[0];
	C2U::FPlayerSample Pose;
	Pose.bValid = true;
	Pose.bAlive = true;
	Pose.Velocity = {0, 300, 0};
	Pose.Buttons = 1ull << 10;
	Pose.Team = 3;
	Pose.Weapon = 1;
	Proxy->PoseReplay(Pose, 0.11, 2.0, -1.0, FVector(0, 1500, 0), -1.0, TEXT("AK-47"));
	const FTransform SideStep = Proxy->Body->GetComponentTransform();
	const TInlineComponentArray<USceneComponent*> Components(Proxy);
	const auto* RigSlot = Components.FindByPredicate([](const USceneComponent* Component)
	{
		return Component->GetFName() == TEXT("ViewRigFrame");
	});
	if (TestTrue(TEXT("The first-person weapon rig exists"), RigSlot != nullptr))
	{
		const USceneComponent* Rig = *RigSlot;
		const auto ApplyTravel = [Proxy](double Travel)
		{
			Proxy->ApplyViewAnimation(-1.0, -1.0, -1.0, -1.0, Travel, 2.0,
				FVector(300, 0, 0), FVector::ZeroVector, 0.0, false, false);
		};
		ApplyTravel(0.0);
		const FVector Rest = Rig->GetRelativeLocation();
		ApplyTravel(0.5);
		const FVector Mid = Rig->GetRelativeLocation();
		ApplyTravel(1.0);
		const FVector Moving = Rig->GetRelativeLocation();
		TestTrue(TEXT("The base rig is set farther back and right"), Rest.Equals(FVector(-4.5, 5.0, -4.5), 0.01));
		// CS:GO-style bob: the rig still retracts steadily, with only a slight sideways sway.
		TestTrue(TEXT("The movement blend retracts steadily with a slight bob"),
			Moving.X < Mid.X && Mid.X < Rest.X && FMath::Abs(Moving.Y - Rest.Y) <= 1.0 && FMath::Abs(Moving.Z - Rest.Z) <= 1.0);
	}
	const FVector AimMuzzle = Proxy->GetMuzzleTransform().GetLocation();
	Proxy->PoseReplay(Pose, 0.11 + 0.5, 2.35, -1.0, FVector(0, 1500, 0), -1.0, TEXT("AK-47"));
	const FTransform NextStep = Proxy->Body->GetComponentTransform();
	TestTrue(TEXT("Armed movement changes the chest orientation across a stride"),
		FMath::RadiansToDegrees(SideStep.GetRotation().AngularDistance(NextStep.GetRotation())) > 4.0);
	TestTrue(TEXT("The held weapon follows the upper body across a stride"),
		!AimMuzzle.Equals(Proxy->GetMuzzleTransform().GetLocation(), 1.0));
	Proxy->PoseReplay(Pose, 0.11, 2.0, 0.01, FVector(0, 1500, 0), -1.0, TEXT("AK-47"));
	TestTrue(TEXT("A shot displaces the weapon"), !AimMuzzle.Equals(Proxy->GetMuzzleTransform().GetLocation(), 0.5));
	Pose.Velocity.Y *= -1;
	Pose.Buttons = 1ull << 9;
	Proxy->PoseReplay(Pose, 0.11, 2.0, -1.0, FVector(0, -1500, 0), -1.0, TEXT("AK-47"));
	TestTrue(TEXT("Opposite strafe uses a different torso pose"), !SideStep.Equals(Proxy->Body->GetComponentTransform(), 0.05));
	Pose.Velocity.Y *= -1;
	Pose.Buttons = 1ull << 10;
	Proxy->PoseReplay(Pose, 0.11, 2.0, -1.0, FVector(0, 1500, 0), -1.0, TEXT("AK-47"));
	TestTrue(TEXT("Returning to the same timeline pose restores the exact torso"),
		SideStep.Equals(Proxy->Body->GetComponentTransform(), 0.001));
	Pose.DuckAmount = 1.0f;
	Proxy->PoseReplay(Pose, 0.11, 2.0, -1.0);
	TestTrue(TEXT("Crouch lowers the torso"), Proxy->Body->GetComponentLocation().Z < SideStep.GetLocation().Z - 20.0);

	const int32 DeathTick = Death->Tick;
	const auto* VictimId = Death->Find("user_steamid");
	const uint64 SteamId = !VictimId ? 0 : VictimId->Kind == C2U::FValue::EKind::Int ? VictimId->Int
		: VictimId->Kind == C2U::FValue::EKind::Str ? FCStringAnsi::Strtoui64(VictimId->Str.c_str(), nullptr, 10) : 0;
	const auto Players = Replay->GetProxies();
	const int32 Victim = Players.IndexOfByPredicate([SteamId](const auto* P) { return P && SteamId && uint64(P->SteamId) == SteamId; });
	if (TestTrue(TEXT("Recorded casualty maps to a player"), Victim != INDEX_NONE))
	{
		Replay->SetPlaybackTick(DeathTick + 4);
		TestFalse(TEXT("Spectator skips the recorded casualty"), Replay->CanSpectate(Victim));
		APlayerController* Controller = TestWorld.World->SpawnActor<APlayerController>();
		if (TestNotNull(TEXT("A local spectator controller exists"), Controller))
		{
			if (TestWorld.World->GetFirstPlayerController() != Controller)
			{
				TestWorld.World->AddController(Controller);
			}
			if (!Controller->PlayerCameraManager)
			{
				Controller->PlayerCameraManager = TestWorld.World->SpawnActor<APlayerCameraManager>();
				Controller->PlayerCameraManager->InitializeFor(Controller);
			}
			Replay->SetPlaybackTick(DeathTick - 1);
			TestTrue(TEXT("Can select the victim before death"), Replay->ViewPlayer(Victim) && Controller->GetViewTarget() == Players[Victim]);
			TestEqual(TEXT("The player's POV resolves to the player index"), Replay->GetSpectatorPlayerIndex(Controller->GetViewTarget()), Victim);
			TestEqual(TEXT("A free camera has no player index"), Replay->GetSpectatorPlayerIndex(Controller), INDEX_NONE);
			const double Rate = Replay->GetScene()->Meta.TickRate;
			Replay->SetPlaybackTick(DeathTick + Rate * 0.89);
			TestTrue(TEXT("At 0.89 seconds the camera still watches the corpse"), Cast<ACameraActor>(Controller->GetViewTarget()) != nullptr);
			TestEqual(TEXT("The death close-up resolves to the casualty's index"), Replay->GetSpectatorPlayerIndex(Controller->GetViewTarget()), Victim);
			Replay->SetPlaybackTick(DeathTick + Rate * 0.91);
			const int32 AfterDeathCamera = Replay->GetSpectatorPlayerIndex(Controller->GetViewTarget());
			TestTrue(TEXT("After 0.9 seconds the camera switches to a living player"), Replay->CanSpectate(AfterDeathCamera));

			for (int32 Direction : {-1, 1})
			{
				Replay->SetPlaybackTick(DeathTick - 1);
				Replay->ViewPlayer(Victim);
				Replay->SetPlaybackTick(DeathTick + Rate * 0.2);
				TestTrue(TEXT("The manual cycle starts from the active death close-up"), Cast<ACameraActor>(Controller->GetViewTarget()) != nullptr);
				const int32 AfterSkip = Replay->FindSpectatorTarget(Victim, Direction, true);
				TestTrue(TEXT("Either direction immediately skips the death close-up"), Replay->CycleSpectator(Direction));
				TestTrue(TEXT("Death skip cycles from the casualty's slot with team preference"),
					Replay->CanSpectate(AfterSkip) && Replay->GetSpectatorPlayerIndex(Controller->GetViewTarget()) == AfterSkip);
				Replay->SetPlaybackTick(DeathTick + Rate * 0.21);
				TestEqual(TEXT("Advancing inside the close-up window does not reopen it"), Replay->GetSpectatorPlayerIndex(Controller->GetViewTarget()), AfterSkip);
			}
		}
		for (int32 Direction : {-1, 1})
		{
			const int32 Next = Replay->FindSpectatorTarget(Victim, Direction, false);
			TestTrue(TEXT("Spectator cycling selects a living player"), Next != Victim && Replay->CanSpectate(Next));
		}
	}
	const auto CountBodies = [&]()
	{
		int32 Count = 0;
		for (TActorIterator<AC2URagdoll> It(TestWorld.World); It; ++It)
		{
			Count += IsValid(*It) && !It->IsActorBeingDestroyed() ? 1 : 0;
		}
		return Count;
	};
	Replay->SetPlaybackTick(DeathTick - 2.0);
	const int32 Before = CountBodies();
	Replay->SetPlaying(true);
	const double KillStart = FPlatformTime::Seconds();
	Replay->Tick(3.0f / Replay->GetScene()->Meta.TickRate);
	AddInfo(FString::Printf(TEXT("Recorded first death update: %.2f ms"), (FPlatformTime::Seconds() - KillStart) * 1000.0));
	TestTrue(TEXT("Crossing the death event spawns a corpse"), CountBodies() > Before);
	Replay->SetPlaying(false);
	const int32 After = CountBodies();
	for (TActorIterator<AC2URagdoll> It(TestWorld.World); It; ++It)
	{
		TInlineComponentArray<UPrimitiveComponent*> Bodies(*It);
		const int32 PhysicsParts = Bodies.FilterByPredicate([](const UPrimitiveComponent* Body)
		{
			return (Body->IsA<UBoxComponent>() || Body->IsA<UCapsuleComponent>())
				&& Body->GetCollisionObjectType() == ECC_PhysicsBody;
		}).Num();
		TestEqual(TEXT("A corpse contains all 15 articulated collision bodies"), PhysicsParts, 15);
	}
	Replay->SetPlaybackTick(DeathTick + 1.0);
	TestEqual(TEXT("Seeking rebuilds instead of duplicating the corpse"), CountBodies(), After);
	Replay->SetPlaybackTick(DeathTick - 2.0);
	TestEqual(TEXT("Seeking before death clears the corpse"), CountBodies(), Before);
	Replay->SetScrubbing(true);
	Replay->SetPlaybackTick(DeathTick + 1.0);
	Replay->SetPlaybackTick(DeathTick - 2.0);
	Replay->SetPlaybackTick(DeathTick + 1.0);
	Replay->SetPlaying(true);
	Replay->Tick(0.25f);
	TestEqual(TEXT("Dragging pauses playback at the selected tick"), Replay->GetPlaybackTick(), DeathTick + 1.0);
	TestEqual(TEXT("Dragging across a death does not repeatedly spawn corpses"), CountBodies(), 0);
	Replay->SetScrubbing(false);
	TestEqual(TEXT("Releasing the playhead restores the selected tick's corpses"), CountBodies(), After);
	const auto MeasureSeeks = [&](bool bPreview)
	{
		Replay->SetScrubbing(bPreview);
		double MaxMilliseconds = 0.0;
		for (int32 I = 1; I <= 24; ++I)
		{
			const auto& Meta = Replay->GetScene()->Meta;
			const double Tick = FMath::Lerp(double(Meta.FirstTick), double(Meta.LastTick), double(I) / 25.0);
			const double Start = FPlatformTime::Seconds();
			Replay->SetPlaybackTick(Tick);
			MaxMilliseconds = FMath::Max(MaxMilliseconds, (FPlatformTime::Seconds() - Start) * 1000.0);
		}
		Replay->SetScrubbing(false);
		return MaxMilliseconds;
	};
	const double FullSeekMax = MeasureSeeks(false);
	const double PreviewSeekMax = MeasureSeeks(true);
	AddInfo(FString::Printf(TEXT("24 replay seeks, slowest update: full %.2f ms, drag preview %.2f ms"), FullSeekMax, PreviewSeekMax));
	TestTrue(TEXT("The replay owns a combat effects timeline"), bool(TActorIterator<AC2UCombatEffects>(TestWorld.World)));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2URecordedThrowTest, "C2U.Runtime.RecordedThrow",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2URecordedThrowTest::RunTest(const FString& Parameters)
{
	FScopedTestWorld TestWorld;
	AC2UReplayActor* Replay = TestWorld.World->SpawnActor<AC2UReplayActor>();
	FString Error;
	if (!Replay->LoadScene(TestScenePath(), Error)) { AddError(Error); return false; }
	const auto& Scene = *Replay->GetScene();
	if (Scene.Meta.LastTick != 179645) { return true; }
	constexpr int32 Release = 3936;
	const auto Event = std::find_if(Scene.Events.begin(), Scene.Events.end(), [](const C2U::FEvent& Entry)
	{
		return Entry.Tick == Release && Entry.Name == "weapon_fire" && Entry.Find("weapon") && Entry.Find("weapon")->Str == "weapon_flashbang";
	});
	if (!TestTrue(TEXT("Mirage fixture contains the recorded flashbang throw"), Event != Scene.Events.end())) { return false; }
	const auto* Id = Event->Find("user_steamid");
	const uint64 SteamId = Id && Id->Kind == C2U::FValue::EKind::Str ? FCStringAnsi::Strtoui64(Id->Str.c_str(), nullptr, 10) : Id ? Id->Int : 0;
	const auto Proxies = Replay->GetProxies();
	const auto* Player = Proxies.FindByPredicate([SteamId](const AC2UPlayerProxy* Proxy) { return uint64(Proxy->SteamId) == SteamId; });
	if (!TestTrue(TEXT("The thrower maps to a replay player"), Player != nullptr)) { return false; }
	Replay->SetCaptureViewPlayer(*Player);
	Replay->SetPlaybackTick(Release + 3);
	bool bHasOriginalThrow = false;
	for (UC2UWeaponModel* Model : TInlineComponentArray<UC2UWeaponModel*>(*Player))
	{
		bHasOriginalThrow |= Model->GetFirstPersonDuration(EC2UFirstPersonAction::Fire) > 0.5;
	}
	TestTrue(TEXT("The first-person flashbang has its original throw clip"), bHasOriginalThrow);
	const auto Hand = [Replay, Player](double Tick) -> TOptional<FTransform>
	{
		Replay->SetPlaybackTick(Tick);
		for (const UPoseableMeshComponent* Mesh : TInlineComponentArray<UPoseableMeshComponent*>(*Player))
		{
			if (!Mesh->bOnlyOwnerSee && Mesh->IsVisible() && Mesh->GetBoneIndex(TEXT("hand_R")) != INDEX_NONE)
			{
				return Mesh->GetBoneTransform(TEXT("hand_R"), RTS_Component);
			}
		}
		return {};
	};
	const auto Before = Hand(Release - 18);
	const auto After = Hand(Release + 15);
	const auto Repeated = Hand(Release - 18);
	TestTrue(TEXT("The original worldmodel hand changes between preparation and follow-through"),
		Before && After && !Before->Equals(*After, 0.05));
	TestTrue(TEXT("Seeking back restores the same throwing pose"), Before && Repeated && Before->Equals(*Repeated, 0.01));
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UImportedCtModelTest, "C2U.Runtime.ImportedCtModel",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UImportedCtModelTest::RunTest(const FString& Parameters)
{
	FScopedTestWorld TestWorld;
	AC2UReplayActor* Replay = TestWorld.World->SpawnActor<AC2UReplayActor>();
	FString Error;
	if (!Replay->LoadScene(TestScenePath(), Error)) { AddError(Error); return false; }
	const auto& Scene = *Replay->GetScene();
	Replay->SetPlaybackTick(Scene.Meta.FirstTick + 30.0 * Scene.Meta.TickRate);
	const auto Players = Replay->GetProxies();
	int32 Active = 0, Original = 0;
	for (int32 I = 0; I < Players.Num(); ++I)
	{
		const auto Sample = C2U::SamplePlayer(Scene.Players[I], Replay->GetPlaybackTick());
		if (!Sample.bAlive || Sample.Team != 3) { continue; }
		++Active;
		const TInlineComponentArray<UPoseableMeshComponent*> Meshes(Players[I]);
		Original += Meshes.ContainsByPredicate([](const UPoseableMeshComponent* Mesh)
		{
			return !Mesh->bOnlyOwnerSee && Mesh->IsVisible() && Mesh->GetBoneIndex(TEXT("head_0")) != INDEX_NONE;
		});
	}
	AddInfo(FString::Printf(TEXT("%d of %d living CTs use imported character models"), Original, Active));
	return TestTrue(TEXT("Active CTs have real models even with an older demo manifest"), Active > 0 && Original == Active);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UNearWallViewModelTest, "C2U.Runtime.NearWallViewModel",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UNearWallViewModelTest::RunTest(const FString& Parameters)
{
	FScopedTestWorld TestWorld;
	AC2UPlayerProxy* Player = TestWorld.World->SpawnActor<AC2UPlayerProxy>();
	C2U::FPlayerSample Sample;
	Sample.bValid = Sample.bAlive = true;
	Sample.Weapon = 1;
	const auto Pose = [&] { Player->PoseReplay(Sample, 0.0, 0.0, -1.0, FVector::ZeroVector, -1.0, TEXT("AK-47"));
		Player->ApplyViewAnimation(-1.0, -1.0, -1.0, -1.0, 0.0, 0.0, FVector::ZeroVector, FVector::ZeroVector, 0.0, false, false); };
	Pose();
	const TInlineComponentArray<USceneComponent*> Components(Player);
	const auto* RigSlot = Components.FindByPredicate([](const USceneComponent* Component) { return Component->GetFName() == TEXT("ViewRigFrame"); });
	if (!TestTrue(TEXT("The player has a first-person rig"), RigSlot != nullptr)) { return false; }
	const FVector Eye = Player->PovCamera->GetComponentLocation();
	const FRotator EyeRotation = Player->PovCamera->GetComponentRotation();
	const auto Before = (*RigSlot)->GetRelativeTransform();
	AActor* Wall = TestWorld.World->SpawnActor<AActor>();
	UBoxComponent* Box = NewObject<UBoxComponent>(Wall);
	Wall->SetRootComponent(Box);
	Box->InitBoxExtent(FVector(3, 200, 200));
	Box->SetCollisionEnabled(ECollisionEnabled::QueryOnly);
	Box->SetCollisionObjectType(ECC_WorldStatic);
	Box->SetCollisionResponseToAllChannels(ECR_Block);
	Box->SetWorldLocation(Eye + FVector(32, 0, 0));
	Box->RegisterComponent();
	Pose();
	bool bFallbackWeaponVisible = false;
	for (const UStaticMeshComponent* Mesh : TInlineComponentArray<UStaticMeshComponent*>(Player))
	{
		bFallbackWeaponVisible |= Mesh->bOnlyOwnerSee && Mesh->GetVisibleFlag() && !Mesh->bHiddenInGame
			&& Mesh->GetAttachParent() && Mesh->GetAttachParent()->GetFName() == TEXT("ViewPropFrame");
	}
	TestTrue(TEXT("A nearby wall retracts or hides the first-person weapon at the near plane"),
		(*RigSlot)->GetRelativeScale3D().X < Before.GetScale3D().X || !bFallbackWeaponVisible);
	TestTrue(TEXT("Wall clearance keeps recorded camera pose"), Player->PovCamera->GetComponentLocation().Equals(Eye)
		&& Player->PovCamera->GetComponentRotation().Equals(EyeRotation));
	Box->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	Pose();
	TestTrue(TEXT("The rig returns to its original placement in clear space"), (*RigSlot)->GetRelativeTransform().Equals(Before));
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2URecordedPlantTest, "C2U.Runtime.RecordedPlant",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2URecordedPlantTest::RunTest(const FString& Parameters)
{
	FScopedTestWorld TestWorld;
	AC2UReplayActor* Replay = TestWorld.World->SpawnActor<AC2UReplayActor>();
	FString Error;
	if (!Replay->LoadScene(TestScenePath(), Error)) { AddError(Error); return false; }
	const auto& Scene = *Replay->GetScene();
	if (Scene.Meta.LastTick != 179645) { return true; }
	const auto Event = std::find_if(Scene.Events.begin(), Scene.Events.end(), [](const C2U::FEvent& Entry) { return Entry.Name == "bomb_planted"; });
	if (!TestTrue(TEXT("The recording has a planted C4 event"), Event != Scene.Events.end())) { return false; }
	const auto* Id = Event->Find("user_steamid");
	const uint64 SteamId = Id && Id->Kind == C2U::FValue::EKind::Str ? FCStringAnsi::Strtoui64(Id->Str.c_str(), nullptr, 10) : Id ? Id->Int : 0;
	const auto Proxies = Replay->GetProxies();
	const auto* Planter = Proxies.FindByPredicate([SteamId](const AC2UPlayerProxy* Player) { return uint64(Player->SteamId) == SteamId; });
	if (!TestTrue(TEXT("The planter resolves to a player"), Planter != nullptr)) { return false; }
	Replay->SetCaptureViewPlayer(*Planter);
	const double Rate = Scene.Meta.TickRate;
	Replay->SetPlaybackTick(Event->Tick - 1.5 * Rate);
	bool bHasPlantClip = false;
	for (UC2UWeaponModel* Model : TInlineComponentArray<UC2UWeaponModel*>(*Planter))
	{
		bHasPlantClip |= Model->GetFirstPersonDuration(EC2UFirstPersonAction::Fire) > 3.0;
	}
	TestTrue(TEXT("The C4 has its original plant clip during the recorded plant"), bHasPlantClip);
	Replay->SetPlaybackTick(Event->Tick + 2.0 * Rate);
	const auto PlantedModelVisible = [&]
	{
		for (AC2UCombatEffects* Effects : TActorRange<AC2UCombatEffects>(TestWorld.World))
		{
			for (UC2UWeaponModel* Model : TInlineComponentArray<UC2UWeaponModel*>(Effects))
			{
				if (Model->HasModel() && Model->IsVisible() && !Model->bHiddenInGame) { return true; }
			}
		}
		return false;
	};
	TestTrue(TEXT("A planted C4 model appears at playback time"), PlantedModelVisible());
	Replay->SetPlaybackTick(Event->Tick - 1.0);
	TestFalse(TEXT("Seeking before the plant hides the ground C4"), PlantedModelVisible());
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UReplayXRayTest, "C2U.Runtime.ReplayXRay",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UReplayXRayTest::RunTest(const FString& Parameters)
{
	FScopedTestWorld TestWorld;
	AC2UPlayerProxy* Proxy = TestWorld.World->SpawnActor<AC2UPlayerProxy>();
	Proxy->SetReplayXRayEnabled(true);
	for (uint8 Team : {uint8(2), uint8(3)})
	{
		C2U::FPlayerSample Sample;
		Sample.bValid = Sample.bAlive = true;
		Sample.Team = Team;
		Proxy->ApplySample(Sample);
		int32 Tagged = 0;
		for (const UStaticMeshComponent* Mesh : TInlineComponentArray<UStaticMeshComponent*>(Proxy))
		{
			if (Mesh->bRenderCustomDepth && Mesh->CustomDepthStencilValue == Team && !Mesh->bOnlyOwnerSee) { ++Tagged; }
		}
		TestTrue(TEXT("Third-person replay meshes use the current team's stencil"), Tagged > 0);
	}
	Proxy->SetReplayXRayEnabled(false);
	for (const UStaticMeshComponent* Mesh : TInlineComponentArray<UStaticMeshComponent*>(Proxy))
	{
		if (Mesh->bRenderCustomDepth) { AddError(TEXT("Outline stencil remains enabled after turning x-ray off")); break; }
	}
	return !HasAnyErrors();
}

#endif // WITH_DEV_AUTOMATION_TESTS
