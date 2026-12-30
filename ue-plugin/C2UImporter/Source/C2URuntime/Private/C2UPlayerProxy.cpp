#include "C2UPlayerProxy.h"
#include "C2UWeaponModel.h"
#include "C2UAgentModel.h"
#include "C2UReplayActor.h"
#include "C2USkyActor.h"

#include "Camera/CameraComponent.h"
#include "CollisionQueryParams.h"
#include "CollisionShape.h"
#include "Components/MeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/PlayerController.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"
#include "Math/RotationMatrix.h"
#include "UObject/ConstructorHelpers.h"

namespace
{
	constexpr double BasicShapeSizeCm = 100.0;
	constexpr int32 ViewRainDropsPerArm = 4;
	constexpr int32 MaxViewRainDrops = 2 * ViewRainDropsPerArm;
	// CS2 agent skeleton (ctm_sas reference pose): hip joints 99 cm above the floor, ankles 11 cm.
	// Standing with the hips a little lower keeps a natural, slightly soft knee.
	constexpr double HipHeightCm = 97.5;
	// Right wrist (the hand_R bone) inside the third-person and first-person prop frames.
	// Original weapons are shifted so their ag1_hand_r attachment lands exactly here.
	const FVector WorldRightWrist(-4.0, 0.0, 0.0);
	const FVector ViewRightWrist(-5.0, 0.0, 0.0);
	constexpr double AnkleHeightCm = 11.0;
	using EPart = EC2UPlayerPart;

	double Smooth(double Value)
	{
		const double T = FMath::Clamp(Value, 0.0, 1.0);
		return T * T * (3.0 - 2.0 * T);
	}

	FTransform ViewRigMotion(const FVector& Velocity, const FVector2D& LookRate,
		double Walk, double Duck, double Air, double Scope, double Landing, double ViewTravel = -1.0)
	{
		// Movement retracts the whole rig without a periodic step offset.
		const double Travel = ViewTravel >= 0.0 ? ViewTravel : Smooth((Velocity.Size2D() - 12.0) / 300.0);
		const double Tuck = Travel * (1.0 - Air) * FMath::Lerp(2.8, 1.8, Walk) * FMath::Lerp(1.0, 0.65, Duck);
		const double YawLag = -FMath::Clamp(LookRate.X / 400.0, -1.0, 1.0);
		const double PitchLag = -FMath::Clamp(LookRate.Y / 320.0, -1.0, 1.0);
		const double Weight = FMath::Lerp(1.0, 0.10, Scope);
		const FRotator Rotation(0.45 * PitchLag - 0.5 * Landing, 0.6 * YawLag, 0.65 * YawLag);
		const FVector Translation(-4.5 - Tuck, 5.0 + 0.18 * YawLag, -4.5 - 0.55 * Landing);
		return FTransform(Rotation * Weight, Translation * Weight);
	}

	FVector Position(const C2U::FVec3f& V)
	{
		return FVector(V.X, V.Y, V.Z);
	}

	// Analytic two-bone reach. A clamped target keeps each segment at its model length.
	FVector SolveJoint(const FVector& Start, FVector& End, const FVector& Bend,
		double FirstLength, double SecondLength)
	{
		const FVector Delta = End - Start;
		const FVector Direction = Delta.GetSafeNormal(SMALL_NUMBER, FVector::DownVector);
		const double Reach = FMath::Clamp(Delta.Size(), FMath::Abs(FirstLength - SecondLength) + 0.1,
			FirstLength + SecondLength - 0.1);
		const double Along = (FirstLength * FirstLength - SecondLength * SecondLength + Reach * Reach) / (2.0 * Reach);
		const double Perpendicular = FMath::Sqrt(FMath::Max(0.0, FirstLength * FirstLength - Along * Along));
		FVector Pole = (Bend - Direction * FVector::DotProduct(Bend, Direction)).GetSafeNormal();
		if (Pole.IsNearlyZero())
		{
			Pole = FRotationMatrix::MakeFromZ(Direction).GetUnitAxis(EAxis::X);
		}
		End = Start + Direction * Reach;
		return Start + Direction * Along + Pole * Perpendicular;
	}
}

