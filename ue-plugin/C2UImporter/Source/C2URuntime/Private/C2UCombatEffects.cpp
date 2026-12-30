#include "C2UCombatEffects.h"

#include "Algo/BinarySearch.h"
#include "Audio.h"
#include "C2UOfflineAudioMixer.h"
#include "C2UWeaponModel.h"
#include "C2USceneData.h"
#include "C2UReplaySmoke.h"
#include "GameFramework/PlayerController.h"
#include "Camera/CameraActor.h"
#include "Engine/SceneCapture2D.h"
#include "ImageUtils.h"
#include "NiagaraComponent.h"
#include "NiagaraSystem.h"
#include "HAL/FileManager.h"
#include "Dom/JsonObject.h"
#include "Misc/App.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Components/AudioComponent.h"
#include "Components/PointLightComponent.h"
#include "Components/SceneComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/Texture2D.h"
#include "Engine/World.h"
#include "Kismet/GameplayStatics.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"
#include "Math/RandomStream.h"
#include "Math/RotationMatrix.h"
#include "Sound/SoundAttenuation.h"
#include "Sound/SoundWaveProcedural.h"
#include "UObject/ConstructorHelpers.h"

namespace
{
	constexpr double MuzzleLifetime = 0.048;
	// The flash lights the surroundings a little longer than the flame sprite is visible.
	constexpr double MuzzleLightLifetime = 0.09;
	constexpr double AreaFireLifetime = 8.0;
	constexpr int32 MaxAreaFires = 3, MaxFirePatches = 8, MaxActiveTracers = 32;
	constexpr int32 MaxSourceSequences = 8, MaxSourceFrames = 12, SourceFrameResolution = 128;
	constexpr int64 MaxSourceFileBytes = 2 * 1024 * 1024;
	// Hard limits per replay actor, including cached (hidden) components.
	constexpr int32 MaxWorldGlow = 96, MaxWorldSurface = 384, MaxDroplets = 64;
	constexpr int32 MaxPovGlow = 16, MaxPovVapor = 8, MaxFlashLights = 8;
	constexpr int32 MaxActiveShots = 16, MaxActiveImpacts = 10, MaxActiveHits = 10;
	constexpr double TracerMaxTravelTime = 0.075;
	constexpr double TracerAfterglow = 0.044;
	constexpr double ImpactLifetime = 1.5;
	constexpr double WallMarkLifetime = 18.0;
	constexpr int32 MaxWallMarks = 96;
	constexpr int32 ImpactPuffsPerHit = 3;
	constexpr int32 MaxBloodStains = 48;
	constexpr double SprayLifetime = 0.90; // low_mist_away: 1 s max lifetime minus 0.10 s minimum starting age.
	constexpr double SourceUnit = 2.54;
	constexpr double PoolDelay = 0.24;
	constexpr double PoolLifetime = 24.0;
	constexpr double BasicShapeSizeCm = 100.0;
	constexpr int32 ShotSampleRate = 24000;

	const FName ColorParameter(TEXT("Color"));
	const FName RoughnessParameter(TEXT("Roughness"));
	const FName BaseColorFactor(TEXT("baseColorFactor"));
	const FName BaseColorTexture(TEXT("baseColorTexture"));
	const FName ImpactDustTag(TEXT("C2U.ImpactDust"));
	const FName WallMarkTag(TEXT("C2U.WallMark"));

	// The glTF translucent materials read the alpha channel as opacity, including in cooked builds.
	// Small, shared textures give the flames, particles and surface marks pixel-level feathering.
	template <typename EvaluatePixel>
	UTexture2D* MakeSpriteTexture(EvaluatePixel Evaluate)
	{
		constexpr int32 Resolution = 64;
		TArray<FColor> Pixels;
		Pixels.Reserve(Resolution * Resolution);
		for (int32 Y = 0; Y < Resolution; ++Y)
		{
			for (int32 X = 0; X < Resolution; ++X)
			{
				const FVector2D UV((2.0 * X + 1.0) / Resolution - 1.0, (2.0 * Y + 1.0) / Resolution - 1.0);
				Pixels.Add(Evaluate(UV).ToFColorSRGB());
			}
		}
		const TConstArrayView64<uint8> Bytes(reinterpret_cast<const uint8*>(Pixels.GetData()), Pixels.Num() * sizeof(FColor));
		return UTexture2D::CreateTransient(Resolution, Resolution, PF_B8G8R8A8, NAME_None, Bytes);
	}

	// Use opposite limits for a soft edge around a core or individual blot.
	double RadialFalloff(double Radius, double Inner, double Outer)
	{
		return 1.0 - FMath::SmoothStep(Inner, Outer, Radius);
	}

	FVector UnitDirection(const FVector& Direction, const FVector& Fallback)
	{
		return Direction.ContainsNaN() ? Fallback : Direction.GetSafeNormal(UE_SMALL_NUMBER, Fallback);
	}

	template <typename EventType, typename DrawType>
	void DrawRecent(const TArray<EventType>& Events, double FirstTime, double LastTime, int32 Limit, DrawType Draw)
	{
		const int32 End = Algo::UpperBoundBy(Events, LastTime, [](const EventType& Event) { return Event.Time; });
		for (int32 Index = End - 1; Index >= FMath::Max(0, End - Limit) && Events[Index].Time >= FirstTime; --Index)
		{
			Draw(Events[Index]);
		}
	}

	template <typename EventType>
	void SortByTime(TArray<EventType>& Events)
	{
		Events.StableSort([](const EventType& A, const EventType& B) { return A.Time < B.Time; });
	}

	TArray<int16> SynthesizeShot(bool bSilenced, int32 Seed)
	{
		const double Duration = bSilenced ? 0.14 : 0.25;
		FRandomStream Random(Seed);
		const double ToneFrequency = Random.FRandRange(80.0, 115.0);
		double LowNoise = 0.0;
		double PreviousNoise = 0.0;
		TArray<int16> PCM;
		PCM.SetNumUninitialized(FMath::RoundToInt(Duration * ShotSampleRate));
		for (int32 Index = 0; Index < PCM.Num(); ++Index)
		{
			const double Time = static_cast<double>(Index) / ShotSampleRate;
			const double Noise = Random.FRandRange(-1.0, 1.0);
			LowNoise += 0.10 * (Noise - LowNoise);
			const double HighNoise = (Noise - PreviousNoise) * 0.5;
			PreviousNoise = Noise;

			// A sharp noise transient, a short synthetic body and a filtered noise tail.
			const double Crack = (bSilenced ? 0.48 * HighNoise : 0.93 * Noise) * FMath::Exp(-Time * 175.0);
			const double Tone = FMath::Sin(2.0 * UE_DOUBLE_PI * ToneFrequency * Time / (1.0 + 9.0 * Time));
			const double Body = (bSilenced ? 0.22 : 0.56) * Tone * FMath::Exp(-Time * 47.0);
			const double Tail = (bSilenced ? 0.25 : 0.85) * LowNoise * FMath::Exp(-Time * 23.0);
			const double Edge = FMath::Clamp(Time / 0.0005, 0.0, 1.0) *
				FMath::Clamp((Duration - Time) / 0.018, 0.0, 1.0);
			const double Sample = FMath::Clamp((Crack + Body + Tail) * Edge, -1.0, 1.0);
			PCM[Index] = static_cast<int16>(FMath::RoundToInt(Sample * 32767.0));
		}
		return PCM;
	}
}

AC2UCombatEffects::AC2UCombatEffects()
{
	PrimaryActorTick.bCanEverTick = false;
	RootComponent = CreateDefaultSubobject<USceneComponent>(TEXT("Root"));

	static ConstructorHelpers::FObjectFinder<UStaticMesh> Sphere(TEXT("/Engine/BasicShapes/Sphere.Sphere"));
	static ConstructorHelpers::FObjectFinder<UMaterialInterface> Lit(TEXT("/Engine/BasicShapes/BasicShapeMaterial.BasicShapeMaterial"));
	static ConstructorHelpers::FObjectFinder<UStaticMesh> Plane(TEXT("/Engine/BasicShapes/Plane.Plane"));
	static ConstructorHelpers::FObjectFinder<UMaterialInterface> Glow(TEXT("/glTFRuntime/M_Unlit_glTFRuntimeTwoSidedTranslucent_Inst"));
	static ConstructorHelpers::FObjectFinder<UMaterialInterface> Surface(TEXT("/glTFRuntime/M_glTFRuntimeTwoSidedTranslucent_Inst"));
	SphereMesh = Sphere.Object;
	LitMaterial = Lit.Object;
	PlaneMesh = Plane.Object;
	GlowingSpriteMaterial = Glow.Object;
	LitSpriteMaterial = Surface.Object;
}

void AC2UCombatEffects::AddMuzzleFlash(double TimeSeconds, const FVector& Muzzle, const FVector& Direction, int32 Seed, bool bSilenced, const AActor* Shooter)
{
	if (FMath::IsFinite(TimeSeconds) && !Muzzle.ContainsNaN())
	{
		MuzzleEvents.Add({{TimeSeconds, Muzzle, UnitDirection(Direction, FVector::ForwardVector), Seed, bSilenced}, Shooter});
		bTimelineNeedsSort = true;
	}
}

void AC2UCombatEffects::AddTracer(double FireTimeSeconds, double ImpactTimeSeconds, const FVector& Muzzle, const FVector& Impact, int32 Seed)
{
	if (FMath::IsFinite(FireTimeSeconds) && FMath::IsFinite(ImpactTimeSeconds) &&
		!Muzzle.ContainsNaN() && !Impact.ContainsNaN() && !Muzzle.Equals(Impact))
	{
		TracerEvents.Add({FMath::Max(FireTimeSeconds, ImpactTimeSeconds), FireTimeSeconds, Muzzle, Impact, Seed});
		bTimelineNeedsSort = true;
	}
}

void AC2UCombatEffects::AddImpact(double TimeSeconds, const FVector& Impact, const FVector& Normal, int32 Seed)
{
	if (FMath::IsFinite(TimeSeconds) && !Impact.ContainsNaN())
	{
		ImpactEvents.Add({TimeSeconds, Impact, UnitDirection(Normal, FVector::UpVector), Seed});
		bTimelineNeedsSort = true;
	}
}

void AC2UCombatEffects::AddBloodHit(double TimeSeconds, const FVector& Hit, const FVector& Direction, int32 Seed)
{
	if (FMath::IsFinite(TimeSeconds) && !Hit.ContainsNaN())
	{
		BloodEvents.Add({{TimeSeconds, Hit, UnitDirection(Direction, FVector::UpVector), Seed}, {}, FVector::UpVector});
		bTimelineNeedsSort = true;
	}
}

void AC2UCombatEffects::AddBloodHit(double TimeSeconds, const FVector& Hit, const FVector& Direction,
	const FVector& Ground, const FVector& GroundNormal, int32 Seed)
{
	if (!FMath::IsFinite(TimeSeconds) || Hit.ContainsNaN())
	{
		return;
	}
	FBloodEvent& Event = BloodEvents.Add_GetRef({{TimeSeconds, Hit, UnitDirection(Direction, FVector::UpVector), Seed}, {},
		UnitDirection(GroundNormal, FVector::UpVector)});
	if (!Ground.ContainsNaN())
	{
		Event.Ground = Ground;
	}
	bTimelineNeedsSort = true;
}

