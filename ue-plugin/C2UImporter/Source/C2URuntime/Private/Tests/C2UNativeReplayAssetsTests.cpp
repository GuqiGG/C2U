#include "Misc/AutomationTest.h"

#if WITH_EDITOR && WITH_DEV_AUTOMATION_TESTS && 0
#include "C2UAgentModel.h"
#include "C2UWeaponModel.h"
#include "Dom/JsonObject.h"
#include "HAL/PlatformMisc.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UNativeReplayAssetsTest, "C2U.Native.ReplayAssets.Generate",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UNativeReplayAssetsTest::RunTest(const FString& Parameters)
{
	const FString Scene = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_NATIVE_SCENE"));
	if (Scene.IsEmpty())
	{
		return true;
	}
	const FString Manifest = Scene + TEXT(".agents.json");
	FString Text;
	TSharedPtr<FJsonObject> Root;
	if (!FFileHelper::LoadFileToString(Text, *Manifest)
		|| !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Root) || !Root)
	{
		AddError(TEXT("Unable to read recorded agent manifest: ") + Manifest);
		return false;
	}
	TSet<FString> UniquePaths;
	for (const TCHAR* Field : {TEXT("by_id"), TEXT("by_path"), TEXT("by_glove")})
	{
		const TSharedPtr<FJsonObject>* Entries = nullptr;
		if (Root->TryGetObjectField(Field, Entries) && Entries && Entries->IsValid())
		{
			for (const auto& Entry : (*Entries)->Values)
			{
				FString Path;
				if (Entry.Value->TryGetString(Path) && !Path.IsEmpty())
				{
					Path = FPaths::ConvertRelativePathToFull(FPaths::GetPath(Manifest), Path);
					FPaths::NormalizeFilename(Path);
					UniquePaths.Add(MoveTemp(Path));
				}
			}
		}
	}
	if (!TestTrue(TEXT("Recorded agent manifest contains source models"), !UniquePaths.IsEmpty()))
	{
		return false;
	}
	TArray<FString> Sources = UniquePaths.Array();
	Sources.Sort();
	bool bSucceeded = true;
	for (const FString& Path : Sources)
	{
		FString Error;
		if (!UC2UAgentModel::BuildNativeCache(Path, Error))
		{
			AddError(Path + TEXT(": ") + Error);
			bSucceeded = false;
		}
	}
	FString ItemError;
	if (!UC2UWeaponModel::BakeNativeCache(ItemError))
	{
		AddError(ItemError);
		bSucceeded = false;
	}
	AddInfo(FString::Printf(TEXT("Processed %d recorded agent and glove model paths"), Sources.Num()));
	return bSucceeded;
}
#endif
