#include "C2UAgentModel.h"
#include "C2UTextureCompression.h"
#include "C2UMapActor.h"
#include "C2UWeaponModel.h"
#include "C2ULocomotion.h"

#include "C2UPlayerProxy.h"
#include "Algo/AllOf.h"
#include "Async/Async.h"
#include "Components/PoseableMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Dom/JsonObject.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkinnedAssetCommon.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "HAL/FileManager.h"
#include "Materials/MaterialInterface.h"
#include "Misc/ScopeExit.h"
#include "glTFRuntimeAsset.h"
#include "glTFRuntimeFunctionLibrary.h"
#include "UObject/StrongObjectPtr.h"

#if WITH_EDITOR
#include "Misc/EngineVersion.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/SecureHash.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"

namespace C2U
{
	bool SaveNativeSkeletalMesh(USkeletalMesh& Source, const FString& LongPackageName, FString& OutError);
}
#endif

DEFINE_LOG_CATEGORY_STATIC(LogC2UAgentModel, Log, All);

namespace
{
	using EPart = EC2UPlayerPart;
	constexpr int32 AgentPartCount = static_cast<int32>(EPart::Count);
	const FName PartBones[] = {
		TEXT("pelvis"), TEXT("spine_1"), TEXT("neck_0"),
		TEXT("arm_upper_L"), TEXT("arm_lower_L"), TEXT("hand_L"),
		TEXT("arm_upper_R"), TEXT("arm_lower_R"), TEXT("hand_R"),
		TEXT("leg_upper_L"), TEXT("leg_lower_L"), TEXT("ankle_L"),
		TEXT("leg_upper_R"), TEXT("leg_lower_R"), TEXT("ankle_R")
	};
	static_assert(UE_ARRAY_COUNT(PartBones) == AgentPartCount);

	struct FModelMesh
	{
		TWeakObjectPtr<USkeletalMesh> Asset;
		FTransform NodeTransform;
		bool bFirstPersonSleeve = false;
		bool bWorldBody = false;
	};

	// Proxies and ragdolls can share imported resources while each retains its own pose.
	TMap<FString, TArray<FModelMesh>> ModelCache;

	// The cache above is weak, so a dead player's model was freed and re-imported from glTF
	// (~0.7 s, on the game thread) at every respawn and seek. Keep the most recently used
	// models alive: one match has at most 10 agents x (world + first person).
	struct FPinnedAgent
	{
		FString Key;
		TArray<TStrongObjectPtr<USkeletalMesh>> Meshes;
	};
	TArray<FPinnedAgent> PinnedAgents;
	constexpr int32 MaxPinnedAgents = 24;

	void PinAgent(const FString& Key, const TArray<FModelMesh>& Model)
	{
		const int32 Existing = PinnedAgents.IndexOfByPredicate([&Key](const FPinnedAgent& Pin) { return Pin.Key == Key; });
		if (Existing != INDEX_NONE)
		{
			if (Existing != PinnedAgents.Num() - 1)
			{
				FPinnedAgent Moved = MoveTemp(PinnedAgents[Existing]);
				PinnedAgents.RemoveAt(Existing);
				PinnedAgents.Add(MoveTemp(Moved));
			}
			return;
		}
		FPinnedAgent& Pin = PinnedAgents.AddDefaulted_GetRef();
		Pin.Key = Key;
		for (const FModelMesh& Entry : Model)
		{
			if (USkeletalMesh* Mesh = Entry.Asset.Get())
			{
				Pin.Meshes.Emplace(Mesh);
			}
		}
		if (PinnedAgents.Num() > MaxPinnedAgents)
		{
			PinnedAgents.RemoveAt(0); // least recently used
		}
	}

	bool HasLiveMeshes(const TArray<FModelMesh>& Model)
	{
		return !Model.IsEmpty() && Algo::AllOf(Model, [](const FModelMesh& Entry) { return Entry.Asset.IsValid(); });
	}

	void DestroyMeshes(TArray<TObjectPtr<UPoseableMeshComponent>>& Meshes)
	{
		for (UPoseableMeshComponent* Mesh : Meshes)
		{
			if (IsValid(Mesh))
			{
				Mesh->DestroyComponent();
			}
		}
		Meshes.Reset();
	}

	void SetModelVisibility(const TArray<TObjectPtr<UPoseableMeshComponent>>& Meshes, bool bVisible)
	{
		for (UPoseableMeshComponent* Mesh : Meshes)
		{
			if (Mesh->GetVisibleFlag() != bVisible)
			{
				Mesh->SetVisibility(bVisible);
			}
		}
	}

	void ApplyBoneTargets(UPoseableMeshComponent& Mesh, TArrayView<const FTransform* const> Targets,
		const TMap<int32, FQuat>* LocalRotations = nullptr)
	{
		const FReferenceSkeleton& Skeleton = Mesh.GetSkinnedAsset()->GetRefSkeleton();
		TArray<FTransform>& LocalPose = Mesh.BoneSpaceTransforms;
		LocalPose = Skeleton.GetRefBonePose();
		if (LocalRotations)
		{
			for (const auto& Override : *LocalRotations)
			{
				LocalPose[Override.Key].SetRotation(Override.Value);
			}
		}
		TArray<FTransform, TInlineAllocator<128>> ComponentPose;
		ComponentPose.SetNumUninitialized(LocalPose.Num());
		// Parents precede children. Unbound fingers, equipment and other bones retain their local bind pose.
		for (int32 BoneIndex = 0; BoneIndex < LocalPose.Num(); ++BoneIndex)
		{
			const int32 Parent = Skeleton.GetParentIndex(BoneIndex);
			const FTransform ParentPose = Parent == INDEX_NONE ? FTransform::Identity : ComponentPose[Parent];
			if (const FTransform* Target = Targets[BoneIndex])
			{
				LocalPose[BoneIndex] = Target->GetRelativeTransform(ParentPose);
				ComponentPose[BoneIndex] = *Target;
			}
			else
			{
				ComponentPose[BoneIndex] = LocalPose[BoneIndex] * ParentPose;
			}
		}
		Mesh.RefreshBoneTransforms();
	}

	// The original idle grip's finger rotations for each hand that holds the weapon.
	TMap<int32, FQuat> GripFingers(const UPoseableMeshComponent& Mesh, const UC2UAgentModel::FHandTargets& Hands)
	{
		TMap<int32, FQuat> Out;
		if (!Hands.Grip || !Mesh.GetSkinnedAsset())
		{
			return Out;
		}
		const FReferenceSkeleton& Skeleton = Mesh.GetSkinnedAsset()->GetRefSkeleton();
		for (const auto& Finger : Hands.Grip->Fingers)
		{
			const FString Name = Finger.Key.ToString();
			const bool bRight = Name.EndsWith(TEXT("_R"));
			if ((bRight && !Hands.Right) || (!bRight && !Hands.Left))
			{
				continue;
			}
			const int32 Bone = Skeleton.FindBoneIndex(Finger.Key);
			if (Bone != INDEX_NONE)
			{
				// Local rotations change representation by conjugation with the half turn.
				const FQuat Turn = WeaponToAgentHalfTurn();
				Out.Add(Bone, (Turn * Finger.Value * Turn.Inverse()).GetNormalized());
			}
		}
		return Out;
	}

	FTransform AccumulateBone(const FReferenceSkeleton& Skeleton, const TArray<FTransform>& LocalPose, int32 Bone)
	{
		FTransform Component = FTransform::Identity;
		for (; Bone != INDEX_NONE; Bone = Skeleton.GetParentIndex(Bone))
		{
			Component = Component * LocalPose[Bone];
		}
		return Component;
	}

	double ReloadReleaseWeight(const C2U::FLocomotionState& State)
	{
		if (State.ReloadAge >= 0.0 && FMath::IsFinite(State.ReloadAge))
		{
			// Match the replay proxy's synthetic release/return window. Demo state can
			// keep the support hand off the foregrip during a longer reload.
			const double Release = FMath::SmoothStep(0.0, 0.23, State.ReloadAge);
			return State.bReloading ? Release : Release * (1.0 - FMath::SmoothStep(0.85, 1.27, State.ReloadAge));
		}
		return State.bReloading ? 1.0 : 0.0;
	}

	void SolveSupportArm(const FReferenceSkeleton& Skeleton, TArray<FTransform>& LocalPose, int32 Upper,
		int32 Lower, int32 Wrist, const FTransform& Grip, const TOptional<FVector>& ReloadWrist,
		double GripWeight, double ReloadWeight)
	{
		if (Skeleton.GetParentIndex(Wrist) != Lower || Skeleton.GetParentIndex(Lower) != Upper)
		{
			return;
		}
		const FTransform Parent = AccumulateBone(Skeleton, LocalPose, Skeleton.GetParentIndex(Upper));
		const FTransform Shoulder = LocalPose[Upper] * Parent;
		const FTransform Elbow = LocalPose[Lower] * Shoulder;
		const FTransform Hand = LocalPose[Wrist] * Elbow;
		const FVector UpperVector = Elbow.GetLocation() - Shoulder.GetLocation();
		const FVector LowerVector = Hand.GetLocation() - Elbow.GetLocation();
		const double UpperLength = UpperVector.Size();
		const double LowerLength = LowerVector.Size();
		constexpr double ReachMargin = 0.02; // cm, avoids the singularities at full extension/folding.
		if (UpperLength <= ReachMargin || LowerLength <= ReachMargin)
		{
			return;
		}

		const FVector ClosedWrist = FMath::Lerp(Hand.GetLocation(), Grip.GetLocation(), GripWeight);
		const FVector TargetWrist = ReloadWrist ? FMath::Lerp(ClosedWrist, *ReloadWrist, ReloadWeight) : ClosedWrist;
		const FVector Origin = Shoulder.GetLocation();
		const FVector Offset = TargetWrist - Origin;
		const double RawDistance = Offset.Size();
		const FVector AnimatedReach = Hand.GetLocation() - Origin;
		const FVector Direction = RawDistance > UE_SMALL_NUMBER ? Offset / RawDistance
			: AnimatedReach.GetSafeNormal(UE_SMALL_NUMBER, Shoulder.GetUnitAxis(EAxis::X));
		const double Distance = FMath::Clamp(RawDistance, FMath::Abs(UpperLength - LowerLength) + ReachMargin,
			UpperLength + LowerLength - ReachMargin);

		// Transport the clip's elbow pole from its wrist ray to the new ray. Merely
		// projecting the old elbow onto the new ray can flip the bend across the arm.
		const FVector AnimatedDirection = AnimatedReach.GetSafeNormal(UE_SMALL_NUMBER, Direction);
		const FVector AnimatedPole = UpperVector - FVector::DotProduct(UpperVector, AnimatedDirection) * AnimatedDirection;
		FVector Pole = FQuat::FindBetweenNormals(AnimatedDirection, Direction).RotateVector(AnimatedPole).GetSafeNormal();
		if (Pole.IsNearlyZero())
		{
			FVector Unused;
			Direction.FindBestAxisVectors(Pole, Unused);
		}
		const double Along = (FMath::Square(UpperLength) - FMath::Square(LowerLength) + FMath::Square(Distance))
			/ (2.0 * Distance);
		const FVector SolvedElbow = Origin + Direction * Along
			+ Pole * FMath::Sqrt(FMath::Max(0.0, FMath::Square(UpperLength) - FMath::Square(Along)));
		const FVector SolvedWrist = Origin + Direction * Distance;

		// Change rotations only, preserving local translations and the sampled segment lengths.
		const FQuat UpperRotation = FQuat::FindBetweenVectors(UpperVector, SolvedElbow - Origin) * Shoulder.GetRotation();
		const FQuat LowerRotation = FQuat::FindBetweenVectors(LowerVector, SolvedWrist - SolvedElbow) * Elbow.GetRotation();
		const FQuat WristRotation = FQuat::Slerp(Hand.GetRotation(), Grip.GetRotation(), GripWeight * (1.0 - ReloadWeight));
		LocalPose[Upper].SetRotation((Parent.GetRotation().Inverse() * UpperRotation).GetNormalized());
		LocalPose[Lower].SetRotation((UpperRotation.Inverse() * LowerRotation).GetNormalized());
		LocalPose[Wrist].SetRotation((LowerRotation.Inverse() * WristRotation).GetNormalized());
	}

