// Background import of one weapon model (UC2UWeaponModel::SetAsyncImports). glTFRuntime decodes
// the textures and builds the mesh data on a worker thread and calls back on the game thread;
// this object receives those callbacks (they are dynamic delegates) and loads the model's
// meshes one after another. Implemented in C2UWeaponModel.cpp.

#pragma once

#include "CoreMinimal.h"
#include "UObject/Object.h"
#include "C2UWeaponImportTask.generated.h"

class UglTFRuntimeAsset;
class USkeletalMesh;
class UStaticMesh;
class FglTFRuntimeParser;
struct FAsyncWeaponImport;

UCLASS(Transient)
class UC2UWeaponImportTask : public UObject
{
	GENERATED_BODY()

public:
	// Reads and prepares the model off-thread before beginning the mesh pipeline.
	static void PumpQueue();

	UFUNCTION()
	void OnSkeletalMesh(USkeletalMesh* Mesh);

	UFUNCTION()
	void OnStaticMesh(UStaticMesh* Mesh);

	UPROPERTY()
	TObjectPtr<UglTFRuntimeAsset> Asset;

	// Keeps the imported meshes alive until the waiting components display them.
	UPROPERTY()
	TArray<TObjectPtr<UObject>> Loaded;

	TSharedPtr<FAsyncWeaponImport> State;

private:
	void Start();
	void BeginMeshes(TSharedPtr<FglTFRuntimeParser> Parser);
	void Step();
	void Received(UObject* Mesh);
	void Finish();
};
