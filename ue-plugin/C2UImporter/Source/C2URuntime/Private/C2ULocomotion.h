#pragma once

#include "CoreMinimal.h"

struct FReferenceSkeleton;

namespace C2U
{
struct FLocomotionState
{
	FVector2D LocalVelocity = FVector2D::ZeroVector; // cm/s, X forward and Y right
	float AimPitch = 0.0f;
	float CrouchAlpha = 0.0f; // 0 standing, 1 crouching
	double Phase = 0.0; // Continuous gait cycles, one cycle per pair of steps
	double TimeSeconds = 0.0; // Replay clock for idle loops
	bool bInAir = false;
	double AirAge = -1.0; // Seconds since leaving the ground.
	double LandAge = -1.0; // Seconds since touching down.
	double TurnAge = -1.0; // Seconds since the turn began.
	float TurnDegrees = 0.0f; // Signed yaw displacement in UE degrees.
	float VerticalVelocity = 0.0f; // UE cm/s, positive upward.
	float BodyYawOffset = 0.0f; // Body yaw relative to the recorded view yaw.
	FName WeaponSet = TEXT("rifle");
	double DrawAge = -1.0; // Replay seconds since the equipped weapon changed.
	FName DrawWeaponSet = NAME_None; // Canonical weapon key for the worldmodel clip.
	double ReloadAge = -1.0; // Replay seconds since the most recent uninterrupted reload.
	bool bReloading = false; // Demo state when no reload event clock is available.
	double ThrowAge = -1.0; // Replay seconds relative to release. -1 disables the layer.
	FName ThrowWeaponSet = NAME_None; // Canonical key of the thrown item, even after a weapon switch.
};

// Game-thread sampler. On success OutLocal contains one parent-relative transform per bone.
// Missing base clips leave OutLocal untouched and return false; optional layers can fall back to the base pose.
// OutLeftDrawWeight reports the deploy layer on the support wrist (zero without its track).
// OutThrowWeight reports the throw layer on the animated pose (zero without compatible tracks).
bool SampleLocomotion(const FReferenceSkeleton& Skeleton, const FLocomotionState& State,
	TArray<FTransform>& OutLocal, float* OutLeftDrawWeight = nullptr, float* OutThrowWeight = nullptr);
}
