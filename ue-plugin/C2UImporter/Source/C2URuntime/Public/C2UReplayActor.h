// Plays back a .c2u scene: spawns one proxy per player and moves them every frame.
//
// Works the same in the editor (PIE) and in a packaged build, which is what the
// standalone renderer ships. Drop one into a level, set SceneFile, press Play.

#pragma once

#include "CoreMinimal.h"
#include "C2UClipSpeedRamp.h"
#include "Engine/EngineTypes.h"
#include "GameFramework/Actor.h"
#include "C2USceneData.h"
#include "C2UReplayActor.generated.h"

class ACameraActor;
class APlayerController;
class AC2UMapActor;
class AC2UPlayerProxy;
class AC2URagdoll;
class AC2UCombatEffects;
class UC2UAgentModel;
struct FC2UReplayAudioTimeline;

UCLASS()
class C2URUNTIME_API AC2UReplayActor : public AActor
{
	GENERATED_BODY()

public:
	AC2UReplayActor();

	// .c2u file written by `c2u convert`.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "C2U", meta = (FilePathFilter = "C2U scene (*.c2u)|*.c2u"))
	FFilePath SceneFile;

	// 1 = real time.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "C2U", meta = (ClampMin = "0.0"))
	float PlaybackRate = 1.f;

	// Load SceneFile and start playing on BeginPlay.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "C2U")
	bool bAutoPlay = true;

	// Load the scene's map on BeginPlay (exported beforehand with `c2u map <name>`).
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "C2U")
	bool bLoadMap = true;

	// Spawn C2U's own sky / time of day on BeginPlay, unless the level already has an AC2USkyActor.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "C2U")
	bool bSpawnSky = true;

	// Map glTF to load. Empty = the default export location for the scene's map.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "C2U", meta = (FilePathFilter = "glTF (*.gltf;*.glb)|*.gltf;*.glb"))
	FFilePath MapFile;

	// Player whose first-person camera the local player looks through (-1 = keep the normal camera).
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "C2U", meta = (ClampMin = "-1"))
	int32 ViewPlayerIndex = 0;

	// Loads a scene and spawns one proxy per player, replacing any loaded scene.
	UFUNCTION(BlueprintCallable, Category = "C2U")
	bool LoadScene(const FString& Path, FString& OutError);
	bool LoadSceneDeferred(const FString& Path, FString& OutError, double StartSeconds, int32 CaptureSlot);

	// Spawns a map actor and loads the loaded scene's map into it (MapFile, or the default export path).
	UFUNCTION(BlueprintCallable, Category = "C2U")
	AC2UMapActor* LoadMapForScene(bool bBuildCollision, FString& OutError, bool bUseSwitchMemoryBudget = false);

	// Jumps to a (fractional) demo tick and updates every proxy.
	UFUNCTION(BlueprintCallable, Category = "C2U")
	void SetPlaybackTick(double Tick);

	// While the timeline is dragged, seeks only re-pose the players: new weapon skins (a model
	// import each, hundreds of MB) wait until the drag ends, then load once at the final tick.
	void SetScrubbing(bool bInScrubbing);
	bool IsScrubbing() const { return bScrubbing; }

	// Advance an offline capture without rebuilding the effect history on every frame.
	void AdvanceCaptureTick(double Tick) { AdvancePresentation(Tick, Tick < CurrentTick); }
	bool BeginCaptureAudio(const FString& Path, double Duration, FString& Error, TOptional<FC2UClipSpeedRamp> SpeedRamp = {}, double OutputDuration = 0.0);
	bool FinishCaptureAudio(FString& Error);
	void SetCaptureViewPlayer(AC2UPlayerProxy* Player);

	UFUNCTION(BlueprintCallable, Category = "C2U")
	void SetPlaying(bool bInPlaying);

	UFUNCTION(BlueprintPure, Category = "C2U")
	bool IsPlaying() const { return bPlaying; }

	// Look through player Index's first-person camera (on the first local player controller).
	// Returns false if there is no such player.
	UFUNCTION(BlueprintCallable, Category = "C2U")
	bool ViewPlayer(int32 Index);
	void RequestPovRefresh(const AC2UPlayerProxy* Player);

	// Resolves a player POV or death close-up. A free camera has no associated player.
	int32 GetSpectatorPlayerIndex(const AActor* ViewTarget) const;
	bool CanSpectate(int32 Index) const;
	int32 FindSpectatorTarget(int32 Start, int32 Direction, bool bPreferTeam) const;
	// Switch to the next living player, or dismiss the active death close-up.
	bool CycleSpectator(int32 Direction);

	UFUNCTION(BlueprintPure, Category = "C2U")
	AC2UMapActor* GetMap() const { return Map; }

	UFUNCTION(BlueprintPure, Category = "C2U")
	double GetPlaybackTick() const { return CurrentTick; }

	// One per scene player, in the same order as FScene::Players.
	UFUNCTION(BlueprintPure, Category = "C2U")
	TArray<AC2UPlayerProxy*> GetProxies() const;

	const C2U::FScene* GetScene() const { return Scene.Get(); }

	virtual void Tick(float DeltaSeconds) override;

protected:
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;

