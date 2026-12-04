// Keys for the standalone viewer (AC2UGameMode):
//
//   WASD + mouse   fly          E / Q        up / down       Shift   fly faster
//   K (or P)       pause / play  J / L       back / ahead 5 s (hold to scrub)
//   [ / ]          slower / faster playback
//   1..9, 0        first-person view of player 1..10        F       free camera
//   Left / Right   cycle living players or skip the death camera
//   T / G          time of day +/- 15 min (hold to scrub)   V       clouds on/off
//   H              shortcut card (Chinese, drawn by SC2UViewerPanel)
//   Tab (or M)     pointer + settings panel (content, time of day, lights, weather, quality)

#pragma once

#include "CoreMinimal.h"
#include "GameFramework/PlayerController.h"
#include "C2UPlayerController.generated.h"

class AC2UPlayerProxy;
class AC2UReplayActor;
class AC2USkyActor;

UCLASS()
class C2URUNTIME_API AC2UPlayerController : public APlayerController
{
	GENERATED_BODY()

public:
	virtual void PlayerTick(float DeltaTime) override;
	using APlayerController::InputKey;
	virtual bool InputKey(const FInputKeyEventArgs& Params) override;

	AC2UReplayActor* Replay() const;
	AC2USkyActor* Sky() const;

	// Pointer out and settings panel shown (Tab / M).
	bool IsPanelOpen() const { return bPanelInput; }
	// Shortcut card (H).
	bool IsHelpVisible() const { return bShowHelp; }

protected:
	virtual void SetupInputComponent() override;
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type Reason) override;

private:
	class FSpectatorInputProcessor;
	TSharedPtr<FSpectatorInputProcessor> SpectatorInputProcessor;

	void Bind(const FKey& Key, TFunction<void()> Action, bool bRepeat = false);
	bool HandleSpectatorInput(int32 Direction, bool bPressed);
	void SetPanelInput(bool bUsePanel);

	void Seek(double Seconds);
	void ViewPlayer(int32 Index);
	void FreeCamera();
	void SetFlySpeed(bool bFast);

	void ClearInspectPreview(AC2UPlayerProxy* Previous);

	double InspectPreviewTime = -1.0;
	double InspectPreviewTick = 0.0;
	bool bShowHelp = false;
	bool bPanelInput = false;
	FString UiShotPath;
	double UiShotTime = 0.0;
	bool bUiShotRequested = false;
	// -C2UStart=<seconds> / -C2UPov=<slot from 1>: jump there once the replay is loaded
	// (the same arguments as a clip export, to compare the viewer with an exported frame).
	double PendingStartSeconds = -1.0;
	int32 PendingPov = 0;
	TSharedPtr<class SWidget> Panel;
};