AC2UPlayerProxy::AC2UPlayerProxy()
{
	PrimaryActorTick.bCanEverTick = true;
	PrimaryActorTick.bStartWithTickEnabled = false;
	PrimaryActorTick.TickGroup = TG_PostUpdateWork;
	RootComponent = CreateDefaultSubobject<USceneComponent>(TEXT("Root"));

	static ConstructorHelpers::FObjectFinder<UStaticMesh> Cube(TEXT("/Engine/BasicShapes/Cube.Cube"));
	static ConstructorHelpers::FObjectFinder<UStaticMesh> Sphere(TEXT("/Engine/BasicShapes/Sphere.Sphere"));
	static ConstructorHelpers::FObjectFinder<UStaticMesh> Cylinder(TEXT("/Engine/BasicShapes/Cylinder.Cylinder"));
	static ConstructorHelpers::FObjectFinder<UMaterialInterface> Pbr(
		TEXT("/Game/C2U/Characters/M_C2U_Player.M_C2U_Player"));
	static ConstructorHelpers::FObjectFinder<UMaterialInterface> CoatedLens(
		TEXT("/Game/C2U/Characters/M_C2U_PlayerLens.M_C2U_PlayerLens"));
	static ConstructorHelpers::FObjectFinder<UMaterialInterface> Water(
		TEXT("/glTFRuntime/M_glTFRuntimeTwoSidedTranslucent_Inst"));
	ViewRainMaterial = Water.Object;
	SurfaceMaterial = Pbr.Object;
	LensMaterial = CoatedLens.Object;
	UStaticMesh* Box = Cube.Object;
	UStaticMesh* Round = Sphere.Object;
	UStaticMesh* Tube = Cylinder.Object;

	using S = ESurface;
	auto Detail = [this](EPart Part, FName Name, UStaticMesh* Shape, S Surface,
		const FVector& Size, const FVector& Offset, const FRotator& Rotation = FRotator::ZeroRotator)
	{
		UStaticMeshComponent* Mesh = CreatePiece(Name, Parts[static_cast<int32>(Part)].Frame, Shape, Surface, Size, Offset, Rotation);
		RagdollParts.Add({Part, Mesh, false});
		return Mesh;
	};

	CreatePart(EPart::Pelvis, TEXT("Pelvis"), Round, S::Cloth, FVector(25, 38, 29));
	Detail(EPart::Pelvis, TEXT("Belt"), Tube, S::Rig, FVector(27, 38, 6), FVector(0, 0, 5));
	Detail(EPart::Pelvis, TEXT("BeltBuckle"), Box, S::Metal, FVector(3, 8, 5), FVector(14, 0, 5));
	Detail(EPart::Pelvis, TEXT("BeltPouch"), Box, S::Armor, FVector(11, 10, 15), FVector(-4, -17, -1));
	Detail(EPart::Pelvis, TEXT("UtilityPouch"), Box, S::Rig, FVector(12, 11, 17), FVector(-5, 17, -2));

	Body = CreatePart(EPart::Spine, TEXT("Body"), Round, S::Cloth, FVector(29, 47, 48));
	Detail(EPart::Spine, TEXT("Carrier"), Round, S::Armor, FVector(33, 45, 36), FVector(1, 0, 1));
	Detail(EPart::Spine, TEXT("ChestPlate"), Box, S::Armor, FVector(7, 29, 26), FVector(13, 0, 2), FRotator(-6, 0, 0));
	Detail(EPart::Spine, TEXT("Pack"), Box, S::Rig, FVector(12, 31, 32), FVector(-16, 0, 0), FRotator(-7, 0, 0));
	Detail(EPart::Spine, TEXT("PackFlap"), Box, S::Armor, FVector(13, 32, 8), FVector(-17, 0, 12), FRotator(-7, 0, 0));
	Detail(EPart::Spine, TEXT("WebbingUpper"), Box, S::Rig, FVector(1.5, 26, 3), FVector(17.6, 0, 9));
	Detail(EPart::Spine, TEXT("WebbingLower"), Box, S::Rig, FVector(1.5, 26, 3), FVector(18.3, 0, 3));
	Detail(EPart::Spine, TEXT("ChestPouchLeft"), Box, S::Rig, FVector(6, 9, 12), FVector(18, -9, -6));
	Detail(EPart::Spine, TEXT("ChestPouchRight"), Box, S::Rig, FVector(6, 9, 12), FVector(18, 9, -6));
	Detail(EPart::Spine, TEXT("ShoulderHarnessLeft"), Box, S::Rig, FVector(26, 6, 4), FVector(0, -14, 17), FRotator(-9, 0, -4));
	Detail(EPart::Spine, TEXT("ShoulderHarnessRight"), Box, S::Rig, FVector(26, 6, 4), FVector(0, 14, 17), FRotator(-9, 0, 4));
	Detail(EPart::Spine, TEXT("IdentificationChest"), Box, S::Marking, FVector(1.5, 10, 4), FVector(18, 6, 13));
	Detail(EPart::Spine, TEXT("IdentificationPack"), Box, S::Marking, FVector(2, 20, 5), FVector(-23, 0, 3));

	CreatePart(EPart::Head, TEXT("Head"), Round, S::Skin, FVector(22, 19, 25));
	Detail(EPart::Head, TEXT("NeckGaiter"), Round, S::Cloth, FVector(16, 15, 14), FVector(-1, 0, -11));
	Detail(EPart::Head, TEXT("Helmet"), Round, S::Armor, FVector(24, 24, 21), FVector(-1.5, 0, 5));
	Detail(EPart::Head, TEXT("HelmetTrim"), Round, S::Rig, FVector(25, 24, 6), FVector(-1, 0, 2));
	StandardFacePieces.Add(Detail(EPart::Head, TEXT("Visor"), Round, S::Lens, FVector(10, 19.5, 8), FVector(8, 0, 1)));
	StandardFacePieces.Add(Detail(EPart::Head, TEXT("FaceCover"), Round, S::Rig, FVector(12, 17, 11), FVector(6, 0, -6)));

	// All respirator components follow the existing head joint, including on a detached ragdoll.
	auto Mask = [this, &Detail](FName Name, UStaticMesh* Shape, S Surface, const FVector& Size,
		const FVector& Offset, const FRotator& Rotation = FRotator::ZeroRotator)
	{
		UStaticMeshComponent* Mesh = Detail(EPart::Head, Name, Shape, Surface, Size, Offset, Rotation);
		Mesh->SetVisibility(false);
		RespiratorPieces.Add(Mesh);
	};
	Mask(TEXT("RespiratorSeal"), Round, S::Rubber, FVector(13, 22, 23), FVector(8, 0, -3));
	Mask(TEXT("RespiratorNoseCup"), Round, S::Rubber, FVector(10, 15, 13), FVector(13, 0, -6));
	Mask(TEXT("RespiratorRimLeft"), Round, S::Armor, FVector(5, 10, 8), FVector(12.5, -5.4, 3), FRotator(0, -15, 0));
	Mask(TEXT("RespiratorRimRight"), Round, S::Armor, FVector(5, 10, 8), FVector(12.5, 5.4, 3), FRotator(0, 15, 0));
	Mask(TEXT("RespiratorLensLeft"), Round, S::Lens, FVector(3, 8.1, 6.2), FVector(14.4, -5.8, 3), FRotator(0, -15, 0));
	Mask(TEXT("RespiratorLensRight"), Round, S::Lens, FVector(3, 8.1, 6.2), FVector(14.4, 5.8, 3), FRotator(0, 15, 0));
	Mask(TEXT("RespiratorStrapLeft"), Box, S::Rig, FVector(14, 1.4, 3), FVector(3, -9.3, -4), FRotator(8, -8, 0));
	Mask(TEXT("RespiratorStrapRight"), Box, S::Rig, FVector(14, 1.4, 3), FVector(3, 9.3, -4), FRotator(8, 8, 0));

	const FVector FilterAxis = FVector(1, -0.28, -0.18).GetSafeNormal();
	const FRotator FilterRotation = FRotationMatrix::MakeFromZ(FilterAxis).Rotator();
	const FVector FilterMount(13, -6, -9);
	Mask(TEXT("RespiratorFilterMount"), Tube, S::Rubber, FVector(8, 8, 4), FilterMount, FilterRotation);
	Mask(TEXT("RespiratorFilter"), Tube, S::Armor, FVector(10, 10, 5), FilterMount + 3.9 * FilterAxis, FilterRotation);
	Mask(TEXT("RespiratorFilterLip"), Tube, S::Metal, FVector(10.4, 10.4, 0.8), FilterMount + 6.2 * FilterAxis, FilterRotation);
	Mask(TEXT("RespiratorFilterCap"), Tube, S::Rubber, FVector(8.8, 8.8, 1), FilterMount + 6.6 * FilterAxis, FilterRotation);
	Mask(TEXT("RespiratorValve"), Tube, S::Armor, FVector(6, 6, 3), FVector(16, 4, -9), FRotator(-90, 0, 0));
	Detail(EPart::Head, TEXT("HeadsetLeft"), Round, S::Panels, FVector(11, 5, 13), FVector(-3, -11, -2));
	Detail(EPart::Head, TEXT("HeadsetRight"), Round, S::Panels, FVector(11, 5, 13), FVector(-3, 11, -2));
	Detail(EPart::Head, TEXT("HelmetPatch"), Box, S::Marking, FVector(1, 8, 4), FVector(-13, 0, 6));

	CreatePart(EPart::UpperArmLeft, TEXT("UpperArmLeft"), Tube, S::Cloth, FVector(15, 16, 33));
	CreatePart(EPart::ForearmLeft, TEXT("ForearmLeft"), Tube, S::Panels, FVector(12, 12, 29));
	CreatePart(EPart::HandLeft, TEXT("HandLeft"), Round, S::Rig, FVector(13, 10, 8));
	CreatePart(EPart::UpperArmRight, TEXT("UpperArmRight"), Tube, S::Cloth, FVector(15, 16, 33));
	CreatePart(EPart::ForearmRight, TEXT("ForearmRight"), Tube, S::Panels, FVector(12, 12, 29));
	CreatePart(EPart::HandRight, TEXT("HandRight"), Round, S::Rig, FVector(13, 10, 8));
	Detail(EPart::UpperArmLeft, TEXT("ShoulderPadLeft"), Round, S::Armor, FVector(19, 19, 23), FVector(0, 0, 10));
	Detail(EPart::UpperArmRight, TEXT("ShoulderPadRight"), Round, S::Armor, FVector(19, 19, 23), FVector(0, 0, 10));
	Detail(EPart::UpperArmLeft, TEXT("ShoulderPatchLeft"), Box, S::Marking, FVector(7, 2, 8), FVector(0, -9, 8));
	Detail(EPart::UpperArmRight, TEXT("ShoulderPatchRight"), Box, S::Marking, FVector(7, 2, 8), FVector(0, 9, 8));
	Detail(EPart::ForearmLeft, TEXT("ElbowGuardLeft"), Round, S::Rig, FVector(10, 13, 15), FVector(-4, 0, 9));
	Detail(EPart::ForearmRight, TEXT("ElbowGuardRight"), Round, S::Rig, FVector(10, 13, 15), FVector(-4, 0, 9));

	CreatePart(EPart::ThighLeft, TEXT("ThighLeft"), Tube, S::Cloth, FVector(21, 21, 45));
	CreatePart(EPart::ShinLeft, TEXT("ShinLeft"), Tube, S::Cloth, FVector(16, 16, 44));
	CreatePart(EPart::FootLeft, TEXT("FootLeft"), Round, S::Rig, FVector(28, 15, 14));
	CreatePart(EPart::ThighRight, TEXT("ThighRight"), Tube, S::Cloth, FVector(21, 21, 45));
	CreatePart(EPart::ShinRight, TEXT("ShinRight"), Tube, S::Cloth, FVector(16, 16, 44));
	CreatePart(EPart::FootRight, TEXT("FootRight"), Round, S::Rig, FVector(28, 15, 14));
	Detail(EPart::ThighLeft, TEXT("CargoPocketLeft"), Box, S::Panels, FVector(12, 6, 17), FVector(0, -10, 2));
	Detail(EPart::ThighRight, TEXT("CargoPocketRight"), Box, S::Panels, FVector(12, 6, 17), FVector(0, 10, 2));
	Detail(EPart::ShinLeft, TEXT("KneePadLeft"), Round, S::Armor, FVector(11, 13, 16), FVector(7, 0, 19));
	Detail(EPart::ShinRight, TEXT("KneePadRight"), Round, S::Armor, FVector(11, 13, 16), FVector(7, 0, 19));
	Detail(EPart::FootLeft, TEXT("SoleLeft"), Box, S::Rig, FVector(24, 13, 4), FVector(-0.5, 0, -5));
	Detail(EPart::FootRight, TEXT("SoleRight"), Box, S::Rig, FVector(24, 13, 4), FVector(-0.5, 0, -5));

	const int32 PropPieceBegin = Pieces.Num();
	PropFrame = CreateDefaultSubobject<USceneComponent>(TEXT("PropFrame"));
	PropFrame->SetupAttachment(RootComponent);
	WorldWeapon = CreateDefaultSubobject<UC2UWeaponModel>(TEXT("OriginalWorldWeapon"));
	WorldWeapon->OnModelReady = [this]
	{
		bHasOriginalWorldWeapon = WorldWeapon->HasModel();
		ReseatWeapons();
		RequestPovAssetRefresh();
	};
	WorldWeapon->SetupAttachment(PropFrame);
	WorldWeapon->SetFirstPerson(false);
	Receiver = CreatePiece(TEXT("PropReceiver"), PropFrame, Box, S::Armor, FVector::OneVector, FVector::ZeroVector);
	Shroud = CreatePiece(TEXT("PropShroud"), PropFrame, Box, S::Rig, FVector::OneVector, FVector::ZeroVector);
	Tip = CreatePiece(TEXT("PropTip"), PropFrame, Tube, S::Metal, FVector::OneVector, FVector::ZeroVector);
	Back = CreatePiece(TEXT("PropBack"), PropFrame, Box, S::Rig, FVector::OneVector, FVector::ZeroVector);
	Grip = CreatePiece(TEXT("PropGrip"), PropFrame, Box, S::Rig, FVector::OneVector, FVector::ZeroVector);
	Magazine = CreatePiece(TEXT("PropMagazine"), PropFrame, Box, S::Metal, FVector::OneVector, FVector::ZeroVector);
	Optic = CreatePiece(TEXT("PropOptic"), PropFrame, Box, S::Metal, FVector::OneVector, FVector::ZeroVector);
	Utility = CreatePiece(TEXT("PropUtility"), PropFrame, Tube, S::Panels, FVector::OneVector, FVector::ZeroVector);
	Muzzle = CreateDefaultSubobject<USceneComponent>(TEXT("Muzzle"));
	Muzzle->SetupAttachment(PropFrame);

	PovCamera = CreateDefaultSubobject<UCameraComponent>(TEXT("PovCamera"));
	PovCamera->SetupAttachment(RootComponent);
	PovCamera->SetFieldOfView(90.f);
	PovCamera->bConstrainAspectRatio = false;
	PovCamera->SetEnableFirstPersonScale(true);
	PovCamera->SetFirstPersonScale(0.80f);

	ViewRigFrame = CreateDefaultSubobject<USceneComponent>(TEXT("ViewRigFrame"));
	ViewRigFrame->SetupAttachment(PovCamera);
	ViewPropFrame = CreateDefaultSubobject<USceneComponent>(TEXT("ViewPropFrame"));
	ViewPropFrame->SetupAttachment(ViewRigFrame);
	ViewPropFrame->SetRelativeScale3D(FVector(0.76));
	ViewWeapon = CreateDefaultSubobject<UC2UWeaponModel>(TEXT("OriginalViewWeapon"));
	ViewWeapon->OnModelReady = [this]
	{
		bHasOriginalViewWeapon = ViewWeapon->HasModel();
		ReseatWeapons();
		RequestPovAssetRefresh();
	};
	ViewWeapon->OnAnimationReady = [this] { RequestPovAssetRefresh(); };
	ViewWeapon->SetupAttachment(ViewPropFrame);
	ViewWeapon->SetFirstPerson(true);
	auto ViewPiece = [this](FName Name, USceneComponent* Parent, UStaticMesh* Shape, S Surface, const FVector& Size)
	{
		UStaticMeshComponent* Piece = CreatePiece(Name, Parent, Shape, Surface, Size, FVector::ZeroVector);
		Piece->SetOwnerNoSee(false);
		Piece->SetOnlyOwnerSee(true);
		Piece->SetFirstPersonPrimitiveType(EFirstPersonPrimitiveType::FirstPerson);
		Piece->SetCastShadow(false);
		Piece->SetVisibleInRayTracing(false);
		return Piece;
	};
	const int32 PropPieceEnd = Pieces.Num();
	for (int32 Index = PropPieceBegin; Index < PropPieceEnd; ++Index)
	{
		const FPiece Source = Pieces[Index];
		const FName Name(*(FString(TEXT("View")) + Source.Mesh->GetName()));
		ViewPropPieces.Add(Source.Mesh, ViewPiece(Name, ViewPropFrame, Source.Mesh->GetStaticMesh(), Source.Surface, FVector::OneVector));
	}
	ViewSleeves[0] = ViewPiece(TEXT("ViewSleeveLeft"), ViewRigFrame, Tube, S::Panels, FVector(8.5, 8.5, 30));
	ViewSleeves[1] = ViewPiece(TEXT("ViewSleeveRight"), ViewRigFrame, Tube, S::Panels, FVector(8.5, 8.5, 30));
	ViewGloves[0] = ViewPiece(TEXT("ViewGloveLeft"), ViewRigFrame, Round, S::Rig, FVector(10, 7.5, 6.5));
	ViewGloves[1] = ViewPiece(TEXT("ViewGloveRight"), ViewRigFrame, Round, S::Rig, FVector(10, 7.5, 6.5));
	SetProp(EProp::None);
	PoseViewModel(EProp::None, 0.0, 0.0, -1.0, 0.0, 0.0);
}

UStaticMeshComponent* AC2UPlayerProxy::CreatePiece(FName Name, USceneComponent* Parent,
	UStaticMesh* Mesh, ESurface Surface, const FVector& Size, const FVector& Location, const FRotator& Rotation)
{
	UStaticMeshComponent* Piece = CreateDefaultSubobject<UStaticMeshComponent>(Name);
	Piece->SetupAttachment(Parent);
	Piece->SetStaticMesh(Mesh);
	Piece->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	Piece->SetCanEverAffectNavigation(false);
	// ViewActor is the player controller's view target in UE's local player renderer.
	Piece->SetOwnerNoSee(true);
	Piece->SetRelativeLocationAndRotation(Location, Rotation);
	Piece->SetRelativeScale3D(Size / BasicShapeSizeCm);
	Pieces.Add({Piece, Surface});
	return Piece;
}

UStaticMeshComponent* AC2UPlayerProxy::CreatePart(EPart Part, FName Name, UStaticMesh* Mesh,
	ESurface Surface, const FVector& Size)
{
	FPart& Segment = Parts[static_cast<int32>(Part)];
	Segment.Frame = CreateDefaultSubobject<USceneComponent>(FName(*(Name.ToString() + TEXT("Frame"))));
	Segment.Frame->SetupAttachment(RootComponent);
	UStaticMeshComponent* Main = CreatePiece(Name, Segment.Frame, Mesh, Surface, Size, FVector::ZeroVector);
	Segment.RagdollIndex = RagdollParts.Add({Part, Main, true});
	return Main;
}

