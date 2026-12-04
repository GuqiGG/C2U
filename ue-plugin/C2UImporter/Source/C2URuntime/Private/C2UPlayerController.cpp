#include "C2UPlayerController.h"
#include "UnrealClient.h"
#include "Misc/Parse.h"
#include "Misc/CommandLine.h"

#include "C2UGameMode.h"
#include "C2UPlayerProxy.h"
#include "C2UReplayActor.h"
#include "C2USceneFile.h"
#include "C2USkyActor.h"
#include "C2UViewerPanel.h"
#include "Components/InputComponent.h"
#include "Engine/Console.h"
#include "Engine/Engine.h"
#include "Engine/GameViewportClient.h"
#include "Engine/LocalPlayer.h"
#include "Engine/World.h"
#include "Framework/Application/IInputProcessor.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Application/SlateUser.h"
#include "GameFramework/FloatingPawnMovement.h"
#include "GameFramework/InputSettings.h"
#include "GameFramework/Pawn.h"
#include "Input/Events.h"
#include "InputCoreTypes.h"
#include "InputKeyEventArgs.h"
#include "Misc/App.h"
#include "RenderTimer.h"
#include "Widgets/SViewport.h"

namespace
{
int32 SpectatorDirection(const FKey& Key)
{
	if (Key == EKeys::Left) { return -1; }
	if (Key == EKeys::Right) { return 1; }
	return 0;
}
}

class AC2UPlayerController::FSpectatorInputProcessor final : public IInputProcessor
{
public:
	explicit FSpectatorInputProcessor(AC2UPlayerController* InController) : Controller(InController) {}

	void Tick(float, FSlateApplication&, TSharedRef<ICursor>) override {}

	bool HandleKeyDownEvent(FSlateApplication&, const FKeyEvent& Event) override
	{
		const int32 Direction = SpectatorDirection(Event.GetKey());
		const AC2UPlayerController* PC = Controller.Get();
		const ULocalPlayer* LocalPlayer = PC ? PC->GetLocalPlayer() : nullptr;
		if (Direction == 0 || !LocalPlayer)
		{
			return false;
		}

		// Take the arrows before Slate navigation, but only when this player's game viewport owns focus.
		UGameViewportClient* Viewport = LocalPlayer->ViewportClient;
		if (!Viewport || Viewport->IgnoreInput() || (Viewport->ViewportConsole && Viewport->ViewportConsole->ConsoleActive()))
		{
			return false;
		}
		const TSharedPtr<const FSlateUser> User = LocalPlayer->GetSlateUser();
		const TSharedPtr<SViewport> Widget = Viewport->GetGameViewportWidget();
		if (!User || !Widget || static_cast<uint32>(User->GetUserIndex()) != Event.GetUserIndex())
		{
			return false;
		}
		const int32 UserIndex = User->GetUserIndex();
		if (!Widget->HasUserFocus(UserIndex).IsSet() && !Widget->HasUserFocusedDescendants(UserIndex))
		{
			return false;
		}
		return Controller->HandleSpectatorInput(Direction, !Event.IsRepeat());
	}

private:
	TWeakObjectPtr<AC2UPlayerController> Controller;
};

void AC2UPlayerController::Bind(const FKey& Key, TFunction<void()> Action, bool bRepeat)
{
	for (const EInputEvent Event : {IE_Pressed, IE_Repeat})
	{
		if (Event == IE_Repeat && !bRepeat)
		{
			continue;
		}
		FInputKeyBinding Binding(FInputChord(Key), Event);
		Binding.KeyDelegate.GetDelegateForManualSet().BindLambda(Action);
		InputComponent->KeyBindings.Add(Binding);
	}
}

