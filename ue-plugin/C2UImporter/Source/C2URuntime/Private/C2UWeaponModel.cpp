#include "C2UWeaponModel.h"
#include "C2UTextureCompression.h"
#include "C2UWeaponImportTask.h"
#include "C2UReplaySmoke.h"

#include "Async/Async.h"
#include "Components/PoseableMeshComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Dom/JsonObject.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "Engine/Texture2D.h"
#include "ImageUtils.h"
#include "GameFramework/Actor.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMisc.h"
#include "Misc/CoreDelegates.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "UObject/StrongObjectPtr.h"
#include "glTFRuntimeAnimationCurve.h"
#include "glTFRuntimeAsset.h"
#include "glTFRuntimeFunctionLibrary.h"

DEFINE_LOG_CATEGORY_STATIC(LogC2UWeaponModel, Log, All);

FQuat WeaponToAgentHalfTurn()
{
	return FQuat(FVector::UpVector, UE_PI);
}

FString C2UWeaponCacheKey(const FString& WeaponName)
{
	FString Key = WeaponName.TrimStartAndEnd().ToLower();
	if (Key.RemoveFromStart(TEXT("weapon_")))
	{
		return Key;
	}

	Key.ReplaceInline(TEXT(" "), TEXT(""));
	Key.ReplaceInline(TEXT("-"), TEXT(""));
	static const TMap<FString, FString> Aliases = {
		{TEXT("deserteagle"), TEXT("deagle")}, {TEXT("dualberettas"), TEXT("elite")},
		{TEXT("glock18"), TEXT("glock")},
		{TEXT("m4a4"), TEXT("m4a1")}, {TEXT("m4a1s"), TEXT("m4a1_silencer")},
		{TEXT("usps"), TEXT("usp_silencer")}, {TEXT("sg553"), TEXT("sg556")},
		{TEXT("p2000"), TEXT("hkp2000")}, {TEXT("cz75auto"), TEXT("cz75a")},
		{TEXT("r8revolver"), TEXT("revolver")}, {TEXT("ppbizon"), TEXT("bizon")},
		{TEXT("zeusx27"), TEXT("taser")}, {TEXT("highexplosivegrenade"), TEXT("hegrenade")},
		{TEXT("decoygrenade"), TEXT("decoy")}, {TEXT("incendiarygrenade"), TEXT("incgrenade")},
		{TEXT("c4explosive"), TEXT("c4")}, {TEXT("medishot"), TEXT("healthshot")},
		{TEXT("classicknife"), TEXT("knife_css")}, {TEXT("flipknife"), TEXT("knife_flip")},
		{TEXT("gutknife"), TEXT("knife_gut")}, {TEXT("karambit"), TEXT("knife_karambit")},
		{TEXT("m9bayonet"), TEXT("knife_m9_bayonet")}, {TEXT("huntsmanknife"), TEXT("knife_tactical")},
		{TEXT("falchionknife"), TEXT("knife_falchion")}, {TEXT("bowieknife"), TEXT("knife_survival_bowie")},
		{TEXT("butterflyknife"), TEXT("knife_butterfly")}, {TEXT("shadowdaggers"), TEXT("knife_push")},
		{TEXT("paracordknife"), TEXT("knife_cord")}, {TEXT("survivalknife"), TEXT("knife_canis")},
		{TEXT("ursusknife"), TEXT("knife_ursus")}, {TEXT("navajaknife"), TEXT("knife_gypsy_jackknife")},
		{TEXT("nomadknife"), TEXT("knife_outdoor")}, {TEXT("stilettoknife"), TEXT("knife_stiletto")},
		{TEXT("talonknife"), TEXT("knife_widowmaker")}, {TEXT("skeletonknife"), TEXT("knife_skeleton")},
		{TEXT("kukriknife"), TEXT("knife_kukri")},
	};
	if (const FString* Alias = Aliases.Find(Key))
	{
		return *Alias;
	}
	return Key;
}

namespace
{
// Only the two exporter manifests are retained, including failed parses at the same timestamp.
TSharedPtr<FJsonObject> ReadWeaponManifest(const FString& CacheDir, bool bInspect)
{
	struct FManifest
	{
		FString Path;
		FDateTime Timestamp;
		TSharedPtr<FJsonObject> Root;
	};
	static FManifest Manifests[2];
	FManifest& Cached = Manifests[bInspect ? 1 : 0];
	const FString Path = bInspect ? FPaths::Combine(CacheDir, TEXT("inspect"), TEXT("manifest.json"))
		: FPaths::Combine(CacheDir, TEXT("manifest.json"));
	const FDateTime Timestamp = IFileManager::Get().GetTimeStamp(*Path);
	if (Cached.Path != Path || Cached.Timestamp != Timestamp)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(C2U_ReadWeaponManifest);
		Cached = {Path, Timestamp, nullptr};
		FString Text;
		if (Timestamp != FDateTime::MinValue() && FFileHelper::LoadFileToString(Text, *Path))
		{
			FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Cached.Root);
		}
	}
	return Cached.Root;
}

// A bounded LRU keeps stale path keys from accumulating across imported recordings.
template <typename KeyType, typename ValueType, int32 Limit>
class TWeaponAssetCache
{
	struct FEntry
	{
		ValueType Value;
		uint64 LastUse;
	};
	TMap<KeyType, FEntry> Entries;
	uint64 UseCount = 0;

public:
	ValueType* Find(const KeyType& Key)
	{
		FEntry* Entry = Entries.Find(Key);
		if (Entry)
		{
			Entry->LastUse = ++UseCount;
			return &Entry->Value;
		}
		return nullptr;
	}

	ValueType& Add(const KeyType& Key, ValueType Value)
	{
		if (!Entries.Contains(Key) && Entries.Num() >= Limit)
		{
			const KeyType* Oldest = nullptr;
			uint64 OldestUse = MAX_uint64;
			for (const auto& Entry : Entries)
			{
				if (!Oldest || Entry.Value.LastUse < OldestUse)
				{
					Oldest = &Entry.Key;
					OldestUse = Entry.Value.LastUse;
				}
			}
			const KeyType Evicted = *Oldest;
			Entries.Remove(Evicted);
		}
		return Entries.Add(Key, FEntry{MoveTemp(Value), ++UseCount}).Value;
	}

	void Reset() { Entries.Empty(); }
};

FString ManifestAssetPath(const FJsonObject& Entry, const TCHAR* Field, const FString& CacheDir)
{
	FString RelativePath;
	if (!Entry.TryGetStringField(Field, RelativePath) || RelativePath.IsEmpty() || !FPaths::IsRelative(RelativePath))
	{
		return FString();
	}

	const FString Path = FPaths::ConvertRelativePathToFull(CacheDir, RelativePath);
	return FPaths::IsUnderDirectory(Path, CacheDir) ? Path : FString();
}

FString ManifestModelPath(const FJsonObject& Variants, const FString& Variant, const FString& CacheDir)
{
	const TSharedPtr<FJsonObject>* Entry = nullptr;
	return Variants.TryGetObjectField(Variant, Entry) ? ManifestAssetPath(**Entry, TEXT("gltf"), CacheDir) : FString();
}

// Source2Viewer puts Source forward along glTF +Z, which the default importer maps to -X.
const FTransform WeaponSourceToAnchor(FRotator(0.0, 180.0, 0.0));

struct FWeaponMeshNode
{
	FglTFRuntimeNode Node;
	FTransform Transform;
};

// The weapon model's root bone; the arms animation moves it with its "wpn" bone.
const TCHAR* const WeaponBoneName = TEXT("weapon");

bool CollectMeshNodes(FglTFRuntimeParser& Parser, int32 NodeIndex, const FTransform& Parent,
	TSet<int32>& Visited, TArray<FWeaponMeshNode>& MeshNodes, int32 Depth, TOptional<FTransform>& OutHandGrip,
	FString& OutRigName)
{
	FglTFRuntimeNode Node;
	if (Depth > 64 || Visited.Contains(NodeIndex) || !Parser.LoadNode(NodeIndex, Node) || !Node.Transform.IsValid())
	{
		return false;
	}
	Visited.Add(NodeIndex);
	const FTransform Transform = Node.Transform * Parent;
	if (Node.MeshIndex >= 0)
	{
		MeshNodes.Add({Node, Transform});
	}
	if (Node.Name.Equals(WeaponBoneName, ESearchCase::IgnoreCase))
	{
		OutHandGrip = Transform;
		FglTFRuntimeNode Rig;
		if (Node.ParentIndex != INDEX_NONE && Parser.LoadNode(Node.ParentIndex, Rig))
		{
			OutRigName = Rig.Name;
		}
	}
	for (int32 Child : Node.ChildrenIndices)
	{
		if (!CollectMeshNodes(Parser, Child, Transform, Visited, MeshNodes, Depth + 1, OutHandGrip, OutRigName))
		{
			return false;
		}
	}
	return true;
}

struct FWeaponMesh
{
	TWeakObjectPtr<UObject> Mesh;
	FTransform Transform;
};

struct FCachedWeaponMeshes
{
	FDateTime Timestamp;
	TArray<FWeaponMesh> Meshes;
	TOptional<FTransform> HandGrip;
	FString RigName;
	bool bImportFailed = false;
};

struct FSourceLiquid
{
	double FillHeight = 0.581;
	double WaterLine = 0.598;
	double GlassTransmission = 1.0;
	double LiquidTransmission = 0.75;
	double Roughness = 0.195;
};

struct FFloatAccessor
{
	FglTFRuntimeBlob Blob;
	int64 Stride = 0;
	int64 Count = 0;

	bool Read(FglTFRuntimeParser& Parser, int32 Index, int64 ExpectedElements)
	{
		int64 Type, Elements, ElementSize;
		bool bNormalized;
		return Parser.GetAccessor(Index, Type, Stride, Elements, ElementSize, Count, bNormalized, Blob, nullptr)
			&& Blob.Data && Type == 5126 && Elements == ExpectedElements && Count > 0 && Count <= 200000
			&& ElementSize == static_cast<int64>(sizeof(float)) && Stride >= Elements * ElementSize
			&& Blob.Num >= Elements * ElementSize && (Count - 1) <= (Blob.Num - Elements * ElementSize) / Stride;
	}

	float Get(int64 Vertex, int32 Component) const
	{
		float Value;
		FMemory::Memcpy(&Value, Blob.Data + Vertex * Stride + Component * sizeof(float), sizeof(float));
		return Value;
	}
};

constexpr int32 BottleTransmissionSize = 512;

struct FBottleTransmission
{
	int32 TextureIndex;
	TArray<FColor> Pixels;
};

