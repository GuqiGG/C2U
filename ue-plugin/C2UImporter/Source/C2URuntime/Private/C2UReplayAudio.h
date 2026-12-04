#pragma once

#include "CoreMinimal.h"

enum class EC2UReplayCue : uint8 { Step, Land, Draw, Shot, Reload, Inspect, Explosion, Hit };

struct FC2UAudioMarker
{
	int32 Frame;
	const TCHAR* Event;
};

struct FC2UReplayCue
{
	double Tick;
	const TCHAR* Event;
	EC2UReplayCue Action;
	int32 Player = INDEX_NONE;
	float Gain = 1.f;
	FVector Position = FVector::ZeroVector;
	int32 Attacker = INDEX_NONE;
	const TCHAR* AttackerEvent = nullptr;
	const TCHAR* VictimEvent = nullptr;
};

// Supported sound markers from the installed CS2's 30 fps viewmodel clips.
TArrayView<const FC2UAudioMarker> C2UReplayAudioMarkers(const FString& Weapon, EC2UReplayCue Action, bool bEmptyClip = false);
