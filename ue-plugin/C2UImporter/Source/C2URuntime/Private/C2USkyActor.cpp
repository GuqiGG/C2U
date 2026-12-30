#include "C2USkyActor.h"

#include "C2UStormRain.h"
#include "C2USolar.h"
#include "C2UMapActor.h"
#include "Camera/PlayerCameraManager.h"
#include "CollisionQueryParams.h"
#include "Components/PrimitiveComponent.h"
#include "Engine/Texture2D.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/PlayerController.h"
#include "PrimitiveSceneProxy.h"
#include "PrimitiveViewRelevance.h"
#include "RenderingThread.h"
#include "SceneInterface.h"
#include "SceneView.h"
#include "UObject/ConstructorHelpers.h"
#include "Components/DirectionalLightComponent.h"
#include "Components/ExponentialHeightFogComponent.h"
#include "Components/PostProcessComponent.h"
#include "Components/SkyAtmosphereComponent.h"
#include "Components/SkyLightComponent.h"
#include "Components/VolumetricCloudComponent.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"

namespace
{
	// The engine's cloud material exposes these (m_SimpleVolumetricCloud).
	const FName CloudCoverageParam(TEXT("Cloud_GlobalCoverage"));
	const FName CloudDensityParam(TEXT("Cloud_GlobalDensity"));
	const FName CloudAlbedoParam(TEXT("Cloud_AlbedoColor"));

	constexpr float SunsetCutoffDeg = -4.f;
	constexpr float StormSunTransmission = 0.12f;
	constexpr float StormMoonTransmission = 0.55f;
	// Storms are night rain: the sun well below astronomical twilight, only lamps and the overcast night sky.
	constexpr double StormTwilightElevationDeg = -18.0;

	float FindStormTwilightTime(float Latitude, int32 DayOfYear)
	{
		// Find the start of full night (evening astronomical twilight) for the location and season.
		double Low = 12.0;
		double High = 24.0;
		if (C2U::ComputeSunPosition(Latitude, DayOfYear, Low).ElevationDeg <= StormTwilightElevationDeg
			|| C2U::ComputeSunPosition(Latitude, DayOfYear, High).ElevationDeg >= StormTwilightElevationDeg)
		{
			return 22.5f; // No evening crossing (e.g. polar day or polar night).
		}
		for (int32 Pass = 0; Pass < 16; ++Pass)
		{
			const double Mid = 0.5 * (Low + High);
			if (C2U::ComputeSunPosition(Latitude, DayOfYear, Mid).ElevationDeg > StormTwilightElevationDeg)
			{
				Low = Mid;
			}
			else
			{
				High = Mid;
			}
		}
		return static_cast<float>(High);
	}
}

