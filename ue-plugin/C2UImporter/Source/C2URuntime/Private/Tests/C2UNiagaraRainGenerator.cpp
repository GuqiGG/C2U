// Builds /Game/C2U/FX/NS_C2U_Rain, the storm rain, from the engine's own Niagara emitter
// template "Fountain" through the Niagara external edit API (UNiagaraExternalEditUtilities):
// a CPU-simulated, local-space box of falling drops that the viewer keeps around the camera
// (UC2UStormRain), drawn as velocity-aligned streaks with M_C2U_RainStreak (bound to the user
// parameter RainMaterial, so the viewer can feed it the daylight colour and the roof occlusion
// map). CPU, not GPU: the renderer never updates GPU particles in scene captures, which the
// video export and the snapshot tests render with. Dumps the final emitter, its compile state
// and stack issues to target/niagara-rain.txt.
// Run: C2U.Generate.NiagaraRain (editor; a rerun rebuilds the asset).

#include "Misc/AutomationTest.h"

#if WITH_EDITOR && WITH_DEV_AUTOMATION_TESTS

#include "JsonObjectConverter.h"
#include "Materials/MaterialInterface.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "NiagaraEmitter.h"
#include "NiagaraExternalSystemEditorUtilities.h"
#include "NiagaraSpriteRendererProperties.h"
#include "NiagaraSystem.h"
#include "NiagaraTypes.h"
#include "UObject/SavePackage.h"

namespace
{
const FName RainEmitter(TEXT("Rain"));
const FName EmitterUpdate(TEXT("EmitterUpdateScript"));
const FName ParticleSpawn(TEXT("ParticleSpawnScript"));
const FName ParticleUpdate(TEXT("ParticleUpdateScript"));

void Dump(UNiagaraSystem* System, FName Emitter, FNiagaraExternalEditContext& Context, FString& Out)
{
	FNiagaraExt_StackItemReference Ref(System, Emitter);
	FNiagaraExt_EmitterTopology Topology;
	UNiagaraExternalEditUtilities::GetEmitterTopology(Ref, Topology, Context);
	TArray<FNiagaraExt_ModuleInputValues> Values;
	UNiagaraExternalEditUtilities::GetEmitterInputValues(Ref, Values, Context);
	for (const FNiagaraExt_ModuleInputValues& Module : Values)
	{
		Out += FString::Printf(TEXT("== %s\n"), *Module.ModuleName.ToString());
		for (const FNiagaraExt_StackInputValueEntry& Input : Module.Inputs)
		{
			const UScriptStruct* Type = Input.Value.GetScriptStruct();
			FString Text;
			if (Type)
			{
				Type->ExportText(Text, Input.Value.GetMemory(), nullptr, nullptr, PPF_None, nullptr);
			}
			Out += FString::Printf(TEXT("   %s : %s = %s\n"), *Input.Name.ToString(), *GetNameSafe(Type), *Text.Left(300));
		}
	}
	for (int32 Index = 0; Index < Topology.Renderers.Num(); ++Index)
	{
		FNiagaraExt_StackItemReference RendererRef = Ref;
		RendererRef.RendererIndex = Index;
		FNiagaraExt_RendererData Data;
		UNiagaraExternalEditUtilities::GetRendererData(RendererRef, Data, Context);
		Out += FString::Printf(TEXT("== renderer %d\n%s\n"), Index, *Data.PropertyValues.Left(1500));
	}
}

// Sets module inputs of one emitter; failures are collected as test errors.
struct FStackEditor
{
	UNiagaraSystem* System;
	FName Emitter;
	FNiagaraExternalEditContext& Context;
	FAutomationTestBase& Test;

	FNiagaraExt_StackItemReference Input(FName Script, FName Module, FName Name) const
	{
		FNiagaraExt_StackItemReference Ref(System, Emitter, Script, Module);
		Ref.InputNameStack = {Name};
		return Ref;
	}

	void Apply(FName Script, FName Module, FName Name, const FNiagaraExt_StackInputValue& Value)
	{
		const int32 ErrorsBefore = Context.Errors.Num();
		UNiagaraExternalEditUtilities::SetStackInputData(Input(Script, Module, Name), Value, Context);
		for (int32 I = ErrorsBefore; I < Context.Errors.Num(); ++I)
		{
			Test.AddError(FString::Printf(TEXT("%s.%s: %s"), *Module.ToString(), *Name.ToString(), *Context.Errors[I].ToString()));
		}
	}

