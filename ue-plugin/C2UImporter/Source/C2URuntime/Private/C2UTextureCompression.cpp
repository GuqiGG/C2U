#include "C2UTextureCompression.h"

#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "Engine/Texture2D.h"
#include "ImageCore.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "TextureResource.h"
#if WITH_EDITOR
#include "TextureCompiler.h"
#endif
#include "Misc/ScopeExit.h"

DEFINE_LOG_CATEGORY_STATIC(LogC2UTextureCompression, Log, All);

namespace
{
#if WITH_EDITOR
TMap<FString, int32> GSkipReasons;
UTexture2D* Compress(UTexture2D& Raw)
{
	FTexturePlatformData* Platform = Raw.GetPlatformData();
	if (!Platform || Platform->Mips.IsEmpty() || Platform->PixelFormat != PF_B8G8R8A8)
	{
		++GSkipReasons.FindOrAdd(!Platform ? TEXT("no platform data") : Platform->Mips.IsEmpty() ? TEXT("no mips")
			: FString(TEXT("format ")) + GetPixelFormatString(Platform->PixelFormat));
		return nullptr;
	}
	FTexture2DMipMap& Top = Platform->Mips[0];
	const int32 Width = Top.SizeX, Height = Top.SizeY;
	// Small maps (flat factors, masks) are not worth a compression job.
	if (Width < 64 || Height < 64 || Width % 4 || Height % 4)
	{
		++GSkipReasons.FindOrAdd(TEXT("small or odd size"));
		return nullptr;
	}
	const int64 Bytes = int64(Width) * Height * 4;
	const void* Pixels = Top.BulkData.LockReadOnly();
	if (!Pixels || Top.BulkData.GetBulkDataSize() < Bytes)
	{
		Top.BulkData.Unlock();
		++GSkipReasons.FindOrAdd(!Pixels ? TEXT("no CPU pixels") : TEXT("short pixel data"));
		return nullptr;
	}
	UTexture2D* Compressed = NewObject<UTexture2D>(Raw.GetOuter(), NAME_None, RF_Transient);
	Compressed->PreEditChange(nullptr);
	// Init(FImageView) uses the content hash as the source id: the DDC key is stable across runs.
	Compressed->Source.Init(FImageView(static_cast<const FColor*>(Pixels), Width, Height,
		Raw.SRGB ? EGammaSpace::sRGB : EGammaSpace::Linear));
	Top.BulkData.Unlock();
	Compressed->SRGB = Raw.SRGB;
	// DXT1/DXT5 picked by alpha for color and masks; BC5 for tangent-space normals.
	Compressed->CompressionSettings = Raw.CompressionSettings == TC_Normalmap ? TC_Normalmap : TC_Default;
	Compressed->LODGroup = TEXTUREGROUP_World;
	Compressed->MipGenSettings = TMGS_FromTextureGroup;
	Compressed->NeverStream = true;
	Compressed->Filter = Raw.Filter;
	Compressed->AddressX = Raw.AddressX;
	Compressed->AddressY = Raw.AddressY;
	Compressed->PostEditChange();
	return Compressed;
}
#endif

void CollectMaterials(UObject* Mesh, TArray<UMaterialInterface*>& Out)
{
	if (const UStaticMesh* Static = Cast<UStaticMesh>(Mesh))
	{
		for (const FStaticMaterial& Slot : Static->GetStaticMaterials())
		{
			Out.Add(Slot.MaterialInterface);
		}
	}
	else if (const USkeletalMesh* Skeletal = Cast<USkeletalMesh>(Mesh))
	{
		for (const FSkeletalMaterial& Slot : Skeletal->GetMaterials())
		{
			Out.Add(Slot.MaterialInterface);
		}
	}
}
}

int32 C2U::CompressMeshTextures(UObject* Mesh)
{
#if WITH_EDITOR
	TRACE_CPUPROFILER_EVENT_SCOPE(C2U_CompressMeshTextures);
	TArray<UMaterialInterface*> Materials;
	CollectMaterials(Mesh, Materials);
	// One texture can be shared by several slots and meshes of one import (glTFRuntime caches
	// it per asset); compress it once and remember the replacement for the later meshes.
	static TMap<TWeakObjectPtr<UTexture2D>, TWeakObjectPtr<UTexture2D>> Replacements;
	for (auto It = Replacements.CreateIterator(); It; ++It)
	{
		if (!It.Key().IsValid() || !It.Value().IsValid())
		{
			It.RemoveCurrent();
		}
	}
	TMap<UTexture2D*, UTexture2D*> Done;
	int32 Replaced = 0, Mids = 0, Params = 0;
	GSkipReasons.Reset();
	ON_SCOPE_EXIT
	{
		FString Reasons;
		for (const auto& Pair : GSkipReasons) { Reasons += FString::Printf(TEXT(" %s=%d"), *Pair.Key, Pair.Value); }
		UE_LOG(LogC2UTextureCompression, Log, TEXT("%s: %d materials (%d dynamic), %d texture params, %d compressed, skipped:%s"),
			*GetNameSafe(Mesh), Materials.Num(), Mids, Params, Replaced, *Reasons);
	};
	for (UMaterialInterface* Interface : Materials)
	{
		UMaterialInstanceDynamic* Material = Cast<UMaterialInstanceDynamic>(Interface);
		if (!Material)
		{
			++GSkipReasons.FindOrAdd(FString(TEXT("material ")) + GetNameSafe(Interface ? Interface->GetClass() : nullptr));
			continue;
		}
		++Mids;
		Params += Material->TextureParameterValues.Num();
		const TArray<FTextureParameterValue> Parameters = Material->TextureParameterValues;
		for (const FTextureParameterValue& Parameter : Parameters)
		{
			UTexture2D* Raw = Cast<UTexture2D>(Parameter.ParameterValue);
			if (!Raw)
			{
				continue;
			}
			UTexture2D* Compressed = nullptr;
			if (const TWeakObjectPtr<UTexture2D>* Earlier = Replacements.Find(Raw))
			{
				Compressed = Earlier->Get();
			}
			else if (UTexture2D** Now = Done.Find(Raw))
			{
				Compressed = *Now;
			}
			else
			{
				Compressed = Compress(*Raw);
				Done.Add(Raw, Compressed);
			}
			if (Compressed && Compressed != Raw)
			{
				Material->SetTextureParameterValueByInfo(Parameter.ParameterInfo, Compressed);
				++Replaced;
			}
		}
	}
	// Finish this model's compression now (first run compresses, later runs read the DDC),
	// then drop the uncompressed source copy the editor keeps for rebuilding: we never
	// rebuild these, and keeping it would double the memory instead of saving it.
	TArray<UTexture*> Built;
	for (const auto& Pair : Done)
	{
		if (Pair.Value)
		{
			Built.Add(Pair.Value);
		}
	}
	if (!Built.IsEmpty())
	{
		FTextureCompilingManager::Get().FinishCompilation(Built);
		for (UTexture* Texture : Built)
		{
			Texture->Source.Reset();
		}
	}
	// Free each replaced original right away (GPU copy and pixels), not at the next GC:
	// at 4096 every one is ~85 MB.
	for (const auto& Pair : Done)
	{
		if (!Pair.Value)
		{
			continue;
		}
		Replacements.Add(Pair.Key, Pair.Value);
		Pair.Key->ReleaseResource();
		if (FTexturePlatformData* Platform = Pair.Key->GetPlatformData())
		{
			for (FTexture2DMipMap& Mip : Platform->Mips)
			{
				Mip.BulkData.RemoveBulkData();
			}
		}
	}
	return Replaced;
#else
	return 0;
#endif
}
