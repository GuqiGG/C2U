#include "C2UMapActor.h"
#include "UObject/UObjectIterator.h"
#include "Camera/PlayerCameraManager.h"
#include "GameFramework/PlayerController.h"
#include "Components/SceneCaptureComponent2D.h"
#include "C2UPlayerProxy.h"
#include "C2UWaterRipples.h"

#include "C2USkyActor.h"
#include "C2UMapBreakables.h"

#include "Algo/AnyOf.h"
#include "CollisionQueryParams.h"
#include "Components/PostProcessComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/CollisionProfile.h"
#include "Components/PointLightComponent.h"
#include "Components/RectLightComponent.h"
#include "Components/SpotLightComponent.h"
#include "Dom/JsonObject.h"
#include "Misc/FileHelper.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialParameterCollection.h"
#include "Materials/MaterialParameterCollectionInstance.h"
#include "Math/RandomStream.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformMemory.h"
#include "RenderingThread.h"
#include "Misc/Paths.h"
#include "Misc/EngineVersion.h"
#include "Misc/PackageName.h"
#include "Misc/SecureHash.h"
#include "HAL/FileManager.h"
#include "PhysicsEngine/BodySetup.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "glTFRuntimeAsset.h"
#include "glTFRuntimeFunctionLibrary.h"

#if WITH_EDITOR
#include "AssetCompilingManager.h"
#include "Engine/Texture2D.h"
#include "Materials/MaterialInstanceConstant.h"
#include "MeshDescription.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshResources.h"
#include "TextureResource.h"
#include "UObject/SavePackage.h"
#include "UObject/GarbageCollection.h"
#endif

DEFINE_LOG_CATEGORY_STATIC(LogC2UMap, Log, All);

namespace
{
const FName EmissiveStrengthParam(TEXT("emissiveStrength"));
const FName EmissiveFactorParam(TEXT("emissiveFactor"));
const FName WetnessParam(TEXT("C2UWetness"));
const FName WaxyWetReflectionsParam(TEXT("C2UWaxyWetReflections"));
// Keep the original photometry at night and compensate local fixtures in daylight.
constexpr float DayFixtureBoost = 60.f;
constexpr float DayEmissiveGain = 80.f * DayFixtureBoost;
// The export uses one daylight-oriented emissive strength for every lit surface.
// Cap the strength under night exposure so windows/signs can glow without flooding Lumen.
constexpr float MaxNightEmissiveStrength = 100.f;
// Power is blended in exposure stops. Retain a quarter of the extra stops under clouds.
constexpr float StormFixtureDaylightScale = 0.24f;

#if WITH_EDITOR
constexpr TCHAR NativeMount[] = TEXT("/C2UNativeMaps/");
constexpr int32 NativeMapVersion = 2;

FString NativeCacheRoot()
{
	return FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("C2U/NativeMaps"));
}

FString NativeMapKey(const FString& GltfPath, bool bParallax, float Height)
{
	FString FullPath = FPaths::ConvertRelativePathToFull(GltfPath);
	FPaths::NormalizeFilename(FullPath);
	const FString Identity = FString::Printf(TEXT("%s|%d|%.9g"), *FullPath, bParallax, Height);
	const FTCHARToUTF8 Utf8(*Identity);
	return FMD5::HashBytes(reinterpret_cast<const uint8*>(Utf8.Get()), Utf8.Length());
}

FString NativeSourceStamp(const FString& GltfPath)
{
	IFileManager& Files = IFileManager::Get();
	const FString BinPath = FPaths::ChangeExtension(GltfPath, TEXT("bin"));
	const FString ExportStamp = FPaths::GetPath(GltfPath) / TEXT("c2u-export.stamp");
	FString ExportText;
	FFileHelper::LoadFileToString(ExportText, *ExportStamp);
	return FString::Printf(TEXT("%s|%lld|%lld|%lld|%lld|%s"), *FEngineVersion::Current().ToString(),
		Files.FileSize(*GltfPath), Files.GetTimeStamp(*GltfPath).GetTicks(),
		Files.FileSize(*BinPath), Files.GetTimeStamp(*BinPath).GetTicks(), *ExportText);
}

void MountNativeMapCache()
{
	static const auto Mount = FPackageName::RegisterMountPoint(NativeMount, NativeCacheRoot() + TEXT("/"));
}

FString NativeMeshName(int32 MeshIndex)
{
	return FString::Printf(TEXT("SM_%d"), MeshIndex);
}

// The viewer owns these cache objects while the map is loaded. RF_Standalone
// would otherwise keep them in memory after switching maps in an editor build.
void ReleaseStandaloneCacheReference(UObject* Asset)
{
	if (Asset && Asset->GetOutermost()->GetName().StartsWith(NativeMount))
	{
		Asset->ClearFlags(RF_Standalone);
	}
}

bool GatherNativeMeshIndices(UglTFRuntimeAsset& Source, int32 Index, int32 Depth,
	TSet<int32>& Visited, TSet<int32>& MeshIndices)
{
	if (Depth > 64)
	{
		return false;
	}
	if (Visited.Contains(Index))
	{
		return true;
	}
	Visited.Add(Index);
	FglTFRuntimeNode Node;
	if (!Source.GetNode(Index, Node))
	{
		return false;
	}
	if (Node.MeshIndex >= 0)
	{
		MeshIndices.Add(Node.MeshIndex);
	}
	for (const int32 Child : Node.ChildrenIndices)
	{
		if (!GatherNativeMeshIndices(Source, Child, Depth + 1, Visited, MeshIndices))
		{
			return false;
		}
	}
	return true;
}
#endif

float FixturePower(float Lumens, float RangeCm, float Daylight, float UserScale)
{
	// Wide, high-powered authored lights already cover whole spaces. Keep their photometry
	// in daylight as well; the compensation is intended for small pools of local light.
	const float LocalCompensation = 1.f - FMath::SmoothStep(4000.f, 10000.f, Lumens)
		* FMath::SmoothStep(1500.f, 3000.f, RangeCm);
	const float DayGain = (48.f + 1280.f / FMath::Sqrt(FMath::Max(Lumens, 1.f))) * DayFixtureBoost;
	return Lumens * FMath::Pow(DayGain, Daylight * LocalCompensation) * UserScale;
}

float FixtureEmissiveStrength(float ExportedStrength, float Daylight)
{
	const float NightStrength = FMath::Min(ExportedStrength, MaxNightEmissiveStrength);
	return NightStrength * FMath::Pow(ExportedStrength / NightStrength * DayEmissiveGain, Daylight);
}

UMaterialInterface* LoadMaster(const TCHAR* Name)
{
	const FString Path = FString::Printf(TEXT("/Game/C2U/Materials/M_C2U_%s.M_C2U_%s"), Name, Name);
	return LoadObject<UMaterialInterface>(nullptr, *Path, nullptr, LOAD_NoWarn);
}

bool IsWetGroundMaterial(const FJsonObject& Material)
{
	const TSharedPtr<FJsonObject>* Extras = nullptr;
	const TSharedPtr<FJsonObject>* Vmat = nullptr;
	FString Path;
	if (Material.TryGetObjectField(TEXT("extras"), Extras) && (*Extras)->TryGetObjectField(TEXT("vmat"), Vmat))
	{
		(*Vmat)->TryGetStringField(TEXT("Name"), Path);
	}
	if (Path.IsEmpty())
	{
		Material.TryGetStringField(TEXT("name"), Path);
	}
	Path.ToLowerInline();
	if ((Path.Contains(TEXT("/models/")) && !Path.Contains(TEXT("/brush_shapes/")))
		|| Path.Contains(TEXT("decal")))
	{
		return false;
	}
	const FString Name = FPaths::GetBaseFilename(Path);
	// Exported surfaces can be reused on walls or risers. The shader also checks the
	// world-space geometry normal so these parts keep the dry material response.
	return Path.Contains(TEXT("/ground/")) || Path.Contains(TEXT("/floors/"))
		|| Name.Contains(TEXT("ground_")) || Name.Contains(TEXT("floor"))
		|| Name.Contains(TEXT("blacktop")) || Name.Contains(TEXT("pavement"))
		|| Name.StartsWith(TEXT("asphalt")) || Name.StartsWith(TEXT("road_"))
		|| Name.StartsWith(TEXT("stonestep")) || Name.StartsWith(TEXT("milflr"))
		|| Path.Contains(TEXT("/marble/")) || Path.Contains(TEXT("/tile/"))
		|| Name.StartsWith(TEXT("dutile")) || Name.StartsWith(TEXT("cobble"))
		|| Name.StartsWith(TEXT("dirt")) || Name.StartsWith(TEXT("gravel"))
		|| Name.StartsWith(TEXT("concrete_"));
}

FglTFRuntimeMaterialsConfig BuildMapMaterials(const UglTFRuntimeAsset& Asset, bool bUseParallax, float HeightRatio)
{
	FglTFRuntimeMaterialsConfig Config;

	const TSharedPtr<FJsonObject> Root = Asset.GetParser()->GetJsonRoot();
	const TArray<TSharedPtr<FJsonValue>>* Materials = nullptr;
	if (!Root || !Root->TryGetArrayField(TEXT("materials"), Materials))
	{
		return Config;
	}

	TSet<int32> HeightMaterials;
	TMap<FName, UMaterialInterface*> WetMasters;
	for (int32 Index = 0; Index < Materials->Num(); ++Index)
	{
		const TSharedPtr<FJsonObject>* Material = nullptr;
		const TSharedPtr<FJsonObject>* Extras = nullptr;
		const TSharedPtr<FJsonObject>* Extensions = nullptr;
		if (!(*Materials)[Index]->TryGetObject(Material))
		{
			continue;
		}
		// These masters handle metallic/roughness and emissive strength. Keep special
		// shading models such as unlit, transmission and clearcoat on the importer.
		if ((*Material)->TryGetObjectField(TEXT("extensions"), Extensions)
			&& Algo::AnyOf((*Extensions)->Values, [](const auto& Extension)
			{
				return Extension.Key != TEXT("KHR_materials_emissive_strength");
			}))
		{
			continue;
		}
		bool bHasHeight = false;
		const bool bUsePOM = bUseParallax && (*Material)->TryGetObjectField(TEXT("extras"), Extras)
			&& (*Extras)->TryGetBoolField(TEXT("c2uHeight"), bHasHeight) && bHasHeight;
		FString AlphaMode;
		const bool bOpaque = !(*Material)->TryGetStringField(TEXT("alphaMode"), AlphaMode) || AlphaMode == TEXT("OPAQUE");
		if (bOpaque)
		{
			bool bTwoSided = false;
			(*Material)->TryGetBoolField(TEXT("doubleSided"), bTwoSided);
			const TCHAR* MasterName = nullptr;
			if (IsWetGroundMaterial(**Material))
			{
				MasterName = bUsePOM
					? (bTwoSided ? TEXT("WetGroundPOM_TwoSided") : TEXT("WetGroundPOM"))
					: (bTwoSided ? TEXT("WetGround_TwoSided") : TEXT("WetGround"));
			}
			else if (!bUsePOM)
			{
				MasterName = bTwoSided ? TEXT("WaxyOpaque_TwoSided") : TEXT("WaxyOpaque");
			}
			if (MasterName)
			{
				const FName Key(MasterName);
				UMaterialInterface** Loaded = WetMasters.Find(Key);
				UMaterialInterface* Master = Loaded ? *Loaded : WetMasters.Add(Key, LoadMaster(MasterName));
				if (Master)
				{
					Config.MaterialsOverrideMap.Add(Index, Master);
					continue;
				}
			}
		}
		if (bUsePOM)
		{
			HeightMaterials.Add(Index);
		}
	}

	if (!HeightMaterials.IsEmpty())
	{
		using EType = EglTFRuntimeMaterialType;
		const TPair<EType, const TCHAR*> Masters[] = {
			{EType::Opaque, TEXT("Opaque")}, {EType::TwoSided, TEXT("Opaque_TwoSided")},
			{EType::Masked, TEXT("Masked")}, {EType::TwoSidedMasked, TEXT("Masked_TwoSided")},
			{EType::Translucent, TEXT("Translucent")}, {EType::TwoSidedTranslucent, TEXT("Translucent_TwoSided")},
		};
		for (const auto& Master : Masters)
		{
			if (UMaterialInterface* Material = LoadMaster(Master.Value))
			{
				Config.UberMaterialsOverrideMap.Add(Master.Key, Material);
			}
			else
			{
				UE_LOG(LogC2UMap, Warning, TEXT("Could not load parallax master %s"), Master.Value);
			}
		}
		Config.UberMaterialsOverrideIndices = MakeShared<TSet<int32>>(MoveTemp(HeightMaterials));
	}
	Config.bMaterialsOverrideMapInjectParams = true;
	Config.ScalarParamsOverrides.Add(TEXT("C2UPOMHeightRatio"), FMath::Clamp(HeightRatio, 0.0f, 0.1f));
	return Config;
}