private:
	struct FMotionSample
	{
		double GaitCycles = 0.0; // step cycles accumulated on the ground (see AC2UPlayerProxy::GaitCyclesPerCm)
		double ViewBobPhase = 0.0;
		float ViewLean = 0.f;
		float ViewTravel = 0.f; // speed blend with a replay-time rise and release
		int32 Landing = INDEX_NONE;
		int32 AirStart = INDEX_NONE;
		int32 TurnStart = INDEX_NONE;
		float TurnDegrees = 0.f;
		float PlantedYaw = 0.f;
	};
	struct FWeaponAppearance
	{
		int32 Weapon = INDEX_NONE;
		uint32 PaintKit = 0;
		uint32 WearBits = 0;
		uint32 Seed = 0;
		bool operator==(const FWeaponAppearance& Other) const
		{
			return Weapon == Other.Weapon && PaintKit == Other.PaintKit && WearBits == Other.WearBits && Seed == Other.Seed;
		}
	};
	struct FUtilityThrow
	{
		int32 Tick;
		FName Weapon;
	};
	struct FPlayerPresentation
	{
		TOptional<FWeaponAppearance> AppliedWeapon;
		TArray<FMotionSample> Motion;
		TArray<int32> Shots;
		TArray<int32> KnifeSwings;
		TArray<FUtilityThrow> UtilityThrows;
		TArray<TPair<int32, int32>> Plants;
		TArray<int32> Reloads;
		TArray<int32> Inspects;
		TArray<int32> WeaponChanges;
		TWeakObjectPtr<UC2UAgentModel> Agent;
		FString AgentPath;
		bool bUsingAgent = false;
	};
	struct FShot
	{
		int32 Tick = 0;
		int32 Shooter = INDEX_NONE;
		bool bSilenced = false;
		FString Weapon;
		TArray<TPair<int32, FVector>> Impacts;
		int32 Victim = INDEX_NONE;
		int32 HurtTick = INDEX_NONE;
		FString HitGroup;
	};
	struct FHit
	{
		int32 Tick = 0;
		int32 Victim = INDEX_NONE;
		int32 Attacker = INDEX_NONE;
		FString HitGroup;
	};
	struct FDeath
	{
		int32 Tick = 0;
		int32 Victim = INDEX_NONE;
		int32 Attacker = INDEX_NONE;
		int32 RoundStart = 0;
		int32 RespawnTick = MAX_int32;
	};

	void DestroyProxies();
	void ApplyViewTarget();
	void UpdateSpectatorCamera();
	void SwitchSpectatorAfterDeath(APlayerController& Controller, int32 Victim, int32 Direction, const FTransform& Eye);
	void IndexPresentation();
	void LoadAgentManifest(const FString& Path, const FString& MapName);
	void ApplyAgent(int32 Index, const C2U::FPlayerSample& Sample, double GaitCycles, double Tick, double DrawAge, double ReloadAge, bool bReloadInterrupted, FName DrawWeaponSet, const FMotionSample& Motion, bool bPoseFirstPerson, double ThrowAge, FName ThrowWeaponSet);
	void ClearAgent(int32 Index);
	void AdvancePresentation(double Tick, bool bSeek);
	FTransform CaptureAudioListener() const;
	void PosePlayer(int32 Index, double Tick, bool bBeforeDeath = false, bool bPoseAppearance = true);
	void RegisterShot(int32 Index, bool bPlayAudio);
	void IndexReplayAudio();
	void AdvanceReplayAudio(double PreviousTick, bool bSeek, int32 RoundStart);
	const AActor* ReplayAudioView() const;
	void UpdateReplayAudioView();
	void RegisterHit(int32 Index);
	void ClearPresentation();
	void SampleCombatView();
	FVector HitPosition(int32 PlayerIndex, int32 Tick, const FString& Group) const;
	double ReplaySeconds(double Tick) const;

	TMap<uint32, FString> AgentsById;
	TMap<FString, FString> AgentsByPath;
	TMap<FString, FString> AgentsByGlove;
	TArray<FPlayerPresentation> Players;
	TArray<FString> WeaponNames;
	TArray<FName> DrawWeaponSets;
	TArray<FShot> Shots;
	TArray<FHit> Hits;
	TArray<FDeath> Deaths;
	TArray<int32> RoundStarts;
	struct FCorpse
	{
		TWeakObjectPtr<AC2URagdoll> Actor;
		int32 DeathTick = 0;
		int32 RespawnTick = MAX_int32;
	};
	TArray<FCorpse> Corpses;
	// Defined privately so the audio timeline can evolve without exposing cue types.
	TSharedPtr<FC2UReplayAudioTimeline> ReplayAudio;
	int32 NextShot = 0;
	int32 NextHit = 0;
	int32 LastRoundStart = MIN_int32;

	UPROPERTY(Transient)
	TObjectPtr<AC2UCombatEffects> CombatEffects;
	bool bCaptureAudioFirstFrame = false;

	TSharedPtr<C2U::FScene> Scene;

	UPROPERTY(Transient)
	TArray<TObjectPtr<AC2UPlayerProxy>> Proxies;

	UPROPERTY(Transient)
	TObjectPtr<AC2UMapActor> Map;

	TWeakObjectPtr<AC2UPlayerProxy> CaptureViewPlayer;
	TWeakObjectPtr<ACameraActor> DeathCamera;
	int32 DeathCameraVictim = INDEX_NONE;
	double CurrentTick = 0.0;
	bool bPlaying = false;
	bool bScrubbing = false;
	TWeakObjectPtr<const AC2UPlayerProxy> PendingPovRefresh;
	// Memory guard (Tick): runtime model imports leave GBs of uncompressed textures behind,
	// which the engine's 60 s GC frees too late. See StewardMemory.
	void StewardMemory();
	double NextMemoryCheck = 0.0;
	uint64 CommitAfterCleanup = 0;
	int32 CleanupPasses = 0;
};