void AC2UPlayerProxy::MovePart(EPart Part, const FVector& Center, const FQuat& Rotation, const FVector& Joint)
{
	const FPart& Segment = Parts[static_cast<int32>(Part)];
	Segment.Frame->SetRelativeLocationAndRotation(Center, Rotation);
	RagdollParts[Segment.RagdollIndex].JointWorldLocation = GetActorTransform().TransformPosition(Joint);
}

void AC2UPlayerProxy::SetTeam(uint8 Team)
{
	if (Team == CurrentTeam && !Palette.IsEmpty())
	{
		return;
	}
	CurrentTeam = Team;
	RefreshReplayXRay();
	const bool bCT = Team == 3;
	for (UStaticMeshComponent* Piece : StandardFacePieces)
	{
		Piece->SetVisibility(!bCT);
	}
	for (UStaticMeshComponent* Piece : RespiratorPieces)
	{
		Piece->SetVisibility(bCT);
	}

	if (Palette.IsEmpty())
	{
		Palette.SetNum(static_cast<int32>(ESurface::Count));
		for (const FPiece& Piece : Pieces)
		{
			TObjectPtr<UMaterialInstanceDynamic>& Material = Palette[static_cast<int32>(Piece.Surface)];
			if (!Material)
			{
				UMaterialInterface* Parent = Piece.Surface == ESurface::Lens && LensMaterial ? LensMaterial.Get() : SurfaceMaterial.Get();
				Material = Piece.Mesh->CreateDynamicMaterialInstance(0, Parent);
			}
			if (Material)
			{
				Piece.Mesh->SetMaterial(0, Material);
			}
		}
	}

	const bool bAmber = Team == 2;
	const FLinearColor Cloth = bAmber ? FLinearColor(0.29f, 0.20f, 0.115f) : FLinearColor(0.105f, 0.16f, 0.21f);
	const FLinearColor Panels = bAmber ? FLinearColor(0.37f, 0.29f, 0.18f) : FLinearColor(0.165f, 0.23f, 0.27f);
	const FLinearColor Marking = bAmber ? FLinearColor(0.90f, 0.40f, 0.08f) :
		(bCT ? FLinearColor(0.13f, 0.50f, 0.83f) : FLinearColor(0.53f, 0.53f, 0.53f));
	struct FFinish
	{
		FLinearColor Color;
		float Metallic;
		float Roughness;
		float Specular;
		float WeaveStrength;
	};
	const FFinish Finishes[] = {
		{Cloth,                               0.00f, 0.86f, 0.34f, 0.70f},
		{Panels,                              0.00f, 0.76f, 0.40f, 0.56f},
		{FLinearColor(0.07f, 0.09f, 0.095f),   0.00f, 0.48f, 0.46f, 0.00f}, // Composite armor
		{FLinearColor(0.025f, 0.034f, 0.038f), 0.00f, 0.69f, 0.42f, 0.36f}, // Webbing and gloves
		{Marking,                             0.00f, 0.72f, 0.35f, 0.30f},
		{FLinearColor(0.34f, 0.21f, 0.15f),    0.00f, 0.57f, 0.36f, 0.00f},
		{FLinearColor(0.019f, 0.056f, 0.068f), 0.00f, 0.22f, 0.50f, 0.00f}, // Smoked lens with a 0.10 roughness coat
		{FLinearColor(0.095f, 0.108f, 0.12f),  1.00f, 0.34f, 0.50f, 0.00f},
		{FLinearColor(0.022f, 0.027f, 0.024f), 0.00f, 0.64f, 0.40f, 0.00f}, // Respirator rubber
	};
	static_assert(UE_ARRAY_COUNT(Finishes) == static_cast<int32>(ESurface::Count));
	for (int32 Index = 0; Index < Palette.Num(); ++Index)
	{
		if (UMaterialInstanceDynamic* Material = Palette[Index])
		{
			const FFinish& Finish = Finishes[Index];
			Material->SetVectorParameterValue(TEXT("Color"), Finish.Color);
			Material->SetScalarParameterValue(TEXT("Metallic"), Finish.Metallic);
			Material->SetScalarParameterValue(TEXT("Roughness"), Finish.Roughness);
			Material->SetScalarParameterValue(TEXT("Specular"), Finish.Specular);
			if (Index != static_cast<int32>(ESurface::Lens) || !LensMaterial)
			{
				Material->SetScalarParameterValue(TEXT("WeaveStrength"), Finish.WeaveStrength);
			}
		}
	}
}

void AC2UPlayerProxy::SetReplayXRayEnabled(bool bEnabled)
{
	if (bReplayXRayEnabled != bEnabled)
	{
		bReplayXRayEnabled = bEnabled;
		UpdateReplayXRayStencil();
	}
}

void AC2UPlayerProxy::RefreshReplayXRay()
{
	if (bReplayXRayEnabled)
	{
		UpdateReplayXRayStencil();
	}
}

void AC2UPlayerProxy::UpdateReplayXRayStencil()
{
	// Stencil IDs match the replay material. Suppress the active POV even when
	// its legs can be seen in the normal first-person preview.
	const bool bUseStencil = bReplayXRayEnabled && !bIsLocalViewTarget
		&& (CurrentTeam == 2 || CurrentTeam == 3);
	TInlineComponentArray<UMeshComponent*> Meshes(this);
	for (UMeshComponent* Mesh : Meshes)
	{
		// Original agents, original held weapons and procedural fallback meshes
		// are owned by the proxy. View models, legs and rain overlays are owner-only.
		if (Mesh->bOnlyOwnerSee)
		{
			continue;
		}
		if (bUseStencil)
		{
			Mesh->SetCustomDepthStencilValue(CurrentTeam);
		}
		Mesh->SetRenderCustomDepth(bUseStencil);
	}
}

AC2UPlayerProxy::EProp AC2UPlayerProxy::ClassifyProp(int16 Weapon, const FString& Name)
{
	if (Name.Contains(TEXT("Knife")) || Name.Contains(TEXT("Bayonet")))
	{
		return EProp::Blade;
	}
	if (Name.Contains(TEXT("Grenade")) || Name.Contains(TEXT("Flashbang")) || Name.Contains(TEXT("Molotov")) ||
		Name.Contains(TEXT("Decoy")) || Name.Contains(TEXT("Incendiary")) || Name.Contains(TEXT("C4")) || Name.Contains(TEXT("Taser")))
	{
		return EProp::Utility;
	}
	if (Name.Contains(TEXT("Glock")) || Name.Contains(TEXT("USP")) || Name.Contains(TEXT("P2000")) ||
		Name.Contains(TEXT("P250")) || Name.Contains(TEXT("Deagle")) || Name.Contains(TEXT("Eagle")) ||
		Name.Contains(TEXT("Tec-9")) || Name.Contains(TEXT("Tec9")) || Name.Contains(TEXT("Five")) ||
		Name.Contains(TEXT("CZ75")) || Name.Contains(TEXT("Revolver")) || Name.Contains(TEXT("Berettas")) || Name.Contains(TEXT("Elite")))
	{
		return EProp::Sidearm;
	}
	if (Name.Contains(TEXT("MAC-10")) || Name.Contains(TEXT("MAC10")) || Name.Contains(TEXT("UMP")) ||
		Name.Contains(TEXT(" MP")) || Name.StartsWith(TEXT("MP")) || Name.Contains(TEXT("weapon_mp")) ||
		Name.Contains(TEXT("P90")) || Name.Contains(TEXT("Bizon")))
	{
		return EProp::Compact;
	}
	if (Name.Contains(TEXT("AWP")) || Name.Contains(TEXT("SSG")) || Name.Contains(TEXT("SCAR")) ||
		Name.Contains(TEXT("G3SG1")) || Name.Contains(TEXT("M249")) || Name.Contains(TEXT("Negev")))
	{
		return EProp::Heavy;
	}
	return Weapon >= 0 || !Name.IsEmpty() ? EProp::Long : EProp::None;
}

void AC2UPlayerProxy::SetProp(EProp Prop)
{
	CurrentProp = Prop;
	const bool bGun = Prop == EProp::Sidearm || Prop == EProp::Compact || Prop == EProp::Long || Prop == EProp::Heavy;
	const bool bBlade = Prop == EProp::Blade;
	const bool bShouldered = bGun && Prop != EProp::Sidearm;
	const bool bHeavy = Prop == EProp::Heavy;
	const double Front = Prop == EProp::Sidearm ? 15.0 : Prop == EProp::Compact ? 41.0 : bHeavy ? 72.0 : 57.0;
	const double Breech = bShouldered ? 26.0 : 16.0;
	const double BarrelLength = bShouldered ? 16.0 : 5.0;
	auto Place = [this](UStaticMeshComponent* Piece, bool bVisible, const FVector& Size,
		const FVector& At, const FRotator& Rotation = FRotator::ZeroRotator)
	{
		Piece->SetVisibility(bVisible);
		Piece->SetRelativeLocationAndRotation(At, Rotation);
		Piece->SetRelativeScale3D(Size / BasicShapeSizeCm);
		UStaticMeshComponent* View = ViewPropPieces.FindChecked(Piece);
		View->SetVisibility(bVisible);
		View->SetRelativeTransform(Piece->GetRelativeTransform());
	};
	Place(Receiver, bGun || bBlade, FVector(Breech, bGun ? 5.8 : 3.8, bGun ? 8.0 : 5.0),
		FVector(bShouldered ? 1.0 : 4.0, 0, bGun ? 9.0 : 1.0));
	Place(Shroud, bShouldered, FVector(Front - Breech, bHeavy ? 7.0 : 5.5, 7.5), FVector((Front - BarrelLength) * 0.5 + 7.5, 0, 8.5));
	Place(Tip, bGun, FVector(3.2, 3.2, BarrelLength), FVector(Front - BarrelLength * 0.5, 0, 10), FRotator(90, 0, 0));
	if (bBlade)
	{
		Place(Shroud, true, FVector(22, 1.2, 4.3), FVector(19, 0, 1), FRotator(3, 0, 0));
	}
	Place(Back, bShouldered, FVector(21, 6, 9), FVector(-19, 0, 6));
	Place(Grip, bGun, FVector(7, 4.5, 12), FVector(-1, 0, 1), FRotator(-16, 0, 0));
	Place(Magazine, bShouldered, FVector(8, 5.5, 13), FVector(9, 0, 0), FRotator(-12, 0, 0));
	Place(Optic, bShouldered, FVector(bHeavy ? 17.0 : 7.0, 4.5, bHeavy ? 5.5 : 3.2), FVector(3, 0, 15));
	Place(Utility, Prop == EProp::Utility, FVector(9, 9, 13), FVector(4, 0, 2));
	Muzzle->SetRelativeLocation(FVector(bGun ? Front : 0.0, 0, bGun ? 10.0 : 0.0));
}

