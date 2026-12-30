#include "C2UReplayActor.h"
#include "Engine/Engine.h"
#include "HAL/PlatformMemory.h"
#include "Misc/ScopeExit.h"

#include "Algo/BinarySearch.h"
#include "C2UCombatEffects.h"
#include "C2UReplaySmoke.h"
#include "C2UHudAssets.h"
#include "C2UGameMode.h"
#include "C2UAgentModel.h"
#include "C2ULocomotion.h"
#include "C2UWeaponModel.h"
#include "Dom/JsonObject.h"
#include "Misc/FileHelper.h"
#include "HAL/PlatformMisc.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "C2UMapActor.h"
#include "Camera/CameraComponent.h"
#include "Camera/CameraActor.h"
#include "GameFramework/Pawn.h"
#include "C2URagdoll.h"
#include "C2UPlayerProxy.h"
#include "C2UPlayerController.h"
#include "C2USceneFile.h"
#include "C2USkyActor.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/PlayerController.h"
#include "Misc/Paths.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"

#include <algorithm>

DEFINE_LOG_CATEGORY_STATIC(LogC2UReplay, Log, All);

namespace
{
constexpr double CorpseLifetime = 12.0;
constexpr double CombatHistory = 24.0;

FVector ToVector(const C2U::FVec3f& Vector)
{
	return FVector(Vector.X, Vector.Y, Vector.Z);
}

FString EventString(const C2U::FEvent& Event, const char* Key)
{
	const C2U::FValue* Value = Event.Find(Key);
	return Value && Value->Kind == C2U::FValue::EKind::Str ? C2U::ToFString(Value->Str) : FString();
}

uint64 EventPlayer(const C2U::FEvent& Event, const char* Key)
{
	const C2U::FValue* Value = Event.Find(Key);
	if (!Value)
	{
		return 0;
	}
	if (Value->Kind == C2U::FValue::EKind::Int && Value->Int > 0)
	{
		return Value->Int;
	}
	return Value->Kind == C2U::FValue::EKind::Str ? FCStringAnsi::Strtoui64(Value->Str.c_str(), nullptr, 10) : 0;
}

bool IsThrowable(const FString& Key)
{
	return Key == TEXT("hegrenade") || Key == TEXT("smokegrenade") || Key == TEXT("flashbang")
		|| Key == TEXT("incgrenade") || Key == TEXT("molotov") || Key == TEXT("decoy");
}

bool IsFirearm(FString Weapon)
{
	Weapon.RemoveFromStart(TEXT("weapon_"));
	return !Weapon.IsEmpty() && !Weapon.Contains(TEXT("knife")) && !Weapon.Contains(TEXT("grenade"))
		&& Weapon != TEXT("flashbang") && Weapon != TEXT("molotov") && Weapon != TEXT("decoy")
		&& Weapon != TEXT("incgrenade") && Weapon != TEXT("c4") && Weapon != TEXT("taser");
}

}

FTransform AC2UReplayActor::CaptureAudioListener() const
{
	if (const APlayerController* PC = GetWorld()->GetFirstPlayerController())
	{
		if (const auto* Player = Cast<AC2UPlayerProxy>(PC->GetViewTarget()))
		{
			return Player->PovCamera->GetComponentTransform();
		}
		FVector Eye;
		FRotator View;
		PC->GetPlayerViewPoint(Eye, View);
		return FTransform(View, Eye);
	}
	return CaptureViewPlayer.IsValid() ? CaptureViewPlayer->PovCamera->GetComponentTransform() : FTransform::Identity;
}

bool AC2UReplayActor::BeginCaptureAudio(const FString& Path, double Duration, FString& Error, TOptional<FC2UClipSpeedRamp> SpeedRamp, double OutputDuration)
{
	if (!IsValid(CombatEffects))
	{
		Error = TEXT("Replay audio effects are unavailable");
		return false;
	}
	const double Start = ReplaySeconds(CurrentTick);
	bCaptureAudioFirstFrame = CombatEffects->BeginOfflineAudioMix(Path, Start, Start + Duration, Error, SpeedRamp, OutputDuration);
	if (bCaptureAudioFirstFrame)
	{
		NextShot = Algo::LowerBoundBy(Shots, CurrentTick, &FShot::Tick);
		CombatEffects->AdvanceOfflineAudioMix(Start, CaptureAudioListener());
	}
	return bCaptureAudioFirstFrame;
}

bool AC2UReplayActor::FinishCaptureAudio(FString& Error)
{
	return IsValid(CombatEffects) && CombatEffects->FinishOfflineAudioMix(Error);
}

void AC2UReplayActor::SampleCombatView()
{
	UpdateReplayAudioView();
	if (!IsValid(CombatEffects))
	{
		return;
	}
	const APlayerController* PC = GetWorld()->GetFirstPlayerController();
	const AC2UPlayerProxy* Player = PC ? Cast<AC2UPlayerProxy>(PC->GetViewTarget()) : CaptureViewPlayer.Get();
	const TActorIterator<AC2USkyActor> Sky(GetWorld());
	CombatEffects->EvaluateAt(ReplaySeconds(CurrentTick), Player, Player ? Player->GetVisualMuzzle(true) : TOptional<FTransform>(),
		Sky && Sky->IsStormEnabled(), Player ? Player->GetVisualMuzzle(true, true) : TOptional<FTransform>());
}

AC2UReplayActor::AC2UReplayActor()
{
	PrimaryActorTick.bCanEverTick = true;
	RootComponent = CreateDefaultSubobject<USceneComponent>(TEXT("Root"));
}

void AC2UReplayActor::BeginPlay()
{
	Super::BeginPlay();
	if (!bAutoPlay || SceneFile.FilePath.IsEmpty())
	{
		return;
	}
	FString Path = SceneFile.FilePath;
	if (FPaths::IsRelative(Path))
	{
		Path = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir(), Path);
	}
	FString Error;
	if (!LoadScene(Path, Error))
	{
		UE_LOG(LogC2UReplay, Error, TEXT("%s"), *Error);
		return;
	}
	if (bLoadMap && !LoadMapForScene(true, Error))
	{
		// Playback still works without the map; say how to get it.
		UE_LOG(LogC2UReplay, Warning, TEXT("%s"), *Error);
	}
	if (bSpawnSky && !TActorIterator<AC2USkyActor>(GetWorld()))
	{
		FActorSpawnParameters Params;
		Params.Owner = this;
		GetWorld()->SpawnActor<AC2USkyActor>(Params);
	}
	SetPlaying(true);
	ApplyViewTarget();
}

void AC2UReplayActor::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	DestroyProxies();
	if (IsValid(Map))
	{
		Map->Destroy();
	}
	Map = nullptr;
	Scene.Reset();
	Super::EndPlay(EndPlayReason);
}

bool AC2UReplayActor::LoadScene(const FString& Path, FString& OutError)
{
	return LoadSceneDeferred(Path, OutError, 0.0, INDEX_NONE);
}

bool AC2UReplayActor::LoadSceneDeferred(const FString& Path, FString& OutError, double StartSeconds, int32 CaptureSlot)
{
	TSharedPtr<C2U::FScene> NewScene = MakeShared<C2U::FScene>();
	if (!C2U::LoadSceneFile(Path, *NewScene, OutError))
	{
		return false;
	}

	DestroyProxies();
	bScrubbing = false;
	C2U::ResetReplaySmoke(*this);
	Scene = NewScene;

	UWorld* World = GetWorld();
	if (!World)
	{
		OutError = TEXT("回放对象不在场景中");
		Scene.Reset();
		return false;
	}
	FActorSpawnParameters Params;
	Params.Owner = this;
	Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
	for (const C2U::FPlayerTrack& Track : Scene->Players)
	{
		AC2UPlayerProxy* Proxy = World->SpawnActor<AC2UPlayerProxy>(Params);
		if (!Proxy)
		{
			OutError = TEXT("无法创建玩家对象");
			DestroyProxies();
			Scene.Reset();
			return false;
		}
		Proxy->PlayerName = C2U::ToFString(Track.Name);
		Proxy->SteamId = static_cast<int64>(Track.SteamId);
#if WITH_EDITOR
		Proxy->SetActorLabel(FString::Printf(TEXT("C2U_%s"), *Proxy->PlayerName));
#endif
		Proxies.Add(Proxy);
	}

	UE_LOG(LogC2UReplay, Log, TEXT("Loaded %s: %s, %d players, %d events, ticks %d..%d"), *Path,
		*C2U::ToFString(Scene->Meta.MapName), static_cast<int32>(Scene->Players.size()), static_cast<int32>(Scene->Events.size()),
		Scene->Meta.FirstTick, Scene->Meta.LastTick);

	IndexPresentation();
	if (CaptureSlot == INDEX_NONE)
	{
		IndexReplayAudio();
	}
	if (IsValid(Map))
	{
		Map->InitializeBreakableTimeline(*Scene);
	}
	AgentsById.Reset();
	AgentsByPath.Reset();
	AgentsByGlove.Reset();
	LoadAgentManifest(Path + TEXT(".agents.json"), C2U::ToFString(Scene->Meta.MapName).ToLower());
	if (CaptureSlot != INDEX_NONE)
	{
		if (!Proxies.IsValidIndex(CaptureSlot))
		{
			OutError = TEXT("录制所选的玩家编号超出范围");
			DestroyProxies();
			Scene.Reset();
			return false;
		}
		CaptureViewPlayer = Proxies[CaptureSlot];
		CurrentTick = FMath::Clamp(Scene->Meta.FirstTick + StartSeconds * Scene->Meta.TickRate,
			double(Scene->Meta.FirstTick), double(Scene->Meta.LastTick));
	}
	else
	{
		SetPlaybackTick(Scene->Meta.FirstTick);
	}
	return true;
}