void AC2UCombatEffects::EvaluateAt(double TimeSeconds, const AActor* ViewOwner,
	const TOptional<FTransform>& ViewMuzzle, bool bWet, const TOptional<FTransform>& SilencedMuzzle)
{
	const auto SameSocket = [](const TOptional<FTransform>& A, const TOptional<FTransform>& B)
	{
		return A.IsSet() == B.IsSet() && (!A.IsSet() || A->Equals(*B));
	};
	TOptional<FVector> Camera;
	if (!AreaFires.IsEmpty() || !BloodEvents.IsEmpty() || !ImpactEvents.IsEmpty())
	{
		if (ViewOwner && (ViewOwner->IsA<ACameraActor>() || ViewOwner->IsA<ASceneCapture2D>()))
		{
			Camera = ViewOwner->GetActorLocation();
		}
		else if (const APlayerController* PC = GetWorld() ? GetWorld()->GetFirstPlayerController() : nullptr)
		{
			FVector Location;
			FRotator Rotation;
			PC->GetPlayerViewPoint(Location, Rotation);
			Camera = Location;
		}
	}
	const bool bSameCamera = Camera.IsSet() == LastVisualCamera.IsSet() && (!Camera || Camera->Equals(*LastVisualCamera, 0.25));
	const bool bSameMuzzle = SameSocket(LastViewMuzzle, ViewMuzzle) && SameSocket(LastSilencedMuzzle, SilencedMuzzle);
	if (!FMath::IsFinite(TimeSeconds) || (!bTimelineNeedsSort && LastEvaluation.IsSet() && LastEvaluation.GetValue() == TimeSeconds
		&& LastViewOwner.Get() == ViewOwner && bSameMuzzle && bLastWet == bWet
		&& (!(bAreaFireInView || bBloodSprayInView || bImpactDustInView) || bSameCamera)))
	{
		return;
	}
	if (bTimelineNeedsSort)
	{
		SortByTime(MuzzleEvents);
		SortByTime(TracerEvents);
		SortByTime(ImpactEvents);
		SortByTime(BloodEvents);
		bTimelineNeedsSort = false;
	}
	LastEvaluation = TimeSeconds;
	LastViewOwner = ViewOwner;
	LastViewMuzzle = ViewMuzzle;
	LastSilencedMuzzle = SilencedMuzzle;
	bLastWet = bWet;
	const int32 PreviousLitShapes = UsedLitShapes;
	const int32 PreviousGlowSprites = UsedGlowSprites;
	const int32 PreviousSurfaceSprites = UsedSurfaceSprites;
	const int32 PreviousImpactDustSprites = UsedImpactDustSprites;
	const int32 PreviousWallMarkSprites = UsedWallMarkSprites;
	const int32 PreviousPovGlowSprites = UsedPovGlowSprites;
	const int32 PreviousPovVaporSprites = UsedPovVaporSprites;
	const int32 PreviousFlashLights = UsedFlashLights;
	UsedLitShapes = 0;
	UsedGlowSprites = 0;
	UsedSurfaceSprites = 0;
	UsedImpactDustSprites = 0;
	UsedWallMarkSprites = 0;
	UsedPovGlowSprites = 0;
	UsedPovVaporSprites = 0;
	UsedFlashLights = 0;

	DrawRecent(MuzzleEvents, TimeSeconds - FMath::Max(bWet ? MuzzleVisualLifetime : MuzzleLifetime, MuzzleLightLifetime), TimeSeconds, MaxActiveShots,
		[this, TimeSeconds, ViewOwner, &ViewMuzzle, &SilencedMuzzle, bWet](const FMuzzleEvent& Event)
		{
			const bool bLocalShot = ViewOwner && Event.Shooter.Get() == ViewOwner;
			const TOptional<FTransform>& Barrel = Event.bSilenced && SilencedMuzzle ? SilencedMuzzle : ViewMuzzle;
			if (!bLocalShot || Barrel)
			{
				DrawMuzzleFlash(Event, TimeSeconds - Event.Time, bLocalShot ? &Barrel.GetValue() : nullptr, bWet);
			}
		});
	bBloodSprayInView = false;
	DrawRecent(BloodEvents, TimeSeconds - SprayLifetime, TimeSeconds, MaxActiveHits,
		[this, TimeSeconds, &Camera](const FBloodEvent& Event)
		{
			const double Age = TimeSeconds - Event.Time;
			bBloodSprayInView = true;
			DrawBloodSpray(Event, Age, Camera);
		});
	LastVisualCamera = Camera;
	DrawAreaFires(TimeSeconds, Camera);
	DrawRecent(TracerEvents, TimeSeconds - TracerAfterglow, TimeSeconds + TracerMaxTravelTime, MaxActiveTracers,
		[this, TimeSeconds](const FTracerEvent& Event) { DrawTracer(Event, TimeSeconds); });
	bImpactDustInView = false;
	DrawRecent(ImpactEvents, TimeSeconds - ImpactLifetime, TimeSeconds, MaxActiveImpacts,
		[this, TimeSeconds](const FEffectEvent& Event)
		{
			bImpactDustInView = true;
			DrawImpact(Event, TimeSeconds - Event.Time);
		});
	DrawRecent(ImpactEvents, TimeSeconds - WallMarkLifetime, TimeSeconds, MaxWallMarks,
		[this, TimeSeconds](const FEffectEvent& Event) { DrawWallMark(Event, TimeSeconds - Event.Time); });
	DrawRecent(BloodEvents, TimeSeconds - PoolLifetime, TimeSeconds - PoolDelay, MaxBloodStains,
		[this, TimeSeconds](const FBloodEvent& Event) { DrawBloodPool(Event, TimeSeconds - Event.Time); });

	HideUnusedComponents(PreviousLitShapes, PreviousGlowSprites, PreviousSurfaceSprites,
		PreviousImpactDustSprites, PreviousWallMarkSprites, PreviousPovGlowSprites, PreviousPovVaporSprites, PreviousFlashLights);
}

bool AC2UCombatEffects::BeginOfflineAudioMix(const FString& WavPath, double StartTimeSeconds, double EndTimeSeconds, FString& OutError, TOptional<FC2UClipSpeedRamp> SpeedRamp, double OutputDuration)
{
	if (OfflineAudioMixer)
	{
		OutError = TEXT("An offline audio mix is already active");
		return false;
	}
	TSharedRef<FC2UOfflineAudioMixer> Mixer = MakeShared<FC2UOfflineAudioMixer>();
	if (!Mixer->Open(WavPath, StartTimeSeconds, EndTimeSeconds, OutError, SpeedRamp, OutputDuration))
	{
		return false;
	}
	OfflineAudioMixer = Mixer;
	return true;
}

void AC2UCombatEffects::AdvanceOfflineAudioMix(double ReplayTimeSeconds, const FTransform& Listener)
{
	if (OfflineAudioMixer)
	{
		OfflineAudioMixer->Advance(ReplayTimeSeconds, Listener);
	}
}

bool AC2UCombatEffects::FinishOfflineAudioMix(FString& OutError)
{
	if (!OfflineAudioMixer)
	{
		OutError = TEXT("No offline audio mix is active");
		return false;
	}
	const bool bFinished = OfflineAudioMixer->Finish(OutError);
	OfflineAudioMixer.Reset();
	return bFinished;
}

void AC2UCombatEffects::AbortOfflineAudioMix()
{
	OfflineAudioMixer.Reset();
}

bool AC2UCombatEffects::IsOfflineAudioMixActive() const
{
	return OfflineAudioMixer.IsValid();
}

TSharedPtr<const FC2UCombatAudioSample> AC2UCombatEffects::LoadShotSample(const FString& Directory, const FString& RelativePath)
{
	if (!FPaths::IsRelative(RelativePath))
	{
		return nullptr;
	}
	const FString Path = FPaths::ConvertRelativePathToFull(Directory, RelativePath);
	if (const auto* Cached = ShotSamples.Find(Path))
	{
		return *Cached;
	}
	TSharedPtr<const FC2UCombatAudioSample>& Cached = ShotSamples.Add(Path);
	TArray<uint8> File;
	FWaveModInfo Wave;
	if (FPaths::IsUnderDirectory(Path, Directory)
		&& FFileHelper::LoadFileToArray(File, *Path)
		&& Wave.ReadWaveInfo(File.GetData(), File.Num())
		&& *Wave.pFormatTag == FWaveModInfo::WAVE_INFO_FORMAT_PCM && *Wave.pBitsPerSample == 16
		&& (*Wave.pChannels == 1 || *Wave.pChannels == 2) && *Wave.pSamplesPerSec >= 8000 && *Wave.pSamplesPerSec <= 192000
		&& Wave.SampleDataSize > 0 && Wave.SampleDataSize % (*Wave.pChannels * sizeof(int16)) == 0)
	{
		const auto Sample = MakeShared<FC2UCombatAudioSample>();
		Sample->PCM.Append(Wave.SampleDataStart, Wave.SampleDataSize);
		Sample->Rate = *Wave.pSamplesPerSec;
		Sample->Channels = *Wave.pChannels;
		Cached = Sample;
	}
	return Cached;
}

bool AC2UCombatEffects::PlayOriginalShot(FVector Muzzle, bool bSilenced, int32 Seed, const FString& WeaponName, bool bFirstPerson,
	TOptional<double> EventTimeSeconds)
{
	if (!bReadShotAudioManifest)
	{
		bReadShotAudioManifest = true;
		if (!FParse::Value(FCommandLine::Get(), TEXT("C2UShotAudioCache="), ShotAudioDirectory) || ShotAudioDirectory.IsEmpty())
		{
			ShotAudioDirectory = FPaths::Combine(UC2UWeaponModel::DefaultCacheDirectory(), TEXT("shot-audio"));
		}
		ShotAudioDirectory = FPaths::ConvertRelativePathToFull(ShotAudioDirectory);
		FString Text;
		if (FFileHelper::LoadFileToString(Text, *FPaths::Combine(ShotAudioDirectory, TEXT("manifest.json"))))
		{
			FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), ShotAudioManifest);
		}
	}

	const TSharedPtr<FJsonObject>* Weapons = nullptr;
	const TSharedPtr<FJsonObject>* Weapon = nullptr;
	const TArray<TSharedPtr<FJsonValue>>* AudioLayers = nullptr;
	int32 Version = 0;
	if (!ShotAudioManifest || !ShotAudioManifest->TryGetNumberField(TEXT("version"), Version) || Version != 1
		|| !ShotAudioManifest->TryGetObjectField(TEXT("weapons"), Weapons)
		|| !(*Weapons)->TryGetObjectField(C2UWeaponCacheKey(WeaponName), Weapon)
		|| !(*Weapon)->TryGetArrayField(bSilenced ? TEXT("silenced") : TEXT("normal"), AudioLayers))
	{
		return false;
	}

	return PlayAudioLayers(*AudioLayers, ShotAudioDirectory, Muzzle, bSilenced, Seed, bFirstPerson, 1.f, false, EventTimeSeconds);
}

bool AC2UCombatEffects::PlayReplayAudio(const FString& Event, FVector Position, int32 Seed, bool bFirstPerson, float Gain,
	TOptional<double> EventTimeSeconds)
{
	const UWorld* World = GetWorld();
	const bool bMixOffline = OfflineAudioMixer && EventTimeSeconds.IsSet();
	if ((!bMixOffline && (!World || !World->AllowAudioPlayback())) || Position.ContainsNaN())
	{
		return false;
	}
	if (!bReadReplayAudioManifest)
	{
		bReadReplayAudioManifest = true;
		if (!FParse::Value(FCommandLine::Get(), TEXT("C2UReplayAudioCache="), ReplayAudioDirectory) || ReplayAudioDirectory.IsEmpty())
		{
			ReplayAudioDirectory = FPaths::Combine(UC2UWeaponModel::DefaultCacheDirectory(), TEXT("replay-audio"));
		}
		ReplayAudioDirectory = FPaths::ConvertRelativePathToFull(ReplayAudioDirectory);
		FString Text;
		if (FFileHelper::LoadFileToString(Text, *FPaths::Combine(ReplayAudioDirectory, TEXT("manifest.json"))))
		{
			FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), ReplayAudioManifest);
		}
		if (!ReplayAudioManifest)
		{
			UE_LOG(LogTemp, Warning, TEXT("C2U: missing replay actions audio manifest at %s"), *ReplayAudioDirectory);
		}
	}
	const TSharedPtr<FJsonObject>* Events = nullptr;
	const TArray<TSharedPtr<FJsonValue>>* CueLayers = nullptr;
	int32 Version = 0;
	return ReplayAudioManifest && ReplayAudioManifest->TryGetNumberField(TEXT("version"), Version) && Version == 1
		&& ReplayAudioManifest->TryGetObjectField(TEXT("events"), Events) && (*Events)->TryGetArrayField(Event, CueLayers)
		&& PlayAudioLayers(*CueLayers, ReplayAudioDirectory, Position, false, Seed, bFirstPerson, Gain, true, EventTimeSeconds);
}