// The importer decodes all slots of a material before building and caching any
// textures. When ORM and AO use the same index, that creates two identical GPU
// textures. Identify indices that can safely share a single linear texture.
void FindOtherTextureUses(const FJsonObject& Object, TSet<int32>& OtherTextureUses)
{
	for (const auto& Field : Object.Values)
	{
		const TSharedPtr<FJsonObject>* Child = nullptr;
		if (Field.Key == TEXT("extras") || !Field.Value->TryGetObject(Child))
		{
			continue;
		}
		int32 Index;
		if (Field.Key != TEXT("occlusionTexture") && Field.Key != TEXT("metallicRoughnessTexture")
			&& (*Child)->TryGetNumberField(TEXT("index"), Index))
		{
			OtherTextureUses.Add(Index);
		}
		FindOtherTextureUses(**Child, OtherTextureUses);
	}
}

TMap<int32, int32> FindSharedOrmTextures(const FJsonObject& Root)
{
	TMap<int32, int32> SharedOrmTextures;
	const TArray<TSharedPtr<FJsonValue>>* Materials = nullptr;
	if (!Root.TryGetArrayField(TEXT("materials"), Materials))
	{
		return SharedOrmTextures;
	}
	TSet<int32> OtherTextureUses;
	for (int32 MaterialIndex = 0; MaterialIndex < Materials->Num(); ++MaterialIndex)
	{
		const TSharedPtr<FJsonObject>* Material = nullptr;
		if (!(*Materials)[MaterialIndex]->TryGetObject(Material))
		{
			continue;
		}
		FindOtherTextureUses(**Material, OtherTextureUses);
		const TSharedPtr<FJsonObject>* Pbr = nullptr;
		const TSharedPtr<FJsonObject>* Orm = nullptr;
		const TSharedPtr<FJsonObject>* Ao = nullptr;
		int32 OrmIndex, AoIndex;
		if ((*Material)->TryGetObjectField(TEXT("pbrMetallicRoughness"), Pbr)
			&& (*Pbr)->TryGetObjectField(TEXT("metallicRoughnessTexture"), Orm)
			&& (*Material)->TryGetObjectField(TEXT("occlusionTexture"), Ao)
			&& (*Orm)->TryGetNumberField(TEXT("index"), OrmIndex) && OrmIndex >= 0
			&& (*Ao)->TryGetNumberField(TEXT("index"), AoIndex) && AoIndex == OrmIndex)
		{
			SharedOrmTextures.Add(MaterialIndex, OrmIndex);
		}
	}
	for (auto It = SharedOrmTextures.CreateIterator(); It; ++It)
	{
		if (OtherTextureUses.Contains(It.Value()))
		{
			It.RemoveCurrent();
		}
	}
	return SharedOrmTextures;
}

void CacheSharedOrmTextures(FglTFRuntimeParser& Parser, UObject& Outer, int32 MeshIndex,
	const TMap<int32, int32>& SharedOrmTextures, const FglTFRuntimeMaterialsConfig& Config)
{
	const TArray<TSharedPtr<FJsonValue>>* Meshes = nullptr;
	const TSharedPtr<FJsonObject>* Mesh = nullptr;
	const TArray<TSharedPtr<FJsonValue>>* Primitives = nullptr;
	if (SharedOrmTextures.IsEmpty() || !Parser.GetJsonRoot()->TryGetArrayField(TEXT("meshes"), Meshes)
		|| !Meshes->IsValidIndex(MeshIndex) || !(*Meshes)[MeshIndex]->TryGetObject(Mesh)
		|| !(*Mesh)->TryGetArrayField(TEXT("primitives"), Primitives))
	{
		return;
	}
	for (const TSharedPtr<FJsonValue>& PrimitiveValue : *Primitives)
	{
		const TSharedPtr<FJsonObject>* Primitive = nullptr;
		int32 MaterialIndex;
		if (!PrimitiveValue->TryGetObject(Primitive) || !(*Primitive)->TryGetNumberField(TEXT("material"), MaterialIndex))
		{
			continue;
		}
		if (const int32* TextureIndex = SharedOrmTextures.Find(MaterialIndex))
		{
			TArray<FglTFRuntimeMipMap> Mips;
			FglTFRuntimeTextureSampler Sampler;
			// BuildTexture registers the texture with the parser. Both slots then get
			// the same texture through the usual path and keep their own UV transforms.
			if (!Parser.LoadTexture(*TextureIndex, Mips, false, Config, Sampler) && !Mips.IsEmpty())
			{
				Parser.BuildTexture(&Outer, Mips, Config.ImagesConfig, Sampler);
			}
		}
	}
}
}

void UC2UWetnessSubsystem::UseInWorld(UWorld* World)
{
	UC2UWetnessSubsystem* Wetness = World ? World->GetSubsystem<UC2UWetnessSubsystem>() : nullptr;
	if (Wetness && !Wetness->bTriedLoad)
	{
		Wetness->bTriedLoad = true;
		Wetness->Collection = LoadObject<UMaterialParameterCollection>(nullptr,
			TEXT("/Game/C2U/Materials/MPC_C2U_Weather.MPC_C2U_Weather"), nullptr, LOAD_NoWarn);
		if (Wetness->Collection)
		{
			World->GetParameterCollectionInstance(Wetness->Collection)->SetScalarParameterValue(
				WaxyWetReflectionsParam, Wetness->bWaxyWetReflectionsEnabled ? 1.f : 0.f);
			Wetness->Tick(0.f);
		}
	}
}

void UC2UWetnessSubsystem::SetWaxyWetReflectionsEnabled(bool bEnabled)
{
	if (bWaxyWetReflectionsEnabled == bEnabled)
	{
		return;
	}
	bWaxyWetReflectionsEnabled = bEnabled;
	if (Collection)
	{
		GetWorldRef().GetParameterCollectionInstance(Collection)->SetScalarParameterValue(
			WaxyWetReflectionsParam, bEnabled ? 1.f : 0.f);
	}
	else if (bEnabled)
	{
		UseInWorld(GetWorld());
	}
}

void UC2UWetnessSubsystem::Tick(float DeltaTime)
{
	Super::Tick(DeltaTime);
	UWorld& World = GetWorldRef();
	if (!Sky.IsValid())
	{
		if (TActorIterator<AC2USkyActor> It(&World); It)
		{
			Sky = *It;
		}
	}
	const AC2USkyActor* SkyActor = Sky.Get();
	const bool bStormEnabled = SkyActor && SkyActor->IsStormEnabled();
	if (Collection && bStormEnabled != bWasStormEnabled)
	{
		World.GetParameterCollectionInstance(Collection)->SetScalarParameterValue(WetnessParam, bStormEnabled ? 1.f : 0.f);
		bWasStormEnabled = bStormEnabled;
	}
}

TStatId UC2UWetnessSubsystem::GetStatId() const
{
	RETURN_QUICK_DECLARE_CYCLE_STAT(UC2UWetnessSubsystem, STATGROUP_Tickables);
}

AC2UMapActor::AC2UMapActor()
{
	PrimaryActorTick.bCanEverTick = true; // only enabled while the storm flood is shown
	PrimaryActorTick.bStartWithTickEnabled = false;
	RootComponent = CreateDefaultSubobject<USceneComponent>(TEXT("Root"));
	RootComponent->SetMobility(EComponentMobility::Static);
}

FString AC2UMapActor::DefaultMapPath(const FString& MapName)
{
	FString Base = FPlatformMisc::GetEnvironmentVariable(TEXT("LOCALAPPDATA"));
	if (Base.IsEmpty())
	{
		Base = FPaths::ProjectSavedDir();
	}
	return FPaths::Combine(Base, TEXT("C2U"), TEXT("maps"), MapName, MapName + TEXT(".gltf"));
}

void AC2UMapActor::Destroyed()
{
	ClearMap();
	Super::Destroyed();
}