void AC2UPlayerProxy::PoseViewModel(EProp Prop, double Shot, double Reload, double ReloadAgeSeconds,
	double Scoped, double Breathing)
{
	const bool bLong = Prop == EProp::Long || Prop == EProp::Heavy || Prop == EProp::Compact;
	const bool bSingleHand = Prop == EProp::Blade || Prop == EProp::Utility;
	// Keep the highest point of the prop below centre, even at peak recoil.
	// The weapon now sits with its grip in the hand (SeatInHand), so the hand is the lowest
	// point: raise and pull in the frame so the gripping hand stays in view, as in CS2.
	const FVector Center(33.0 - 4.0 * Shot - 4.0 * Reload + 2.0 * Scoped,
		17.0 - 6.0 * Reload - 5.0 * Scoped,
		-15.0 + 0.55 * Breathing - 5.0 * Reload - 2.0 * Scoped);
	const FQuat Rotation = FRotator(-7.0 + 4.5 * Shot - 13.0 * Reload, -4.0 - 8.0 * Reload, -19.0 * Reload).Quaternion();
	ViewPropFrame->SetRelativeLocationAndRotation(Center, Rotation);
	const FTransform PropToCamera = ViewPropFrame->GetRelativeTransform();

	FVector LeftWrist = bLong ? FVector(17, -7, 5) : FVector(1, -6, -2);
	if (bLong)
	{
		UStaticMeshComponent* ViewMagazine = ViewPropPieces.FindChecked(Magazine);
		ViewMagazine->SetRelativeTransform(Magazine->GetRelativeTransform());
		const double Reach = Smooth((ReloadAgeSeconds - 0.04) / 0.22) *
			(1.0 - Smooth((ReloadAgeSeconds - 0.82) / 0.24));
		LeftWrist = FMath::Lerp(LeftWrist, ViewMagazine->GetRelativeLocation() + FVector(-2, -7, -3), Reach);
	}
	const FVector RestLeft(36.0, -16.0, -23.0);
	const FVector RestRight(36.0, 19.0, -23.0);
	const FVector Wrists[] = {
		Prop == EProp::None || bSingleHand ? RestLeft : PropToCamera.TransformPosition(LeftWrist),
		Prop == EProp::None ? RestRight : PropToCamera.TransformPosition(ViewRightWrist)
	};
	for (int32 Side = 0; Side < 2; ++Side)
	{
		const FVector Wrist = Wrists[Side];
		const FVector Elbow(14.0, Side == 0 ? -22.0 : 29.0, -38.0);
		const FVector Forearm = Wrist - Elbow;
		BaseViewElbows[Side] = ViewElbows[Side] = Elbow;
		BaseViewWrists[Side] = ViewWrists[Side] = Wrist;
		UStaticMeshComponent* Sleeve = ViewSleeves[Side];
		Sleeve->SetRelativeLocationAndRotation((Wrist + Elbow) * 0.5, FRotationMatrix::MakeFromZ(-Forearm).ToQuat());
		Sleeve->SetRelativeScale3D(FVector(9.5, 9.5, Forearm.Size() + 3.0) / BasicShapeSizeCm);
		const FQuat Hand = Prop == EProp::None || (bSingleHand && Side == 0)
			? FRotationMatrix::MakeFromX(Forearm).ToQuat() : Rotation;
		ViewGloves[Side]->SetRelativeLocationAndRotation(Wrist + Hand.RotateVector(FVector(3, 0, 0)), Hand);
		BaseViewGloves[Side] = ViewGloves[Side]->GetRelativeTransform();
	}
}

void AC2UPlayerProxy::ApplyAgentView(UC2UAgentModel* Agent, const FString& Path, bool bAsyncImport)
{
	if (UC2UAgentModel* Previous = ViewAgent.Get(); Previous && Previous != Agent)
	{
		Previous->ClearFirstPerson();
		Previous->ShowFirstPersonBody(false);
	}
	ViewAgent = Agent;
	ViewAgentPath = Path;
	bAsyncViewAgentImport = bAsyncImport;
	bool bOriginal = false;
	if (Agent)
	{
		TArray<FC2UPlayerRagdollPart> Arms;
		const FTransform RigToWorld = ViewRigFrame->GetComponentTransform();
		for (int32 Side = 0; Side < 2; ++Side)
		{
			const bool bLeft = Side == 0;
			Arms.Add({bLeft ? EC2UPlayerPart::ForearmLeft : EC2UPlayerPart::ForearmRight,
				ViewSleeves[Side], true, RigToWorld.TransformPosition(ViewElbows[Side])});
			Arms.Add({bLeft ? EC2UPlayerPart::HandLeft : EC2UPlayerPart::HandRight,
				ViewGloves[Side], true, RigToWorld.TransformPosition(ViewWrists[Side])});
		}
		Agent->SetHandTargets(GetHandTargets(false), GetHandTargets(true));
		bOriginal = Agent->ApplyFirstPersonPose(Path, Arms, *ViewRigFrame,
			NativeViewPose ? &NativeViewPose->BonesInCamera : nullptr,
			NativeViewPose ? &NativeViewPose->FingerRotations : nullptr, bAsyncImport);
		Agent->SetFirstPersonHidden(bRainViewScoped || bViewModelBlocked);
	}
	bHasOriginalViewArms = bOriginal;
	UpdateFallbackViewArmVisibility();
}

void AC2UPlayerProxy::RequestPovAssetRefresh()
{
	if (AC2UReplayActor* Replay = Cast<AC2UReplayActor>(GetOwner()); IsValid(Replay) && Replay->GetWorld())
	{
		Replay->RequestPovRefresh(this);
	}
}

void AC2UPlayerProxy::UpdateFallbackViewArmVisibility()
{
	// Keep scoped fallback arms hidden while the next view pose is being applied.
	const bool bHideArms = bRainViewScoped || bViewModelBlocked || bHasOriginalViewArms;
	for (int32 Side = 0; Side < 2; ++Side)
	{
		ViewSleeves[Side]->SetHiddenInGame(bHideArms);
		ViewGloves[Side]->SetHiddenInGame(bHideArms);
	}
}

void AC2UPlayerProxy::BecomeViewTarget(APlayerController* PC)
{
	Super::BecomeViewTarget(PC);
	if (PC && PC->IsLocalController())
	{
		bIsLocalViewTarget = true;
		RefreshReplayXRay();
	}
	SetActorTickEnabled(true);
	bRainHasRoofProbe = false;
}

void AC2UPlayerProxy::EndViewTarget(APlayerController* PC)
{
	Super::EndViewTarget(PC);
	if (PC && PC->IsLocalController())
	{
		bIsLocalViewTarget = false;
		RefreshReplayXRay();
	}
	if (bAsyncViewAgentImport)
	{
		ApplyAgentView(nullptr, FString());
	}
	SetActorTickEnabled(false);
	HideFirstPersonRain();
	bRainHasRoofProbe = false;
}

void AC2UPlayerProxy::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	// Weather can be toggled with a stationary, paused replay camera. During
	// playback SetReplayScope already updates from the final pose that frame.
	if (const UWorld* World = GetWorld(); World && LastRainUpdateTime != World->GetRealTimeSeconds())
	{
		UpdateFirstPersonRain();
	}
}

void AC2UPlayerProxy::HideFirstPersonRain()
{
	for (UStaticMeshComponent* Drop : ViewRainDrops)
	{
		if (Drop->GetVisibleFlag())
		{
			Drop->SetVisibility(false);
		}
	}
}

void AC2UPlayerProxy::UpdateFirstPersonRain()
{
	UWorld* World = GetWorld();
	LastRainUpdateTime = World ? World->GetRealTimeSeconds() : -1.0;
	const APlayerController* PC = World ? World->GetFirstPlayerController() : nullptr;
	if (!World || !ViewRainMaterial || !bRainViewPosed || bRainViewScoped || bViewModelBlocked || IsHidden()
		|| (PC && PC->GetViewTarget() != this))
	{
		HideFirstPersonRain();
		return;
	}

	const double Now = World->GetRealTimeSeconds();
	if (!RainSky.IsValid() && Now >= NextRainSkyLookup)
	{
		NextRainSkyLookup = Now + 0.5;
		for (TActorIterator<AC2USkyActor> It(World); It; ++It)
		{
			RainSky = *It;
			break;
		}
	}
	const AC2USkyActor* Sky = RainSky.Get();
	if (!Sky || !Sky->IsStormEnabled())
	{
		bRainHasRoofProbe = false;
		HideFirstPersonRain();
		return;
	}

	const FVector Eye = PovCamera->GetComponentLocation();
	const double ProbeMovementSq = FVector::DistSquared(Eye, LastRainProbeEye);
	// Watch the player's physical position, not the FOV-scaled hands. Trace down like
	// scene rain so one-sided roofs are hit. Allow only one world-static trace per 0.10 s.
	if (Now >= NextRainRoofProbe && (!bRainHasRoofProbe || ProbeMovementSq > FMath::Square(12.0)
		|| Now >= NextRainRoofProbe + 0.4))
	{
		const FCollisionObjectQueryParams MapObjects(ECC_WorldStatic);
		const FCollisionQueryParams Query(SCENE_QUERY_STAT(C2UViewRainRoof), true, this);
		bRainUnderRoof = World->LineTraceTestByObjectType(Eye + FVector(0, 0, 6000), Eye, MapObjects, Query);
		bRainHasRoofProbe = true;
		LastRainProbeEye = Eye;
		NextRainRoofProbe = Now + 0.10;
	}
	else if (bRainHasRoofProbe && ProbeMovementSq >= FMath::Square(95.0))
	{
		// A seek or teleport can invalidate the old exposure before the next permitted probe.
		bRainHasRoofProbe = false;
	}
	if (!bRainHasRoofProbe || bRainUnderRoof)
	{
		HideFirstPersonRain();
		return;
	}

	FTransform Hands[2];
	FTransform Forearms[2];
	const UC2UAgentModel* Agent = ViewAgent.Get();
	if (!bHasOriginalViewArms || !Agent || !Agent->GetFirstPersonRainFrames(Hands, Forearms))
	{
		const FTransform RigWorld = ViewRigFrame->GetComponentTransform();
		for (int32 Side = 0; Side < 2; ++Side)
		{
			const FVector Elbow = RigWorld.TransformPosition(ViewElbows[Side]);
			const FVector Wrist = RigWorld.TransformPosition(ViewWrists[Side]);
			Hands[Side] = FTransform(ViewGloves[Side]->GetComponentQuat(), Wrist);
			Forearms[Side] = FTransform(FRotationMatrix::MakeFromXZ(Wrist - Elbow, RigWorld.GetUnitAxis(EAxis::Z)).ToQuat(),
				FMath::Lerp(Elbow, Wrist, 0.76));
		}
	}

	UStaticMesh* Sphere = ViewGloves[0]->GetStaticMesh();
	if (!Sphere)
	{
		return;
	}
	while (ViewRainDrops.Num() < MaxViewRainDrops)
	{
		UStaticMeshComponent* Drop = NewObject<UStaticMeshComponent>(this, NAME_None, RF_Transient);
		Drop->SetupAttachment(ViewRigFrame);
		Drop->SetMobility(EComponentMobility::Movable);
		Drop->SetStaticMesh(Sphere);
		Drop->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		Drop->SetGenerateOverlapEvents(false);
		Drop->SetCanEverAffectNavigation(false);
		Drop->SetOnlyOwnerSee(true);
		Drop->SetFirstPersonPrimitiveType(EFirstPersonPrimitiveType::FirstPerson);
		Drop->SetCastShadow(false);
		Drop->SetAffectDynamicIndirectLighting(false);
		Drop->SetVisibleInRayTracing(false);
		Drop->SetReceivesDecals(false);
		Drop->SetVisibility(false);
		Drop->ComponentTags.Add(TEXT("C2U.POV.RainDrop"));
		UMaterialInstanceDynamic* Water = UMaterialInstanceDynamic::Create(ViewRainMaterial, Drop);
		Water->SetVectorParameterValue(TEXT("baseColorFactor"), FLinearColor(0.22f, 0.31f, 0.38f, 0.66f));
		Water->SetVectorParameterValue(TEXT("emissiveFactor"), FLinearColor(0.035f, 0.05f, 0.065f));
		Water->SetScalarParameterValue(TEXT("metallicFactor"), 0.f);
		Water->SetScalarParameterValue(TEXT("roughnessFactor"), 0.07f);
		Drop->SetMaterial(0, Water);
		AddInstanceComponent(Drop);
		Drop->RegisterComponent();
		ViewRainDrops.Add(Drop);
	}

	for (int32 Side = 0; Side < 2; ++Side)
	{
		const double Sign = Side == 0 ? -1.0 : 1.0;
		for (int32 Slot = 0; Slot < ViewRainDropsPerArm; ++Slot)
		{
			UStaticMeshComponent* Drop = ViewRainDrops[Side * ViewRainDropsPerArm + Slot];
			const bool bCuff = Slot >= 2;
			const FTransform& Frame = bCuff ? Forearms[Side] : Hands[Side];
			const FVector Axis = Frame.GetUnitAxis(EAxis::X);
			const FVector Out = Frame.GetUnitAxis(EAxis::Z);
			const double Clock = RainReplaySeconds * (0.78 + 0.14 * Slot) + 0.24 * Slot + 0.31 * Side;
			const double Phase = Clock - FMath::FloorToDouble(Clock);
			const double Run = Smooth(Phase / 0.66);
			const double Fall = (Slot & 1) ? FMath::Max(0.0, (Phase - 0.66) / 0.34) : 0.0;
			const double Window = Smooth(Phase / 0.15) * (1.0 - Smooth((Phase - 0.83) / 0.17));
			if (Window < 0.06)
			{
				Drop->SetVisibility(false);
				continue;
			}
			const FVector Down = FVector::DownVector;
			const FVector RunAxis = FVector::VectorPlaneProject(Down, Out).GetSafeNormal(UE_SMALL_NUMBER, Axis);
			const FVector Start = Frame.TransformPosition(FVector(bCuff ? -1.8 + 2.5 * (Slot - 2) : 3.4 + Slot * 2.0,
				Sign * ((Slot & 1) ? 1.9 : -1.2), bCuff ? 4.3 : 2.45));
			const FVector Center = Start + RunAxis * (Run * ((Slot & 1) ? 0.95 : 0.50)) + Down * (Fall * Fall * 5.0);
			const FVector LongAxis = FMath::Lerp(RunAxis, Down, Smooth(Fall * 3.0)).GetSafeNormal(UE_SMALL_NUMBER, Down);
			const FVector Size = FVector(0.40, 0.36, 0.58 + 1.05 * Fall) * (0.42 + 0.58 * Window);
			const bool bWasVisible = Drop->GetVisibleFlag();
			Drop->SetWorldTransform(FTransform(FRotationMatrix::MakeFromZ(LongAxis).ToQuat(), Center,
				Size / BasicShapeSizeCm), false, nullptr, ETeleportType::TeleportPhysics);
			if (!bWasVisible)
			{
				Drop->ResetSceneVelocity();
				Drop->SetVisibility(true);
			}
		}
	}
}