	FglTFRuntimeSkeletalMeshConfig BuildAgentMeshConfig(const UglTFRuntimeAsset& Asset, bool bFirstPerson)
	{
		FglTFRuntimeSkeletalMeshConfig Config;
		// Agent and glove maps go up to 4096. Textures are block-compressed after the import
		// (C2U::CompressMeshTextures): first-person arms and gloves fill the screen corner and
		// keep the full 4096; third-person players read fine at 2048.
		const int32 MaxSize = bFirstPerson ? 4096 : 2048;
		Config.MaterialsConfig.bLoadMipMaps = true;
		Config.MaterialsConfig.ImagesConfig.MaxWidth = MaxSize;
		Config.MaterialsConfig.ImagesConfig.MaxHeight = MaxSize;
		const TSharedPtr<FJsonObject> Root = Asset.GetParser()->GetJsonRoot();
		const TArray<TSharedPtr<FJsonValue>>* Materials = nullptr;
		if (!Root || !Root->TryGetArrayField(TEXT("materials"), Materials))
		{
			return Config;
		}
		TSet<int32> Gloves;
		for (int32 Index = 0; Index < Materials->Num(); ++Index)
		{
			const TSharedPtr<FJsonObject>* Material = nullptr;
			FString Name;
			FString AlphaMode;
			const TSharedPtr<FJsonObject>* Extensions = nullptr;
			if ((*Materials)[Index]->TryGetObject(Material)
				&& (*Material)->TryGetStringField(TEXT("name"), Name)
				&& (Name.StartsWith(TEXT("glove_")) || Name.StartsWith(TEXT("gloves_")))
				&& (!(*Material)->TryGetStringField(TEXT("alphaMode"), AlphaMode) || AlphaMode == TEXT("OPAQUE"))
				&& (!(*Material)->TryGetObjectField(TEXT("extensions"), Extensions) || (*Extensions)->Values.IsEmpty()))
			{
				Gloves.Add(Index);
			}
		}
		if (Gloves.IsEmpty())
		{
			return Config;
		}
		using EType = EglTFRuntimeMaterialType;
		const TPair<EType, const TCHAR*> Masters[] = {
			{EType::Opaque, TEXT("M_C2U_WetGlove")}, {EType::TwoSided, TEXT("M_C2U_WetGlove_TwoSided")},
		};
		for (const auto& Master : Masters)
		{
			const FString Path = FString::Printf(TEXT("/Game/C2U/Materials/%s.%s"), Master.Value, Master.Value);
			if (UMaterialInterface* Material = LoadObject<UMaterialInterface>(nullptr, *Path, nullptr, LOAD_NoWarn))
			{
				Config.MaterialsConfig.UberMaterialsOverrideMap.Add(Master.Key, Material);
			}
		}
		Config.MaterialsConfig.UberMaterialsOverrideIndices = MakeShared<TSet<int32>>(MoveTemp(Gloves));
		Config.MaterialsConfig.bMaterialsOverrideMapInjectParams = true;
		return Config;
	}

	FglTFRuntimeConfig AgentLoaderConfig()
	{
		FglTFRuntimeConfig LoaderConfig;
		// Source2Viewer exports (SourceY, SourceZ, SourceX) in metres. Match C2U's X forward and Y right.
		LoaderConfig.TransformBaseType = EglTFRuntimeTransformBaseType::LeftHanded;
		return LoaderConfig;
	}

	UglTFRuntimeAsset* LoadAgentSource(const FString& Path)
	{
		return UglTFRuntimeFunctionLibrary::glTFLoadAssetFromFilename(Path, false, AgentLoaderConfig());
	}

	struct FAgentMeshNode
	{
		FglTFRuntimeNode Node;
		FTransform Transform;
		bool bSleeve;
		bool bWorldBody;
	};

	bool FindAgentMeshNodes(UglTFRuntimeAsset& Asset, bool bFirstPerson, TArray<FAgentMeshNode>& OutNodes, FString& OutError)
	{
		const TArray<FglTFRuntimeScene> Scenes = Asset.GetScenes();
		if (Scenes.IsEmpty())
		{
			OutError = TEXT("glTF has no scene");
			return false;
		}

		// Select only the body and gloves for the requested camera view.
		TArray<int32> Pending = Scenes[0].RootNodesIndices;
		TSet<int32> Visited;
		bool bHasBody = false;
		while (!Pending.IsEmpty())
		{
			const int32 Index = Pending.Pop(EAllowShrinking::No);
			if (Visited.Contains(Index))
			{
				continue;
			}
			Visited.Add(Index);
			FglTFRuntimeNode Node;
			if (!Asset.GetNode(Index, Node))
			{
				OutError = TEXT("glTF has an invalid scene node");
				return false;
			}
			Pending.Append(Node.ChildrenIndices);
			const bool bBody = Node.Name.EndsWith(bFirstPerson ? TEXT(".firstperson_default_gloves_arms") : TEXT(".thirdperson_body"));
			const bool bSleeve = bFirstPerson && Node.Name.EndsWith(TEXT(".firstperson_sleeves"));
			const bool bGloves = bSleeve || (!bFirstPerson && Node.Name.EndsWith(TEXT(".thirdperson_default_gloves")));
			if (!bBody && !bGloves)
			{
				continue;
			}
			if (Node.MeshIndex < 0 || Node.SkinIndex < 0)
			{
				OutError = FString::Printf(TEXT("glTF has an invalid mesh or skin for %s"), *Node.Name);
				return false;
			}
			FTransform NodeTransform = Node.Transform;
			TSet<int32> Ancestors;
			for (int32 ParentIndex = Node.ParentIndex; ParentIndex != INDEX_NONE;)
			{
				FglTFRuntimeNode Parent;
				if (Ancestors.Contains(ParentIndex) || !Asset.GetNode(ParentIndex, Parent))
				{
					OutError = TEXT("glTF has an invalid mesh parent");
					return false;
				}
				Ancestors.Add(ParentIndex);
				NodeTransform = NodeTransform * Parent.Transform;
				ParentIndex = Parent.ParentIndex;
			}
			OutNodes.Add({MoveTemp(Node), NodeTransform, bSleeve, !bFirstPerson && bBody});
			bHasBody |= bBody;
		}
		if (!bHasBody)
		{
			OutError = bFirstPerson ? TEXT("glTF has no first-person arms") : TEXT("glTF has no third-person body");
		}
		return bHasBody;
	}

	void ExtendAgentBounds(USkeletalMesh& Mesh, bool bFirstPerson)
	{
		// Include room for the first-person limbs posed far outside the narrow glove/sleeve bind pose.
		const FVector Extension(bFirstPerson ? 190.0 : 75.0);
		Mesh.SetNegativeBoundsExtension(Extension);
		Mesh.SetPositiveBoundsExtension(Extension);
	}

	using FOnAgentMesh = TFunctionRef<bool(USkeletalMesh&, const FglTFRuntimeNode&, const FglTFRuntimeSkeletalMeshConfig&)>;

	bool ImportModel(UglTFRuntimeAsset& Asset, bool bFirstPerson, TArray<FModelMesh>& OutModel, FString& OutError,
		FOnAgentMesh OnMesh)
	{
		TArray<FAgentMeshNode> Nodes;
		if (!FindAgentMeshNodes(Asset, bFirstPerson, Nodes, OutError))
		{
			return false;
		}
		const FglTFRuntimeSkeletalMeshConfig MeshConfig = BuildAgentMeshConfig(Asset, bFirstPerson);
		for (const FAgentMeshNode& Entry : Nodes)
		{
			USkeletalMesh* Mesh = Asset.LoadSkeletalMesh(Entry.Node.MeshIndex, Entry.Node.SkinIndex, MeshConfig);
			if (!Mesh || Mesh->GetMaterials().IsEmpty() || Asset.HasErrors())
			{
				OutError = FString::Printf(TEXT("could not load the skin and materials for %s"), *Entry.Node.Name);
				return false;
			}
			ExtendAgentBounds(*Mesh, bFirstPerson);
			if (!OnMesh(*Mesh, Entry.Node, MeshConfig))
			{
				return false;
			}
			C2U::CompressMeshTextures(Mesh);
			OutModel.Add({Mesh, Entry.Transform, Entry.bSleeve, Entry.bWorldBody});
		}
		return true;
	}

	bool ImportModel(const FString& Path, bool bFirstPerson, TArray<FModelMesh>& OutModel, FString& OutError)
	{
		const double ImportStart = FPlatformTime::Seconds();
		ON_SCOPE_EXIT { UE_LOG(LogTemp, Log, TEXT("[perf] agent import %.0f ms %s%s"), (FPlatformTime::Seconds() - ImportStart) * 1000.0, *Path, bFirstPerson ? TEXT(" (first person)") : TEXT("")); };
		UglTFRuntimeAsset* Asset = LoadAgentSource(Path);
		if (!Asset)
		{
			OutError = TEXT("could not read glTF");
			return false;
		}
		return ImportModel(*Asset, bFirstPerson, OutModel, OutError,
			[](USkeletalMesh&, const FglTFRuntimeNode&, const FglTFRuntimeSkeletalMeshConfig&) { return true; });
	}