bool AC2UMapActor::LoadMap(const FString& GltfPath, FString& OutError)
{
	OutError.Reset();
	if (!FPaths::FileExists(GltfPath))
	{
		OutError = FString::Printf(TEXT("找不到地图文件：%s（先用 `c2u map <地图名>` 导出）"), *GltfPath);
		return false;
	}

	bMapLoadLowMemory = false;
	MeshBuildsUntilMemoryCheck = 0;
	const double Start = FPlatformTime::Seconds();
	FglTFRuntimeConfig LoaderConfig; // defaults convert glTF (Y-up, metres) to UE (Z-up, cm)
	TStrongObjectPtr<UglTFRuntimeAsset> SourceAsset(
		UglTFRuntimeFunctionLibrary::glTFLoadAssetFromFilename(GltfPath, false, LoaderConfig));
	if (!SourceAsset)
	{
		OutError = FString::Printf(TEXT("无法解析地图文件 %s"), *GltfPath);
		return false;
	}

	const TArray<FglTFRuntimeScene> Scenes = SourceAsset->GetScenes();
	if (Scenes.IsEmpty())
	{
		OutError = FString::Printf(TEXT("%s 里没有场景"), *GltfPath);
		return false;
	}

	ClearMap();
	Breakables = MakeShared<C2U::FMapBreakables>();
	Breakables->LoadBindings(GltfPath, *SourceAsset);
	if (UWorld* World = GetWorld())
	{
		if (TActorIterator<AC2USkyActor> Sky(World); Sky)
		{
			SetFixtureSunElevation(Sky->GetSunElevation(), Sky->IsStormEnabled());
		}
	}

	// Source2Viewer's glTF export followed by glTFRuntime's default glTF->UE basis puts
	// a Source point (x, y, z) at UE (-x, y, z) * 2.54, while C2U scenes use
	// (x, -y, z) * 2.54 (crates/c2u-scene/src/coords.rs). The two differ by a half
	// turn about Z, so turn the map to match the scene. Verified by the
	// C2U.Runtime.MapAlignment test (players must stand on the map's floors).
	const FTransform SourceToScene(FRotator(0.0, 180.0, 0.0));

	// Several nodes can share a mesh (repeated props); build each mesh once.
	TMap<int32, UStaticMesh*> MeshCache;
	bUsingNativeMap = TryLoadNativeMeshes(GltfPath, *SourceAsset, Scenes[0].RootNodesIndices, MeshCache);
	FglTFRuntimeMaterialsConfig MaterialsConfig;
	TMap<int32, int32> SharedOrmTextures;
	if (!bUsingNativeMap && !bMapLoadLowMemory)
	{
		MaterialsConfig = BuildMapMaterials(*SourceAsset, bUseParallaxMaterials, ParallaxHeightRatio);
		MaterialsConfig.bLoadMipMaps = true;
		SharedOrmTextures = FindSharedOrmTextures(*SourceAsset->GetParser()->GetJsonRoot());
	}
	const bool bMovieExport = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_MOVIE_MAP_BUDGET")) == TEXT("1");
	if (bUseSwitchMemoryBudget && !bMovieExport)
	{
		MaterialsConfig.ImagesConfig.MaxWidth = 1024;
		MaterialsConfig.ImagesConfig.MaxHeight = 1024;
	}
	if (bUsingNativeMap || !MaterialsConfig.MaterialsOverrideMap.IsEmpty())
	{
		UC2UWetnessSubsystem::UseInWorld(GetWorld());
	}
	for (const int32 RootIndex : Scenes[0].RootNodesIndices)
	{
		AddNodeRecursive(*SourceAsset, RootIndex, SourceToScene * GetActorTransform(), MeshCache, MaterialsConfig, SharedOrmTextures, 0);
	}
	// Components own the meshes, and the meshes own their materials. Drop the parser's
	// GC references now so unused imported UObjects can die with it in the next GC.
	SourceAsset->ClearCache();
	SourceAsset.Reset();

	if (bMapLoadLowMemory || MeshComponents.IsEmpty())
	{
		OutError = bMapLoadLowMemory
			? TEXT("系统可用内存不足，地图加载已停止。请重启查看器或关闭其他程序后再试。")
			: FString::Printf(TEXT("%s 里没有可加载的地图网格"), *GltfPath);
		ClearMap();
		return false;
	}
	if (bLoadLights)
	{
		LoadLights(FPaths::ChangeExtension(GltfPath, TEXT("")) + TEXT("_lights.json"));
	}

	if (TActorIterator<AC2USkyActor> Sky(GetWorld()); Sky)
	{
		SetStormWaterEnabled(Sky->IsStormEnabled());
	}

	UE_LOG(LogC2UMap, Log, TEXT("Loaded map %s (%s): %d mesh components, %d unique meshes, %d lights, %.1fs"), *GltfPath,
		bUsingNativeMap ? TEXT("native cache") : TEXT("glTF"),
		MeshComponents.Num(), MeshCache.Num(), Lights.Num(), FPlatformTime::Seconds() - Start);
	return true;
}

#if WITH_EDITOR
namespace
{
struct FNativeMapWriter
{
	FString PackageRoot;
	TMap<UTexture*, UTexture*> Textures;
	TMap<UMaterialInterface*, UMaterialInterface*> Materials;
	TArray<TStrongObjectPtr<UObject>> PendingAssets;
	TArray<TStrongObjectPtr<UObject>> SharedAssets;

	template<typename T>
	T* Create(const FString& Name)
	{
		UPackage* Package = CreatePackage(*(PackageRoot / Name));
		T* Asset = NewObject<T>(Package, *Name, RF_Public | RF_Standalone);
		PendingAssets.Emplace(Asset);
		return Asset;
	}

	UTexture* CopyTexture(UTexture* Source)
	{
		if (!Source || Source->IsAsset())
		{
			return Source;
		}
		if (UTexture** Cached = Textures.Find(Source))
		{
			return *Cached;
		}
		UTexture2D* Imported = Cast<UTexture2D>(Source);
		FTexturePlatformData* Data = Imported ? Imported->GetPlatformData() : nullptr;
		if (!Data || Data->Mips.IsEmpty() || Data->PixelFormat != PF_B8G8R8A8)
		{
			return nullptr;
		}
		FTexture2DMipMap& Mip = Data->Mips[0];
		if (Mip.SizeX <= 0 || Mip.SizeY <= 0 || Mip.BulkData.GetBulkDataSize() != int64(Mip.SizeX) * Mip.SizeY * 4)
		{
			return nullptr;
		}
		const uint8* Pixels = static_cast<const uint8*>(Mip.BulkData.LockReadOnly());
		if (!Pixels)
		{
			Mip.BulkData.Unlock();
			return nullptr;
		}
		UTexture2D* Result = Create<UTexture2D>(FString::Printf(TEXT("T_%d"), Textures.Num()));
		Result->Source.Init(Mip.SizeX, Mip.SizeY, 1, 1, TSF_BGRA8, Pixels);
		Mip.BulkData.Unlock();
		Result->SRGB = Imported->SRGB;
		Result->CompressionSettings = Imported->CompressionSettings;
		Result->LODGroup = Imported->LODGroup;
		Result->AddressX = Imported->AddressX;
		Result->AddressY = Imported->AddressY;
		Result->Filter = Imported->Filter;
		Result->PostEditChange();
		Textures.Add(Source, Result);
		SharedAssets.Emplace(Result);
		return Result;
	}

	UMaterialInterface* CopyMaterial(UMaterialInterface* Source)
	{
		if (!Source || Source->IsAsset())
		{
			return Source;
		}
		if (UMaterialInterface** Cached = Materials.Find(Source))
		{
			return *Cached;
		}
		const UMaterialInstanceDynamic* Dynamic = Cast<UMaterialInstanceDynamic>(Source);
		if (!Dynamic || !Dynamic->Parent || !Dynamic->Parent->IsAsset())
		{
			return nullptr;
		}
		UMaterialInstanceConstant* Result = Create<UMaterialInstanceConstant>(FString::Printf(TEXT("MI_%d"), Materials.Num()));
		Result->SetParentEditorOnly(Dynamic->Parent);
		for (const FScalarParameterValue& Parameter : Dynamic->ScalarParameterValues)
		{
			Result->SetScalarParameterValueEditorOnly(Parameter.ParameterInfo, Parameter.ParameterValue);
		}
		for (const FVectorParameterValue& Parameter : Dynamic->VectorParameterValues)
		{
			Result->SetVectorParameterValueEditorOnly(Parameter.ParameterInfo, Parameter.ParameterValue);
		}
		for (const FTextureParameterValue& Parameter : Dynamic->TextureParameterValues)
		{
			UTexture* Texture = CopyTexture(Parameter.ParameterValue);
			if (!Texture && Parameter.ParameterValue)
			{
				return nullptr;
			}
			Result->SetTextureParameterValueEditorOnly(Parameter.ParameterInfo, Texture);
		}
		Result->PostEditChange();
		Materials.Add(Source, Result);
		SharedAssets.Emplace(Result);
		return Result;
	}

	bool CopyMesh(int32 Index, const UStaticMesh& Source)
	{
		const FStaticMeshRenderData* RenderData = Source.GetRenderData();
		if (!RenderData || RenderData->LODResources.IsEmpty())
		{
			return false;
		}
		const FStaticMeshLODResources& Lod = RenderData->LODResources[0];
		const auto& Buffer = Lod.VertexBuffers.StaticMeshVertexBuffer;
		const auto& PositionBuffer = Lod.VertexBuffers.PositionVertexBuffer;
		const auto& ColorBuffer = Lod.VertexBuffers.ColorVertexBuffer;
		const FIndexArrayView Indices = Lod.IndexBuffer.GetArrayView();

		FMeshDescription Description;
		FStaticMeshAttributes Attributes(Description);
		Attributes.Register();
		auto Positions = Attributes.GetVertexPositions();
		auto Normals = Attributes.GetVertexInstanceNormals();
		auto Tangents = Attributes.GetVertexInstanceTangents();
		auto Signs = Attributes.GetVertexInstanceBinormalSigns();
		auto Colors = Attributes.GetVertexInstanceColors();
		auto UVs = Attributes.GetVertexInstanceUVs();
		UVs.SetNumChannels(Buffer.GetNumTexCoords());
		auto GroupNames = Attributes.GetPolygonGroupMaterialSlotNames();
		TArray<FVertexInstanceID> Instances;
		Instances.Reserve(PositionBuffer.GetNumVertices());
		for (uint32 V = 0; V < PositionBuffer.GetNumVertices(); ++V)
		{
			const FVertexID Vertex = Description.CreateVertex();
			Positions[Vertex] = PositionBuffer.VertexPosition(V);
			const FVertexInstanceID Instance = Description.CreateVertexInstance(Vertex);
			Instances.Add(Instance);
			const FVector4f Normal = Buffer.VertexTangentZ(V);
			Normals[Instance] = FVector3f(Normal.X, Normal.Y, Normal.Z);
			const FVector4f Tangent = Buffer.VertexTangentX(V);
			Tangents[Instance] = FVector3f(Tangent.X, Tangent.Y, Tangent.Z);
			Signs[Instance] = Normal.W;
			if (V < ColorBuffer.GetNumVertices())
			{
				const FLinearColor Color = FLinearColor(ColorBuffer.VertexColor(V));
				Colors[Instance] = FVector4f(Color.R, Color.G, Color.B, Color.A);
			}
			for (uint32 UV = 0; UV < Buffer.GetNumTexCoords(); ++UV)
			{
				UVs.Set(Instance, UV, Buffer.GetVertexUV(V, UV));
			}
		}

		UStaticMesh* Result = Create<UStaticMesh>(NativeMeshName(Index));
		Result->bAllowCPUAccess = true;
		Result->CreateBodySetup();
		Result->GetBodySetup()->CollisionTraceFlag = CTF_UseComplexAsSimple;
		Result->GetBodySetup()->bDoubleSidedGeometry = true;
		for (const FStaticMeshSection& Section : Lod.Sections)
		{
			if (Section.NumTriangles == 0)
			{
				continue;
			}
			UMaterialInterface* SourceMaterial = Source.GetMaterial(Section.MaterialIndex);
			UMaterialInterface* Material = CopyMaterial(SourceMaterial);
			if (SourceMaterial && !Material)
			{
				return false;
			}
			const int32 Slot = Result->GetStaticMaterials().Num();
			const FName Name(*FString::Printf(TEXT("Slot_%d"), Slot));
			Result->GetStaticMaterials().Emplace(Material, Name, Name);
			const FPolygonGroupID Group = Description.CreatePolygonGroup();
			GroupNames[Group] = Name;
			FMeshSectionInfo SectionInfo;
			SectionInfo.MaterialIndex = Slot;
			SectionInfo.bEnableCollision = true;
			SectionInfo.bCastShadow = Section.bCastShadow;
			Result->GetSectionInfoMap().Set(0, Slot, SectionInfo);
			Result->GetOriginalSectionInfoMap().Set(0, Slot, SectionInfo);
			for (uint32 Triangle = 0; Triangle < Section.NumTriangles; ++Triangle)
			{
				const uint32 First = Section.FirstIndex + Triangle * 3;
				const FVertexInstanceID Corners[] = {Instances[Indices[First]], Instances[Indices[First + 1]], Instances[Indices[First + 2]]};
				if (Corners[0] != Corners[1] && Corners[0] != Corners[2] && Corners[1] != Corners[2])
				{
					Description.CreateTriangle(Group, Corners);
				}
			}
		}
		if (Description.Triangles().Num() == 0)
		{
			return false;
		}

		Result->SetNumSourceModels(1);
		FMeshBuildSettings& Settings = Result->GetSourceModel(0).BuildSettings;
		Settings.bRecomputeNormals = false;
		Settings.bRecomputeTangents = false;
		Settings.bGenerateLightmapUVs = false;
		Settings.bUseFullPrecisionUVs = Buffer.GetUseFullPrecisionUVs();
		Settings.bUseHighPrecisionTangentBasis = Buffer.GetUseHighPrecisionTangentBasis();
		UStaticMesh::FBuildMeshDescriptionsParams Params;
		Params.bFastBuild = false;
		Params.bAllowCpuAccess = true;
		Params.bBuildSimpleCollision = false;
		return Result->BuildFromMeshDescriptions({&Description}, Params);
	}

