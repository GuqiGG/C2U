// Lists the variables, defaults and functions of the engine Water plugin's fluid simulation
// blueprints, to drive them from C++ (C2U.Probe.FluidSim, writes target/fluidsim-probe.txt).

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Components/ActorComponent.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/SCS_Node.h"
#include "Engine/SimpleConstructionScript.h"
#include "GameFramework/Actor.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "UObject/UnrealType.h"

namespace
{
void DumpClass(UClass* Class, FString& Out)
{
	if (!Class)
	{
		return;
	}
	Out += FString::Printf(TEXT("== %s (parent %s)\n"), *Class->GetPathName(), *GetNameSafe(Class->GetSuperClass()));
	const UObject* Defaults = Class->GetDefaultObject();
	for (TFieldIterator<FProperty> It(Class, EFieldIteratorFlags::ExcludeSuper); It; ++It)
	{
		FString Value;
		It->ExportTextItem_Direct(Value, It->ContainerPtrToValuePtr<void>(Defaults), nullptr, nullptr, PPF_None);
		Out += FString::Printf(TEXT("  var %s : %s = %s\n"), *It->GetAuthoredName(), *It->GetCPPType(), *Value.Left(160));
	}
	for (TFieldIterator<UFunction> It(Class, EFieldIteratorFlags::ExcludeSuper); It; ++It)
	{
		FString Params;
		for (TFieldIterator<FProperty> P(*It); P; ++P)
		{
			Params += FString::Printf(TEXT("%s %s, "), *P->GetCPPType(), *P->GetAuthoredName());
		}
		Out += FString::Printf(TEXT("  fn %s(%s)\n"), *It->GetName(), *Params);
	}
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UFluidSimProbe, "C2U.Probe.FluidSim",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UFluidSimProbe::RunTest(const FString& Parameters)
{
	FString Out;
	UClass* Actor = LoadClass<AActor>(nullptr, TEXT("/Water/FluidSimulation/Blueprints/BP_FluidSim_01.BP_FluidSim_01_C"));
	DumpClass(Actor, Out);
	if (UBlueprintGeneratedClass* Generated = Cast<UBlueprintGeneratedClass>(Actor))
	{
		if (Generated->SimpleConstructionScript)
		{
			for (USCS_Node* Node : Generated->SimpleConstructionScript->GetAllNodes())
			{
				Out += FString::Printf(TEXT("-- component %s : %s\n"), *Node->GetVariableName().ToString(), *GetNameSafe(Node->ComponentClass));
				if (Node->ComponentTemplate)
				{
					// Template overrides of the component's own blueprint variables.
					for (TFieldIterator<FProperty> It(Node->ComponentClass, EFieldIteratorFlags::ExcludeSuper); It; ++It)
					{
						FString Value;
						It->ExportTextItem_Direct(Value, It->ContainerPtrToValuePtr<void>(Node->ComponentTemplate), nullptr, nullptr, PPF_None);
						Out += FString::Printf(TEXT("     %s = %s\n"), *It->GetAuthoredName(), *Value.Left(160));
					}
				}
			}
		}
	}
	for (const TCHAR* Path : {TEXT("/Water/FluidSimulation/Blueprints/Components/ShallowWaterSimComponent.ShallowWaterSimComponent_C"),
		TEXT("/Water/FluidSimulation/Blueprints/Components/WaveFoamSimComponent.WaveFoamSimComponent_C"),
		TEXT("/Water/FluidSimulation/Blueprints/Examples/BP_Dynamic_Force_SkelMesh.BP_Dynamic_Force_SkelMesh_C"),
		TEXT("/Water/FluidSimulation/Blueprints/Examples/BP_Dynamic_Force_Component.BP_Dynamic_Force_Component_C")})
	{
		DumpClass(LoadClass<UObject>(nullptr, Path), Out);
	}
	const FString File = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir() / TEXT("../target/fluidsim-probe.txt"));
	FFileHelper::SaveStringToFile(Out, *File, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
	AddInfo(TEXT("Wrote ") + File);
	return TestTrue(TEXT("Fluid sim blueprint found"), Actor != nullptr);
}

#endif