void AC2UPlayerController::SetupInputComponent()
{
	Super::SetupInputComponent();

	// Keep playback on the video-player J/K/L layout while the pawn handles movement.
	Bind(EKeys::K, [this] { if (AC2UReplayActor* R = Replay()) R->SetPlaying(!R->IsPlaying()); });
	Bind(EKeys::P, [this] { if (AC2UReplayActor* R = Replay()) R->SetPlaying(!R->IsPlaying()); });
	Bind(EKeys::J, [this] { Seek(-5.0); }, true);
	Bind(EKeys::L, [this] { Seek(5.0); }, true);
	Bind(EKeys::RightBracket, [this] { if (AC2UReplayActor* R = Replay()) R->PlaybackRate = FMath::Min(R->PlaybackRate * 2.f, 16.f); });
	Bind(EKeys::LeftBracket, [this] { if (AC2UReplayActor* R = Replay()) R->PlaybackRate = FMath::Max(R->PlaybackRate * 0.5f, 1.f / 16.f); });

	const FKey Digits[] = {EKeys::One, EKeys::Two, EKeys::Three, EKeys::Four, EKeys::Five,
		EKeys::Six, EKeys::Seven, EKeys::Eight, EKeys::Nine, EKeys::Zero};
	for (int32 I = 0; I < UE_ARRAY_COUNT(Digits); ++I)
	{
		Bind(Digits[I], [this, I] { ViewPlayer(I); });
	}
	Bind(EKeys::F, [this] { FreeCamera(); });
	Bind(EKeys::I, [this]
	{
		AC2UReplayActor* R = Replay();
		AC2UPlayerProxy* Proxy = Cast<AC2UPlayerProxy>(GetViewTarget());
		if (R && Proxy && !Proxy->IsHidden() && Proxy->InspectDuration() > 0.0)
		{
			R->SetPlaying(false);
			InspectPreviewTime = 0.0;
			InspectPreviewTick = R->GetPlaybackTick();
		}
	});

	Bind(EKeys::T, [this] { if (AC2USkyActor* S = Sky()) S->SetTimeOfDay(S->TimeOfDay + 0.25f); }, true);
	Bind(EKeys::G, [this] { if (AC2USkyActor* S = Sky()) S->SetTimeOfDay(S->TimeOfDay - 0.25f); }, true);
	Bind(EKeys::U, [this] { if (AC2USkyActor* S = Sky()) { S->SetStormEnabled(!S->IsStormEnabled()); } });
	Bind(EKeys::V, [this] { if (AC2USkyActor* S = Sky()) { S->bClouds = !S->bClouds; S->UpdateSky(); } });
	Bind(EKeys::H, [this] { bShowHelp = !bShowHelp; });
	Bind(EKeys::Tab, [this] { SetPanelInput(!bPanelInput); });
	Bind(EKeys::M, [this] { SetPanelInput(!bPanelInput); });

	// Hold Shift to fly faster.
	FInputKeyBinding FastOn(FInputChord(EKeys::LeftShift), IE_Pressed);
	FastOn.KeyDelegate.GetDelegateForManualSet().BindLambda([this] { SetFlySpeed(true); });
	InputComponent->KeyBindings.Add(FastOn);
	FInputKeyBinding FastOff(FInputChord(EKeys::LeftShift), IE_Released);
	FastOff.KeyDelegate.GetDelegateForManualSet().BindLambda([this] { SetFlySpeed(false); });
	InputComponent->KeyBindings.Add(FastOff);
}

bool AC2UPlayerController::InputKey(const FInputKeyEventArgs& Params)
{
	const int32 Direction = SpectatorDirection(Params.Key);
	if (Direction != 0 && (Params.Event == IE_Pressed || Params.Event == IE_Repeat)
		&& (!GetDefault<UInputSettings>()->bFilterInputByPlatformUser || Params.GetPlatformUser() == GetPlatformUserId())
		&& HandleSpectatorInput(Direction, Params.Event == IE_Pressed))
	{
		// Viewport-delivered arrows must not enter PlayerInput, where the pawn binds them to yaw.
		return true;
	}
	return Super::InputKey(Params);
}