	bool SaveBatch(FString& OutError)
	{
		FAssetCompilingManager::Get().FinishAllCompilation();
		for (const TStrongObjectPtr<UObject>& Asset : PendingAssets)
		{
			UPackage* Package = Asset->GetOutermost();
			const FString Filename = FPackageName::LongPackageNameToFilename(Package->GetName(), FPackageName::GetAssetPackageExtension());
			IFileManager::Get().MakeDirectory(*FPaths::GetPath(Filename), true);
			FSavePackageArgs Args;
			Args.TopLevelFlags = RF_Public | RF_Standalone;
			if (!UPackage::SavePackage(Package, Asset.Get(), *Filename, Args))
			{
				OutError = FString::Printf(TEXT("Could not save native map asset %s"), *Filename);
				return false;
			}
			Asset->ClearFlags(RF_Standalone);
		}
		PendingAssets.Reset();
		return true;
	}
};
}

bool AC2UMapActor::GenerateNativeMap(const FString& GltfPath, FString& OutError, bool bReuseExisting)
{
	OutError.Reset();
	const FString SourceStamp = NativeSourceStamp(GltfPath);
	TStrongObjectPtr<UglTFRuntimeAsset> Source(UglTFRuntimeFunctionLibrary::glTFLoadAssetFromFilename(GltfPath, false, FglTFRuntimeConfig()));
	const TArray<FglTFRuntimeScene> Scenes = Source ? Source->GetScenes() : TArray<FglTFRuntimeScene>();
	if (Scenes.IsEmpty())
	{
		OutError = FString::Printf(TEXT("Could not read source map %s"), *GltfPath);
		return false;
	}
	if (bReuseExisting)
	{
		TMap<int32, UStaticMesh*> Existing;
		if (TryLoadNativeMeshes(GltfPath, *Source, Scenes[0].RootNodesIndices, Existing))
		{
			UE_LOG(LogC2UMap, Display, TEXT("Reusing native packages for %s"), *GltfPath);
			return true;
		}
		if (bMapLoadLowMemory)
		{
			OutError = TEXT("Insufficient system commit to verify the existing native packages");
			return false;
		}
	}
	TSet<int32> MeshIndices, Visited;
	for (const int32 Root : Scenes[0].RootNodesIndices)
	{
		if (!GatherNativeMeshIndices(*Source, Root, 0, Visited, MeshIndices))
		{
			OutError = TEXT("Invalid source map node hierarchy");
			return false;
		}
	}
	const int32 MeshCount = MeshIndices.Num();
	if (MeshCount == 0)
	{
		OutError = TEXT("Source map has no meshes");
		return false;
	}

	const FglTFRuntimeMaterialsConfig MaterialsConfig = BuildMapMaterials(*Source, bUseParallaxMaterials, ParallaxHeightRatio);
	const TMap<int32, int32> SharedOrm = FindSharedOrmTextures(*Source->GetParser()->GetJsonRoot());
	FglTFRuntimeStaticMeshConfig MeshConfig;
	MeshConfig.Outer = this;
	MeshConfig.bAllowCPUAccess = true;
	MeshConfig.bBuildLumenCards = false;
	MountNativeMapCache();
	const FString Key = NativeMapKey(GltfPath, bUseParallaxMaterials, ParallaxHeightRatio);
	const FString Generation = FGuid::NewGuid().ToString(EGuidFormats::Digits);
	FNativeMapWriter Writer;
	Writer.PackageRoot = FString(NativeMount) + (Key / Generation);
	TArray<int32> SortedIndices = MeshIndices.Array();
	SortedIndices.Sort();
	for (int32 I = 0; I < SortedIndices.Num(); ++I)
	{
		const int32 MeshIndex = SortedIndices[I];
		CacheSharedOrmTextures(*Source->GetParser(), *this, MeshIndex, SharedOrm, MaterialsConfig);
		TArray<FglTFRuntimeMeshLOD> RuntimeLODs;
		UStaticMesh* Imported = Source->LoadMeshAsRuntimeLOD(MeshIndex, RuntimeLODs.AddDefaulted_GetRef(), MaterialsConfig)
			? Source->LoadStaticMeshFromRuntimeLODs(RuntimeLODs, MeshConfig) : nullptr;
		if (!Imported || !Writer.CopyMesh(MeshIndex, *Imported))
		{
			OutError = FString::Printf(TEXT("Could not convert map mesh %d to a native asset"), MeshIndex);
			return false;
		}
		if ((I + 1) % 32 == 0 || I + 1 == MeshCount)
		{
			if (!Writer.SaveBatch(OutError))
			{
				return false;
			}
			FlushRenderingCommands();
			CollectGarbage(RF_Standalone);
		}
	}
	if (SourceStamp != NativeSourceStamp(GltfPath))
	{
		OutError = TEXT("Map export changed during native map generation");
		return false;
	}
	const FString Manifest = NativeCacheRoot() / Key / TEXT("manifest.json");
	const FString Temp = Manifest + TEXT(".") + Generation;
	TSharedRef<FJsonObject> Json = MakeShared<FJsonObject>();
	Json->SetNumberField(TEXT("version"), NativeMapVersion);
	Json->SetStringField(TEXT("source"), SourceStamp);
	Json->SetStringField(TEXT("generation"), Generation);
	Json->SetNumberField(TEXT("meshes"), MeshCount);
	Json->SetNumberField(TEXT("materials"), Writer.Materials.Num());
	Json->SetNumberField(TEXT("textures"), Writer.Textures.Num());
	FString Text;
	FJsonSerializer::Serialize(Json, TJsonWriterFactory<>::Create(&Text));
	if (!FFileHelper::SaveStringToFile(Text, *Temp) || !IFileManager::Get().Move(*Manifest, *Temp))
	{
		OutError = FString::Printf(TEXT("Could not publish native map manifest %s"), *Manifest);
		return false;
	}
	UE_LOG(LogC2UMap, Display, TEXT("Generated native map cache: %d meshes, %d materials, %d textures, %s"),
		MeshCount, Writer.Materials.Num(), Writer.Textures.Num(), *Manifest);
	return true;
}
#endif

bool AC2UMapActor::TryLoadNativeMeshes(const FString& GltfPath, UglTFRuntimeAsset& SourceAsset,
	const TArray<int32>& Roots, TMap<int32, UStaticMesh*>& OutMeshes)
{
#if WITH_EDITOR
	// This is an uncooked editor cache. Packaged viewers keep the original glTF path.
	if (!bBuildLumenCards || FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_DISABLE_NATIVE_MAP")) == TEXT("1"))
	{
		return false;
	}
	const FString Key = NativeMapKey(GltfPath, bUseParallaxMaterials, ParallaxHeightRatio);
	FString Text;
	TSharedPtr<FJsonObject> Manifest;
	FString Stamp, Generation;
	int32 Version = 0;
	int32 MeshCount = 0;
	int32 MaterialCount = 0;
	int32 TextureCount = 0;
	FGuid GenerationId;
	if (!FFileHelper::LoadFileToString(Text, *(NativeCacheRoot() / Key / TEXT("manifest.json")))
		|| !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Manifest) || !Manifest
		|| !Manifest->TryGetNumberField(TEXT("version"), Version) || Version != NativeMapVersion
		|| !Manifest->TryGetStringField(TEXT("source"), Stamp) || Stamp != NativeSourceStamp(GltfPath)
		|| !Manifest->TryGetStringField(TEXT("generation"), Generation)
		|| !FGuid::ParseExact(Generation, EGuidFormats::Digits, GenerationId)
		|| !Manifest->TryGetNumberField(TEXT("meshes"), MeshCount) || MeshCount <= 0
		|| !Manifest->TryGetNumberField(TEXT("materials"), MaterialCount) || MaterialCount < 0 || MaterialCount > 65536
		|| !Manifest->TryGetNumberField(TEXT("textures"), TextureCount) || TextureCount < 0 || TextureCount > 65536)
	{
		return false;
	}

	TSet<int32> MeshIndices, Visited;
	for (const int32 Root : Roots)
	{
		if (!GatherNativeMeshIndices(SourceAsset, Root, 0, Visited, MeshIndices))
		{
			return false;
		}
	}
	if (MeshIndices.Num() != MeshCount)
	{
		return false;
	}

	MountNativeMapCache();
	const FString PackageRoot = FString(NativeMount) + (Key / Generation);
	for (const int32 MeshIndex : MeshIndices)
	{
		const FString PackageName = PackageRoot / NativeMeshName(MeshIndex);
		if (!FPackageName::DoesPackageExist(PackageName))
		{
			UE_LOG(LogC2UMap, Warning, TEXT("Native map package %s is missing; falling back to glTF"), *PackageName);
			return false;
		}
	}
	const auto DependenciesExist = [&PackageRoot](const TCHAR* Prefix, int32 Count)
	{
		for (int32 Index = 0; Index < Count; ++Index)
		{
			const FString Package = PackageRoot / FString::Printf(TEXT("%s_%d"), Prefix, Index);
			if (!FPackageName::DoesPackageExist(Package))
			{
				UE_LOG(LogC2UMap, Warning, TEXT("Native map package %s is missing; falling back to glTF"), *Package);
				return false;
			}
		}
		return true;
	};
	if (!DependenciesExist(TEXT("MI"), MaterialCount) || !DependenciesExist(TEXT("T"), TextureCount))
	{
		return false;
	}

	TMap<int32, UStaticMesh*> Pending;
	TArray<TStrongObjectPtr<UStaticMesh>> PinnedMeshes;
	for (const int32 MeshIndex : MeshIndices)
	{
		if (!CheckMeshLoadBudget(Pending.Num()))
		{
			return false;
		}
		const FString Name = NativeMeshName(MeshIndex);
		UStaticMesh* Mesh = LoadObject<UStaticMesh>(nullptr, *((PackageRoot / Name) + TEXT(".") + Name), nullptr, LOAD_NoWarn);
		const UBodySetup* Body = Mesh ? Mesh->GetBodySetup() : nullptr;
		if (!Mesh || !Mesh->GetRenderData() || !Body || Body->CollisionTraceFlag != CTF_UseComplexAsSimple
			|| ((bBuildCollision || (Breakables && Breakables->NeedsMeshCPUAccess(MeshIndex))) && !Mesh->bAllowCPUAccess))
		{
			UE_LOG(LogC2UMap, Warning, TEXT("Native map mesh %s is missing or invalid; falling back to glTF"), *Name);
			return false;
		}
		PinnedMeshes.Emplace(Mesh);
		ReleaseStandaloneCacheReference(Mesh);
		for (const FStaticMaterial& Slot : Mesh->GetStaticMaterials())
		{
			UMaterialInstanceConstant* Material = Cast<UMaterialInstanceConstant>(Slot.MaterialInterface);
			ReleaseStandaloneCacheReference(Material);
			if (Material)
			{
				for (const FTextureParameterValue& Parameter : Material->TextureParameterValues)
				{
					ReleaseStandaloneCacheReference(Parameter.ParameterValue);
				}
			}
		}
		Pending.Add(MeshIndex, Mesh);
	}
	OutMeshes = MoveTemp(Pending);
	return true;
#else
	return false;
#endif
}