// The liquid material is the original bottle shell. Its custom Source shader paints the
// fill line on that shell rather than providing a second glTF liquid primitive. Project the
// rest-pose fill height into its original UV islands and modulate with the Source liquid mask.
TArray<FColor> MakeBottleTransmission(FglTFRuntimeParser& Parser, int32 MaterialIndex, const FSourceLiquid& Liquid,
	const FImage& Mask)
{
	constexpr int32 Resolution = BottleTransmissionSize;
	const TArray<TSharedPtr<FJsonValue>>* Meshes = nullptr;
	if (!Parser.GetJsonRoot()->TryGetArrayField(TEXT("meshes"), Meshes) || Mask.SizeX <= 0 || Mask.SizeY <= 0)
	{
		return {};
	}
	TArray<FColor> Pixels;
	Pixels.Init(FColor::White, Resolution * Resolution);
	bool bPainted = false;
	for (const TSharedPtr<FJsonValue>& Mesh : *Meshes)
	{
		const TSharedPtr<FJsonObject> Object = Mesh->AsObject();
		const TArray<TSharedPtr<FJsonValue>>* Primitives = nullptr;
		if (!Object || !Object->TryGetArrayField(TEXT("primitives"), Primitives))
		{
			continue;
		}
		for (const TSharedPtr<FJsonValue>& Entry : *Primitives)
		{
			const TSharedPtr<FJsonObject> Primitive = Entry->AsObject();
			const TSharedPtr<FJsonObject>* Attributes = nullptr;
			int32 Material = INDEX_NONE, Position = INDEX_NONE, UV = INDEX_NONE, Index = INDEX_NONE;
			if (!Primitive || !Primitive->TryGetNumberField(TEXT("material"), Material) || Material != MaterialIndex
				|| !Primitive->TryGetObjectField(TEXT("attributes"), Attributes)
				|| !(*Attributes)->TryGetNumberField(TEXT("POSITION"), Position)
				|| !(*Attributes)->TryGetNumberField(TEXT("TEXCOORD_0"), UV)
				|| !Primitive->TryGetNumberField(TEXT("indices"), Index))
			{
				continue;
			}
			FFloatAccessor Positions, UVs;
			FglTFRuntimeBlob Indices;
			int64 Type, Stride, Elements, ElementSize, Count;
			bool bNormalized;
			if (!Positions.Read(Parser, Position, 3) || !UVs.Read(Parser, UV, 2) || Positions.Count != UVs.Count
				|| !Parser.GetAccessor(Index, Type, Stride, Elements, ElementSize, Count, bNormalized, Indices, nullptr)
				|| !Indices.Data || Elements != 1 || Count < 3 || Count > 300000
				|| !((Type == 5123 && ElementSize == 2) || (Type == 5125 && ElementSize == 4))
				|| Stride < ElementSize || Indices.Num < ElementSize || (Count - 1) > (Indices.Num - ElementSize) / Stride)
			{
				continue;
			}
			double Bottom = TNumericLimits<double>::Max();
			double Top = -Bottom;
			for (int64 I = 0; I < Positions.Count; ++I)
			{
				const double Height = Positions.Get(I, 1); // glTF Y-up, before UE import.
				if (FMath::IsFinite(Height))
				{
					Bottom = FMath::Min(Bottom, Height);
					Top = FMath::Max(Top, Height);
				}
			}
			if (Top - Bottom <= UE_SMALL_NUMBER)
			{
				continue;
			}
			for (int64 Triangle = 0; Triangle + 2 < Count; Triangle += 3)
			{
				FVector2D Texels[3];
				double Heights[3];
				bool bValid = true;
				for (int32 Corner = 0; Corner < 3; ++Corner)
				{
					const uint8* Bytes = Indices.Data + (Triangle + Corner) * Stride;
					uint32 Vertex = 0;
					FMemory::Memcpy(&Vertex, Bytes, ElementSize);
					if (Vertex >= static_cast<uint64>(Positions.Count))
					{
						bValid = false;
						break;
					}
					Texels[Corner] = FVector2D(UVs.Get(Vertex, 0), UVs.Get(Vertex, 1)) * Resolution;
					Heights[Corner] = (Positions.Get(Vertex, 1) - Bottom) / (Top - Bottom);
					bValid = bValid && !Texels[Corner].ContainsNaN() && FMath::IsFinite(Heights[Corner]);
				}
				if (!bValid)
				{
					continue;
				}
				const auto Cross = [](FVector2D A, FVector2D B) { return A.X * B.Y - A.Y * B.X; };
				const FVector2D E1 = Texels[1] - Texels[0], E2 = Texels[2] - Texels[0];
				const double Area = Cross(E1, E2);
				if (FMath::Abs(Area) <= UE_SMALL_NUMBER)
				{
					continue;
				}
				const auto Pixel = [](double Value) { return FMath::FloorToInt(FMath::Clamp(Value, 0.0, double(Resolution - 1))); };
				const int32 X0 = Pixel(FMath::Min3(Texels[0].X, Texels[1].X, Texels[2].X));
				const int32 X1 = Pixel(FMath::Max3(Texels[0].X, Texels[1].X, Texels[2].X));
				const int32 Y0 = Pixel(FMath::Min3(Texels[0].Y, Texels[1].Y, Texels[2].Y));
				const int32 Y1 = Pixel(FMath::Max3(Texels[0].Y, Texels[1].Y, Texels[2].Y));
				for (int32 Y = Y0; Y <= Y1; ++Y)
				{
					for (int32 X = X0; X <= X1; ++X)
					{
						const FVector2D D = FVector2D(X + 0.5, Y + 0.5) - Texels[0];
						const double U = Cross(D, E2) / Area, V = Cross(E1, D) / Area;
						if (U < 0.0 || V < 0.0 || U + V > 1.0)
						{
							continue;
						}
						const double H = (1.0 - U - V) * Heights[0] + U * Heights[1] + V * Heights[2];
						const double MaskValue = Mask.GetOnePixelLinear((2 * X + 1) * Mask.SizeX / (2 * Resolution),
							(2 * Y + 1) * Mask.SizeY / (2 * Resolution)).R;
						const double Fill = 1.0 - FMath::SmoothStep(Liquid.FillHeight - 0.008, Liquid.FillHeight + 0.008, H);
						const double Meniscus = (1.0 - FMath::SmoothStep(0.0, 0.008, FMath::Abs(H - Liquid.FillHeight))) * Liquid.WaterLine;
						const double Transmission = FMath::Lerp(Liquid.GlassTransmission, Liquid.LiquidTransmission,
							FMath::Clamp((Fill + Meniscus) * MaskValue, 0.0, 1.0));
						const uint8 Grey = uint8(FMath::RoundToInt(255.0 * Transmission));
						FColor& Color = Pixels[Y * Resolution + X];
						if (Grey < Color.R)
						{
							Color = FColor(Grey, Grey, Grey, 255);
						}
						bPainted = true;
					}
				}
			}
		}
	}
	if (!bPainted)
	{
		Pixels.Reset();
	}
	return Pixels;
}

void PrepareBottleMaterials(FglTFRuntimeParser& Parser, TArray<FBottleTransmission>& Textures)
{
	const TSharedPtr<FJsonObject> Root = Parser.GetJsonRoot();
	const TArray<TSharedPtr<FJsonValue>>* Materials = nullptr;
	if (!Root->TryGetArrayField(TEXT("materials"), Materials))
	{
		return;
	}
	for (int32 Index = 0; Index < Materials->Num(); ++Index)
	{
		const TSharedPtr<FJsonObject> Material = (*Materials)[Index]->AsObject();
		const TSharedPtr<FJsonObject>* Extras = nullptr;
		const TSharedPtr<FJsonObject>* Vmat = nullptr;
		const TSharedPtr<FJsonObject>* Pbr = nullptr;
		FString MaterialName, Shader;
		if (!Material || !Material->TryGetObjectField(TEXT("extras"), Extras) || !(*Extras)->TryGetObjectField(TEXT("vmat"), Vmat)
			|| !(*Vmat)->TryGetStringField(TEXT("Name"), MaterialName)
			|| !MaterialName.Equals(TEXT("weapons/models/grenade/molotov/materials/weapon_molotov_liquid.vmat"), ESearchCase::IgnoreCase)
			|| !(*Vmat)->TryGetStringField(TEXT("ShaderName"), Shader) || Shader != TEXT("csgo_simple_liquid.vfx")
			|| !Material->TryGetObjectField(TEXT("pbrMetallicRoughness"), Pbr))
		{
			continue;
		}
		const TSharedPtr<FJsonObject>* ExistingExtensions = nullptr;
		TSharedPtr<FJsonObject> Extensions = Material->TryGetObjectField(TEXT("extensions"), ExistingExtensions)
			? *ExistingExtensions : MakeShared<FJsonObject>();
		if (Extensions->HasField(TEXT("KHR_materials_transmission")))
		{
			continue;
		}
		FSourceLiquid Liquid;
		const TSharedPtr<FJsonObject>* Params = nullptr;
		if ((*Vmat)->TryGetObjectField(TEXT("FloatParams"), Params))
		{
			const auto ReadFactor = [&](const TCHAR* Key, double& Factor)
			{
				double Value;
				if ((*Params)->TryGetNumberField(Key, Value) && FMath::IsFinite(Value))
				{
					Factor = FMath::Clamp(Value, 0.0, 1.0);
				}
			};
			ReadFactor(TEXT("g_flLiquidLevelHeight"), Liquid.FillHeight);
			ReadFactor(TEXT("g_flWaterLineStrength"), Liquid.WaterLine);
			ReadFactor(TEXT("g_flCubeRefractTransparency"), Liquid.GlassTransmission);
			ReadFactor(TEXT("g_flCubeRefractLiquidTransparency"), Liquid.LiquidTransmission);
			ReadFactor(TEXT("g_flLiquidRoughness"), Liquid.Roughness);
		}
		TSharedRef<FJsonObject> Transmission = MakeShared<FJsonObject>();
		FString MaskPath;
		{
			// Different cached variants can ask the local exporter for the same mask.
			static FCriticalSection MaskExportLock;
			FScopeLock Lock(&MaskExportLock);
			MaskPath = C2U::LoadReplayVisualAsset(
				TEXT("weapons/models/grenade/molotov/materials/molotov_liquid_mask_tga_c1335fba.png"),
				TEXT("weapons/models/grenade/molotov/materials/molotov_liquid_mask_tga_c1335fba.vtex_c"));
		}
		FImage Mask;
		TArray64<uint8> MaskBytes;
		TArray<FColor> Pixels;
		if (!MaskPath.IsEmpty() && FFileHelper::LoadFileToArray(MaskBytes, *MaskPath)
			&& FImageUtils::DecompressImage(MaskBytes.GetData(), MaskBytes.Num(), Mask))
		{
			Pixels = MakeBottleTransmission(Parser, Index, Liquid, Mask);
		}
		const bool bHasMask = !Pixels.IsEmpty();
		if (bHasMask)
		{
			const TArray<TSharedPtr<FJsonValue>>* GltfTextures = nullptr;
			const int32 TextureIndex = (Root->TryGetArrayField(TEXT("textures"), GltfTextures) ? GltfTextures->Num() : 0) + Index;
			Textures.Add({TextureIndex, MoveTemp(Pixels)});
			TSharedRef<FJsonObject> TextureInfo = MakeShared<FJsonObject>();
			TextureInfo->SetNumberField(TEXT("index"), TextureIndex);
			Transmission->SetObjectField(TEXT("transmissionTexture"), TextureInfo);
			Transmission->SetNumberField(TEXT("transmissionFactor"), 1.0);
		}
		else
		{
			Transmission->SetNumberField(TEXT("transmissionFactor"), FMath::Lerp(Liquid.GlassTransmission, Liquid.LiquidTransmission, Liquid.FillHeight));
		}
		Extensions->SetObjectField(TEXT("KHR_materials_transmission"), Transmission);
		Material->SetObjectField(TEXT("extensions"), Extensions);
		(*Pbr)->RemoveField(TEXT("metallicRoughnessTexture"));
		(*Pbr)->SetNumberField(TEXT("metallicFactor"), 0.0);
		(*Pbr)->SetNumberField(TEXT("roughnessFactor"), Liquid.Roughness);
		UE_LOG(LogC2UWeaponModel, Log, TEXT("Source 2 Molotov glass/liquid: fill %.3f, roughness %.3f, mask %s"),
			Liquid.FillHeight, Liquid.Roughness, bHasMask ? TEXT("loaded") : TEXT("unavailable; uniform transmission"));
	}
}

}