	bool HasAgentRig(const FReferenceSkeleton& Skeleton)
	{
		return Algo::AllOf(PartBones, [&Skeleton](FName Name) { return Skeleton.FindBoneIndex(Name) != INDEX_NONE; })
			&& Skeleton.FindBoneIndex(TEXT("spine_0")) != INDEX_NONE
			&& Skeleton.FindBoneIndex(TEXT("spine_2")) != INDEX_NONE
			&& Skeleton.FindBoneIndex(TEXT("spine_3")) != INDEX_NONE
			&& Skeleton.FindBoneIndex(TEXT("head_0")) != INDEX_NONE;
	}

#if WITH_EDITOR
	constexpr TCHAR AgentCacheMount[] = TEXT("/C2UNativeAgents/");
	constexpr int32 AgentCacheVersion = 1;
	constexpr int32 MaxCachedAgentMeshes = 16;

	FString AgentCacheDirectory()
	{
		return FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("C2U/NativeAgents"));
	}

	FString AgentCacheKey(const FString& GltfPath)
	{
		FString Source = FPaths::ConvertRelativePathToFull(GltfPath);
		FPaths::NormalizeFilename(Source);
		FPaths::CollapseRelativeDirectories(Source);
		FString ExportStamp;
		const FString Directory = FPaths::GetPath(Source);
		const FString StampPath = Directory / TEXT("c2u-export.stamp");
		IFileManager& Files = IFileManager::Get();
		if (Files.FileExists(*StampPath))
		{
			FFileHelper::LoadFileToString(ExportStamp, *StampPath);
		}
		const FString Binary = FPaths::ChangeExtension(Source, TEXT("bin"));
		const FString Identity = FString::Printf(TEXT("%d|%s|%s|%lld|%lld|%lld|%lld|%s"), AgentCacheVersion,
			*FEngineVersion::Current().ToString(), *Source, Files.FileSize(*Source), Files.GetTimeStamp(*Source).GetTicks(),
			Files.FileSize(*Binary), Files.GetTimeStamp(*Binary).GetTicks(), *ExportStamp);
		return FMD5::HashAnsiString(*Identity);
	}

	void MountAgentCache()
	{
		static const auto Mount = FPackageName::RegisterMountPoint(AgentCacheMount, AgentCacheDirectory() + TEXT("/"));
	}

	FString AgentMeshName(bool bFirstPerson, int32 MeshIndex)
	{
		return FString::Printf(TEXT("SK_%s_%d"), bFirstPerson ? TEXT("FirstPerson") : TEXT("World"), MeshIndex);
	}

	bool LoadNativeView(const FString& Key, bool bFirstPerson, TArray<FModelMesh>& OutView)
	{
		TArray<uint8> Data;
		const FString Manifest = AgentCacheDirectory() / Key / TEXT("manifest.bin");
		const int64 Size = IFileManager::Get().FileSize(*Manifest);
		if (Size <= 0 || Size > 4096 || !FFileHelper::LoadFileToArray(Data, *Manifest))
		{
			return false;
		}
		FMemoryReader Reader(Data, /*bIsPersistent=*/true);
		int32 Version = 0;
		Reader << Version;
		if (Version != AgentCacheVersion)
		{
			return false;
		}

		TArray<FModelMesh> View;
		for (bool bReadFirstPerson : { false, true })
		{
			int32 Count = 0;
			Reader << Count;
			if (Reader.IsError() || Count <= 0 || Count > MaxCachedAgentMeshes)
			{
				return false;
			}
			bool bHasBody = false;
			for (int32 Index = 0; Index < Count; ++Index)
			{
				FTransform Transform = FTransform::Identity;
				uint8 Flags = 0;
				Reader << Transform << Flags;
				if (Reader.IsError() || !Transform.IsValid() || Flags > 2
					|| (bReadFirstPerson ? Flags == 2 : Flags == 1))
				{
					return false;
				}
				bHasBody |= Flags == (bReadFirstPerson ? 0 : 2);
				if (bReadFirstPerson != bFirstPerson)
				{
					continue;
				}
				MountAgentCache();
				const FString MeshName = AgentMeshName(bFirstPerson, Index);
				const FString Package = (FString(AgentCacheMount) + Key) / MeshName;
				if (!FPackageName::DoesPackageExist(Package))
				{
					return false;
				}
				USkeletalMesh* Mesh = LoadObject<USkeletalMesh>(nullptr, *(Package + TEXT(".") + MeshName), nullptr, LOAD_NoWarn);
				const FSkeletalMeshRenderData* RenderData = Mesh ? Mesh->GetResourceForRendering() : nullptr;
				if (!RenderData || RenderData->LODRenderData.IsEmpty() || RenderData->LODRenderData[0].GetNumVertices() == 0
					|| !Mesh->GetSkeleton() || !HasAgentRig(Mesh->GetRefSkeleton()) || Mesh->GetMaterials().IsEmpty()
					|| !Algo::AllOf(Mesh->GetMaterials(),
						[](const FSkeletalMaterial& Material) { return Material.MaterialInterface != nullptr; }))
				{
					return false;
				}
				View.Add({Mesh, Transform, Flags == 1, Flags == 2});
			}
			if (!bHasBody)
			{
				return false;
			}
		}
		if (Reader.Tell() != Reader.TotalSize())
		{
			return false;
		}
		OutView = MoveTemp(View);
		return true;
	}
#endif

	FQuat ReferencePartRotation(EPart Part, const FReferenceSkeleton& Skeleton, const TArray<FTransform>& Pose,
		const FTransform& NodeTransform, int32 BoneIndex)
	{
		const int32 PartIndex = static_cast<int32>(Part);
		const bool bLeft = Part == EPart::HandLeft;
		const FVector Joint = Pose[BoneIndex].GetLocation();
		switch (Part)
		{
		case EPart::UpperArmLeft: case EPart::ForearmLeft:
		case EPart::UpperArmRight: case EPart::ForearmRight:
		case EPart::ThighLeft: case EPart::ShinLeft:
		case EPart::ThighRight: case EPart::ShinRight:
		{
			const int32 Child = Skeleton.FindBoneIndex(PartBones[PartIndex + 1]);
			const FVector TowardsJoint = NodeTransform.TransformVector(Joint - Pose[Child].GetLocation());
			return FRotationMatrix::MakeFromZY(TowardsJoint, FVector::RightVector).ToQuat();
		}
		case EPart::HandLeft: case EPart::HandRight:
		{
			const int32 Middle = Skeleton.FindBoneIndex(bLeft ? TEXT("finger_middle_0_L") : TEXT("finger_middle_0_R"));
			if (Middle != INDEX_NONE)
			{
				const FVector Forward = NodeTransform.TransformVector(Pose[Middle].GetLocation() - Joint);
				return FRotationMatrix::MakeFromXZ(Forward, FVector::UpVector).ToQuat();
			}
			return FQuat::Identity;
		}
		default:
			return FQuat::Identity;
		}
	}
}

struct FC2UAgentImport
{
	FString Path;
	TArray<TWeakObjectPtr<UC2UAgentModel>> Waiters;
	TStrongObjectPtr<UglTFRuntimeAsset> Source;
	TArray<FAgentMeshNode> Nodes;
	FglTFRuntimeSkeletalMeshConfig Config;
	TArray<TStrongObjectPtr<UMaterialInterface>> Materials;
	TArray<FModelMesh> Result;
	TArray<TStrongObjectPtr<USkeletalMesh>> Meshes;
};

namespace
{
	// Keep one import in flight and one latest request. All queue operations run on the game thread.
	TStrongObjectPtr<UC2UAgentImportTask> ActiveAgentImport;
	TSharedPtr<FC2UAgentImport> QueuedAgentImport;
}

void UC2UAgentImportTask::Request(UC2UAgentModel& Agent, const FString& Path)
{
	if (ActiveAgentImport && ActiveAgentImport->Import->Path == Path)
	{
		ActiveAgentImport->Import->Waiters.AddUnique(&Agent);
		return;
	}
	if (QueuedAgentImport && QueuedAgentImport->Path != Path)
	{
		for (const TWeakObjectPtr<UC2UAgentModel>& Waiter : QueuedAgentImport->Waiters)
		{
			if (UC2UAgentModel* Previous = Waiter.Get(); Previous && Previous->FirstPersonPath == QueuedAgentImport->Path
				&& Previous->FirstPersonLoadState == UC2UAgentModel::EFirstPersonLoadState::Pending)
			{
				Previous->FirstPersonLoadState = UC2UAgentModel::EFirstPersonLoadState::Unloaded;
			}
		}
		QueuedAgentImport.Reset();
	}
	if (!QueuedAgentImport)
	{
		QueuedAgentImport = MakeShared<FC2UAgentImport>();
		QueuedAgentImport->Path = Path;
	}
	QueuedAgentImport->Waiters.AddUnique(&Agent);
	StartNext();
}

void UC2UAgentImportTask::Cancel(UC2UAgentModel& Agent)
{
	const TWeakObjectPtr<UC2UAgentModel> Waiter(&Agent);
	if (ActiveAgentImport)
	{
		ActiveAgentImport->Import->Waiters.RemoveSingleSwap(Waiter);
	}
	if (QueuedAgentImport)
	{
		QueuedAgentImport->Waiters.RemoveSingleSwap(Waiter);
		if (QueuedAgentImport->Waiters.IsEmpty())
		{
			QueuedAgentImport.Reset();
		}
	}
}

void UC2UAgentImportTask::StartNext()
{
	if (ActiveAgentImport || !QueuedAgentImport)
	{
		return;
	}
	QueuedAgentImport->Waiters.RemoveAllSwap([](const TWeakObjectPtr<UC2UAgentModel>& Waiter) { return !Waiter.IsValid(); });
	if (QueuedAgentImport->Waiters.IsEmpty())
	{
		QueuedAgentImport.Reset();
		return;
	}
	UC2UAgentImportTask* Task = NewObject<UC2UAgentImportTask>();
	ActiveAgentImport.Reset(Task);
	Task->Import = MoveTemp(QueuedAgentImport);
	const FglTFRuntimeConfig Config = AgentLoaderConfig();
	const FString Path = Task->Import->Path;
	// Parse via glTFRuntime on a worker and create the UObject on the game thread, where we can
	// protect it from GC before handing it off to the plugin's skeletal mesh loader.
	Async(EAsyncExecution::ThreadPool, [Path, Config, Task]()
	{
		TSharedPtr<FglTFRuntimeParser> Parser = FglTFRuntimeParser::FromFilename(Path, Config);
		AsyncTask(ENamedThreads::GameThread, [Task, Parser = MoveTemp(Parser)]()
		{
			// The active slot survives even if its last requester goes away during parsing.
			Task->SourceReady(Parser);
		});
	});
}