bool AC2UCombatEffects::PlayAudioLayers(const TArray<TSharedPtr<FJsonValue>>& AudioLayers, const FString& Directory,
	FVector Position, bool bSilenced, int32 Seed, bool bFirstPerson, float Gain, bool bReplayCue, TOptional<double> EventTimeSeconds)
{
	const bool bMixOffline = OfflineAudioMixer && EventTimeSeconds.IsSet();
	if (!bMixOffline)
	{
		ActiveShotAudio.RemoveAllSwap([](const TWeakObjectPtr<UAudioComponent>& Voice) { return !Voice.IsValid() || !Voice->IsPlaying(); });
		ActiveReplayPovAudio.RemoveAllSwap([](const TWeakObjectPtr<UAudioComponent>& Voice) { return !Voice.IsValid() || !Voice->IsPlaying(); });
	}
	FRandomStream Random(Seed);
	bool bSpawnedVoice = false;
	for (int32 LayerIndex = 0; LayerIndex < AudioLayers.Num(); ++LayerIndex)
	{
		const bool bPrimary = LayerIndex == 0;
		if (bFirstPerson && !bPrimary && !bReplayCue)
		{
			break;
		}
		const TSharedPtr<FJsonObject> Layer = AudioLayers[LayerIndex]->AsObject();
		const TArray<TSharedPtr<FJsonValue>>* Tracks = nullptr;
		FString Event;
		if (!Layer || !Layer->TryGetStringField(TEXT("event"), Event) || !Layer->TryGetArrayField(TEXT("tracks"), Tracks))
		{
			if (bPrimary) { return false; }
			continue;
		}

		double Volume = 1.0;
		double Pitch = 1.0;
		Layer->TryGetNumberField(TEXT("volume"), Volume);
		Layer->TryGetNumberField(TEXT("pitch"), Pitch);
		const TArray<TSharedPtr<FJsonValue>>* PitchRandom = nullptr;
		if (Layer->TryGetArrayField(TEXT("pitch_random"), PitchRandom) && PitchRandom->Num() == 2)
		{
			Pitch += Random.FRandRange((*PitchRandom)[0]->AsNumber(), (*PitchRandom)[1]->AsNumber());
		}
		const float PlaybackPitch = FMath::Clamp(static_cast<float>(Pitch), 0.4f, 2.0f);

		USoundAttenuation* Attenuation = nullptr;
		if (!bFirstPerson)
		{
			TObjectPtr<USoundAttenuation>& Cached = OriginalShotAttenuations.FindOrAdd(Directory / Event);
			if (!Cached)
			{
				Cached = NewObject<USoundAttenuation>(this);
				auto& Settings = Cached->Attenuation;
				Settings.bAttenuate = true;
				Settings.bSpatialize = true;
				Settings.AttenuationShapeExtents = FVector(0.0);
				Settings.FalloffDistance = bReplayCue ? 1000.0f : bSilenced ? 3800.0f : 6500.0f;
				const TArray<TSharedPtr<FJsonValue>>* Curve = nullptr;
				if (Layer->TryGetArrayField(TEXT("distance_curve"), Curve) && Curve->Num() > 1)
				{
					TArray<FVector2D> Points;
					for (const TSharedPtr<FJsonValue>& Key : *Curve)
					{
						const TArray<TSharedPtr<FJsonValue>>* Pair = nullptr;
						if (Key->TryGetArray(Pair) && Pair->Num() == 2)
						{
							Points.Emplace((*Pair)[0]->AsNumber(), (*Pair)[1]->AsNumber());
						}
					}
					if (Points.Num() > 1 && Points.Last().X > 0.0)
					{
						Settings.DistanceAlgorithm = EAttenuationDistanceModel::Custom;
						Settings.FalloffDistance = Points.Last().X;
						for (const FVector2D& Point : Points)
						{
							Settings.CustomAttenuationCurve.GetRichCurve()->AddKey(Point.X / Points.Last().X, Point.Y);
						}
						if (Points.Last().Y > 0.0)
						{
							// Give the last nonzero source key a short fade to silence.
							Settings.CustomAttenuationCurve.GetRichCurve()->AddKey(1.05f, 0.0f);
						}
					}
				}
			}
			Attenuation = Cached.Get();
		}

		bool bHasSample = false;
		for (const TSharedPtr<FJsonValue>& Track : *Tracks)
		{
			const TArray<TSharedPtr<FJsonValue>>* Variants = nullptr;
			if (!Track->TryGetArray(Variants) || Variants->IsEmpty())
			{
				continue;
			}
			const int32 First = Random.RandRange(0, Variants->Num() - 1);
			for (int32 Offset = 0; Offset < Variants->Num(); ++Offset)
			{
				const TSharedPtr<FJsonObject> Variant = (*Variants)[(First + Offset) % Variants->Num()]->AsObject();
				FString RelativePath;
				if (!Variant || !Variant->TryGetStringField(TEXT("wav"), RelativePath))
				{
					continue;
				}
				const auto Sample = LoadShotSample(Directory, RelativePath);
				if (!Sample)
				{
					continue;
				}

				const float PlaybackVolume = FMath::Clamp(static_cast<float>(Volume) * Gain, 0.0f, 4.0f);
				bHasSample = true;
				if (bMixOffline)
				{
					bSpawnedVoice |= OfflineAudioMixer->AddVoice(EventTimeSeconds.GetValue(), Sample, Position,
						Attenuation ? &Attenuation->Attenuation : nullptr, PlaybackVolume, PlaybackPitch);
					break;
				}

				USoundWaveProcedural* Wave = NewObject<USoundWaveProcedural>(this);
				Wave->SetSampleRate(Sample->Rate);
				Wave->NumChannels = Sample->Channels;
				Wave->Duration = static_cast<float>(Sample->PCM.Num()) / (Sample->Channels * sizeof(int16) * Sample->Rate);
				Wave->bLooping = false;
				if (!bFirstPerson && Sample->Channels == 2)
				{
					const int16* Stereo = reinterpret_cast<const int16*>(Sample->PCM.GetData());
					TArray<int16> Mono;
					Mono.SetNumUninitialized(Sample->PCM.Num() / (2 * sizeof(int16)));
					for (int32 Frame = 0; Frame < Mono.Num(); ++Frame)
					{
						Mono[Frame] = (static_cast<int32>(Stereo[2 * Frame]) + Stereo[2 * Frame + 1]) / 2;
					}
					Wave->NumChannels = 1;
					Wave->QueueAudio(reinterpret_cast<const uint8*>(Mono.GetData()), Mono.Num() * sizeof(int16));
				}
				else
				{
					Wave->QueueAudio(Sample->PCM.GetData(), Sample->PCM.Num());
				}
				UAudioComponent* Voice = bFirstPerson
					? UGameplayStatics::SpawnSound2D(this, Wave, PlaybackVolume, PlaybackPitch)
					: UGameplayStatics::SpawnSoundAtLocation(this, Wave, Position, FRotator::ZeroRotator,
						PlaybackVolume, PlaybackPitch, 0.0f, Attenuation);
				if (Voice)
				{
					(bReplayCue && bFirstPerson ? ActiveReplayPovAudio : ActiveShotAudio).Add(Voice);
					bSpawnedVoice = true;
					Voice->StopDelayed(Wave->Duration / PlaybackPitch + 0.06f);
				}
				break;
			}
		}
		if (bPrimary && !bHasSample)
		{
			return false;
		}
	}
	return bReplayCue ? bSpawnedVoice : !AudioLayers.IsEmpty();
}

void AC2UCombatEffects::PlayShotAudio(FVector Muzzle, bool bSilenced, int32 Seed, const FString& WeaponName, bool bFirstPerson,
	TOptional<double> EventTimeSeconds)
{
	const UWorld* World = GetWorld();
	const bool bMixOffline = OfflineAudioMixer && EventTimeSeconds.IsSet();
	if ((!bMixOffline && (!World || !World->AllowAudioPlayback())) || Muzzle.ContainsNaN())
	{
		return;
	}

	if (PlayOriginalShot(Muzzle, bSilenced, Seed, WeaponName, bFirstPerson, EventTimeSeconds))
	{
		return;
	}
	const FString MissingKey = WeaponName + (bSilenced ? TEXT(" (silenced)") : TEXT(""));
	if (!MissingShotAudio.Contains(MissingKey))
	{
		MissingShotAudio.Add(MissingKey);
		UE_LOG(LogTemp, Warning, TEXT("C2U: no original gunshot for '%s'; using synthesized audio. Cache: %s"),
			*MissingKey, *ShotAudioDirectory);
	}

	TObjectPtr<USoundAttenuation>& Attenuation = bSilenced ? SilencedShotAttenuation : ShotAttenuation;
	if (!Attenuation)
	{
		Attenuation = NewObject<USoundAttenuation>(this);
		Attenuation->Attenuation.bAttenuate = true;
		Attenuation->Attenuation.bSpatialize = true;
		Attenuation->Attenuation.AttenuationShapeExtents = FVector(bSilenced ? 140.0 : 250.0, 0.0, 0.0);
		Attenuation->Attenuation.FalloffDistance = bSilenced ? 1400.0f : 3200.0f;
	}

	// Each voice consumes its own PCM queue, including when neighbouring shots overlap.
	const TArray<int16> PCM = SynthesizeShot(bSilenced, Seed);
	const float Gain = bSilenced ? 0.48f : 0.8f;
	if (bMixOffline)
	{
		const auto Sample = MakeShared<FC2UCombatAudioSample>();
		Sample->PCM.Append(reinterpret_cast<const uint8*>(PCM.GetData()), PCM.Num() * sizeof(int16));
		Sample->Rate = ShotSampleRate;
		Sample->Channels = 1;
		OfflineAudioMixer->AddVoice(EventTimeSeconds.GetValue(), Sample, Muzzle,
			bFirstPerson ? nullptr : &Attenuation->Attenuation, Gain, 1.0f);
		return;
	}
	ActiveShotAudio.RemoveAllSwap([](const TWeakObjectPtr<UAudioComponent>& Voice)
	{
		return !Voice.IsValid() || !Voice->IsPlaying();
	});
	USoundWaveProcedural* Wave = NewObject<USoundWaveProcedural>(this);
	Wave->SetSampleRate(ShotSampleRate);
	Wave->NumChannels = 1;
	Wave->Duration = static_cast<float>(PCM.Num()) / ShotSampleRate;
	Wave->bLooping = false;
	Wave->QueueAudio(reinterpret_cast<const uint8*>(PCM.GetData()), PCM.Num() * sizeof(int16));
	if (UAudioComponent* Voice = UGameplayStatics::SpawnSoundAtLocation(this, Wave, Muzzle, FRotator::ZeroRotator,
		Gain, 1.0f, 0.0f, Attenuation.Get()))
	{
		ActiveShotAudio.Add(Voice);
		// A procedural wave can continue generating silence when its queue runs out.
		Voice->StopDelayed(Wave->Duration + 0.06f);
	}
}

void AC2UCombatEffects::StopReplayPovAudio()
{
	for (const TWeakObjectPtr<UAudioComponent>& Voice : ActiveReplayPovAudio)
	{
		if (UAudioComponent* Component = Voice.Get())
		{
			Component->Stop();
		}
	}
	ActiveReplayPovAudio.Reset();
}

void AC2UCombatEffects::StopShotAudio()
{
	StopReplayPovAudio();
	for (const TWeakObjectPtr<UAudioComponent>& Voice : ActiveShotAudio)
	{
		if (UAudioComponent* Component = Voice.Get())
		{
			Component->Stop();
		}
	}
	ActiveShotAudio.Reset();
}

void AC2UCombatEffects::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	AbortOfflineAudioMix();
	StopShotAudio();
	Super::EndPlay(EndPlayReason);
}

void AC2UCombatEffects::ClearEffects()
{
	StopShotAudio();
	HidePlantedBomb();
	for (int32 Slot = 0; Slot < NativeFireComponents.Num(); ++Slot)
	{
		NativeFireComponents[Slot]->SetVisibility(false);
		NativeFireComponents[Slot]->DeactivateImmediate();
		NativeFireIndices[Slot] = INDEX_NONE;
	}
	MuzzleEvents.Reset();
	TracerEvents.Reset();
	ImpactEvents.Reset();
	BloodEvents.Reset();
	LastEvaluation.Reset();
	LastVisualCamera.Reset();
	bImpactDustInView = false;
	bAreaFireInView = false;
	bBloodSprayInView = false;
	LastViewOwner.Reset();
	LastViewMuzzle.Reset();
	LastSilencedMuzzle.Reset();
	bTimelineNeedsSort = false;
	const int32 PreviousLitShapes = UsedLitShapes;
	const int32 PreviousGlowSprites = UsedGlowSprites;
	const int32 PreviousSurfaceSprites = UsedSurfaceSprites;
	const int32 PreviousImpactDustSprites = UsedImpactDustSprites;
	const int32 PreviousWallMarkSprites = UsedWallMarkSprites;
	const int32 PreviousPovGlowSprites = UsedPovGlowSprites;
	const int32 PreviousPovVaporSprites = UsedPovVaporSprites;
	const int32 PreviousFlashLights = UsedFlashLights;
	UsedLitShapes = 0;
	UsedGlowSprites = 0;
	UsedSurfaceSprites = 0;
	UsedImpactDustSprites = 0;
	UsedWallMarkSprites = 0;
	UsedPovGlowSprites = 0;
	UsedPovVaporSprites = 0;
	UsedFlashLights = 0;
	HideUnusedComponents(PreviousLitShapes, PreviousGlowSprites, PreviousSurfaceSprites,
		PreviousImpactDustSprites, PreviousWallMarkSprites, PreviousPovGlowSprites, PreviousPovVaporSprites, PreviousFlashLights);
}

void AC2UCombatEffects::BuildSpriteTextures()
{
	SpriteTextures.SetNum(static_cast<int32>(ESprite::Count));
	SpriteTextures[static_cast<int32>(ESprite::Flame)] = MakeSpriteTexture([](const FVector2D& UV)
	{
		const double X = UV.X;
		const double Y = UV.Y;
		const double Core = RadialFalloff(FVector2D((X + 0.19) * 1.52, Y * 3.95).Size(), 0.0, 1.0);
		const double Plume = RadialFalloff(FVector2D((X - 0.05) * 1.12, Y * (1.67 + X * 0.53)).Size(), 0.08, 1.0);
		const double Side = RadialFalloff(FVector2D((X + 0.29) * 2.5, (Y + X * 0.65) * 1.25).Size(), 0.1, 0.83);
		const double Breakup = 0.86 + 0.14 * FMath::Cos(14.0 * Y + FMath::Sin(19.0 * X));
		const double Rim = RadialFalloff(FMath::Max(FMath::Abs(X), FMath::Abs(Y)), 0.81, 0.95);
		const double Alpha = FMath::Max(Core, FMath::Max(Plume * 0.71, Side * 0.52) * Breakup) * Rim;
		return FLinearColor(1.0f, 0.47 + Core * 0.53, 0.12 + Core * 0.88, Alpha);
	});
	SpriteTextures[static_cast<int32>(ESprite::GroundFire)] = MakeSpriteTexture([](const FVector2D& UV)
	{
		const double Y = 0.5 - UV.Y * 0.5;
		const double Meander = 0.16 * FMath::Sin(8.0 * Y) + 0.08 * FMath::Sin(17.0 * Y);
		const double Tongue = RadialFalloff(FMath::Abs(UV.X - Meander) / (0.50 - 0.39 * Y), 0.12, 1.0);
		const double Body = RadialFalloff(FVector2D(UV.X * 1.55, (UV.Y - 0.45) * 2.4).Size(), 0.1, 1.0);
		const double Edge = FMath::SmoothStep(0.04, 0.20, Y) * RadialFalloff(Y, 0.55, 0.95);
		return FLinearColor(1.0, 0.22 + 0.45 * Body, 0.025 + 0.13 * Body, FMath::Max(Tongue * Edge, Body) * RadialFalloff(FMath::Abs(UV.Y), 0.83, 0.99));
	});
	SpriteTextures[static_cast<int32>(ESprite::Streak)] = MakeSpriteTexture([](const FVector2D& UV)
	{
		const double EndFade = FMath::SmoothStep(-0.94, 0.46, UV.X) * RadialFalloff(UV.X, 0.69, 0.95);
		const double CrossSection = RadialFalloff(FMath::Abs(UV.Y), 0.0, 0.91);
		return FLinearColor(1.0f, 0.66 + CrossSection * 0.34, 0.34 + CrossSection * 0.66, EndFade * CrossSection);
	});
	SpriteTextures[static_cast<int32>(ESprite::Mist)] = MakeSpriteTexture([](const FVector2D& UV)
	{
		const double Body = RadialFalloff(UV.Size(), 0.0, 0.94);
		const double Breakup = 0.68 + 0.19 * FMath::Sin(14.0 * UV.X + 6.0 * UV.Y) * FMath::Cos(11.0 * UV.Y)
			+ 0.13 * FMath::Sin(31.0 * UV.Y - 9.0 * UV.X);
		return FLinearColor(1.0f, 1.0f, 1.0f, Body * Breakup);
	});
	SpriteTextures[static_cast<int32>(ESprite::BloodMist)] = MakeSpriteTexture([](const FVector2D& UV)
	{
		const double Radius = UV.Size();
		const double Angle = FMath::Atan2(UV.Y, UV.X);
		const double Shape = Radius * (1.0 + 0.18 * FMath::Sin(5.0 * Angle) + 0.11 * FMath::Cos(9.0 * Angle));
		const double Core = RadialFalloff(Shape, 0.20, 0.60);
		const double Wisps = RadialFalloff(Shape, 0.12, 0.89) * (0.32 + 0.20 * FMath::Cos(16.0 * UV.X + 11.0 * UV.Y));
		return FLinearColor(0.47 + 0.29 * Core, 0.018 + 0.018 * Core, 0.021f, FMath::Max(Core, Wisps));
	});
	SpriteTextures[static_cast<int32>(ESprite::BloodStain)] = MakeSpriteTexture([](const FVector2D& UV)
	{
		const double Angle = FMath::Atan2(UV.Y, UV.X);
		const double Radius = FVector2D(UV.X, UV.Y * 1.16).Size();
		const double Edge = Radius * (1.0 + 0.12 * FMath::Sin(5.0 * Angle) + 0.07 * FMath::Cos(11.0 * Angle));
		const double Main = RadialFalloff(Edge, 0.49, 0.71);
		const double Specks = FMath::Max(RadialFalloff((UV - FVector2D(-0.66, 0.3)).Size(), 0.04, 0.14),
			RadialFalloff((UV - FVector2D(0.74, -0.27)).Size(), 0.026, 0.10));
		const double Red = 0.07 + 0.045 * Radius + 0.009 * FMath::Cos(31.0 * UV.X) * FMath::Sin(29.0 * UV.Y);
		return FLinearColor(Red, 0.005f, 0.009f, FMath::Max(Main, Specks * 0.88));
	});
}

