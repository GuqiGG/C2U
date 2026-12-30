#include "Modules/ModuleManager.h"
#include "Dom/JsonObject.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "glTFRuntimeParser.h"

namespace
{
void LoadOfflineTexture(TSharedRef<FglTFRuntimeParser> Parser, int32 TextureIndex,
	TSharedRef<FJsonObject>, TSharedRef<FJsonObject> Image, const TArray64<uint8>&,
	TArray<FglTFRuntimeMipMap>& Mips, const FglTFRuntimeImagesConfig& Config)
{
	FString Uri;
	if (!Mips.IsEmpty() || TextureIndex < 0 || Config.bVerticalFlip || Parser->GetBaseDirectory().IsEmpty()
		|| !Image->TryGetStringField(TEXT("uri"), Uri) || Uri.IsEmpty() || !FPaths::IsRelative(Uri)
		|| Uri.Contains(TEXT(":")) || Uri.Contains(TEXT("%")))
	{
		return;
	}
	FPaths::NormalizeFilename(Uri);
	TArray<FString> Segments;
	Uri.ParseIntoArray(Segments, TEXT("/"));
	if (Segments.Contains(TEXT(".."))) { return; }
	const FString Source = Parser->GetBaseDirectory() / Uri;
	const FString Sidecar = Source + TEXT(".c2u.dds");
	IFileManager& Files = IFileManager::Get();
	const int64 Size = Files.FileSize(*Sidecar);
	if (Size < 128 || Size > 128ll * 1024 * 1024 || Files.GetTimeStamp(*Sidecar) != Files.GetTimeStamp(*Source)) { return; }
	TArray64<uint8> Bytes;
	if (!FFileHelper::LoadFileToArray(Bytes, *Sidecar) || !FglTFRuntimeDDS::IsDDS(Bytes)) { return; }
	const auto Word = [&Bytes](int32 Offset)
	{
		uint32 Value;
		FMemory::Memcpy(&Value, Bytes.GetData() + Offset, sizeof(Value));
		return Value;
	};
	const uint32 Height = Word(12), Width = Word(16), Levels = Word(28), FourCC = Word(84);
	constexpr uint32 Dxt1 = 0x31545844, Dxt5 = 0x35545844, Dx10 = 0x30315844;
	const bool bNormal = Config.Compression == TC_Normalmap;
	const bool bBC5 = FourCC == Dx10 && Bytes.Num() >= 148 && Word(128) == 83
		&& Word(132) == 3 && Word(136) == 0 && Word(140) == 1;
	if ((bNormal ? !bBC5 : (FourCC != Dxt1 && FourCC != Dxt5))
		|| Width < 4 || Height < 4 || (Width % 4) != 0 || (Height % 4) != 0 || Width > 16384 || Height > 16384
		|| Word(112) != 0 || (Word(80) & 4) == 0
		|| Levels != FMath::FloorLog2(FMath::Max(Width, Height)) + 1
		|| (Config.MaxWidth > 0 && Width > uint32(Config.MaxWidth))
		|| (Config.MaxHeight > 0 && Height > uint32(Config.MaxHeight)))
	{
		return;
	}
	int64 Required = bBC5 ? 148 : 128;
	for (uint32 Level = 0; Level < Levels; ++Level)
	{
		const uint32 W = FMath::Max(1u, Width >> Level);
		const uint32 H = FMath::Max(1u, Height >> Level);
		Required += int64((W + 3) / 4) * ((H + 3) / 4) * (FourCC == Dxt1 ? 8 : 16);
	}
	if (Required != Bytes.Num()) { return; }
	FglTFRuntimeDDS DDS(Bytes);
	DDS.LoadMips(TextureIndex, Mips, 0, Config);
	if (Mips.Num() != static_cast<int32>(Levels))
	{
		Mips.Reset();
	}
	else if (FParse::Param(FCommandLine::Get(), TEXT("C2UTraceBCTextures")))
	{
		UE_LOG(LogTemp, Display, TEXT("C2U offline BC texture: %s (%ux%u, %u mips, %s)"),
			*Uri, Width, Height, Levels, GetPixelFormatString(Mips[0].PixelFormat));
	}
}

class FC2URuntimeModule final : public FDefaultModuleImpl
{
	FDelegateHandle OfflineTextureHandle;

	void StartupModule() override
	{
		if (!FParse::Param(FCommandLine::Get(), TEXT("C2UDisableBCTextures")))
		{
			OfflineTextureHandle = FglTFRuntimeParser::OnTextureMips.AddStatic(&LoadOfflineTexture);
		}
	}

	void ShutdownModule() override
	{
		if (OfflineTextureHandle.IsValid())
		{
			FglTFRuntimeParser::OnTextureMips.Remove(OfflineTextureHandle);
		}
	}
};
}

IMPLEMENT_MODULE(FC2URuntimeModule, C2URuntime)
