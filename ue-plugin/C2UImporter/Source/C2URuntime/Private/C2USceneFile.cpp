#include "C2USceneFile.h"

#include "Async/MappedFileHandle.h"
#include "HAL/PlatformFileManager.h"
#include "Misc/FileHelper.h"

namespace C2U
{
	bool LoadSceneFile(const FString& Path, FScene& OutScene, FString& OutError)
	{
		const auto Parse = [&](const uint8* Data, int64 Size)
		{
			std::string Error;
			if (ReadScene(Data, static_cast<size_t>(Size), OutScene, Error))
			{
				return true;
			}
			OutError = FString::Printf(TEXT("%s: %s"), *Path, *ToFString(Error));
			return false;
		};

		// Parse normal disk files directly instead of keeping an additional heap copy of the demo.
		auto Mapped = FPlatformFileManager::Get().GetPlatformFile().OpenMappedEx2(*Path);
		if (Mapped.HasValue() && Mapped.GetValue()->GetFileSize() > 0)
		{
			const TUniquePtr<IMappedFileRegion> Region(Mapped.GetValue()->MapRegion());
			if (Region)
			{
				return Parse(Region->GetMappedPtr(), Region->GetMappedSize());
			}
		}

		TArray64<uint8> Bytes;
		if (!FFileHelper::LoadFileToArray(Bytes, *Path))
		{
			OutError = FString::Printf(TEXT("无法读取 %s"), *Path);
			return false;
		}
		return Parse(Bytes.GetData(), Bytes.Num());
	}
}