void AC2UCombatEffects::DrawMuzzleFlash(const FMuzzleEvent& Event, double Age, const FTransform* ViewMuzzle, bool bWet)
{
	const double Life = FMath::Clamp(1.0 - Age / (Event.bSilenced ? 0.028 : MuzzleLifetime), 0.0, 1.0);
	const double Size = (Event.bSilenced ? 0.29 : 1.0) * (ViewMuzzle ? 0.73 : 1.0);
	const FVector Origin = ViewMuzzle ? ViewMuzzle->GetLocation() : Event.Position;
	const FVector Direction = ViewMuzzle ? ViewMuzzle->GetUnitAxis(EAxis::X) : Event.Direction;
	const FQuat Axis = FRotationMatrix::MakeFromX(Direction).ToQuat();
	FRandomStream Random(Event.Seed);
	const FQuat Roll(FVector::ForwardVector, Random.FRandRange(0.0, UE_DOUBLE_PI));
	TGuardValue<bool> PovGuard(bDrawFirstPerson, ViewMuzzle != nullptr);
	if (Life > 0.0)
	{
		const double Expansion = Size * (1.0 + Age * 10.0);
		const double Heat = FMath::Sqrt(Life) * (Event.bSilenced ? 0.52 : 1.0);
		// Keep the bright base just beyond the actual barrel tip. The elongated sheet grows forward.
		DrawCrossedSprite(ESprite::Flame, Origin + Direction * (7.6 * Expansion), Axis * Roll,
			FVector2D(19.0, 10.0) * Expansion, FLinearColor(48000.0 * Heat, 37500.0 * Heat, 26600.0 * Heat, Life));
		DrawCrossedSprite(ESprite::Flame, Origin + Direction * (6.3 * Expansion), Axis * Roll,
			FVector2D(13.0, 16.0) * Expansion, FLinearColor(26500.0 * Heat, 14200.0 * Heat, 5400.0 * Heat, Life * 0.72));
		DrawSprite(ESprite::Flame, Origin + Direction * (4.5 * Expansion), Axis * Roll * FQuat(FVector::RightVector, UE_DOUBLE_HALF_PI),
			FVector2D(9.5, 11.0) * Expansion, FLinearColor(32500.0 * Heat, 20300.0 * Heat, 8900.0 * Heat, Life));
	}
	// Scene lighting from the flash (walls, floor, the shooter), never near-camera lighting at
	// the POV prop: a bright pop that decays over ~90 ms.
	if (Age < MuzzleLightLifetime)
	{
		const double LightLife = 1.0 - Age / MuzzleLightLifetime;
		DrawFlashLight(Event.Position + Event.Direction * 6.0, 9000.0 * LightLife * LightLife * LightLife * (Event.bSilenced ? 0.18 : 1.0));
	}
	if (bWet && Age > 0.018 && Age < MuzzleVisualLifetime)
	{
		const double Vapor = FMath::SmoothStep(0.018, 0.052, Age) * RadialFalloff(Age, 0.065, MuzzleVisualLifetime);
		const FVector Drift = Origin + Direction * ((4.0 + 36.0 * Age) * Size) + FVector::UpVector * (22.0 * Age);
		DrawCrossedSprite(ESprite::Mist, Drift, Axis * Roll, FVector2D(8.0, 6.5) * (0.5 + 4.0 * Age) * (ViewMuzzle ? 0.73 : 1.0),
			FLinearColor(0.68f, 0.72f, 0.75f, Vapor * (Event.bSilenced ? 0.09 : 0.17)));
	}
}

void AC2UCombatEffects::LoadAreaFires(const C2U::FScene& Scene)
{
	AreaFires.Reset();
	TMap<int64, int32> Active;
	TMap<FString, TPair<double, bool>> LastThrow;
	for (const C2U::FEvent& Event : Scene.Events)
	{
		if (Event.Name == "player_hurt" && !bTriedBloodSprayVisual)
		{
			// Resolve the local export while building the scene index, not on the first displayed hit.
			LoadBloodSprayVisual();
		}
		const double Time = (Event.Tick - Scene.Meta.FirstTick) / Scene.Meta.TickRate;
		if (Event.Name == "round_start")
		{
			for (const auto& Pair : Active)
			{
				FAreaFire& Fire = AreaFires[Pair.Value];
				Fire.End = FMath::Min(Fire.End, Time);
			}
			Active.Reset();
			LastThrow.Reset();
			continue;
		}
		const C2U::FValue* User = Event.Find("user_steamid");
		if (!User || User->Kind != C2U::FValue::EKind::Str || User->Str.empty() || User->Str == "0")
		{
			User = Event.Find("user_name");
		}
		const FString UserKey = User && User->Kind == C2U::FValue::EKind::Str ? UTF8_TO_TCHAR(User->Str.c_str()) : TEXT("");
		if (Event.Name == "weapon_fire" && !UserKey.IsEmpty())
		{
			const C2U::FValue* Weapon = Event.Find("weapon");
			if (Weapon && Weapon->Kind == C2U::FValue::EKind::Str)
			{
				const FString Key = C2UWeaponCacheKey(UTF8_TO_TCHAR(Weapon->Str.c_str()));
				if (Key == TEXT("molotov") || Key == TEXT("incgrenade"))
				{
					LastThrow.Add(UserKey, {Time, Key == TEXT("incgrenade")});
				}
			}
			continue;
		}
		if (Event.Name != "inferno_startburn" && Event.Name != "inferno_expire" && Event.Name != "inferno_extinguish")
		{
			continue;
		}
		const C2U::FValue* Entity = Event.Find("entityid");
		const int64 Id = Entity && Entity->Kind == C2U::FValue::EKind::Int ? Entity->Int : -1;
		if (const int32* Index = Active.Find(Id))
		{
			AreaFires[*Index].End = FMath::Min(AreaFires[*Index].End, Time);
			Active.Remove(Id);
		}
		if (Event.Name != "inferno_startburn")
		{
			continue;
		}
		const C2U::FValue* Position = Event.Find("position");
		if (!Position || Position->Kind != C2U::FValue::EKind::Vec3)
		{
			continue;
		}
		const FVector Center(Position->Vec3.X, Position->Vec3.Y, Position->Vec3.Z);
		if (Center.ContainsNaN())
		{
			continue;
		}
		bool bIncendiary = false;
		if (const TPair<double, bool>* Throw = LastThrow.Find(UserKey); Throw && Time - Throw->Key <= 8.0)
		{
			bIncendiary = Throw->Value;
			LastThrow.Remove(UserKey);
		}
		const int32 Index = AreaFires.Add({Time, Time + AreaFireLifetime, Center, Event.Tick, bIncendiary, {}});
		if (Id >= 0)
		{
			Active.Add(Id, Index);
		}
	}
	LastEvaluation.Reset();
}

void AC2UCombatEffects::LoadPlantedBombs(const C2U::FScene& Scene)
{
	HidePlantedBomb();
	PlantedBombs.Reset();
	const auto EventTime = [&Scene](int32 Tick)
	{
		return (static_cast<double>(Tick) - Scene.Meta.FirstTick) / Scene.Meta.TickRate;
	};
	constexpr double DefaultCountdown = 41.0;
	int32 ActiveBomb = INDEX_NONE;
	for (const C2U::FEvent& Event : Scene.Events)
	{
		const bool bPlant = Event.Name == "bomb_planted";
		const bool bExplode = Event.Name == "bomb_exploded";
		if (!bPlant && !bExplode && Event.Name != "bomb_defused" && Event.Name != "round_start")
		{
			continue;
		}
		const double Time = EventTime(Event.Tick);
		if (PlantedBombs.IsValidIndex(ActiveBomb))
		{
			FPlantedBomb& Bomb = PlantedBombs[ActiveBomb];
			Bomb.End = FMath::Min(Bomb.End, Time);
			if (bExplode)
			{
				Bomb.Detonation = Time;
				Bomb.End = Time;
			}
			ActiveBomb = INDEX_NONE;
		}
		if (!bPlant)
		{
			continue;
		}

		const C2U::FValue* User = Event.Find("user_steamid");
		uint64 SteamId = 0;
		if (User && User->Kind == C2U::FValue::EKind::Str)
		{
			SteamId = FCStringAnsi::Strtoui64(User->Str.c_str(), nullptr, 10);
		}
		else if (User && User->Kind == C2U::FValue::EKind::Int && User->Int > 0)
		{
			SteamId = User->Int;
		}
		const C2U::FValue* UserName = Event.Find("user_name");
		C2U::FPlayerSample Planter;
		for (const C2U::FPlayerTrack& Track : Scene.Players)
		{
			const bool bMatch = SteamId != 0 ? Track.SteamId == SteamId
				: UserName && UserName->Kind == C2U::FValue::EKind::Str && Track.Name == UserName->Str;
			if (bMatch && !Track.Ticks.empty() && Event.Tick >= static_cast<int64>(Track.Ticks.front()) - C2U::MaxInterpGapTicks
				&& Event.Tick <= static_cast<int64>(Track.Ticks.back()) + C2U::MaxInterpGapTicks)
			{
				Planter = C2U::SamplePlayer(Track, Event.Tick);
				break;
			}
		}
		const C2U::FValue* Recorded = Event.Find("position");
		const bool bRecorded = Recorded && Recorded->Kind == C2U::FValue::EKind::Vec3;
		if (!bRecorded && !Planter.bValid)
		{
			continue;
		}
		const C2U::FVec3f& Source = bRecorded ? Recorded->Vec3 : Planter.Position;
		const FVector Position(Source.X, Source.Y, Source.Z);
		if (Position.ContainsNaN())
		{
			continue;
		}
		ActiveBomb = PlantedBombs.Add({Time, Time + DefaultCountdown, Time + DefaultCountdown,
			Position, Planter.Yaw, !bRecorded, {}, {}});
	}

	for (FPlantedBomb& Bomb : PlantedBombs)
	{
		// Demos generally carry the plant and outcome, so derive the missing pulse times
		// from the countdown. Defusing only stops the sequence; it never accelerates it.
		const double Countdown = Bomb.Detonation - Bomb.Start;
		if (Countdown <= 0.0)
		{
			continue;
		}
		const double End = FMath::Min3(Bomb.End, Bomb.Start + 120.0, EventTime(Scene.Meta.LastTick) + 0.001);
		for (double Pulse = Bomb.Start + 1.0; Pulse < End; )
		{
			Bomb.Pulses.Add(Pulse);
			const double RemainingFraction = FMath::Clamp((Bomb.Detonation - Pulse) / Countdown, 0.0, 1.0);
			Pulse += FMath::Max(0.15, 0.1 + 0.9 * RemainingFraction);
		}
	}
}

void AC2UCombatEffects::HidePlantedBomb()
{
	VisibleBombIndex = INDEX_NONE;
	if (PlantedBombModel)
	{
		PlantedBombModel->SetVisibility(false);
		PlantedBombLight->SetVisibility(false);
		if (PlantedBombIndicator)
		{
			PlantedBombIndicator->SetVisibility(false);
		}
	}
}

void AC2UCombatEffects::PlacePlantedBomb(FPlantedBomb& Bomb)
{
	if (!Bomb.Placement.IsSet())
	{
		const FVector Forward = FRotator(0.0, Bomb.Yaw, 0.0).Vector();
		FVector Position = Bomb.Position;
		FVector Up = FVector::UpVector;
		if (UWorld* World = GetWorld())
		{
			const FCollisionQueryParams Query(SCENE_QUERY_STAT(C2UPlantedBombGround), true, this);
			const FCollisionObjectQueryParams StaticWorld(ECC_WorldStatic);
			if (Bomb.bUsePlanterPosition)
			{
				const FVector HandHeight(0.0, 0.0, 16.0);
				const FVector InFront = Position + 35.0 * Forward;
				FHitResult Wall;
				if (!World->LineTraceSingleByObjectType(Wall, Position + HandHeight, InFront + HandHeight, StaticWorld, Query))
				{
					Position = InFront;
				}
			}
			FHitResult Ground;
			if (World->LineTraceSingleByObjectType(Ground, Position + FVector(0, 0, 22),
				Position - FVector(0, 0, 65), StaticWorld, Query) && Ground.ImpactNormal.Z > 0.6)
			{
				Position = Ground.ImpactPoint;
				Up = Ground.ImpactNormal;
			}
		}
		// The local C4 mesh extends about four centimetres below the weapon anchor.
		Bomb.Placement = FTransform(FRotationMatrix::MakeFromZX(Up, Forward).ToQuat(), Position + 4.2 * Up);
	}
}