void AC2UMapActor::SetStormWaterEnabled(bool bEnabled)
{
	if (bEnabled && !bStormWaterAttempted && bBuildCollision && !MeshComponents.IsEmpty())
	{
		bStormWaterAttempted = true;
		BuildStormWater();
	}
	SetActorTickEnabled(bEnabled && StormWaterMaterial != nullptr);
	if (StormWater && StormWater->IsVisible() != bEnabled)
	{
		StormWater->SetVisibility(bEnabled);
		StormWaterReflections->bEnabled = bEnabled;
	}
}

UglTFRuntimeAsset* AC2UMapActor::GetProceduralMeshAsset()
{
	if (!ProceduralMeshAsset)
	{
		// Water and debris already supply geometry and materials in UE space. They
		// need the mesh builder, not the source map's JSON and binary buffers.
		ProceduralMeshAsset = UglTFRuntimeFunctionLibrary::glTFLoadAssetFromString(
			TEXT("{\"asset\":{\"version\":\"2.0\"}}"), FglTFRuntimeConfig());
	}
	return ProceduralMeshAsset.Get();
}

void AC2UMapActor::BuildStormWater()
{
	UWorld* World = GetWorld();
	const FBox Bounds = GetMapBounds();
	if (!World || !Bounds.IsValid)
	{
		return;
	}
	UMaterialInterface* Parent = LoadMaster(TEXT("Translucent"));
	if (!Parent)
	{
		UE_LOG(LogC2UMap, Warning, TEXT("Storm water needs the C2U translucent master material"));
		return;
	}

	// Build shallow rain pools with a runoff margin on connected, exposed ground.
	constexpr double Depth = 15.0;
	constexpr double CellSize = 40.0;
	constexpr int32 MaxCells = 360;
	const FVector Origin = Bounds.GetCenter();
	const double Top = Bounds.Max.Z + 200.0;
	const double Bottom = Bounds.Min.Z - 50.0;
	const FCollisionQueryParams Query(SCENE_QUERY_STAT(C2UStormWater), true);
	const FCollisionObjectQueryParams MapObjects(ECC_WorldStatic);
	auto HitMap = [&](FHitResult& Hit, const FVector& From, const FVector& To)
	{
		return World->LineTraceSingleByObjectType(Hit, From, To, MapObjects, Query);
	};
	auto SampleGround = [&](const FVector2D& XY, double& OutZ)
	{
		FHitResult Hit;
		if (!HitMap(Hit, FVector(XY, Top), FVector(XY, Bottom)) || Hit.GetActor() != this || Hit.ImpactNormal.Z < 0.85)
		{
			return false;
		}
		// Open to the sky: nothing above (also rejects inward-facing single-sided ceilings).
		FHitResult Roof;
		if (HitMap(Roof, Hit.ImpactPoint + FVector(0, 0, 2), FVector(XY, Top)))
		{
			return false;
		}
		OutZ = Hit.ImpactPoint.Z;
		return true;
	};

	const FVector Size = Bounds.GetSize();
	const double Cell = FMath::Max(CellSize, FMath::Max(Size.X, Size.Y) / MaxCells);
	const int32 NX = FMath::Clamp(FMath::CeilToInt32(Size.X / Cell), 1, MaxCells);
	const int32 NY = FMath::Clamp(FMath::CeilToInt32(Size.Y / Cell), 1, MaxCells);
	const auto Index = [NX](int32 X, int32 Y) { return Y * NX + X; };
	const auto CellXY = [&](int32 X, int32 Y) { return FVector2D(Bounds.Min.X + (X + 0.5) * Cell, Bounds.Min.Y + (Y + 0.5) * Cell); };
	constexpr double Dry = TNumericLimits<double>::Lowest();
	TArray<double> Ground;
	Ground.Init(Dry, NX * NY);
	for (int32 Y = 0; Y < NY; ++Y)
	{
		for (int32 X = 0; X < NX; ++X)
		{
			double Z;
			if (SampleGround(CellXY(X, Y), Z))
			{
				Ground[Index(X, Y)] = Z;
			}
		}
	}
	const auto GridIndex = [&](int32 X, int32 Y)
	{
		return X >= 0 && X < NX && Y >= 0 && Y < NY ? Index(X, Y) : INDEX_NONE;
	};
	const FIntPoint Sides[] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
	constexpr double MaxStep = Depth * 0.6;
	const int32 CellCount = Ground.Num();
	constexpr double Blocked = TNumericLimits<double>::Max();
	TArray<FVector2D> EdgeGround;
	EdgeGround.Init(FVector2D(Dry, Dry), CellCount);
	const auto SampleEdge = [&](int32 A, int32 B)
	{
		if (A == INDEX_NONE || B == INDEX_NONE || Ground[A] == Dry || Ground[B] == Dry
			|| FMath::Abs(Ground[A] - Ground[B]) >= MaxStep)
		{
			return Blocked;
		}
		// Cache the ground height between cell centers for each cardinal edge.
		FVector2D& Edges = EdgeGround[FMath::Min(A, B)];
		double& Edge = A / NX == B / NX ? Edges.X : Edges.Y;
		if (Edge == Dry)
		{
			double MidZ;
			const FVector2D Mid = (CellXY(A % NX, A / NX) + CellXY(B % NX, B / NX)) * 0.5;
			Edge = SampleGround(Mid, MidZ) && FMath::Abs(MidZ - Ground[A]) < MaxStep
				&& FMath::Abs(MidZ - Ground[B]) < MaxStep ? MidZ : Blocked;
		}
		return Edge;
	};

	// Threshold a continuous, world-scale noise field. There are no seed cells or
	// equally spaced region boundaries, so puddles range from small lobes to broad clusters.
	TBitArray<> Candidates(false, CellCount);
	for (int32 Y = 0; Y < NY; ++Y)
	{
		for (int32 X = 0; X < NX; ++X)
		{
			const int32 I = Index(X, Y);
			if (Ground[I] == Dry) { continue; }
			const FVector2D P = CellXY(X, Y) / 520.0 + FVector2D(32.47, 84.16);
			const FVector2D Warp(FMath::PerlinNoise2D(P * 0.63 + FVector2D(13.2, 71.8)),
				FMath::PerlinNoise2D(P * 0.72 + FVector2D(89.7, 19.3)));
			const FVector2D Q = P + 0.85 * Warp;
			const double Basin = 0.59 * FMath::PerlinNoise2D(Q)
				+ 0.27 * FMath::PerlinNoise2D(Q * 2.19 + FVector2D(58.7, 6.2))
				+ 0.14 * FMath::PerlinNoise2D(Q * 4.07 + FVector2D(6.8, 51.6));
			const double LocalThreshold = -0.075 + 0.13 * FMath::PerlinNoise2D(P * 0.31 + FVector2D(2.5, 27.4));
			Candidates[I] = Basin > LocalThreshold;
		}
	}

	// Keep complete 3x3 patches as the full-depth footprint of each pool.
	TBitArray<> Core(false, CellCount);
	for (int32 Y = 1; Y + 1 < NY; ++Y)
	{
		for (int32 X = 1; X + 1 < NX; ++X)
		{
			bool bWide = true;
			for (int32 DY = -1; DY <= 1 && bWide; ++DY)
			{
				for (int32 DX = -1; DX <= 1; ++DX)
				{
					const int32 J = Index(X + DX, Y + DY);
					if (!Candidates[J]
						|| (DX < 1 && FMath::Abs(Ground[J] - Ground[J + 1]) >= MaxStep)
						|| (DY < 1 && FMath::Abs(Ground[J] - Ground[J + NX]) >= MaxStep))
					{
						bWide = false;
						break;
					}
				}
			}
			if (bWide)
			{
				for (int32 DY = -1; DY <= 1; ++DY)
				{
					for (int32 DX = -1; DX <= 1; ++DX)
					{
						Core[Index(X + DX, Y + DY)] = true;
					}
				}
			}
		}
	}
	TArray<double> Level;
	Level.Init(Dry, CellCount);
	TArray<int32> Frontier;
	for (int32 I = 0; I < CellCount; ++I)
	{
		if (Core[I])
		{
			Level[I] = Ground[I] + Depth;
			Frontier.Add(I);
		}
	}
	for (int32 Pass = 0; Pass < 2; ++Pass)
	{
		TArray<double> Next = Level;
		for (int32 Y = 0; Y < NY; ++Y)
		{
			for (int32 X = 0; X < NX; ++X)
			{
				const int32 I = Index(X, Y);
				if (!Core[I])
				{
					continue;
				}
				double Sum = Level[I] * 2.0, Weight = 2.0;
				for (const FIntPoint& D : Sides)
				{
					const int32 J = GridIndex(X + D.X, Y + D.Y);
					if (J != INDEX_NONE && Core[J] && SampleEdge(I, J) < FMath::Max(Level[I], Level[J]))
					{
						Sum += Level[J];
						Weight += 1.0;
					}
				}
				Next[I] = FMath::Max(Ground[I] + 3.0, Sum / Weight);
			}
		}
		Level = MoveTemp(Next);
	}

	// Grow the taper out from the original footprint. Each ring uses the preceding
	// water level as a ceiling, and stops at unsupported or obstructed edges.
	constexpr double ShoreDepth[] = {Depth * 0.90, Depth * 0.73, Depth * 0.51, Depth * 0.31, Depth * 0.15};
	constexpr double MinShoreDepth = 1.0;
	const int32 CoreCells = Frontier.Num();
	TArray<double> ShoreLevel;
	ShoreLevel.Init(Dry, CellCount);
	for (const double TargetDepth : ShoreDepth)
	{
		TArray<int32> Next;
		for (const int32 I : Frontier)
		{
			for (const FIntPoint& D : Sides)
			{
				const int32 J = GridIndex(I % NX + D.X, I / NX + D.Y);
				if (J == INDEX_NONE || Level[J] != Dry || SampleEdge(I, J) >= Level[I])
				{
					continue;
				}
				const double Relief = FMath::PerlinNoise2D(CellXY(J % NX, J / NX) / 170.0 + FVector2D(42.5, 13.7));
				const double Surface = FMath::Min(Ground[J] + TargetDepth * (1.0 + 0.22 * Relief), Level[I]);
				if (Surface < Ground[J] + MinShoreDepth)
				{
					continue;
				}
				if (ShoreLevel[J] == Dry)
				{
					Next.Add(J);
				}
				ShoreLevel[J] = FMath::Max(ShoreLevel[J], Surface);
			}
		}
		for (const int32 I : Next)
		{
			Level[I] = ShoreLevel[I];
		}
		Frontier = MoveTemp(Next);
	}
	const auto Connected = [&](int32 A, int32 B)
	{
		return A != INDEX_NONE && B != INDEX_NONE && Level[A] != Dry && Level[B] != Dry
			&& SampleEdge(A, B) < FMath::Max(Level[A], Level[B]);
	};

	TArray<FglTFRuntimeMeshLOD> LODs;
	FglTFRuntimeMeshLOD& LOD = LODs.AddDefaulted_GetRef();
	LOD.bHasNormals = LOD.bHasTangents = LOD.bHasUV = LOD.bHasVertexColors = true;
	FglTFRuntimePrimitive& Water = LOD.Primitives.AddDefaulted_GetRef();
	Water.UVs.SetNum(1);
	const auto AddVertex = [&](const FVector2D& P, double Z, double Alpha)
	{
		Water.Positions.Add(FVector(P, Z) - Origin);
		Water.Normals.Add(FVector::UpVector);
		Water.Tangents.Emplace(1, 0, 0, 1);
		Water.UVs[0].Add(P / 200.0);
		Water.Colors.Emplace(1, 1, 1, Alpha);
	};
	// Trace an interpolated shoreline in tiles between the ground samples. Each
	// clockwise run of connected wet corners is meshed independently so diagonal
	// contacts and obstructed edges cannot join two pools.
	const FIntPoint Corners[] = {{0, 0}, {0, 1}, {1, 1}, {1, 0}};
	const auto AddShoreVertex = [&](const FVector2D& P, int32 Reference)
	{
		double ShoreGround;
		if (!SampleGround(P, ShoreGround) || FMath::Abs(ShoreGround - Ground[Reference]) >= MaxStep)
		{
			ShoreGround = Ground[Reference] - MaxStep;
		}
		AddVertex(P, FMath::Min(ShoreGround, Level[Reference]) - 0.75, 0.0);
	};
	const auto ShoreCrossing = [&](const FVector2D& From, const FVector2D& To, int32 Wet, int32 Other)
	{
		// At walls, roofs and ledges keep the contour on the wet side of the cut.
		const bool bOpenGround = SampleEdge(Wet, Other) < Level[Wet];
		const double Noise = FMath::PerlinNoise2D((From + To) / 310.0 + FVector2D(29.4, 63.1));
		// Two wet runs on opposite sides of a blocked edge must never overlap.
		const double Fraction = bOpenGround ? 0.55 + 0.22 * Noise : FMath::Min(0.49, 0.46 + 0.05 * Noise);
		return FMath::Lerp(From, To, Fraction);
	};
	const auto AddFan = [&](int32 Center, int32 Count)
	{
		for (int32 Corner = 0; Corner < Count; ++Corner)
		{
			Water.Indices.Add(Center);
			Water.Indices.Add(Center + Corner + 1);
			Water.Indices.Add(Center + (Corner + 1) % Count + 1);
		}
	};
	const auto AddWetVertex = [&](const FVector2D& P, int32 I)
	{
		AddVertex(P, Level[I], FMath::Clamp((Level[I] - Ground[I]) / Depth, 0.0, 1.0));
	};
	for (int32 Y = -1; Y < NY; ++Y)
	{
		for (int32 X = -1; X < NX; ++X)
		{
			int32 Samples[4];
			FVector2D Points[4];
			bool Wet[4];
			bool Joined[4];
			for (int32 K = 0; K < 4; ++K)
			{
				Samples[K] = GridIndex(X + Corners[K].X, Y + Corners[K].Y);
				Points[K] = CellXY(X + Corners[K].X, Y + Corners[K].Y);
				Wet[K] = Samples[K] != INDEX_NONE && Level[Samples[K]] != Dry;
			}
			for (int32 K = 0; K < 4; ++K)
			{
				Joined[K] = Connected(Samples[K], Samples[(K + 1) % 4]);
			}
			const FVector2D TileCenter = (Points[0] + Points[2]) * 0.5;
			if (Joined[0] && Joined[1] && Joined[2] && Joined[3])
			{
				const int32 Center = Water.Positions.Num();
				double LevelSum = 0.0, DepthSum = 0.0;
				for (int32 K = 0; K < 4; ++K)
				{
					LevelSum += Level[Samples[K]];
					DepthSum += Level[Samples[K]] - Ground[Samples[K]];
				}
				AddVertex(TileCenter, LevelSum * 0.25, FMath::Clamp(DepthSum / (4.0 * Depth), 0.0, 1.0));
				for (int32 K = 0; K < 4; ++K)
				{
					AddWetVertex(Points[K], Samples[K]);
				}
				AddFan(Center, 4);
				continue;
			}
			for (int32 First = 0; First < 4; ++First)
			{
				const int32 Previous = (First + 3) % 4;
				if (!Wet[First] || Joined[Previous])
				{
					continue;
				}
				int32 Last = First;
				int32 Count = 1;
				while (Joined[Last])
				{
					Last = (Last + 1) % 4;
					++Count;
				}
				const int32 Next = (Last + 1) % 4;
				const FVector2D Enter = ShoreCrossing(Points[First], Points[Previous], Samples[First], Samples[Previous]);
				const FVector2D Exit = ShoreCrossing(Points[Last], Points[Next], Samples[Last], Samples[Next]);
				const FVector2D ChordCenter = (Enter + Exit) * 0.5;
				const FVector2D CurveControl = FMath::Lerp(ChordCenter, TileCenter, 0.50);
				FVector2D WetCenter = FVector2D::ZeroVector;
				double LevelSum = 0.0, DepthSum = 0.0;
				for (int32 K = 0; K < Count; ++K)
				{
					const int32 Corner = (First + K) % 4;
					const int32 I = Samples[Corner];
					WetCenter += Points[Corner];
					LevelSum += Level[I];
					DepthSum += Level[I] - Ground[I];
				}
				const int32 Center = Water.Positions.Num();
				const double CenterDepth = DepthSum / Count;
				AddVertex(FMath::Lerp(WetCenter / Count, ChordCenter, 0.15), LevelSum / Count - CenterDepth * 0.12,
					FMath::Clamp(0.88 * CenterDepth / Depth, 0.0, 1.0));
				for (int32 K = 0; K < Count; ++K)
				{
					const int32 Corner = (First + K) % 4;
					AddWetVertex(Points[Corner], Samples[Corner]);
				}
				AddShoreVertex(Exit, Samples[Last]);
				constexpr int32 CurveSegments = 4;
				for (int32 K = 1; K < CurveSegments; ++K)
				{
					const double T = double(K) / CurveSegments;
					const FVector2D P = FMath::Lerp(FMath::Lerp(Exit, CurveControl, T), FMath::Lerp(CurveControl, Enter, T), T);
					AddShoreVertex(P, Samples[T < 0.5 ? Last : First]);
				}
				AddShoreVertex(Enter, Samples[First]);
				AddFan(Center, Count + CurveSegments + 1);
			}
		}
	}
	int32 WetCells = 0;
	for (const double Z : Level)
	{
		WetCells += Z != Dry ? 1 : 0;
	}

	UE_LOG(LogC2UMap, Log, TEXT("Storm pools: %d x %d grid of %.0f cm, %d core cells and %d shore cells (%.0f m2 nominal), %.0f cm interior depth, %d triangles"),
		NX, NY, Cell, CoreCells, WetCells - CoreCells, WetCells * Cell * Cell / 10000.0, Depth, Water.Indices.Num() / 3);
	if (Water.Indices.IsEmpty())
	{
		return;
	}

	UMaterialInstanceDynamic* Material = UMaterialInstanceDynamic::Create(Parent, this);
	// Flood water: muddy run-off, glossy enough to mirror the lamps; opacity follows the depth.
	Material->SetVectorParameterValue(TEXT("baseColorFactor"), FLinearColor(0.11f, 0.095f, 0.07f, 0.78f));
	Material->SetScalarParameterValue(TEXT("roughnessFactor"), 0.04f);
	// Seamless ripple normals (a few tileable wave trains), scrolled in Tick so the sheet flows.
	{
		constexpr int32 N = 256;
		TArray<FColor> Pixels;
		Pixels.SetNumUninitialized(N * N);
		struct FWave { int32 KX, KY; double Amp, Phase; };
		// Many short, differently oriented wave trains: a busy, broken surface, no regular blobs.
		const FWave Waves[] = {{3, 1, 1.0, 0.3}, {-2, 5, 0.8, 1.7}, {6, -4, 0.6, 2.9}, {1, 9, 0.45, 4.1},
			{11, 3, 0.35, 0.8}, {-7, -8, 0.3, 5.2}, {13, -5, 0.22, 3.3}, {4, 15, 0.18, 2.2}, {-17, 6, 0.12, 1.1}};
		for (int32 Y = 0; Y < N; ++Y)
		{
			for (int32 X = 0; X < N; ++X)
			{
				double DX = 0.0, DY = 0.0;
				for (const FWave& W : Waves)
				{
					const double A = UE_DOUBLE_TWO_PI * (W.KX * X + W.KY * Y) / N + W.Phase;
					const double Slope = W.Amp * FMath::Cos(A) * UE_DOUBLE_TWO_PI / N * 1.6;
					DX += Slope * W.KX;
					DY += Slope * W.KY;
				}
				const FVector Normal = FVector(-DX, -DY, 1.0).GetSafeNormal();
				Pixels[Y * N + X] = FColor(uint8(FMath::Clamp((Normal.X * 0.5 + 0.5) * 255.0, 0.0, 255.0)),
					uint8(FMath::Clamp((Normal.Y * 0.5 + 0.5) * 255.0, 0.0, 255.0)),
					uint8(FMath::Clamp((Normal.Z * 0.5 + 0.5) * 255.0, 0.0, 255.0)), 255);
			}
		}
		StormWaterRipples = UTexture2D::CreateTransient(N, N, PF_B8G8R8A8);
		if (StormWaterRipples)
		{
			StormWaterRipples->SRGB = false;
			StormWaterRipples->CompressionSettings = TC_Normalmap;
			StormWaterRipples->Filter = TF_Trilinear;
			FTexture2DMipMap& Mip = StormWaterRipples->GetPlatformData()->Mips[0];
			FMemory::Memcpy(Mip.BulkData.Lock(LOCK_READ_WRITE), Pixels.GetData(), Pixels.Num() * sizeof(FColor));
			Mip.BulkData.Unlock();
			StormWaterRipples->UpdateResource();
			Material->SetTextureParameterValue(TEXT("normalTexture"), StormWaterRipples);
			Material->SetVectorParameterValue(TEXT("normalTexScale"), FLinearColor(0.4f, 0.4f, 1.f, 1.f));
		}
	}
	StormWaterMaterial = Material;
	Material->SetScalarParameterValue(TEXT("specularFactor"), 0.5f);
	Material->SetScalarParameterValue(TEXT("metallicFactor"), 0.f);
	Material->SetScalarParameterValue(TEXT("bUseVertexColors"), 1.f);
	// Live water (M_C2U_FloodWater): the flow texture above plus the ripple simulation.
	if (UMaterialInterface* Flood = LoadMaster(TEXT("FloodWater")))
	{
		UMaterialInstanceDynamic* Live = UMaterialInstanceDynamic::Create(Flood, this);
		// Single Layer Water defaults (muddy run-off) come from the material itself.
		Ripples = MakeShared<FC2UWaterRipples>();
		RippleTexture = Ripples->CreateTexture();
		if (RippleTexture)
		{
			Live->SetTextureParameterValue(TEXT("RippleNormal"), RippleTexture);
		}
		Material = Live;
		StormWaterMaterial = Live;
		bLiveWater = true;
	}
	Water.bHasMaterial = true;
	Water.Material = Material;
	// Keep the flood levels: the ripple simulation asks where players stand in water.
	FloodGrid = {FVector2D(Bounds.Min.X, Bounds.Min.Y), Cell, NX, NY, Level};
	FglTFRuntimeStaticMeshConfig Config;
	Config.Outer = this;
	UglTFRuntimeAsset* MeshAsset = GetProceduralMeshAsset();
	UStaticMesh* Mesh = MeshAsset ? MeshAsset->LoadStaticMeshFromRuntimeLODs(LODs, Config) : nullptr;
	if (!Mesh)
	{
		return;
	}
	StormWater = NewObject<UStaticMeshComponent>(this, NAME_None, RF_Transient);
	StormWater->SetMobility(EComponentMobility::Static);
	StormWater->ComponentTags.Add(TEXT("C2UStormWater"));
	StormWater->SetStaticMesh(Mesh);
	StormWater->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	StormWater->SetCanEverAffectNavigation(false);
	StormWater->SetCastShadow(false);
	StormWater->SetupAttachment(RootComponent);
	StormWater->SetWorldLocation(Origin);
	StormWater->RegisterComponent();

	StormWaterReflections = NewObject<UPostProcessComponent>(this, NAME_None, RF_Transient);
	StormWaterReflections->SetupAttachment(RootComponent);
	StormWaterReflections->bUnbound = true;
	StormWaterReflections->Settings.bOverride_LumenFrontLayerTranslucencyReflections = true;
	StormWaterReflections->Settings.LumenFrontLayerTranslucencyReflections = true;
	StormWaterReflections->RegisterComponent();
}

