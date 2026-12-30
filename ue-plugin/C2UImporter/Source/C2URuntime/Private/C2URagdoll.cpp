#include "C2URagdoll.h"

#include "C2UPlayerProxy.h"
#include "C2UAgentModel.h"
#include "CollisionQueryParams.h"
#include "Components/BoxComponent.h"
#include "Components/CapsuleComponent.h"
#include "Components/SceneComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Math/RotationMatrix.h"
#include "PhysicsEngine/BodyInstance.h"
#include "PhysicsEngine/PhysicsConstraintComponent.h"

namespace
{
	using EPart = EC2UPlayerPart;

	struct FBodySetup
	{
		EPart Parent;
		float MassKg;
		float Swing1;
		float Swing2;
		float Twist;
		bool bCapsule = false;
	};

	constexpr FBodySetup BodySetups[] =
	{
		{EPart::Count,         17.f,  0.f,  0.f,   0.f}, // Pelvis
		{EPart::Pelvis,        22.f, 28.f, 24.f,  22.f}, // Spine
		{EPart::Spine,          5.f, 35.f, 29.f,  33.f}, // Head
		{EPart::Spine,          3.f, 68.f, 75.f,  50.f, true}, // UpperArmLeft
		{EPart::UpperArmLeft,   2.f,  0.f,  0.f,  70.f, true}, // ForearmLeft
		{EPart::ForearmLeft,    1.f, 32.f, 45.f,  25.f}, // HandLeft
		{EPart::Spine,          3.f, 68.f, 75.f,  50.f, true}, // UpperArmRight
		{EPart::UpperArmRight,  2.f,  0.f,  0.f,  70.f, true}, // ForearmRight
		{EPart::ForearmRight,   1.f, 32.f, 45.f,  25.f}, // HandRight
		{EPart::Pelvis,         9.f, 46.f, 60.f,  35.f, true}, // ThighLeft
		{EPart::ThighLeft,      4.f,  0.f,  0.f,  66.f, true}, // ShinLeft
		{EPart::ShinLeft,       1.f, 17.f, 35.f,  15.f}, // FootLeft
		{EPart::Pelvis,         9.f, 46.f, 60.f,  35.f, true}, // ThighRight
		{EPart::ThighRight,     4.f,  0.f,  0.f,  66.f, true}, // ShinRight
		{EPart::ShinRight,      1.f, 17.f, 35.f,  15.f}, // FootRight
	};

	constexpr int32 PartCount = static_cast<int32>(EPart::Count);
	static_assert(UE_ARRAY_COUNT(BodySetups) == PartCount);

	struct FPosePart
	{
		const FC2UPlayerRagdollPart* Source = nullptr;
		FTransform BodyTransform;
		FVector Extent = FVector::ZeroVector;
	};

	// Seek reconstruction uses a bounded fall around the pelvis and a terrain query.
	// This keeps other actors and the world physics clock untouched.
	FTransform EstimateSeekPose(const UWorld& World, const FPosePart (&Pose)[PartCount],
		const FVector& Velocity, const FVector& HitDirection, const double Age)
	{
		if (Age <= 0.0)
		{
			return FTransform::Identity;
		}

		const FTransform& Pelvis = Pose[static_cast<int32>(EPart::Pelvis)].BodyTransform;
		const FVector Pivot = Pelvis.GetLocation();
		const double FallTime = FMath::Min(Age, 0.7);
		const FVector Drift = (Velocity + HitDirection * 65.0).GetClampedToMaxSize2D(240.0);
		FVector Direction = Drift.GetSafeNormal2D();
		if (Direction.IsNearlyZero())
		{
			Direction = -Pelvis.GetUnitAxis(EAxis::X).GetSafeNormal2D();
		}
		const FVector Axis = FVector::CrossProduct(FVector::UpVector, Direction).GetSafeNormal();
		const double FallAlpha = FMath::SmoothStep(0.0, 0.7, FallTime);
		const FQuat Rotation(Axis, FMath::DegreesToRadians(88.0) * FallAlpha);

		const FCollisionObjectQueryParams StaticObjects(ECC_WorldStatic);
		const FCollisionQueryParams Query(SCENE_QUERY_STAT(C2URagdollSeek), true);
		FVector Center = Pivot + FVector(Drift.X, Drift.Y, 0.0) * FallTime;
		FHitResult Wall;
		if (World.SweepSingleByObjectType(Wall, Pivot, Center, FQuat::Identity,
			StaticObjects, FCollisionShape::MakeSphere(18.f), Query))
		{
			Center = Wall.Location;
		}

		Center.Z = Pivot.Z + Velocity.Z * FallTime + 0.5 * World.GetGravityZ() * FMath::Square(FallTime);
		FHitResult Ground;
		const FVector TraceTop(Center.X, Center.Y, FMath::Max(Pivot.Z, Center.Z) + 25.0);
		const FVector TraceBottom(Center.X, Center.Y, Center.Z - 65.0);
		if (World.LineTraceSingleByObjectType(Ground, TraceTop, TraceBottom, StaticObjects, Query)
			&& Ground.ImpactNormal.Z > 0.45)
		{
			// Fit the rotated body bounds above the contact plane, including on ramps.
			const FVector Normal = Ground.ImpactNormal;
			double Clearance = 0.0;
			for (const FPosePart& Part : Pose)
			{
				const FQuat Orientation = Rotation * Part.BodyTransform.GetRotation();
				const FVector LocalNormal = Orientation.UnrotateVector(Normal).GetAbs();
				const FVector Offset = Rotation.RotateVector(Part.BodyTransform.GetLocation() - Pivot);
				Clearance = FMath::Max(Clearance, FVector::DotProduct(LocalNormal, Part.Extent) - FVector::DotProduct(Normal, Offset));
			}
			const double CurrentClearance = FVector::DotProduct(Normal, Center - Ground.ImpactPoint);
			Center.Z += FMath::Max(0.0, Clearance + 1.0 - CurrentClearance) / Normal.Z;
		}

		return FTransform(Rotation, Center - Rotation.RotateVector(Pivot));
	}