void AC2UCombatEffects::PlayBombPulse(FPlantedBomb& Bomb, int32 Pulse, const FVector& Position)
{
	const double Time = Bomb.Pulses[Pulse];
	const bool bFinalTenSeconds = Bomb.Detonation - Time <= 10.0;
	const TCHAR* Cue = bFinalTenSeconds
		? (Pulse % 2 == 0 ? TEXT("C4.PlantSound_10sec") : TEXT("C4.PlantSoundB_10sec"))
		: (Pulse % 2 == 0 ? TEXT("C4.PlantSound") : TEXT("C4.PlantSoundB"));
	PlayReplayAudio(Cue, Position, Pulse, false, 1.0f, Time);
}

void AC2UCombatEffects::EvaluatePlantedBomb(double TimeSeconds, TOptional<double> PreviousAudioTime)
{
	// The last crossed pulse can belong to a bomb that ended before this frame.
	if (OfflineAudioMixer && PreviousAudioTime.IsSet())
	{
		const double Previous = PreviousAudioTime.GetValue();
		const int32 FirstBomb = FMath::Max(0, Algo::UpperBoundBy(PlantedBombs, Previous, &FPlantedBomb::Start) - 1);
		for (int32 BombIndex = FirstBomb; PlantedBombs.IsValidIndex(BombIndex) && PlantedBombs[BombIndex].Start <= TimeSeconds; ++BombIndex)
		{
			FPlantedBomb& Bomb = PlantedBombs[BombIndex];
			const int32 FirstPulse = Algo::UpperBound(Bomb.Pulses, Previous);
			const int32 EndPulse = Algo::UpperBound(Bomb.Pulses, TimeSeconds);
			if (FirstPulse < EndPulse)
			{
				PlacePlantedBomb(Bomb);
				const FVector Position = Bomb.Placement->TransformPosition(FVector(2.0, 0.0, 5.6));
				for (int32 Pulse = FirstPulse; Pulse < EndPulse; ++Pulse)
				{
					PlayBombPulse(Bomb, Pulse, Position);
				}
			}
		}
	}
	const int32 Index = Algo::UpperBoundBy(PlantedBombs, TimeSeconds, &FPlantedBomb::Start) - 1;
	if (!PlantedBombs.IsValidIndex(Index) || TimeSeconds >= PlantedBombs[Index].End)
	{
		if (VisibleBombIndex != INDEX_NONE)
		{
			HidePlantedBomb();
		}
		return;
	}
	FPlantedBomb& Bomb = PlantedBombs[Index];
	if (!PlantedBombModel)
	{
		PlantedBombModel = NewObject<UC2UWeaponModel>(this);
		PlantedBombModel->SetupAttachment(RootComponent);
		PlantedBombModel->SetMobility(EComponentMobility::Movable);
		PlantedBombModel->SetVisibility(false);
		PlantedBombModel->SetFirstPerson(false);
		PlantedBombModel->RegisterComponent();
		PlantedBombModel->LoadWeapon(TEXT("c4"));

		PlantedBombLight = NewObject<UPointLightComponent>(this);
		PlantedBombLight->SetupAttachment(PlantedBombModel);
		PlantedBombLight->SetRelativeLocation(FVector(2.0, 0.0, 5.6));
		PlantedBombLight->SetMobility(EComponentMobility::Movable);
		PlantedBombLight->SetCastShadows(false);
		PlantedBombLight->SetIntensityUnits(ELightUnits::Lumens);
		PlantedBombLight->SetIntensity(3.0f);
		PlantedBombLight->SetAttenuationRadius(45.0f);
		PlantedBombLight->SetSourceRadius(0.3f);
		PlantedBombLight->SetLightColor(FLinearColor(1.0f, 0.012f, 0.002f), false);
		PlantedBombLight->SetVisibility(false);
		PlantedBombLight->RegisterComponent();

		if (SphereMesh && GlowingSpriteMaterial)
		{
			PlantedBombIndicator = NewObject<UStaticMeshComponent>(this);
			PlantedBombIndicator->SetupAttachment(PlantedBombModel);
			PlantedBombIndicator->SetRelativeLocation(FVector(2.0, 0.0, 4.5));
			PlantedBombIndicator->SetRelativeScale3D(FVector(0.007));
			PlantedBombIndicator->SetStaticMesh(SphereMesh);
			UMaterialInstanceDynamic* Glow = UMaterialInstanceDynamic::Create(GlowingSpriteMaterial, PlantedBombIndicator);
			Glow->SetVectorParameterValue(BaseColorFactor, FLinearColor(12.0f, 0.12f, 0.035f));
			PlantedBombIndicator->SetMaterial(0, Glow);
			PlantedBombIndicator->SetMobility(EComponentMobility::Movable);
			PlantedBombIndicator->SetCollisionEnabled(ECollisionEnabled::NoCollision);
			PlantedBombIndicator->SetCanEverAffectNavigation(false);
			PlantedBombIndicator->SetCastShadow(false);
			PlantedBombIndicator->SetVisibility(false);
			PlantedBombIndicator->RegisterComponent();
		}
	}
	PlacePlantedBomb(Bomb);
	if (VisibleBombIndex != Index)
	{
		VisibleBombIndex = Index;
		PlantedBombModel->SetWorldTransform(Bomb.Placement.GetValue());
		PlantedBombModel->SetVisibility(true);
	}

	const int32 Pulse = Algo::UpperBound(Bomb.Pulses, TimeSeconds) - 1;
	const bool bBlink = Pulse >= 0 && TimeSeconds - Bomb.Pulses[Pulse] < 0.09;
	PlantedBombLight->SetVisibility(bBlink);
	if (PlantedBombIndicator)
	{
		PlantedBombIndicator->SetVisibility(bBlink);
	}
	if (!OfflineAudioMixer && Pulse >= 0 && PreviousAudioTime.IsSet() && Bomb.Pulses[Pulse] > PreviousAudioTime.GetValue()
		&& TimeSeconds - Bomb.Pulses[Pulse] < 0.25)
	{
		PlayBombPulse(Bomb, Pulse, PlantedBombLight->GetComponentLocation());
	}
}

AC2UCombatEffects::FSourceFlipbook AC2UCombatEffects::LoadFlipbook(const TCHAR* RelativePath, const TCHAR* Filters, bool bAdditiveRgb, bool bFlame)
{
	FSourceFlipbook Flipbook;
	Flipbook.bAdditiveRgb = bAdditiveRgb;
	Flipbook.bFlame = bFlame;
	const FString Manifest = C2U::LoadReplayVisualAsset(RelativePath, Filters);
	TArray<FString> Lines;
	if (Manifest.IsEmpty() || IFileManager::Get().FileSize(*Manifest) > 256 * 1024
		|| !FFileHelper::LoadFileToStringArray(Lines, *Manifest))
	{
		return Flipbook;
	}
	const FString Folder = FPaths::GetPath(Manifest);
	TArray<FSourceFrame>* Sequence = nullptr;
	for (const FString& Line : Lines)
	{
		TArray<FString> Words;
		Line.ParseIntoArrayWS(Words);
		if (Words.Num() == 2 && Words[0] == TEXT("sequence"))
		{
			Sequence = Flipbook.Sequences.Num() < MaxSourceSequences ? &Flipbook.Sequences.AddDefaulted_GetRef() : nullptr;
		}
		else if (Sequence && Words.Num() == 3 && Words[0] == TEXT("frame") && Sequence->Num() < 256
			&& FPaths::GetCleanFilename(Words[1]) == Words[1] && FPaths::GetExtension(Words[1]) == TEXT("png"))
		{
			const double Duration = FCString::Atod(*Words[2]);
			if (FMath::IsFinite(Duration) && Duration > 0.0 && Duration <= 10000.0)
			{
				const double Start = Sequence->IsEmpty() ? 0.0 : Sequence->Last().End;
				Sequence->Add({FPaths::Combine(Folder, Words[1]), Start + Duration});
			}
		}
	}
	Flipbook.Sequences.RemoveAll([](const TArray<FSourceFrame>& Frames) { return Frames.IsEmpty(); });
	// Decimate across the full sequence, not just its start. Retain the source frame order and total timing.
	for (TArray<FSourceFrame>& Frames : Flipbook.Sequences)
	{
		if (Frames.Num() <= MaxSourceFrames)
		{
			continue;
		}
		TArray<FSourceFrame> Reduced;
		Reduced.Reserve(MaxSourceFrames);
		const double Duration = Frames.Last().End;
		for (int32 Index = 0; Index < MaxSourceFrames; ++Index)
		{
			const double Midpoint = Duration * (Index + 0.5) / MaxSourceFrames;
			const int32 Source = FMath::Min(Algo::UpperBoundBy(Frames, Midpoint, &FSourceFrame::End), Frames.Num() - 1);
			Reduced.Add({Frames[Source].Path, Duration * (Index + 1) / MaxSourceFrames});
		}
		Frames = MoveTemp(Reduced);
	}
	return Flipbook;
}

void AC2UCombatEffects::LoadAreaFireVisuals()
{
	bTriedAreaFireVisuals = true;
	const TCHAR* Filters = TEXT("materials/particle/fire_explosion_1/fire_explosion_1.vtex_c,"
		"materials/particle/fire_small_sim/fire_small_sim_a.vtex_c,"
		"materials/particle/fire_small_sim/fire_small_sim_a_v02.vtex_c,"
		"materials/particle/fire_small_sim/fire_small_sim_b.vtex_c,"
		"materials/particle/fire_small_sim/fire_small_sim_b_desat.vtex_c,"
		"materials/particle/fire_onsurface/fire_onsurface.vtex_c,materials/particle/sparks/sparks_burst.vtex_c,"
		"materials/particle/fire_gas/fire_gas_batch_a_v2.vtex_c");
	// molotov_groundfire_child_base draws fire_explosion_1 (AddSelf 1, overbright 2.5).
	MolotovFire = LoadFlipbook(TEXT("materials/particle/fire_explosion_1/fire_explosion_1.mks"), Filters, false, true);
	if (MolotovFire.Sequences.IsEmpty())
	{
		MolotovFire = LoadFlipbook(TEXT("materials/particle/fire_small_sim/fire_small_sim_a.mks"), Filters, false, true);
	}
	IncendiaryFire = LoadFlipbook(TEXT("materials/particle/fire_small_sim/fire_small_sim_a_v02.mks"), Filters, true, true);
	MolotovEdge = LoadFlipbook(TEXT("materials/particle/fire_small_sim/fire_small_sim_b_desat.mks"), Filters, false, true);
	MolotovFill = LoadFlipbook(TEXT("materials/particle/fire_small_sim/fire_small_sim_b.mks"), Filters, false, true);
	GroundFlame = LoadFlipbook(TEXT("materials/particle/fire_onsurface/fire_onsurface.mks"), Filters, false, true);
	IncendiarySparks = LoadFlipbook(TEXT("materials/particle/sparks/sparks_burst.mks"), Filters, false, true);
	FireGas = LoadFlipbook(TEXT("materials/particle/fire_gas/fire_gas_batch_a_v2.mks"), Filters, false, true);
}

void AC2UCombatEffects::LoadBloodSprayVisual()
{
	bTriedBloodSprayVisual = true;
	const TCHAR* Filters = TEXT("materials/particle/simulated/steam/wispy_steam_burst_b.vtex_c,"
		"materials/particle/fluids/blood/blood_spray_low.vtex_c,materials/particle/fluids/blood/blood_spray_top.vtex_c,"
		"materials/particle/fluids/blood/blood_spray_multi.vtex_c");
	BloodMist = LoadFlipbook(TEXT("materials/particle/simulated/steam/wispy_steam_burst_b.mks"), Filters);
	BloodTrail = LoadFlipbook(TEXT("materials/particle/fluids/blood/blood_spray_low.mks"), Filters);
	BloodForward = LoadFlipbook(TEXT("materials/particle/fluids/blood/blood_spray_top.mks"), Filters);
	BloodScreen = LoadFlipbook(TEXT("materials/particle/fluids/blood/blood_spray_multi.mks"), Filters);
}