void AC2UPlayerController::BeginPlay()
{
	Super::BeginPlay();
	if (IsLocalController() && FSlateApplication::IsInitialized())
	{
		// A clip recording shows the HUD only: no panel, playback bar, status chip or input.
		UGameViewportClient* Viewport = AC2UGameMode::IsRecordingProcess() ? nullptr : GetWorld()->GetGameViewport();
		if (Viewport)
		{
			Panel = SNew(SC2UViewerPanel).Controller(this);
			Viewport->AddViewportWidgetContent(Panel.ToSharedRef(), 10);
			SpectatorInputProcessor = MakeShared<FSpectatorInputProcessor>(this);
			FSlateApplication::Get().RegisterInputPreProcessor(SpectatorInputProcessor);
		}
		// The viewer has its own UI; engine debug text (red warnings, stat lines) would sit on top of it.
		if (GEngine)
		{
			GEngine->bEnableOnScreenDebugMessages = false;
			GEngine->Exec(GetWorld(), TEXT("DisableAllScreenMessages")); // renderer warnings (VSM, Lumen)
		}
		// UI checks: -C2UPanel opens the settings panel, -C2UHelp the shortcut card, and
		// -C2UShot=<png> [-C2UShotDelay=<s>] saves the window with its UI, then quits.
		bShowHelp = FParse::Param(FCommandLine::Get(), TEXT("C2UHelp"));
		if (FParse::Param(FCommandLine::Get(), TEXT("C2UPanel")))
		{
			SetPanelInput(true);
		}
		if (!AC2UGameMode::IsRecordingProcess()) // a recording seeks and picks the POV itself
		{
			FParse::Value(FCommandLine::Get(), TEXT("C2UStart="), PendingStartSeconds);
			FParse::Value(FCommandLine::Get(), TEXT("C2UPov="), PendingPov);
		}
		if (FParse::Value(FCommandLine::Get(), TEXT("C2UShot="), UiShotPath) && !UiShotPath.IsEmpty())
		{
			float Delay = 45.f;
			FParse::Value(FCommandLine::Get(), TEXT("C2UShotDelay="), Delay);
			UiShotTime = FPlatformTime::Seconds() + Delay;
		}
	}
}

void AC2UPlayerController::EndPlay(const EEndPlayReason::Type Reason)
{
	if (SpectatorInputProcessor && FSlateApplication::IsInitialized())
	{
		FSlateApplication::Get().UnregisterInputPreProcessor(SpectatorInputProcessor);
	}
	SpectatorInputProcessor.Reset();
	if (UGameViewportClient* Viewport = GetWorld()->GetGameViewport(); Viewport && Panel)
	{
		Viewport->RemoveViewportWidgetContent(Panel.ToSharedRef());
	}
	Panel.Reset();
	Super::EndPlay(Reason);
}

void AC2UPlayerController::SetPanelInput(bool bUsePanel)
{
	// With the pointer the panel takes clicks and drags; keys keep working either way.
	bPanelInput = bUsePanel;
	SetShowMouseCursor(bUsePanel);
	if (bUsePanel)
	{
		FInputModeGameAndUI Mode;
		Mode.SetLockMouseToViewportBehavior(EMouseLockMode::DoNotLock);
		Mode.SetHideCursorDuringCapture(false);
		SetInputMode(Mode);
	}
	else
	{
		SetInputMode(FInputModeGameOnly());
	}
}

AC2UReplayActor* AC2UPlayerController::Replay() const
{
	const AC2UGameMode* Mode = GetWorld() ? GetWorld()->GetAuthGameMode<AC2UGameMode>() : nullptr;
	return Mode ? Mode->GetReplay() : nullptr;
}

AC2USkyActor* AC2UPlayerController::Sky() const
{
	const AC2UGameMode* Mode = GetWorld() ? GetWorld()->GetAuthGameMode<AC2UGameMode>() : nullptr;
	return Mode ? Mode->GetSky() : nullptr;
}

void AC2UPlayerController::Seek(double Seconds)
{
	if (AC2UReplayActor* R = Replay())
	{
		if (const C2U::FScene* Scene = R->GetScene())
		{
			R->SetPlaybackTick(R->GetPlaybackTick() + Seconds * Scene->Meta.TickRate);
		}
	}
}