AC2USkyActor::AC2USkyActor()
{
	PrimaryActorTick.bCanEverTick = true;
	PrimaryActorTick.bStartWithTickEnabled = true;
	PrimaryActorTick.TickGroup = TG_PostUpdateWork; // after the active playback camera updates

	RootComponent = CreateDefaultSubobject<USceneComponent>(TEXT("Root"));
	RootComponent->SetMobility(EComponentMobility::Movable);

	Sun = CreateDefaultSubobject<UDirectionalLightComponent>(TEXT("Sun"));
	Sun->SetupAttachment(RootComponent);
	Sun->SetMobility(EComponentMobility::Movable);
	Sun->bAtmosphereSunLight = true;
	Sun->AtmosphereSunLightIndex = 0;
	Sun->bCastCloudShadows = true;
	Sun->SetCastShadows(true);
	Sun->LightSourceAngle = 0.5357f; // real angular diameter of the sun: soft, realistic shadow edges
	Sun->SetUseTemperature(false);    // colour comes from the atmosphere

	Moon = CreateDefaultSubobject<UDirectionalLightComponent>(TEXT("Moon"));
	Moon->SetupAttachment(RootComponent);
	Moon->SetMobility(EComponentMobility::Movable);
	Moon->bAtmosphereSunLight = true;
	Moon->AtmosphereSunLightIndex = 1;
	Moon->bCastCloudShadows = true;
	Moon->SetCastShadows(true);
	Moon->LightSourceAngle = 0.5f;
	Moon->SetLightColor(FLinearColor(0.75f, 0.85f, 1.0f)); // moonlight reads slightly blue to the eye

	Atmosphere = CreateDefaultSubobject<USkyAtmosphereComponent>(TEXT("Atmosphere"));
	Atmosphere->SetupAttachment(RootComponent);

	SkyLight = CreateDefaultSubobject<USkyLightComponent>(TEXT("SkyLight"));
	SkyLight->SetupAttachment(RootComponent);
	SkyLight->SetMobility(EComponentMobility::Movable);
	SkyLight->bRealTimeCapture = true; // follows the sky, clouds and time of day
	SkyLight->SourceType = SLS_CapturedScene;

	Clouds = CreateDefaultSubobject<UVolumetricCloudComponent>(TEXT("Clouds"));
	Clouds->SetupAttachment(RootComponent);

	Fog = CreateDefaultSubobject<UExponentialHeightFogComponent>(TEXT("Fog"));
	Fog->SetupAttachment(RootComponent);

	PostProcess = CreateDefaultSubobject<UPostProcessComponent>(TEXT("PostProcess"));
	PostProcess->SetupAttachment(RootComponent);
	PostProcess->bUnbound = true;

	StormRain = CreateDefaultSubobject<UC2UStormRainComponent>(TEXT("StormRain"));
	StormRain->SetupAttachment(RootComponent);
}

void AC2USkyActor::OnConstruction(const FTransform& Transform)
{
	Super::OnConstruction(Transform);
	UpdateSky();
}

void AC2USkyActor::BeginPlay()
{
	Super::BeginPlay();
	UpdateSky();
}

#if WITH_EDITOR
void AC2USkyActor::PostEditChangeProperty(FPropertyChangedEvent& Event)
{
	Super::PostEditChangeProperty(Event);
	UpdateSky();
}
#endif

void AC2USkyActor::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	if (TimeSpeed != 0.f)
	{
		SetTimeOfDay(TimeOfDay + DeltaSeconds * TimeSpeed);
	}
	if (bStormEnabled && GetWorld())
	{
		if (APlayerController* PC = GetWorld()->GetFirstPlayerController(); PC && PC->PlayerCameraManager)
		{
			FVector Origin;
			FRotator Rotation;
			PC->GetPlayerViewPoint(Origin, Rotation);
			AdvanceStormForView(Origin, Rotation.Vector(), DeltaSeconds);
		}
	}
}

void AC2USkyActor::AdvanceStormForView(const FVector& Origin, const FVector& Forward, float DeltaSeconds)
{
	if (bStormEnabled && StormRain && GetNetMode() != NM_DedicatedServer)
	{
		StormRain->Advance(Origin, Forward, DeltaSeconds, FMath::SmoothStep(-6.f, 8.f, SunElevationDeg));
	}
}

void AC2USkyActor::SetStormEnabled(bool bEnabled)
{
	if (bStormEnabled != bEnabled)
	{
		if (bEnabled)
		{
			ClearWeatherTimeOfDay = TimeOfDay;
			TimeOfDay = FindStormTwilightTime(Latitude, DayOfYear);
		}
		else
		{
			TimeOfDay = ClearWeatherTimeOfDay;
		}
		bStormEnabled = bEnabled;
		UpdateSky();
	}
}

void AC2USkyActor::SetTimeOfDay(float Hours)
{
	TimeOfDay = FMath::Fmod(Hours, 24.f);
	if (TimeOfDay < 0.f)
	{
		TimeOfDay += 24.f;
	}
	UpdateSky();
}

FRotator AC2USkyActor::LightRotation(double ElevationDeg, double AzimuthDeg) const
{
	// UE yaw grows clockwise seen from above, like a compass bearing, so the body sits
	// at yaw NorthYaw + Azimuth. The light travels from it towards the ground.
	return FRotator(-ElevationDeg, NorthYaw + AzimuthDeg + 180.0, 0.0);
}