void AC2UMapActor::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	if (!StormWaterMaterial || !StormWater || !StormWater->IsVisible())
	{
		SetActorTickEnabled(false);
		return;
	}
	// UVs are metres / 2: drift ~0.35 m/s, as shallow run-off down a street.
	StormWaterFlow += FVector2D(0.11, 0.07) * DeltaSeconds;
	StormWaterFlow.X = FMath::Fmod(StormWaterFlow.X, 1.0);
	StormWaterFlow.Y = FMath::Fmod(StormWaterFlow.Y, 1.0);
	const FLinearColor Flow(StormWaterFlow.X, StormWaterFlow.Y, 0.f, 0.f);
	StormWaterMaterial->SetVectorParameterValue(bLiveWater ? TEXT("FlowOffset") : TEXT("normalOffset"), Flow);
	if (!bLiveWater || !Ripples)
	{
		return;
	}

	// Simulate around the camera: the viewer's camera, else an offline capture (clip export).
	UWorld* World = GetWorld();
	TOptional<FVector> View;
	if (const APlayerController* PC = World ? World->GetFirstPlayerController() : nullptr; PC && PC->PlayerCameraManager)
	{
		View = PC->PlayerCameraManager->GetCameraLocation();
	}
	else
	{
		for (TObjectIterator<USceneCaptureComponent2D> It; It; ++It)
		{
			if (It->GetWorld() == World && It->IsRegistered())
			{
				View = It->GetComponentLocation();
				break;
			}
		}
	}
	if (!View)
	{
		return;
	}
	// Players whose feet are in the flood push the water.
	TArray<FC2UWaterRipples::FDisturbance> Feet;
	TMap<TWeakObjectPtr<const AActor>, FVector> Seen;
	for (TActorIterator<AC2UPlayerProxy> It(World); It; ++It)
	{
		const AC2UPlayerProxy* Player = *It;
		if (Player->IsHidden())
		{
			continue;
		}
		const FVector Position = Player->GetActorLocation();
		Seen.Add(Player, Position);
		double Level;
		if (FVector::DistSquared2D(Position, *View) > FMath::Square(FC2UWaterRipples::WindowSize * 0.5)
			|| !FloodLevelAt(FVector2D(Position), Level) || Position.Z > Level + 2.0)
		{
			continue;
		}
		const FVector* Last = LastWaderPositions.Find(Player);
		FVector2D Velocity = FVector2D::ZeroVector;
		if (Last && DeltaSeconds > 0.f && FVector::DistSquared2D(*Last, Position) < FMath::Square(150.0))
		{
			Velocity = FVector2D(Position - *Last) / DeltaSeconds;
		}
		Feet.Add({FVector2D(Position), Velocity});
	}
	LastWaderPositions = MoveTemp(Seen);
	// Heavy rain: ~380 visible drop rings per second over the 24 m window.
	Ripples->Tick(DeltaSeconds, FVector2D(*View), 380.0, Feet);
	StormWaterMaterial->SetVectorParameterValue(TEXT("RippleWindow"), Ripples->GetWindow());
}