UTexture2D* AC2UCombatEffects::SampleFlipbook(const FSourceFlipbook& Flipbook, int32 Variant, double Phase, bool bLoop)
{
	if (Flipbook.Sequences.IsEmpty())
	{
		return nullptr;
	}
	const TArray<FSourceFrame>& Frames = Flipbook.Sequences[Variant % Flipbook.Sequences.Num()];
	const double Progress = bLoop ? Phase - FMath::FloorToDouble(Phase) : FMath::Clamp(Phase, 0.0, 1.0);
	const double Cursor = Progress * Frames.Last().End;
	const int32 Index = FMath::Min(Algo::UpperBoundBy(Frames, Cursor, &FSourceFrame::End), Frames.Num() - 1);
	const FString& Path = Frames[Index].Path;
	if (const TObjectPtr<UTexture2D>* Existing = SourceSpriteTextures.Find(Path))
	{
		return Existing->Get();
	}
	UTexture2D* Texture = nullptr;
	const int64 FileSize = IFileManager::Get().FileSize(*Path);
	FImage Image;
	if (FileSize > 0 && FileSize <= MaxSourceFileBytes && FImageUtils::LoadImage(*Path, Image)
		&& Image.SizeX > 0 && Image.SizeY > 0 && Image.SizeX <= 1024 && Image.SizeY <= 1024 && Image.NumSlices == 1)
	{
		// Transparent texels are black in these sheets. Resizing and the GPU's bilinear filter
		// mix that black into the visible edge (dark rims around every flame). Bleed the edge
		// colours outward into the transparent area first; alpha is unchanged.
		if (Image.Format == ERawImageFormat::BGRA8 || (Image.ChangeFormat(ERawImageFormat::BGRA8, EGammaSpace::sRGB), true))
		{
			TArrayView64<FColor> Pixels = Image.AsBGRA8();
			const int32 W = Image.SizeX, H = Image.SizeY;
			TArray<uint8> Known;
			Known.SetNumUninitialized(W * H);
			for (int32 I = 0; I < W * H; ++I)
			{
				Known[I] = Pixels[I].A > 24 ? 1 : 0;
			}
			for (int32 Pass = 0; Pass < 12; ++Pass)
			{
				TArray<uint8> Next = Known;
				for (int32 Y = 0; Y < H; ++Y)
				{
					for (int32 X = 0; X < W; ++X)
					{
						const int32 I = Y * W + X;
						if (Known[I])
						{
							continue;
						}
						int32 R = 0, G = 0, B = 0, N = 0;
						for (int32 DY = -1; DY <= 1; ++DY)
						{
							for (int32 DX = -1; DX <= 1; ++DX)
							{
								const int32 NX = X + DX, NY = Y + DY;
								if (NX >= 0 && NX < W && NY >= 0 && NY < H && Known[NY * W + NX])
								{
									const FColor& C = Pixels[NY * W + NX];
									R += C.R; G += C.G; B += C.B; ++N;
								}
							}
						}
						if (N > 0)
						{
							Pixels[I].R = uint8(R / N); Pixels[I].G = uint8(G / N); Pixels[I].B = uint8(B / N);
							Next[I] = 1;
						}
					}
				}
				Known = MoveTemp(Next);
			}
		}
		const double Resolution = Flipbook.bFlame ? 256.0 : double(SourceFrameResolution);
		const double Scale = FMath::Min(1.0, Resolution / FMath::Max(Image.SizeX, Image.SizeY));
		FImage Frame;
		Image.ResizeTo(Frame, FMath::Max(1, FMath::RoundToInt32(Image.SizeX * Scale)),
			FMath::Max(1, FMath::RoundToInt32(Image.SizeY * Scale)), ERawImageFormat::BGRA8, EGammaSpace::sRGB);
		if (Flipbook.bFlame && !Flipbook.bAdditiveRgb)
		{
			// Emulate AddSelf: dark (smoky) texels fade out, bright flame keeps its coverage.
			for (FColor& Pixel : Frame.AsBGRA8())
			{
				const double Peak = FMath::Max3(Pixel.R, Pixel.G, Pixel.B);
				Pixel.A = FMath::RoundToInt32(Pixel.A * FMath::SmoothStep(14.0, 120.0, Peak));
			}
		}
		if (Flipbook.bAdditiveRgb)
		{
			// The stock incendiary sheet uses additive RGB over black with opaque alpha.
			// Derive coverage for our translucent material so the black rectangle does not hide the map.
			for (FColor& Pixel : Frame.AsBGRA8())
			{
				const uint8 Peak = FMath::Max3(Pixel.R, Pixel.G, Pixel.B);
				Pixel.A = FMath::RoundToInt32(255.0 * FMath::SmoothStep(4.0, 130.0, static_cast<double>(Peak)));
			}
		}
		Texture = UTexture2D::CreateTransient(Frame.SizeX, Frame.SizeY, PF_B8G8R8A8, NAME_None, Frame.RawData);
		if (Texture)
		{
			Texture->AddressX = TA_Clamp;
			Texture->AddressY = TA_Clamp;
			Texture->UpdateResource();
		}
	}
	SourceSpriteTextures.Add(Path, Texture);
	return Texture;
}

void AC2UCombatEffects::DrawAreaFires(double TimeSeconds, const TOptional<FVector>& Camera)
{
	bAreaFireInView = false;
	const int32 End = Algo::UpperBoundBy(AreaFires, TimeSeconds, &FAreaFire::Start);
	int32 Drawn = 0;
	for (int32 Index = End - 1; Index >= 0 && Drawn < MaxAreaFires; --Index)
	{
		FAreaFire& Fire = AreaFires[Index];
		const double Age = TimeSeconds - Fire.Start;
		if (Age >= AreaFireLifetime)
		{
			break;
		}
		const double Life = FMath::SmoothStep(0.0, 0.35, Age) * FMath::SmoothStep(0.0, 0.55, Fire.End - TimeSeconds);
		if (Life <= UE_SMALL_NUMBER)
		{
			continue;
		}
		++Drawn;
		bAreaFireInView = true;
		const double DistanceSq = Camera ? FVector::DistSquared(*Camera, Fire.Position) : 0.0;
		if (DistanceSq > FMath::Square(8500.0))
		{
			--Drawn;
			continue;
		}
		if (Fire.Ground.IsEmpty())
		{
			// The demo stores an origin, not the live fire_core control-point snapshot.
			// Lay out a bounded visual footprint and project it onto the imported world geometry once.
			Fire.Ground.Add({Fire.Position, FVector::UpVector});
			if (UWorld* World = GetWorld())
			{
				FRandomStream Layout(Fire.Seed);
				FCollisionQueryParams Query(SCENE_QUERY_STAT(C2UInfernoGround), true, this);
				const FCollisionObjectQueryParams StaticWorld(ECC_WorldStatic);
				FHitResult CenterHit;
				if (World->LineTraceSingleByObjectType(CenterHit, Fire.Position + FVector(0, 0, 45),
					Fire.Position - FVector(0, 0, 120), StaticWorld, Query) && CenterHit.ImpactNormal.Z > 0.5)
				{
					Fire.Ground[0] = {CenterHit.ImpactPoint, CenterHit.ImpactNormal};
				}
				const FVector Center = Fire.Ground[0].Position;
				for (int32 Patch = 0; Patch < MaxFirePatches - 1; ++Patch)
				{
					const double Angle = Patch * 2.3999632297 + Layout.FRandRange(-0.25f, 0.25f);
					const double Radius = (30.0 + Patch * 27.0) * Layout.FRandRange(0.8f, 1.15f);
					const FVector P = Center + FVector(FMath::Cos(Angle) * Radius, FMath::Sin(Angle) * Radius, 0.0);
					FHitResult Ground, Wall;
					if (World->LineTraceSingleByObjectType(Ground, P + FVector(0, 0, 45), P - FVector(0, 0, 110), StaticWorld, Query)
						&& Ground.ImpactNormal.Z > 0.5
						&& !World->LineTraceSingleByObjectType(Wall, Center + FVector(0, 0, 38), Ground.ImpactPoint + FVector(0, 0, 38), StaticWorld, Query))
					{
						Fire.Ground.Add({Ground.ImpactPoint, Ground.ImpactNormal});
					}
				}
			}
		}
		if (!bLookedUpNativeFire)
		{
			bLookedUpNativeFire = true;
			NativeFireSystem = LoadObject<UNiagaraSystem>(nullptr,
				TEXT("/NiagaraFluids/Templates/Gas/3D/Systems/Grid3D_Gas_Fire.Grid3D_Gas_Fire"));
			UE_LOG(LogTemp, Display, TEXT("C2U Niagara 3D fire asset loaded: %d"), NativeFireSystem != nullptr);
		}
		if (NativeFireSystem && FApp::CanEverRender())
		{
			const int32 Slot = Drawn - 1;
			if (!NativeFireComponents.IsValidIndex(Slot))
			{
				UNiagaraComponent* Component = NewObject<UNiagaraComponent>(this, NAME_None, RF_Transient);
				Component->SetupAttachment(GetRootComponent());
				Component->SetAutoActivate(false);
				Component->SetAsset(NativeFireSystem);
				Component->SetAllowScalability(false);
				Component->SetForceSolo(true);
				Component->SetAgeUpdateMode(ENiagaraAgeUpdateMode::DesiredAge);
				Component->SetSeekDelta(1.f / 30.f);
				Component->SetMaxSimTime(0.005f);
				Component->SetCanRenderWhileSeeking(true);
				Component->SetVariableInt(TEXT("User.ResolutionMaxAxis"), 48);
				Component->SetVariableVec3(TEXT("User.WorldSpaceSize"), FVector(310.0, 310.0, 145.0));
				Component->RegisterComponent();
				NativeFireComponents.Add(Component);
				NativeFireIndices.Add(INDEX_NONE);
			}
			UNiagaraComponent* Component = NativeFireComponents[Slot];
			if (NativeFireIndices[Slot] != Index || !Component->IsActive())
			{
				NativeFireIndices[Slot] = Index;
				Component->SetWorldLocation(Fire.Ground[0].Position + FVector(0.0, 0.0, 62.0));
				Component->Activate(true);
			}
			Component->SetDesiredAge(static_cast<float>(Age));
			Component->SetVisibility(true);
			// Active only reports the simulation lifecycle, not whether its GPU grid is visible.
			// Keep the ground-level flame layer while the volume warms up or is culled.
		}
		if (!bTriedAreaFireVisuals) { LoadAreaFireVisuals(); }
		const FSourceFlipbook& Flames = Fire.bIncendiary ? IncendiaryFire : MolotovFire;
		const FSourceFlipbook& Edge = Fire.bIncendiary ? IncendiaryFire : MolotovEdge;
		const bool bDistant = DistanceSq > FMath::Square(3200.0);
		for (int32 Patch = 0; Patch < Fire.Ground.Num(); ++Patch)
		{
			if (bDistant && Patch % 2 != 0)
			{
				continue;
			}
			const FFirePatch& Ground = Fire.Ground[Patch];
			const FVector& Base = Ground.Position;
			const FVector& Normal = Ground.Normal;
			const double Delay = FVector::Dist2D(Base, Fire.Position) / 270.0;
			const double LocalAge = Age - Delay;
			if (LocalAge <= 0.0)
			{
				continue;
			}
			FRandomStream Layout(static_cast<int32>(HashCombineFast(GetTypeHash(Fire.Seed), GetTypeHash(Patch))));
			const double Yaw = Layout.FRandRange(0.0, 2.0 * UE_DOUBLE_PI);
			const FVector View = Camera ? *Camera - Base : FVector(FMath::Cos(Yaw), FMath::Sin(Yaw), 0.0);
			const FVector ToCamera = View.GetSafeNormal2D(UE_SMALL_NUMBER, FVector::ForwardVector);
			const FQuat Upright = FRotationMatrix::MakeFromZY(ToCamera, FVector::UpVector).ToQuat();

			// Quantized births make the vpcf continuous emitters independent of playback direction and frame rate.
			const auto Emit = [&](int32 Layer, double Rate, double MinLife, double MaxLife, double FadeStart, double Stop, auto Draw)
			{
				FRandomStream Phase(static_cast<int32>(HashCombineFast(GetTypeHash(Layout.GetInitialSeed()), GetTypeHash(Layer))));
				const double Offset = Phase.FRand();
				const int32 Last = FMath::FloorToInt32(LocalAge * Rate - Offset);
				const int32 First = FMath::Max(0, FMath::CeilToInt32((LocalAge - MaxLife) * Rate - Offset));
				for (int32 Birth = Last; Birth >= First; --Birth)
				{
					const double Spawn = (Birth + Offset) / Rate;
					const double Weight = RadialFalloff(Spawn + Delay, FadeStart, Stop);
					if (Weight <= 0.0)
					{
						continue;
					}
					FRandomStream Random(static_cast<int32>(HashCombineFast(GetTypeHash(Phase.GetInitialSeed()), GetTypeHash(Birth))));
					const double Lifetime = Random.FRandRange(MinLife, MaxLife);
					const double ParticleAge = LocalAge - Spawn;
					if (ParticleAge < Lifetime)
					{
						Draw(Random, ParticleAge, ParticleAge / Lifetime, Life * Weight);
					}
				}
			};
			const auto Sprite = [&](const FSourceFlipbook& Book, int32 Sequence, double T, const FVector& P,
				const FQuat& Q, const FVector2D& Size, FLinearColor Color)
			{
				if (UTexture2D* Texture = SampleFlipbook(Book, Sequence, T, false))
				{
					if (Book.bFlame)
					{
						// The originals blend flames additively (AddSelf 1): they only add light. Our
						// sprite material is alpha-blended, where the dim red rims replaced the
						// daylit ground (dark outlines). Same added light, 15% of the occlusion.
						constexpr float Occlusion = 0.15f;
						Color = FLinearColor(Color.R / Occlusion, Color.G / Occlusion, Color.B / Occlusion, Color.A * Occlusion);
					}
					DrawTextureSprite(Texture, true, P, Q, Size, Color);
				}
				else if (&Book == &Flames)
				{
					DrawSprite(ESprite::GroundFire, P, Q, Size, Color);
				}
			};

			// *_main_center: 1/s per representative filler point, 6-7 s emitter fade, radius starts at 60%.
			Emit(0, 1.0, Fire.bIncendiary ? 0.75 : 1.0, Fire.bIncendiary ? 1.5 : 2.0, 6.0, 7.0,
				[&](FRandomStream& Random, double T, double Phase, double Alpha)
				{
					const double Speed = Random.FRandRange(75.0, 100.0);
					const double Gravity = Fire.bIncendiary ? 15.0 : 35.0;
					const double Size = 2.0 * 25.0 * SourceUnit * FMath::Lerp(0.6, Fire.bIncendiary ? 1.0 : 1.2, Phase);
					const FVector Center = Base + Normal * (SourceUnit * (Speed * T + 0.5 * Gravity * T * T));
					const double Fade = FMath::SmoothStep(0.0, Random.FRandRange(0.1, 0.15), Phase) * RadialFalloff(Phase, 0.5, 1.0);
					const int32 Seq = Random.RandRange(0, Fire.bIncendiary ? 5 : 3);
					const double Opacity = Alpha * Fade * Random.FRandRange(0.392157, 0.588235);
					Sprite(Flames, Seq, Phase, Center, Upright, FVector2D(Size), FLinearColor(15000, 14000, 12500, Opacity));
				});

			// *_snapshot_child_base uses the fire_filler snapshot, a 25-unit radius and a 3-unit ground offset.
			const double FloorLife = Layout.FRandRange(Fire.bIncendiary ? 0.25 : 1.0, Fire.bIncendiary ? 1.5 : 2.0);
			const double FloorPhase = FMath::Frac(LocalAge / FloorLife + Layout.FRand());
			const FQuat Floor = FRotationMatrix::MakeFromZ(Normal).ToQuat() * FQuat(FVector::UpVector, Yaw);
			Sprite(GroundFlame, Layout.RandRange(0, 2), FloorPhase, Base + Normal * (3.0 * SourceUnit), Floor,
				FVector2D(50.0 * SourceUnit), FLinearColor(9800, 8800, 6800, Life * RadialFalloff(Age, 5.0, 8.0)));

			if (bDistant)
			{
				continue;
			}
			if (Patch == 0 && !FireGas.Sequences.IsEmpty())
			{
				// flame03a emits 6/s for molotov and 10/s for incendiary from the center control point.
				Emit(3, Fire.bIncendiary ? 10.0 : 6.0, 0.75, 1.35, 8.0, 9.0,
					[&](FRandomStream& Random, double T, double Phase, double Alpha)
					{
						const double X = Random.FRandRange(-10.0, 10.0);
						const double Y = Random.FRandRange(-10.0, 10.0);
						const double Size = 2.0 * SourceUnit * Random.FRandRange(28.0, 45.0) * FMath::Lerp(0.8, 1.25, Phase);
						const FVector Local(X, Y, 75.0 * T * T);
						const double Fade = FMath::SmoothStep(0.0, 0.1, Phase) * RadialFalloff(Phase, 0.5, 1.0);
						Sprite(FireGas, Random.RandRange(0, 7), Phase, Base + SourceUnit * Local, Upright, FVector2D(Size),
							FLinearColor(14000, 9600, 4900, Alpha * Fade * FMath::Min(1.0, LocalAge)));
					});
			}
			if (Patch > 0) // No recorded fire_outline points; use the radial probes as perimeter samples.
			{
				Emit(1, 2.0, 0.5, 1.5, Fire.End - Fire.Start, Fire.End - Fire.Start + 0.001,
					[&](FRandomStream& Random, double T, double Phase, double Alpha)
					{
						const double Height = SourceUnit * (Random.FRandRange(75.0, 150.0) * T + 10.0 * T * T);
						const double Length = FMath::Min(Height, 80.0 * SourceUnit);
						const double Width = FMath::Min(Length, 40.0 * SourceUnit * FMath::Lerp(0.5, 1.0, Phase));
						const double Fade = FMath::SmoothStep(0.0, 0.075, Phase) * RadialFalloff(Phase, 0.85, 1.0);
						Sprite(Edge, Random.RandRange(0, 3), Phase, Base + Normal * (Height - 0.5 * Length),
							FRotationMatrix::MakeFromZY(ToCamera, Normal).ToQuat(), FVector2D(Width, Length),
							FLinearColor(14500, Fire.bIncendiary ? 12700 : 7200, 3100, Alpha * Fade));
					});
			}
			if (Patch % 2 == 0)
			{
				// Molotov fancy plume and incendiary filler replicator use different sheets and fade windows.
				Emit(2, 1.0, 1.0, 1.1, Fire.bIncendiary ? 6.0 : 5.0, Fire.bIncendiary ? 7.0 : 6.0,
					[&](FRandomStream& Random, double T, double Phase, double Alpha)
					{
						const double Rise = SourceUnit * (Random.FRandRange(75.0, 150.0) * T + 37.5 * T * T);
						const double Size = 50.0 * SourceUnit * FMath::Lerp(0.5, 1.0, Phase);
						const double Fade = FMath::SmoothStep(0.0, 0.1, Phase) * RadialFalloff(Phase, 0.85, 1.0);
						const FSourceFlipbook& Fill = Fire.bIncendiary ? IncendiarySparks : MolotovFill;
						Sprite(Fill, Random.RandRange(0, Fire.bIncendiary ? 3 : 2), Phase, Base + Normal * Rise,
							Upright, FVector2D(Size), FLinearColor(14000, 9600, 4900, Alpha * Fade * 0.5));
					});
			}
		}
		if (!bDistant)
		{
			DrawFlashLight(Fire.Ground[0].Position + FVector(0, 0, 48), static_cast<float>(1600.0 * Life));
		}
	}
	for (int32 Slot = Drawn; Slot < NativeFireComponents.Num(); ++Slot)
	{
		if (NativeFireIndices[Slot] != INDEX_NONE)
		{
			NativeFireComponents[Slot]->SetVisibility(false);
			NativeFireComponents[Slot]->DeactivateImmediate();
			NativeFireIndices[Slot] = INDEX_NONE;
		}
	}
}