// Everything a weapon import needs before its meshes are built: the parsed asset, the mesh
// nodes to load (in order) and the material configs. Shared by the sync and async imports.
struct FAsyncWeaponImport
{
	FString Path;
	FDateTime Timestamp;
	TArray<FWeaponMeshNode> Nodes;
	int32 Next = 0;
	FCachedWeaponMeshes Result;
	FglTFRuntimeStaticMeshConfig StaticConfig;
	FglTFRuntimeSkeletalMeshConfig SkeletalConfig;
	TArray<FBottleTransmission> PreparedBottleTextures;
	TArray<TStrongObjectPtr<UTexture2D>> BottleTextures;
	TArray<TWeakObjectPtr<UC2UWeaponModel>> Waiters;
};

namespace
{
bool PrepareWeaponImport(FglTFRuntimeParser& Parser, FAsyncWeaponImport& Out)
{
	TArray<FglTFRuntimeScene> Scenes;
	if (!Parser.LoadScenes(Scenes))
	{
		return false;
	}
	int32 SceneIndex = 0;
	Parser.GetJsonRoot()->TryGetNumberField(TEXT("scene"), SceneIndex);
	if (!Scenes.IsValidIndex(SceneIndex))
	{
		return false;
	}

	TSet<int32> Visited;
	TArray<FWeaponMeshNode> MeshNodes;
	for (int32 RootIndex : Scenes[SceneIndex].RootNodesIndices)
	{
		if (!CollectMeshNodes(Parser, RootIndex, WeaponSourceToAnchor, Visited, MeshNodes, 0, Out.Result.HandGrip, Out.Result.RigName))
		{
			return false;
		}
	}

	TSet<FName> NodeNames;
	for (const FWeaponMeshNode& Entry : MeshNodes)
	{
		NodeNames.Add(FName(*Entry.Node.Name));
	}

	for (const FWeaponMeshNode& Entry : MeshNodes)
	{
		FString BodyName = Entry.Node.Name;
		if (BodyName.RemoveFromEnd(TEXT(".body_legacy")) && NodeNames.Contains(FName(*(BodyName + TEXT(".body_hd")))))
		{
			continue;
		}
		Out.Nodes.Add(Entry);
	}
	if (Out.Nodes.IsEmpty())
	{
		return false;
	}
	PrepareBottleMaterials(Parser, Out.PreparedBottleTextures);
	return true;
}

void ConfigureWeaponImport(FAsyncWeaponImport& Import)
{
	// CompressMeshTextures keeps the full 4096 resolution of skin composites.
	auto& Materials = Import.StaticConfig.MaterialsConfig;
	Materials.ImagesConfig.MaxWidth = 4096;
	Materials.ImagesConfig.MaxHeight = 4096;
	Materials.bLoadMipMaps = true;
	for (const FBottleTransmission& Bottle : Import.PreparedBottleTextures)
	{
		const TConstArrayView64<uint8> Bytes(reinterpret_cast<const uint8*>(Bottle.Pixels.GetData()),
			Bottle.Pixels.Num() * sizeof(FColor));
		UTexture2D* Texture = UTexture2D::CreateTransient(BottleTransmissionSize, BottleTransmissionSize, PF_B8G8R8A8, NAME_None, Bytes);
		if (Texture)
		{
			Texture->SRGB = false;
			Texture->AddressX = TA_Clamp;
			Texture->AddressY = TA_Clamp;
			Texture->UpdateResource();
			Import.BottleTextures.Emplace(Texture);
			Materials.TexturesOverrideMap.Add(Bottle.TextureIndex, Texture);
		}
	}
	Import.PreparedBottleTextures.Reset();
	Import.SkeletalConfig.MaterialsConfig = Materials;
	// glTFRuntime's skeletal mesh cache is keyed by mesh index alone. Keep distinct skins separate.
	Import.SkeletalConfig.CacheMode = EglTFRuntimeCacheMode::None;
}

bool ImportMeshes(const FString& Path, TArray<FWeaponMesh>& OutMeshes, TOptional<FTransform>& OutHandGrip,
	FString& OutRigName)
{
	const FglTFRuntimeConfig Config;
	TStrongObjectPtr<UglTFRuntimeAsset> Asset(UglTFRuntimeFunctionLibrary::glTFLoadAssetFromFilename(Path, false, Config));
	FAsyncWeaponImport Import;
	if (!Asset || !PrepareWeaponImport(*Asset->GetParser(), Import))
	{
		return false;
	}
	ConfigureWeaponImport(Import);
	for (const FWeaponMeshNode& Entry : Import.Nodes)
	{
		const FglTFRuntimeNode& Node = Entry.Node;
		UObject* Mesh = Node.SkinIndex >= 0
			? static_cast<UObject*>(Asset->LoadSkeletalMesh(Node.MeshIndex, Node.SkinIndex, Import.SkeletalConfig))
			: static_cast<UObject*>(Asset->LoadStaticMesh(Node.MeshIndex, Import.StaticConfig));
		if (!Mesh)
		{
			return false;
		}
		C2U::CompressMeshTextures(Mesh);
		OutMeshes.Add({Mesh, Entry.Transform});
	}
	OutHandGrip = Import.Result.HandGrip;
	OutRigName = Import.Result.RigName;
	return !OutMeshes.IsEmpty();
}

// Imported weapon models by path. Weak meshes: nothing stays loaded once no component shows it.
TWeaponAssetCache<FString, FCachedWeaponMeshes, 128>& WeaponMeshCache()
{
	static TWeaponAssetCache<FString, FCachedWeaponMeshes, 128> Cache;
	return Cache;
}

using FWeaponFileVersion = TPair<FString, FDateTime>;

TMap<FWeaponFileVersion, TStrongObjectPtr<UC2UWeaponImportTask>>& PendingWeaponImports()
{
	static TMap<FWeaponFileVersion, TStrongObjectPtr<UC2UWeaponImportTask>> Pending;
	return Pending;
}

TArray<FWeaponFileVersion> GQueuedWeaponImports;
int32 GActiveWeaponImports = 0;
constexpr int32 MaxActiveWeaponImports = 2;
bool GAsyncWeaponImports = false;

enum class EInspectJoint : uint8
{
	Weapon, Muzzle, WristLeft, WristRight, ElbowLeft, ElbowRight,
	ShoulderLeft, ShoulderRight, UpperArmLeft, UpperArmRight, Count
};

const TCHAR* const InspectJointNames[] = {
	TEXT("wpn"), TEXT("wpnTip"), TEXT("hand_L"), TEXT("hand_R"), TEXT("arm_lower_L"), TEXT("arm_lower_R"),
	TEXT("armUpperShoulder_L"), TEXT("armUpperShoulder_R"), TEXT("arm_upper_L"), TEXT("arm_upper_R")
};
static_assert(UE_ARRAY_COUNT(InspectJointNames) == static_cast<int32>(EInspectJoint::Count));

struct FInspectNode
{
	int32 ParentIndex;
	FTransform Rest;
	TStrongObjectPtr<UglTFRuntimeAnimationCurve> Curve;

	FTransform SampleLocal(float Time) const
	{
		return Curve ? Curve->GetTransformValue(Time) : Rest;
	}
};

struct FInspectTracks
{
	TMap<int32, FInspectNode> Nodes;
	TMap<EInspectJoint, int32> Joints;
	TMap<FName, FInspectNode> Fingers;
	TMap<FString, TMap<FName, FInspectNode>> WeaponRigs;
	float Duration = 0.0f;

	void SampleWeaponBones(const FString& ModelRigName, float Time, TMap<FName, FTransform>& Out) const
	{
		for (const auto& Rig : WeaponRigs)
		{
			// The model adds a type prefix such as weapon_pist_ or weapon_rif_.
			if (!ModelRigName.Equals(Rig.Key, ESearchCase::IgnoreCase)
				&& !ModelRigName.EndsWith(TEXT("_") + Rig.Key, ESearchCase::IgnoreCase))
			{
				continue;
			}
			for (const auto& Bone : Rig.Value)
			{
				const FTransform Local = Bone.Value.SampleLocal(Time);
				if (Local.IsValid())
				{
					Out.Add(Bone.Key, Local);
				}
			}
		}
	}

