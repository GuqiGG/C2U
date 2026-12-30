#pragma once

#include "CoreMinimal.h"
#include "Components/ActorComponent.h"
#include "C2UAgentModel.generated.h"

class UPoseableMeshComponent;
class FglTFRuntimeParser;
class USkeletalMesh;
struct FC2UAgentImport;
class USceneComponent;
class UStaticMeshComponent;
struct FReferenceSkeleton;
struct FC2UPlayerRagdollPart;
namespace C2U { struct FLocomotionState; }

// Runtime player appearance for a proxy or replay ragdoll.
UCLASS()
class C2URUNTIME_API UC2UAgentModel : public UActorComponent
{
	GENERATED_BODY()

public:
	UC2UAgentModel();

#if WITH_EDITOR
	// Persist the original third-person body/gloves and first-person arms/sleeves in the local editor cache.
	static bool BuildNativeCache(const FString& GltfPath, FString& OutError);
#endif

	static bool IsWorldAppearanceCached(const FString& GltfPath);

	// Call after posing the source meshes. The fallback is hidden while a valid model is posed.
	// An empty path or a load/pose failure restores the source meshes' previous visibility.
	bool ApplyPose(const FString& GltfPath, const TArray<FC2UPlayerRagdollPart>& Parts,
		const C2U::FLocomotionState* Locomotion = nullptr);

	// How the held weapon places the hands: world transforms for hand_R / hand_L (replacing the
	// solved arm pose) and the original finger pose. Set before each ApplyPose / ApplyFirstPersonPose.
	struct FHandTargets
	{
		TOptional<FTransform> Right;
		TOptional<FTransform> Left;
		TSharedPtr<const struct FC2UGripPose> Grip;
	};
	void SetHandTargets(const FHandTargets& ThirdPerson, const FHandTargets& FirstPerson)
	{
		HandTargets = ThirdPerson;
		FirstPersonHandTargets = FirstPerson;
	}
	// Requires the left/right forearm and hand joints. The caller toggles its first-person fallback.
	bool ApplyFirstPersonPose(const FString& GltfPath, const TArray<FC2UPlayerRagdollPart>& Parts, USceneComponent& Camera,
		const TMap<FName, FTransform>* NativeBones = nullptr,
		const TMap<FName, FQuat>* NativeFingers = nullptr, bool bAsyncImport = false);
	void ClearFirstPerson();
	void SetFirstPersonHidden(bool bHidden);
	// World frames with +X toward the fingers/wrist and +Z toward the back of the hand/sleeve.
	bool GetFirstPersonRainFrames(FTransform (&Hands)[2], FTransform (&Forearms)[2]) const;
	// Draws only the lower-body material sections of the solved world pose.
	bool ShowFirstPersonBody(bool bShow);
	void Clear();
	bool IsUsingOriginalLocomotion() const { return bUsingOriginalLocomotion; }

protected:
	virtual void OnUnregister() override;

private:
	friend class UC2UAgentImportTask;

	enum class EFirstPersonLoadState : uint8 { Unloaded, Pending, Ready, Failed };
	FHandTargets HandTargets;
	FHandTargets FirstPersonHandTargets;

	void RestoreFallback();
	void ClearThirdPerson();

	struct FBoneBinding
	{
		int32 BoneIndex;
		FQuat SourceToBone;
	};

	struct FGripFinger
	{
		int32 BoneIndex;
		FQuat Rotation;
		bool bRight;
	};

	struct FMeshBinding
	{
		FTransform NodeTransform;
		bool bSharesPrimaryRig = false;
		bool bFirstPersonSleeve = false;
		bool bWorldBody = false;
		TArray<FTransform> ReferencePose;
		TArray<FBoneBinding> Bones;
		FIntVector SpineBones;
		int32 HeadBone;
		TSharedPtr<const struct FC2UGripPose> CachedRifleGrip;
		TArray<FGripFinger> RifleGripFingers;
	};

	void ApplyRifleGripFingers(const FReferenceSkeleton& Skeleton, FMeshBinding& Binding,
		TArray<FTransform>& LocalPose, double RightWeight, double LeftWeight);

	bool LoadModel(const FString& GltfPath, bool bFirstPerson, TArray<FMeshBinding>& OutBindings,
		TArray<TObjectPtr<UPoseableMeshComponent>>& OutMeshes, bool bAsyncImport = false);

	TArray<FMeshBinding> Bindings;
	TArray<FMeshBinding> FirstPersonBindings;
	TMap<TWeakObjectPtr<UStaticMeshComponent>, bool> FallbackVisibility;

	UPROPERTY(Transient)
	TArray<TObjectPtr<UPoseableMeshComponent>> Meshes;

	UPROPERTY(Transient)
	TArray<TObjectPtr<UPoseableMeshComponent>> FirstPersonMeshes;

	UPROPERTY(Transient)
	TObjectPtr<UPoseableMeshComponent> FirstPersonBody;

	FTransform RainHandFrames[2];
	FTransform RainForearmFrames[2];
	bool bHaveRainFrames = false;
	bool bUsingOriginalLocomotion = false;
	FString RequestedPath;
	FString FirstPersonPath;
	EFirstPersonLoadState FirstPersonLoadState = EFirstPersonLoadState::Unloaded;
	bool bFirstPersonAsyncImport = false;
};

// Retained until glTFRuntime has returned the final callback, even after a spectator switch.
UCLASS()
class UC2UAgentImportTask : public UObject
{
	GENERATED_BODY()

public:
	static void Request(UC2UAgentModel& Agent, const FString& Path);
	static void Cancel(UC2UAgentModel& Agent);

private:
	static void StartNext();
	void SourceReady(const TSharedPtr<FglTFRuntimeParser>& Parser);
	void LoadNextMesh();
	void Finish(const FString& Error);

	UFUNCTION()
	void OnMeshReady(USkeletalMesh* Mesh);

	TSharedPtr<FC2UAgentImport> Import;
};