	UStaticMeshComponent* CopyAppearance(AActor& Owner, UPrimitiveComponent& Body, const UStaticMeshComponent& Source,
		const FTransform& Transform, TMap<UMaterialInstanceDynamic*, UMaterialInstanceDynamic*>& Materials)
	{
		UStaticMeshComponent* Visual = NewObject<UStaticMeshComponent>(&Owner, NAME_None, RF_Transient);
		Visual->SetMobility(EComponentMobility::Movable);
		Visual->SetStaticMesh(Source.GetStaticMesh());
		Visual->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		Visual->SetCanEverAffectNavigation(false);
		Visual->SetCastShadow(Source.CastShadow);
		Visual->bCastShadowAsTwoSided = Source.bCastShadowAsTwoSided;
		Visual->SetVisibility(Source.GetVisibleFlag());
		Visual->SetHiddenInGame(Source.bHiddenInGame);
		for (int32 Slot = 0; Slot < Source.GetNumMaterials(); ++Slot)
		{
			UMaterialInterface* Material = Source.GetMaterial(Slot);
			if (UMaterialInstanceDynamic* Dynamic = Cast<UMaterialInstanceDynamic>(Material))
			{
				UMaterialInstanceDynamic*& Copy = Materials.FindOrAdd(Dynamic);
				if (!Copy)
				{
					Copy = UMaterialInstanceDynamic::Create(Dynamic->Parent, &Owner);
					if (Copy)
					{
						Copy->CopyParameterOverrides(Dynamic);
					}
				}
				Material = Copy ? Copy : Dynamic;
			}
			Visual->SetMaterial(Slot, Material);
		}
		Visual->SetupAttachment(&Body);
		Visual->SetRelativeTransform(Transform.GetRelativeTransform(Body.GetComponentTransform()));
		Owner.AddInstanceComponent(Visual);
		Visual->RegisterComponent();
		return Visual;
	}