void UC2UAgentImportTask::SourceReady(const TSharedPtr<FglTFRuntimeParser>& Parser)
{
	if (Import->Waiters.IsEmpty() || !Parser)
	{
		Finish(TEXT("could not read glTF"));
		return;
	}
	UglTFRuntimeAsset* Source = NewObject<UglTFRuntimeAsset>(this);
	Import->Source.Reset(Source);
	if (!Source->SetParser(Parser.ToSharedRef()))
	{
		Finish(TEXT("could not initialize glTF"));
		return;
	}
	FString Error;
	if (!FindAgentMeshNodes(*Source, true, Import->Nodes, Error))
	{
		Finish(Error);
		return;
	}
	Import->Config = BuildAgentMeshConfig(*Source, true);
	for (const auto& Override : Import->Config.MaterialsConfig.UberMaterialsOverrideMap)
	{
		Import->Materials.Emplace(Override.Value);
	}
	LoadNextMesh();
}

void UC2UAgentImportTask::LoadNextMesh()
{
	const FglTFRuntimeNode& Node = Import->Nodes[Import->Result.Num()].Node;
	FglTFRuntimeSkeletalMeshAsync Done;
	Done.BindUFunction(this, GET_FUNCTION_NAME_CHECKED(UC2UAgentImportTask, OnMeshReady));
	Import->Source->LoadSkeletalMeshAsync(Node.MeshIndex, Node.SkinIndex, Done, Import->Config);
}

void UC2UAgentImportTask::OnMeshReady(USkeletalMesh* Mesh)
{
	if (Import->Waiters.IsEmpty())
	{
		Finish(TEXT("request cancelled"));
		return;
	}
	const FAgentMeshNode& Entry = Import->Nodes[Import->Result.Num()];
	if (!Mesh || Mesh->GetMaterials().IsEmpty() || Import->Source->HasErrors() || !HasAgentRig(Mesh->GetRefSkeleton()))
	{
		Finish(FString::Printf(TEXT("could not load a compatible skin and materials for %s"), *Entry.Node.Name));
		return;
	}
	ExtendAgentBounds(*Mesh, true);
	C2U::CompressMeshTextures(Mesh);
	Import->Meshes.Emplace(Mesh);
	Import->Result.Add({Mesh, Entry.Transform, Entry.bSleeve, Entry.bWorldBody});
	if (Import->Result.Num() == Import->Nodes.Num())
	{
		Finish(FString());
		return;
	}
	LoadNextMesh();
}

void UC2UAgentImportTask::Finish(const FString& Error)
{
	// Free the active slot but keep the task alive through notification.
	const TStrongObjectPtr<UC2UAgentImportTask> Finished = MoveTemp(ActiveAgentImport);
	const TSharedPtr<FC2UAgentImport> Completed = MoveTemp(Finished->Import);
	const bool bSucceeded = Error.IsEmpty();
	if (bSucceeded)
	{
		const FString Key = Completed->Path + TEXT("|FirstPerson");
		const TArray<FModelMesh>* Cached = ModelCache.Find(Key);
		if (!Cached || !HasLiveMeshes(*Cached))
		{
			PinAgent(Key, Completed->Result);
			ModelCache.Add(Key, MoveTemp(Completed->Result));
		}
	}
	else if (!Completed->Waiters.IsEmpty())
	{
		UE_LOG(LogC2UAgentModel, Warning, TEXT("%s: %s"), *Completed->Path, *Error);
	}
	for (const TWeakObjectPtr<UC2UAgentModel>& Waiter : Completed->Waiters)
	{
		if (UC2UAgentModel* Agent = Waiter.Get(); Agent && Agent->IsRegistered()
			&& Agent->FirstPersonPath == Completed->Path
			&& Agent->FirstPersonLoadState == UC2UAgentModel::EFirstPersonLoadState::Pending)
		{
			Agent->FirstPersonLoadState = bSucceeded ? UC2UAgentModel::EFirstPersonLoadState::Unloaded
				: UC2UAgentModel::EFirstPersonLoadState::Failed;
			if (bSucceeded)
			{
				if (AC2UPlayerProxy* Proxy = Cast<AC2UPlayerProxy>(Agent->GetOwner()))
				{
					Proxy->RequestPovAssetRefresh();
				}
			}
		}
	}
	StartNext();
}

UC2UAgentModel::UC2UAgentModel()
{
	PrimaryComponentTick.bCanEverTick = false;
}

#if WITH_EDITOR && 0
bool UC2UAgentModel::BuildNativeCache(const FString& GltfPath, FString& OutError)
{
	OutError.Reset();
	const FString Key = AgentCacheKey(GltfPath);
	TArray<FModelMesh> Existing;
	if (LoadNativeView(Key, false, Existing) && LoadNativeView(Key, true, Existing))
	{
		return true;
	}

	TStrongObjectPtr<UglTFRuntimeAsset> Source(LoadAgentSource(GltfPath));
	if (!Source)
	{
		OutError = TEXT("could not read glTF");
		return false;
	}
	const FString Directory = AgentCacheDirectory() / Key;
	IFileManager& Files = IFileManager::Get();
	if (!Files.DirectoryExists(*Directory) && !Files.MakeDirectory(*Directory, true))
	{
		OutError = TEXT("could not create agent cache directory");
		return false;
	}
	MountAgentCache();

	TArray<uint8> Data;
	FMemoryWriter Writer(Data, /*bIsPersistent=*/true);
	int32 Version = AgentCacheVersion;
	Writer << Version;
	for (bool bFirstPerson : { false, true })
	{
		TArray<FModelMesh> View;
		if (!ImportModel(*Source, bFirstPerson, View, OutError,
			[&](USkeletalMesh& Mesh, const FglTFRuntimeNode&, const FglTFRuntimeSkeletalMeshConfig&)
			{
				if (!HasAgentRig(Mesh.GetRefSkeleton()))
				{
					OutError = TEXT("incompatible agent rig");
					return false;
				}
				const FString MeshName = AgentMeshName(bFirstPerson, View.Num());
				const FString Package = (FString(AgentCacheMount) + Key) / MeshName;
				return C2U::SaveNativeSkeletalMesh(Mesh, Package, OutError);
			}))
		{
			return false;
		}
		int32 Count = View.Num();
		if (Count > MaxCachedAgentMeshes)
		{
			OutError = TEXT("too many agent mesh parts");
			return false;
		}
		Writer << Count;
		for (FModelMesh& Entry : View)
		{
			uint8 Flags = Entry.bFirstPersonSleeve ? 1 : Entry.bWorldBody ? 2 : 0;
			Writer << Entry.NodeTransform << Flags;
		}
	}

	if (AgentCacheKey(GltfPath) != Key)
	{
		OutError = TEXT("agent source changed during the bake");
		return false;
	}
	const FString Manifest = Directory / TEXT("manifest.bin");
	const FString Stage = Manifest + TEXT(".tmp");
	if (!FFileHelper::SaveArrayToFile(Data, *Stage) || !Files.Move(*Manifest, *Stage))
	{
		OutError = TEXT("could not publish agent cache metadata");
		return false;
	}
	const FString FirstPersonKey = GltfPath + TEXT("|FirstPerson");
	ModelCache.Remove(GltfPath);
	ModelCache.Remove(FirstPersonKey);
	PinnedAgents.RemoveAll([&](const FPinnedAgent& Pin) { return Pin.Key == GltfPath || Pin.Key == FirstPersonKey; });
	UE_LOG(LogC2UAgentModel, Display, TEXT("Saved original agent to UE cache: %s"), *GltfPath);
	return true;
}
#endif