AC2UMapActor* AC2UReplayActor::LoadMapForScene(bool bBuildCollision, FString& OutError, bool bUseSwitchMemoryBudget)
{
	if (!Scene)
	{
		OutError = TEXT("还没有加载录像");
		return nullptr;
	}
	FString Path = MapFile.FilePath;
	if (Path.IsEmpty())
	{
		Path = AC2UMapActor::DefaultMapPath(C2U::ToFString(Scene->Meta.MapName));
	}
	else if (FPaths::IsRelative(Path))
	{
		Path = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir(), Path);
	}

	if (IsValid(Map))
	{
		Map->Destroy();
	}
	FActorSpawnParameters Params;
	Params.Owner = this;
	Map = GetWorld()->SpawnActor<AC2UMapActor>(Params);
	if (!Map)
	{
		OutError = TEXT("无法创建地图对象");
		return nullptr;
	}
	Map->bBuildCollision = bBuildCollision;
	Map->bUseSwitchMemoryBudget = bUseSwitchMemoryBudget;
	if (!Map->LoadMap(Path, OutError))
	{
		Map->Destroy();
		Map = nullptr;
		return nullptr;
	}
	Map->InitializeBreakableTimeline(*Scene);
	if (IsValid(CombatEffects)) { CombatEffects->LoadPlantedBombs(*Scene); }
	SetPlaybackTick(CurrentTick); // Rebuild the visible event window against map collision.
	return Map;
}

void AC2UReplayActor::SetCaptureViewPlayer(AC2UPlayerProxy* Player)
{
	CaptureViewPlayer = Player && Player->GetOwner() == this ? Player : nullptr;
	SampleCombatView();
}

void AC2UReplayActor::SetPlaybackTick(double Tick)
{
	if (!bScrubbing)
	{
		AdvancePresentation(Tick, true);
		return;
	}
	if (!Scene || !FMath::IsFinite(Tick)) { return; }
	TRACE_CPUPROFILER_EVENT_SCOPE(C2U_ScrubPreview);
	CurrentTick = FMath::Clamp(Tick, double(Scene->Meta.FirstTick), double(Scene->Meta.LastTick));
	for (int32 Index = 0; Index < Proxies.Num(); ++Index)
	{
		PosePlayer(Index, CurrentTick, false, false);
	}
}

void AC2UReplayActor::StewardMemory()
{
	const double Now = FPlatformTime::Seconds();
	if (Now < NextMemoryCheck)
	{
		return;
	}
	constexpr uint64 GB = 1024ull * 1024 * 1024;
	const FPlatformMemoryStats Stats = FPlatformMemory::GetStats();
	if (CommitAfterCleanup == 0)
	{
		CommitAfterCleanup = Stats.UsedVirtual;
	}
	// Weapon skins and agents are imported at runtime with uncompressed textures. Once the
	// process has grown 1.5 GB (or the system runs short), purge what is no longer shown.
	if (CleanupPasses == 0 && (Stats.UsedVirtual > CommitAfterCleanup + GB * 3 / 2 || Stats.AvailableVirtual < 6 * GB))
	{
		CleanupPasses = 2;
	}
	if (CleanupPasses > 0)
	{
		// Textures are only destroyed after the render thread released them, so the second
		// pass is the one that actually frees most of the memory.
		GEngine->ForceGarbageCollection(true);
		if (--CleanupPasses == 0)
		{
			FMemory::Trim();
			CommitAfterCleanup = FPlatformMemory::GetStats().UsedVirtual;
		}
		NextMemoryCheck = Now + 0.5;
		return;
	}
	NextMemoryCheck = Now + 2.0;
}

void AC2UReplayActor::SetScrubbing(bool bInScrubbing)
{
	if (bScrubbing == bInScrubbing)
	{
		return;
	}
	bScrubbing = bInScrubbing;
	if (!Scene) { return; }
	if (bScrubbing)
	{
		SetPlaying(false);
		ClearPresentation();
	}
	else
	{
		// Restore full presentation once, at the released playhead.
		AdvancePresentation(CurrentTick, true);
	}
}

void AC2UReplayActor::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	if (bScrubbing) { return; }
	StewardMemory();
	if (!Scene)
	{
		return;
	}
	if (!bPlaying)
	{
		const AC2UPlayerProxy* Ready = PendingPovRefresh.Get();
		PendingPovRefresh.Reset();
		if (Ready)
		{
			const APlayerController* PC = GetWorld()->GetFirstPlayerController();
			const int32 Index = PC && PC->GetViewTarget() == Ready ? GetSpectatorPlayerIndex(Ready) : INDEX_NONE;
			if (CanSpectate(Index)) { PosePlayer(Index, CurrentTick); }
		}
		// View target and weather can change while the replay clock is stopped.
		if (IsValid(CombatEffects))
		{
			SampleCombatView();
		}
		return;
	}
	PendingPovRefresh.Reset();
	if (AC2UGameMode::IsRecordingProcess()) { return; } // GameMode advances one exact sample per captured frame.
	const double TargetTick = CurrentTick + static_cast<double>(DeltaSeconds) * Scene->Meta.TickRate * PlaybackRate;
	AdvancePresentation(TargetTick, TargetTick < CurrentTick);
	if (CurrentTick >= Scene->Meta.LastTick)
	{
		SetPlaying(false);
	}
}

TArray<AC2UPlayerProxy*> AC2UReplayActor::GetProxies() const
{
	TArray<AC2UPlayerProxy*> Out;
	Out.Reserve(Proxies.Num());
	for (const TObjectPtr<AC2UPlayerProxy>& Proxy : Proxies)
	{
		Out.Add(Proxy);
	}
	return Out;
}

void AC2UReplayActor::ApplyViewTarget()
{
	if (!ViewPlayer(ViewPlayerIndex))
	{
		ViewPlayer(FindSpectatorTarget(ViewPlayerIndex, 1, false));
	}
}

int32 AC2UReplayActor::GetSpectatorPlayerIndex(const AActor* ViewTarget) const
{
	if (!ViewTarget)
	{
		return INDEX_NONE;
	}
	if (ViewTarget == DeathCamera.Get())
	{
		return DeathCameraVictim;
	}
	return Proxies.IndexOfByPredicate([ViewTarget](const auto& Proxy) { return Proxy.Get() == ViewTarget; });
}

bool AC2UReplayActor::CanSpectate(int32 Index) const
{
	if (!Scene || !Proxies.IsValidIndex(Index) || !IsValid(Proxies[Index]) || static_cast<size_t>(Index) >= Scene->Players.size())
	{
		return false;
	}
	const auto S = C2U::SamplePlayer(Scene->Players[Index], CurrentTick);
	return S.bValid && S.bAlive && (S.Team == 2 || S.Team == 3);
}

int32 AC2UReplayActor::FindSpectatorTarget(int32 Start, int32 Direction, bool bPreferTeam) const
{
	const int32 Count = Proxies.Num();
	if (!Count || !Scene) { return INDEX_NONE; }
	const bool bHasStart = Proxies.IsValidIndex(Start);
	const uint8 Team = bHasStart ? C2U::SamplePlayer(Scene->Players[Start], CurrentTick).Team : 0;
	const int32 Step = Direction < 0 ? -1 : 1;
	const int32 Origin = bHasStart ? Start : (Step > 0 ? Count - 1 : 0);
	int32 FirstAlive = INDEX_NONE;
	for (int32 N = 1; N <= Count; ++N)
	{
		const int32 Index = (Origin + N * Step + Count) % Count;
		if (!CanSpectate(Index)) { continue; }
		if (!bPreferTeam || C2U::SamplePlayer(Scene->Players[Index], CurrentTick).Team == Team) { return Index; }
		if (FirstAlive == INDEX_NONE) { FirstAlive = Index; }
	}
	return FirstAlive;
}

bool AC2UReplayActor::ViewPlayer(int32 Index)
{
	if (!CanSpectate(Index))
	{
		return false;
	}
	if (APlayerController* PC = GetWorld() ? GetWorld()->GetFirstPlayerController() : nullptr)
	{
		PC->SetViewTarget(Proxies[Index]);
		PosePlayer(Index, CurrentTick, false, !bScrubbing);
		if (!bScrubbing && IsValid(CombatEffects))
		{
			SampleCombatView();
		}
		return true;
	}
	return false;
}

void AC2UReplayActor::RequestPovRefresh(const AC2UPlayerProxy* Player)
{
	if (!bPlaying && !bScrubbing && Player && Player->GetOwner() == this)
	{
		const APlayerController* PC = GetWorld()->GetFirstPlayerController();
		if (PC && PC->GetViewTarget() == Player) { PendingPovRefresh = Player; }
	}
}

bool AC2UReplayActor::CycleSpectator(int32 Direction)
{
	APlayerController* PC = GetWorld() ? GetWorld()->GetFirstPlayerController() : nullptr;
	if (!PC) { return false; }

	const AActor* ViewTarget = PC->GetViewTarget();
	const int32 Current = GetSpectatorPlayerIndex(ViewTarget);
	if (const ACameraActor* Camera = DeathCamera.Get(); Camera && ViewTarget == Camera)
	{
		SwitchSpectatorAfterDeath(*PC, Current, Direction, Camera->GetActorTransform());
		return true;
	}

	const int32 Next = FindSpectatorTarget(Current, Direction, false);
	return Next != Current && ViewPlayer(Next);
}

