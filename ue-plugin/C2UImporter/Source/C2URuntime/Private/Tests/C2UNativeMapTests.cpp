#include "Misc/AutomationTest.h"

#if WITH_EDITOR && WITH_DEV_AUTOMATION_TESTS

#include "C2UMapActor.h"
#include "C2USceneData.h"
#include "C2USceneFile.h"
#include "AssetCompilingManager.h"
#include "CollisionQueryParams.h"
#include "DistanceFieldAtlas.h"
#include "MeshCardBuild.h"
#include "StaticMeshResources.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/Engine.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "HAL/PlatformMisc.h"
#include "UObject/GarbageCollection.h"
#include "UObject/Package.h"

namespace
{
struct FNativeMapTestWorld
{
	UWorld* World = UWorld::CreateWorld(EWorldType::Game, false, TEXT("C2UNativeMapTest"));

	FNativeMapTestWorld()
	{
		GEngine->CreateNewWorldContext(EWorldType::Game).SetCurrentWorld(World);
	}

	~FNativeMapTestWorld()
	{
		GEngine->DestroyWorldContext(World);
		World->DestroyWorld(false);
	}
};

FString NativeMapTestPath()
{
	const FString Path = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_NATIVE_MAP_GLTF"));
	return Path.IsEmpty() ? AC2UMapActor::DefaultMapPath(TEXT("de_mirage")) : Path;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UNativeMapGenerate, "C2U.Native.Map.Generate",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UNativeMapGenerate::RunTest(const FString& Parameters)
{
	FNativeMapTestWorld TestWorld;
	AC2UMapActor* Map = TestWorld.World->SpawnActor<AC2UMapActor>();
	FString Error;
	const bool bReuse = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_NATIVE_MAP_REUSE")) == TEXT("1");
	if (!Map->GenerateNativeMap(NativeMapTestPath(), Error, bReuse))
	{
		AddError(Error);
		return false;
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UNativeMapWarmLighting, "C2U.Native.Map.WarmLighting",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UNativeMapWarmLighting::RunTest(const FString& Parameters)
{
	FNativeMapTestWorld TestWorld;
	AC2UMapActor* Map = TestWorld.World->SpawnActor<AC2UMapActor>();
	Map->bUseSwitchMemoryBudget = true;
	FString Error;
	const double Start = FPlatformTime::Seconds();
	if (!Map->LoadMap(NativeMapTestPath(), Error))
	{
		AddError(Error);
		return false;
	}
	if (!TestTrue(TEXT("Lighting is warmed for persistent native mesh packages"), Map->IsUsingNativeMap())
		|| !TestTrue(TEXT("Distance field and mesh card builders are available"), GDistanceFieldAsyncQueue && GCardRepresentationAsyncQueue))
	{
		return false;
	}
	FAssetCompilingManager::Get().FinishAllCompilation();
	GDistanceFieldAsyncQueue->BlockUntilAllBuildsComplete();
	GCardRepresentationAsyncQueue->BlockUntilAllBuildsComplete();
	TSet<const UStaticMesh*> Meshes;
	int32 Fields = 0, Cards = 0;
	for (const UStaticMeshComponent* Component : TInlineComponentArray<UStaticMeshComponent*>(Map))
	{
		const UStaticMesh* Mesh = Component->GetStaticMesh();
		if (!Mesh || Meshes.Contains(Mesh)) { continue; }
		Meshes.Add(Mesh);
		const FStaticMeshRenderData* Data = Mesh->GetRenderData();
		if (!Data || !Data->LODResources.IsValidIndex(0)) { continue; }
		const FStaticMeshLODResources& Lod = Data->LODResources[0];
		Fields += Lod.DistanceFieldData && Lod.DistanceFieldData->IsValid();
		Cards += Lod.CardRepresentationData && !Lod.CardRepresentationData->MeshCardsBuildData.CardBuildData.IsEmpty();
	}
	AddInfo(FString::Printf(TEXT("Native lighting ready: %d unique meshes, %d distance fields, %d mesh cards, %.1fs"),
		Meshes.Num(), Fields, Cards, FPlatformTime::Seconds() - Start));
	return TestTrue(TEXT("Native map has generated lighting data"), Fields > 0 && Cards > 0);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UNativeMapVerify, "C2U.Native.Map.Verify",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UNativeMapVerify::RunTest(const FString& Parameters)
{
	FNativeMapTestWorld TestWorld;
	AC2UMapActor* Map = TestWorld.World->SpawnActor<AC2UMapActor>();
	Map->bBuildCollision = true;
	Map->bUseSwitchMemoryBudget = true;
	const FString Path = NativeMapTestPath();
	FString Error;
	if (!Map->LoadMap(Path, Error))
	{
		AddError(Error);
		return false;
	}
	if (!TestTrue(TEXT("Preview resolves the saved native map assets"), Map->IsUsingNativeMap()))
	{
		return false;
	}
	TestTrue(TEXT("Native map contains Mirage geometry"), Map->GetNumMeshComponents() > 100);
	TestTrue(TEXT("Native map keeps local fixtures"), Map->GetNumLights() > 0);
	for (const UStaticMeshComponent* Component : TInlineComponentArray<UStaticMeshComponent*>(Map))
	{
		if (!TestTrue(TEXT("Native components use cache package meshes"), Component->GetStaticMesh()
			&& Component->GetStaticMesh()->GetOutermost()->GetName().StartsWith(TEXT("/C2UNativeMaps/"))))
		{
			return false;
		}
	}

	const FString ScenePath = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_TEST_SCENE"));
	if (!ScenePath.IsEmpty())
	{
		C2U::FScene Scene;
		if (!C2U::LoadSceneFile(ScenePath, Scene, Error))
		{
			AddError(Error);
			return false;
		}
		int32 Grounded = 0;
		int32 Supported = 0;
		const FCollisionQueryParams Query(TEXT("C2UNativeFloorCheck"), true);
		for (const C2U::FPlayerTrack& Track : Scene.Players)
		{
			for (size_t I = 0; I < Track.Num(); I += 509)
			{
				if (Track.Alive[I] && !Track.Airborne[I])
				{
					const FVector Feet(Track.Position[I].X, Track.Position[I].Y, Track.Position[I].Z);
					FHitResult Hit;
					++Grounded;
					Supported += TestWorld.World->LineTraceSingleByChannel(Hit, Feet + FVector(0, 0, 16),
						Feet - FVector(0, 0, 64), ECC_Visibility, Query);
				}
			}
		}
		TestTrue(TEXT("Native triangle collision supports the recorded grounded players"), Grounded > 50 && Supported >= Grounded * 97 / 100);
		const FVector MarketOrigin(-4874.26, 685.4125738, -182.88);
		TOptional<int32> MarketBreak;
		for (const C2U::FEvent& Event : Scene.Events)
		{
			const C2U::FValue* Evidence = Event.Find("evidence");
			const C2U::FValue* Position = Event.Find("position");
			if (Event.Name == "break_prop" && Event.Tick > Scene.Meta.FirstTick && Event.Tick <= Scene.Meta.LastTick
				&& Evidence && Evidence->Kind == C2U::FValue::EKind::Str && Evidence->Str == "entity_removed"
				&& Position && Position->Kind == C2U::FValue::EKind::Vec3
				&& FVector(Position->Vec3.X, Position->Vec3.Y, Position->Vec3.Z).Equals(MarketOrigin, 4.5))
			{
				if (!MarketBreak || Event.Tick < MarketBreak.GetValue())
				{
					MarketBreak = Event.Tick;
				}
			}
		}
		if (TestTrue(TEXT("The supplied Mirage replay records the market shutter removal"), MarketBreak.IsSet()))
		{
			const int32 BreakTick = MarketBreak.GetValue();
			AddInfo(FString::Printf(TEXT("Recorded Mirage market shutter break at tick %d"), BreakTick));
			Map->InitializeBreakableTimeline(Scene);
			const FVector MarketCenter(-4834, 693, -183);
			const auto CountVisible = [Map, MarketCenter](FName Tag)
			{
				int32 Count = 0;
				for (const UStaticMeshComponent* Component : TInlineComponentArray<UStaticMeshComponent*>(Map))
				{
					Count += Component->IsVisible() && Component->ComponentHasTag(Tag)
						&& FVector::DistSquared(Component->Bounds.Origin, MarketCenter) < FMath::Square(650.0);
				}
				return Count;
			};
			const FName IntactTag(TEXT("C2U.Breakable.Intact"));
			const FName FragmentTag(TEXT("C2U.Breakable.Fragment"));
			Map->SampleBreakables(BreakTick - 1);
			const int32 Intact = CountVisible(IntactTag);
			TestTrue(TEXT("The native market shutter is intact before the recorded event"), Intact > 0);
			Map->SampleBreakables(BreakTick);
			TestTrue(TEXT("At the recorded tick, the native intact shutter is hidden"), CountVisible(IntactTag) < Intact);
			TestTrue(TEXT("Native shutter fragments appear after the recorded event"), CountVisible(FragmentTag) >= 5);
			Map->SampleBreakables(BreakTick - 1);
			TestEqual(TEXT("Backward seek restores the native shutter"), CountVisible(IntactTag), Intact);
			TestEqual(TEXT("Backward seek hides the native shutter fragments"), CountVisible(FragmentTag), 0);
		}
	}

	const int32 NativeNodes = Map->GetNumMeshComponents();
	const FBox NativeBounds = Map->GetMapBounds();
	Map->Destroy();
	CollectGarbage(RF_Standalone);
	Map = TestWorld.World->SpawnActor<AC2UMapActor>();
	Map->bBuildCollision = true;
	Map->bUseSwitchMemoryBudget = true;
	// Keep the generated assets intact when exercising glTF fallback.
	const FString DisableName = TEXT("C2U_DISABLE_NATIVE_MAP");
	const FString Previous = FPlatformMisc::GetEnvironmentVariable(*DisableName);
	FPlatformMisc::SetEnvironmentVar(*DisableName, TEXT("1"));
	const bool bLoadedFallback = Map->LoadMap(Path, Error);
	FPlatformMisc::SetEnvironmentVar(*DisableName, *Previous);
	if (!bLoadedFallback)
	{
		AddError(Error);
		return false;
	}
	TestFalse(TEXT("Forced fallback uses the glTF import"), Map->IsUsingNativeMap());
	TestEqual(TEXT("Native and fallback map retain the same component count"), NativeNodes, Map->GetNumMeshComponents());
	const FBox FallbackBounds = Map->GetMapBounds();
	TestTrue(TEXT("Native and fallback map coordinates agree"),
		NativeBounds.Min.Equals(FallbackBounds.Min, 2.0) && NativeBounds.Max.Equals(FallbackBounds.Max, 2.0));
	return !HasAnyErrors();
}

#endif