bool AC2UMapActor::FloodLevelAt(const FVector2D& Position, double& OutLevel) const
{
	if (FloodGrid.Level.IsEmpty() || FloodGrid.Cell <= 0.0)
	{
		return false;
	}
	const int32 X = FMath::FloorToInt32((Position.X - FloodGrid.Min.X) / FloodGrid.Cell);
	const int32 Y = FMath::FloorToInt32((Position.Y - FloodGrid.Min.Y) / FloodGrid.Cell);
	if (X < 0 || Y < 0 || X >= FloodGrid.NX || Y >= FloodGrid.NY)
	{
		return false;
	}
	const double Level = FloodGrid.Level[Y * FloodGrid.NX + X];
	if (Level == TNumericLimits<double>::Lowest())
	{
		return false;
	}
	OutLevel = Level;
	return true;
}

void AC2UMapActor::LoadLights(const FString& JsonPath)
{
	FString Text;
	if (!FFileHelper::LoadFileToString(Text, *JsonPath))
	{
		UE_LOG(LogC2UMap, Log, TEXT("No light fixtures (%s); re-export the map to get them"), *JsonPath);
		return;
	}
	TArray<TSharedPtr<FJsonValue>> Entries;
	if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Entries))
	{
		UE_LOG(LogC2UMap, Warning, TEXT("Could not parse %s"), *JsonPath);
		return;
	}

	auto Vec = [](const TSharedPtr<FJsonObject>& O, const TCHAR* Key, int32 N, double Default = 0.0)
	{
		TArray<double> Out;
		Out.Init(Default, N);
		const TArray<TSharedPtr<FJsonValue>>* Arr;
		if (O->TryGetArrayField(Key, Arr))
		{
			for (int32 I = 0; I < N && I < Arr->Num(); ++I)
			{
				Out[I] = (*Arr)[I]->AsNumber();
			}
		}
		return Out;
	};

	for (const TSharedPtr<FJsonValue>& Entry : Entries)
	{
		const TSharedPtr<FJsonObject> L = Entry->AsObject();
		if (!L)
		{
			continue;
		}
		const FString Kind = L->GetStringField(TEXT("kind"));
		const TArray<double> Pos = Vec(L, TEXT("position"), 3);
		const TArray<double> Rot = Vec(L, TEXT("rotation"), 3);
		const TArray<double> Color = Vec(L, TEXT("color"), 3, 1.0);
		const TArray<double> Size = Vec(L, TEXT("size"), 2);

		ULocalLightComponent* Light = nullptr;
		if (Kind == TEXT("rect"))
		{
			URectLightComponent* Rect = NewObject<URectLightComponent>(this, NAME_None, RF_Transient);
			Rect->SourceWidth = FMath::Max(Size[0], 1.0);
			Rect->SourceHeight = FMath::Max(Size[1], 1.0);
			Rect->BarnDoorLength = 0.f; // plain panel; CS2 "skirt" isn't a barn door
			Light = Rect;
		}
		else if (Kind == TEXT("spot"))
		{
			USpotLightComponent* Spot = NewObject<USpotLightComponent>(this, NAME_None, RF_Transient);
			Spot->SetOuterConeAngle(FMath::Clamp(L->GetNumberField(TEXT("outer_angle")), 1.0, 80.0));
			Spot->SetInnerConeAngle(FMath::Clamp(L->GetNumberField(TEXT("inner_angle")), 0.0, 79.0));
			Spot->SourceRadius = Size[0] * 0.5;
			Light = Spot;
		}
		else
		{
			UPointLightComponent* Point = NewObject<UPointLightComponent>(this, NAME_None, RF_Transient);
			Point->SourceRadius = Size[0] * 0.5;
			Light = Point;
		}

		Light->SetMobility(EComponentMobility::Movable);
		Light->SetIntensityUnits(ELightUnits::Lumens);
		const float Lumens = L->GetNumberField(TEXT("lumens"));
		Light->SetAttenuationRadius(L->GetNumberField(TEXT("range")));
		Light->SetIntensity(FixturePower(Lumens, Light->AttenuationRadius, FixtureDaylight, LightIntensityScale));
		Light->SetCastShadows(L->GetBoolField(TEXT("cast_shadows")));
		double Temperature = 0.0;
		if (L->TryGetNumberField(TEXT("temperature"), Temperature) && Temperature > 0.0)
		{
			Light->SetUseTemperature(true);
			Light->SetTemperature(Temperature);
			Light->SetLightColor(FLinearColor::White);
		}
		else
		{
			Light->SetLightColor(FLinearColor(Color[0], Color[1], Color[2]), /*bSRGB=*/false);
		}
		Light->SetupAttachment(RootComponent);
		Light->SetWorldLocationAndRotation(FVector(Pos[0], Pos[1], Pos[2]), FRotator(Rot[0], Rot[1], Rot[2]));
		Light->RegisterComponent();
		Lights.Add(Light);
		LightLumens.Add(Lumens);
	}
}

void AC2UMapActor::PrepareWetReflectionMaterials()
{
	// Maps baked before the wet master was selected at import can still use the stock glTF parent.
	UC2UWetnessSubsystem::UseInWorld(GetWorld());
	UMaterialInterface* WaxyOpaque = LoadMaster(TEXT("WaxyOpaque"));
	UMaterialInterface* WaxyTwoSided = LoadMaster(TEXT("WaxyOpaque_TwoSided"));
	if (!WaxyOpaque || !WaxyTwoSided) { return; }
	TMap<UMaterialInterface*, UMaterialInstanceDynamic*> Converted;
	for (UStaticMeshComponent* Mesh : MeshComponents)
	{
		if (!Mesh) { continue; }
		for (int32 Slot = 0; Slot < Mesh->GetNumMaterials(); ++Slot)
		{
			UMaterialInterface* Source = Mesh->GetMaterial(Slot);
			UMaterialInterface* Parent = Source;
			while (const auto* Instance = Cast<UMaterialInstance>(Parent))
			{
				const FName Name = Parent->GetFName();
				if (Name == TEXT("M_glTFRuntimeTwoSided_Inst")) { break; }
				Parent = Instance->Parent;
			}
			if (!Parent || !Parent->GetOutermost()->GetName().StartsWith(TEXT("/glTFRuntime/"))
				|| !Source || Source->GetBlendMode() != BLEND_Opaque) { continue; }
			const FName ParentName = Parent->GetFName();
			UMaterialInterface* Target = ParentName == TEXT("M_glTFRuntimeTwoSided_Inst") ? WaxyTwoSided
				: ParentName == TEXT("M_glTFRuntimeBase") ? WaxyOpaque : nullptr;
			if (!Target) { continue; }
			UMaterialInstanceDynamic*& Material = Converted.FindOrAdd(Source);
			if (!Material)
			{
				Material = UMaterialInstanceDynamic::Create(Target, this);
				Material->CopyMaterialUniformParameters(Source);
				if (const auto* Previous = Cast<UMaterialInstanceDynamic>(Source))
				{
					if (const float* Strength = EmissiveStrengths.Find(Previous))
					{
						Material->SetScalarParameterValue(EmissiveStrengthParam, *Strength);
					}
				}
				TrackEmissiveMaterial(*Material);
			}
			Mesh->SetMaterial(Slot, Material);
		}
	}
}