void AC2UPlayerProxy::SetFirstPersonBodyVisible(bool bShow)
{
	UC2UAgentModel* Agent = ViewAgent.Get();
	const bool bOriginal = Agent && Agent->ShowFirstPersonBody(bShow);
	const bool bFallback = bShow && !bOriginal;
	if (bShowingFallbackBody == bFallback)
	{
		return;
	}
	bShowingFallbackBody = bFallback;
	for (const FC2UPlayerRagdollPart& Part : RagdollParts)
	{
		if (Part.Part >= EPart::ThighLeft)
		{
			Part.Mesh->SetOwnerNoSee(!bFallback);
		}
	}
}

void AC2UPlayerProxy::FitViewModelToWorld()
{
	UWorld* World = GetWorld();
	if (!World || CurrentProp == EProp::None)
	{
		if (bViewModelBlocked)
		{
			bViewModelBlocked = false;
			UpdateViewModelVisibility();
		}
		return;
	}

	const FTransform EyeToWorld = PovCamera->GetComponentTransform();
	const FVector Eye = EyeToWorld.GetLocation();
	const double ProjectionScale = PovCamera->bEnableFirstPersonScale ? PovCamera->FirstPersonScale : 1.0;
	FBox WeaponBounds(ForceInit);
	const auto AddBounds = [&](const UMeshComponent& Mesh)
	{
		const FTransform ToEye = Mesh.GetComponentTransform().GetRelativeTransform(EyeToWorld);
		WeaponBounds += Mesh.GetLocalBounds().GetBox().TransformBy(ToEye);
	};
	if (bHasOriginalViewWeapon)
	{
		for (const USceneComponent* Child : ViewWeapon->GetAttachChildren())
		{
			if (const UMeshComponent* Mesh = Cast<UMeshComponent>(Child); Mesh && Mesh->GetVisibleFlag())
			{
				AddBounds(*Mesh);
			}
		}
	}
	if (!WeaponBounds.IsValid)
	{
		for (const auto& Piece : ViewPropPieces)
		{
			if (Piece.Value->GetVisibleFlag())
			{
				AddBounds(*Piece.Value);
			}
		}
	}

	double Fit = 1.0;
	if (WeaponBounds.IsValid && WeaponBounds.Max.X > UE_SMALL_NUMBER)
	{
		const FVector Mid = WeaponBounds.GetCenter();
		const double Front = WeaponBounds.Max.X;
		const FVector Probes[] = {
			FVector(Front, Mid.Y, Mid.Z),
			FVector(Front, WeaponBounds.Min.Y, WeaponBounds.Min.Z),
			FVector(Front, WeaponBounds.Min.Y, WeaponBounds.Max.Z),
			FVector(Front, WeaponBounds.Max.Y, WeaponBounds.Min.Z),
			FVector(Front, WeaponBounds.Max.Y, WeaponBounds.Max.Z)
		};
		const FCollisionObjectQueryParams MapObjects(ECC_WorldStatic);
		const FCollisionQueryParams Query(SCENE_QUERY_STAT(C2UViewWeaponClearance), true, this);
		const FCollisionShape Clearance = FCollisionShape::MakeSphere(2.0f);
		for (const FVector& Probe : Probes)
		{
			FHitResult Hit;
			// UE renders first-person primitives at this compressed depth. Sweep the
			// rendered envelope against the same complex map geometry as replay traces.
			const FVector End = EyeToWorld.TransformPosition(Probe * ProjectionScale);
			if (World->SweepSingleByObjectType(Hit, Eye, End, FQuat::Identity, MapObjects, Clearance, Query))
			{
				Fit = FMath::Min(Fit, static_cast<double>(Hit.Time));
			}
		}
	}

	// Compress about the recorded eye, preserving the screen-space pose and every
	// hand-to-weapon transform. Hide the rig if compression would clip the gripping hand.
	static const FName RightHand(TEXT("hand_R"));
	const FTransform* AnimatedHand = NativeViewPose ? NativeViewPose->BonesInCamera.Find(RightHand) : nullptr;
	const FVector WristInRig = AnimatedHand ? AnimatedHand->GetLocation() : ViewWrists[1];
	const FVector GripInEye = ViewRigFrame->GetRelativeTransform().TransformPosition(WristInRig);
	const double NearClearance = GNearClippingPlane + 2.0;
	const double GripDepth = GripInEye.X * ProjectionScale;
	const double VisibleDepth = GripDepth > NearClearance ? GripDepth : WeaponBounds.Max.X * ProjectionScale;
	const bool bBlocked = Fit < 1.0 && Fit * VisibleDepth <= NearClearance;
	if (Fit < 1.0 && !bBlocked)
	{
		FTransform Local = ViewRigFrame->GetRelativeTransform();
		Local.ScaleTranslation(Fit);
		Local.SetScale3D(Local.GetScale3D() * Fit);
		ViewRigFrame->SetRelativeTransform(Local);
	}
	if (bViewModelBlocked != bBlocked)
	{
		bViewModelBlocked = bBlocked;
		UpdateViewModelVisibility();
	}
}

void AC2UPlayerProxy::UpdateViewModelVisibility()
{
	const bool bHide = bRainViewScoped || bViewModelBlocked;
	ViewWeapon->SetHiddenInGame(bHide, true);
	for (const auto& Piece : ViewPropPieces)
	{
		Piece.Value->SetHiddenInGame(bHide || bHasOriginalViewWeapon);
	}
	UpdateFallbackViewArmVisibility();
	if (UC2UAgentModel* Agent = ViewAgent.Get())
	{
		Agent->SetFirstPersonHidden(bHide);
	}
}

void AC2UPlayerProxy::SetReplayScope(float FieldOfView, bool bHideViewModel)
{
	PovCamera->SetFieldOfView(FieldOfView);
	bRainViewScoped = bHideViewModel;
	UpdateViewModelVisibility();
	UpdateFirstPersonRain();
	SetFirstPersonBodyVisible(bWantsFirstPersonBody && !bHideViewModel);
}

double AC2UPlayerProxy::InspectDuration() const
{
	return ViewWeapon ? ViewWeapon->GetInspectDuration() : 0.0;
}

void AC2UPlayerProxy::PreviewInspect(double Seconds)
{
	ApplyViewAnimation(Seconds, -1.0, -1.0, -1.0, 0.0, 0.0, FVector::ZeroVector, FVector::ZeroVector, 0.0, false, false);
	const FString Path = ViewAgentPath;
	ApplyAgentView(ViewAgent.Get(), Path, bAsyncViewAgentImport);
	UpdateFirstPersonRain();
}