void AC2UCombatEffects::DrawTracer(const FTracerEvent& Event, double TimeSeconds)
{
	const double StartTime = FMath::Max(Event.FireTime, Event.Time - TracerMaxTravelTime);
	if (TimeSeconds < StartTime || TimeSeconds >= Event.Time + TracerAfterglow)
	{
		return;
	}

	const FVector Segment = Event.Impact - Event.Muzzle;
	const double Distance = Segment.Size();
	const FVector Direction = Segment / Distance;
	const double TravelTime = Event.Time - StartTime;
	const double HeadDistance = TravelTime > UE_SMALL_NUMBER
		? FMath::Clamp((TimeSeconds - StartTime) / TravelTime, 0.0, 1.0) * Distance : Distance;
	const double Fade = 1.0 - FMath::Max(0.0, TimeSeconds - Event.Time) / TracerAfterglow;
	// Impacts recorded on the fire tick get only the short afterglow at the endpoint.
	const double StreakLength = FMath::Min(Distance, 135.0);
	const double TailDistance = FMath::Max(0.0, HeadDistance - StreakLength * Fade);
	const double VisibleLength = HeadDistance - TailDistance;
	if (VisibleLength <= UE_SMALL_NUMBER)
	{
		return;
	}
	const FVector Midpoint = Event.Muzzle + Direction * ((HeadDistance + TailDistance) * 0.5);
	const double Width = FRandomStream(Event.Seed).FRandRange(2.0, 2.8) * (0.5 + 0.5 * Fade);
	DrawCrossedSprite(ESprite::Streak, Midpoint, FRotationMatrix::MakeFromX(Direction).ToQuat(), FVector2D(VisibleLength, Width),
		FLinearColor(21000.0f * Fade, 12900.0f * Fade, 5100.0f * Fade, Fade));
}

void AC2UCombatEffects::DrawImpact(const FEffectEvent& Event, double Age)
{
	if (!bTriedConcreteImpactDust)
	{
		bTriedConcreteImpactDust = true;
		ConcreteImpactDust = LoadFlipbook(TEXT("materials/particle/smoke/smokeburst/smokeloop_i_0_sc.mks"),
			TEXT("materials/particle/smoke/smokeburst/smokeloop_i_0_sc.vtex_c"));
	}
	const FQuat Surface = FRotationMatrix::MakeFromZ(Event.Direction).ToQuat();
	FRandomStream Random(Event.Seed);
	// impact_concrete_child_smoke: CP6 controls count. The replay lacks that value, so use three puffs.
	for (int32 Puff = 0; Puff < ImpactPuffsPerHit; ++Puff)
	{
		const double Life = Random.FRandRange(0.75, 1.5);
		const FVector LocalVelocity(Random.FRandRange(-65.0, 65.0), Random.FRandRange(-65.0, 65.0), Random.FRandRange(50.0, 125.0));
		const FVector Start = Event.Position + Event.Direction * 1.5;
		const FVector Position = Start + Surface.RotateVector(LocalVelocity) * SourceUnit * (1.0 - FMath::Exp(-4.0 * Age)) / 4.0;
		const float Alpha = Random.FRandRange(0.156863f, 0.627451f) * RadialFalloff(Age / Life, 0.03, 1.0);
		const double Radius = SourceUnit * FMath::Lerp(3.0, 6.0, (Life - 0.75) / 0.75) * (1.0 + Age * 1.6) * 1.2;
		const FQuat Roll(FVector::UpVector, Random.FRandRange(0.0, UE_DOUBLE_TWO_PI));
		const float Color = Random.FRandRange(0.f, 1.f);
		// Source sprite overbright is 1.4. Use the unlit sprite path to approximate its lighting.
		FLinearColor Tint = FMath::Lerp(FLinearColor(FColor(169, 177, 182)), FLinearColor(FColor(205, 209, 213)), Color) * 1.4f;
		Tint.A = Alpha;
		if (Age < Life)
		{
			if (UTexture2D* Texture = SampleFlipbook(ConcreteImpactDust, 0, Age / Life, false))
			{
				const FVector Facing = LastVisualCamera ? UnitDirection(*LastVisualCamera - Position, Event.Direction) : Event.Direction;
				const FQuat Billboard = FRotationMatrix::MakeFromZ(Facing).ToQuat();
				DrawPooledTextureSprite(Texture, Position, Billboard * Roll, FVector2D(2.0 * Radius), Tint,
					ImpactDustSprites, UsedImpactDustSprites, GlowingSpriteMaterial, MaxActiveImpacts * ImpactPuffsPerHit, false, ImpactDustTag);
			}
		}
	}
}

void AC2UCombatEffects::DrawWallMark(const FEffectEvent& Event, double Age)
{
	if (!bTriedConcreteBulletHoles)
	{
		bTriedConcreteBulletHoles = true;
		constexpr const TCHAR* Names[] = {
			TEXT("bullethole_concrete_1_color_psd_5d8baebd"), TEXT("bullethole_concrete_2_color_psd_88f01191"),
			TEXT("bullethole_concrete_3_color_psd_7a183c58"), TEXT("bullethole_concrete_4_color_psd_3f340bf4"),
			TEXT("bullethole_concrete_5_color_psd_8749f561")
		};
		for (const TCHAR* Name : Names)
		{
			const FString Base = FString(TEXT("materials/decals/concrete/")) + Name;
			const FString Path = C2U::LoadReplayVisualAsset(*(Base + TEXT(".png")), *(Base + TEXT(".vtex_c")));
			if (!Path.IsEmpty())
			{
				if (UTexture2D* Texture = FImageUtils::ImportFileAsTexture2D(Path))
				{
					ConcreteBulletHoles.Add(Texture);
				}
			}
		}
	}
	if (ConcreteBulletHoles.IsEmpty()) { return; }
	FRandomStream Random(Event.Seed);
	const int32 Variant = Random.RandRange(0, ConcreteBulletHoles.Num() - 1);
	const FQuat Surface = FRotationMatrix::MakeFromZ(Event.Direction).ToQuat();
	const FQuat Roll(FVector::UpVector, Random.FRandRange(0.0, UE_DOUBLE_TWO_PI));
	const float Fade = RadialFalloff(Age, WallMarkLifetime - 3.0, WallMarkLifetime);
	// Bias the plane above the traced surface to limit z-fighting at shallow viewing angles.
	constexpr double WallMarkOffsetCm = 0.75;
	DrawPooledTextureSprite(ConcreteBulletHoles[Variant], Event.Position + Event.Direction * WallMarkOffsetCm, Surface * Roll,
		FVector2D(3.0 * SourceUnit), FLinearColor(1.f, 1.f, 1.f, Fade),
		WallMarkSprites, UsedWallMarkSprites, LitSpriteMaterial, MaxWallMarks, false, WallMarkTag);
}