	TOptional<FTransform> Sample(EInspectJoint Joint, float Time) const
	{
		const int32* Index = Joints.Find(Joint);
		if (!Index)
		{
			return {};
		}

		FTransform Transform = FTransform::Identity;
		for (const FInspectNode* Node = Nodes.Find(*Index); Node; Node = Nodes.Find(Node->ParentIndex))
		{
			const FTransform Local = Node->SampleLocal(Time);
			if (!Local.IsValid())
			{
				return {};
			}
			Transform = Transform * Local;
		}
		// Source2Viewer exports the camera frame as the identity viewmodel root and puts
		// the animated root_motion beneath it. The source view faces glTF +Z. Default
		// glTFRuntime followed by the yaw half turn maps (x,y,z) metres to 100 * (z,-x,y) cm.
		return Transform * WeaponSourceToAnchor;
	}
};

bool ReadInspectTracks(UglTFRuntimeAsset& Asset, FInspectTracks& OutTracks, bool bFirstPerson = false)
{
	FglTFRuntimeNode Root;
	if (!Asset.GetNodeByName(TEXT("viewmodel"), Root))
	{
		return false;
	}
	const auto ReadNode = [&](const FglTFRuntimeNode& Node)
	{
		TStrongObjectPtr<UglTFRuntimeAnimationCurve> Curve(Asset.LoadNodeAnimationCurve(Node.Index));
		if (Curve && Curve->glTFCurveAnimationIndex == 0)
		{
			OutTracks.Duration = FMath::Max(OutTracks.Duration, Curve->glTFCurveAnimationDuration);
		}
		else
		{
			Curve.Reset();
		}
		return FInspectNode{Node.ParentIndex, Node.Transform, MoveTemp(Curve)};
	};

	const int32 JointCount = bFirstPerson ? UE_ARRAY_COUNT(InspectJointNames) : static_cast<int32>(EInspectJoint::ShoulderLeft);
	for (int32 Index = 0; Index < JointCount; ++Index)
	{
		FglTFRuntimeNode Node;
		if (!Asset.GetNodeByName(InspectJointNames[Index], Node))
		{
			continue;
		}

		const int32 JointIndex = Node.Index;
		TArray<FglTFRuntimeNode> Chain;
		while (Node.Index != Root.Index && Chain.Num() < 64 && Node.ParentIndex != INDEX_NONE)
		{
			Chain.Add(Node);
			if (!Asset.GetNode(Node.ParentIndex, Node))
			{
				break;
			}
		}
		if (Node.Index != Root.Index)
		{
			continue;
		}

		OutTracks.Joints.Add(static_cast<EInspectJoint>(Index), JointIndex);
		for (const FglTFRuntimeNode& Link : Chain)
		{
			if (!OutTracks.Nodes.Contains(Link.Index))
			{
				OutTracks.Nodes.Add(Link.Index, ReadNode(Link));
			}
		}
	}
	const int32* WeaponIndex = OutTracks.Joints.Find(EInspectJoint::Weapon);
	if (!WeaponIndex || (!bFirstPerson && !OutTracks.Nodes.FindChecked(*WeaponIndex).Curve.IsValid()))
	{
		return false;
	}

	const TArray<FglTFRuntimeNode> Nodes = Asset.GetNodes();
	for (const FglTFRuntimeNode& Node : Nodes)
	{
		if (bFirstPerson && Node.Name.StartsWith(TEXT("finger_")))
		{
			OutTracks.Fingers.Add(FName(*Node.Name), ReadNode(Node));
		}
		if (!Node.Name.Equals(WeaponBoneName, ESearchCase::IgnoreCase) || !Nodes.IsValidIndex(Node.ParentIndex))
		{
			continue;
		}

		const FglTFRuntimeNode& Rig = Nodes[Node.ParentIndex];
		// Source2Viewer exports the secondary weapon rig as a separate root, aligned to wpn
		// by the game. Only animate its descendants. The weapon bone is our attachment origin.
		if (Rig.Index == Root.Index || Rig.ParentIndex != INDEX_NONE)
		{
			continue;
		}
		TMap<FName, FInspectNode>& Bones = OutTracks.WeaponRigs.FindOrAdd(Rig.Name);
		TArray<int32> Pending = Node.ChildrenIndices;
		TSet<int32> Visited;
		while (!Pending.IsEmpty())
		{
			const int32 BoneIndex = Pending.Pop(EAllowShrinking::No);
			if (!Nodes.IsValidIndex(BoneIndex) || BoneIndex == Node.Index || Visited.Contains(BoneIndex))
			{
				continue;
			}
			Visited.Add(BoneIndex);
			const FglTFRuntimeNode& Bone = Nodes[BoneIndex];
			FInspectNode Track = ReadNode(Bone);
			if (Track.Curve)
			{
				Bones.Add(FName(*Bone.Name), MoveTemp(Track));
			}
			Pending.Append(Bone.ChildrenIndices);
		}
	}
	return true;
}

bool ReadInspectTracks(const FString& Path, FInspectTracks& OutTracks, bool bFirstPerson = false)
{
	const FglTFRuntimeConfig Config;
	TStrongObjectPtr<UglTFRuntimeAsset> Asset(UglTFRuntimeFunctionLibrary::glTFLoadAssetFromFilename(Path, false, Config));
	return Asset && ReadInspectTracks(*Asset.Get(), OutTracks, bFirstPerson);
}

// Apply the joint's change in orientation in anchor axes and move by the change in position.
FTransform InspectDelta(const FTransform& Sample, const FTransform& Idle)
{
	return FTransform((Sample.GetRotation() * Idle.GetRotation().Inverse()).GetNormalized(),
		Sample.GetLocation() - Idle.GetLocation());
}
}

struct FC2UFirstPersonClip
{
	FInspectTracks Tracks;
};

namespace
{
template <typename AssetType>
struct FCachedAnimation
{
	FDateTime Timestamp;
	TSharedPtr<const AssetType> Asset;
};

using FCachedFirstPersonClip = FCachedAnimation<FC2UFirstPersonClip>;

TWeaponAssetCache<FString, FCachedFirstPersonClip, 16>& WarmFirstPersonClips()
{
	static TWeaponAssetCache<FString, FCachedFirstPersonClip, 16> Cache;
	[[maybe_unused]] static const FDelegateHandle ExitHandle =
		FCoreDelegates::OnEnginePreExit.AddStatic(&UC2UWeaponModel::ReleaseWarmAnimationCache);
	return Cache;
}

uint64 GAnimationCacheGeneration = 0;

// The parser owns the warmed buffer bytes. The worker hands it to the game thread
// before any UObjects or animation curves are constructed.
TSharedPtr<FglTFRuntimeParser> ReadAnimationFile(const FString& Path)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(C2U_ReadWeaponAnimationFile);
	const FglTFRuntimeConfig Config;
	TSharedPtr<FglTFRuntimeParser> Parser = FglTFRuntimeParser::FromFilename(Path, Config);
	const TArray<TSharedPtr<FJsonValue>>* Buffers = nullptr;
	if (Parser && Parser->GetJsonRoot()->TryGetArrayField(TEXT("buffers"), Buffers))
	{
		for (int32 Index = 0; Index < Buffers->Num(); ++Index)
		{
			FglTFRuntimeBlob Buffer;
			if (!Parser->GetBuffer(Index, Buffer))
			{
				return nullptr;
			}
		}
	}
	return Parser;
}

template <typename AssetType, int32 Limit>
void RequestAnimation(const FWeaponFileVersion& Version,
	TWeaponAssetCache<FString, FCachedAnimation<AssetType>, Limit>& Cache,
	TSharedPtr<const AssetType> (*Build)(UglTFRuntimeAsset&),
	TFunction<void(TSharedPtr<const AssetType>, bool)> Complete)
{
	using FCompletion = TFunction<void(TSharedPtr<const AssetType>, bool)>;
	using FRequest = TPair<uint64, FWeaponFileVersion>;
	static TMap<FRequest, TArray<FCompletion>> Pending;
	const FRequest Request(GAnimationCacheGeneration, Version);
	TArray<FCompletion>& Waiters = Pending.FindOrAdd(Request);
	Waiters.Add(MoveTemp(Complete));
	if (Waiters.Num() > 1)
	{
		return;
	}

	Async(EAsyncExecution::ThreadPool, [Request, &Cache, Build]
	{
		TSharedPtr<FglTFRuntimeParser> Parser = ReadAnimationFile(Request.Value.Key);
		AsyncTask(ENamedThreads::GameThread, [Request, &Cache, Build, Parser = MoveTemp(Parser)]
		{
			TArray<FCompletion> Finished;
			Pending.RemoveAndCopyValue(Request, Finished);
			const FString& Path = Request.Value.Key;
			const FDateTime& Timestamp = Request.Value.Value;
			const bool bCurrent = Request.Key == GAnimationCacheGeneration
				&& Timestamp == IFileManager::Get().GetTimeStamp(*Path);
			TSharedPtr<const AssetType> Result;
			if (bCurrent)
			{
				if (Parser)
				{
					TStrongObjectPtr<UglTFRuntimeAsset> Asset(NewObject<UglTFRuntimeAsset>());
					Asset->SetParser(Parser.ToSharedRef());
					Result = Build(*Asset.Get());
				}
				Cache.Add(Path, {Timestamp, Result});
			}
			for (const FCompletion& Callback : Finished)
			{
				Callback(Result, bCurrent);
			}
		});
	});
}

TSharedPtr<const FC2UFirstPersonClip> BuildFirstPersonClip(UglTFRuntimeAsset& Asset)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(C2U_BuildFirstPersonClip);
	TSharedRef<FC2UFirstPersonClip> Clip = MakeShared<FC2UFirstPersonClip>();
	if (ReadInspectTracks(Asset, Clip->Tracks, true) && FMath::IsFinite(Clip->Tracks.Duration))
	{
		return Clip;
	}
	return nullptr;
}
}

void UC2UWeaponModel::ReleaseWarmAnimationCache()
{
	++GAnimationCacheGeneration;
	WarmFirstPersonClips().Reset();
}

struct FC2UWeaponInspectClip
{
	FInspectTracks Tracks;
	TSharedPtr<const FC2UFirstPersonClip> FirstPerson;
	TMap<EInspectJoint, FTransform> Neutral;

	const FInspectTracks& GetTracks() const { return FirstPerson ? FirstPerson->Tracks : Tracks; }

	TOptional<FTransform> SampleDelta(EInspectJoint Joint, float Time) const
	{
		const FTransform* Idle = Neutral.Find(Joint);
		const TOptional<FTransform> Pose = GetTracks().Sample(Joint, Time);
		return Idle && Pose.IsSet() ? TOptional<FTransform>(InspectDelta(Pose.GetValue(), *Idle)) : TOptional<FTransform>();
	}
};

UC2UWeaponModel::UC2UWeaponModel()
{
	PrimaryComponentTick.bCanEverTick = false;
}

FString UC2UWeaponModel::DefaultCacheDirectory()
{
	const FString LocalAppData = FPlatformMisc::GetEnvironmentVariable(TEXT("LOCALAPPDATA"));
	const FString Base = LocalAppData.IsEmpty() ? FPaths::ProjectSavedDir() : LocalAppData;
	return FPaths::ConvertRelativePathToFull(FPaths::Combine(Base, TEXT("C2U"), TEXT("weapons")));
}

FString UC2UWeaponModel::MakeSkinKey(uint32 PaintKit, float Wear, uint32 Seed)
{
	uint32 WearBits;
	FMemory::Memcpy(&WearBits, &Wear, sizeof(WearBits));
	return FString::Printf(TEXT("%u_%08x_%u"), PaintKit, WearBits, Seed);
}

bool UC2UWeaponModel::LoadWeapon(const FString& WeaponName, const FString& SkinKey)
{
	const FString Key = C2UWeaponCacheKey(WeaponName);
	const FString CacheDir = DefaultCacheDirectory();
	const TSharedPtr<FJsonObject> Root = Key.IsEmpty() ? nullptr : ReadWeaponManifest(CacheDir, false);
	const TSharedPtr<FJsonObject>* Weapons = nullptr;
	const TSharedPtr<FJsonObject>* Weapon = nullptr;
	int32 Version = 0;
	if (!Root
		|| !Root->TryGetNumberField(TEXT("version"), Version) || Version != 1
		|| !Root->TryGetObjectField(TEXT("weapons"), Weapons) || !(*Weapons)->TryGetObjectField(Key, Weapon))
	{
		ClearModel();
		return false;
	}

	const TSharedPtr<FJsonObject>* Skins = nullptr;
	if (!SkinKey.IsEmpty() && (*Weapon)->TryGetObjectField(TEXT("skins"), Skins))
	{
		const FString SkinPath = ManifestModelPath(**Skins, SkinKey, CacheDir);
		if (TryLoadModelFile(SkinPath))
		{
			PendingDefaultPath = IsModelPending() ? ManifestModelPath(**Weapon, TEXT("default"), CacheDir) : FString();
			SetInspectWeaponKey(Key);
			return true;
		}
	}
	if (!LoadModelFile(ManifestModelPath(**Weapon, TEXT("default"), CacheDir)))
	{
		return false;
	}
	SetInspectWeaponKey(Key);
	return true;
}

bool UC2UWeaponModel::LoadModelFile(const FString& GltfPath)
{
	if (TryLoadModelFile(GltfPath))
	{
		return true;
	}
	ClearModel();
	return false;
}