void AC2UReplayActor::UpdateSpectatorCamera()
{
	APlayerController* PC = GetWorld()->GetFirstPlayerController();
	if (!PC) { return; }
	ACameraActor* Camera = DeathCamera.Get();
	const bool bWatchingDeath = Camera && PC->GetViewTarget() == Camera;
	const int32 Viewed = GetSpectatorPlayerIndex(PC->GetViewTarget());
	if (!Proxies.IsValidIndex(Viewed)) { return; }
	if (CanSpectate(Viewed))
	{
		if (bWatchingDeath) { ViewPlayer(Viewed); }
		return;
	}

	const FCorpse& Corpse = Corpses[Viewed];
	const AC2URagdoll* Body = Corpse.Actor.Get();
	const double Age = Body ? (CurrentTick - Corpse.DeathTick) / Scene->Meta.TickRate : -1.0;
	if (Body && Age >= 0.0 && Age < 0.9)
	{
		if (!Camera)
		{
			FActorSpawnParameters Params;
			Params.Owner = this;
			Camera = GetWorld()->SpawnActor<ACameraActor>(Params);
			DeathCamera = Camera;
		}
		if (Camera)
		{
			const auto Victim = C2U::SamplePlayer(Scene->Players[Viewed], Corpse.DeathTick - 1.0);
			const FVector Focus = Body->GetCameraFocus();
			const FVector Back = FRotator(0.0, Victim.Yaw + 28.0, 0.0).Vector();
			FVector Eye = Focus - Back * 150.0 + FVector(0, 0, 78);
			FHitResult Hit;
			if (GetWorld()->LineTraceSingleByChannel(Hit, Focus, Eye, ECC_Visibility))
			{
				Eye = Hit.Location + (Focus - Eye).GetSafeNormal() * 10.0;
			}
			Camera->SetActorLocationAndRotation(Eye, (Focus - Eye).Rotation());
			DeathCameraVictim = Viewed;
			if (!bWatchingDeath)
			{
				PC->SetViewTarget(Camera);
				SampleCombatView();
			}
			return;
		}
	}
	const FTransform Eye = bWatchingDeath ? Camera->GetActorTransform() : Proxies[Viewed]->PovCamera->GetComponentTransform();
	SwitchSpectatorAfterDeath(*PC, Viewed, 1, Eye);
}

void AC2UReplayActor::SwitchSpectatorAfterDeath(APlayerController& Controller, int32 Victim, int32 Direction, const FTransform& Eye)
{
	if (ViewPlayer(FindSpectatorTarget(Victim, Direction, true)))
	{
		return;
	}
	if (APawn* Pawn = Controller.GetPawn())
	{
		Pawn->SetActorLocation(Eye.GetLocation());
		Controller.SetControlRotation(Eye.Rotator());
		Controller.SetViewTarget(Pawn);
	}
	else
	{
		Controller.SetViewTarget(&Controller);
	}
	SampleCombatView();
}

void AC2UReplayActor::DestroyProxies()
{
	if (ACameraActor* Camera = DeathCamera.Get()) { Camera->Destroy(); }
	DeathCamera.Reset();
	DeathCameraVictim = INDEX_NONE;
	ClearPresentation();
	if (IsValid(CombatEffects))
	{
		CombatEffects->Destroy();
	}
	CombatEffects = nullptr;
	for (AC2UPlayerProxy* Proxy : Proxies)
	{
		if (IsValid(Proxy))
		{
			Proxy->Destroy();
		}
	}
	Proxies.Reset();
	CaptureViewPlayer.Reset();
	PendingPovRefresh.Reset();
	ReplayAudio.Reset();
	Players.Empty();
	WeaponNames.Empty();
	DrawWeaponSets.Empty();
	Shots.Empty();
	Hits.Empty();
	Deaths.Empty();
	RoundStarts.Empty();
	Corpses.Empty();
	UC2UWeaponModel::ReleaseWarmAnimationCache();
}

