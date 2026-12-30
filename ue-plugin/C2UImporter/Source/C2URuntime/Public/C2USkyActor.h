// C2U's own sky and time of day. The map's baked lighting is never used; this
// actor lights everything dynamically, so any time of day works:
//
//  - Sun and moon directional lights placed from latitude / day / time
//    (real solar geometry), with virtual shadow maps and cloud shadows
//  - Physically based Sky Atmosphere (blue sky, sunsets, aerial perspective)
//  - Volumetric clouds (engine cloud material, adjustable coverage / wind)
//  - Real-time captured sky light for ambient / Lumen sky lighting
//  - Exponential height fog with volumetric fog (light shafts)
//  - Unbound post process with physical exposure that adapts day <-> night
//
// Every setting can be changed at runtime (and keyed in Sequencer); call
// SetTimeOfDay() or set TimeSpeed to make time pass.

#pragma once

#include "CoreMinimal.h"
#include "Components/PrimitiveComponent.h"
#include "GameFramework/Actor.h"
#include "C2USkyActor.generated.h"

class UMaterialInterface;
class UDirectionalLightComponent;
class UExponentialHeightFogComponent;
class UMaterialInstanceDynamic;
class UPostProcessComponent;
class USkyAtmosphereComponent;
class USkyLightComponent;
class UVolumetricCloudComponent;

// The storm rain (engine Niagara GPU particles); see C2UStormRain.h.
class UC2UStormRainComponent;

UCLASS()
class C2URUNTIME_API AC2USkyActor : public AActor
{
	GENERATED_BODY()

public:
	AC2USkyActor();

	// --- Time and place --------------------------------------------------

	// Local solar time in hours, 0..24 (12 = sun highest).
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Interp, Category = "C2U|Time", meta = (ClampMin = "0", ClampMax = "24", UIMin = "0", UIMax = "24"))
	float TimeOfDay = 15.f;

	// Game hours that pass per real second (0 = time stands still).
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "C2U|Time")
	float TimeSpeed = 0.f;

	// 1..365. Changes the sun's path: ~172 = midsummer, ~355 = midwinter (northern hemisphere).
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "C2U|Time", meta = (ClampMin = "1", ClampMax = "365"))
	int32 DayOfYear = 172;

	// Degrees, positive = north. Default: Marrakesh, fitting Mirage.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "C2U|Time", meta = (ClampMin = "-90", ClampMax = "90"))
	float Latitude = 31.6f;

	// World yaw (degrees) that counts as north. Rotates the whole sun path around the map.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Interp, Category = "C2U|Time")
	float NorthYaw = 0.f;

	// --- Light -----------------------------------------------------------

	// Sun illuminance above the atmosphere, lux (real sun ~ 100k). The atmosphere dims
	// and reddens it near the horizon by itself.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Interp, Category = "C2U|Light", meta = (ClampMin = "0"))
	float SunIlluminanceLux = 100000.f;

	// Full-moon illuminance, lux (real ~ 0.25; raised a little so night stays readable on video).
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Interp, Category = "C2U|Light", meta = (ClampMin = "0"))
	float MoonIlluminanceLux = 1.f;

	// --- Clouds ------------------------------------------------------------

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "C2U|Clouds")
	bool bClouds = true;

	// 0 = clear sky .. 1 = overcast. Negative = keep the cloud material's own default.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Interp, Category = "C2U|Clouds", meta = (UIMin = "0", UIMax = "1"))
	float CloudCoverage = -1.f;

	// Cloud layer, km above the ground (real cumulus base ~1.5-2 km).
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "C2U|Clouds", meta = (ClampMin = "0"))
	float CloudBottomKm = 2.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "C2U|Clouds", meta = (ClampMin = "0.1"))
	float CloudThicknessKm = 6.f;

	// --- Haze / fog ----------------------------------------------------------

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Interp, Category = "C2U|Fog", meta = (ClampMin = "0"))
	float FogDensity = 0.002f;

	// Volumetric fog: light shafts through the haze.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "C2U|Fog")
	bool bVolumetricFog = true;

	// --- Exposure ----------------------------------------------------------
	// Auto exposure works like a camera: within a range (EV100) that follows the sun,
	// so a shaded alley at noon doesn't get exposed like a night scene.

	// Daytime range. A camera in a sunny street sits around EV 13-15; letting it go much
	// lower in shaded alleys blows out every sunlit surface.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "C2U|Exposure")
	FVector2D DayExposureEV100 = FVector2D(13.5, 15.5);

	// Brighter (+) or darker (-) than the auto exposure, in stops.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Interp, Category = "C2U|Exposure", meta = (UIMin = "-3", UIMax = "3"))
	float ExposureCompensation = 0.f;

	// Night range: keep moonlit ground readable between local fixtures.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "C2U|Exposure")
	FVector2D NightExposureEV100 = FVector2D(-1.5, 3.5);

	// Auto exposure range at night during a storm (rain is night rain): darker than a clear night.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "C2U|Exposure")
	FVector2D StormNightExposureEV100 = FVector2D(-0.2, 2.5);

	// Night brightness floor, 0..1: lowers the night exposure limit (up to 3.5 stops), so dark
	// streets can be brightened up to readable. The viewer panel's 夜间亮度 slider.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "C2U|Exposure", meta = (ClampMin = "0", ClampMax = "1"))
	float NightLift = 0.5f;

	// Ambient light from the sky follows it in real time. Turn off only where nothing renders a
	// main view (e.g. offscreen tests); the sky is then recaptured whenever it changes.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "C2U|Light")
	bool bRealTimeSkyCapture = true;

	// --- API ---------------------------------------------------------------

	UFUNCTION(BlueprintCallable, Category = "C2U")
	void SetTimeOfDay(float Hours);

	UFUNCTION(BlueprintCallable, Category = "C2U|Exposure")
	void SetNightLift(float Lift);

	// Overrides the rendered weather without changing the clear-weather cloud settings.
	UFUNCTION(BlueprintCallable, Category = "C2U|Weather")
	void SetStormEnabled(bool bEnabled);
	void SetWetReflectionQuality(bool bEnabled);
	void SetClipExposureFilter(float Stops);
	void SetRecordedMotionBlurScale(float Scale);

	UFUNCTION(BlueprintPure, Category = "C2U|Weather")
	bool IsStormEnabled() const { return bStormEnabled; }

	// Drive the rain from the actual view, including captures without a player controller.
	void AdvanceStormForView(const FVector& Origin, const FVector& Forward, float DeltaSeconds);

	// Re-applies every setting above to the components (called automatically on
	// construction, BeginPlay, editor edits and time changes).
	UFUNCTION(BlueprintCallable, Category = "C2U")
	void UpdateSky();

	// Current sun / moon, for tests and UI.
	UFUNCTION(BlueprintPure, Category = "C2U")
	float GetSunElevation() const { return SunElevationDeg; }

	UFUNCTION(BlueprintPure, Category = "C2U")
	float GetSunAzimuth() const { return SunAzimuthDeg; }

	UDirectionalLightComponent* GetSunLight() const { return Sun; }
	UDirectionalLightComponent* GetMoonLight() const { return Moon; }

	virtual void OnConstruction(const FTransform& Transform) override;
	virtual void Tick(float DeltaSeconds) override;
