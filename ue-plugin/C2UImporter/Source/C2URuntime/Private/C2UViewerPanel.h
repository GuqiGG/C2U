#pragma once

#include "CoreMinimal.h"
#include "C2UReplayTimeline.h"
#include "Widgets/SCompoundWidget.h"

class AC2UGameMode;
class AC2UPlayerController;

class SC2UViewerPanel : public SCompoundWidget
{
public:
	SLATE_BEGIN_ARGS(SC2UViewerPanel) {}
		SLATE_ARGUMENT(TWeakObjectPtr<AC2UPlayerController>, Controller)
	SLATE_END_ARGS()

	void Construct(const FArguments& Args);
	virtual void Tick(const FGeometry& Geometry, double Now, float Delta) override;

private:
	AC2UGameMode* GameMode() const;
	void Draw();
	void BrowseDemo();

	TWeakObjectPtr<AC2UPlayerController> Controller;
	FC2UReplayTimeline Timeline;
	bool bRequestedMaps = false;
	bool bBrowseRequested = false;
};