bool UC2UWeaponModel::TryLoadModelFile(const FString& GltfPath)
{
	if (GltfPath.IsEmpty() || !GetOwner())
	{
		return false;
	}

	const FString Path = FPaths::ConvertRelativePathToFull(GltfPath);
	const FDateTime Timestamp = IFileManager::Get().GetTimeStamp(*Path);
	if (Timestamp == FDateTime::MinValue())
	{
		return false;
	}
	if (LoadedPath == Path && LoadedTimestamp == Timestamp && !MeshComponents.IsEmpty())
	{
		return true;
	}

	// Do not retain heavyweight meshes/textures after the displaying components are gone.
	auto& MeshCache = WeaponMeshCache();
	const FCachedWeaponMeshes* Cached = MeshCache.Find(Path);
	if (!Cached || Cached->Timestamp != Timestamp || Cached->Meshes.ContainsByPredicate([](const FWeaponMesh& Entry)
		{
			return !Entry.Mesh.IsValid();
		}))
	{
		if (GAsyncWeaponImports)
		{
			// Viewer: import in the background and show the model when it is ready (the
			// hand holds nothing meanwhile) instead of stalling the frame for seconds.
			if (PendingPath != Path || PendingTimestamp != Timestamp)
			{
				ClearModel();
				PendingPath = Path;
				PendingTimestamp = Timestamp;
				StartAsyncImport(Path, Timestamp);
			}
			return true;
		}
		TRACE_CPUPROFILER_EVENT_SCOPE(C2U_ImportWeaponMesh);
		FCachedWeaponMeshes Imported;
		Imported.Timestamp = Timestamp;
		if (!ImportMeshes(Path, Imported.Meshes, Imported.HandGrip, Imported.RigName))
		{
			UE_LOG(LogC2UWeaponModel, Warning, TEXT("Could not load weapon model %s"), *Path);
			Imported.Meshes.Reset();
			Imported.bImportFailed = true;
		}
		Cached = &MeshCache.Add(Path, MoveTemp(Imported));
	}
	if (Cached->bImportFailed)
	{
		return false;
	}

	if (!MeshComponents.IsEmpty() || !LoadedPath.IsEmpty() || !PendingPath.IsEmpty())
	{
		ClearModel();
	}
	for (const FWeaponMesh& Entry : Cached->Meshes)
	{
		UMeshComponent* Component;
		if (USkeletalMesh* SkeletalMesh = Cast<USkeletalMesh>(Entry.Mesh.Get()))
		{
			if (bFirstPerson)
			{
				UPoseableMeshComponent* Poseable = NewObject<UPoseableMeshComponent>(GetOwner(), NAME_None, RF_Transient);
				Poseable->SetSkinnedAssetAndUpdate(SkeletalMesh);
				Component = Poseable;
			}
			else
			{
				USkeletalMeshComponent* Skeletal = NewObject<USkeletalMeshComponent>(GetOwner(), NAME_None, RF_Transient);
				Skeletal->SetSkeletalMesh(SkeletalMesh);
				Component = Skeletal;
			}
		}
		else if (UStaticMesh* StaticMesh = Cast<UStaticMesh>(Entry.Mesh.Get()))
		{
			UStaticMeshComponent* Static = NewObject<UStaticMeshComponent>(GetOwner(), NAME_None, RF_Transient);
			Static->SetStaticMesh(StaticMesh);
			Component = Static;
		}
		else
		{
			ClearModel();
			return false;
		}
		Component->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		Component->SetCanEverAffectNavigation(false);
		Component->SetGenerateOverlapEvents(false);
		Component->SetMobility(EComponentMobility::Movable);
		Component->SetupAttachment(this);
		Component->SetRelativeTransform(Entry.Transform);
		Component->SetVisibility(GetVisibleFlag());
		Component->SetHiddenInGame(bHiddenInGame);
		ConfigureMesh(*Component);
		MeshComponents.Add(Component);
		if (IsRegistered())
		{
			Component->RegisterComponent();
		}
	}
	LoadedPath = Path;
	LoadedTimestamp = Timestamp;
	WeaponBone = Cached->HandGrip;
	WeaponModelRigName = Cached->RigName;
	return true;
}

bool UC2UWeaponModel::LoadInspectAnimation(const FString& ClipPath, const FString& IdlePath)
{
	ResetInspectPose();
	InspectClip.Reset();
	InspectClipPath.Reset();
	InspectIdlePath.Reset();
	bTriedInspectManifest = true;
	if (ClipPath.IsEmpty() || IdlePath.IsEmpty())
	{
		return false;
	}

	const FString ClipFile = FPaths::ConvertRelativePathToFull(ClipPath);
	const FString IdleFile = FPaths::ConvertRelativePathToFull(IdlePath);
	if (!FPaths::FileExists(ClipFile) || !FPaths::FileExists(IdleFile))
	{
		return false;
	}

	struct FInspectCacheEntry
	{
		FDateTime ClipTimestamp;
		FDateTime IdleTimestamp;
		TWeakPtr<const FC2UWeaponInspectClip> Clip;
	};
	static TWeaponAssetCache<TPair<FString, FString>, FInspectCacheEntry, 32> Cache;
	const TPair<FString, FString> Key(ClipFile, IdleFile);
	const FDateTime ClipTimestamp = IFileManager::Get().GetTimeStamp(*ClipFile);
	const FDateTime IdleTimestamp = IFileManager::Get().GetTimeStamp(*IdleFile);
	if (const FInspectCacheEntry* Cached = Cache.Find(Key);
		Cached && Cached->ClipTimestamp == ClipTimestamp && Cached->IdleTimestamp == IdleTimestamp)
	{
		InspectClip = Cached->Clip.Pin();
		if (InspectClip)
		{
			return true;
		}
	}

	TSharedRef<FC2UWeaponInspectClip> Clip = MakeShared<FC2UWeaponInspectClip>();
	FInspectTracks Idle;
	if (!ReadInspectTracks(ClipFile, Clip->Tracks) || !FMath::IsFinite(Clip->Tracks.Duration)
		|| Clip->Tracks.Duration <= 0.0f || !ReadInspectTracks(IdleFile, Idle))
	{
		return false;
	}
	for (const auto& Joint : Idle.Joints)
	{
		if (const TOptional<FTransform> Pose = Idle.Sample(Joint.Key, 0.0f); Pose.IsSet())
		{
			Clip->Neutral.Add(Joint.Key, Pose.GetValue());
		}
	}
	if (!Clip->SampleDelta(EInspectJoint::Weapon, 0.0f).IsSet())
	{
		return false;
	}
	InspectClip = Clip;
	Cache.Add(Key, {ClipTimestamp, IdleTimestamp, TWeakPtr<const FC2UWeaponInspectClip>(InspectClip)});
	return true;
}

bool UC2UWeaponModel::ResolveInspectAnimation()
{
	if (!bTriedInspectManifest && !InspectWeaponKey.IsEmpty())
	{
		bTriedInspectManifest = true;
		const FString CacheDir = DefaultCacheDirectory();
		const TSharedPtr<FJsonObject> Root = ReadWeaponManifest(CacheDir, true);
		const TSharedPtr<FJsonObject>* Weapons = nullptr;
		const TSharedPtr<FJsonObject>* Weapon = nullptr;
		int32 Version = 0;
		if (Root && Root->TryGetNumberField(TEXT("version"), Version) && Version == 1
			&& Root->TryGetObjectField(TEXT("weapons"), Weapons) && (*Weapons)->TryGetObjectField(InspectWeaponKey, Weapon))
		{
			InspectClipPath = ManifestAssetPath(**Weapon, TEXT("gltf"), CacheDir);
			InspectIdlePath = ManifestAssetPath(**Weapon, TEXT("idle_gltf"), CacheDir);
		}
	}
	if (InspectClip || InspectClipPath.IsEmpty() || InspectIdlePath.IsEmpty())
	{
		return InspectClip.IsValid();
	}

	if (!GAsyncWeaponImports)
	{
		const FString Clip = MoveTemp(InspectClipPath);
		const FString Idle = MoveTemp(InspectIdlePath);
		return LoadInspectAnimation(Clip, Idle);
	}

	const TSharedPtr<const FC2UFirstPersonClip> Source = FindFirstPersonClip(InspectClipPath);
	const TSharedPtr<const FC2UFirstPersonClip> Idle = FindFirstPersonClip(InspectIdlePath);
	if (PendingFirstPersonClips.Contains(InspectClipPath) || PendingFirstPersonClips.Contains(InspectIdlePath))
	{
		return false;
	}
	InspectClipPath.Reset();
	InspectIdlePath.Reset();
	if (!Source || !Idle || Source->Tracks.Duration <= 0.0f)
	{
		return false;
	}
	const int32* Weapon = Source->Tracks.Joints.Find(EInspectJoint::Weapon);
	const int32* IdleWeapon = Idle->Tracks.Joints.Find(EInspectJoint::Weapon);
	if (!Weapon || !IdleWeapon || !Source->Tracks.Nodes.FindChecked(*Weapon).Curve || !Idle->Tracks.Nodes.FindChecked(*IdleWeapon).Curve)
	{
		return false;
	}
	TSharedRef<FC2UWeaponInspectClip> Clip = MakeShared<FC2UWeaponInspectClip>();
	Clip->FirstPerson = Source;
	for (const auto& Joint : Idle->Tracks.Joints)
	{
		if (const TOptional<FTransform> Pose = Idle->Tracks.Sample(Joint.Key, 0.0f))
		{
			Clip->Neutral.Add(Joint.Key, *Pose);
		}
	}
	if (!Clip->SampleDelta(EInspectJoint::Weapon, 0.0f))
	{
		return false;
	}
	InspectClip = Clip;
	return true;
}