	bool AddJoint(AActor& Owner, UPrimitiveComponent& Child, UPrimitiveComponent& Parent,
		EPart Part, const FVector& Location)
	{
		const FBodySetup& Setup = BodySetups[static_cast<int32>(Part)];
		const bool bHinge = Setup.Swing1 == 0.f && Setup.Swing2 == 0.f;
		const FVector ChildZ = Child.GetComponentTransform().GetUnitAxis(EAxis::Z);
		const FVector ChildY = Child.GetComponentTransform().GetUnitAxis(EAxis::Y);
		const bool bElbow = Part == EPart::ForearmLeft || Part == EPart::ForearmRight;
		const bool bHandOrFoot = !Setup.bCapsule && Part != EPart::Spine && Part != EPart::Head;
		FQuat Orientation = FRotationMatrix::MakeFromXY(ChildZ, ChildY).ToQuat();
		if (bHandOrFoot)
		{
			Orientation = Child.GetComponentQuat();
		}

		UPhysicsConstraintComponent* Joint = NewObject<UPhysicsConstraintComponent>(&Owner, NAME_None, RF_Transient);
		Joint->SetupAttachment(Owner.GetRootComponent());
		if (bHinge)
		{
			// The twist axis is the lateral hinge axis. Center the symmetric Chaos limit
			// in the flexion range, accounting for the bend already present at death.
			const FVector HingeAxis = bElbow ? -ChildY : ChildY;
			Orientation = FRotationMatrix::MakeFromXY(HingeAxis, ChildZ).ToQuat();
			const FVector ParentZ = Parent.GetComponentTransform().GetUnitAxis(EAxis::Z);
			const double Bend = FMath::RadiansToDegrees(FMath::Atan2(
				FVector::DotProduct(FVector::CrossProduct(ParentZ, ChildZ), HingeAxis), FVector::DotProduct(ParentZ, ChildZ)));
			Joint->ConstraintInstance.AngularRotationOffset = FQuat(FVector::ForwardVector,
				FMath::DegreesToRadians(FMath::Clamp(Setup.Twist - 5.0 - Bend, -Setup.Twist + 2.0, Setup.Twist - 2.0))).Rotator();
		}
		Joint->SetWorldLocationAndRotation(Location, Orientation);
		FConstraintInstance& Constraint = Joint->ConstraintInstance;
		Constraint.SetLinearLimits(LCM_Locked, LCM_Locked, LCM_Locked, 0.f);
		Constraint.SetAngularSwing1Limit(bHinge ? ACM_Locked : ACM_Limited, Setup.Swing1);
		Constraint.SetAngularSwing2Limit(bHinge ? ACM_Locked : ACM_Limited, Setup.Swing2);
		Constraint.SetAngularTwistLimit(ACM_Limited, Setup.Twist);
		Constraint.ProfileInstance.ConeLimit.bSoftConstraint = false;
		Constraint.ProfileInstance.TwistLimit.bSoftConstraint = false;
		Constraint.ProfileInstance.bDisableCollision = true;
		// Solver projection can override wall contacts on chains with several joints.
		Constraint.ProfileInstance.bEnableProjection = false;
		Joint->OverrideComponent1 = &Child;
		Joint->OverrideComponent2 = &Parent;
		Owner.AddInstanceComponent(Joint);
		Joint->RegisterComponent();
		return Constraint.IsValidConstraintInstance();
	}
}

AC2URagdoll::AC2URagdoll()
{
	PrimaryActorTick.bCanEverTick = true;
	PrimaryActorTick.bStartWithTickEnabled = false;
	RootComponent = CreateDefaultSubobject<USceneComponent>(TEXT("Root"));
}

