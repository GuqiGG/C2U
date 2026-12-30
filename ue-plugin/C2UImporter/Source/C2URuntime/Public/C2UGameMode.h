// Standalone viewer. Pass -C2UScene=<scene.c2u> or import a local demo from Slate.
#pragma once

#include "CoreMinimal.h"
#include "GameFramework/GameModeBase.h"
#include "HAL/PlatformProcess.h"
#include "C2UClipSpeedRamp.h"
#include "C2UGameMode.generated.h"

class AC2UMapActor;
class AC2UReplayActor;
class AC2USkyActor;

struct FC2UClipExportSettings
{
	FIntPoint Resolution = FIntPoint(1920, 1080);
	int32 Fps = 30;
	int32 BitrateMbps = 0; // 0 uses the existing CRF 18 encode.
	bool bStylized = false;
};

UCLASS()
class C2URUNTIME_API AC2UGameMode : public AGameModeBase
{
	GENERATED_BODY()

public:
	AC2UGameMode();
	virtual void StartPlay() override;
	virtual void Tick(float DeltaSeconds) override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;

	AC2UReplayActor* GetReplay() const { return Replay; }
	AC2USkyActor* GetSky() const { return Sky; }
	AC2UMapActor* GetMap() const;

	void ImportDemo(const FString& Path);
	void RefreshMaps();
	void SelectMap(const FString& Name);
	bool IsImportBusy() const { return ImportJob != EImportJob::None || IsClipRenderBusy(); }
	const TArray<FString>& GetAvailableMaps() const { return AvailableMaps; }
	const FString& GetActiveMapName() const { return ActiveMapName; }
	const FString& GetImportStatus() const { return ImportStatus; }
	void GetRoundTime(int32& OutNumber, double& OutSeconds) const;
	void SeekRound(int32 Direction);

	// The range uses absolute demo ticks; ViewedPlayer is a zero-based POV slot.
	void RenderClip(double StartTick, double EndTick, int32 ViewedPlayer, const FC2UClipExportSettings& Settings = FC2UClipExportSettings());
	const FString& GetClipRenderStatus() const { return ClipRenderStatus; }
	TOptional<float> GetClipProgress() const { return ClipProgress; }
	// The latest frame the clip exporter finished, for the export overlay (null before the first).
	class UTexture2D* GetClipPreview() const { return ClipPreview; }
	bool IsClipRenderBusy() const { return !ClipScenePath.IsEmpty(); }

	bool IsLumenEnabled() const;
	void SetLumenEnabled(bool bEnabled);
	bool SupportsLiveHWRT() const;
	bool IsHWRTRequested() const;
	bool IsHWRTActive() const;
	void SetHWRTRequested(bool bEnabled);
	FText GetHWRTStatus() const;
	bool IsHitLightingEnabled() const;
	void SetHitLightingEnabled(bool bEnabled);
	bool AreMapLightsEnabled() const { return bMapLightsEnabled; }
	void SetMapLightsEnabled(bool bEnabled);
	void SetMapLightScale(float Scale);
	float GetMapLightScale() const { return MapLightScale; }
	// Night brightness floor (AC2USkyActor::NightLift), saved with the viewer settings.
	float GetNightLift() const;
	void SetNightLift(float Lift);
	bool AreWaxyWetReflectionsEnabled() const { return bWaxyWetReflectionsEnabled; }
	void SetWaxyWetReflectionsEnabled(bool bEnabled);
	bool IsReplayXRayEnabled() const { return bReplayXRayEnabled; }
	void SetReplayXRayEnabled(bool bEnabled);

	// Shown by the player controller for startup failures only.
	FString StartupError;

	// -C2URecord=<frames dir>: this process is a clip exporter. It renders the viewer itself
	// (same lighting, effects and HUD as on screen, without the viewer controls) at a fixed
	// 1/FPS s step and saves every frame as frames-dir/frame-%06d.jpg, then quits.
	// With -C2UStart=<s> -C2USeconds=<s> -C2UPov=<slot from 1> [-C2UFps=<fps>] [-C2UProgress=<file>].
	static bool IsRecordingProcess();
	float GetRecordedMotionBlurScale() const;

private:
#if WITH_DEV_AUTOMATION_TESTS
	friend class FC2UMapSwitchTest;
#endif
	enum class EImportJob : uint8 { None, Locate, Convert, ReadDemoMap, Map, Agents, Weapons, Locomotion };
	struct FRound
	{
		int32 Start = 0;
		TOptional<int32> Live;
		TOptional<int32> End;
	};