const FC2UFirstPersonClip* UC2UWeaponModel::ResolveFirstPersonAnimation(EC2UFirstPersonAction Action)
{
	if (!bTriedFirstPersonManifest)
	{
		bTriedFirstPersonManifest = true;
		if (GAsyncWeaponImports)
		{
			ResolveInspectAnimation();
		}
		const FString CacheDir = DefaultCacheDirectory();
		const TSharedPtr<FJsonObject> Root = InspectWeaponKey.IsEmpty() ? nullptr : ReadWeaponManifest(CacheDir, true);
		const TSharedPtr<FJsonObject>* Weapons = nullptr;
		const TSharedPtr<FJsonObject>* Weapon = nullptr;
		int32 Version = 0;
		if (Root
			&& Root->TryGetNumberField(TEXT("version"), Version) && Version == 1
			&& Root->TryGetObjectField(TEXT("weapons"), Weapons))
		{
			if ((*Weapons)->TryGetObjectField(InspectWeaponKey, Weapon))
			{
				FirstPersonClipPaths.Add(EC2UFirstPersonAction::Idle, ManifestAssetPath(**Weapon, TEXT("idle_gltf"), CacheDir));
				FirstPersonClipPaths.Add(EC2UFirstPersonAction::Inspect, ManifestAssetPath(**Weapon, TEXT("gltf"), CacheDir));
				const TSharedPtr<FJsonObject>* Actions = nullptr;
				if ((*Weapon)->TryGetObjectField(TEXT("actions"), Actions))
				{
					FirstPersonClipPaths.Add(EC2UFirstPersonAction::Fire, ManifestAssetPath(**Actions, TEXT("fire"), CacheDir));
					FirstPersonClipPaths.Add(EC2UFirstPersonAction::Reload, ManifestAssetPath(**Actions, TEXT("reload"), CacheDir));
					FirstPersonClipPaths.Add(EC2UFirstPersonAction::ReloadEmpty, ManifestAssetPath(**Actions, TEXT("reload_empty"), CacheDir));
					FirstPersonClipPaths.Add(EC2UFirstPersonAction::Draw, ManifestAssetPath(**Actions, TEXT("draw"), CacheDir));
					FirstPersonClipPaths.Add(EC2UFirstPersonAction::InspectDraw, ManifestAssetPath(**Actions, TEXT("inspect_draw"), CacheDir));
					FirstPersonClipPaths.Add(EC2UFirstPersonAction::Move, ManifestAssetPath(**Actions, TEXT("move"), CacheDir));
					FirstPersonClipPaths.Add(EC2UFirstPersonAction::Scope, ManifestAssetPath(**Actions, TEXT("scope"), CacheDir));
				}
			}
			const FString* IdlePath = FirstPersonClipPaths.Find(EC2UFirstPersonAction::Idle);
			const bool bIsKnife = InspectWeaponKey.StartsWith(TEXT("knife")) || InspectWeaponKey == TEXT("bayonet");
			if (bIsKnife && (!IdlePath || IdlePath->IsEmpty() || !FPaths::FileExists(*IdlePath)))
			{
				const FString* InspectPath = FirstPersonClipPaths.Find(EC2UFirstPersonAction::Inspect);
				const TSharedPtr<FJsonObject>* DefaultKnife = nullptr;
				if (InspectPath && !InspectPath->IsEmpty() && FPaths::FileExists(*InspectPath))
				{
					// Several knives have a look-at clip but no separate idle. The first
					// frame preserves each variant's resting grip, especially the Bowie.
					bUseInspectStartForIdle = true;
				}
				else if ((*Weapons)->TryGetObjectField(TEXT("knife"), DefaultKnife))
				{
					FirstPersonClipPaths.Add(EC2UFirstPersonAction::Idle, ManifestAssetPath(**DefaultKnife, TEXT("idle_gltf"), CacheDir));
				}
			}
		}
	}

	if (Action == EC2UFirstPersonAction::Idle && bUseInspectStartForIdle)
	{
		Action = EC2UFirstPersonAction::Inspect;
	}
	if (const TSharedPtr<const FC2UFirstPersonClip>* Loaded = FirstPersonClips.Find(Action))
	{
		return Loaded->Get();
	}
	const FString* Path = FirstPersonClipPaths.Find(Action);
	TSharedPtr<const FC2UFirstPersonClip> Loaded = Path ? FindFirstPersonClip(*Path) : nullptr;
	if (!Path || !PendingFirstPersonClips.Contains(*Path))
	{
		return FirstPersonClips.Add(Action, MoveTemp(Loaded)).Get();
	}
	return nullptr;
}

TSharedPtr<const FC2UFirstPersonClip> UC2UWeaponModel::FindFirstPersonClip(const FString& Path)
{
	if (Path.IsEmpty() || (GAsyncWeaponImports && PendingFirstPersonClips.Contains(Path)))
	{
		return nullptr;
	}
	if (const TSharedPtr<const FC2UFirstPersonClip>* Clip = LoadedFirstPersonClips.Find(Path))
	{
		return *Clip;
	}
	const FDateTime Timestamp = IFileManager::Get().GetTimeStamp(*Path);
	auto& Cache = WarmFirstPersonClips();
	if (const FCachedFirstPersonClip* Cached = Cache.Find(Path); Cached && Cached->Timestamp == Timestamp)
	{
		return LoadedFirstPersonClips.Add(Path, Cached->Asset);
	}

	TSharedPtr<const FC2UFirstPersonClip> Loaded;
	if (Timestamp != FDateTime::MinValue())
	{
		if (GAsyncWeaponImports)
		{
			PendingFirstPersonClips.Add(Path);
			RequestAnimation<FC2UFirstPersonClip>(FWeaponFileVersion(Path, Timestamp), Cache, &BuildFirstPersonClip,
				[Weak = TWeakObjectPtr<UC2UWeaponModel>(this), Generation = AnimationGeneration, Path]
				(TSharedPtr<const FC2UFirstPersonClip> Clip, bool bCurrent)
				{
					UC2UWeaponModel* Model = Weak.Get();
					if (!Model || Model->AnimationGeneration != Generation)
					{
						return;
					}
					Model->PendingFirstPersonClips.Remove(Path);
					if (bCurrent)
					{
						Model->LoadedFirstPersonClips.Add(Path, MoveTemp(Clip));
					}
					if (Model->OnAnimationReady)
					{
						Model->OnAnimationReady();
					}
				});
			return nullptr;
		}
		const FglTFRuntimeConfig Config;
		TStrongObjectPtr<UglTFRuntimeAsset> Asset(UglTFRuntimeFunctionLibrary::glTFLoadAssetFromFilename(Path, false, Config));
		if (Asset)
		{
			Loaded = BuildFirstPersonClip(*Asset.Get());
		}
	}
	Cache.Add(Path, {Timestamp, Loaded});
	return LoadedFirstPersonClips.Add(Path, MoveTemp(Loaded));
}

double UC2UWeaponModel::GetFirstPersonDuration(EC2UFirstPersonAction Action)
{
	const FC2UFirstPersonClip* Clip = ResolveFirstPersonAnimation(Action);
	return Clip && !(Action == EC2UFirstPersonAction::Idle && bUseInspectStartForIdle) ? Clip->Tracks.Duration : 0.0;
}

bool UC2UWeaponModel::SampleFirstPersonPose(EC2UFirstPersonAction Action, double TimeSeconds, FC2UFirstPersonPose& OutPose)
{
	OutPose = FC2UFirstPersonPose();
	const FC2UFirstPersonClip* Clip = ResolveFirstPersonAnimation(Action);
	if (!Clip || !FMath::IsFinite(TimeSeconds))
	{
		return false;
	}

	const double Duration = Clip->Tracks.Duration;
	const bool bLoop = Action == EC2UFirstPersonAction::Idle || Action == EC2UFirstPersonAction::Move;
	float Time = 0.0f;
	const bool bUseFirstFrame = Action == EC2UFirstPersonAction::Scope
		|| (Action == EC2UFirstPersonAction::Idle && bUseInspectStartForIdle);
	if (!bUseFirstFrame && Duration > 0.0)
	{
		const double Elapsed = FMath::Max(0.0, TimeSeconds);
		Time = static_cast<float>(bLoop ? FMath::Fmod(Elapsed, Duration) : FMath::Min(Elapsed, Duration));
	}
	const TOptional<FTransform> Weapon = Clip->Tracks.Sample(EInspectJoint::Weapon, Time);
	if (!Weapon)
	{
		return false;
	}

	FC2UFirstPersonPose Pose;
	Pose.WeaponInCamera = *Weapon;
	Clip->Tracks.SampleWeaponBones(WeaponModelRigName, Time, Pose.WeaponBoneLocals);
	for (const auto& Joint : Clip->Tracks.Joints)
	{
		if (Joint.Key == EInspectJoint::Weapon)
		{
			continue;
		}
		if (TOptional<FTransform> Bone = Clip->Tracks.Sample(Joint.Key, Time))
		{
			Bone->SetRotation(AgentBasisFromWeapon(Bone->GetRotation()).GetNormalized());
			Pose.BonesInCamera.Add(FName(InspectJointNames[static_cast<int32>(Joint.Key)]), *Bone);
		}
	}
	const FQuat HalfTurn = WeaponToAgentHalfTurn();
	for (const auto& Finger : Clip->Tracks.Fingers)
	{
		const FTransform Local = Finger.Value.SampleLocal(Time);
		if (Local.IsValid())
		{
			Pose.FingerRotations.Add(Finger.Key, (HalfTurn * Local.GetRotation() * HalfTurn.Inverse()).GetNormalized());
		}
	}
	OutPose = MoveTemp(Pose);
	return true;
}

bool UC2UWeaponModel::ApplyFirstPersonAnimation(const FC2UFirstPersonPose& Pose, const FTransform& CameraWorld)
{
	if (!WeaponBone || !Pose.WeaponInCamera.IsValid() || !CameraWorld.IsValid())
	{
		ResetFirstPersonAnimation();
		return false;
	}

	ResetInspectPose();
	if (!PreFirstPersonTransform.IsSet())
	{
		PreFirstPersonTransform = GetRelativeTransform();
	}
	// Meshes are authored relative to this component. Align the model's embedded weapon bone
	// to the animated wpn bone in world space, regardless of this component's attachment.
	SetWorldTransform(WeaponBone->Inverse() * Pose.WeaponInCamera * CameraWorld);
	ApplyWeaponBonePose(Pose.WeaponBoneLocals);
	return true;
}

void UC2UWeaponModel::ResetFirstPersonAnimation()
{
	if (PreFirstPersonTransform.IsSet())
	{
		SetRelativeTransform(PreFirstPersonTransform.GetValue());
		PreFirstPersonTransform.Reset();
		ApplyWeaponBonePose({});
	}
}

double UC2UWeaponModel::GetInspectDuration()
{
	return ResolveInspectAnimation() ? InspectClip->GetTracks().Duration : 0.0;
}

bool UC2UWeaponModel::ApplyInspectPose(double TimeSeconds, FC2UWeaponInspectPose* OutPose)
{
	const double Duration = GetInspectDuration();
	if (OutPose)
	{
		*OutPose = FC2UWeaponInspectPose();
	}
	if (Duration <= 0.0 || !FMath::IsFinite(TimeSeconds))
	{
		ResetInspectPose();
		return false;
	}

	const float Time = static_cast<float>(FMath::Clamp(TimeSeconds, 0.0, Duration));
	const TOptional<FTransform> WeaponDelta = InspectClip->SampleDelta(EInspectJoint::Weapon, Time);
	if (!WeaponDelta.IsSet())
	{
		ResetInspectPose();
		return false;
	}
	ResetFirstPersonAnimation();
	if (!PreInspectTransform.IsSet())
	{
		PreInspectTransform = GetRelativeTransform();
	}
	const FTransform& Base = PreInspectTransform.GetValue();
	SetRelativeLocationAndRotation(Base.GetLocation() + WeaponDelta->GetLocation(),
		WeaponDelta->GetRotation() * Base.GetRotation());
	TMap<FName, FTransform> BoneLocals;
	InspectClip->GetTracks().SampleWeaponBones(WeaponModelRigName, Time, BoneLocals);
	ApplyWeaponBonePose(BoneLocals);

	if (OutPose)
	{
		OutPose->WeaponDelta = WeaponDelta.GetValue();
		OutPose->WristLeftDelta = InspectClip->SampleDelta(EInspectJoint::WristLeft, Time);
		OutPose->WristRightDelta = InspectClip->SampleDelta(EInspectJoint::WristRight, Time);
		OutPose->ElbowLeftDelta = InspectClip->SampleDelta(EInspectJoint::ElbowLeft, Time);
		OutPose->ElbowRightDelta = InspectClip->SampleDelta(EInspectJoint::ElbowRight, Time);
		OutPose->MuzzleDelta = InspectClip->SampleDelta(EInspectJoint::Muzzle, Time);
	}
	return true;
}