void AC2USkyActor::UpdateSky()
{
	if (!Sun)
	{
		return;
	}

	// --- Sun and moon ---
	const C2U::FSkyPosition SunPos = C2U::ComputeSunPosition(Latitude, DayOfYear, TimeOfDay);
	const C2U::FSkyPosition MoonPos = C2U::ComputeMoonPosition(Latitude, DayOfYear, TimeOfDay);
	SunElevationDeg = static_cast<float>(SunPos.ElevationDeg);
	SunAzimuthDeg = static_cast<float>(SunPos.AzimuthDeg);

	if (UWorld* World = GetWorld())
	{
		for (TActorIterator<AC2UMapActor> Map(World); Map; ++Map)
		{
			Map->SetFixtureSunElevation(SunElevationDeg, bStormEnabled);
		}
	}

	Sun->SetWorldRotation(LightRotation(SunPos.ElevationDeg, SunPos.AzimuthDeg));
	const float Daylight = FMath::SmoothStep(-6.f, 8.f, SunElevationDeg);
	const float SkyDaylight = FMath::SmoothStep(-16.f, 1.f, SunElevationDeg);
	const float SkyBrightness = FMath::Lerp(0.06f, 1.f, SkyDaylight);
	Atmosphere->SetSkyAndAerialPerspectiveLuminanceFactor(FLinearColor(SkyBrightness, SkyBrightness, SkyBrightness));
	// Keep visible twilight in the atmosphere while limiting the diffuse fill and reflections
	// from that capture under the night exposure range.
	const float SkyLightDaylight = FMath::SmoothStep(-8.f, 8.f, SunElevationDeg);
	SkyLight->SetIntensity(FMath::Lerp(0.05f, 1.f, SkyLightDaylight));
	const float StormNight = bStormEnabled ? 1.f - Daylight : 0.f;
	// Reuse the night light as broad sky fill when clouds hide the moon and sun.
	const float StormFillLux = 0.12f * StormNight;
	const bool bStormFill = StormFillLux > UE_SMALL_NUMBER;
	const double NightLightElevation = bStormFill ? FMath::Max(MoonPos.ElevationDeg, 30.0) : MoonPos.ElevationDeg;
	Moon->SetWorldRotation(LightRotation(NightLightElevation, MoonPos.AzimuthDeg));

	// Direct light below the horizon must not light surfaces from underneath.
	const bool bSunUp = SunPos.ElevationDeg > SunsetCutoffDeg;
	const bool bMoonUp = !bSunUp && MoonPos.ElevationDeg > SunsetCutoffDeg;
	Sun->SetIntensity(bSunUp ? SunIlluminanceLux * (bStormEnabled ? StormSunTransmission : 1.f) : 0.f);
	Sun->SetVisibility(bSunUp);
	// The overcast light already includes the cloud layer's transmission. Avoid
	// tracing a second cloud shadow over that light and blacking out the ground.
	if (Sun->bCastCloudShadows == bStormEnabled)
	{
		Sun->bCastCloudShadows = !bStormEnabled;
		Sun->SetLightSourceAngle(bStormEnabled ? 6.f : 0.5357f);
		Sun->MarkRenderStateDirty();
	}
	const float MoonLux = bMoonUp ? MoonIlluminanceLux * (bStormEnabled ? StormMoonTransmission : 1.f) : 0.f;
	Moon->SetIntensity(FMath::Max(MoonLux, StormFillLux));
	Moon->SetVisibility(bMoonUp || bStormFill);
	Moon->SetLightSourceAngle(bStormFill ? 14.f : 0.5f);
	if (Moon->bCastCloudShadows == bStormFill)
	{
		Moon->bCastCloudShadows = !bStormFill;
		Moon->MarkRenderStateDirty();
	}

	// --- Clouds ---
	const bool bShowClouds = bClouds || bStormEnabled;
	Clouds->SetVisibility(bShowClouds);
	Clouds->SetLayerBottomAltitude(bStormEnabled ? 0.75f : CloudBottomKm);
	Clouds->SetLayerHeight(bStormEnabled ? 3.8f : CloudThicknessKm);
	if (bShowClouds)
	{
		UMaterialInterface* Base = Clouds->Material.LoadSynchronous();
		if (Base == CloudMaterial || Base == StormCloudMaterial)
		{
			if (const UMaterialInstanceDynamic* Active = Cast<UMaterialInstanceDynamic>(Base))
			{
				Base = Active->Parent;
			}
		}
		UMaterialInstanceDynamic* Active = nullptr;
		if (Base && bStormEnabled)
		{
			if (!StormCloudMaterial || StormCloudMaterial->Parent != Base)
			{
				StormCloudMaterial = UMaterialInstanceDynamic::Create(Base, this);
				StormCloudMaterial->SetScalarParameterValue(CloudCoverageParam, 1.f);
				StormCloudMaterial->SetScalarParameterValue(CloudDensityParam, 3.f);
				StormCloudMaterial->SetVectorParameterValue(CloudAlbedoParam, FLinearColor(0.25f, 0.29f, 0.34f));
			}
			Active = StormCloudMaterial;
		}
		else if (Base && CloudCoverage >= 0.f)
		{
			if (!CloudMaterial || CloudMaterial->Parent != Base)
			{
				CloudMaterial = UMaterialInstanceDynamic::Create(Base, this);
			}
			CloudMaterial->SetScalarParameterValue(CloudCoverageParam, CloudCoverage);
			Active = CloudMaterial;
		}
		Clouds->SetMaterial(Active ? static_cast<UMaterialInterface*>(Active) : Base);
	}
	else if (StormCloudMaterial && Clouds->Material.Get() == StormCloudMaterial)
	{
		Clouds->SetMaterial(StormCloudMaterial->Parent);
	}
	if (StormRain)
	{
		StormRain->SetVisibility(bStormEnabled);
		if (!bStormEnabled)
		{
			StormRain->ResetRain();
		}
	}

	// --- Fog: light ground haze; the atmosphere does the distance colouring ---
	Fog->SetFogDensity(bStormEnabled ? FMath::Max(FogDensity, 0.014f) : FogDensity);
	Fog->SetFogHeightFalloff(0.2f);
	Fog->SetVolumetricFog(bVolumetricFog);
	Fog->SetVolumetricFogScatteringDistribution(0.3f); // mild forward scattering: shafts without a white-out into the sun
	Fog->SetVolumetricFogExtinctionScale(bStormEnabled ? 1.2f : 1.f);

	// --- Exposure: physical units, adapts between bright day and moonlit night ---
	FPostProcessSettings& PP = PostProcess->Settings;
	// Short world-space radius for the SSAO path when Lumen is disabled.
	PP.bOverride_AmbientOcclusionIntensity = true;
	PP.AmbientOcclusionIntensity = 0.8f;
	PP.bOverride_AmbientOcclusionRadius = true;
	PP.AmbientOcclusionRadius = 38.f;
	PP.bOverride_AmbientOcclusionRadiusInWS = true;
	PP.AmbientOcclusionRadiusInWS = true;
	PP.bOverride_AutoExposureMethod = true;
	PP.AutoExposureMethod = EAutoExposureMethod::AEM_Histogram;
	// Keep daylight rain visibly darker after adaptation. A storm night must read as night:
	// the camera may not adapt as far as for a clear moonlit night (that turns the dark
	// streets into daylight); unlit ground stays dark and the lamps carry the picture.
	const float StormDaylight = bStormEnabled ? Daylight : 0.f;
	const FVector2D NightRange = bStormEnabled ? StormNightExposureEV100 : NightExposureEV100;
	const float DayShift = 1.15f * StormDaylight;
	PP.bOverride_AutoExposureMinBrightness = true;
	// Keep automatic adaptation around its established night range, and expose a direct EV adjustment.
	constexpr float ReferenceNightLift = 0.5f;
	const float NightMin = NightRange.X;
	const float NightMax = FMath::Max(NightRange.Y, NightMin + 1.f);
	const float NightBias = (FMath::Clamp(NightLift, 0.f, 1.f) - ReferenceNightLift) * 4.f * (1.f - Daylight);
	PP.AutoExposureMinBrightness = FMath::Lerp(NightMin, DayExposureEV100.X - DayShift, Daylight);
	PP.bOverride_AutoExposureMaxBrightness = true;
	PP.AutoExposureMaxBrightness = FMath::Lerp(NightMax, DayExposureEV100.Y - DayShift, Daylight);
	PP.bOverride_AutoExposureBias = true;
	PP.AutoExposureBias = ExposureCompensation - 0.55f * StormDaylight + NightBias;
	PP.bOverride_AutoExposureSpeedUp = true;
	PP.AutoExposureSpeedUp = 2.f;
	PP.bOverride_AutoExposureSpeedDown = true;
	PP.AutoExposureSpeedDown = 1.f;

	// --- Bloom: hot sources (muzzle flashes, lamps, glowing skin inlays) get a visible halo ---
	PP.bOverride_BloomMethod = true;
	PP.BloomMethod = EBloomMethod::BM_SOG;
	PP.bOverride_BloomIntensity = true;
	PP.BloomIntensity = 0.9f;
	PP.bOverride_BloomThreshold = true;
	PP.BloomThreshold = -1.f; // physically based: everything blooms in proportion to its brightness

	// --- Sky light ---
	if (SkyLight->bRealTimeCapture != bRealTimeSkyCapture)
	{
		SkyLight->bRealTimeCapture = bRealTimeSkyCapture;
		SkyLight->MarkRenderStateDirty();
	}
	if (!bRealTimeSkyCapture)
	{
		SkyLight->RecaptureSky(); // processed at the end of the next world tick
	}
}