bool UC2UAgentModel::LoadModel(const FString& GltfPath, bool bFirstPerson, TArray<FMeshBinding>& OutBindings,
	TArray<TObjectPtr<UPoseableMeshComponent>>& OutMeshes, bool bAsyncImport)
{
	AActor* Owner = GetOwner();
	if (!Owner || !Owner->GetRootComponent() || !IFileManager::Get().FileExists(*GltfPath))
	{
		return false;
	}
	UC2UWetnessSubsystem::UseInWorld(GetWorld());

	for (auto It = ModelCache.CreateIterator(); It; ++It)
	{
		if (!HasLiveMeshes(It.Value()))
		{
			It.RemoveCurrent();
		}
	}
	const FString CacheKey = bFirstPerson ? GltfPath + TEXT("|FirstPerson") : GltfPath;
	TArray<FModelMesh> Imported;
	const TArray<FModelMesh>* Model = ModelCache.Find(CacheKey);
	if (!Model)
	{
		FString Error;
#if WITH_EDITOR
		if (LoadNativeView(AgentCacheKey(GltfPath), bFirstPerson, Imported))
		{
			UE_LOG(LogC2UAgentModel, Verbose, TEXT("Loaded original agent from UE cache: %s"), *GltfPath);
		}
#endif
		if (Imported.IsEmpty() && bFirstPerson && bAsyncImport)
		{
			FirstPersonLoadState = EFirstPersonLoadState::Pending;
			UC2UAgentImportTask::Request(*this, GltfPath);
			return false;
		}
		if (Imported.IsEmpty() && !ImportModel(GltfPath, bFirstPerson, Imported, Error))
		{
			UE_LOG(LogC2UAgentModel, Warning, TEXT("%s: %s"), *GltfPath, *Error);
			return false;
		}
		Model = &Imported;
	}

	PinAgent(CacheKey, *Model);
	for (const FModelMesh& Entry : *Model)
	{
		USkeletalMesh* Asset = Entry.Asset.Get();
		const FReferenceSkeleton& Skeleton = Asset->GetRefSkeleton();
		FMeshBinding& Binding = OutBindings.AddDefaulted_GetRef();
		Binding.NodeTransform = Entry.NodeTransform;
		Binding.bFirstPersonSleeve = Entry.bFirstPersonSleeve;
		Binding.bWorldBody = Entry.bWorldBody;
		if (OutBindings.Num() > 1 && Binding.NodeTransform.Equals(OutBindings[0].NodeTransform))
		{
			const FReferenceSkeleton& Primary = (*Model)[0].Asset->GetRefSkeleton();
			Binding.bSharesPrimaryRig = Skeleton.GetNum() == Primary.GetNum();
			for (int32 Bone = 0; Binding.bSharesPrimaryRig && Bone < Skeleton.GetNum(); ++Bone)
			{
				Binding.bSharesPrimaryRig = Skeleton.GetBoneName(Bone) == Primary.GetBoneName(Bone)
					&& Skeleton.GetParentIndex(Bone) == Primary.GetParentIndex(Bone)
					&& Skeleton.GetRefBonePose()[Bone].Equals(Primary.GetRefBonePose()[Bone], 0.00001f);
			}
		}
		TArray<int32> PartIndices;
		for (FName Name : PartBones)
		{
			PartIndices.Add(Skeleton.FindBoneIndex(Name));
		}
		Binding.SpineBones = FIntVector(Skeleton.FindBoneIndex(TEXT("spine_0")),
			Skeleton.FindBoneIndex(TEXT("spine_2")), Skeleton.FindBoneIndex(TEXT("spine_3")));
		Binding.HeadBone = Skeleton.FindBoneIndex(TEXT("head_0"));
		if (PartIndices.Contains(INDEX_NONE) || Binding.SpineBones.GetMin() == INDEX_NONE || Binding.HeadBone == INDEX_NONE)
		{
			UE_LOG(LogC2UAgentModel, Warning, TEXT("%s: incompatible player skeleton"), *GltfPath);
			OutBindings.Reset();
			return false;
		}

		const TArray<FTransform>& LocalPose = Skeleton.GetRefBonePose();
		for (int32 BoneIndex = 0; BoneIndex < LocalPose.Num(); ++BoneIndex)
		{
			const int32 Parent = Skeleton.GetParentIndex(BoneIndex);
			Binding.ReferencePose.Add(Parent == INDEX_NONE ? LocalPose[BoneIndex] : LocalPose[BoneIndex] * Binding.ReferencePose[Parent]);
		}
		for (int32 PartIndex = 0; PartIndex < AgentPartCount; ++PartIndex)
		{
			const int32 BoneIndex = PartIndices[PartIndex];
			const FQuat PartFrame = ReferencePartRotation(static_cast<EPart>(PartIndex), Skeleton,
				Binding.ReferencePose, Binding.NodeTransform, BoneIndex);
			const FQuat BoneFrame = Binding.NodeTransform.GetRotation() * Binding.ReferencePose[BoneIndex].GetRotation();
			Binding.Bones.Add({BoneIndex, (PartFrame.Inverse() * BoneFrame).GetNormalized()});
		}
	}

	if (!Imported.IsEmpty())
	{
		ModelCache.Add(CacheKey, Imported);
	}
	for (const FModelMesh& Entry : *Model)
	{
		UPoseableMeshComponent* Mesh = NewObject<UPoseableMeshComponent>(Owner, NAME_None, RF_Transient);
		Mesh->SetupAttachment(Owner->GetRootComponent());
		Mesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		Mesh->SetCanEverAffectNavigation(false);
		Mesh->SetVisibility(false);
		if (bFirstPerson)
		{
			if (GltfPath.Contains(TEXT("/gloves/")) && !Entry.bFirstPersonSleeve)
			{
				Mesh->ComponentTags.Add(TEXT("C2U.POV.RecordedGloves"));
			}
			Mesh->SetOnlyOwnerSee(true);
			if (Entry.bFirstPersonSleeve)
			{
				Mesh->ComponentTags.Add(TEXT("C2U.POV.Sleeve"));
			}
			Mesh->SetFirstPersonPrimitiveType(EFirstPersonPrimitiveType::FirstPerson);
			Mesh->SetCastShadow(false);
			Mesh->SetVisibleInRayTracing(false);
		}
		Mesh->SetSkinnedAssetAndUpdate(Entry.Asset.Get());
		Owner->AddInstanceComponent(Mesh);
		Mesh->RegisterComponent();
		Mesh->SetComponentTickEnabled(false);
		OutMeshes.Add(Mesh);
	}
	return true;
}

void UC2UAgentModel::ApplyRifleGripFingers(const FReferenceSkeleton& Skeleton, FMeshBinding& Binding,
	TArray<FTransform>& LocalPose, double RightWeight, double LeftWeight)
{
	if (Binding.CachedRifleGrip != HandTargets.Grip)
	{
		Binding.CachedRifleGrip = HandTargets.Grip;
		Binding.RifleGripFingers.Reset();
		if (HandTargets.Grip)
		{
			const FQuat Turn = WeaponToAgentHalfTurn();
			const FQuat InverseTurn = Turn.Inverse();
			for (const auto& Finger : HandTargets.Grip->Fingers)
			{
				const int32 Bone = Skeleton.FindBoneIndex(Finger.Key);
				if (Bone != INDEX_NONE)
				{
					Binding.RifleGripFingers.Add({Bone, (Turn * Finger.Value * InverseTurn).GetNormalized(),
						Finger.Key.ToString().EndsWith(TEXT("_R"))});
				}
			}
		}
	}
	for (const FGripFinger& Finger : Binding.RifleGripFingers)
	{
		const double Weight = Finger.bRight ? RightWeight : LeftWeight;
		FTransform& Bone = LocalPose[Finger.BoneIndex];
		Bone.SetRotation(Weight >= 1.0 ? Finger.Rotation
			: FQuat::Slerp(Bone.GetRotation(), Finger.Rotation, Weight).GetNormalized());
	}
}

bool UC2UAgentModel::IsWorldAppearanceCached(const FString& GltfPath)
{
	const auto* Meshes = ModelCache.Find(GltfPath);
	return Meshes && HasLiveMeshes(*Meshes);
}

