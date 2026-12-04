#pragma once

#include "CoreMinimal.h"

namespace C2U
{
// Default per-user export directory (the directory containing manifest.json).
C2URUNTIME_API FString GetLocomotionSourceDirectory();

// Local UE archive path under ProjectSavedDir; not staged or distributed as content.
C2URUNTIME_API FString GetNativeLocomotionCachePath();

#if WITH_EDITOR
// Game-thread bake. Uses the same converted clip samples as the live glTF path.
// Pass an empty SourceDirectory or OutputFile to use the corresponding default above.
C2URUNTIME_API bool BakeNativeLocomotion(const FString& SourceDirectory, const FString& OutputFile,
	FString& OutError, int32* OutClipCount = nullptr);
#endif
}