void AC2UCombatEffects::DrawBloodSpray(const FBloodEvent& Event, double Age, const TOptional<FVector>& Camera)
{
	const double DistanceSq = Camera ? FVector::DistSquared(*Camera, Event.Position) : 0.0;
	if (Age >= SprayLifetime || DistanceSq > FMath::Square(6500.0))
	{
		return;
	}
	if (!bTriedBloodSprayVisual)
	{
		LoadBloodSprayVisual();
	}
	const bool bClose = DistanceSq <= FMath::Square(2000.0);
	// Replay supplies the direction toward the attacker; stock +X is the direction of impact.
	const FQuat Control = FRotationMatrix::MakeFromXZ(-Event.Direction, FVector::UpVector).ToQuat();
	struct FLayer
	{
		const FSourceFlipbook& Book;
		int32 Count, MinSequence, MaxSequence;
		double MinLife, MaxLife, MinAge, MaxAge, MinRadius, MaxRadius;
		FVector MinVelocity, MaxVelocity;
		double Lift, Gravity, Drag, StartScale, EndScale, ScaleStart, MinAlpha, MaxAlpha;
		FColor Tint;
		bool bTrail;
	};
	// The engine's impact-tier selection is not recorded. Use the low graph, not the unused low_vis_spray definition.
	constexpr int32 BloodCountMultiplier = 4;
	constexpr double BloodLinearScale = 1.587401051; // cube root of four: four times the volume
	constexpr double BloodDensityMultiplier = 4.0;
	const FLayer BloodLayers[] = {
		{BloodMist, bClose ? 4 : 2, 0, 2, 0.5, 1.0, 0.1, 0.125, 7.0, 8.0,
			FVector(-100, -50, -50), FVector(-50, 50, 50), 50.0, -50.0, 0.125, 0.25, 2.0, 0.0, 0.5, 1.0, FColor(97, 0, 0), false},
		{BloodTrail, 1, 1, 3, 0.5, 0.65, 0.0, 0.0, 16.0, 32.0,
			FVector(200, -50, 0), FVector(350, -50, 0), 25.0, 0.0, 0.0, 1.0, 1.0, 0.0, 1.0, 1.0, FColor(160, 0, 0), true},
		{BloodForward, bClose ? 2 : 0, 1, 3, 0.35, 0.75, 0.25, 0.5, 5.0, 8.0,
			FVector(150, -15, -15), FVector(250, 12, 15), 0.0, 0.0, 0.2, 0.1, 3.0, 0.3, 0.784314, 0.862745, FColor(154, 13, 13), false},
		{BloodScreen, bClose ? 1 : 0, 2, 3, 0.35, 0.5, 0.1, 0.125, 4.0, 8.0,
			FVector(250, 0, 0), FVector(450, 0, 0), 0.0, -450.0, 0.05, 0.25, 2.0, 0.0, 1.0, 1.0, FColor(178, 11, 11), true},
	};
	for (int32 LayerIndex = 0; LayerIndex < UE_ARRAY_COUNT(BloodLayers); ++LayerIndex)
	{
		const FLayer& L = BloodLayers[LayerIndex];
		FRandomStream Random(static_cast<int32>(HashCombineFast(GetTypeHash(Event.Seed), GetTypeHash(LayerIndex))));
		for (int32 Index = 0; Index < L.Count * BloodCountMultiplier; ++Index)
		{
			const double Lifetime = Random.FRandRange(L.MinLife, L.MaxLife);
			const double T = Age + Random.FRandRange(L.MinAge, L.MaxAge);
			const double Radius = SourceUnit * BloodLinearScale * Random.FRandRange(L.MinRadius, L.MaxRadius);
			const double Offset = SourceUnit * BloodLinearScale * Random.FRandRange(0.0, 2.0);
			const FVector Start = Event.Position + Random.VRand() * Offset;
			const int32 Sequence = Random.RandRange(L.MinSequence, L.MaxSequence);
			const double Roll = Random.FRandRange(0.0, 2.0 * UE_DOUBLE_PI);
			const double Opacity = Random.FRandRange(L.MinAlpha, L.MaxAlpha);
			const double VX = Random.FRandRange(L.MinVelocity.X, L.MaxVelocity.X);
			const double VY = Random.FRandRange(L.MinVelocity.Y, L.MaxVelocity.Y);
			const double VZ = Random.FRandRange(L.MinVelocity.Z, L.MaxVelocity.Z);
			if (T >= Lifetime)
			{
				continue;
			}
			const FVector Velocity = SourceUnit * (Control.RotateVector(FVector(VX, VY, VZ)) + FVector::UpVector * L.Lift);
			const FVector Acceleration = FVector::UpVector * (SourceUnit * L.Gravity);
			// Analytic approximation of drag avoids stateful integration during seeks.
			const auto PositionAt = [&](double Time)
			{
				const double Travel = L.Drag > 0.0 ? (1.0 - FMath::Exp(-L.Drag * Time)) / L.Drag : Time;
				return Start + BloodLinearScale * (Velocity * Travel + 0.5 * Acceleration * Time * Time);
			};
			FVector P = PositionAt(Age);
			if (Event.Ground && FVector::DotProduct(P - *Event.Ground, Event.GroundNormal) <= 0.1)
			{
				continue;
			}
			const double Phase = T / Lifetime;
			const double Size = 2.0 * Radius * FMath::Lerp(L.StartScale, L.EndScale,
				FMath::Clamp((Phase - L.ScaleStart) / (1.0 - L.ScaleStart), 0.0, 1.0));
			const FVector ToCamera = Camera ? UnitDirection(*Camera - P, Event.Direction) : Event.Direction;
			FVector2D Extent(Size);
			FQuat Facing = FRotationMatrix::MakeFromZY(ToCamera, FVector::UpVector).ToQuat() * FQuat(FVector::UpVector, Roll);
			if (L.bTrail)
			{
				const FVector Span = P - PositionAt(FMath::Max(0.0, Age - 0.12));
				const double Length = FMath::Max(Size, FMath::Min(Span.Size(), 500.0 * SourceUnit));
				Facing = FRotationMatrix::MakeFromZY(ToCamera, UnitDirection(Span, Event.Direction)).ToQuat();
				P -= Facing.GetAxisY() * (0.5 * Span.Size());
				Extent.Y = Length;
			}
			FLinearColor Color = FLinearColor::FromSRGBColor(L.Tint);
			Color.A = static_cast<float>(1.0 - FMath::Pow(1.0 - FMath::Clamp(Opacity * (1.0 - Phase), 0.0, 1.0), BloodDensityMultiplier));
			if (UTexture2D* Texture = SampleFlipbook(L.Book, Sequence, Phase, false))
			{
				DrawTextureSprite(Texture, false, P, Facing, Extent, Color);
			}
			else
			{
				DrawSprite(ESprite::BloodMist, P, Facing, Extent, FLinearColor(1.0f, 1.0f, 1.0f, Color.A));
			}
		}
	}
}

void AC2UCombatEffects::DrawBloodPool(const FBloodEvent& Event, double Age)
{
	if (!Event.Ground.IsSet())
	{
		return;
	}
	const double Spread = FMath::SmoothStep(PoolDelay, PoolDelay + 1.1, Age);
	const float Fade = RadialFalloff(Age, PoolLifetime - 2.5, PoolLifetime);
	FRandomStream Random(Event.Seed);
	const FQuat Surface = FRotationMatrix::MakeFromZ(Event.GroundNormal).ToQuat();
	const FQuat Roll(FVector::UpVector, Random.FRandRange(0.0, 2.0 * UE_DOUBLE_PI));
	const double Width = Random.FRandRange(21.0, 33.0) * (0.55 + 0.45 * Spread);
	DrawSprite(ESprite::BloodStain, Event.Ground.GetValue() + Event.GroundNormal * 0.14, Surface * Roll,
		FVector2D(Width, Width * 0.79), FLinearColor(1.0f, 1.0f, 1.0f, Fade * (0.40 + Spread * 0.52)));
}

UStaticMeshComponent* AC2UCombatEffects::AcquireMesh(TArray<TObjectPtr<UStaticMeshComponent>>& Pool, int32& Used,
	UStaticMesh* Mesh, UMaterialInterface* Material, int32 Limit, bool bFirstPerson, FName Tag)
{
	if (!Mesh || !Material || Used >= Limit)
	{
		return nullptr;
	}
	if (Used == Pool.Num())
	{
		UStaticMeshComponent* Shape = NewObject<UStaticMeshComponent>(this);
		Shape->SetupAttachment(RootComponent);
		Shape->SetAbsolute(true, true, true);
		Shape->SetMobility(EComponentMobility::Movable);
		Shape->SetStaticMesh(Mesh);
		Shape->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		Shape->SetGenerateOverlapEvents(false);
		Shape->SetCanEverAffectNavigation(false);
		Shape->SetCastShadow(false);
		Shape->SetAffectDynamicIndirectLighting(false);
		Shape->SetVisibleInRayTracing(false);
		Shape->SetReceivesDecals(false);
		if (!Tag.IsNone())
		{
			Shape->ComponentTags.Add(Tag);
		}
		if (bFirstPerson)
		{
			Shape->SetFirstPersonPrimitiveType(EFirstPersonPrimitiveType::FirstPerson);
		}
		Shape->SetVisibility(false);
		Shape->SetMaterial(0, UMaterialInstanceDynamic::Create(Material, Shape));
		Shape->RegisterComponent();
		Pool.Add(Shape);
	}
	return Pool[Used++];
}

void AC2UCombatEffects::DrawDroplet(const FVector& Position, const FQuat& Rotation, const FVector& SizeCm, const FLinearColor& Color)
{
	if (UStaticMeshComponent* Shape = AcquireMesh(LitShapes, UsedLitShapes, SphereMesh, LitMaterial, MaxDroplets))
	{
		UMaterialInstanceDynamic* MID = CastChecked<UMaterialInstanceDynamic>(Shape->GetMaterial(0));
		MID->SetScalarParameterValue(RoughnessParameter, 0.37f);
		MID->SetVectorParameterValue(ColorParameter, Color);
		Shape->SetWorldTransform(FTransform(Rotation, Position, SizeCm / BasicShapeSizeCm), false, nullptr, ETeleportType::TeleportPhysics);
		Shape->ResetSceneVelocity();
		Shape->SetVisibility(true);
	}
}

void AC2UCombatEffects::DrawCrossedSprite(ESprite Sprite, const FVector& Position, const FQuat& Rotation,
	const FVector2D& SizeCm, const FLinearColor& Color)
{
	DrawSprite(Sprite, Position, Rotation, SizeCm, Color);
	DrawSprite(Sprite, Position, Rotation * FQuat(FVector::ForwardVector, UE_DOUBLE_HALF_PI), SizeCm, Color);
}

void AC2UCombatEffects::DrawSprite(ESprite Sprite, const FVector& Position, const FQuat& Rotation,
	const FVector2D& SizeCm, const FLinearColor& Color)
{
	if (Color.A <= 0.002f)
	{
		return;
	}
	const bool bGlow = Sprite == ESprite::Flame || Sprite == ESprite::GroundFire || Sprite == ESprite::Streak;
	if (SpriteTextures.IsEmpty())
	{
		BuildSpriteTextures();
	}
	DrawTextureSprite(SpriteTextures[static_cast<int32>(Sprite)], bGlow, Position, Rotation, SizeCm, Color);
}

void AC2UCombatEffects::DrawTextureSprite(UTexture2D* Texture, bool bGlow, const FVector& Position, const FQuat& Rotation,
	const FVector2D& SizeCm, const FLinearColor& Color)
{
	TArray<TObjectPtr<UStaticMeshComponent>>& Pool = bDrawFirstPerson
		? (bGlow ? PovGlowSprites : PovVaporSprites) : (bGlow ? GlowSprites : SurfaceSprites);
	int32& Used = bDrawFirstPerson
		? (bGlow ? UsedPovGlowSprites : UsedPovVaporSprites) : (bGlow ? UsedGlowSprites : UsedSurfaceSprites);
	const int32 Limit = bDrawFirstPerson ? (bGlow ? MaxPovGlow : MaxPovVapor) : (bGlow ? MaxWorldGlow : MaxWorldSurface);
	DrawPooledTextureSprite(Texture, Position, Rotation, SizeCm, Color, Pool, Used,
		bGlow ? GlowingSpriteMaterial.Get() : LitSpriteMaterial.Get(), Limit, bDrawFirstPerson);
}

void AC2UCombatEffects::DrawPooledTextureSprite(UTexture2D* Texture, const FVector& Position, const FQuat& Rotation,
	const FVector2D& SizeCm, const FLinearColor& Color, TArray<TObjectPtr<UStaticMeshComponent>>& Pool,
	int32& Used, UMaterialInterface* Material, int32 Limit, bool bFirstPerson, FName Tag)
{
	if (!Texture || Color.A <= 0.002f)
	{
		return;
	}
	if (UStaticMeshComponent* Shape = AcquireMesh(Pool, Used, PlaneMesh, Material, Limit, bFirstPerson, Tag))
	{
		UMaterialInstanceDynamic* MID = CastChecked<UMaterialInstanceDynamic>(Shape->GetMaterial(0));
		MID->SetTextureParameterValue(BaseColorTexture, Texture);
		MID->SetVectorParameterValue(BaseColorFactor, Color);
		Shape->SetWorldTransform(FTransform(Rotation, Position, FVector(SizeCm.X / BasicShapeSizeCm, SizeCm.Y / BasicShapeSizeCm, 1.0)),
			false, nullptr, ETeleportType::TeleportPhysics);
		Shape->ResetSceneVelocity();
		Shape->SetVisibility(true);
	}
}

void AC2UCombatEffects::DrawFlashLight(const FVector& Position, float Intensity)
{
	if (UsedFlashLights >= MaxFlashLights)
	{
		return;
	}
	if (UsedFlashLights == FlashLights.Num())
	{
		UPointLightComponent* Light = NewObject<UPointLightComponent>(this);
		Light->SetupAttachment(RootComponent);
		Light->SetAbsolute(true, true, true);
		Light->SetMobility(EComponentMobility::Movable);
		Light->SetCastShadows(false);
		Light->SetIntensityUnits(ELightUnits::Lumens);
		Light->SetAttenuationRadius(500.0f);
		Light->SetSourceRadius(4.0f);
		Light->SetLightColor(FLinearColor(1.0f, 0.62f, 0.28f), false);
		Light->SetVolumetricScatteringIntensity(0.6f);
		Light->IndirectLightingIntensity = 1.0f;
		Light->SetVisibility(false);
		Light->RegisterComponent();
		FlashLights.Add(Light);
	}
	UPointLightComponent* Light = FlashLights[UsedFlashLights++];
	Light->SetWorldLocation(Position);
	Light->SetIntensity(Intensity);
	Light->SetVisibility(true);
}

void AC2UCombatEffects::HideUnusedComponents(int32 PreviousLitShapes, int32 PreviousGlowSprites, int32 PreviousSurfaceSprites,
	int32 PreviousImpactDustSprites, int32 PreviousWallMarkSprites, int32 PreviousPovGlowSprites,
	int32 PreviousPovVaporSprites, int32 PreviousFlashLights)
{
	for (int32 Index = UsedLitShapes; Index < PreviousLitShapes; ++Index)
	{
		LitShapes[Index]->SetVisibility(false);
	}
	for (int32 Index = UsedGlowSprites; Index < PreviousGlowSprites; ++Index)
	{
		GlowSprites[Index]->SetVisibility(false);
	}
	for (int32 Index = UsedSurfaceSprites; Index < PreviousSurfaceSprites; ++Index)
	{
		SurfaceSprites[Index]->SetVisibility(false);
	}
	for (int32 Index = UsedImpactDustSprites; Index < PreviousImpactDustSprites; ++Index)
	{
		ImpactDustSprites[Index]->SetVisibility(false);
	}
	for (int32 Index = UsedWallMarkSprites; Index < PreviousWallMarkSprites; ++Index)
	{
		WallMarkSprites[Index]->SetVisibility(false);
	}
	for (int32 Index = UsedPovGlowSprites; Index < PreviousPovGlowSprites; ++Index)
	{
		PovGlowSprites[Index]->SetVisibility(false);
	}
	for (int32 Index = UsedPovVaporSprites; Index < PreviousPovVaporSprites; ++Index)
	{
		PovVaporSprites[Index]->SetVisibility(false);
	}
	for (int32 Index = UsedFlashLights; Index < PreviousFlashLights; ++Index)
	{
		FlashLights[Index]->SetVisibility(false);
	}
}
