// The standalone viewer's UI (Slate, asset-free, Chinese): a frosted settings panel on the
// left while the pointer is out (Tab / M), a status chip, a shortcut card (H) and the
// playback bar at the bottom.
#pragma once

#include "CoreMinimal.h"
#include "Widgets/SCompoundWidget.h"

class AC2UGameMode;
class AC2UPlayerController;
template<typename OptionType> class SComboBox;

class SC2UViewerPanel : public SCompoundWidget
{
public:
	SLATE_BEGIN_ARGS(SC2UViewerPanel) {}
		SLATE_ARGUMENT(TWeakObjectPtr<AC2UPlayerController>, Controller)
	SLATE_END_ARGS()

	void Construct(const FArguments& InArgs);
	virtual void Tick(const FGeometry& AllottedGeometry, const double InCurrentTime, const float InDeltaTime) override;

private:
	AC2UGameMode* GameMode() const;
	FReply BrowseDemo();

	TWeakObjectPtr<AC2UPlayerController> Controller;
	TArray<TSharedPtr<FString>> MapOptions;
	TSharedPtr<SComboBox<TSharedPtr<FString>>> MapPicker;
	bool bRequestedMaps = false;
};