void AC2UReplayActor::IndexPresentation()
{
	Players.Reset();
	Players.SetNum(Proxies.Num());
	WeaponNames.Reset(Scene->Weapons.size());
	DrawWeaponSets.Reset(Scene->Weapons.size());
	for (const std::string& Name : Scene->Weapons)
	{
		const FString& Weapon = WeaponNames.Add_GetRef(C2U::ToFString(Name));
		DrawWeaponSets.Add(FName(*C2UWeaponCacheKey(Weapon)));
	}
	Corpses.SetNum(Proxies.Num());
	Shots.Reset();
	Hits.Reset();
	Deaths.Reset();
	RoundStarts.Reset();
	TMap<uint64, int32> PlayerBySteamId;
	for (int32 P = 0; P < Proxies.Num(); ++P)
	{
		const C2U::FPlayerTrack& Track = Scene->Players[P];
		PlayerBySteamId.Add(Track.SteamId, P);
		FPlayerPresentation& Presentation = Players[P];
		TArray<FMotionSample>& Motion = Presentation.Motion;
		Motion.SetNum(Track.Num());
		if (Track.Num() > 0)
		{
			Motion[0].PlantedYaw = Track.Yaw[0];
			Motion[0].AirStart = Track.Airborne[0] ? Track.Ticks[0] : INDEX_NONE;
		}
		for (size_t I = 1; I < Track.Num(); ++I)
		{
			const FVector Delta = ToVector(Track.Position[I]) - ToVector(Track.Position[I - 1]);
			const int32 Gap = Track.Ticks[I] - Track.Ticks[I - 1];
			if (Track.Alive[I] && Track.Weapon[I] >= 0
				&& (Track.Weapon[I] != Track.Weapon[I - 1] || !Track.Alive[I - 1] || Gap > C2U::MaxInterpGapTicks))
			{
				Presentation.WeaponChanges.Add(Track.Ticks[I]);
			}
			constexpr uint64 InspectButton = uint64{1} << 35;
			const bool bPressedInspect = I < Track.Buttons.size() && Track.Buttons[I] && Track.Buttons[I - 1]
				&& (*Track.Buttons[I] & InspectButton) && !(*Track.Buttons[I - 1] & InspectButton);
			const bool bStartedHolding = I < Track.HoldingLookAtWeapon.size() && Track.HoldingLookAtWeapon[I - 1] == false
				&& Track.HoldingLookAtWeapon[I] == true;
			if (Gap <= C2U::MaxInterpGapTicks && Track.Alive[I] && Track.Alive[I - 1] && (bPressedInspect || bStartedHolding))
			{
				Presentation.Inspects.Add(Track.Ticks[I]);
			}
			Motion[I] = Motion[I - 1];
			if (Gap <= C2U::MaxInterpGapTicks && Track.Alive[I] && Track.Alive[I - 1]
				&& Delta.SizeSquared() <= FMath::Square(C2U::TeleportDistanceCm))
			{
				if (!Track.Airborne[I] && !Track.Airborne[I - 1])
				{
					// Advance the step cycle at a human cadence for this segment's speed, so
					// the steps match how fast a person moving like this would step.
					const double Distance = Delta.Size2D();
					const double Speed = Distance * Scene->Meta.TickRate / FMath::Max(Gap, 1);
					const double Duck = 0.5 * (Track.DuckAmount[I] + Track.DuckAmount[I - 1]);
					const double Cycles = Distance * AC2UPlayerProxy::GaitCyclesPerCm(Speed, Duck);
					Motion[I].GaitCycles += Cycles;
					const FVector LocalMove = FRotator(0.0, Track.Yaw[I], 0.0).UnrotateVector(Delta);
					const bool bSlowBob = Track.Walking[I] || LocalMove.X < -0.25 * Distance;
					Motion[I].ViewBobPhase += Cycles * (bSlowBob ? 0.38 : 1.0);
				}
				if (Track.Airborne[I] && !Track.Airborne[I - 1])
				{
					Motion[I].AirStart = Track.Ticks[I];
					Motion[I].Landing = INDEX_NONE;
				}
				else if (Track.Airborne[I - 1] && !Track.Airborne[I])
				{
					Motion[I].Landing = Track.Ticks[I];
					Motion[I].AirStart = INDEX_NONE;
				}

				FMotionSample& Step = Motion[I];
				const float Yaw = Track.Yaw[I];
				const double Speed = ToVector(Track.Velocity[I]).Size2D();
				const double TargetTravel = Track.Airborne[I] ? 0.0 : FMath::SmoothStep(0.0, 1.0, FMath::Clamp((Speed - 12.0) / 300.0, 0.0, 1.0));
				const double PreviousTravel = Step.ViewTravel;
				const FVector LocalVelocity = FRotator(0.0, Yaw, 0.0).UnrotateVector(ToVector(Track.Velocity[I]));
				const bool bSlow = Track.Walking[I] || LocalVelocity.X < -0.25 * Speed;
				const double Lean = Track.Airborne[I] ? 0.0 : FMath::Clamp(LocalVelocity.Y / 330.0, -1.0, 1.0);
				Step.ViewLean = static_cast<float>(FMath::Lerp(double(Step.ViewLean), Lean, 1.0 - FMath::Exp(-Gap / (Scene->Meta.TickRate * 0.12))));
				const double TimeConstant = bSlow ? 0.29 : (TargetTravel > PreviousTravel ? 0.16 : 0.10);
				const double Alpha = 1.0 - FMath::Exp(-Gap / (Scene->Meta.TickRate * TimeConstant));
				Step.ViewTravel = static_cast<float>(FMath::Lerp(PreviousTravel, TargetTravel, Alpha));
				if (Track.Airborne[I] || Speed > 45.0)
				{
					Step.PlantedYaw = Yaw;
					Step.TurnStart = INDEX_NONE;
				}
				else
				{
					const float YawDelta = FRotator::NormalizeAxis(Yaw - Step.PlantedYaw);
					const bool bTurning = Step.TurnStart != INDEX_NONE;
					const double TurnAge = bTurning ? (Track.Ticks[I] - Step.TurnStart) / Scene->Meta.TickRate : 0.0;
					if ((!bTurning || TurnAge >= 0.55) && FMath::Abs(YawDelta) >= 23.f)
					{
						Step.TurnStart = Track.Ticks[I];
						Step.TurnDegrees = YawDelta;
						Step.PlantedYaw = Yaw;
					}
				}
			}
			else
			{
				Motion[I] = FMotionSample();
				Motion[I].PlantedYaw = Track.Yaw[I];
				Motion[I].AirStart = Track.Airborne[I] ? Track.Ticks[I] : INDEX_NONE;
			}
		}
	}

	const auto PlayerIndex = [&](const C2U::FEvent& Event, const char* Key)
	{
		const int32* Index = PlayerBySteamId.Find(EventPlayer(Event, Key));
		return Index ? *Index : INDEX_NONE;
	};
	TArray<TArray<int32>> ShotsByPlayer;
	ShotsByPlayer.SetNum(Proxies.Num());
	int32 RoundStart = Scene->Meta.FirstTick;
	RoundStarts.Add(RoundStart);
	TMap<int32, int32> PlantStarts;
	for (const C2U::FEvent& Event : Scene->Events)
	{
		const int32 Player = PlayerIndex(Event, "user_steamid");
		if (Event.Name == "round_start")
		{
			RoundStart = Event.Tick;
			RoundStarts.AddUnique(RoundStart);
			PlantStarts.Reset();
		}
		else if (Players.IsValidIndex(Player) && Event.Name == "bomb_beginplant")
		{
			PlantStarts.Add(Player, Event.Tick);
		}
		else if (Players.IsValidIndex(Player) && (Event.Name == "bomb_planted" || Event.Name == "bomb_abortplant"))
		{
			int32 Start = INDEX_NONE;
			if (!PlantStarts.RemoveAndCopyValue(Player, Start) && Event.Name == "bomb_planted")
			{
				// Older converted demos lack beginplant. Clamp the normal duration to equip time.
				Start = FMath::Max(RoundStart, Event.Tick - FMath::RoundToInt32(3.125 * Scene->Meta.TickRate));
				const auto& Changes = Players[Player].WeaponChanges;
				const int32 LastEquip = Algo::LowerBound(Changes, Event.Tick) - 1;
				if (Changes.IsValidIndex(LastEquip)) { Start = FMath::Max(Start, Changes[LastEquip]); }
			}
			if (Start != INDEX_NONE && Start < Event.Tick) { Players[Player].Plants.Emplace(Start, Event.Tick); }
		}
		else if (Event.Name == "weapon_fire" && Players.IsValidIndex(Player) && IsFirearm(EventString(Event, "weapon")))
		{
			Players[Player].Shots.Add(Event.Tick);
			ShotsByPlayer[Player].Add(Shots.Num());
			FShot& Shot = Shots.AddDefaulted_GetRef();
			Shot.Tick = Event.Tick;
			Shot.Shooter = Player;
			Shot.Weapon = EventString(Event, "weapon");
			const C2U::FValue* Silenced = Event.Find("silenced");
			const FString WeaponKey = C2UWeaponCacheKey(Shot.Weapon);
			Shot.bSilenced = Silenced && Silenced->Kind == C2U::FValue::EKind::Bool
				? Silenced->Bool : WeaponKey == TEXT("m4a1_silencer") || WeaponKey == TEXT("usp_silencer");
		}
		else if (Event.Name == "weapon_fire" && Players.IsValidIndex(Player))
		{
			const FString Key = C2UWeaponCacheKey(EventString(Event, "weapon"));
			if (Key.StartsWith(TEXT("knife")) || Key == TEXT("bayonet"))
			{
				Players[Player].KnifeSwings.Add(Event.Tick);
			}
			else if (IsThrowable(Key))
			{
				Players[Player].UtilityThrows.Add({Event.Tick, FName(*Key)});
			}
		}
		else if (Event.Name == "weapon_reload" && Players.IsValidIndex(Player))
		{
			Players[Player].Reloads.Add(Event.Tick);
		}
		else if (Event.Name == "player_hurt" && Players.IsValidIndex(Player))
		{
			const C2U::FValue* Damage = Event.Find("dmg_health");
			if (!Damage || Damage->Kind != C2U::FValue::EKind::Int || Damage->Int > 0)
			{
				Hits.Add({Event.Tick, Player, PlayerIndex(Event, "attacker_steamid"), EventString(Event, "hitgroup")});
			}
		}
		else if (Event.Name == "player_death" && Players.IsValidIndex(Player))
		{
			Deaths.Add({Event.Tick, Player, PlayerIndex(Event, "attacker_steamid"), RoundStart});
		}
	}

	const auto FindShot = [&](int32 Player, int32 Tick) -> FShot*
	{
		if (!ShotsByPlayer.IsValidIndex(Player))
		{
			return nullptr;
		}
		const TArray<int32>& Indices = ShotsByPlayer[Player];
		const int32 N = Algo::UpperBoundBy(Indices, Tick, [&](int32 Index) { return Shots[Index].Tick; });
		if (N == 0)
		{
			return nullptr;
		}
		FShot& Shot = Shots[Indices[N - 1]];
		return Tick - Shot.Tick <= FMath::CeilToInt(Scene->Meta.TickRate * 0.075) ? &Shot : nullptr;
	};
	for (const C2U::FEvent& Event : Scene->Events)
	{
		if (Event.Name == "bullet_impact")
		{
			const C2U::FValue* Position = Event.Find("position");
			if (Position && Position->Kind == C2U::FValue::EKind::Vec3)
			{
				if (FShot* Shot = FindShot(PlayerIndex(Event, "user_steamid"), Event.Tick))
				{
					const FVector Point = ToVector(Position->Vec3);
					if (!Point.ContainsNaN())
					{
						Shot->Impacts.Emplace(Event.Tick, Point);
					}
				}
			}
		}
	}
	for (const FHit& Hit : Hits)
	{
		if (FShot* Shot = FindShot(Hit.Attacker, Hit.Tick); Shot && Shot->Victim == INDEX_NONE)
		{
			Shot->Victim = Hit.Victim;
			Shot->HurtTick = Hit.Tick;
			Shot->HitGroup = Hit.HitGroup;
		}
	}

	for (int32 P = 0; P < Proxies.Num(); ++P)
	{
		const C2U::FPlayerTrack& Track = Scene->Players[P];
		for (size_t I = 1; I < Track.Num(); ++I)
		{
			if (Track.Alive[I] || !Track.Alive[I - 1])
			{
				continue;
			}
			const int32 Start = Algo::LowerBoundBy(Deaths, Track.Ticks[I] - 2, &FDeath::Tick);
			bool bHasEvent = false;
			for (int32 D = Start; D < Deaths.Num() && Deaths[D].Tick <= Track.Ticks[I] + 2; ++D)
			{
				bHasEvent |= Deaths[D].Victim == P;
			}
			if (!bHasEvent)
			{
				const int32 Round = Algo::UpperBound(RoundStarts, Track.Ticks[I]) - 1;
				Deaths.Insert({Track.Ticks[I], P, INDEX_NONE, RoundStarts[Round]},
					Algo::UpperBoundBy(Deaths, Track.Ticks[I], &FDeath::Tick));
			}
		}
	}
	for (FDeath& Death : Deaths)
	{
		const C2U::FPlayerTrack& Track = Scene->Players[Death.Victim];
		const auto Start = std::lower_bound(Track.Ticks.begin(), Track.Ticks.end(), Death.Tick);
		bool bWasDead = false;
		for (size_t I = Start - Track.Ticks.begin(); I < Track.Num(); ++I)
		{
			if (Track.Ticks[I] > Death.Tick + CorpseLifetime * Scene->Meta.TickRate)
			{
				break;
			}
			if (Track.Alive[I] && bWasDead)
			{
				Death.RespawnTick = Track.Ticks[I];
				break;
			}
			bWasDead |= !Track.Alive[I];
		}
	}
}