void AC2UPlayerProxy::ApplyViewAnimation(double InspectAge, double ShotAge, double ReloadAge,
	double DrawAge, double ViewTravel, double TimeSeconds, const FVector& LocalVelocity,
	const FVector& LocalAcceleration, double Duck, bool bAirborne, bool bScoped, bool bReloadEmpty,
	TArrayView<const double> PreviousInspects, const FVector2D& LookRate, double ViewBobPhase, double ViewLean)
{
	const double Air = ViewAirBlend < 0.0 ? static_cast<double>(bAirborne) : ViewAirBlend;
	const double Scope = ViewScopeBlend < 0.0 ? static_cast<double>(bScoped) : ViewScopeBlend;
	// The viewmodel shoot clip animates the weapon. A short separate impulse supplies
	// the view kick, which is not carried by the exported viewmodel skeleton.
	const double Recoil = CurrentProp != EProp::Blade && CurrentProp != EProp::Utility && ShotAge >= 0.0 && ShotAge < 0.22
		? FMath::Exp(-ShotAge * 24.0) * (1.0 - Smooth(ShotAge / 0.22)) : 0.0;
	const double Kick = CurrentProp == EProp::Heavy ? 1.6 : CurrentProp == EProp::Sidearm ? 1.0 : 1.2;
	FRotator View = RecordedPovRotation;
	View.Pitch += Kick * Recoil;
	// UE positive roll tilts the camera toward its right side.
	View.Roll += ViewLean * 1.15 * (1.0 - Scope) - 0.17 * Recoil;
	PovCamera->SetRelativeRotation(View);
	EC2UFirstPersonAction Action = EC2UFirstPersonAction::Idle;
	double Time = TimeSeconds;
	const auto Select = [&](EC2UFirstPersonAction Candidate, double Age)
	{
		const double Duration = Age >= 0.0 ? ViewWeapon->GetFirstPersonDuration(Candidate) : 0.0;
		if (Duration <= 0.0 || Age >= Duration)
		{
			return false;
		}
		Action = Candidate;
		Time = Age;
		return true;
	};
	const double DrawDuration = DrawAge >= 0.0 && InspectAge >= 0.0
		? ViewWeapon->GetFirstPersonDuration(EC2UFirstPersonAction::Draw) : 0.0;
	const double DrawAtInspect = DrawAge - InspectAge;
	const bool bInspectDuringDraw = DrawAtInspect >= 0.0 && DrawAtInspect < DrawDuration;
	const bool bRestart = !PreviousInspects.IsEmpty()
		&& PreviousInspects[0] - InspectAge < ViewWeapon->GetFirstPersonDuration(EC2UFirstPersonAction::Inspect);
	const EC2UFirstPersonAction InspectAction = bInspectDuringDraw && !bRestart
		&& ViewWeapon->GetFirstPersonDuration(EC2UFirstPersonAction::InspectDraw) > 0.0
		? EC2UFirstPersonAction::InspectDraw : EC2UFirstPersonAction::Inspect;
	if (!Select(InspectAction, InspectAge)
		&& !Select(EC2UFirstPersonAction::Fire, ShotAge)
		&& !(bReloadEmpty && Select(EC2UFirstPersonAction::ReloadEmpty, ReloadAge))
		&& !Select(EC2UFirstPersonAction::Reload, ReloadAge)
		&& !Select(EC2UFirstPersonAction::Draw, DrawAge))
	{
		if (bScoped)
		{
			Select(EC2UFirstPersonAction::Scope, 0.0);
		}
	}
	const bool bFallbackDraw = Action == EC2UFirstPersonAction::Idle && !bScoped && DrawAge >= 0.0 && DrawAge < 0.4
		&& ViewWeapon->GetFirstPersonDuration(EC2UFirstPersonAction::Draw) <= 0.0;
	const double Raise = bFallbackDraw ? 1.0 - Smooth(DrawAge / 0.4) : 0.0;
	const FTransform DrawOffset(FRotator(-15.0 * Raise, 0.0, 0.0), FVector(-4.0 * Raise, 0.0, -9.0 * Raise));
	const FTransform Motion = ViewRigMotion(LocalVelocity, LookRate,
		ViewWalkBlend, FMath::Clamp(Duck, 0.0, 1.0), Air, Scope, ViewLanding, ViewTravel);
	// CS:GO-style weapon bob: a gentle figure eight in step with the feet. One sideways sway
	// per stride, a small dip on every step. Faded by speed, shift-walk, crouch, air and scope.
	const double BobPhase = (ViewBobPhase >= 0.0 ? ViewBobPhase : ViewGaitCycles) * UE_TWO_PI;
	// Same smoothed movement amount as the rig's retraction (ViewTravel), not the raw speed.
	const double Moving = ViewTravel >= 0.0 ? ViewTravel : Smooth((LocalVelocity.Size2D() - 15.0) / 220.0);
	const double BobWeight = Moving * (1.0 - Air)
		* FMath::Lerp(1.0, 0.37, FMath::Max(ViewWalkBlend, Smooth(-LocalVelocity.X / 220.0))) * FMath::Lerp(1.0, 0.7, FMath::Clamp(Duck, 0.0, 1.0)) * FMath::Lerp(1.0, 0.08, Scope);
	const double Sway = FMath::Sin(BobPhase);
	const double Dip = FMath::Sin(2.0 * BobPhase);
	const FTransform Bob(FRotator(0.11 * Dip, 0.0, 0.20 * Sway) * BobWeight,
		FVector(0.0, 0.32 * Sway, 0.18 * Dip) * BobWeight);
	ViewRigFrame->SetRelativeTransform(DrawOffset * Bob * Motion);
	if (!NativeViewPose)
	{
		NativeViewPose = MakeShared<FC2UFirstPersonPose>();
	}
	if (ViewWeapon->SampleFirstPersonPose(Action, Time, *NativeViewPose))
	{
		// The original inspect graph uses a 0.3 s InOutQuad ForceRestart.
		// Reconstruct each interrupted blend at its event time so seek and playback agree.
		constexpr double RestartDuration = InspectRestartDuration;
		const bool bInspectAction = Action == EC2UFirstPersonAction::Inspect || Action == EC2UFirstPersonAction::InspectDraw;
		constexpr double DrawBlendDuration = 0.2;
		if (bInspectAction && ((Time < RestartDuration && !PreviousInspects.IsEmpty())
			|| (Time < DrawBlendDuration && bInspectDuringDraw)))
		{
			const auto BlendPose = [](FC2UFirstPersonPose& Target, const FC2UFirstPersonPose& Source, float SourceWeight)
			{
				Target.WeaponInCamera.BlendWith(Source.WeaponInCamera, SourceWeight);
				for (auto& Bone : Target.BonesInCamera)
				{
					if (const FTransform* Value = Source.BonesInCamera.Find(Bone.Key))
					{
						Bone.Value.BlendWith(*Value, SourceWeight);
					}
				}
				for (auto& Finger : Target.FingerRotations)
				{
					if (const FQuat* Value = Source.FingerRotations.Find(Finger.Key))
					{
						Finger.Value = FQuat::Slerp(Finger.Value, *Value, SourceWeight).GetNormalized();
					}
				}
				for (auto& Bone : Target.WeaponBoneLocals)
				{
					if (const FTransform* Value = Source.WeaponBoneLocals.Find(Bone.Key))
					{
						Bone.Value.BlendWith(*Value, SourceWeight);
					}
				}
			};
			const auto SourceWeight = [](double Age)
			{
				return static_cast<float>(1.0 - FMath::InterpEaseInOut(0.0, 1.0, FMath::Clamp(Age / AC2UPlayerProxy::InspectRestartDuration, 0.0, 1.0), 2.0));
			};
			const double ClipDuration = ViewWeapon->GetFirstPersonDuration(EC2UFirstPersonAction::Inspect);
			FC2UFirstPersonPose Source;
			if (!bRestart && bInspectDuringDraw && Time < DrawBlendDuration)
			{
				if (ViewWeapon->SampleFirstPersonPose(EC2UFirstPersonAction::Draw,
					FMath::Min(DrawAge, DrawDuration), Source))
				{
					BlendPose(*NativeViewPose, Source, static_cast<float>(1.0 - Time / DrawBlendDuration));
				}
			}
			bool bHasSource = false;
			for (int32 I = PreviousInspects.Num() - 1; I >= 0; --I)
			{
				const double Age = PreviousInspects[I];
				const double NextAge = I == 0 ? Time : PreviousInspects[I - 1];
				const double Elapsed = Age - NextAge;
				const double PreviousDrawAtInspect = DrawAge - Age;
				const bool bFromDraw = I == PreviousInspects.Num() - 1
					&& PreviousDrawAtInspect >= 0.0 && PreviousDrawAtInspect < DrawDuration;
				const double DrawInspectDuration = bFromDraw
					? ViewWeapon->GetFirstPersonDuration(EC2UFirstPersonAction::InspectDraw) : 0.0;
				if (Elapsed >= FMath::Max(ClipDuration, DrawInspectDuration))
				{
					bHasSource = false;
					continue;
				}
				FC2UFirstPersonPose Pose;
				const EC2UFirstPersonAction PreviousAction = Elapsed < DrawInspectDuration
					? EC2UFirstPersonAction::InspectDraw : EC2UFirstPersonAction::Inspect;
				const bool bSampled = ViewWeapon->SampleFirstPersonPose(PreviousAction, Elapsed, Pose);
				if (bSampled && bFromDraw && Elapsed < DrawBlendDuration)
				{
					FC2UFirstPersonPose DrawPose;
					if (ViewWeapon->SampleFirstPersonPose(EC2UFirstPersonAction::Draw,
						FMath::Min(DrawAge - NextAge, DrawDuration), DrawPose))
					{
						BlendPose(Pose, DrawPose, static_cast<float>(1.0 - Elapsed / DrawBlendDuration));
					}
				}
				if (bSampled && bHasSource)
				{
					BlendPose(Pose, Source, SourceWeight(Elapsed));
				}
				Source = MoveTemp(Pose);
				bHasSource = bSampled;
			}
			if (bHasSource)
			{
				BlendPose(*NativeViewPose, Source, SourceWeight(Time));
			}
		}
		if (ViewWeapon->ApplyFirstPersonAnimation(*NativeViewPose, ViewRigFrame->GetComponentTransform()))
		{
			FitViewModelToWorld();
			return;
		}
	}
	NativeViewPose.Reset();
	ViewWeapon->ResetFirstPersonAnimation();
	ApplyInspect(InspectAge);
	FitViewModelToWorld();
}

void AC2UPlayerProxy::ApplyInspect(double Seconds)
{
	FC2UWeaponInspectPose Pose;
	const double Duration = Seconds >= 0.0 ? InspectDuration() : 0.0;
	if (Duration > 0.0 && Seconds < Duration)
	{
		ViewWeapon->ApplyInspectPose(Seconds, &Pose);
	}
	else
	{
		ViewWeapon->ResetInspectPose();
	}
	const FTransform Anchor = ViewPropFrame->GetRelativeTransform();
	const FQuat Rotation = Anchor.GetRotation();
	for (int32 Side = 0; Side < 2; ++Side)
	{
		const auto& WristDelta = Side == 0 ? Pose.WristLeftDelta : Pose.WristRightDelta;
		const auto& ElbowDelta = Side == 0 ? Pose.ElbowLeftDelta : Pose.ElbowRightDelta;
		const FVector Wrist = BaseViewWrists[Side] + (WristDelta ? Anchor.TransformVector(WristDelta->GetLocation()) : FVector::ZeroVector);
		const FVector Elbow = BaseViewElbows[Side] + (ElbowDelta ? Anchor.TransformVector(ElbowDelta->GetLocation()) : FVector::ZeroVector);
		ViewElbows[Side] = Elbow;
		ViewWrists[Side] = Wrist;
		const FVector Forearm = Wrist - Elbow;
		ViewSleeves[Side]->SetRelativeLocationAndRotation((Wrist + Elbow) * 0.5, FRotationMatrix::MakeFromZ(-Forearm).ToQuat());
		ViewSleeves[Side]->SetRelativeScale3D(FVector(9.5, 9.5, Forearm.Size() + 3.0) / BasicShapeSizeCm);
		const FQuat HandDelta = WristDelta ? Rotation * WristDelta->GetRotation() * Rotation.Inverse() : FQuat::Identity;
		FTransform Hand = BaseViewGloves[Side];
		Hand.SetLocation(Wrist + HandDelta.RotateVector(Hand.GetLocation() - BaseViewWrists[Side]));
		Hand.SetRotation(HandDelta * Hand.GetRotation());
		ViewGloves[Side]->SetRelativeTransform(Hand);
	}
}

void AC2UPlayerProxy::ApplyWeaponAppearance(const FString& WeaponName, const FString& SkinKey)
{
	if (RenderedWeaponName == WeaponName && RenderedWeaponSkin == SkinKey)
	{
		return;
	}
	RenderedWeaponName = WeaponName;
	RenderedWeaponSkin = SkinKey;
	const bool bOriginalView = !WeaponName.IsEmpty() && ViewWeapon->LoadWeapon(WeaponName, SkinKey);
	bHasOriginalViewWeapon = bOriginalView;
	const bool bOriginalWorld = !WeaponName.IsEmpty() && WorldWeapon->LoadWeapon(WeaponName, SkinKey);
	if (!bOriginalView)
	{
		ViewWeapon->ClearModel();
	}
	if (!bOriginalWorld)
	{
		WorldWeapon->ClearModel();
	}
	bHasOriginalWorldWeapon = bOriginalWorld;
	ReseatWeapons();
}

void AC2UPlayerProxy::ReseatWeapons()
{
	// Put each original model's hand attachment on the wrist that holds it, as the game does
	// when it parents the weapon to hand_R. Without this the model's origin sat at the wrist
	// and the gun floated a hand's length away from the palm. Runs again when a model that
	// was importing in the background arrives (UC2UWeaponModel::OnModelReady).
	const auto SeatInHand = [](UC2UWeaponModel* Weapon, const FVector& Wrist)
	{
		const TOptional<FTransform> Grip = Weapon->GetHandGrip();
		Weapon->SetRelativeLocation(Grip ? Wrist - Grip->GetLocation() : FVector::ZeroVector);
	};
	SeatInHand(WorldWeapon, WorldRightWrist);
	SeatInHand(ViewWeapon, ViewRightWrist);
	for (const auto& Piece : ViewPropPieces)
	{
		Piece.Key->SetHiddenInGame(bHasOriginalWorldWeapon);
		Piece.Value->SetHiddenInGame(bRainViewScoped || bViewModelBlocked || bHasOriginalViewWeapon);
	}
	RefreshReplayXRay();
}

UC2UAgentModel::FHandTargets AC2UPlayerProxy::GetHandTargets(bool bFirstPerson)
{
	UC2UAgentModel::FHandTargets Hands;
	UC2UWeaponModel* Weapon = bFirstPerson ? ViewWeapon.Get() : WorldWeapon.Get();
	if (!Weapon)
	{
		return Hands;
	}
	Hands.Right = Weapon->GetHandGripWorld();
	if (!Hands.Right)
	{
		return Hands;
	}
	Hands.Grip = Weapon->GetGripPose();
	// Guns are held in both hands, the support hand where the original idle puts it.
	// Knives and utility stay one-handed.
	const bool bTwoHanded = CurrentProp == EProp::Sidearm || CurrentProp == EProp::Compact
		|| CurrentProp == EProp::Long || CurrentProp == EProp::Heavy;
	if (bTwoHanded)
	{
		Hands.Left = Weapon->GetHandGripWorld(true);
	}
	return Hands;
}

