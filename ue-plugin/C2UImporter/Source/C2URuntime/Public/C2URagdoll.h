#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "C2URagdoll.generated.h"

class UPrimitiveComponent;
class UC2UAgentModel;
struct FC2UPlayerRagdollPart;

/** A single death pose copied from a replay player, then driven by Chaos. */
UCLASS(NotBlueprintable, Transient)
class C2URUNTIME_API AC2URagdoll : public AActor
{
	GENERATED_BODY()

public:
	AC2URagdoll();
	virtual void Tick(float DeltaSeconds) override;

	// Call once with the victim's pose at death. Velocity is in world cm/s and HitDirection
	// points from the attacker toward the victim. A zero vector omits the hit impulse.
	// A positive InitialAgeSeconds reconstructs an approximate pose for a replay seek.
	bool Initialize(const TArray<FC2UPlayerRagdollPart>& Parts, const FVector& InitialVelocity,
		const FVector& HitDirection, double LifeSeconds = 12.0, double InitialAgeSeconds = 0.0);

	void SetReplayPaused(bool bPaused);
	void SetAgentAppearance(const FString& GltfPath, bool bCachedOnly = false);

	// Once ReplayActor supplies an age, lifetime follows the replay clock.
	void SetReplayAge(double AgeSeconds);
	FVector GetCameraFocus() const;

private:
	struct FBodyMomentum
	{
		FVector Linear = FVector::ZeroVector;
		FVector Angular = FVector::ZeroVector;
	};

	UPROPERTY(Transient)
	TArray<TObjectPtr<UPrimitiveComponent>> Bodies;

	void UpdateAgentPose();

	UPROPERTY(Transient)
	TObjectPtr<UC2UAgentModel> AgentAppearance;
	TArray<FC2UPlayerRagdollPart> AgentParts;
	TArray<FVector> AgentJointOffsets;
	FString AgentModelPath;
	TArray<FBodyMomentum> PausedMomentum;
	double Lifetime = 0.0;
	double Age = 0.0;
	bool bPausedForReplay = false;
};