void UC2UWeaponModel::ResetInspectPose()
{
	if (PreInspectTransform.IsSet())
	{
		SetRelativeTransform(PreInspectTransform.GetValue());
		PreInspectTransform.Reset();
		ApplyWeaponBonePose({});
	}
}

void UC2UWeaponModel::SetInspectWeaponKey(const FString& Key)
{
	if (InspectWeaponKey != Key)
	{
		ResetAnimationAssets();
		InspectWeaponKey = Key;
	}
}

void UC2UWeaponModel::ResetAnimationAssets()
{
	++AnimationGeneration;
	GripPose.Reset();
	bTriedGripPose = false;
	bGripPosePending = false;
	ResetInspectPose();
	InspectClip.Reset();
	InspectWeaponKey.Reset();
	bTriedInspectManifest = false;
	InspectClipPath.Reset();
	InspectIdlePath.Reset();
	ResetFirstPersonAnimation();
	FirstPersonClipPaths.Reset();
	FirstPersonClips.Reset();
	PendingFirstPersonClips.Reset();
	LoadedFirstPersonClips.Reset();
	bTriedFirstPersonManifest = false;
	bUseInspectStartForIdle = false;
}

void UC2UWeaponModel::ClearModel()
{
	PendingPath.Reset();
	PendingDefaultPath.Reset();
	ResetAnimationAssets();
	WeaponBone.Reset();
	WeaponModelRigName.Reset();
	for (UMeshComponent* Mesh : MeshComponents)
	{
		if (IsValid(Mesh))
		{
			Mesh->DestroyComponent();
		}
	}
	MeshComponents.Reset();
	LoadedPath.Reset();
}

void UC2UWeaponModel::SetFirstPerson(bool bInFirstPerson)
{
	bFirstPerson = bInFirstPerson;
	for (UMeshComponent* Mesh : MeshComponents)
	{
		ConfigureMesh(*Mesh);
	}
}

void UC2UWeaponModel::ApplyWeaponBonePose(const TMap<FName, FTransform>& BoneLocals)
{
	if (BoneLocals.IsEmpty() && !bHasWeaponBonePose)
	{
		return;
	}
	bHasWeaponBonePose = false;
	for (UMeshComponent* Mesh : MeshComponents)
	{
		UPoseableMeshComponent* Poseable = Cast<UPoseableMeshComponent>(Mesh);
		if (!Poseable || !Poseable->GetSkinnedAsset() || Poseable->BoneSpaceTransforms.IsEmpty())
		{
			continue;
		}
		const FReferenceSkeleton& Skeleton = Poseable->GetSkinnedAsset()->GetRefSkeleton();
		// Each sample starts from bind pose, including seeks or a transition to a clip
		// that omits a previously animated part.
		Poseable->BoneSpaceTransforms = Skeleton.GetRefBonePose();
		for (const auto& Bone : BoneLocals)
		{
			const int32 BoneIndex = Skeleton.FindBoneIndex(Bone.Key);
			if (Poseable->BoneSpaceTransforms.IsValidIndex(BoneIndex))
			{
				Poseable->BoneSpaceTransforms[BoneIndex] = Bone.Value;
				bHasWeaponBonePose = true;
			}
		}
		Poseable->RefreshBoneTransforms();
	}
}

void UC2UWeaponModel::ConfigureMesh(UMeshComponent& Mesh) const
{
	Mesh.SetOnlyOwnerSee(bFirstPerson);
	Mesh.SetOwnerNoSee(!bFirstPerson);
	Mesh.SetFirstPersonPrimitiveType(bFirstPerson ? EFirstPersonPrimitiveType::FirstPerson : EFirstPersonPrimitiveType::None);
	Mesh.SetCastShadow(!bFirstPerson);
	Mesh.SetVisibleInRayTracing(!bFirstPerson);
	Mesh.SetReceivesDecals(!bFirstPerson);
}

void UC2UWeaponModel::OnRegister()
{
	Super::OnRegister();
	for (UMeshComponent* Mesh : MeshComponents)
	{
		if (!Mesh->IsRegistered())
		{
			Mesh->RegisterComponent();
		}
	}
}

void UC2UWeaponModel::OnUnregister()
{
	for (UMeshComponent* Mesh : MeshComponents)
	{
		if (Mesh->IsRegistered())
		{
			Mesh->UnregisterComponent();
		}
	}
	Super::OnUnregister();
}

void UC2UWeaponModel::OnComponentDestroyed(bool bDestroyingHierarchy)
{
	ClearModel();
	Super::OnComponentDestroyed(bDestroyingHierarchy);
}

void UC2UWeaponModel::OnVisibilityChanged()
{
	Super::OnVisibilityChanged();
	for (UMeshComponent* Mesh : MeshComponents)
	{
		Mesh->SetVisibility(GetVisibleFlag());
	}
}

void UC2UWeaponModel::OnHiddenInGameChanged()
{
	Super::OnHiddenInGameChanged();
	for (UMeshComponent* Mesh : MeshComponents)
	{
		Mesh->SetHiddenInGame(bHiddenInGame);
	}
}

TOptional<FTransform> UC2UWeaponModel::GetHandGrip(bool bLeft)
{
	const TSharedPtr<const FC2UGripPose> Pose = GetGripPose();
	const TOptional<FTransform>* Hand = Pose ? (bLeft ? &Pose->LeftInWeapon : &Pose->RightInWeapon) : nullptr;
	if (!WeaponBone || !Hand || !Hand->IsSet())
	{
		return {};
	}
	return **Hand * *WeaponBone;
}

TOptional<FTransform> UC2UWeaponModel::GetHandGripWorld(bool bLeft)
{
	const TOptional<FTransform> Grip = GetHandGrip(bLeft);
	if (!Grip || MeshComponents.IsEmpty() || !IsVisible())
	{
		return {};
	}
	const FTransform World = *Grip * GetComponentTransform();
	return FTransform(AgentBasisFromWeapon(World.GetRotation()), World.GetLocation());
}

TOptional<FTransform> UC2UWeaponModel::GetMuzzleSocketWorld(bool bSilenced)
{
	if (!WeaponBone || MeshComponents.IsEmpty() || !IsVisible() || bHiddenInGame)
	{
		return {};
	}
	const TSharedPtr<const FC2UGripPose> Pose = GetGripPose();
	if (!Pose)
	{
		return {};
	}
	const TOptional<FTransform>& Local = bSilenced && Pose->SilencedMuzzleInWeapon
		? Pose->SilencedMuzzleInWeapon : Pose->MuzzleInWeapon;
	return Local ? TOptional<FTransform>(*Local * *WeaponBone * GetComponentTransform()) : TOptional<FTransform>();
}

namespace
{
// Reads the first frame of an original first-person idle clip: finger bone local rotations and
// the left hand relative to the right, converted to the agent bone representation.
bool ReadGripPose(UglTFRuntimeAsset& Asset, FC2UGripPose& Out)
{
	const TArray<FglTFRuntimeNode> Nodes = Asset.GetNodes();
	TArray<FTransform> Local;
	Local.SetNum(Nodes.Num());
	for (int32 I = 0; I < Nodes.Num(); ++I)
	{
		Local[I] = Nodes[I].Transform;
		TStrongObjectPtr<UglTFRuntimeAnimationCurve> Curve(Asset.LoadNodeAnimationCurve(I));
		if (Curve && Curve->glTFCurveAnimationIndex == 0)
		{
			const FTransform First = Curve->GetTransformValue(0.0f);
			if (First.IsValid())
			{
				Local[I] = First;
			}
		}
	}
	const auto World = [&](int32 Index)
	{
		FTransform T = FTransform::Identity;
		for (int32 Guard = 0; Index != INDEX_NONE && Nodes.IsValidIndex(Index) && Guard < 64; ++Guard)
		{
			T = T * Local[Index];
			Index = Nodes[Index].ParentIndex;
		}
		return T;
	};
	int32 HandL = INDEX_NONE, HandR = INDEX_NONE, Wpn = INDEX_NONE;
	int32 WeaponNode = INDEX_NONE, MuzzleNode = INDEX_NONE, SilencedNode = INDEX_NONE;
	for (int32 I = 0; I < Nodes.Num(); ++I)
	{
		const FString& Name = Nodes[I].Name;
		if (Name.StartsWith(TEXT("finger_")))
		{
			// Kept in the weapon import's representation; the agent converts on use.
			Out.Fingers.Add(FName(*Name), Local[I].GetRotation().GetNormalized());
		}
		HandL = Name == TEXT("hand_L") ? I : HandL;
		HandR = Name == TEXT("hand_R") ? I : HandR;
		Wpn = Name == TEXT("wpn") ? I : Wpn;
		WeaponNode = Name == WeaponBoneName ? I : WeaponNode;
		MuzzleNode = Name == TEXT("muzzle") ? I : MuzzleNode;
		SilencedNode = Name == TEXT("muzzle2") ? I : SilencedNode;
	}
	if (Wpn != INDEX_NONE)
	{
		// Both files use the default basis, so the hands relative to "wpn" carry straight over
		// onto the weapon model's "weapon" bone.
		const FTransform Weapon = World(Wpn);
		if (HandR != INDEX_NONE)
		{
			Out.RightInWeapon = World(HandR).GetRelativeTransform(Weapon);
		}
		if (HandL != INDEX_NONE)
		{
			Out.LeftInWeapon = World(HandL).GetRelativeTransform(Weapon);
		}
		const auto BarrelSocket = [&](int32 Index) -> TOptional<FTransform>
		{
			if (Index == INDEX_NONE)
			{
				return {};
			}
			// The clip exports the weapon as a separate rig. Its muzzle is a child of
			// that rig's weapon bone, even though wpn drives the rig at runtime.
			int32 Anchor = Wpn;
			for (int32 Parent = Nodes[Index].ParentIndex; Nodes.IsValidIndex(Parent); Parent = Nodes[Parent].ParentIndex)
			{
				if (Parent == WeaponNode || Parent == Wpn)
				{
					Anchor = Parent;
					break;
				}
			}
			const FTransform Socket = World(Index).GetRelativeTransform(World(Anchor));
			// Source2Viewer exports the attachment's +X bore along glTF +X.
			// glTFRuntime's default basis brings that local direction into UE +Y.
			return FTransform(Socket.GetUnitAxis(EAxis::Y).Rotation(), Socket.GetLocation());
		};
		Out.MuzzleInWeapon = BarrelSocket(MuzzleNode);
		Out.SilencedMuzzleInWeapon = BarrelSocket(SilencedNode);
	}
	return !Out.Fingers.IsEmpty();
}

TSharedPtr<const FC2UGripPose> BuildGripPose(UglTFRuntimeAsset& Asset)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(C2U_BuildWeaponGrip);
	TSharedRef<FC2UGripPose> Pose = MakeShared<FC2UGripPose>();
	return ReadGripPose(Asset, *Pose) ? TSharedPtr<const FC2UGripPose>(Pose) : nullptr;
}
}