void AC2UReplayActor::LoadAgentManifest(const FString& Path, const FString& MapName)
{
	const auto Merge = [this, &MapName](const FString& ManifestPath, bool bSharedIndex)
	{
		FString Text;
		if (!FFileHelper::LoadFileToString(Text, *ManifestPath))
		{
			return;
		}
		TSharedPtr<FJsonObject> Manifest;
		if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Manifest) || !Manifest)
		{
			UE_LOG(LogC2UReplay, Warning, TEXT("Could not parse agent manifest %s"), *ManifestPath);
			return;
		}
		const auto ReadEntries = [&](const FJsonObject& Parent, const TCHAR* Key, auto Store)
		{
			const TSharedPtr<FJsonObject>* Entries = nullptr;
			if (!Parent.TryGetObjectField(Key, Entries) || !Entries->IsValid())
			{
				return;
			}
			for (const auto& Entry : (*Entries)->Values)
			{
				FString Gltf;
				if (Entry.Value->TryGetString(Gltf) && Gltf.EndsWith(TEXT(".gltf"), ESearchCase::IgnoreCase))
				{
					Gltf = FPaths::ConvertRelativePathToFull(FPaths::GetPath(ManifestPath), Gltf);
					if (FPaths::FileExists(Gltf))
					{
						Store(FString(FStringView(Entry.Key)), MoveTemp(Gltf));
					}
				}
			}
		};
		ReadEntries(*Manifest, TEXT("by_id"), [this, bSharedIndex](const FString& Key, FString Gltf)
		{
			uint32 Id = 0;
			if (LexTryParseString(Id, *Key) && Id != 0 && Id != 65535
				&& (!bSharedIndex || (Id != 5036 && Id != 5037)))
			{
				AgentsById.Add(Id, MoveTemp(Gltf));
			}
		});
		const TSharedPtr<FJsonObject>* MapDefaults = nullptr;
		if (bSharedIndex && Manifest->TryGetObjectField(TEXT("map_defaults"), MapDefaults) && MapDefaults->IsValid())
		{
			ReadEntries(**MapDefaults, *MapName, [this](const FString& Key, FString Gltf)
			{
				uint32 Id = 0;
				if (LexTryParseString(Id, *Key) && (Id == 5036 || Id == 5037))
				{
					AgentsById.Add(Id, MoveTemp(Gltf));
				}
			});
		}
		ReadEntries(*Manifest, TEXT("by_path"), [this](FString Key, FString Gltf)
		{
			FPaths::NormalizeFilename(Key);
			AgentsByPath.Add(Key.ToLower(), MoveTemp(Gltf));
		});
		ReadEntries(*Manifest, TEXT("by_glove"), [this](FString Key, FString Gltf)
		{
			FPaths::NormalizeFilename(Key);
			AgentsByGlove.Add(Key.ToLower(), MoveTemp(Gltf));
		});
	};
	const FString Local = FPlatformMisc::GetEnvironmentVariable(TEXT("LOCALAPPDATA"));
	if (!Local.IsEmpty())
	{
		Merge(FPaths::Combine(Local, TEXT("C2U/agents/index.json")), true);
	}
	Merge(Path, false);
	if (!Local.IsEmpty())
	{
		FString Phoenix = FPaths::Combine(Local, TEXT("C2U/agents/tm_phoenix/tm_phoenix/tm_phoenix.gltf"));
		FPaths::NormalizeFilename(Phoenix);
		if (FPaths::FileExists(Phoenix)) { AgentsById.Add(5036, MoveTemp(Phoenix)); }
	}
}

void AC2UReplayActor::ClearAgent(int32 Index)
{
	FPlayerPresentation& Player = Players[Index];
	if (UC2UAgentModel* Agent = Player.Agent.Get())
	{
		Agent->Clear();
	}
	Proxies[Index]->ApplyAgentView(nullptr, FString());
	Player.bUsingAgent = false;
}

void AC2UReplayActor::ApplyAgent(int32 Index, const C2U::FPlayerSample& Sample, double GaitCycles, double Tick,
	double DrawAge, double ReloadAge, bool bReloadInterrupted, FName DrawWeaponSet, const FMotionSample& Motion, bool bPoseFirstPerson, double ThrowAge, FName ThrowWeaponSet)
{
	FPlayerPresentation& Player = Players[Index];
	if (!Sample.bAlive)
	{
		if (Player.bUsingAgent)
		{
			ClearAgent(Index);
		}
		return;
	}
	const FString* Path = nullptr;
	if (Sample.AgentModelPath && !Sample.AgentModelPath->empty())
	{
		FString ModelPath = C2U::ToFString(*Sample.AgentModelPath);
		FPaths::NormalizeFilename(ModelPath);
		Path = AgentsByPath.Find(ModelPath.ToLower());
	}
	if (!Path && Sample.AgentDefIndex)
	{
		Path = AgentsById.Find(*Sample.AgentDefIndex);
	}
	if (!Path && (Sample.Team == 2 || Sample.Team == 3))
	{
		Path = AgentsById.Find(Sample.Team == 2 ? 5036 : 5037);
	}
	if (!Path)
	{
		if (Player.bUsingAgent)
		{
			ClearAgent(Index);
		}
		Player.AgentPath.Reset();
		return;
	}
	AC2UPlayerProxy* Proxy = Proxies[Index];
	UC2UAgentModel* Agent = Player.Agent.Get();
	if (!Agent)
	{
		Agent = NewObject<UC2UAgentModel>(Proxy);
		Proxy->AddInstanceComponent(Agent);
		Agent->RegisterComponent();
		Player.Agent = Agent;
	}
	if (!AgentsByGlove.IsEmpty() && Sample.GloveDefIndex && Sample.GlovePaintKit && Sample.GloveWear)
	{
		uint32 WearBits;
		FMemory::Memcpy(&WearBits, &*Sample.GloveWear, sizeof(WearBits));
		FString Base = *Path;
		FPaths::NormalizeFilename(Base);
		const FString Key = FString::Printf(TEXT("%s/%u/%u/%08x"), *Base.ToLower(), *Sample.GloveDefIndex, *Sample.GlovePaintKit, WearBits);
		if (const FString* Variant = AgentsByGlove.Find(Key))
		{
			Path = Variant;
		}
	}
	Player.AgentPath = *Path;
	Agent->SetHandTargets(Proxy->GetHandTargets(false), UC2UAgentModel::FHandTargets());
	const FVector LocalVelocity = Proxy->GetActorQuat().UnrotateVector(ToVector(Sample.Velocity));
	C2U::FLocomotionState Locomotion;
	Locomotion.LocalVelocity = FVector2D(LocalVelocity.X, LocalVelocity.Y);
	Locomotion.CrouchAlpha = Sample.DuckAmount;
	Locomotion.AimPitch = Sample.Pitch;
	Locomotion.Phase = GaitCycles;
	Locomotion.TimeSeconds = ReplaySeconds(Tick);
	const auto MotionAge = [this, Tick](int32 EventTick)
	{
		return EventTick != INDEX_NONE && EventTick >= LastRoundStart ? (Tick - EventTick) / Scene->Meta.TickRate : -1.0;
	};
	Locomotion.AirAge = MotionAge(Motion.AirStart);
	Locomotion.LandAge = MotionAge(Motion.Landing);
	Locomotion.TurnAge = MotionAge(Motion.TurnStart);
	Locomotion.TurnDegrees = Motion.TurnDegrees;
	if (!Sample.bAirborne && LocalVelocity.SizeSquared2D() <= FMath::Square(45.0))
	{
		const double Progress = Locomotion.TurnAge >= 0.0
			? FMath::SmoothStep(0.0, 0.55, Locomotion.TurnAge) : 1.0;
		const double BodyYaw = Motion.PlantedYaw - Motion.TurnDegrees * (1.0 - Progress);
		const double GroundWeight = 1.0 - FMath::SmoothStep(24.0, 45.0, LocalVelocity.Size2D());
		Locomotion.BodyYawOffset = FRotator::NormalizeAxis(BodyYaw - Sample.Yaw) * GroundWeight;
	}
	Locomotion.VerticalVelocity = LocalVelocity.Z;
	Locomotion.bInAir = Sample.bAirborne;
	Locomotion.WeaponSet = Proxy->GetLocomotionSet();
	Locomotion.DrawAge = DrawAge;
	Locomotion.ReloadAge = ReloadAge;
	Locomotion.bReloading = Sample.Reloading.value_or(false) && !bReloadInterrupted;
	Locomotion.DrawWeaponSet = DrawWeaponSet;
	Locomotion.ThrowAge = ThrowAge;
	Locomotion.ThrowWeaponSet = ThrowWeaponSet;
	Player.bUsingAgent = Agent->ApplyPose(*Path, Proxy->GetRagdollParts(), &Locomotion);
	Proxy->RefreshReplayXRay();
	if (bPoseFirstPerson)
	{
		static const bool bSyncAgentView = FParse::Param(FCommandLine::Get(), TEXT("C2USyncAgentView"));
		const bool bAsyncView = !bSyncAgentView && GetWorld()->GetFirstPlayerController<AC2UPlayerController>()
			&& !AC2UGameMode::IsRecordingProcess();
		Proxy->ApplyAgentView(Agent, Player.bUsingAgent ? *Path : FString(), bAsyncView);
	}
}

double AC2UReplayActor::ReplaySeconds(double Tick) const
{
	return (Tick - Scene->Meta.FirstTick) / Scene->Meta.TickRate;
}