bool UC2UAgentModel::ApplyPose(const FString& GltfPath, const TArray<FC2UPlayerRagdollPart>& Parts,
	const C2U::FLocomotionState* Locomotion)
{
	bUsingOriginalLocomotion = false;
	if (GltfPath.IsEmpty() || !IsRegistered())
	{
		ClearThirdPerson();
		return false;
	}
	if (RequestedPath != GltfPath)
	{
		ClearThirdPerson();
		// Retain a failed request as well, so a broken cache entry is not parsed every replay frame.
		RequestedPath = GltfPath;
		if (!LoadModel(GltfPath, false, Bindings, Meshes))
		{
			return false;
		}
	}
	if (Meshes.IsEmpty())
	{
		return false;
	}

	const FC2UPlayerRagdollPart* Source[AgentPartCount] = {};
	for (const FC2UPlayerRagdollPart& Part : Parts)
	{
		const int32 Index = static_cast<int32>(Part.Part);
		if (Part.bSimulated && Index < AgentPartCount && IsValid(Part.Mesh))
		{
			Source[Index] = &Part;
		}
	}
	for (const FC2UPlayerRagdollPart* Part : Source)
	{
		if (!Part || Part->JointWorldLocation.ContainsNaN() || Part->Mesh->GetComponentQuat().ContainsNaN())
		{
			SetModelVisibility(Meshes, false);
			RestoreFallback();
			return false;
		}
	}

	const FC2UPlayerRagdollPart& Pelvis = *Source[static_cast<int32>(EPart::Pelvis)];
	const FC2UPlayerRagdollPart& Spine = *Source[static_cast<int32>(EPart::Spine)];
	const FC2UPlayerRagdollPart& Head = *Source[static_cast<int32>(EPart::Head)];
	TOptional<FTransform> RightHandWorld;
	bool bPrimaryNativePose = false;
	TOptional<FTransform> LeftInRight;
	TOptional<FVector> BoreInRight;
	TOptional<FVector> ReloadWristInRight;
	double ReloadWeight = 0.0;
	static const FName RifleSet(TEXT("rifle"));
	if (Locomotion && Locomotion->WeaponSet == RifleSet && HandTargets.Right && HandTargets.Left
		&& HandTargets.Right->IsValid() && HandTargets.Left->IsValid())
	{
		// These targets were computed before native locomotion mounted the weapon. The
		// relative pose is invariant to that re-mount, including pitch and body yaw.
		LeftInRight = HandTargets.Left->GetRelativeTransform(*HandTargets.Right);
		if (AC2UPlayerProxy* Proxy = Cast<AC2UPlayerProxy>(GetOwner()))
		{
			if (const TOptional<FTransform> Barrel = Proxy->GetVisualMuzzle(false))
			{
				BoreInRight = HandTargets.Right->InverseTransformVectorNoScale(Barrel->GetUnitAxis(EAxis::X));
			}
		}
		ReloadWeight = ReloadReleaseWeight(*Locomotion);
		if (ReloadWeight > UE_SMALL_NUMBER)
		{
			const FVector& ProxyWrist = Source[static_cast<int32>(EPart::HandLeft)]->JointWorldLocation;
			// The proxy wrist already includes its own release ramp. Transfer that motion
			// into the native right-hand frame without moving the torso or weapon mount.
			ReloadWristInRight = HandTargets.Right->InverseTransformPosition(ProxyWrist);
		}
	}
	for (int32 MeshIndex = 0; MeshIndex < Meshes.Num(); ++MeshIndex)
	{
		UPoseableMeshComponent& Mesh = *Meshes[MeshIndex];
		FMeshBinding& Binding = Bindings[MeshIndex];
		const FReferenceSkeleton& Skeleton = Mesh.GetSkinnedAsset()->GetRefSkeleton();
		if (MeshIndex > 0 && Binding.bSharesPrimaryRig && bPrimaryNativePose)
		{
			// Identical skeletons can share the solved body pose, including the rifle grip.
			const UPoseableMeshComponent& PrimaryMesh = *Meshes[0];
			Mesh.SetWorldTransform(PrimaryMesh.GetComponentTransform());
			Mesh.SetOwnerNoSee(Head.Mesh->bOwnerNoSee);
			Mesh.BoneSpaceTransforms = PrimaryMesh.BoneSpaceTransforms;
			Mesh.RefreshBoneTransforms();
			continue;
		}
		// Sample directly into the mesh's bone buffer; the sampler overwrites it on success.
		TArray<FTransform>& OriginalPose = Mesh.BoneSpaceTransforms;
		float LeftDrawWeight = 0.0f, ThrowWeight = 0.0f;
		if (Locomotion && C2U::SampleLocomotion(Skeleton, *Locomotion, OriginalPose, &LeftDrawWeight, &ThrowWeight))
		{
			FTransform BodyWorld = GetOwner()->GetActorTransform();
			BodyWorld.SetRotation((FQuat(FVector::UpVector, FMath::DegreesToRadians(Locomotion->BodyYawOffset))
				* BodyWorld.GetRotation()).GetNormalized());
			const FTransform MeshWorld = Binding.NodeTransform * BodyWorld;
			Mesh.SetWorldTransform(MeshWorld);
			Mesh.SetOwnerNoSee(Head.Mesh->bOwnerNoSee);
			// The original worldmodel graph layers Aim IK over locomotion. Distribute the
			// recorded pitch before solving the weapon mount from the animated hand.
			const FName AimBones[] = { FName(TEXT("spine_1")), FName(TEXT("spine_3")), FName(TEXT("neck_0")), FName(TEXT("head_0")) };
			const double Weights[] = { 0.18, 0.32, 0.19, 0.31 };
			const double AimPitch = FMath::Clamp(static_cast<double>(Locomotion->AimPitch), -80.0, 80.0);
			const FVector AimAxis = MeshWorld.InverseTransformVectorNoScale(-GetOwner()->GetActorRightVector());
			const FVector UpAxis = MeshWorld.InverseTransformVectorNoScale(FVector::UpVector);
			const double AimYaw = FMath::Clamp(-static_cast<double>(Locomotion->BodyYawOffset), -75.0, 75.0);
			const FVector AimDirection = FRotator(AimPitch, GetOwner()->GetActorRotation().Yaw, 0.0).Vector();
			for (int32 AimIndex = 0; AimIndex < UE_ARRAY_COUNT(AimBones); ++AimIndex)
			{
				const int32 Bone = Skeleton.FindBoneIndex(AimBones[AimIndex]);
				if (Bone == INDEX_NONE)
				{
					continue;
				}
				FQuat ParentRotation = FQuat::Identity;
				for (int32 Parent = Skeleton.GetParentIndex(Bone); Parent != INDEX_NONE; Parent = Skeleton.GetParentIndex(Parent))
				{
					ParentRotation = OriginalPose[Parent].GetRotation() * ParentRotation;
				}
				const FQuat Pitch(ParentRotation.UnrotateVector(AimAxis), FMath::DegreesToRadians(AimPitch * Weights[AimIndex]));
				const FQuat Yaw(ParentRotation.UnrotateVector(UpAxis), FMath::DegreesToRadians(AimYaw * Weights[AimIndex]));
				OriginalPose[Bone].SetRotation((Yaw * Pitch * OriginalPose[Bone].GetRotation()).GetNormalized());
			}
			if (BoreInRight)
			{
				const int32 Wrist = Binding.Bones[static_cast<int32>(EPart::HandRight)].BoneIndex;
				const FTransform WristParent = AccumulateBone(Skeleton, OriginalPose, Skeleton.GetParentIndex(Wrist));
				const FTransform ParentWorld = WristParent * MeshWorld;
				const FQuat AnimatedLocal = OriginalPose[Wrist].GetRotation();
				const FVector CurrentBore = AnimatedLocal.RotateVector(*BoreInRight).GetSafeNormal();
				const FVector DesiredBore = ParentWorld.InverseTransformVectorNoScale(AimDirection).GetSafeNormal();
				const FQuat AimCorrection = FQuat::FindBetweenNormals(CurrentBore, DesiredBore);
				const double AimWeight = (1.0 - LeftDrawWeight) * (1.0 - ReloadWeight) * (1.0 - ThrowWeight);
				OriginalPose[Wrist].SetRotation((FQuat::Slerp(FQuat::Identity, AimCorrection, AimWeight) * AnimatedLocal).GetNormalized());
			}
			if (!RightHandWorld)
			{
				bUsingOriginalLocomotion = true;
				const int32 HandBone = Binding.Bones[static_cast<int32>(EPart::HandRight)].BoneIndex;
				RightHandWorld = AccumulateBone(Skeleton, OriginalPose, HandBone) * MeshWorld;
				// The weapon mount is rigid. Use unit scale to reconstruct grip offsets in cm.
				RightHandWorld->SetScale3D(FVector::OneVector);
				if (AC2UPlayerProxy* Proxy = Cast<AC2UPlayerProxy>(GetOwner()))
				{
					Proxy->AlignWorldWeaponToHand(*RightHandWorld);
				}
			}
			if (LeftInRight)
			{
				// Project both meshes onto the one weapon frame mounted to the primary right hand.
				const double GripWeight = (1.0 - LeftDrawWeight) * (1.0 - ThrowWeight);
				const double ActiveReloadWeight = ReloadWeight * GripWeight;
				const FTransform Grip = (*LeftInRight * *RightHandWorld).GetRelativeTransform(MeshWorld);
				TOptional<FVector> ReloadWrist;
				if (ReloadWristInRight)
				{
					ReloadWrist = MeshWorld.InverseTransformPosition(RightHandWorld->TransformPosition(*ReloadWristInRight));
				}
				if (GripWeight > UE_SMALL_NUMBER)
				{
					SolveSupportArm(Skeleton, OriginalPose,
						Binding.Bones[static_cast<int32>(EPart::UpperArmLeft)].BoneIndex,
						Binding.Bones[static_cast<int32>(EPart::ForearmLeft)].BoneIndex,
						Binding.Bones[static_cast<int32>(EPart::HandLeft)].BoneIndex,
						Grip, ReloadWrist, GripWeight, ActiveReloadWeight);
					ApplyRifleGripFingers(Skeleton, Binding, OriginalPose, GripWeight, GripWeight * (1.0 - ReloadWeight));
				}
			}
			else if (HandTargets.Right && HandTargets.Grip)
			{
				// One-handed items still have an authored right-hand grip (including the knife ring).
				ApplyRifleGripFingers(Skeleton, Binding, OriginalPose, (1.0 - LeftDrawWeight) * (1.0 - ThrowWeight), 0.0);
			}
			bPrimaryNativePose |= MeshIndex == 0;
			Mesh.RefreshBoneTransforms();
			continue;
		}
		const int32 PelvisBone = Binding.Bones[static_cast<int32>(EPart::Pelvis)].BoneIndex;
		const FQuat RootRotation = Pelvis.Mesh->GetComponentQuat();
		const FVector ReferenceHip = Binding.NodeTransform.TransformPosition(Binding.ReferencePose[PelvisBone].GetLocation());
		const FTransform RootTransform(RootRotation, Pelvis.JointWorldLocation - RootRotation.RotateVector(ReferenceHip));
		const FTransform MeshWorld = Binding.NodeTransform * RootTransform;
		Mesh.SetWorldTransform(MeshWorld);
		Mesh.SetOwnerNoSee(Head.Mesh->bOwnerNoSee);

		TArray<const FTransform*, TInlineAllocator<128>> Targets;
		Targets.SetNumZeroed(Binding.ReferencePose.Num());
		FTransform PoseTargets[AgentPartCount + 6];
		auto SetTarget = [&](int32 TargetIndex, int32 BoneIndex, const FVector& Location, const FQuat& Rotation)
		{
			PoseTargets[TargetIndex] = FTransform(MeshWorld.InverseTransformRotation(Rotation).GetNormalized(),
				MeshWorld.InverseTransformPosition(Location), Binding.ReferencePose[BoneIndex].GetScale3D());
			Targets[BoneIndex] = &PoseTargets[TargetIndex];
		};
		for (int32 PartIndex = 0; PartIndex < AgentPartCount; ++PartIndex)
		{
			const FBoneBinding& Bone = Binding.Bones[PartIndex];
			SetTarget(PartIndex, Bone.BoneIndex, Source[PartIndex]->JointWorldLocation,
				Source[PartIndex]->Mesh->GetComponentQuat() * Bone.SourceToBone);
		}
		for (const EPart HandPart : {EPart::HandRight, EPart::HandLeft})
		{
			const TOptional<FTransform>& Target = HandPart == EPart::HandRight ? HandTargets.Right : HandTargets.Left;
			if (Target)
			{
				const int32 Hand = static_cast<int32>(HandPart);
				SetTarget(Hand, Binding.Bones[Hand].BoneIndex, Target->GetLocation(), Target->GetRotation());
			}
		}

		// The pelvis, ribcage and head use independent frames in the proxy. Carry their
		// counter-rotation through the intermediate bones of the imported model.
		const FQuat SpineRotation = Spine.Mesh->GetComponentQuat();
		const FQuat HeadRotation = Head.Mesh->GetComponentQuat();
		const int32 ExtraBones[] = { Binding.SpineBones.X, Binding.SpineBones.Y, Binding.SpineBones.Z, Binding.HeadBone };
		const FQuat ExtraRotations[] = {
			FQuat::Slerp(RootRotation, SpineRotation, 0.46), SpineRotation, SpineRotation, HeadRotation
		};
		const FVector& Hip = Pelvis.JointWorldLocation;
		const FVector& Waist = Spine.JointWorldLocation;
		const FVector& Neck = Head.JointWorldLocation;
		const FVector ExtraPositions[] = {
			FMath::Lerp(Hip, Waist, 0.34),
			FMath::Lerp(Waist, Neck, 0.33),
			FMath::Lerp(Waist, Neck, 0.72),
			Neck + HeadRotation.GetAxisZ() * 13.0
		};
		const FQuat NodeRotation = Binding.NodeTransform.GetRotation();
		for (int32 Index = 0; Index < UE_ARRAY_COUNT(ExtraBones); ++Index)
		{
			const int32 BoneIndex = ExtraBones[Index];
			SetTarget(AgentPartCount + Index, BoneIndex, ExtraPositions[Index],
				ExtraRotations[Index] * NodeRotation * Binding.ReferencePose[BoneIndex].GetRotation());
		}

		// Drive the clavicle between the ribcage and each solved shoulder. This keeps the vest
		// and sleeves connected as the arms follow the weapon and the ribcage twists.
		const EPart UpperArms[] = { EPart::UpperArmLeft, EPart::UpperArmRight };
		static const FName ClavicleNames[] = { TEXT("clavicle_L"), TEXT("clavicle_R") };
		for (int32 Side = 0; Side < UE_ARRAY_COUNT(UpperArms); ++Side)
		{
			const int32 PartIndex = static_cast<int32>(UpperArms[Side]);
			const int32 ArmBone = Binding.Bones[PartIndex].BoneIndex;
			const int32 Clavicle = Skeleton.GetParentIndex(ArmBone);
			if (Clavicle == INDEX_NONE || Targets[Clavicle] || Skeleton.GetBoneName(Clavicle) != ClavicleNames[Side])
			{
				continue;
			}
			const FVector ToShoulder = Binding.NodeTransform.TransformVector(
				Binding.ReferencePose[ArmBone].GetLocation() - Binding.ReferencePose[Clavicle].GetLocation());
			SetTarget(AgentPartCount + UE_ARRAY_COUNT(ExtraBones) + Side, Clavicle,
				Source[PartIndex]->JointWorldLocation - SpineRotation.RotateVector(ToShoulder),
				SpineRotation * NodeRotation * Binding.ReferencePose[Clavicle].GetRotation());
		}

		const TMap<int32, FQuat> Fingers = GripFingers(Mesh, HandTargets);
		ApplyBoneTargets(Mesh, MakeArrayView(Targets.GetData(), Targets.Num()), &Fingers);
	}

	TSet<TWeakObjectPtr<UStaticMeshComponent>> CurrentFallback;
	for (const FC2UPlayerRagdollPart& Part : Parts)
	{
		if (IsValid(Part.Mesh))
		{
			const TWeakObjectPtr<UStaticMeshComponent> Piece(Part.Mesh);
			CurrentFallback.Add(Piece);
			FallbackVisibility.FindOrAdd(Piece, Part.Mesh->GetVisibleFlag());
			if (Part.Mesh->GetVisibleFlag())
			{
				Part.Mesh->SetVisibility(false);
			}
		}
	}
	for (auto It = FallbackVisibility.CreateIterator(); It; ++It)
	{
		if (!CurrentFallback.Contains(It.Key()))
		{
			if (UStaticMeshComponent* Piece = It.Key().Get())
			{
				Piece->SetVisibility(It.Value());
			}
			It.RemoveCurrent();
		}
	}
	SetModelVisibility(Meshes, true);
	return true;
}