FName AC2UPlayerProxy::GetLocomotionSet() const
{
	if (CurrentProp == EProp::Sidearm)
	{
		return TEXT("pistol");
	}
	if (CurrentProp == EProp::Blade || CurrentProp == EProp::Utility || CurrentProp == EProp::None)
	{
		return TEXT("knife");
	}
	return TEXT("rifle");
}

void AC2UPlayerProxy::AlignWorldWeaponToHand(const FTransform& HandWorld)
{
	const TOptional<FTransform> Current = WorldWeapon->GetHandGripWorld();
	if (!Current)
	{
		return;
	}
	// The agent and weapon use different imported basis conventions. Both hand transforms here
	// already use the agent basis, so their relative rotation is a world-space correction.
	const FQuat Correction = (HandWorld.GetRotation() * Current->GetRotation().Inverse()).GetNormalized();
	const FVector Location = HandWorld.GetLocation()
		+ Correction.RotateVector(PropFrame->GetComponentLocation() - Current->GetLocation());
	PropFrame->SetWorldLocationAndRotation(Location, Correction * PropFrame->GetComponentQuat());
}

FTransform AC2UPlayerProxy::GetMuzzleTransform(bool bSilenced) const
{
	FTransform Transform = Muzzle->GetComponentTransform();
	if (const TOptional<FTransform> Barrel = GetVisualMuzzle(false, bSilenced))
	{
		Transform.SetLocation(Barrel->GetLocation());
	}
	return Transform;
}

TOptional<FTransform> AC2UPlayerProxy::GetVisualMuzzle(bool bFirstPerson, bool bSilenced) const
{
	if (IsHidden() || (bFirstPerson && bViewModelBlocked)
		|| CurrentProp == EProp::None || CurrentProp == EProp::Blade || CurrentProp == EProp::Utility)
	{
		return {};
	}
	if (UC2UWeaponModel* Weapon = bFirstPerson ? ViewWeapon.Get() : WorldWeapon.Get())
	{
		if (const TOptional<FTransform> Barrel = Weapon->GetMuzzleSocketWorld(bSilenced))
		{
			return Barrel;
		}
	}
	return bFirstPerson ? Muzzle->GetRelativeTransform() * ViewPropFrame->GetComponentTransform() : Muzzle->GetComponentTransform();
}

double AC2UPlayerProxy::GaitCadence(double SpeedCmPerSecond, double DuckAmount)
{
	// Steps/s rises roughly linearly with speed: ~1.8 at 1.4 m/s (normal walk), ~2.3 at
	// CS2's 3.3 m/s "walk", ~3.0 at its 6.35 m/s run.
	const double MetresPerSecond = FMath::Max(SpeedCmPerSecond, 0.0) / 100.0;
	const double Cadence = FMath::Clamp(1.5 + 0.24 * MetresPerSecond, 1.5, 3.0);
	return Cadence * (1.0 - 0.15 * FMath::Clamp(DuckAmount, 0.0, 1.0));
}

double AC2UPlayerProxy::GaitCyclesPerCm(double SpeedCmPerSecond, double DuckAmount)
{
	// cycles/s = cadence / 2; per cm = that / speed. Below walking pace keep the slow-walk
	// cycle length so shuffling in place still steps slowly instead of freezing.
	const double Speed = FMath::Max(SpeedCmPerSecond, 60.0);
	return 0.5 * GaitCadence(Speed, DuckAmount) / Speed;
}

void AC2UPlayerProxy::ApplySample(const C2U::FPlayerSample& Sample)
{
	PoseReplay(Sample, 0.0, 0.0, -1.0);
	if (bRainViewPosed)
	{
		FitViewModelToWorld();
	}
	SetFirstPersonBodyVisible(bWantsFirstPersonBody && !Sample.bScoped);
}