bool AC2URagdoll::Initialize(const TArray<FC2UPlayerRagdollPart>& Parts, const FVector& InitialVelocity,
	const FVector& HitDirection, const double LifeSeconds, const double InitialAgeSeconds)
{
	if (!Bodies.IsEmpty() || !GetWorld() || !FMath::IsFinite(LifeSeconds) || LifeSeconds <= 0.0
		|| !FMath::IsFinite(InitialAgeSeconds) || InitialAgeSeconds >= LifeSeconds)
	{
		return false;
	}

	FPosePart Pose[PartCount];
	for (const FC2UPlayerRagdollPart& Part : Parts)
	{
		const int32 Index = static_cast<int32>(Part.Part);
		if (!Part.bSimulated || Index >= PartCount || !IsValid(Part.Mesh) || !Part.Mesh->GetStaticMesh())
		{
			continue;
		}

		const FTransform& Transform = Part.Mesh->GetComponentTransform();
		if (Transform.ContainsNaN() || Part.JointWorldLocation.ContainsNaN())
		{
			return false;
		}
		const FBoxSphereBounds Bounds = Part.Mesh->GetStaticMesh()->GetBounds();
		Pose[Index].Source = &Part;
		Pose[Index].BodyTransform = FTransform(Transform.GetRotation(), Transform.TransformPosition(Bounds.Origin));
		Pose[Index].Extent = (Bounds.BoxExtent * Transform.GetScale3D().GetAbs() * 0.92).ComponentMax(FVector(2.0));
	}
	for (const FPosePart& Part : Pose)
	{
		if (!Part.Source)
		{
			return false;
		}
	}

	Age = FMath::Max(0.0, InitialAgeSeconds);
	Lifetime = LifeSeconds;
	const FVector Velocity = InitialVelocity.ContainsNaN() ? FVector::ZeroVector : InitialVelocity.GetClampedToMaxSize(1000.0);
	const FVector Direction = HitDirection.ContainsNaN() ? FVector::ZeroVector : HitDirection.GetSafeNormal();
	const FTransform PoseOffset = EstimateSeekPose(*GetWorld(), Pose, Velocity, Direction, Age);
	SetActorLocation(PoseOffset.TransformPosition(Pose[static_cast<int32>(EPart::Pelvis)].BodyTransform.GetLocation()));
	Bodies.SetNum(PartCount);
	for (int32 Index = 0; Index < PartCount; ++Index)
	{
		const FPosePart& Part = Pose[Index];
		const FBodySetup& Setup = BodySetups[Index];
		UPrimitiveComponent* Body;
		if (Setup.bCapsule)
		{
			UCapsuleComponent* Capsule = NewObject<UCapsuleComponent>(this, NAME_None, RF_Transient);
			const float Radius = FMath::Min(Part.Extent.X, Part.Extent.Y);
			Capsule->InitCapsuleSize(Radius, FMath::Max(Radius, static_cast<float>(Part.Extent.Z)));
			Body = Capsule;
		}
		else
		{
			UBoxComponent* Box = NewObject<UBoxComponent>(this, NAME_None, RF_Transient);
			Box->InitBoxExtent(Part.Extent);
			Body = Box;
		}
		Body->SetMobility(EComponentMobility::Movable);
		Body->SetCanEverAffectNavigation(false);
		Body->SetGenerateOverlapEvents(false);
		Body->SetCollisionEnabled(ECollisionEnabled::PhysicsOnly);
		Body->SetCollisionObjectType(ECC_PhysicsBody);
		Body->SetCollisionResponseToAllChannels(ECR_Ignore);
		// Adjacent or folded parts can overlap in the source animation. Map geometry
		// provides contact while the constraints keep the body together.
		Body->SetCollisionResponseToChannel(ECC_WorldStatic, ECR_Block);
		Body->SetHiddenInGame(true);
		Body->SetWorldTransform(Part.BodyTransform * PoseOffset);
		Body->SetLinearDamping(0.35f);
		Body->SetAngularDamping(1.6f);
		FBodyInstance& Instance = *Body->GetBodyInstance();
		Instance.SetMassOverride(Setup.MassKg);
		Instance.SetMaxDepenetrationVelocity(180.f);
		Instance.SetOverrideIterationCounts(true);
		Instance.SetPositionSolverIterationCount(12);
		Instance.SetVelocitySolverIterationCount(4);
		Body->SetUseCCD(true);
		AddInstanceComponent(Body);
		Body->RegisterComponent();
		Body->SetSimulatePhysics(true);
		if (!Instance.IsValidBodyInstance() || !Body->IsSimulatingPhysics())
		{
			return false;
		}
		Body->SetPhysicsMaxAngularVelocityInRadians(18.f);
		Bodies[Index] = Body;
	}

	for (int32 Index = 1; Index < PartCount; ++Index)
	{
		const int32 Parent = static_cast<int32>(BodySetups[Index].Parent);
		if (!AddJoint(*this, *Bodies[Index], *Bodies[Parent], static_cast<EPart>(Index),
			PoseOffset.TransformPosition(Pose[Index].Source->JointWorldLocation)))
		{
			return false;
		}
	}

	TMap<UMaterialInstanceDynamic*, UMaterialInstanceDynamic*> Materials;
	for (const FC2UPlayerRagdollPart& Part : Parts)
	{
		const int32 Index = static_cast<int32>(Part.Part);
		if (Bodies.IsValidIndex(Index) && IsValid(Part.Mesh) && Part.Mesh->GetStaticMesh())
		{
			const FTransform Transform = Part.Mesh->GetComponentTransform() * PoseOffset;
			if (!Transform.ContainsNaN())
			{
				UStaticMeshComponent* Visual = CopyAppearance(*this, *Bodies[Index], *Part.Mesh, Transform, Materials);
				const FVector Joint = PoseOffset.TransformPosition(Part.JointWorldLocation);
				AgentParts.Add({Part.Part, Visual, Part.bSimulated, Joint});
				AgentJointOffsets.Add(Bodies[Index]->GetComponentTransform().InverseTransformPosition(Joint));
			}
		}
	}

	const double MomentumScale = 1.0 - FMath::SmoothStep(0.0, 0.7, Age);
	for (UPrimitiveComponent* Body : Bodies)
	{
		Body->SetPhysicsLinearVelocity(Velocity * MomentumScale);
	}
	if (!Direction.IsNearlyZero() && MomentumScale > 0.0)
	{
		UPrimitiveComponent* Chest = Bodies[static_cast<int32>(EPart::Spine)];
		const FVector Offset = Chest->GetUpVector() * 14.0 + Chest->GetRightVector() * 7.0;
		// Seed velocities directly so an immediate replay pause retains the impact.
		const FVector HitVelocity = Direction * (190.0 * MomentumScale);
		Chest->SetPhysicsLinearVelocity(Velocity * MomentumScale + HitVelocity);
		const FQuat Orientation = Chest->GetComponentQuat();
		const FVector AngularImpulse = Orientation.UnrotateVector(FVector::CrossProduct(Offset, HitVelocity * Chest->GetMass()));
		const FVector Inertia = Chest->GetInertiaTensor().ComponentMax(FVector(1.0));
		Chest->SetPhysicsAngularVelocityInRadians(Orientation.RotateVector(AngularImpulse / Inertia).GetClampedToMaxSize(10.0));
	}
	SetActorTickEnabled(true);
	return true;
}