	void Float(FName Script, FName Module, FName Name, float Value)
	{
		FNiagaraFloat V;
		V.Value = Value;
		FNiagaraExt_StackInputValue Data;
		Data.InitializeAs<FNiagaraFloat>(V);
		Apply(Script, Module, Name, Data);
	}

	void Int(FName Script, FName Module, FName Name, int32 Value)
	{
		FNiagaraInt32 V;
		V.Value = Value;
		FNiagaraExt_StackInputValue Data;
		Data.InitializeAs<FNiagaraInt32>(V);
		Apply(Script, Module, Name, Data);
	}

	void Bool(FName Script, FName Module, FName Name, bool bValue)
	{
		FNiagaraBool V;
		V.SetValue(bValue);
		FNiagaraExt_StackInputValue Data;
		Data.InitializeAs<FNiagaraBool>(V);
		Apply(Script, Module, Name, Data);
	}

	void Vector(FName Script, FName Module, FName Name, const FVector3f& Value)
	{
		FNiagaraExt_StackInputValue Data;
		Data.InitializeAs(TVariantStructure<FVector3f>::Get(), reinterpret_cast<const uint8*>(&Value));
		Apply(Script, Module, Name, Data);
	}

	void Vector2(FName Script, FName Module, FName Name, const FVector2f& Value)
	{
		FNiagaraExt_StackInputValue Data;
		Data.InitializeAs(TVariantStructure<FVector2f>::Get(), reinterpret_cast<const uint8*>(&Value));
		Apply(Script, Module, Name, Data);
	}

	// Picks an enum entry of a static switch / enum input by (part of) its display name.
	void Enum(FName Script, FName Module, FName Name, const FString& Wanted)
	{
		FNiagaraExt_StackInputValue Current;
		UNiagaraExternalEditUtilities::GetStackInputData(Input(Script, Module, Name), Current, Context);
		const FNiagaraExt_StackInputData_Enum* Old = Current.GetPtr<FNiagaraExt_StackInputData_Enum>();
		if (!Old || !Old->Enum)
		{
			Test.AddError(FString::Printf(TEXT("%s.%s is not an enum input"), *Module.ToString(), *Name.ToString()));
			return;
		}
		FString Options;
		for (int32 Index = 0; Index < Old->Enum->NumEnums() - 1; ++Index)
		{
			const FString Display = Old->Enum->GetDisplayNameTextByIndex(Index).ToString();
			Options += TEXT(" [") + Display + TEXT("]");
			if (Display.Equals(Wanted, ESearchCase::IgnoreCase))
			{
				FNiagaraExt_StackInputData_Enum New;
				New.Enum = Old->Enum;
				New.EnumName = Old->Enum->GetNameByIndex(Index);
				FNiagaraExt_StackInputValue Data;
				Data.InitializeAs<FNiagaraExt_StackInputData_Enum>(New);
				Apply(Script, Module, Name, Data);
				return;
			}
		}
		Test.AddError(FString::Printf(TEXT("%s.%s has no entry '%s'; options:%s"), *Module.ToString(), *Name.ToString(), *Wanted, *Options));
	}