void AC2UReplayActor::PosePlayer(int32 Index, double Tick, bool bBeforeDeath, bool bPoseAppearance)
{
	const C2U::FPlayerTrack& Track = Scene->Players[Index];
	FPlayerPresentation& Visual = Players[Index];
	if (bBeforeDeath)
	{
		ClearAgent(Index);
	}
	C2U::FPlayerSample Sample = C2U::SamplePlayer(Track, Tick);
	if (!Sample.bValid)
	{
		Proxies[Index]->ApplySample(Sample);
		return;
	}
	const auto Upper = std::upper_bound(Track.Ticks.begin(), Track.Ticks.end(), Tick);
	size_t I = Upper == Track.Ticks.begin() ? 0 : (Upper - Track.Ticks.begin() - 1);
	if (bBeforeDeath)
	{
		while (I > 0 && !Track.Alive[I] && Tick - Track.Ticks[I - 1] <= Scene->Meta.TickRate)
		{
			--I;
		}
		if (Track.Alive[I])
		{
			Tick = Track.Ticks[I];
			Sample = C2U::SamplePlayer(Track, Tick);
		}
	}
	double GaitCycles = Visual.Motion[I].GaitCycles;
	double ViewTravel = Visual.Motion[I].ViewTravel;
	double ViewBobPhase = Visual.Motion[I].ViewBobPhase;
	double ViewLean = Visual.Motion[I].ViewLean;
	if (I + 1 < Track.Num() && Visual.Motion[I + 1].GaitCycles >= GaitCycles)
	{
		const double Alpha = FMath::Clamp((Tick - Track.Ticks[I]) / (Track.Ticks[I + 1] - Track.Ticks[I]), 0.0, 1.0);
		GaitCycles = FMath::Lerp(GaitCycles, Visual.Motion[I + 1].GaitCycles, Alpha);
		ViewTravel = FMath::Lerp(ViewTravel, static_cast<double>(Visual.Motion[I + 1].ViewTravel), Alpha);
		ViewBobPhase = FMath::Lerp(ViewBobPhase, Visual.Motion[I + 1].ViewBobPhase, Alpha);
		ViewLean = FMath::Lerp(ViewLean, double(Visual.Motion[I + 1].ViewLean), Alpha);
	}
	const auto Age = [&](const TArray<int32>& Events)
	{
		const int32 N = Algo::UpperBound(Events, Tick);
		return N && Events[N - 1] >= LastRoundStart ? (Tick - Events[N - 1]) / Scene->Meta.TickRate : -1.0;
	};
	const double DrawAge = Age(Visual.WeaponChanges);
	const auto AfterDraw = [DrawAge](double ActionAge)
	{
		return DrawAge < 0.0 || ActionAge <= DrawAge ? ActionAge : -1.0;
	};
	const double ShotAge = AfterDraw(Age(Visual.Shots));
	const double KnifeAge = AfterDraw(Age(Visual.KnifeSwings));
	const int32 ThrowEnd = Algo::UpperBoundBy(Visual.UtilityThrows, Tick, &FUtilityThrow::Tick);
	const FUtilityThrow* LastThrow = ThrowEnd > 0 && Visual.UtilityThrows[ThrowEnd - 1].Tick >= LastRoundStart
		? &Visual.UtilityThrows[ThrowEnd - 1] : nullptr;
	const double ThrowAge = LastThrow ? (Tick - LastThrow->Tick) / Scene->Meta.TickRate : -1.0;
	const FName HeldWeapon = DrawWeaponSets.IsValidIndex(Sample.Weapon) ? DrawWeaponSets[Sample.Weapon] : NAME_None;
	const FUtilityThrow* BodyThrow = LastThrow;
	double BodyThrowAge = ThrowAge;
	if (Visual.UtilityThrows.IsValidIndex(ThrowEnd) && Visual.UtilityThrows[ThrowEnd].Weapon == HeldWeapon)
	{
		const FUtilityThrow& Upcoming = Visual.UtilityThrows[ThrowEnd];
		const double AgeBeforeRelease = (Tick - Upcoming.Tick) / Scene->Meta.TickRate;
		if (AgeBeforeRelease >= -0.5334)
		{
			BodyThrow = &Upcoming;
			BodyThrowAge = AgeBeforeRelease;
		}
	}
	double ActionAge = KnifeAge >= 0.0 && (ShotAge < 0.0 || KnifeAge < ShotAge) ? KnifeAge : ShotAge;
	const FName C4Key(TEXT("c4"));
	double PlantAge = -1.0;
	if (HeldWeapon == C4Key)
	{
		const int32 PlantIndex = Algo::UpperBoundBy(Visual.Plants, Tick, [](const auto& Window) { return Window.Key; }) - 1;
		if (Visual.Plants.IsValidIndex(PlantIndex) && Tick < Visual.Plants[PlantIndex].Value)
		{
			PlantAge = (Tick - Visual.Plants[PlantIndex].Key) / Scene->Meta.TickRate;
		}
	}
	const double HeldThrowAge = LastThrow && LastThrow->Weapon == HeldWeapon ? AfterDraw(ThrowAge) : -1.0;
	if (HeldThrowAge >= 0.0 && (ActionAge < 0.0 || HeldThrowAge < ActionAge)) { ActionAge = HeldThrowAge; }
	const double ReloadAge = AfterDraw(Age(Visual.Reloads));
	const bool bReloadInterrupted = ShotAge >= 0.0 && ReloadAge > ShotAge;
	const double ActiveReloadAge = bReloadInterrupted ? -1.0 : ReloadAge;
	const double Preview = Scene->Meta.TickRate * 0.04;
	const C2U::FPlayerSample Prev = C2U::SamplePlayer(Track, Tick - Preview);
	const C2U::FPlayerSample Next = C2U::SamplePlayer(Track, Tick + Preview);
	const bool bContinuous = Prev.bAlive && Sample.bAlive && Next.bAlive
		&& FVector::DistSquared(ToVector(Next.Position), ToVector(Prev.Position)) < FMath::Square(C2U::TeleportDistanceCm);
	const FVector Acceleration = bContinuous ? (ToVector(Next.Velocity) - ToVector(Prev.Velocity)) / 0.08 : FVector::ZeroVector;
	const int32 Landing = Visual.Motion[I].Landing;
	const FString EmptyWeapon;
	const FString& Weapon = WeaponNames.IsValidIndex(Sample.Weapon) ? WeaponNames[Sample.Weapon] : EmptyWeapon;
	// Average a short symmetric time window of discrete states. This produces the same
	// continuous transition on forward playback, a seek, or an offline frame render.
	const auto StateBlend = [&](const std::vector<uint8_t>& State, double Seconds)
	{
		const double Radius = Seconds * Scene->Meta.TickRate;
		const auto Start = Track.Ticks.begin();
		auto NextSample = std::upper_bound(Start, Track.Ticks.end(), Tick - Radius);
		double Cursor = Tick - Radius;
		double Total = 0.0;
		bool bState = State[NextSample == Start ? 0 : NextSample - Start - 1] != 0;
		while (NextSample != Track.Ticks.end() && *NextSample < Tick + Radius)
		{
			Total += bState ? *NextSample - Cursor : 0.0;
			bState = State[NextSample - Start] != 0;
			Cursor = *NextSample++;
		}
		Total += bState ? Tick + Radius - Cursor : 0.0;
		return FMath::SmoothStep(0.0, 1.0, Total / (2.0 * Radius));
	};
	AC2UPlayerProxy* Proxy = Proxies[Index];
	const APlayerController* Controller = GetWorld()->GetFirstPlayerController();
	const bool bPoseFirstPerson = !bBeforeDeath && bPoseAppearance && (Controller ? Controller->GetViewTarget() == Proxy
		: !CaptureViewPlayer.IsValid() || CaptureViewPlayer.Get() == Proxy);
	// Load the held weapon first: its original grip decides where the arms reach.
	if (!bBeforeDeath && bPoseAppearance && !bScrubbing)
	{
		FWeaponAppearance Appearance;
		Appearance.Weapon = WeaponNames.IsValidIndex(Sample.Weapon) ? Sample.Weapon : INDEX_NONE;
		if (Appearance.Weapon != INDEX_NONE && Sample.WeaponPaintKit && *Sample.WeaponPaintKit > 0
			&& Sample.WeaponWear && Sample.WeaponPaintSeed)
		{
			Appearance.PaintKit = *Sample.WeaponPaintKit;
			FMemory::Memcpy(&Appearance.WearBits, &*Sample.WeaponWear, sizeof(Appearance.WearBits));
			Appearance.Seed = *Sample.WeaponPaintSeed;
		}
		if (!Visual.AppliedWeapon || !(*Visual.AppliedWeapon == Appearance))
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(C2U_UpdateWeaponAppearance);
			const FString Skin = Appearance.PaintKit != 0
				? UC2UWeaponModel::MakeSkinKey(Appearance.PaintKit, *Sample.WeaponWear, Appearance.Seed) : FString();
			Proxy->ApplyWeaponAppearance(Weapon, Skin);
			Visual.AppliedWeapon = Appearance;
		}
	}
	Proxies[Index]->PoseReplay(Sample, GaitCycles, ReplaySeconds(Tick), ShotAge, Acceleration,
		Landing == INDEX_NONE ? -1.0 : (Tick - Landing) / Scene->Meta.TickRate, Weapon,
		ActiveReloadAge,
		StateBlend(Track.Airborne, 0.065),
		StateBlend(Track.Walking, 0.08),
		StateBlend(Track.Scoped, 0.055), bPoseFirstPerson);
	if (!bBeforeDeath && bPoseAppearance)
	{
		const double InspectAge = AfterDraw(Age(Visual.Inspects));
		const auto InterruptsInspect = [InspectAge](double OtherAge) { return OtherAge >= 0.0 && OtherAge <= InspectAge; };
		const bool bInspect = Sample.bAlive && !Sample.bScoped && InspectAge >= 0.0
			&& !InterruptsInspect(ActionAge) && !InterruptsInspect(ReloadAge);
		if (bPoseFirstPerson)
		{
			const bool bReloadEmpty = ActiveReloadAge >= 0.0 && ActiveReloadAge < 5.0
				&& C2U::SamplePlayer(Track, Tick - ActiveReloadAge * Scene->Meta.TickRate).ClipAmmo == 0;
			TArray<double, TInlineAllocator<8>> PreviousInspects;
			if (bInspect)
			{
				const auto N = Algo::UpperBound(Visual.Inspects, Tick);
				double NewerAge = InspectAge;
				for (int32 PressIndex = N - 2; PressIndex >= 0; --PressIndex)
				{
					const int32 EventTick = Visual.Inspects[PressIndex];
					const double AgeSeconds = (Tick - EventTick) / Scene->Meta.TickRate;
					if (EventTick < LastRoundStart
						|| (DrawAge >= 0.0 && DrawAge < AgeSeconds)
						|| (ShotAge >= 0.0 && ShotAge <= AgeSeconds)
						|| (ReloadAge >= 0.0 && ReloadAge <= AgeSeconds))
					{
						break;
					}
					PreviousInspects.Add(AgeSeconds);
					if (AgeSeconds - NewerAge >= AC2UPlayerProxy::InspectRestartDuration)
					{
						break;
					}
					NewerAge = AgeSeconds;
				}
			}
			const double LookStart = FMath::Max<double>(Track.Ticks.front(), Tick - 0.10 * Scene->Meta.TickRate);
			const double LookDt = (Tick - LookStart) / Scene->Meta.TickRate;
			const auto EarlierLook = C2U::SamplePlayer(Track, LookStart);
			FVector2D LookRate = FVector2D::ZeroVector;
			if (LookDt > 0.02 && EarlierLook.bAlive && FVector::DistSquared(ToVector(Sample.Position), ToVector(EarlierLook.Position)) < FMath::Square(C2U::TeleportDistanceCm))
			{
				LookRate = FVector2D(FRotator::NormalizeAxis(Sample.Yaw - EarlierLook.Yaw), Sample.Pitch - EarlierLook.Pitch) / LookDt;
			}
			Proxy->ApplyViewAnimation(bInspect && PlantAge < 0.0 ? InspectAge : -1.0, PlantAge >= 0.0 ? PlantAge : ActionAge, ActiveReloadAge,
				DrawAge, ViewTravel, ReplaySeconds(Tick), Proxy->GetActorQuat().UnrotateVector(ToVector(Sample.Velocity)),
				Proxy->GetActorQuat().UnrotateVector(Acceleration), Sample.DuckAmount, Sample.bAirborne, Sample.bScoped, bReloadEmpty, PreviousInspects, LookRate, ViewBobPhase, ViewLean);
		}
		ApplyAgent(Index, Sample, GaitCycles, Tick,
			ShotAge >= 0.0 || ReloadAge >= 0.0 ? -1.0 : DrawAge, ActiveReloadAge, bReloadInterrupted,
			HeldWeapon, Visual.Motion[I], bPoseFirstPerson,
			PlantAge >= 0.0 ? PlantAge : (!BodyThrow || (ShotAge >= 0.0 && ShotAge < BodyThrowAge) ? -1.0 : BodyThrowAge),
			PlantAge >= 0.0 ? C4Key : (BodyThrow ? BodyThrow->Weapon : NAME_None));
		if (bPoseFirstPerson)
		{
			const C2U::FReplayScope Scope = C2U::SampleReplayScope(*Scene, Index, Tick, Sample);
			Proxy->SetReplayScope(Scope.FieldOfView, Scope.HasOverlay());
		}
	}
}