bool UC2UAgentModel::ApplyFirstPersonPose(const FString& GltfPath, const TArray<FC2UPlayerRagdollPart>& Parts,
	USceneComponent& Camera, const TMap<FName, FTransform>* NativeBones,
	const TMap<FName, FQuat>* NativeFingers, bool bAsyncImport)
{
	bHaveRainFrames = false;
	if (!IsRegistered() || GltfPath.IsEmpty() || FirstPersonPath != GltfPath || bFirstPersonAsyncImport != bAsyncImport)
	{
		ClearFirstPerson();
		if (!IsRegistered() || GltfPath.IsEmpty())
		{
			return false;
		}
		FirstPersonPath = GltfPath;
		bFirstPersonAsyncImport = bAsyncImport;
	}
	if (FirstPersonLoadState == EFirstPersonLoadState::Unloaded)
	{
		FirstPersonLoadState = EFirstPersonLoadState::Failed;
		if (LoadModel(GltfPath, true, FirstPersonBindings, FirstPersonMeshes, bAsyncImport))
		{
			FirstPersonLoadState = EFirstPersonLoadState::Ready;
		}
	}
	if (FirstPersonLoadState != EFirstPersonLoadState::Ready)
	{
		return false;
	}

	constexpr EPart ArmParts[] = { EPart::UpperArmLeft, EPart::ForearmLeft, EPart::HandLeft,
		EPart::UpperArmRight, EPart::ForearmRight, EPart::HandRight };
	const FC2UPlayerRagdollPart* Source[UE_ARRAY_COUNT(ArmParts)] = {};
	for (const FC2UPlayerRagdollPart& Part : Parts)
	{
		for (int32 Index = 0; Index < UE_ARRAY_COUNT(ArmParts); ++Index)
		{
			if (Part.Part == ArmParts[Index] && IsValid(Part.Mesh) && !Part.JointWorldLocation.ContainsNaN()
				&& !Part.Mesh->GetComponentQuat().ContainsNaN())
			{
				Source[Index] = &Part;
			}
		}
	}
	if (!Source[1] || !Source[2] || !Source[4] || !Source[5])
	{
		SetModelVisibility(FirstPersonMeshes, false);
		return false;
	}

	const FTransform CameraWorld = Camera.GetComponentTransform();
	FVector Locations[UE_ARRAY_COUNT(ArmParts)];
	FQuat Rotations[UE_ARRAY_COUNT(ArmParts)];
	for (int32 Index = 0; Index < UE_ARRAY_COUNT(ArmParts); ++Index)
	{
		if (Source[Index])
		{
			Locations[Index] = Source[Index]->JointWorldLocation;
			Rotations[Index] = Source[Index]->Mesh->GetComponentQuat();
		}
		else
		{
			// The current viewmodel has a visible forearm and glove on each side. Extend the upper arm behind the view.
			const FVector Rearward = CameraWorld.TransformVectorNoScale(FVector(-24.0, Index == 0 ? 4.0 : -4.0, -12.0));
			Locations[Index] = Source[Index + 1]->JointWorldLocation + Rearward;
			Rotations[Index] = FRotationMatrix::MakeFromZY(Rearward, CameraWorld.GetUnitAxis(EAxis::Y)).ToQuat();
		}
	}

	bool bAnchoredSleeve = false;
	for (int32 MeshIndex = 0; MeshIndex < FirstPersonMeshes.Num(); ++MeshIndex)
	{
		UPoseableMeshComponent& Mesh = *FirstPersonMeshes[MeshIndex];
		const FMeshBinding& Binding = FirstPersonBindings[MeshIndex];
		const FTransform MeshWorld = Binding.NodeTransform * CameraWorld;
		if (Mesh.GetAttachParent() != &Camera)
		{
			Mesh.AttachToComponent(&Camera, FAttachmentTransformRules::KeepWorldTransform);
		}
		Mesh.SetWorldTransform(MeshWorld);

		TArray<const FTransform*, TInlineAllocator<128>> Targets;
		Targets.SetNumZeroed(Binding.ReferencePose.Num());
		FTransform PoseTargets[UE_ARRAY_COUNT(ArmParts)];
		TMap<int32, FTransform> SleeveTargets;
		SleeveTargets.Reserve(14);
		for (int32 Index = 0; Index < UE_ARRAY_COUNT(ArmParts); ++Index)
		{
			const FBoneBinding& Bone = Binding.Bones[static_cast<int32>(ArmParts[Index])];
			const TOptional<FTransform>& Grip = ArmParts[Index] == EPart::HandRight ? FirstPersonHandTargets.Right
				: ArmParts[Index] == EPart::HandLeft ? FirstPersonHandTargets.Left : TOptional<FTransform>();
			const FQuat BoneRotation = Grip ? Grip->GetRotation() : Rotations[Index] * Bone.SourceToBone;
			const FVector BoneLocation = Grip ? Grip->GetLocation() : Locations[Index];
			PoseTargets[Index] = FTransform(MeshWorld.InverseTransformRotation(BoneRotation).GetNormalized(),
				MeshWorld.InverseTransformPosition(BoneLocation), Binding.ReferencePose[Bone.BoneIndex].GetScale3D());
			Targets[Bone.BoneIndex] = &PoseTargets[Index];
		}
		TMap<int32, FQuat> Fingers;
		if (NativeBones)
		{
			for (int32 Index = 0; Index < UE_ARRAY_COUNT(ArmParts); ++Index)
			{
				const int32 PartIndex = static_cast<int32>(ArmParts[Index]);
				const int32 BoneIndex = Binding.Bones[PartIndex].BoneIndex;
				static const FName ShoulderLeft(TEXT("armUpperShoulder_L"));
				static const FName ShoulderRight(TEXT("armUpperShoulder_R"));
				const FName Name = ArmParts[Index] == EPart::UpperArmLeft ? ShoulderLeft
					: ArmParts[Index] == EPart::UpperArmRight ? ShoulderRight : PartBones[PartIndex];
				if (const FTransform* Sample = NativeBones->Find(Name))
				{
					PoseTargets[Index] = (*Sample * CameraWorld).GetRelativeTransform(MeshWorld);
					PoseTargets[Index].SetScale3D(Binding.ReferencePose[BoneIndex].GetScale3D());
				}
			}
			if (NativeFingers)
			{
				const FReferenceSkeleton& Skeleton = Mesh.GetSkinnedAsset()->GetRefSkeleton();
				for (const auto& Pair : *NativeFingers)
				{
					const int32 BoneIndex = Skeleton.FindBoneIndex(Pair.Key);
					if (BoneIndex != INDEX_NONE)
					{
						Fingers.Add(BoneIndex, Pair.Value);
					}
				}
			}
		}
		else
		{
			Fingers = GripFingers(Mesh, FirstPersonHandTargets);
		}
		if (Binding.bFirstPersonSleeve)
		{
			// Place the shoulder end behind the camera while keeping the original elbow
			// and wrist. The cuff stays on the hand when the upper cloth leaves the frame.
			for (int32 Side = 0; Side < 2; ++Side)
			{
				FTransform& Upper = PoseTargets[Side * 3];
				const FVector Elbow = PoseTargets[Side * 3 + 1].GetLocation();
				const FVector Shoulder = Upper.GetLocation();
				FVector CameraSpace = CameraWorld.InverseTransformPosition(MeshWorld.TransformPosition(Shoulder));
				CameraSpace.X = FMath::Min(CameraSpace.X, -6.0);
				CameraSpace.Z = FMath::Min(CameraSpace.Z, -17.0);
				const FVector Clipped = MeshWorld.InverseTransformPosition(CameraWorld.TransformPosition(CameraSpace));
				const FQuat Reorient = FQuat::FindBetweenVectors(Elbow - Shoulder, Elbow - Clipped);
				Upper.SetLocation(Clipped);
				Upper.SetRotation((Reorient * Upper.GetRotation()).GetNormalized());
			}
		}
		// The agent sleeves use the worldmodel rig. Their shoulder and vest vertices
		// also have weights on the clavicles, scapulae and spine, which otherwise stay
		// at the standing character's origin while the hands move to the camera.
		const FReferenceSkeleton& Skeleton = Mesh.GetSkinnedAsset()->GetRefSkeleton();
		const FTransform ShoulderFrames[] = {
			Binding.ReferencePose[Binding.Bones[static_cast<int32>(EPart::UpperArmLeft)].BoneIndex],
			Binding.ReferencePose[Binding.Bones[static_cast<int32>(EPart::UpperArmRight)].BoneIndex]
		};
		const FTransform SharedReference(FQuat::Slerp(ShoulderFrames[0].GetRotation(), ShoulderFrames[1].GetRotation(), 0.5),
			(ShoulderFrames[0].GetLocation() + ShoulderFrames[1].GetLocation()) * 0.5);
		const FTransform SharedPose(SharedReference.GetRotation(), (PoseTargets[0].GetLocation() + PoseTargets[3].GetLocation()) * 0.5);
		const auto Anchor = [&](const FName BoneName, const FTransform& Reference, const FTransform& Pose)
		{
			const int32 BoneIndex = Skeleton.FindBoneIndex(BoneName);
			if (BoneIndex != INDEX_NONE)
			{
				SleeveTargets.Add(BoneIndex, Binding.ReferencePose[BoneIndex].GetRelativeTransform(Reference) * Pose);
			}
		};
		for (const FName Bone : {FName(TEXT("spine_1")), FName(TEXT("spine_2")), FName(TEXT("spine_3")), FName(TEXT("neck_0"))})
		{
			Anchor(Bone, SharedReference, SharedPose);
		}
		for (int32 Side = 0; Side < 2; ++Side)
		{
			const int32 Upper = Side * 3;
			const TCHAR* Suffix = Side == 0 ? TEXT("L") : TEXT("R");
			const FTransform Shoulder(ShoulderFrames[Side].GetRotation(), PoseTargets[Upper].GetLocation());
			Anchor(FName(*FString::Printf(TEXT("clavicle_%s"), Suffix)), ShoulderFrames[Side], Shoulder);
			Anchor(FName(*FString::Printf(TEXT("scapula_%s"), Suffix)), ShoulderFrames[Side], Shoulder);

			// Spread the wrist's axial roll across the forearm skin instead of applying
			// the whole twist at the seam between the hand and the sleeve.
			const int32 Elbow = Binding.Bones[static_cast<int32>(ArmParts[Upper + 1])].BoneIndex;
			const int32 Wrist = Binding.Bones[static_cast<int32>(ArmParts[Upper + 2])].BoneIndex;
			const FQuat RefWrist = Binding.ReferencePose[Elbow].GetRotation().Inverse() * Binding.ReferencePose[Wrist].GetRotation();
			const FQuat PoseWrist = PoseTargets[Upper + 1].GetRotation().Inverse() * PoseTargets[Upper + 2].GetRotation();
			const FQuat Roll = (PoseWrist * RefWrist.Inverse()).GetNormalized();
			const FVector ForearmAxis = Skeleton.GetRefBonePose()[Wrist].GetLocation().GetSafeNormal();
			const FVector TwistAxis = FVector::DotProduct(FVector(Roll.X, Roll.Y, Roll.Z), ForearmAxis) * ForearmAxis;
			FQuat Twist(TwistAxis.X, TwistAxis.Y, TwistAxis.Z, Roll.W);
			Twist.Normalize();
			for (int32 Segment = 0; Segment < 2; ++Segment)
			{
				const FName TwistName(*FString::Printf(TEXT("arm_lower_%s_TWIST%s"), Suffix, Segment == 0 ? TEXT("") : TEXT("1")));
				const int32 BoneIndex = Skeleton.FindBoneIndex(TwistName);
				if (BoneIndex != INDEX_NONE)
				{
					const FQuat LocalRoll = FQuat::Slerp(FQuat::Identity, Twist, (Segment + 1) / 3.0);
					Fingers.Add(BoneIndex, (LocalRoll * Skeleton.GetRefBonePose()[BoneIndex].GetRotation()).GetNormalized());
				}
			}
		}
		// Read the final targets before they go out of scope; querying the rendered bone
		// buffers here can return the previous frame when a replay tick is sought twice.
		if (!Binding.bFirstPersonSleeve || !bAnchoredSleeve)
		{
			for (int32 Side = 0; Side < 2; ++Side)
			{
				const int32 ElbowIndex = Side * 3 + 1;
				const int32 WristIndex = ElbowIndex + 1;
				const auto& ElbowBinding = Binding.Bones[static_cast<int32>(ArmParts[ElbowIndex])];
				const auto& WristBinding = Binding.Bones[static_cast<int32>(ArmParts[WristIndex])];
				const FTransform Elbow = PoseTargets[ElbowIndex] * MeshWorld;
				const FTransform Wrist = PoseTargets[WristIndex] * MeshWorld;
				const FQuat HandAxes = Wrist.GetRotation() * WristBinding.SourceToBone.Inverse();
				const FQuat ForearmAxes = Elbow.GetRotation() * ElbowBinding.SourceToBone.Inverse();
				const FVector TowardWrist = (Wrist.GetLocation() - Elbow.GetLocation()).GetSafeNormal(
					UE_SMALL_NUMBER, HandAxes.GetAxisX());
				const FVector SleeveOut = FVector::CrossProduct(TowardWrist, ForearmAxes.GetAxisY());
				if (!Binding.bFirstPersonSleeve)
				{
					RainHandFrames[Side] = FTransform(HandAxes, Wrist.GetLocation());
				}
				if (Binding.bFirstPersonSleeve || !bAnchoredSleeve)
				{
					RainForearmFrames[Side] = FTransform(FRotationMatrix::MakeFromXZ(TowardWrist, SleeveOut).ToQuat(),
						FMath::Lerp(Elbow.GetLocation(), Wrist.GetLocation(), 0.76));
				}
			}
			bAnchoredSleeve |= Binding.bFirstPersonSleeve;
		}
		for (const auto& Bone : SleeveTargets)
		{
			Targets[Bone.Key] = &Bone.Value;
		}
		ApplyBoneTargets(Mesh, MakeArrayView(Targets.GetData(), Targets.Num()), &Fingers);
	}
	SetModelVisibility(FirstPersonMeshes, true);
	bHaveRainFrames = true;
	return true;
}