void AC2USkyActor::SetRecordedMotionBlurScale(float Scale)
{
	FPostProcessSettings& PP = PostProcess->Settings;
	// Keep a 30 fps reference shutter, then increase strength with the export rate.
	PP.bOverride_MotionBlurTargetFPS = true;
	PP.MotionBlurTargetFPS = 30;
	PP.bOverride_MotionBlurAmount = true;
	PP.MotionBlurAmount = 0.5f * Scale;
	PP.bOverride_MotionBlurMax = true;
	PP.MotionBlurMax = 5.f * Scale;
}

void AC2USkyActor::SetClipExposureFilter(float Stops)
{
	FPostProcessSettings& PP = PostProcess->Settings;
	// Multiply scene color before tone mapping without changing eye adaptation.
	const float Gain = FMath::Exp2(Stops);
	PP.bOverride_ColorGain = Stops > 0.f;
	PP.ColorGain = FVector4(Gain, Gain, Gain, 1.0);
}

void AC2USkyActor::SetWetReflectionQuality(bool bEnabled)
{
	FPostProcessSettings& PP = PostProcess->Settings;
	PP.bOverride_ReflectionMethod = bEnabled;
	PP.ReflectionMethod = EReflectionMethod::Lumen;
	PP.bOverride_LumenReflectionQuality = bEnabled;
	PP.LumenReflectionQuality = 2.0f;
	// Trace reflected geometry beyond the current view instead of accepting screen-space hits.
	PP.bOverride_LumenReflectionsScreenTraces = bEnabled && IsRayTracingEnabled();
	PP.LumenReflectionsScreenTraces = false;
	PP.bOverride_LumenRayLightingMode = bEnabled;
	PP.LumenRayLightingMode = ELumenRayLightingModeOverride::HitLightingForReflections;
}

void AC2USkyActor::SetNightLift(float Lift)
{
	NightLift = FMath::Clamp(Lift, 0.f, 1.f);
	UpdateSky();
}