FVector AC2UReplayActor::HitPosition(int32 PlayerIndex, int32 Tick, const FString& Group) const
{
	const C2U::FPlayerTrack& Track = Scene->Players[PlayerIndex];
	C2U::FPlayerSample Sample = C2U::SamplePlayer(Track, Tick);
	if (!Sample.bAlive)
	{
		const C2U::FPlayerSample Previous = C2U::SamplePlayer(Track, Tick - 1.0);
		if (Previous.bAlive)
		{
			Sample = Previous;
		}
	}
	const float Duck = FMath::Clamp(Sample.DuckAmount, 0.0f, 1.0f);
	const double Height = FMath::Lerp(AC2UPlayerProxy::StandHeightCm, AC2UPlayerProxy::CrouchHeightCm, Duck);
	double Fraction = 0.71;
	double Side = 0.0;
	if (Group == TEXT("head")) { Fraction = 0.9; }
	else if (Group == TEXT("neck")) { Fraction = 0.83; }
	else if (Group == TEXT("stomach")) { Fraction = 0.55; }
	else if (Group.Contains(TEXT("leg"))) { Fraction = 0.31; Side = 12.0; }
	else if (Group.Contains(TEXT("arm"))) { Fraction = 0.69; Side = 23.0; }
	const FVector Right = FRotator(0, Sample.Yaw + 90.0, 0).Vector();
	return ToVector(Sample.Position) + FVector(0.0, 0.0, Height * Fraction)
		+ Right * (Group.StartsWith(TEXT("left")) ? -Side : Side);
}

void AC2UReplayActor::RegisterShot(int32 Index, bool bPlayAudio)
{
	const FShot& Shot = Shots[Index];
	AC2UPlayerProxy* Shooter = Proxies[Shot.Shooter];
	const double Time = ReplaySeconds(Shot.Tick);
	const bool bShowFlash = ReplaySeconds(CurrentTick) - Time <= AC2UCombatEffects::MuzzleVisualLifetime;
	// Historical surface marks need the sampled aim, without loading the old viewmodel.
	PosePlayer(Shot.Shooter, Shot.Tick, false, bShowFlash);
	const FVector Start = Shooter->GetMuzzleTransform(Shot.bSilenced).GetLocation();
	if (bShowFlash)
	{
		if (const TOptional<FTransform> Barrel = Shooter->GetVisualMuzzle(false, Shot.bSilenced))
		{
			CombatEffects->AddMuzzleFlash(Time, Barrel->GetLocation(), Barrel->GetUnitAxis(EAxis::X), Index, Shot.bSilenced, Shooter);
		}
	}
	if (bPlayAudio)
	{
		const APlayerController* Controller = GetWorld()->GetFirstPlayerController();
		CombatEffects->PlayShotAudio(Start, Shot.bSilenced, Index, Shot.Weapon,
			Controller && Controller->GetViewTarget() == Shooter, Time);
	}
	const FCollisionQueryParams Params(SCENE_QUERY_STAT(C2UReplayBullet), true, this);
	const FCollisionObjectQueryParams StaticWorld(ECC_WorldStatic);
	const auto Trace = [&](const FVector& Origin, const FVector& End, FHitResult& Hit)
	{
		return IsValid(Map) && GetWorld()->LineTraceSingleByObjectType(Hit, Origin, End, StaticWorld, Params)
			&& Hit.GetActor() == Map.Get();
	};
	if (!Shot.Impacts.IsEmpty())
	{
		for (int32 I = 0; I < Shot.Impacts.Num(); ++I)
		{
			const auto& Impact = Shot.Impacts[I];
			const double EndTime = ReplaySeconds(Impact.Key);
			FHitResult Surface;
			const FVector Direction = (Impact.Value - Start).GetSafeNormal();
			// Trace locally around the recorded endpoint, so a penetrated foreground wall cannot swallow the mark.
			const bool bSurface = !Direction.IsNearlyZero()
				&& Trace(Impact.Value - Direction * 24.0, Impact.Value + Direction * 12.0, Surface);
			CombatEffects->AddTracer(Time, EndTime, Start, Impact.Value, Index + I * 173);
			if (bSurface)
			{
				CombatEffects->AddImpact(EndTime, Surface.ImpactPoint, Surface.ImpactNormal, Index + I * 173);
			}
		}
		return;
	}

	// GOTV often omits impact events. Match a recorded hurt before making a cosmetic world trace.
	if (Proxies.IsValidIndex(Shot.Victim))
	{
		CombatEffects->AddTracer(Time, Time + 0.025, Start, HitPosition(Shot.Victim, Shot.HurtTick, Shot.HitGroup), Index);
		return;
	}
	// The recorded eye direction selects the fallback hit. Tracers still render from
	// the muzzle so a close wall isn't missed by an offset weapon origin.
	const FVector Eye = Shooter->PovCamera->GetComponentLocation();
	// The camera can have presentation recoil in the current POV. Both POV and world
	// replays of the same shot must use the same recorded eye angles for this fallback.
	const C2U::FPlayerSample Recorded = C2U::SamplePlayer(Scene->Players[Shot.Shooter], Shot.Tick);
	const FVector End = Eye + FRotator(Recorded.Pitch, Recorded.Yaw, 0.0).Vector() * 6500.0;
	FHitResult Surface;
	const bool bSurface = Trace(Eye, End, Surface);
	const FVector Destination = bSurface ? Surface.ImpactPoint : End;
	const double EndTime = Time + FMath::Clamp(FVector::Distance(Start, Destination) / 85000.0, 0.015, 0.075);
	CombatEffects->AddTracer(Time, EndTime, Start, Destination, Index);
	if (bSurface)
	{
		CombatEffects->AddImpact(EndTime, Destination, Surface.ImpactNormal, Index);
	}
}