void AC2URagdoll::SetReplayPaused(const bool bPaused)
{
	if (bPaused == bPausedForReplay || Bodies.IsEmpty())
	{
		return;
	}
	bPausedForReplay = bPaused;
	if (bPaused)
	{
		PausedMomentum.SetNum(Bodies.Num());
		for (int32 Index = 0; Index < Bodies.Num(); ++Index)
		{
			UPrimitiveComponent* Body = Bodies[Index];
			PausedMomentum[Index] = {Body->GetPhysicsLinearVelocity(), Body->GetPhysicsAngularVelocityInRadians()};
			Body->SetSimulatePhysics(false);
		}
		return;
	}

	for (int32 Index = 0; Index < Bodies.Num(); ++Index)
	{
		UPrimitiveComponent* Body = Bodies[Index];
		Body->SetSimulatePhysics(true);
		Body->SetPhysicsLinearVelocity(PausedMomentum[Index].Linear);
		Body->SetPhysicsAngularVelocityInRadians(PausedMomentum[Index].Angular);
	}
	PausedMomentum.Reset();
}

FVector AC2URagdoll::GetCameraFocus() const
{
	const int32 Index = static_cast<int32>(EPart::Spine);
	return Bodies.IsValidIndex(Index) && Bodies[Index] ? Bodies[Index]->GetComponentLocation() : GetActorLocation();
}

void AC2URagdoll::SetReplayAge(const double AgeSeconds)
{
	if (!FMath::IsFinite(AgeSeconds))
	{
		return;
	}
	SetActorTickEnabled(false);
	Age = FMath::Max(0.0, AgeSeconds);
	UpdateAgentPose();
	if (Lifetime > 0.0 && Age >= Lifetime)
	{
		Destroy();
	}
}

void AC2URagdoll::SetAgentAppearance(const FString& GltfPath, bool bCachedOnly)
{
	if (GltfPath.IsEmpty() || AgentParts.IsEmpty() || (bCachedOnly && !UC2UAgentModel::IsWorldAppearanceCached(GltfPath)))
	{
		return;
	}
	AgentModelPath = GltfPath;
	if (!AgentAppearance)
	{
		AgentAppearance = NewObject<UC2UAgentModel>(this);
		AddInstanceComponent(AgentAppearance);
		AgentAppearance->RegisterComponent();
	}
}

void AC2URagdoll::UpdateAgentPose()
{
	if (!AgentAppearance)
	{
		return;
	}
	for (int32 I = 0; I < AgentParts.Num(); ++I)
	{
		const int32 BodyIndex = static_cast<int32>(AgentParts[I].Part);
		AgentParts[I].JointWorldLocation = Bodies[BodyIndex]->GetComponentTransform().TransformPosition(AgentJointOffsets[I]);
	}
	AgentAppearance->ApplyPose(AgentModelPath, AgentParts);
}

void AC2URagdoll::Tick(const float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	if (!bPausedForReplay && Lifetime > 0.0)
	{
		Age += DeltaSeconds;
		if (Age >= Lifetime)
		{
			Destroy();
		}
	}
}