void AC2UPlayerController::ClearInspectPreview(AC2UPlayerProxy* Previous)
{
	if (InspectPreviewTime >= 0.0)
	{
		if (Previous)
		{
			Previous->PreviewInspect(-1.0);
		}
		InspectPreviewTime = -1.0;
	}
}

void AC2UPlayerController::ViewPlayer(int32 Index)
{
	ClearInspectPreview(Cast<AC2UPlayerProxy>(GetViewTarget()));
	if (AC2UReplayActor* R = Replay())
	{
		R->ViewPlayer(Index);
	}
}

bool AC2UPlayerController::HandleSpectatorInput(int32 Direction, bool bPressed)
{
	AC2UReplayActor* R = Replay();
	if (!R || !R->GetScene() || !InputEnabled() || GetWorld()->GetFirstPlayerController() != this)
	{
		return false;
	}
	if (bPressed)
	{
		AC2UPlayerProxy* Previous = Cast<AC2UPlayerProxy>(GetViewTarget());
		if (R->CycleSpectator(Direction))
		{
			ClearInspectPreview(Previous);
		}
	}
	return true;
}

void AC2UPlayerController::FreeCamera()
{
	ClearInspectPreview(Cast<AC2UPlayerProxy>(GetViewTarget()));
	if (GetPawn() && Cast<AC2UPlayerProxy>(GetViewTarget()))
	{
		// Continue flying from where the player's eyes were.
		const FMinimalViewInfo View = PlayerCameraManager->GetCameraCacheView();
		GetPawn()->SetActorLocation(View.Location);
		SetControlRotation(View.Rotation);
	}
	SetViewTarget(GetPawn());
}

void AC2UPlayerController::SetFlySpeed(bool bFast)
{
	if (APawn* P = GetPawn())
	{
		if (UFloatingPawnMovement* Move = P->FindComponentByClass<UFloatingPawnMovement>())
		{
			Move->MaxSpeed = bFast ? 6000.f : 1500.f;
		}
	}
}

void AC2UPlayerController::PlayerTick(float DeltaTime)
{
	Super::PlayerTick(DeltaTime);
	if (PendingStartSeconds >= 0.0 || PendingPov > 0)
	{
		AC2UReplayActor* R = Replay();
		if (const C2U::FScene* Scene = R ? R->GetScene() : nullptr; Scene && !R->GetProxies().IsEmpty())
		{
			if (PendingStartSeconds >= 0.0)
			{
				R->SetPlaybackTick(Scene->Meta.FirstTick + PendingStartSeconds * Scene->Meta.TickRate);
				PendingStartSeconds = -1.0;
				if (!UiShotPath.IsEmpty())
				{
					R->SetPlaying(false); // a check shot holds the requested frame
				}
			}
			if (PendingPov <= 0 || R->ViewPlayer(PendingPov - 1))
			{
				PendingPov = 0;
			}
		}
	}
	if (!UiShotPath.IsEmpty() && FPlatformTime::Seconds() >= UiShotTime)
	{
		if (!bUiShotRequested)
		{
			FScreenshotRequest::RequestScreenshot(UiShotPath, /*bShowUI=*/true, /*bAddFilenameSuffix=*/false);
			bUiShotRequested = true;
			UiShotTime = FPlatformTime::Seconds() + 3.0;
		}
		else
		{
			ConsoleCommand(TEXT("quit"));
			UiShotPath.Reset();
		}
	}
	if (InspectPreviewTime >= 0.0)
	{
		AC2UReplayActor* R = Replay();
		AC2UPlayerProxy* Proxy = Cast<AC2UPlayerProxy>(GetViewTarget());
		if (!R || !Proxy || R->IsPlaying() || R->GetPlaybackTick() != InspectPreviewTick
			|| InspectPreviewTime >= Proxy->InspectDuration())
		{
			if (Proxy && R && !R->IsPlaying() && R->GetPlaybackTick() == InspectPreviewTick)
			{
				Proxy->PreviewInspect(-1.0);
			}
			InspectPreviewTime = -1.0;
		}
		else
		{
			Proxy->PreviewInspect(InspectPreviewTime);
			InspectPreviewTime += DeltaTime;
		}
	}
}

