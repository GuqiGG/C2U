#pragma once
#include "CoreMinimal.h"
#include "Widgets/SCompoundWidget.h"
class AC2UPlayerController;
class SC2UReplayTimeline : public SCompoundWidget
{
public:
	SLATE_BEGIN_ARGS(SC2UReplayTimeline) {}
		SLATE_ARGUMENT(TWeakObjectPtr<AC2UPlayerController>, Controller)
	SLATE_END_ARGS()
	void Construct(const FArguments& Args);
private:
	TWeakObjectPtr<AC2UPlayerController> Controller;
	TOptional<double> Start, End;
	int32 RenderPlayer = INDEX_NONE;
	TWeakObjectPtr<class AC2UReplayActor> PickerReplay;
	TWeakObjectPtr<class AC2UReplayActor> SelectionReplay;
	const void* SelectionScene = nullptr;
};