void AC2UMapActor::SetLightIntensityScale(float Scale)
{
	const float ClampedScale = FMath::Max(Scale, 0.f);
	if (LightIntensityScale != ClampedScale)
	{
		LightIntensityScale = ClampedScale;
		UpdateLocalLightIntensities();
	}
}

void AC2UMapActor::SetFixtureSunElevation(float ElevationDeg, bool bStormEnabled)
{
	SetStormWaterEnabled(bStormEnabled);
	// Apply the largest gains only once the camera is approaching daylight exposure.
	const float Daylight = FMath::SmoothStep(0.f, 30.f, ElevationDeg)
		* (bStormEnabled ? StormFixtureDaylightScale : 1.f);
	// Compare to the last applied value to accumulate small time steps. Always
	// apply the endpoints so full daylight and the original night values are exact.
	const float DaylightMaximum = bStormEnabled ? StormFixtureDaylightScale : 1.f;
	if (Daylight == FixtureDaylight || (Daylight > 0.f && Daylight < DaylightMaximum
		&& FMath::IsNearlyEqual(Daylight, FixtureDaylight, 0.005f)))
	{
		return;
	}

	FixtureDaylight = Daylight;
	UpdateLocalLightIntensities();
	for (const auto& Emissive : EmissiveStrengths)
	{
		Emissive.Key->SetScalarParameterValue(EmissiveStrengthParam,
			FixtureEmissiveStrength(Emissive.Value, FixtureDaylight));
	}
}

void AC2UMapActor::UpdateLocalLightIntensities()
{
	for (int32 I = 0; I < Lights.Num(); ++I)
	{
		if (Lights[I] && LightLumens.IsValidIndex(I))
		{
			ULocalLightComponent* Light = Lights[I];
			Light->SetIntensity(FixturePower(LightLumens[I], Light->AttenuationRadius, FixtureDaylight, LightIntensityScale));
		}
	}
}

void AC2UMapActor::TrackEmissiveMaterial(UMaterialInstanceDynamic& Material)
{
	float Strength = 0.f;
	FLinearColor Factor;
	if (!EmissiveStrengths.Contains(&Material)
		&& Material.GetScalarParameterValue(EmissiveStrengthParam, Strength) && Strength > 0.f
		&& Material.GetVectorParameterValue(EmissiveFactorParam, Factor, /*bOverriddenOnly=*/!bUsingNativeMap)
		&& FMath::Max3(Factor.R, Factor.G, Factor.B) > 0.f)
	{
		EmissiveStrengths.Add(&Material, Strength);
		Material.SetScalarParameterValue(EmissiveStrengthParam, FixtureEmissiveStrength(Strength, FixtureDaylight));
	}
}

bool AC2UMapActor::CheckMeshLoadBudget(int32 MeshCount)
{
#if PLATFORM_WINDOWS
	if (MeshCount > 0 && MeshCount % 128 == 0)
	{
		FlushRenderingCommands();
	}
	if (bUseSwitchMemoryBudget && --MeshBuildsUntilMemoryCheck <= 0)
	{
		MeshBuildsUntilMemoryCheck = 8;
		constexpr uint64 Reserve = 768ull * 1024 * 1024;
		if (FPlatformMemory::GetStats().AvailableVirtual < Reserve)
		{
			bMapLoadLowMemory = true;
			UE_LOG(LogC2UMap, Warning, TEXT("Stopped loading after %d meshes: low system commit headroom"), MeshCount);
			return false;
		}
	}
#endif
	return true;
}

void AC2UMapActor::AddNodeRecursive(UglTFRuntimeAsset& SourceAsset, int32 NodeIndex, const FTransform& ParentWorld,
	TMap<int32, UStaticMesh*>& MeshCache, const FglTFRuntimeMaterialsConfig& MaterialsConfig,
	const TMap<int32, int32>& SharedOrmTextures, int32 Depth)
{
	FglTFRuntimeNode Node;
	if (bMapLoadLowMemory || Depth > 64 || !SourceAsset.GetNode(NodeIndex, Node))
	{
		return;
	}
	const FTransform World = Node.Transform * ParentWorld;

	// Lights and cameras from the export are skipped on purpose; only meshes are used.
	if (Node.MeshIndex >= 0)
	{
		UStaticMesh* Mesh = nullptr;
		if (UStaticMesh** Cached = MeshCache.Find(Node.MeshIndex))
		{
			Mesh = *Cached;
		}
		else
		{
			if (!CheckMeshLoadBudget(MeshCache.Num()))
			{
				return;
			}
			FglTFRuntimeStaticMeshConfig MeshConfig;
			MeshConfig.Outer = this;
			// Lumen needs mesh cards (its surface cache) for bounce light; runtime meshes
			// don't get them unless asked.
			MeshConfig.bBuildLumenCards = bBuildLumenCards;
			MeshConfig.bAllowCPUAccess = Breakables && Breakables->NeedsMeshCPUAccess(Node.MeshIndex);
			if (bBuildCollision)
			{
				MeshConfig.bBuildComplexCollision = true;
				MeshConfig.bAllowCPUAccess = true; // complex collision is cooked from the CPU-side triangles
				MeshConfig.CollisionComplexity = ECollisionTraceFlag::CTF_UseComplexAsSimple;
			}
			// The parser's indexed loader keeps every expanded CPU mesh in LODsCache.
			// Move each decoded LOD out and free it after this synchronous build. MeshCache
			// still shares the final UStaticMesh across nodes, and materials/textures stay shared by the parser.
			CacheSharedOrmTextures(*SourceAsset.GetParser(), *this, Node.MeshIndex, SharedOrmTextures, MaterialsConfig);
			TArray<FglTFRuntimeMeshLOD> RuntimeLODs;
			if (SourceAsset.LoadMeshAsRuntimeLOD(Node.MeshIndex, RuntimeLODs.AddDefaulted_GetRef(), MaterialsConfig))
			{
				Mesh = SourceAsset.LoadStaticMeshFromRuntimeLODs(RuntimeLODs, MeshConfig);
			}
			MeshCache.Add(Node.MeshIndex, Mesh);
		}

		if (Mesh)
		{
			UStaticMeshComponent* Component = NewObject<UStaticMeshComponent>(this, NAME_None, RF_Transient);
			Component->SetMobility(EComponentMobility::Static); // fixed map geometry can use static shadow caching
			Component->SetStaticMesh(Mesh);
			const TArray<FStaticMaterial>& Slots = Mesh->GetStaticMaterials();
			for (int32 SlotIndex = 0; SlotIndex < Slots.Num(); ++SlotIndex)
			{
				UMaterialInterface* Material = Slots[SlotIndex].MaterialInterface;
				if (UMaterialInstanceDynamic* Dynamic = Cast<UMaterialInstanceDynamic>(Material))
				{
					TrackEmissiveMaterial(*Dynamic);
				}
				else if (bUsingNativeMap && Material)
				{
					auto* CachedDynamic = NativeEmissiveMaterials.Find(Material);
					if (!CachedDynamic)
					{
						FLinearColor Factor;
						UMaterialInstanceDynamic* NewDynamic = nullptr;
						if (Material->GetVectorParameterValue(EmissiveFactorParam, Factor, true)
							&& FMath::Max3(Factor.R, Factor.G, Factor.B) > 0.f)
						{
							NewDynamic = UMaterialInstanceDynamic::Create(Material, this);
							TrackEmissiveMaterial(*NewDynamic);
						}
						CachedDynamic = &NativeEmissiveMaterials.Add(Material, NewDynamic);
					}
					if (UMaterialInstanceDynamic* NativeDynamic = CachedDynamic->Get())
					{
						Component->SetMaterial(SlotIndex, NativeDynamic);
					}
				}
			}
			// CS2 maps are full of single-sided surfaces (ceilings facing into rooms, roofs
			// facing up). Seen from the sun they are back faces and would let light straight
			// through into interiors; make them block it from either side.
			Component->bCastShadowAsTwoSided = true;
			if (bBuildCollision)
			{
				Component->SetCollisionProfileName(UCollisionProfile::BlockAll_ProfileName);
				Component->SetCollisionObjectType(ECC_WorldStatic);
				Component->SetCollisionEnabled(ECollisionEnabled::QueryAndPhysics);
			}
			else
			{
				Component->SetCollisionEnabled(ECollisionEnabled::NoCollision);
			}
			Component->SetCanEverAffectNavigation(false);
			Component->SetupAttachment(RootComponent);
			Component->SetWorldTransform(World);
			Component->RegisterComponent();
			MeshComponents.Add(Component);
			if (Breakables)
			{
				Breakables->BindNode(NodeIndex, *Component);
			}
		}
		else
		{
			UE_LOG(LogC2UMap, Warning, TEXT("Mesh %d (node %s) failed to load"), Node.MeshIndex, *Node.Name);
		}
	}

	for (const int32 Child : Node.ChildrenIndices)
	{
		AddNodeRecursive(SourceAsset, Child, World, MeshCache, MaterialsConfig, SharedOrmTextures, Depth + 1);
	}
}

FBox AC2UMapActor::GetMapBounds() const
{
	FBox Bounds(ForceInit);
	for (const UStaticMeshComponent* Component : MeshComponents)
	{
		if (Component)
		{
			Bounds += Component->Bounds.GetBox();
		}
	}
	return Bounds;
}

void AC2UMapActor::InitializeBreakableTimeline(const C2U::FScene& Scene)
{
	if (Breakables)
	{
		if (UglTFRuntimeAsset* MeshAsset = GetProceduralMeshAsset())
		{
			Breakables->Initialize(*this, *MeshAsset, Scene);
		}
	}
}

void AC2UMapActor::SampleBreakables(double Tick)
{
	if (Breakables)
	{
		Breakables->Sample(Tick);
	}
}

void AC2UMapActor::ClearMap()
{
	if (StormWater)
	{
		StormWater->DestroyComponent();
		StormWater = nullptr;
	}
	if (StormWaterReflections)
	{
		StormWaterReflections->DestroyComponent();
		StormWaterReflections = nullptr;
	}
	bStormWaterAttempted = false;
	if (Breakables)
	{
		Breakables->Clear();
		Breakables.Reset();
	}
	for (UStaticMeshComponent* Component : MeshComponents)
	{
		if (Component)
		{
			Component->DestroyComponent();
		}
	}
	MeshComponents.Reset();
	bUsingNativeMap = false;
	NativeEmissiveMaterials.Reset();
	for (ULocalLightComponent* Light : Lights)
	{
		if (Light)
		{
			Light->DestroyComponent();
		}
	}
	Lights.Reset();
	LightLumens.Reset();
	EmissiveStrengths.Reset();
	FixtureDaylight = 0.f;
	if (ProceduralMeshAsset)
	{
		ProceduralMeshAsset->ClearCache();
		ProceduralMeshAsset = nullptr;
	}
}
