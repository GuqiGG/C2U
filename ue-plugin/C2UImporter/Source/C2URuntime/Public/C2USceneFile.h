// Unreal-facing entry point for loading .c2u files.

#pragma once

#include "CoreMinimal.h"
#include "C2USceneData.h"

namespace C2U
{
	// Reads and decodes a .c2u file. On failure returns false and sets OutError.
	C2URUNTIME_API bool LoadSceneFile(const FString& Path, FScene& OutScene, FString& OutError);

	// Converts the UTF-8 strings stored in a scene (names, map, weapons) to FString.
	inline FString ToFString(const std::string& Utf8)
	{
		return FString(UTF8_TO_TCHAR(Utf8.c_str()));
	}

	// Seconds from the scene's first tick to Tick.
	inline double TickToSeconds(const FSceneMeta& Meta, int32 Tick)
	{
		return static_cast<double>(Tick - Meta.FirstTick) / static_cast<double>(Meta.TickRate);
	}
}