TSharedPtr<const FC2UGripPose> UC2UWeaponModel::GetGripPose()
{
	if (bTriedGripPose || InspectWeaponKey.IsEmpty() || (GAsyncWeaponImports && bGripPosePending))
	{
		return GripPose;
	}
	bTriedGripPose = true;
	const FString CacheDir = DefaultCacheDirectory();
	const TSharedPtr<FJsonObject> Root = ReadWeaponManifest(CacheDir, true);
	const TSharedPtr<FJsonObject>* Weapons = nullptr;
	const TSharedPtr<FJsonObject>* Weapon = nullptr;
	if (!Root
		|| !Root->TryGetObjectField(TEXT("weapons"), Weapons) || !(*Weapons)->TryGetObjectField(InspectWeaponKey, Weapon))
	{
		return GripPose;
	}
	FString IdlePath = ManifestAssetPath(**Weapon, TEXT("idle_gltf"), CacheDir);
	if (InspectWeaponKey.StartsWith(TEXT("knife")) || InspectWeaponKey == TEXT("bayonet"))
	{
		if (IdlePath.IsEmpty() || !FPaths::FileExists(*IdlePath))
		{
			// A variant's look-at opening frame preserves its own grip before falling back to the stock knife.
			IdlePath = ManifestAssetPath(**Weapon, TEXT("gltf"), CacheDir);
		}
		const TSharedPtr<FJsonObject>* DefaultKnife = nullptr;
		if ((IdlePath.IsEmpty() || !FPaths::FileExists(*IdlePath)) && (*Weapons)->TryGetObjectField(TEXT("knife"), DefaultKnife))
		{
			IdlePath = ManifestAssetPath(**DefaultKnife, TEXT("idle_gltf"), CacheDir);
		}
	}
	if (IdlePath.IsEmpty())
	{
		return GripPose;
	}
	using FCachedGrip = FCachedAnimation<FC2UGripPose>;
	static TWeaponAssetCache<FString, FCachedGrip, 64> Cache;
	const FDateTime Timestamp = IFileManager::Get().GetTimeStamp(*IdlePath);
	if (const FCachedGrip* Cached = Cache.Find(IdlePath); Cached && Cached->Timestamp == Timestamp)
	{
		GripPose = Cached->Asset;
		return GripPose;
	}
	if (Timestamp != FDateTime::MinValue())
	{
		if (GAsyncWeaponImports)
		{
			bGripPosePending = true;
			bTriedGripPose = false;
			RequestAnimation<FC2UGripPose>(FWeaponFileVersion(IdlePath, Timestamp), Cache, &BuildGripPose,
				[Weak = TWeakObjectPtr<UC2UWeaponModel>(this), Generation = AnimationGeneration]
				(TSharedPtr<const FC2UGripPose> Pose, bool bCurrent)
				{
					UC2UWeaponModel* Model = Weak.Get();
					if (!Model || Model->AnimationGeneration != Generation)
					{
						return;
					}
					Model->bGripPosePending = false;
					Model->bTriedGripPose = bCurrent;
					Model->GripPose = MoveTemp(Pose);
					if (Model->GripPose && !Model->MeshComponents.IsEmpty() && Model->OnModelReady)
					{
						Model->OnModelReady();
					}
					if ((!bCurrent || Model->GripPose) && Model->OnAnimationReady)
					{
						Model->OnAnimationReady();
					}
				});
			return nullptr;
		}
		const FglTFRuntimeConfig Config;
		TStrongObjectPtr<UglTFRuntimeAsset> Asset(UglTFRuntimeFunctionLibrary::glTFLoadAssetFromFilename(IdlePath, false, Config));
		if (Asset)
		{
			GripPose = BuildGripPose(*Asset.Get());
		}
	}
	Cache.Add(IdlePath, {Timestamp, GripPose});
	return GripPose;
}


void UC2UWeaponModel::SetAsyncImports(bool bEnabled)
{
	GAsyncWeaponImports = bEnabled;
}

void UC2UWeaponModel::StartAsyncImport(const FString& Path, const FDateTime& Timestamp)
{
	const FWeaponFileVersion Version(Path, Timestamp);
	if (TStrongObjectPtr<UC2UWeaponImportTask>* Running = PendingWeaponImports().Find(Version))
	{
		(*Running)->State->Waiters.AddUnique(this);
		return;
	}

	TStrongObjectPtr<UC2UWeaponImportTask> Task(NewObject<UC2UWeaponImportTask>());
	Task->State = MakeShared<FAsyncWeaponImport>();
	Task->State->Path = Path;
	Task->State->Timestamp = Timestamp;
	Task->State->Waiters.Add(this);
	PendingWeaponImports().Add(Version, Task);
	GQueuedWeaponImports.Add(Version);
	UC2UWeaponImportTask::PumpQueue();
}

void UC2UWeaponModel::FinishAsyncImport(const FString& Path, const FDateTime& Timestamp)
{
	if (PendingPath != Path || PendingTimestamp != Timestamp)
	{
		return; // switched to another weapon or file version meanwhile
	}

	const FString Key = InspectWeaponKey;
	const FString DefaultPath = MoveTemp(PendingDefaultPath);
	PendingPath.Reset();
	// TryLoadModelFile clears animation state when it attaches meshes. Keep the current
	// clip requests and grip through this display-only change.
	if (TryLoadModelFile(Path) || (DefaultPath != Path && TryLoadModelFile(DefaultPath)))
	{
		SetInspectWeaponKey(Key);
		if (PendingPath == Path)
		{
			PendingDefaultPath = DefaultPath;
		}
	}
	else
	{
		ClearModel();
	}
	if (!IsModelPending())
	{
		if (OnModelReady)
		{
			OnModelReady();
		}
		if (OnAnimationReady)
		{
			OnAnimationReady();
		}
	}
}

void UC2UWeaponImportTask::PumpQueue()
{
	// Queued requests no longer needed after a seek or switch should not start I/O.
	GQueuedWeaponImports.RemoveAll([](const FWeaponFileVersion& Version)
	{
		auto& Pending = PendingWeaponImports();
		const TArray<TWeakObjectPtr<UC2UWeaponModel>>& Waiters = Pending.FindChecked(Version)->State->Waiters;
		const bool bWanted = Waiters.ContainsByPredicate([&Version](const TWeakObjectPtr<UC2UWeaponModel>& Waiter)
		{
			const UC2UWeaponModel* Model = Waiter.Get();
			return Model && Model->PendingPath == Version.Key && Model->PendingTimestamp == Version.Value;
		});
		if (!bWanted)
		{
			Pending.Remove(Version);
		}
		return !bWanted;
	});

	while (GActiveWeaponImports < MaxActiveWeaponImports && !GQueuedWeaponImports.IsEmpty())
	{
		const FWeaponFileVersion Version = MoveTemp(GQueuedWeaponImports[0]);
		GQueuedWeaponImports.RemoveAt(0, EAllowShrinking::No);
		++GActiveWeaponImports;
		PendingWeaponImports().FindChecked(Version)->Start();
	}
}

void UC2UWeaponImportTask::Start()
{
	// State and the task are kept alive in PendingWeaponImports through the final callback.
	FAsyncWeaponImport* Import = State.Get();
	Async(EAsyncExecution::ThreadPool, [this, Import]
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(C2U_PrepareWeaponImport);
		const FglTFRuntimeConfig Config;
		TSharedPtr<FglTFRuntimeParser> Parser = FglTFRuntimeParser::FromFilename(Import->Path, Config);
		if (Parser && !PrepareWeaponImport(*Parser, *Import))
		{
			Parser.Reset();
		}
		AsyncTask(ENamedThreads::GameThread, [this, Parser = MoveTemp(Parser)]() mutable
		{
			BeginMeshes(MoveTemp(Parser));
		});
	});
}

void UC2UWeaponImportTask::BeginMeshes(TSharedPtr<FglTFRuntimeParser> Parser)
{
	if (!Parser)
	{
		UE_LOG(LogC2UWeaponModel, Warning, TEXT("Could not prepare weapon model %s"), *State->Path);
		Finish();
		return;
	}
	if (IFileManager::Get().GetTimeStamp(*State->Path) != State->Timestamp)
	{
		Finish();
		return;
	}
	Asset = NewObject<UglTFRuntimeAsset>(this);
	Asset->SetParser(Parser.ToSharedRef());
	ConfigureWeaponImport(*State);
	Step();
}

void UC2UWeaponImportTask::Step()
{
	FAsyncWeaponImport& Import = *State;
	if (Import.Next >= Import.Nodes.Num() || !Asset)
	{
		Finish();
		return;
	}
	const FglTFRuntimeNode& Node = Import.Nodes[Import.Next].Node;
	if (Node.SkinIndex >= 0)
	{
		FglTFRuntimeSkeletalMeshAsync Done;
		Done.BindUFunction(this, GET_FUNCTION_NAME_CHECKED(UC2UWeaponImportTask, OnSkeletalMesh));
		Asset->LoadSkeletalMeshAsync(Node.MeshIndex, Node.SkinIndex, Done, Import.SkeletalConfig);
	}
	else
	{
		FglTFRuntimeStaticMeshAsync Done;
		Done.BindUFunction(this, GET_FUNCTION_NAME_CHECKED(UC2UWeaponImportTask, OnStaticMesh));
		Asset->LoadStaticMeshAsync(Node.MeshIndex, Done, Import.StaticConfig);
	}
}

void UC2UWeaponImportTask::OnSkeletalMesh(USkeletalMesh* Mesh)
{
	Received(Mesh);
}

void UC2UWeaponImportTask::OnStaticMesh(UStaticMesh* Mesh)
{
	Received(Mesh);
}

void UC2UWeaponImportTask::Received(UObject* Mesh)
{
	FAsyncWeaponImport& Import = *State;
	UE_LOG(LogC2UWeaponModel, Verbose, TEXT("[perf] weapon mesh %d/%d arrived %s"), Import.Next + 1, Import.Nodes.Num(), *FPaths::GetCleanFilename(Import.Path));
	if (!Mesh)
	{
		UE_LOG(LogC2UWeaponModel, Warning, TEXT("Could not load weapon model %s"), *Import.Path);
		Import.Result.Meshes.Reset();
		Import.Result.bImportFailed = true;
		Finish();
		return;
	}
	C2U::CompressMeshTextures(Mesh);
	Loaded.Add(Mesh);
	Import.Result.Meshes.Add({Mesh, Import.Nodes[Import.Next].Transform});
	++Import.Next;
	Step();
}

void UC2UWeaponImportTask::Finish()
{
	// Publish to the cache, let every waiting component show it, then let go: from here on
	// only the components keep the meshes alive.
	const TSharedPtr<FAsyncWeaponImport> Import = State;
	Import->Result.Timestamp = Import->Timestamp;
	Import->Result.bImportFailed |= Import->Result.Meshes.IsEmpty();
	const bool bCurrentVersion = IFileManager::Get().GetTimeStamp(*Import->Path) == Import->Timestamp;
	if (bCurrentVersion)
	{
		WeaponMeshCache().Add(Import->Path, MoveTemp(Import->Result));
	}
	TStrongObjectPtr<UC2UWeaponImportTask> Self(this);
	PendingWeaponImports().Remove(FWeaponFileVersion(Import->Path, Import->Timestamp));
	for (const TWeakObjectPtr<UC2UWeaponModel>& Waiter : Import->Waiters)
	{
		if (UC2UWeaponModel* Model = Waiter.Get())
		{
			Model->FinishAsyncImport(Import->Path, Import->Timestamp);
		}
	}
	Loaded.Reset();
	Asset = nullptr;
	--GActiveWeaponImports;
	PumpQueue();
}