void AC2UPlayerProxy::PoseReplay(const C2U::FPlayerSample& Sample, double GaitCycles, double ReplaySeconds,
	double ShotAgeSeconds, const FVector& AccelerationCmPerSecondSquared, double LandingAgeSeconds,
	const FString& WeaponName, double ReloadAgeSeconds, double AirBlend, double WalkBlend, double ScopeBlend, bool bPoseViewModel)
{
	bRainViewPosed = bPoseViewModel && Sample.bValid && Sample.bAlive;
	ViewGaitCycles = GaitCycles;
	RainReplaySeconds = FMath::IsFinite(ReplaySeconds) ? ReplaySeconds : 0.0;
	if (!bRainViewPosed)
	{
		HideFirstPersonRain();
	}
	// Start the owner-only body slightly before the waist can enter the bottom of the view.
	bWantsFirstPersonBody = bPoseViewModel && Sample.bValid && Sample.bAlive && Sample.Pitch < -32.0;
	if (!bWantsFirstPersonBody)
	{
		SetFirstPersonBodyVisible(false);
	}
	if (!Sample.bValid)
	{
		SetActorHiddenInGame(true);
		return;
	}

	// The root and POV retain the original feet position, view yaw, and demo eye height.
	const FRotator ViewYaw(0, Sample.Yaw, 0);
	SetActorLocationAndRotation(Position(Sample.Position), ViewYaw);
	const double Duck = FMath::Clamp(static_cast<double>(Sample.DuckAmount), 0.0, 1.0);
	RecordedPovRotation = FRotator(Sample.Pitch, 0, 0);
	PovCamera->SetRelativeLocationAndRotation(FVector(0, 0, FMath::Lerp(StandEyeCm, CrouchEyeCm, static_cast<float>(Duck))),
		RecordedPovRotation);
	SetTeam(Sample.Team);
	SetActorHiddenInGame(!Sample.bAlive);
	const EProp Prop = ClassifyProp(Sample.Weapon, WeaponName);
	if (Prop != CurrentProp)
	{
		SetProp(Prop);
	}

	// All channels come from the sampled timeline. No animation clocks or previous actor transforms.
	const FVector Velocity = ViewYaw.UnrotateVector(Position(Sample.Velocity));
	const FVector Acceleration = ViewYaw.UnrotateVector(AccelerationCmPerSecondSquared);
	const double Speed = Velocity.Size2D();
	const double Gait = Smooth((Speed - 12.0) / 145.0);
	const double Walk = WalkBlend >= 0.0 ? FMath::Min(WalkBlend, 1.0) : static_cast<double>(Sample.bWalking);
	const double Run = Smooth((Speed - 175.0) / 375.0) * (1.0 - 0.65 * Walk);
	const FVector Direction = FVector(Velocity.X, Velocity.Y, 0).GetSafeNormal();
	const uint64 Buttons = Sample.Buttons.value_or(0);
	const double InputX = static_cast<double>((Buttons & (1ull << 3)) != 0) - ((Buttons & (1ull << 4)) != 0);
	const double InputY = static_cast<double>((Buttons & (1ull << 10)) != 0) - ((Buttons & (1ull << 9)) != 0);
	const double CounterStep = FMath::Max(0.0, -(Direction.X * InputX + Direction.Y * InputY));
	const double Brake = Smooth(FMath::Max(-FVector::DotProduct(Acceleration, Direction) / 2100.0,
		0.65 * CounterStep)) * Smooth(Speed / 45.0);
	const double PushX = FMath::Clamp(Acceleration.X / 2300.0, -1.0, 1.0);
	const double PushY = FMath::Clamp(Acceleration.Y / 1900.0 + 0.24 * InputY * (1.0 - Gait), -1.0, 1.0);
	const double Side = FMath::Clamp(Velocity.Y / 400.0, -1.0, 1.0);
	const double Air = AirBlend >= 0.0 ? FMath::Min(AirBlend, 1.0) : static_cast<double>(Sample.bAirborne);
	const double Upward = Smooth(Velocity.Z / 330.0);
	const double Downward = Smooth(-Velocity.Z / 420.0);
	const double Rising = Air * Upward;
	const double Falling = Air * Downward;
	const double Landing = LandingAgeSeconds >= 0.0 ? Smooth(LandingAgeSeconds / 0.06) *
		(1.0 - Smooth((LandingAgeSeconds - 0.06) / 0.16)) : 0.0;
	const double Shot = ShotAgeSeconds >= 0.0 && ShotAgeSeconds < 0.23 ?
		FMath::Exp(-24.0 * ShotAgeSeconds) * (1.0 - Smooth((ShotAgeSeconds - 0.11) / 0.12)) : 0.0;
	const bool bGun = Prop == EProp::Sidearm || Prop == EProp::Compact || Prop == EProp::Long || Prop == EProp::Heavy;
	// Older scenes provide the event clock alone. A newer sample can also expose an in-progress reload.
	const double Reload = !bGun ? 0.0 : ReloadAgeSeconds >= 0.0 ? Smooth(ReloadAgeSeconds / 0.23) *
		(1.0 - Smooth((ReloadAgeSeconds - 0.85) / 0.42)) : Sample.Reloading.value_or(false) ? 0.55 : 0.0;
	// One cycle contains two steps; the replay accumulates cycles at a human cadence for the
	// recorded speed (GaitCyclesPerCm). Amplitude fades with speed, braking and airtime.
	const double Phase = GaitCycles - FMath::FloorToDouble(GaitCycles);
	const double Cycle = Phase * UE_TWO_PI;
	const double GroundGait = Gait * (1.0 - Air);
	const double StepWeight = GroundGait * (1.0 - 0.45 * Brake);
	const double Plant = StepWeight * FMath::Sin(Cycle);
	const double Twist = StepWeight * FMath::Cos(Cycle);
	const double Rise = -StepWeight * FMath::Cos(2.0 * Cycle);
	const double Breathing = FMath::Sin(ReplaySeconds * 3.2) * (1.0 - Gait) * (1.0 - Air);
	const double LowerYaw = Gait * 30.0 * Direction.Y * (1.0 - 0.5 * Brake);
	// Forward and backward steps counter-rotate about the vertical axis. Lateral steps emphasize
	// weight transfer onto the support leg, with a smaller twist to keep the knees aligned.
	const double GaitTwist = Twist * (0.45 + 0.55 * FMath::Abs(Direction.X));
	// Keep the torso upright: an armed stance leans only slightly from the hips, and most of the
	// aim pitch is carried by the neck rather than by curling the ribcage over the weapon.
	const FQuat PelvisRotation = FRotator(-4.0 * Duck - 3.0 * Run + 1.8 * Rise,
		LowerYaw + 10.0 * GaitTwist, -3.0 * Side - 4.0 * PushY - 5.0 * Plant).Quaternion();
	const FQuat SpineRotation = FRotator(1.0 - 9.0 * Duck - 5.0 * Run + 8.0 * Brake - 4.0 * PushX +
		0.15 * FMath::Clamp(Sample.Pitch, -45.0, 45.0) + 3.5 * Shot - 6.0 * Landing - 2.0 * Rise,
		0.24 * LowerYaw - 13.0 * GaitTwist, -5.5 * Side - 5.5 * PushY + 7.0 * Plant).Quaternion();
	const FQuat HeadRotation = FRotator(FMath::Clamp(Sample.Pitch, -60.0, 60.0) * 0.6 + 1.2 * Shot + 0.65 * Rise, 0,
		-2.5 * PushY + 1.7 * Plant).Quaternion();
	const FVector Hips(-16.0 * Duck + 5.0 * Run + 4.0 * PushX + 5.0 * Brake * Direction.X,
		5.0 * Side + 6.0 * PushY - 4.0 * Plant + 5.0 * Brake * Direction.Y,
		HipHeightCm - 40.0 * Duck - 5.0 * Run - 4.0 * GroundGait - 4.0 * Brake - 9.0 * Landing +
		(3.0 + 1.8 * Run) * (1.0 - 0.45 * Duck) * Rise);
	const FVector Waist = Hips + PelvisRotation.RotateVector(FVector(0, 0, 12));
	const FVector Chest = Waist + SpineRotation.RotateVector(FVector(0, 0, 23 + 0.7 * Breathing));
	const FVector Neck = Chest + SpineRotation.RotateVector(FVector(0, 0, 32));
	MovePart(EPart::Pelvis, Hips, PelvisRotation, Hips);
	MovePart(EPart::Spine, Chest, SpineRotation, Waist);
	MovePart(EPart::Head, Neck + HeadRotation.RotateVector(FVector(0, 0, 14)), HeadRotation, Neck);

	const FVector PelvisRight = PelvisRotation.GetAxisY();
	const FVector LegBend = PelvisRotation.GetAxisX();
	const FVector ChestRight = SpineRotation.GetAxisY();
	const bool bArmed = Prop != EProp::None;
	const bool bSingleHand = Prop == EProp::Blade || Prop == EProp::Utility;
	const bool bTwoHandedLong = Prop == EProp::Long || Prop == EProp::Heavy || Prop == EProp::Compact;
	const double Pitch = FMath::Clamp(static_cast<double>(Sample.Pitch), -85.0, 85.0);
	const double Scoped = ScopeBlend >= 0.0 ? FMath::Min(ScopeBlend, 1.0) : static_cast<double>(Sample.bScoped);
	const double Carry = (1.0 - 0.72 * Scoped) * (1.0 - 0.55 * Reload);
	const FQuat PropRotation = FRotator(Pitch + 5.5 * Shot - 28.0 * Reload - 13.0 * bSingleHand +
		Carry * (2.8 * Rise - 6.0 * Run * GroundGait + 3.0 * Brake),
		-12.0 * Reload + 4.0 * bSingleHand - Carry * (4.5 * GaitTwist + 2.5 * PushY),
		-28.0 * Reload + Carry * (5.5 * Plant - 3.5 * Side)).Quaternion();
	const FVector LeftShoulder = Chest + SpineRotation.RotateVector(FVector(0, -18, 23));
	const FVector RightShoulder = Chest + SpineRotation.RotateVector(FVector(0, 18, 23));
	// Wrists go where the original weapon's idle grip puts them (the support hand on the
	// handguard of a rifle), falling back to a generic hold for the procedural prop.
	FVector RightGrip = WorldRightWrist;
	FVector LeftHold(bTwoHandedLong ? 17.0 : 1.0, -5, bTwoHandedLong ? 7.0 : -2.0);
	if (WorldWeapon)
	{
		const FTransform Seat = WorldWeapon->GetRelativeTransform();
		if (const TOptional<FTransform> Original = WorldWeapon->GetHandGrip())
		{
			RightGrip = Seat.TransformPosition(Original->GetLocation());
		}
		if (const TOptional<FTransform> Original = WorldWeapon->GetHandGrip(true))
		{
			LeftHold = Seat.TransformPosition(Original->GetLocation());
		}
	}
	const FVector LeftGrip = FMath::Lerp(LeftHold, FVector(7, -10, -11), Reload);
	FVector PropCenter = RightShoulder + PropRotation.RotateVector(
		FVector((bTwoHandedLong ? 28.0 : 35.0) - 4.2 * Shot - 8.0 * Reload - 3.0 * Scoped - Carry * 3.0 * Twist,
		-9.0 - 2.0 * Scoped - 4.0 * Reload - Carry * 2.2 * Plant,
		-9.0 + 5.0 * Scoped - 8.0 * Reload + Carry * (1.6 * Rise - 3.5 * Run * GroundGait)));
	if (bArmed && !bSingleHand)
	{
		// Limit the shared prop target before solving either arm, so extension does not pull
		// the support hand away from its grip when the chest twists or aims steeply.
		const FVector LeftReachCenter = LeftShoulder - PropRotation.RotateVector(LeftGrip);
		const FVector RightReachCenter = RightShoulder - PropRotation.RotateVector(RightGrip);
		const FVector SharedReachCenter = (LeftReachCenter + RightReachCenter) * 0.5;
		const FVector AimOffset = PropCenter - SharedReachCenter;
		constexpr double ArmReach = 29.8 + 26.9 - 0.1;
		const FVector ReachAxis = LeftReachCenter - SharedReachCenter;
		const double A = AimOffset.SizeSquared();
		const double B = FMath::Abs(FVector::DotProduct(AimOffset, ReachAxis));
		const double C = ReachAxis.SizeSquared() - FMath::Square(ArmReach);
		if (A + 2.0 * B + C > 0.0 && A > UE_SMALL_NUMBER)
		{
			const double ReachScale = (-B + FMath::Sqrt(FMath::Max(0.0, B * B - A * C))) / A;
			PropCenter = SharedReachCenter + AimOffset * ReachScale;
		}
	}
	else if (bArmed)
	{
		// One-handed: keep the gripping wrist within the right arm's reach.
		const FVector Wrist = PropCenter + PropRotation.RotateVector(RightGrip);
		PropCenter += RightShoulder + (Wrist - RightShoulder).GetClampedToMaxSize(29.8 + 26.9 - 1.0) - Wrist;
	}
	PropFrame->SetRelativeLocationAndRotation(PropCenter, PropRotation);

	if (bTwoHandedLong)
	{
		const double Lower = Smooth((ReloadAgeSeconds - 0.18) / 0.18) * (1.0 - Smooth((ReloadAgeSeconds - 0.62) / 0.20));
		Magazine->SetRelativeLocationAndRotation(FVector(9, -5.5 * Lower, -13.0 * Lower), FRotator(-12.0 - 33.0 * Lower, 0, 0));
	}
	if (bPoseViewModel)
	{
		ViewWalkBlend = Walk;
		ViewAirBlend = AirBlend;
		ViewScopeBlend = ScopeBlend;
		ViewLanding = Landing;
		ViewRigFrame->SetRelativeTransform(ViewRigMotion(Velocity, FVector2D::ZeroVector,
			Walk, Duck, Air, Scoped, Landing));
		PoseViewModel(Prop, Shot, Reload, ReloadAgeSeconds, Scoped, 0.0);
	}

	// Fraction of a cycle each foot is on the ground: ~0.6 walking, ~0.33 jogging (CS2 walk
	// speed), ~0.22 running, where both feet leave the ground between steps.
	const double SupportRatio = FMath::GetMappedRangeValueClamped(FVector2D(150.0, 330.0), FVector2D(0.60, 0.33), Speed)
		- 0.11 * Smooth((Speed - 330.0) / 300.0);
	const double SwingRatio = 1.0 - SupportRatio;
	// A planted foot slides back under the body at ground speed for the support time; that sets
	// the stride, limited to what the leg can reach without the hips dropping.
	const double CycleSeconds = 2.0 / GaitCadence(Speed, Duck);
	const double PlantedStride = 0.5 * Speed * SupportRatio * CycleSeconds;
	const double StrideReach = (36.0 + 10.0 * Run) * (1.0 - 0.3 * Duck);
	const double Stride = StepWeight * FMath::Min(PlantedStride, StrideReach);

	for (int32 SideIndex = 0; SideIndex < 2; ++SideIndex)
	{
		const bool bLeft = SideIndex == 0;
		const double Sign = bLeft ? -1.0 : 1.0;
		const double OffsetPhase = Phase + 0.5 * SideIndex;
		const double FootPhase = OffsetPhase - FMath::FloorToDouble(OffsetPhase);
		const double SwingTangent = -2.0 * SwingRatio / SupportRatio;
		const double Swing = FMath::Max(0.0, (FootPhase - SupportRatio) / SwingRatio);
		const double Step = FootPhase < SupportRatio ? 1.0 - 2.0 * FootPhase / SupportRatio :
			FMath::CubicInterp(-1.0, SwingTangent, 1.0, SwingTangent, Swing);
		const double Lift = FMath::Square(FMath::Sin(UE_DOUBLE_PI * Swing));
		const FVector Hip = Hips + PelvisRotation.RotateVector(FVector(0, 11 * Sign, 0));
		// Feet under the hips (agent ankles sit 11 cm up, 11 cm out), a little wider and further
		// forward when crouched, with a higher swing when running.
		FVector Ankle(2.0 + 8.0 * Duck, Sign * (11.5 + 4.0 * Duck + 3.0 * FMath::Abs(Side)),
			AnkleHeightCm + Lift * StepWeight * (11.0 + 14.0 * Run) * (1.0 - 0.45 * Duck));
		Ankle += Direction * (Step * Stride);
		const FVector JumpAnkle(Hips.X + 4.0 - Sign * (10.0 + 10.0 * Upward) + 7.0 * Upward,
			Sign * 15.0, 15.0 + (25.0 - 8.0 * Sign) * Upward + 18.0 * (1.0 - Upward) - 13.0 * Downward);
		Ankle = FMath::Lerp(Ankle, JumpAnkle, Air);
		constexpr double ThighLength = 45.4; // CS2 agent: leg_upper -> leg_lower
		constexpr double ShinLength = 42.8;  // leg_lower -> ankle
		// Limit horizontal reach before solving, so a planted boot keeps its recorded floor height.
		const double HeightDifference = Hip.Z - Ankle.Z;
		const double Reach = ThighLength + ShinLength - 0.12;
		const double HorizontalReach = FMath::Sqrt(FMath::Max(0.0, Reach * Reach - HeightDifference * HeightDifference));
		Ankle = Hip + (Ankle - Hip).GetClampedToMaxSize2D(HorizontalReach);
		const FVector Knee = SolveJoint(Hip, Ankle, LegBend + Sign * 0.19 * PelvisRight, ThighLength, ShinLength);
		const FQuat FootRotation = FRotator(Lift * StepWeight * -12.0 - 17.0 * Rising,
			LowerYaw + 9.0 * Sign, 0).Quaternion();
		MovePart(bLeft ? EPart::ThighLeft : EPart::ThighRight, (Hip + Knee) * 0.5,
			FRotationMatrix::MakeFromZY(Hip - Knee, PelvisRight).ToQuat(), Hip);
		MovePart(bLeft ? EPart::ShinLeft : EPart::ShinRight, (Knee + Ankle) * 0.5,
			FRotationMatrix::MakeFromZY(Knee - Ankle, PelvisRight).ToQuat(), Knee);
		MovePart(bLeft ? EPart::FootLeft : EPart::FootRight, Ankle + FootRotation.RotateVector(FVector(6, 0, -2)), FootRotation, Ankle);

		const FVector Shoulder = bLeft ? LeftShoulder : RightShoulder;
		const double ArmSwing = Sign * Twist * Direction.X * (17.0 + 9.0 * Run);
		const FVector WristAtRest = Shoulder + SpineRotation.RotateVector(FVector(8.0 + ArmSwing + 12.0 * (Rising + Falling),
			3.0 * Sign + 12.0 * Air * Sign, -49.0 + 15.0 * Air));
		const FVector& GripOffset = bLeft ? LeftGrip : RightGrip;
		const bool bHolding = bArmed && (!bLeft || !bSingleHand);
		FVector Wrist = bHolding ? PropCenter + PropRotation.RotateVector(GripOffset) : WristAtRest;
		const FVector Elbow = SolveJoint(Shoulder, Wrist,
			SpineRotation.RotateVector(FVector(-0.1 + Carry * Sign * Twist * 0.24,
				Sign * (0.62 + Carry * 0.12 * Rise), -1.0)), 29.8, 26.9); // agent upper arm / forearm
		const FQuat HandRotation = bHolding ? PropRotation : FRotationMatrix::MakeFromXY(Wrist - Elbow, ChestRight).ToQuat();
		MovePart(bLeft ? EPart::UpperArmLeft : EPart::UpperArmRight, (Shoulder + Elbow) * 0.5,
			FRotationMatrix::MakeFromZY(Shoulder - Elbow, ChestRight).ToQuat(), Shoulder);
		MovePart(bLeft ? EPart::ForearmLeft : EPart::ForearmRight, (Elbow + Wrist) * 0.5,
			FRotationMatrix::MakeFromZY(Elbow - Wrist, ChestRight).ToQuat(), Elbow);
		MovePart(bLeft ? EPart::HandLeft : EPart::HandRight, Wrist + HandRotation.RotateVector(FVector(4, 0, 0)), HandRotation, Wrist);
	}
}