void AC2UReplayActor::RegisterHit(int32 Index)
{
	const FHit& Hit = Hits[Index];
	const FVector Position = HitPosition(Hit.Victim, Hit.Tick, Hit.HitGroup);
	const bool bHasAttacker = Proxies.IsValidIndex(Hit.Attacker) && Hit.Attacker != Hit.Victim;
	const FVector Incoming = bHasAttacker
		? (Position - HitPosition(Hit.Attacker, Hit.Tick, TEXT("head"))).GetSafeNormal() : FVector::ZeroVector;
	// HitPosition estimates a point inside the body. Put the brief mist on the incoming side
	// instead of letting the victim occlude the entire burst. Do not change tracer endpoints.
	const FVector Out = -Incoming.GetSafeNormal2D();
	const double Offset = Hit.HitGroup == TEXT("head") || Hit.HitGroup == TEXT("neck") ? 12.0 : 22.0;
	const FVector Spray = Position + Out * Offset;
	const FVector Direction = (Out + FVector::UpVector * 0.32).GetSafeNormal();
	FCollisionQueryParams Params(SCENE_QUERY_STAT(C2UReplayBlood), true, this);
	for (const AC2UPlayerProxy* Proxy : Proxies)
	{
		Params.AddIgnoredActor(Proxy);
	}
	for (const FCorpse& Corpse : Corpses)
	{
		if (const AC2URagdoll* Body = Corpse.Actor.Get())
		{
			Params.AddIgnoredActor(Body);
		}
	}
	FHitResult Floor;
	const double Time = ReplaySeconds(Hit.Tick);
	if (GetWorld()->LineTraceSingleByChannel(Floor, Position, Position - FVector(0, 0, 360), ECC_Visibility, Params))
	{
		CombatEffects->AddBloodHit(Time, Spray, Direction, Floor.ImpactPoint, Floor.ImpactNormal, Index);
	}
	else
	{
		CombatEffects->AddBloodHit(Time, Spray, Direction, Index);
	}
}

void AC2UReplayActor::SetPlaying(bool bInPlaying)
{
	bPlaying = bInPlaying && !bScrubbing;
	if (!bPlaying && IsValid(CombatEffects))
	{
		CombatEffects->StopShotAudio();
	}
	for (const FCorpse& Corpse : Corpses)
	{
		if (AC2URagdoll* Body = Corpse.Actor.Get())
		{
			Body->SetReplayPaused(!bPlaying);
		}
	}
}

void AC2UReplayActor::ClearPresentation()
{
	for (FCorpse& Corpse : Corpses)
	{
		if (AC2URagdoll* Body = Corpse.Actor.Get())
		{
			Body->Destroy();
		}
		Corpse = FCorpse();
	}
	if (IsValid(CombatEffects))
	{
		CombatEffects->ClearEffects();
	}
	NextShot = 0;
	NextHit = 0;
}

void AC2UReplayActor::AdvancePresentation(double Tick, bool bSeek)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(C2U_AdvanceReplayPresentation);
	if (!Scene || !FMath::IsFinite(Tick))
	{
		return;
	}
	// [perf] section timing, logged when a frame is slow.
	double SectionStart = FPlatformTime::Seconds();
	TArray<TPair<const TCHAR*, double>, TInlineAllocator<12>> Sections;
	const auto Mark = [&](const TCHAR* Name)
	{
		const double Now = FPlatformTime::Seconds();
		Sections.Add({Name, (Now - SectionStart) * 1000.0});
		SectionStart = Now;
	};
	ON_SCOPE_EXIT
	{
		double Total = 0.0;
		for (const auto& Section : Sections) { Total += Section.Value; }
		if (Total > 100.0)
		{
			FString Line;
			for (const auto& Section : Sections) { Line += FString::Printf(TEXT(" %s=%.0f"), Section.Key, Section.Value); }
			UE_LOG(LogTemp, Log, TEXT("[perf] slow replay update %.0f ms:%s"), Total, *Line);
		}
	};
	const double PreviousTick = CurrentTick;
	CurrentTick = FMath::Clamp(Tick, static_cast<double>(Scene->Meta.FirstTick), static_cast<double>(Scene->Meta.LastTick));
	const int32 Round = Algo::UpperBound(RoundStarts, CurrentTick) - 1;
	const int32 RoundStart = RoundStarts[Round];
	const bool bRebuild = bSeek || RoundStart != LastRoundStart;
	LastRoundStart = RoundStart;
	if (IsValid(Map))
	{
		Map->SampleBreakables(CurrentTick);
	}
	Mark(TEXT("breakables"));
	if (bRebuild)
	{
		ClearPresentation();
		const double Earliest = FMath::Max<double>(RoundStart, CurrentTick - CombatHistory * Scene->Meta.TickRate);
		NextShot = Algo::LowerBoundBy(Shots, Earliest, &FShot::Tick);
		NextHit = Algo::LowerBoundBy(Hits, Earliest, &FHit::Tick);
	}
	if (!CombatEffects)
	{
		FActorSpawnParameters Params;
		Params.Owner = this;
		CombatEffects = GetWorld()->SpawnActor<AC2UCombatEffects>(Params);
		if (CombatEffects)
		{
			CombatEffects->LoadAreaFires(*Scene);
			CombatEffects->LoadPlantedBombs(*Scene);
		}
	}
	const bool bMixAudio = IsValid(CombatEffects) && CombatEffects->IsOfflineAudioMixActive();
	const double AudioPreviousTick = bCaptureAudioFirstFrame ? PreviousTick - 1.e-6 : PreviousTick;
	if (CombatEffects)
	{
		while (Shots.IsValidIndex(NextShot) && Shots[NextShot].Tick <= CurrentTick)
		{
			const bool bPlayAudio = bPlaying && !bSeek && (!bRebuild || bMixAudio)
				&& (bMixAudio || GetWorld()->AllowAudioPlayback()) && Shots[NextShot].Tick > AudioPreviousTick;
			RegisterShot(NextShot++, bPlayAudio);
		}
		while (Hits.IsValidIndex(NextHit) && Hits[NextHit].Tick <= CurrentTick)
		{
			RegisterHit(NextHit++);
		}
	}
	Mark(TEXT("combat"));
	AdvanceReplayAudio(AudioPreviousTick, bSeek, RoundStart);
	Mark(TEXT("audio"));
	const double EarliestDeath = FMath::Max<double>(RoundStart, CurrentTick - CorpseLifetime * Scene->Meta.TickRate);
	const int32 FirstDeath = Algo::LowerBoundBy(Deaths, bRebuild ? EarliestDeath : FMath::Max(EarliestDeath, PreviousTick), &FDeath::Tick);
	for (int32 I = FirstDeath; Deaths.IsValidIndex(I) && Deaths[I].Tick <= CurrentTick; ++I)
	{
		const FDeath& Death = Deaths[I];
		if ((!bRebuild && Death.Tick <= PreviousTick) || Death.RoundStart != RoundStart || Death.RespawnTick <= CurrentTick)
		{
			continue;
		}
		PosePlayer(Death.Victim, Death.Tick, true);
		AC2UPlayerProxy* Victim = Proxies[Death.Victim];
		const TArray<FC2UPlayerRagdollPart>& Parts = Victim->GetRagdollParts();
		const FVector Velocity = ToVector(C2U::SamplePlayer(Scene->Players[Death.Victim], Death.Tick - 1.0).Velocity);
		const FVector Direction = Proxies.IsValidIndex(Death.Attacker) && Death.Attacker != Death.Victim
			? (Victim->GetActorLocation() + FVector(0, 0, 110) - HitPosition(Death.Attacker, Death.Tick, TEXT("head"))).GetSafeNormal()
			: FVector::ZeroVector;
		if (AC2URagdoll* Previous = Corpses[Death.Victim].Actor.Get())
		{
			Previous->Destroy();
		}
		FActorSpawnParameters Params;
		Params.Owner = this;
		AC2URagdoll* Body = GetWorld()->SpawnActor<AC2URagdoll>(Params);
		const double Age = (CurrentTick - Death.Tick) / Scene->Meta.TickRate;
		if (Body && Body->Initialize(Parts, Velocity, Direction, CorpseLifetime, bRebuild ? Age : 0.0))
		{
			// Interactive deaths reuse the alive model without a cold import on the kill frame.
			Body->SetAgentAppearance(Players[Death.Victim].AgentPath,
				GetWorld()->GetFirstPlayerController<AC2UPlayerController>() && !AC2UGameMode::IsRecordingProcess());
			Body->SetReplayPaused(!bPlaying);
			Corpses[Death.Victim] = {Body, Death.Tick, Death.RespawnTick};
		}
		else if (Body)
		{
			Body->Destroy();
		}
	}
	Mark(TEXT("deaths"));
	for (int32 Index = 0; Index < Proxies.Num(); ++Index)
	{
		PosePlayer(Index, CurrentTick);
		FCorpse& Corpse = Corpses[Index];
		if (AC2URagdoll* Body = Corpse.Actor.Get())
		{
			if (CurrentTick >= Corpse.RespawnTick)
			{
				Body->Destroy();
				Corpse = FCorpse();
			}
			else
			{
				Body->SetReplayAge((CurrentTick - Corpse.DeathTick) / Scene->Meta.TickRate);
			}
		}
	}
	if (IsValid(CombatEffects))
	{
		SampleCombatView();
		const bool bAdvanceBombAudio = !bSeek && (!bRebuild || bMixAudio) && bPlaying
			&& CurrentTick > AudioPreviousTick && (bMixAudio || GetWorld()->AllowAudioPlayback());
		CombatEffects->EvaluatePlantedBomb(ReplaySeconds(CurrentTick),
			bAdvanceBombAudio ? TOptional<double>(ReplaySeconds(AudioPreviousTick)) : TOptional<double>());
	}
	Mark(TEXT("players"));
	UpdateSpectatorCamera();
	if (bMixAudio)
	{
		CombatEffects->AdvanceOfflineAudioMix(ReplaySeconds(CurrentTick), CaptureAudioListener());
		bCaptureAudioFirstFrame = false;
	}
	Mark(TEXT("view"));
	C2U::UpdateReplaySmoke(*this, *Scene, CurrentTick);
	Mark(TEXT("smoke"));
}