bool UC2UAgentModel::GetFirstPersonRainFrames(FTransform (&Hands)[2], FTransform (&Forearms)[2]) const
{
	if (!bHaveRainFrames)
	{
		return false;
	}
	for (int32 Side = 0; Side < 2; ++Side)
	{
		Hands[Side] = RainHandFrames[Side];
		Forearms[Side] = RainForearmFrames[Side];
	}
	return true;
}

void UC2UAgentModel::SetFirstPersonHidden(bool bHidden)
{
	for (UPoseableMeshComponent* Mesh : FirstPersonMeshes)
	{
		Mesh->SetHiddenInGame(bHidden);
	}
}

bool UC2UAgentModel::ShowFirstPersonBody(bool bShow)
{
	for (int32 Index = 0; bShow && Index < Meshes.Num(); ++Index)
	{
		const FMeshBinding& Binding = Bindings[Index];
		UPoseableMeshComponent& Source = *Meshes[Index];
		if (!Binding.bWorldBody || !Source.GetVisibleFlag())
		{
			continue;
		}
		if (!FirstPersonBody)
		{
			USkinnedAsset* Asset = Source.GetSkinnedAsset();
			const FSkeletalMeshRenderData* RenderData = Asset ? Asset->GetResourceForRendering() : nullptr;
			if (!RenderData)
			{
				continue;
			}
			const auto& Materials = Asset->GetMaterials();
			TBitArray<> LowerBodyMaterials(false, Materials.Num());
			for (int32 MaterialIndex = 0; MaterialIndex < Materials.Num(); ++MaterialIndex)
			{
				const FString Name = Materials[MaterialIndex].MaterialSlotName.ToString();
				LowerBodyMaterials[MaterialIndex] = Name.Contains(TEXT("legs")) || Name.Contains(TEXT("pant"))
					|| Name.Contains(TEXT("lower_body")) || Name.Contains(TEXT("lowerbody")) || Name.Contains(TEXT("trouser"));
			}
			if (LowerBodyMaterials.Find(true) == INDEX_NONE)
			{
				continue;
			}

			AActor* Owner = GetOwner();
			FirstPersonBody = NewObject<UPoseableMeshComponent>(Owner, NAME_None, RF_Transient);
			FirstPersonBody->ComponentTags.Add(TEXT("C2U.POV.Body"));
			FirstPersonBody->SetupAttachment(Owner->GetRootComponent());
			FirstPersonBody->SetOnlyOwnerSee(true);
			FirstPersonBody->SetCastShadow(false);
			FirstPersonBody->SetVisibleInRayTracing(false);
			FirstPersonBody->SetCollisionEnabled(ECollisionEnabled::NoCollision);
			FirstPersonBody->SetCanEverAffectNavigation(false);
			FirstPersonBody->SetVisibility(false);
			FirstPersonBody->SetSkinnedAssetAndUpdate(Asset);
			Owner->AddInstanceComponent(FirstPersonBody);
			FirstPersonBody->RegisterComponent();
			FirstPersonBody->SetComponentTickEnabled(false);
			// Collapsing the spine leaves torso triangles with pelvis weights visible at
			// the waist. Omit the upper-body sections from this owner's draw instead.
			for (int32 LOD = 0; LOD < RenderData->LODRenderData.Num(); ++LOD)
			{
				const auto& Sections = RenderData->LODRenderData[LOD].RenderSections;
				const FSkeletalMeshLODInfo* LODInfo = Asset->GetLODInfo(LOD);
				for (int32 Section = 0; Section < Sections.Num(); ++Section)
				{
					const int32 Material = Sections[Section].MaterialIndex;
					const int32 Mapped = LODInfo && LODInfo->LODMaterialMap.IsValidIndex(Section)
						&& LODInfo->LODMaterialMap[Section] != INDEX_NONE ? LODInfo->LODMaterialMap[Section] : Material;
					if (LowerBodyMaterials.IsValidIndex(Mapped) && !LowerBodyMaterials[Mapped])
					{
						FirstPersonBody->ShowMaterialSection(Material, Section, false, LOD);
					}
				}
			}
		}
		FTransform BodyView = Source.GetComponentTransform();
		// Move the closed legs into the lower POV frame without changing the world model or eye.
		BodyView.AddToTranslation(GetOwner()->GetActorForwardVector() * 11.0);
		FirstPersonBody->SetWorldTransform(BodyView);
		FirstPersonBody->BoneSpaceTransforms = Source.BoneSpaceTransforms;
		FirstPersonBody->RefreshBoneTransforms();
		FirstPersonBody->SetVisibility(true);
		return true;
	}
	if (FirstPersonBody && FirstPersonBody->GetVisibleFlag())
	{
		FirstPersonBody->SetVisibility(false);
	}
	return false;
}

void UC2UAgentModel::Clear()
{
	ClearThirdPerson();
	ClearFirstPerson();
}

void UC2UAgentModel::ClearFirstPerson()
{
	if (FirstPersonLoadState == EFirstPersonLoadState::Pending)
	{
		UC2UAgentImportTask::Cancel(*this);
	}
	DestroyMeshes(FirstPersonMeshes);
	FirstPersonBindings.Reset();
	FirstPersonPath.Reset();
	FirstPersonLoadState = EFirstPersonLoadState::Unloaded;
	bHaveRainFrames = false;
}

void UC2UAgentModel::ClearThirdPerson()
{
	bUsingOriginalLocomotion = false;
	RestoreFallback();
	if (FirstPersonBody)
	{
		FirstPersonBody->DestroyComponent();
		FirstPersonBody = nullptr;
	}
	DestroyMeshes(Meshes);
	Bindings.Reset();
	RequestedPath.Reset();
}

void UC2UAgentModel::OnUnregister()
{
	Clear();
	Super::OnUnregister();
}

void UC2UAgentModel::RestoreFallback()
{
	for (const TPair<TWeakObjectPtr<UStaticMeshComponent>, bool>& Piece : FallbackVisibility)
	{
		if (UStaticMeshComponent* Mesh = Piece.Key.Get())
		{
			Mesh->SetVisibility(Piece.Value);
		}
	}
	FallbackVisibility.Reset();
}