	bool StartCli(EImportJob Job, const FString& Arguments, const TCHAR* Status);
	void CompleteCli(int32 ExitCode);
	void DrainCli();
	void CloseCli();
	void FinishImport(const FString& Status);
	void QueueContentSwitch();
	void CompleteContentSwitch();
	void ReleaseActiveContent();
	void StartClipRender();
	void FinishClipRender();
	bool OpenReplay(const FString& ScenePath, const FString& MapPath, bool bRequireMap, FString& OutError, bool bUseSwitchMemoryBudget = false);
	bool OpenSelectedMap(FString& OutError);
	void IndexRounds();
	int32 FindCurrentRound() const;
	void PlaceFreeCamera(const FVector& From, const FRotator& Look) const;

	UPROPERTY(Transient)
	TObjectPtr<AC2UReplayActor> Replay;
	UPROPERTY(Transient)
	TObjectPtr<AC2USkyActor> Sky;
	UPROPERTY(Transient)
	TObjectPtr<AC2UMapActor> PreviewMap;

	TArray<FRound> Rounds;
	TArray<FString> AvailableMaps;
	FString ActiveMapName;
	FString ActiveScenePath;
	FString ImportStatus;
	FString ClipRenderStatus;
	TOptional<float> ClipProgress;
	double NextClipProgressRead = 0.0;
	void UpdateClipPreview(int32 FramesDone);

	// Recording (-C2URecord); see IsRecordingProcess.
	enum class ERecordState : uint8 { Off, WaitReplay, Warmup, Record, Finish };
	void TickRecording();
	void OnRecordShot(int32 Width, int32 Height, const TArray<FColor>& Pixels);
	void PublishRecordProgress(int32 FramesDone) const;
	ERecordState RecordState = ERecordState::Off;
	FString RecordDir;
	FString RecordProgressPath;
	double RecordStart = 0.0;
	double RecordSeconds = 0.0;
	int32 RecordPov = 0;
	int32 RecordFps = FC2UClipExportSettings().Fps;
	FIntPoint RecordResolution = FIntPoint::ZeroValue;
	double RecordStartTick = 0.0;
	double RecordSourceDuration = 0.0;
	bool bRecordStylized = false;
	FC2UClipSpeedRamp RecordSpeedRamp;
	TArray<double> RecordKillFlashes;
	int32 RecordFrameCount = 0;
	int32 RecordRequested = 0;
	int32 RecordCaptured = 0;
	int32 RecordWarmupFrames = 0;
	TSharedPtr<TAtomic<int32>, ESPMode::ThreadSafe> RecordWrites;
	TSharedPtr<TAtomic<bool>, ESPMode::ThreadSafe> RecordWriteFailed;
	FDelegateHandle RecordShotHandle;
	UPROPERTY(Transient)
	TObjectPtr<class UTexture2D> ClipPreview;
	FString ClipFramesDir;
	int32 ClipPreviewFrame = INDEX_NONE;
	double NextClipPreview = 0.0;
	FString ClipScenePath;
	FString ClipMapPath;
	FString ClipOutput;
	FString ClipArguments;
	FString ClipPowerShell;
	FProcHandle ClipProcess;
	FDelegateHandle ClipFrameHandle;
	double ClipRestoreTick = 0.0;
	float ClipRestoreRate = 1.f;
	int32 ClipRestorePlayer = INDEX_NONE;
	bool bClipRestorePlaying = false;
	bool bClipRestoreReducedTextures = false;
	FVector ClipRestoreCameraLocation = FVector::ZeroVector;
	FRotator ClipRestoreCameraRotation = FRotator::ZeroRotator;
	FString PendingDemo;
	FString PendingScene;
	FString PendingMap;
	FString PendingMapPath;
	FString AssetWarning;
	EImportJob ImportJob = EImportJob::None;
	FDelegateHandle ContentSwitchHandle;
	FProcHandle CliProcess;
	void* CliRead = nullptr;
	void* CliWrite = nullptr;
	void* CliErrorRead = nullptr;
	void* CliErrorWrite = nullptr;
	TArray<uint8> CliOutput;
	TArray<uint8> CliErrors;
	bool bHWRTRequested = false;
	bool bMapLightsEnabled = true;
	bool bWaxyWetReflectionsEnabled = false;
	bool bReplayXRayEnabled = false;
	UPROPERTY(Transient)
	TObjectPtr<class UPostProcessComponent> ReplayXRayPostProcess;
	float MapLightScale = 1.f;
};
