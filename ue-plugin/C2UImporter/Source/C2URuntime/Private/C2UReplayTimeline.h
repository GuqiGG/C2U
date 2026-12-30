#pragma once

#include "CoreMinimal.h"
#include "C2UGameMode.h"
#include "UObject/WeakObjectPtr.h"

class AC2UPlayerController;
class AC2UReplayActor;
namespace C2U { struct FScene; }

class FC2UReplayTimeline
{
public:
	~FC2UReplayTimeline();
	void Draw(AC2UPlayerController& PC);

private:
	void DrawTrack(AC2UReplayActor& Replay, const C2U::FScene& Scene, bool bInteractive);
	void FinishScrubbing();

	TWeakObjectPtr<AC2UReplayActor> IndexedReplay;
	const C2U::FScene* IndexedScene = nullptr;
	TArray<int32> Rounds;
	TOptional<double> Start;
	TOptional<double> End;
	int32 RenderPlayer = INDEX_NONE;
	FC2UClipExportSettings ExportSettings;
	TWeakObjectPtr<AC2UReplayActor> ScrubReplay;
};
