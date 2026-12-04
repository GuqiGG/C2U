#pragma once

#include "GameFramework/HUD.h"
#include "C2UViewerHUD.generated.h"

class AC2UPlayerController;
class SWidget;
class ULocalPlayer;
class UTexture2D;

UCLASS()
class AC2UViewerHUD : public AHUD
{
	GENERATED_BODY()
public:
	virtual void DrawHUD() override;

protected:
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;

private:
	void InitializeReplayHUD(AC2UPlayerController& Controller);
	void DrawScope();
	void DrawCrosshair();

	TSharedPtr<SWidget> ReplayOverlay;
	TWeakObjectPtr<ULocalPlayer> OverlayPlayer;
	bool bLoadedScopeAssets = false;

	UPROPERTY(Transient)
	TObjectPtr<UTexture2D> ScopeCircle;
	UPROPERTY(Transient)
	TObjectPtr<UTexture2D> ScopeLens;
	UPROPERTY(Transient)
	TObjectPtr<UTexture2D> ScopeBlur;
};