#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& Event) override;
#endif

protected:
	virtual void BeginPlay() override;

private:
	// Rotation of a directional light shining from the given sky position.
	FRotator LightRotation(double ElevationDeg, double AzimuthDeg) const;

	UPROPERTY(VisibleAnywhere, Category = "C2U|Components")
	TObjectPtr<UDirectionalLightComponent> Sun;

	UPROPERTY(VisibleAnywhere, Category = "C2U|Components")
	TObjectPtr<UDirectionalLightComponent> Moon;

	UPROPERTY(VisibleAnywhere, Category = "C2U|Components")
	TObjectPtr<USkyAtmosphereComponent> Atmosphere;

	UPROPERTY(VisibleAnywhere, Category = "C2U|Components")
	TObjectPtr<USkyLightComponent> SkyLight;

	UPROPERTY(VisibleAnywhere, Category = "C2U|Components")
	TObjectPtr<UVolumetricCloudComponent> Clouds;

	UPROPERTY(VisibleAnywhere, Category = "C2U|Components")
	TObjectPtr<UExponentialHeightFogComponent> Fog;

	UPROPERTY(VisibleAnywhere, Category = "C2U|Components")
	TObjectPtr<UPostProcessComponent> PostProcess;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialInstanceDynamic> CloudMaterial;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialInstanceDynamic> StormCloudMaterial;

	UPROPERTY()
	TObjectPtr<UC2UStormRainComponent> StormRain;

	UPROPERTY(Transient)
	bool bStormEnabled = false;

	float ClearWeatherTimeOfDay = 15.f;
	float SunElevationDeg = 0.f;
	float SunAzimuthDeg = 0.f;
};