	void Remove(FName Script, FName Module)
	{
		UNiagaraExternalEditUtilities::RemoveModule(FNiagaraExt_StackItemReference(System, Emitter, Script, Module), Context);
	}
};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UNiagaraRainGenerator, "C2U.Generate.NiagaraRain",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UNiagaraRainGenerator::RunTest(const FString& Parameters)
{
	FNiagaraExternalEditContext Context;
	UNiagaraSystem* System = LoadObject<UNiagaraSystem>(nullptr, TEXT("/Game/C2U/FX/NS_C2U_Rain.NS_C2U_Rain"));
	if (System)
	{
		// Rebuild from scratch: drop the emitters of the previous run.
		FNiagaraExternalEditContext Clear(System);
		TArray<FName> Names;
		for (const FNiagaraEmitterHandle& Handle : System->GetEmitterHandles())
		{
			Names.Add(Handle.GetName());
		}
		for (const FName& Name : Names)
		{
			UNiagaraExternalEditUtilities::RemoveEmitter(FNiagaraExt_StackItemReference(System, Name), Clear);
		}
	}
	else
	{
		System = UNiagaraExternalEditUtilities::CreateNiagaraSystem(TEXT("NS_C2U_Rain"), TEXT("/Game/C2U/FX"), nullptr, Context);
	}
	if (!TestNotNull(TEXT("Rain system created"), System))
	{
		for (const FText& Error : Context.Errors) AddError(Error.ToString());
		return false;
	}
	FNiagaraExternalEditContext Edit(System);
	UNiagaraEmitter* Template = LoadObject<UNiagaraEmitter>(nullptr, TEXT("/Niagara/DefaultAssets/Templates/Emitters/Fountain.Fountain"));
	FNiagaraExt_EmitterTopology Added;
	UNiagaraExternalEditUtilities::AddEmitter(Template, RainEmitter, Added, Edit);

	// CPU simulation in the component's space: the viewer moves the component with the camera,
	// so the rain box travels with any view, including the scene captures of the video export
	// and the tests (the renderer never updates GPU particles in scene captures).
	// (Set directly: SetEmitterData with a partial property set resets the rest, such as the
	// emitter's platform scalability, and the emitter then never runs.)
	for (FNiagaraEmitterHandle& Handle : System->GetEmitterHandles())
	{
		if (FVersionedNiagaraEmitterData* Data = Handle.GetEmitterData())
		{
			Handle.GetInstance().Emitter->Modify();
			Data->SimTarget = ENiagaraSimTarget::CPUSim;
			Data->bLocalSpace = true;
			Handle.GetInstance().Emitter->PostEditChange();
		}
	}
	{
		// A new system plays once for 5 s; the rain runs until the storm ends.
		FStackEditor SystemStack{System, NAME_None, Edit, *this};
		SystemStack.Enum(TEXT("SystemUpdateScript"), TEXT("SystemState"), TEXT("Loop Behavior"), TEXT("Infinite"));
	}
	FStackEditor Rain{System, RainEmitter, Edit, *this};
	// The fountain's arc, drag and fading are not rain.
	Rain.Remove(ParticleUpdate, TEXT("GravityForce"));
	Rain.Remove(ParticleUpdate, TEXT("Drag"));
	Rain.Remove(ParticleUpdate, TEXT("ScaleColor"));

	// Heavy rain: ~22,000 streaks alive in a 44 x 44 x 18 m box around the camera. Each falls at
	// terminal speed (9.5 m/s, slanted a little by the wind) for 0.9-1.4 s; the material fades it
	// in and out over its life, so drops never pop.
	Rain.Float(EmitterUpdate, TEXT("SpawnRate"), TEXT("SpawnRate"), 19000.f);
	Rain.Float(ParticleSpawn, TEXT("InitializeParticle"), TEXT("Lifetime Min"), 0.9f);
	Rain.Float(ParticleSpawn, TEXT("InitializeParticle"), TEXT("Lifetime Max"), 1.4f);
	Rain.Enum(ParticleSpawn, TEXT("InitializeParticle"), TEXT("Sprite Size Mode"), TEXT("Random Non-Uniform"));
	Rain.Enum(ParticleSpawn, TEXT("InitializeParticle"), TEXT("Sprite Rotation Mode"), TEXT("Unset"));
	Rain.Enum(ParticleSpawn, TEXT("ShapeLocation"), TEXT("Shape Primitive"), TEXT("Box / Plane"));
	Rain.Enum(ParticleSpawn, TEXT("AddVelocity"), TEXT("Velocity Mode"), TEXT("Linear"));
	{
		// Inputs behind the static switches above appear once the stack has been rebuilt.
		FNiagaraExternalEditContext Switched(System);
		FStackEditor After{System, RainEmitter, Switched, *this};
		After.Vector2(ParticleSpawn, TEXT("InitializeParticle"), TEXT("Sprite Size Min"), FVector2f(1.15f, 50.f));
		After.Vector2(ParticleSpawn, TEXT("InitializeParticle"), TEXT("Sprite Size Max"), FVector2f(2.0f, 95.f));
		After.Vector(ParticleSpawn, TEXT("ShapeLocation"), TEXT("Box Size"), FVector3f(4400.f, 4400.f, 1800.f));
		After.Vector(ParticleSpawn, TEXT("AddVelocity"), TEXT("Velocity"), FVector3f(70.f, 28.f, -950.f));
	}

	// Streak renderer: velocity aligned, no shadows, material from the RainMaterial user parameter.
	UMaterialInterface* Streak = LoadObject<UMaterialInterface>(nullptr, TEXT("/Game/C2U/Materials/M_C2U_RainStreak.M_C2U_RainStreak"));
	TestNotNull(TEXT("Rain streak material"), Streak);
	const FNiagaraVariable MaterialParam(FNiagaraTypeDefinition(UMaterialInterface::StaticClass()), TEXT("User.RainMaterial"));
	System->GetExposedParameters().AddParameter(MaterialParam, true);
	System->GetExposedParameters().SetUObject(Streak, MaterialParam);
	for (FNiagaraEmitterHandle& Handle : System->GetEmitterHandles())
	{
		FVersionedNiagaraEmitterData* Data = Handle.GetEmitterData();
		if (!Data)
		{
			continue;
		}
		for (UNiagaraRendererProperties* Renderer : Data->GetRenderers())
		{
			if (UNiagaraSpriteRendererProperties* Sprite = Cast<UNiagaraSpriteRendererProperties>(Renderer))
			{
				Sprite->Modify();
				Sprite->Material = Streak;
				Sprite->MaterialUserParamBinding.Parameter = MaterialParam;
				Sprite->Alignment = ENiagaraSpriteAlignment::VelocityAligned;
				Sprite->FacingMode = ENiagaraSpriteFacingMode::FaceCameraPosition;
				Sprite->bCastShadows = false;
				Sprite->SortMode = ENiagaraSortMode::None;
				FPropertyChangedEvent Changed(nullptr);
				Sprite->PostEditChangeProperty(Changed);
			}
		}
	}
	// GPU simulation: the component follows the camera, the drops stay within ~25 m of it.
	System->bFixedBounds = true;
	System->SetFixedBounds(FBox(FVector(-3400.0), FVector(3400.0)));
	for (const FText& Error : Edit.Errors) AddError(Error.ToString());

	System->RequestCompile(true);
	System->WaitForCompilationComplete(true);
	UPackage* Package = System->GetOutermost();
	Package->MarkPackageDirty();
	FSavePackageArgs Save;
	Save.TopLevelFlags = RF_Public | RF_Standalone;
	const FString File = FPackageName::LongPackageNameToFilename(Package->GetName(), FPackageName::GetAssetPackageExtension());
	TestTrue(TEXT("Rain system saved"), UPackage::SavePackage(Package, System, *File, Save));

	FString Out;
	{
		FNiagaraExternalEditContext Diagnose(System);
		FNiagaraExt_SystemCompileState State;
		UNiagaraExternalEditUtilities::GetSystemCompileState(System, State, Diagnose);
		FString Json;
		FJsonObjectConverter::UStructToJsonObjectString(State, Json);
		Out += TEXT("== compile\n") + Json.Left(6000) + TEXT("\n");
		TestFalse(TEXT("Rain system compiles"), State.bHasErrors);
		FNiagaraExt_StackIssues Issues;
		UNiagaraExternalEditUtilities::GetStackIssues(System, Issues, Diagnose);
		FString IssuesJson;
		FJsonObjectConverter::UStructToJsonObjectString(Issues, IssuesJson);
		Out += TEXT("== issues\n") + IssuesJson.Left(8000) + TEXT("\n");
		for (const TCHAR* Script : {TEXT("SystemSpawnScript"), TEXT("SystemUpdateScript")})
		{
			TArray<FNiagaraExt_ModuleInputValues> SystemValues;
			UNiagaraExternalEditUtilities::GetScriptStackInputValues(FNiagaraExt_StackItemReference(System, NAME_None, Script), SystemValues, Diagnose);
			for (const FNiagaraExt_ModuleInputValues& Module : SystemValues)
			{
				Out += FString::Printf(TEXT("== system %s / %s\n"), Script, *Module.ModuleName.ToString());
				for (const FNiagaraExt_StackInputValueEntry& Input : Module.Inputs)
				{
					FString Text;
					if (const UScriptStruct* Type = Input.Value.GetScriptStruct())
					{
						Type->ExportText(Text, Input.Value.GetMemory(), nullptr, nullptr, PPF_None, nullptr);
					}
					Out += FString::Printf(TEXT("   %s = %s\n"), *Input.Name.ToString(), *Text.Left(240));
				}
			}
		}
		for (const FText& Error : Diagnose.Errors) AddInfo(TEXT("diagnose: ") + Error.ToString());
	}
	Dump(System, RainEmitter, Edit, Out);
	const FString DumpFile = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir() / TEXT("../target/niagara-rain.txt"));
	FFileHelper::SaveStringToFile(Out, *DumpFile, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
	AddInfo(TEXT("Wrote ") + DumpFile);
	return true;
}

#endif
