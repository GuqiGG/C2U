#include "C2UGameMode.h"
#include "Camera/PlayerCameraManager.h"
#include "Components/PostProcessComponent.h"
#include "Materials/MaterialInterface.h"
#include "Engine/Texture2D.h"
#include "ImageUtils.h"
#include "C2UWeaponModel.h"

#include "C2UFreeCameraPawn.h"
#include "C2UMapActor.h"
#include "C2UPlayerProxy.h"
#include "C2UReplayActor.h"
#include "C2USceneFile.h"
#include "C2USkyActor.h"
#include "C2UViewerHUD.h"
#include "C2UPlayerController.h"
#include "Algo/BinarySearch.h"
#include "Camera/CameraComponent.h"
#include "Containers/StringConv.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "GameFramework/FloatingPawnMovement.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformMemory.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformProcess.h"
#include "Misc/CommandLine.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/CoreDelegates.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "RenderUtils.h"
#include "Async/Async.h"
#include "Engine/GameViewportClient.h"
#include "Misc/App.h"
#include "UnrealClient.h"
#if WITH_EDITOR
#include "AssetCompilingManager.h"
#include "ShaderCompiler.h"
#endif

DEFINE_LOG_CATEGORY_STATIC(LogC2UGame, Log, All);

namespace
{
constexpr const TCHAR* LumenGI = TEXT("r.Lumen.DiffuseIndirect.Allow");
constexpr const TCHAR* LumenReflections = TEXT("r.Lumen.Reflections.Allow");
constexpr const TCHAR* LumenHWRT = TEXT("r.Lumen.HardwareRayTracing");
constexpr const TCHAR* HitLighting = TEXT("r.Lumen.HardwareRayTracing.LightingMode");
constexpr const TCHAR* ViewerSettings = TEXT("C2U.Viewer");
constexpr const TCHAR* WaxyWetReflectionsSetting = TEXT("WaxyWetReflections");

IConsoleVariable* FindRenderSetting(const TCHAR* Name)
{
	// Console variables are engine-owned. Cache the four handles read by Slate each frame.
	static IConsoleVariable* GI = IConsoleManager::Get().FindConsoleVariable(LumenGI);
	static IConsoleVariable* Reflections = IConsoleManager::Get().FindConsoleVariable(LumenReflections);
	static IConsoleVariable* Hardware = IConsoleManager::Get().FindConsoleVariable(LumenHWRT);
	static IConsoleVariable* Lighting = IConsoleManager::Get().FindConsoleVariable(HitLighting);
	if (Name == LumenGI) { return GI; }
	if (Name == LumenReflections) { return Reflections; }
	if (Name == LumenHWRT) { return Hardware; }
	if (Name == HitLighting) { return Lighting; }
	return IConsoleManager::Get().FindConsoleVariable(Name);
}

int32 GetRenderSetting(const TCHAR* Name)
{
	const IConsoleVariable* Var = FindRenderSetting(Name);
	return Var ? Var->GetInt() : 0;
}

void SetRenderSetting(const TCHAR* Name, int32 Value)
{
	if (IConsoleVariable* Var = FindRenderSetting(Name))
	{
		if (Var->GetInt() != Value)
		{
			Var->Set(Value, ECVF_SetByConsole);
		}
	}
}

FString FindCli()
{
	FString Override;
	if (FParse::Value(FCommandLine::Get(), TEXT("C2UCli="), Override))
	{
		return FPaths::ConvertRelativePathToFull(Override);
	}
	const FString BesideGame = FPaths::ConvertRelativePathToFull(FPlatformProcess::BaseDir(), TEXT("c2u.exe"));
	if (FPaths::FileExists(BesideGame))
	{
		return BesideGame;
	}
	const FString ProjectDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
	const FString BesideProject = ProjectDir / TEXT("c2u.exe");
	if (FPaths::FileExists(BesideProject))
	{
		return BesideProject;
	}
	return FPaths::ConvertRelativePathToFull(ProjectDir, TEXT("../target/release/c2u.exe"));
}

FString QuoteFile(const FString& File)
{
	// A validated Windows file path contains no quote and cannot end in a slash.
	return FString::Printf(TEXT("\"%s\""), *File);
}

bool IsMapName(const FString& Name)
{
	if (Name.IsEmpty())
	{
		return false;
	}
	for (TCHAR Ch : Name)
	{
		if (!((Ch >= 'A' && Ch <= 'Z') || (Ch >= 'a' && Ch <= 'z') || (Ch >= '0' && Ch <= '9') || Ch == '_'))
		{
			return false;
		}
	}
	return true;
}

void LogSwitchMemory(const TCHAR* Phase)
{
	const FPlatformMemoryStats Stats = FPlatformMemory::GetStats();
	constexpr uint64 MiB = 1024ull * 1024;
	UE_LOG(LogC2UGame, Log, TEXT("Content switch %s: process commit %llu MiB, available commit %llu MiB, physical free %llu MiB"),
		Phase, Stats.UsedVirtual / MiB, Stats.AvailableVirtual / MiB, Stats.AvailablePhysical / MiB);
}

FString FromCliBytes(const TArray<uint8>& Bytes)
{
	if (Bytes.IsEmpty())
	{
		return FString();
	}
	const FUTF8ToTCHAR Text(reinterpret_cast<const UTF8CHAR*>(Bytes.GetData()), Bytes.Num());
	return FString(Text.Length(), Text.Get());
}
}

AC2UGameMode::AC2UGameMode()
{
	PlayerControllerClass = AC2UPlayerController::StaticClass();
	HUDClass = AC2UViewerHUD::StaticClass();
	DefaultPawnClass = AC2UFreeCameraPawn::StaticClass();
	PrimaryActorTick.bCanEverTick = true;
}

void AC2UGameMode::StartPlay()
{
	Super::StartPlay();
	if (FParse::Param(FCommandLine::Get(), TEXT("C2UPreview")))
	{
		SetHitLightingEnabled(false);
	}
	bHWRTRequested = GetRenderSetting(LumenHWRT) != 0;
	if (!SupportsLiveHWRT())
	{
		// Explicit -noraytracing takes precedence for this process. A choice made
		// later in the panel is read on a launch with ray tracing available.
		bHWRTRequested = false;
	}
	else
	{
		if (GConfig)
		{
			GConfig->GetBool(ViewerSettings, TEXT("LumenHWRT"), bHWRTRequested, GGameUserSettingsIni);
		}
		SetRenderSetting(LumenHWRT, bHWRTRequested ? 1 : 0);
	}

	// Weapon skins import in the background in the viewer, so a weapon switch never stalls
	// playback (tests and clip export keep synchronous imports for exact frames).
	// Keep the viewer uncapped. Recording uses the selected fixed time step.
	if (!IsRecordingProcess())
	{
		if (IConsoleVariable* MaxFps = IConsoleManager::Get().FindConsoleVariable(TEXT("t.MaxFPS")))
		{
			MaxFps->Set(0.f, ECVF_SetByConsole);
		}
		SetRenderSetting(TEXT("r.VSync"), 0);
	}
	// A recording keeps synchronous imports, so every frame shows the final models.
	UC2UWeaponModel::SetAsyncImports(!IsRecordingProcess());
	if (IsRecordingProcess())
	{
		FParse::Value(FCommandLine::Get(), TEXT("C2URecord="), RecordDir);
		FParse::Value(FCommandLine::Get(), TEXT("C2UProgress="), RecordProgressPath);
		FParse::Value(FCommandLine::Get(), TEXT("C2UStart="), RecordStart);
		FParse::Value(FCommandLine::Get(), TEXT("C2USeconds="), RecordSeconds);
		FParse::Value(FCommandLine::Get(), TEXT("C2UPov="), RecordPov);
		FParse::Value(FCommandLine::Get(), TEXT("C2UFps="), RecordFps);
		bRecordStylized = FParse::Param(FCommandLine::Get(), TEXT("C2UStylizedClip"));
		FParse::Value(FCommandLine::Get(), TEXT("C2URecordWidth="), RecordResolution.X);
		FParse::Value(FCommandLine::Get(), TEXT("C2URecordHeight="), RecordResolution.Y);
		if (RecordFps < 1 || RecordFps > 120)
		{
			UE_LOG(LogTemp, Error, TEXT("C2U movie: invalid recording frame rate %d"), RecordFps);
			FPlatformMisc::RequestExitWithStatus(false, 2);
			return;
		}
		IFileManager::Get().MakeDirectory(*RecordDir, true);
		// Game time advances exactly one video frame per engine frame, however long it renders.
		FApp::SetUseFixedTimeStep(true);
		FApp::SetFixedDeltaTime(1.0 / RecordFps);
		RecordWrites = MakeShared<TAtomic<int32>, ESPMode::ThreadSafe>(0);
		RecordWriteFailed = MakeShared<TAtomic<bool>, ESPMode::ThreadSafe>(false);
		RecordShotHandle = UGameViewportClient::OnScreenshotCaptured().AddUObject(this, &AC2UGameMode::OnRecordShot);
		RecordState = ERecordState::WaitReplay;
		PublishRecordProgress(0);
	}
	Sky = GetWorld()->SpawnActor<AC2USkyActor>();
	if (Sky)
	{
		if (IsRecordingProcess())
		{
			const float BlurScale = GetRecordedMotionBlurScale();
			Sky->SetRecordedMotionBlurScale(BlurScale);
			UE_LOG(LogC2UGame, Display, TEXT("Clip motion blur at %d fps: %.2fx"), RecordFps, BlurScale);
		}
		float Lift = Sky->NightLift;
		if (GConfig)
		{
			GConfig->GetFloat(ViewerSettings, TEXT("NightLift"), Lift, GGameUserSettingsIni);
		}
		FParse::Value(FCommandLine::Get(), TEXT("C2UNightLift="), Lift); // a clip uses the viewer's value
		Sky->SetNightLift(Lift);
	}
	float StartTime = 0.f;
	if (Sky && FParse::Value(FCommandLine::Get(), TEXT("C2UTime="), StartTime))
	{
		Sky->SetTimeOfDay(StartTime);
	}
	if (Sky && FParse::Param(FCommandLine::Get(), TEXT("C2UStorm")))
	{
		Sky->SetStormEnabled(true);
	}

	if (GConfig)
	{
		GConfig->GetBool(ViewerSettings, WaxyWetReflectionsSetting, bWaxyWetReflectionsEnabled, GGameUserSettingsIni);
	}
	int32 WaxyWetReflections = 0;
	if (FParse::Value(FCommandLine::Get(), TEXT("C2UWaxyWetReflections="), WaxyWetReflections))
	{
		bWaxyWetReflectionsEnabled = WaxyWetReflections != 0;
	}
	if (Sky) { Sky->SetWetReflectionQuality(bWaxyWetReflectionsEnabled); }
	if (bWaxyWetReflectionsEnabled)
	{
		SetRenderSetting(LumenReflections, 1);
		if (SupportsLiveHWRT()) { SetRenderSetting(LumenHWRT, 1); }
	}
	if (UC2UWetnessSubsystem* Wetness = GetWorld()->GetSubsystem<UC2UWetnessSubsystem>())
	{
		Wetness->SetWaxyWetReflectionsEnabled(bWaxyWetReflectionsEnabled);
	}

	FString ScenePath;
	if (!FParse::Value(FCommandLine::Get(), TEXT("C2UScene="), ScenePath) || ScenePath.IsEmpty())
	{
		ImportStatus = TEXT("打开本地录像，或者先浏览本机地图。");
		return;
	}
	ScenePath = FPaths::ConvertRelativePathToFull(ScenePath);
	FString MapPath;
	if (FParse::Value(FCommandLine::Get(), TEXT("C2UMap="), MapPath) && !MapPath.IsEmpty())
	{
		MapPath = FPaths::ConvertRelativePathToFull(MapPath);
	}
	FString Error;
	if (!OpenReplay(ScenePath, MapPath, IsRecordingProcess(), Error, FParse::Param(FCommandLine::Get(), TEXT("C2UPreview"))) && IsRecordingProcess())
	{
		UE_LOG(LogTemp, Error, TEXT("C2U movie: %s"), *Error);
		RecordState = ERecordState::Off;
		FPlatformMisc::RequestExitWithStatus(false, 2);
	}
	StartupError = MoveTemp(Error);
}

void AC2UGameMode::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	TickRecording();
	if (CliProcess.IsValid())
	{
		DrainCli();
		int32 ExitCode = 0;
		if (FPlatformProcess::GetProcReturnCode(CliProcess, &ExitCode))
		{
			DrainCli();
			CloseCli();
			CompleteCli(ExitCode);
		}
	}
	if (ClipProcess.IsValid() && FPlatformTime::Seconds() >= NextClipProgressRead)
	{
		NextClipProgressRead = FPlatformTime::Seconds() + 0.25;
		FString Snapshot;
		if (FFileHelper::LoadFileToString(Snapshot, *(FPaths::GetPath(ClipOutput) / TEXT("progress.txt"))))
		{
			TArray<FString> Fields;
			Snapshot.ParseIntoArrayWS(Fields);
			int32 Done = 0, Total = 0;
			if (Fields.Num() == 4 && Fields[0] == TEXT("v1") && LexTryParseString(Done, *Fields[2])
				&& LexTryParseString(Total, *Fields[3]) && Done >= 0 && Total >= Done)
			{
				if (Fields[1] == TEXT("loading"))
				{
					ClipProgress.Reset();
					ClipRenderStatus = TEXT("正在加载地图和录像…");
				}
				else if (Total > 0 && (Fields[1] == TEXT("rendering") || Fields[1] == TEXT("encoding")))
				{
					ClipProgress = float(Done) / float(Total);
					if (Fields[1] == TEXT("rendering"))
					{
						UpdateClipPreview(Done);
					}
					ClipRenderStatus = FString::Printf(TEXT("%s  %d / %d 帧（%d%%）"),
						Fields[1] == TEXT("encoding") ? TEXT("正在编码 MP4") : TEXT("正在渲染"),
						Done, Total, FMath::RoundToInt(100.f * ClipProgress.GetValue()));
				}
			}
		}
	}
	int32 ClipExitCode = 0;
	if (ClipProcess.IsValid() && FPlatformProcess::GetProcReturnCode(ClipProcess, &ClipExitCode))
	{
		FPlatformProcess::CloseProc(ClipProcess);
		ClipProcess.Reset();
		FString Detail;
		FFileHelper::LoadFileToString(Detail, *(FPaths::GetPath(ClipOutput) / TEXT("status.txt")));
		if (ClipExitCode == 0 && IFileManager::Get().FileSize(*ClipOutput) > 0)
		{
			ClipRenderStatus = TEXT("MP4 已保存：") + ClipOutput;
		}
		else
		{
			ClipRenderStatus = Detail.TrimStartAndEnd();
			if (ClipRenderStatus.IsEmpty())
			{
				ClipRenderStatus = FString::Printf(TEXT("片段导出失败（退出码 %d），详情见 %s"), ClipExitCode, *FPaths::GetPath(ClipOutput));
			}
		}
		UE_LOG(LogC2UGame, Display, TEXT("%s"), *ClipRenderStatus);
		ClipFrameHandle = FCoreDelegates::OnEndFrame.AddUObject(this, &AC2UGameMode::FinishClipRender);
	}
}

void AC2UGameMode::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	UGameViewportClient::OnScreenshotCaptured().Remove(RecordShotHandle);
	RecordShotHandle.Reset();
	UC2UWeaponModel::SetAsyncImports(false);
	FCoreDelegates::OnEndFrame.Remove(ContentSwitchHandle);
	ContentSwitchHandle.Reset();
	FCoreDelegates::OnEndFrame.Remove(ClipFrameHandle);
	ClipFrameHandle.Reset();
	if (ClipProcess.IsValid())
	{
		FPlatformProcess::TerminateProc(ClipProcess, true);
		FPlatformProcess::CloseProc(ClipProcess);
		ClipProcess.Reset();
	}
	if (CliProcess.IsValid())
	{
		FPlatformProcess::TerminateProc(CliProcess, true);
	}
	CloseCli();
	if (!PendingScene.IsEmpty() && PendingScene != ActiveScenePath)
	{
		IFileManager::Get().Delete(*PendingScene, false, true);
		IFileManager::Get().Delete(*(PendingScene + TEXT(".agents.json")), false, true);
	}
	Super::EndPlay(EndPlayReason);
}

AC2UMapActor* AC2UGameMode::GetMap() const
{
	return Replay ? Replay->GetMap() : PreviewMap.Get();
}

void AC2UGameMode::RenderClip(double StartTick, double EndTick, int32 ViewedPlayer, const FC2UClipExportSettings& Settings)
{
	if (IsClipRenderBusy())
	{
		return;
	}
	if (IsImportBusy())
	{
		ClipRenderStatus = TEXT("请等当前的导入或换图完成。");
		return;
	}
#if PLATFORM_WINDOWS && WITH_EDITOR && WITH_DEV_AUTOMATION_TESTS
	if (Settings.Resolution.X < 2 || Settings.Resolution.X > 3840 || Settings.Resolution.X % 2 != 0
		|| Settings.Resolution.Y < 2 || Settings.Resolution.Y > 2160 || Settings.Resolution.Y % 2 != 0
		|| Settings.Fps < 1 || Settings.Fps > 120 || Settings.BitrateMbps < 0 || Settings.BitrateMbps > 200)
	{
		ClipRenderStatus = TEXT("片段导出设置超出支持范围。");
		return;
	}
	if (GIsEditor)
	{
		ClipRenderStatus = TEXT("片段导出只能在独立查看器里使用，编辑器里不行。");
		return;
	}
	const C2U::FScene* Scene = Replay ? Replay->GetScene() : nullptr;
	const AC2UMapActor* Map = GetMap();
	if (!Scene || !IsValid(Map))
	{
		ClipRenderStatus = TEXT("请先打开录像并加载地图，再导出片段。");
		return;
	}
	const FString ReplaySource = FPaths::ConvertRelativePathToFull(Replay->SceneFile.FilePath.IsEmpty() ? ActiveScenePath : Replay->SceneFile.FilePath);
	if (!FPaths::FileExists(ReplaySource))
	{
		ClipRenderStatus = TEXT("当前录像的源文件已移动或删除，无法导出片段。");
		return;
	}
	if (!Replay->GetProxies().IsValidIndex(ViewedPlayer))
	{
		ClipRenderStatus = TEXT("请先选择要导出视角的玩家。");
		return;
	}
	const double TickRate = Scene->Meta.TickRate;
	if (!FMath::IsFinite(StartTick) || !FMath::IsFinite(EndTick) || !FMath::IsFinite(TickRate)
		|| TickRate <= 0.0 || StartTick < Scene->Meta.FirstTick || EndTick > Scene->Meta.LastTick || EndTick <= StartTick)
	{
		ClipRenderStatus = TEXT("请先设好起点和终点（终点要在起点之后）。");
		return;
	}
	const FString ProjectDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
	const FString Script = FPaths::ConvertRelativePathToFull(ProjectDir, TEXT("../scripts/render-clip.ps1"));
	const FString Editor = FPaths::ConvertRelativePathToFull(FPlatformProcess::BaseDir(), TEXT("UnrealEditor-Cmd.exe"));
	const FString PowerShell = FPlatformMisc::GetEnvironmentVariable(TEXT("SystemRoot")) / TEXT("System32/WindowsPowerShell/v1.0/powershell.exe");
	if (!FPaths::FileExists(Script) || !FPaths::FileExists(Editor) || !FPaths::FileExists(PowerShell))
	{
		ClipRenderStatus = TEXT("缺少片段导出脚本、UnrealEditor-Cmd 或 Windows PowerShell。");
		return;
	}
	FString MapPath = Replay->MapFile.FilePath;
	if (MapPath.IsEmpty())
	{
		MapPath = AC2UMapActor::DefaultMapPath(ActiveMapName);
	}
	MapPath = FPaths::ConvertRelativePathToFull(ProjectDir, MapPath);
	if (!FPaths::FileExists(MapPath))
	{
		ClipRenderStatus = TEXT("找不到这个录像对应的地图导出。");
		return;
	}
	const FString Folder = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("C2U/Clips")
		/ FGuid::NewGuid().ToString(EGuidFormats::Digits));
	if (!IFileManager::Get().MakeDirectory(*Folder, true))
	{
		ClipRenderStatus = TEXT("无法在 Saved 下创建片段输出目录。");
		return;
	}

	ClipOutput = Folder / TEXT("clip.mp4");
	ClipScenePath = ReplaySource;
	ClipMapPath = MapPath;
	ClipPowerShell = PowerShell;
	ClipRestoreTick = Replay->GetPlaybackTick();
	ClipRestoreRate = Replay->PlaybackRate;
	bClipRestorePlaying = Replay->IsPlaying();
	bClipRestoreReducedTextures = Map->bUseSwitchMemoryBudget;
	ClipRestorePlayer = INDEX_NONE;
	if (const APlayerController* PC = GetWorld()->GetFirstPlayerController())
	{
		ClipRestorePlayer = Replay->GetSpectatorPlayerIndex(PC->GetViewTarget());
		ClipRestoreCameraRotation = PC->GetControlRotation();
		if (const APawn* Pawn = PC->GetPawn())
		{
			ClipRestoreCameraLocation = Pawn->GetActorLocation();
		}
	}
	const double StartSeconds = (StartTick - Scene->Meta.FirstTick) / TickRate;
	const double Duration = (EndTick - StartTick) / TickRate;
	ClipArguments = FString::Printf(TEXT("-NoProfile -NonInteractive -ExecutionPolicy Bypass -File %s -Scene %s -Map %s -Editor %s -Output %s")
		TEXT(" -Player %d -StartSeconds %.17g -DurationSeconds %.17g -TimeOfDay %.9g -ViewerPid %u"),
		*QuoteFile(Script), *QuoteFile(ClipScenePath), *QuoteFile(ClipMapPath), *QuoteFile(Editor), *QuoteFile(ClipOutput),
		ViewedPlayer + 1, StartSeconds, Duration, Sky ? Sky->TimeOfDay : 12.f, FPlatformProcess::GetCurrentProcessId());
	ClipArguments += FString::Printf(TEXT(" -Width %d -Height %d -Fps %d -BitrateMbps %d"),
		Settings.Resolution.X, Settings.Resolution.Y, Settings.Fps, Settings.BitrateMbps);
	if (Settings.bStylized) { ClipArguments += TEXT(" -Stylized"); }
	if (Sky && Sky->IsStormEnabled())
	{
		ClipArguments += TEXT(" -Storm");
	}
	ClipArguments += FString::Printf(TEXT(" -NightLift %.3f -WaxyWetReflections %d"),
		GetNightLift(), bWaxyWetReflectionsEnabled ? 1 : 0);
	ClipProgress.Reset();
	NextClipProgressRead = 0.0;
	ClipPreview = nullptr;
	ClipFramesDir.Reset();
	ClipPreviewFrame = INDEX_NONE;
	NextClipPreview = 0.0;
	ClipRenderStatus = TEXT("正在准备导出片段…");
	ClipFrameHandle = FCoreDelegates::OnEndFrame.AddUObject(this, &AC2UGameMode::StartClipRender);
#else
	ClipRenderStatus = TEXT("片段导出需要 Windows 开发版查看器及其自动化渲染器。");
#endif
}

void AC2UGameMode::StartClipRender()
{
	FCoreDelegates::OnEndFrame.Remove(ClipFrameHandle);
	ClipFrameHandle.Reset();
	// Never keep the viewer map resident while the automation process loads another copy.
	ReleaseActiveContent();
	UEngine::TrimMemory();
	LogSwitchMemory(TEXT("before clip renderer"));
	ClipProcess = FPlatformProcess::CreateProc(*ClipPowerShell, *ClipArguments, true, true, true, nullptr, 0, nullptr, nullptr);
	if (!ClipProcess.IsValid())
	{
		ClipRenderStatus = TEXT("无法启动片段导出程序。");
		FinishClipRender();
		return;
	}
	ClipRenderStatus = TEXT("正在渲染片段…");
}

void AC2UGameMode::UpdateClipPreview(int32 FramesDone)
{
	const double Now = FPlatformTime::Seconds();
	if (FramesDone <= 0 || FramesDone - 1 == ClipPreviewFrame || Now < NextClipPreview)
	{
		return;
	}
	NextClipPreview = Now + 0.75;
	if (ClipFramesDir.IsEmpty())
	{
		// render-clip.ps1 renders into <clip folder>/capture-<guid>/frames.
		TArray<FString> Stages;
		IFileManager::Get().FindFiles(Stages, *(FPaths::GetPath(ClipOutput) / TEXT("capture-*")), false, true);
		if (Stages.IsEmpty())
		{
			return;
		}
		ClipFramesDir = FPaths::GetPath(ClipOutput) / Stages[0] / TEXT("frames");
	}
	// Frames are published after they are written, so the last counted one is complete.
	const FString Frame = ClipFramesDir / FString::Printf(TEXT("frame-%06d.jpg"), FramesDone - 1);
	if (UTexture2D* Texture = FPaths::FileExists(Frame) ? FImageUtils::ImportFileAsTexture2D(Frame) : nullptr)
	{
		ClipPreview = Texture;
		ClipPreviewFrame = FramesDone - 1;
	}
}

void AC2UGameMode::FinishClipRender()
{
	FCoreDelegates::OnEndFrame.Remove(ClipFrameHandle);
	ClipFrameHandle.Reset();
	FString Error;
	if (OpenReplay(ClipScenePath, ClipMapPath, true, Error, bClipRestoreReducedTextures))
	{
		Replay->PlaybackRate = ClipRestoreRate;
		Replay->SetPlaybackTick(ClipRestoreTick);
		PlaceFreeCamera(ClipRestoreCameraLocation, ClipRestoreCameraRotation);
		if (ClipRestorePlayer != INDEX_NONE)
		{
			Replay->ViewPlayer(ClipRestorePlayer);
		}
		Replay->SetPlaying(bClipRestorePlaying);
	}
	else
	{
		UEngine::TrimMemory();
		ImportStatus = TEXT("导出片段后无法恢复录像：") + Error;
		UE_LOG(LogC2UGame, Warning, TEXT("%s"), *ImportStatus);
	}
	ClipScenePath.Reset();
	ClipMapPath.Reset();
	ClipOutput.Reset();
	ClipArguments.Reset();
	ClipPowerShell.Reset();
}

void AC2UGameMode::ImportDemo(const FString& Path)
{
	if (IsImportBusy())
	{
		return;
	}
	if (Path.Contains(TEXT("\"")) || !FPaths::GetExtension(Path).Equals(TEXT("dem"), ESearchCase::IgnoreCase) || !FPaths::FileExists(Path))
	{
		ImportStatus = TEXT("请选择一个存在的本地 .dem 录像文件。");
		return;
	}

	const FString Saved = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("C2U/Imports"));
	if (!IFileManager::Get().MakeDirectory(*Saved, true))
	{
		ImportStatus = TEXT("无法在 Saved 下创建 C2U 导入目录。");
		return;
	}
	PendingDemo = FPaths::ConvertRelativePathToFull(Path);
	PendingScene = Saved / (FGuid::NewGuid().ToString(EGuidFormats::Digits) + TEXT(".c2u"));
	AssetWarning.Reset();
	StartCli(EImportJob::Convert, TEXT("convert ") + QuoteFile(PendingDemo) + TEXT(" -o ") + QuoteFile(PendingScene), TEXT("正在转换录像…"));
}

void AC2UGameMode::RefreshMaps()
{
	if (!IsImportBusy())
	{
		StartCli(EImportJob::Locate, TEXT("locate"), TEXT("正在查找本机 CS2 的地图…"));
	}
}

void AC2UGameMode::SelectMap(const FString& Name)
{
	if (!IsImportBusy() && AvailableMaps.Contains(Name) && IsMapName(Name))
	{
		if (IsValid(PreviewMap) && ActiveMapName == Name)
		{
			ImportStatus = TEXT("地图已就绪 · ") + ActiveMapName;
			return;
		}
		PendingMap = Name;
		StartCli(EImportJob::Map, TEXT("map ") + PendingMap, TEXT("正在准备所选地图…"));
	}
}

bool AC2UGameMode::StartCli(EImportJob Job, const FString& Arguments, const TCHAR* Status)
{
	const FString Exe = FindCli();
	if (!FPaths::FileExists(Exe))
	{
		FinishImport(TEXT("Local c2u.exe not found. Set -C2UCli=\"<absolute path>\"."));
		return false;
	}
	if (FPlatformProcess::CreatePipe(CliRead, CliWrite) && FPlatformProcess::CreatePipe(CliErrorRead, CliErrorWrite))
	{
		const FString Dir = FPaths::GetPath(Exe);
		CliProcess = FPlatformProcess::CreateProc(*Exe, *Arguments, true, true, true, nullptr, 0, *Dir,
			CliWrite, nullptr, CliErrorWrite);
	}
	if (!CliProcess.IsValid())
	{
		CloseCli();
		FinishImport(TEXT("无法启动本地 C2U 命令行工具。"));
		return false;
	}
	CliOutput.Reset();
	CliErrors.Reset();
	ImportStatus = Status;
	ImportJob = Job;
	return true;
}

void AC2UGameMode::DrainCli()
{
	const auto Read = [](void* Pipe, TArray<uint8>& Buffer, int32 KeepBytes)
	{
		TArray<uint8> Chunk;
		if (FPlatformProcess::ReadPipeToArray(Pipe, Chunk))
		{
			Buffer.Append(Chunk);
			if (Buffer.Num() > KeepBytes)
			{
				Buffer.RemoveAt(0, Buffer.Num() - KeepBytes, EAllowShrinking::No);
			}
		}
	};
	Read(CliRead, CliOutput, 1024 * 1024);
	Read(CliErrorRead, CliErrors, 32 * 1024);
}

void AC2UGameMode::CloseCli()
{
	if (CliProcess.IsValid())
	{
		FPlatformProcess::CloseProc(CliProcess);
		CliProcess.Reset();
	}
	FPlatformProcess::ClosePipe(CliRead, CliWrite);
	FPlatformProcess::ClosePipe(CliErrorRead, CliErrorWrite);
	CliRead = CliWrite = CliErrorRead = CliErrorWrite = nullptr;
}

void AC2UGameMode::CompleteCli(int32 ExitCode)
{
	TArray<FString> Lines;
	FromCliBytes(CliOutput).ParseIntoArrayLines(Lines);
	if (ExitCode != 0)
	{
		const FString Detail = FromCliBytes(CliErrors).TrimStartAndEnd();
		UE_LOG(LogC2UGame, Warning, TEXT("%s c2u exited with %d: %s"), *ImportStatus, ExitCode, *Detail);
		const bool bOptionalAsset = ImportJob == EImportJob::Agents || ImportJob == EImportJob::Weapons || ImportJob == EImportJob::Locomotion;
		if (!bOptionalAsset)
		{
			FinishImport(Detail.IsEmpty() ? TEXT("C2U command failed. See the log.") : TEXT("C2U: ") + Detail.Right(240));
			return;
		}
		AssetWarning = TEXT("（部分原版资源准备失败，详见日志）");
	}

	switch (ImportJob)
	{
	case EImportJob::Locate:
	{
		AvailableMaps.Reset();
		for (const FString& Line : Lines)
		{
			const FString Name = Line.TrimStartAndEnd();
			if (Line.StartsWith(TEXT("  ")) && IsMapName(Name))
			{
				AvailableMaps.AddUnique(Name);
			}
		}
		AvailableMaps.Sort();
		FinishImport(FString::Printf(TEXT("在本机 CS2 中找到 %d 张地图，可在“浏览地图”里选择。"), AvailableMaps.Num()));
		break;
	}
	case EImportJob::Convert:
		StartCli(EImportJob::ReadDemoMap, TEXT("info ") + QuoteFile(PendingDemo), TEXT("正在读取录像所用的地图…"));
		break;
	case EImportJob::ReadDemoMap:
		for (const FString& Line : Lines)
		{
			if (Line.StartsWith(TEXT("map:")))
			{
				PendingMap = Line.Mid(4).TrimStartAndEnd();
				break;
			}
		}
		if (IsMapName(PendingMap))
		{
			StartCli(EImportJob::Map, TEXT("map ") + PendingMap, TEXT("正在准备录像地图…"));
		}
		else
		{
			FinishImport(TEXT("无法从录像中读到受支持的地图名。"));
		}
		break;
	case EImportJob::Map:
		PendingMapPath = Lines.IsEmpty() ? FString() : Lines.Last().TrimStartAndEnd();
		if (!FPaths::FileExists(PendingMapPath))
		{
			FinishImport(TEXT("C2U did not return a usable map export. See the log."));
		}
		else if (PendingScene.IsEmpty())
		{
			QueueContentSwitch();
		}
		else
		{
			StartCli(EImportJob::Agents, TEXT("agents ") + QuoteFile(PendingScene), TEXT("正在准备玩家模型…"));
		}
		break;
	case EImportJob::Agents:
		StartCli(EImportJob::Weapons, TEXT("weapons ") + QuoteFile(PendingScene), TEXT("正在准备武器资源…"));
		break;
	case EImportJob::Weapons:
		StartCli(EImportJob::Locomotion, TEXT("locomotion"), TEXT("正在准备移动动画…"));
		break;
	case EImportJob::Locomotion:
		QueueContentSwitch();
		break;
	default:
		break;
	}
}

void AC2UGameMode::QueueContentSwitch()
{
	// The CLI finishes from an actor tick. Run the synchronous purge outside the world tick.
	ImportStatus = TEXT("正在切换内容…");
	ContentSwitchHandle = FCoreDelegates::OnEndFrame.AddUObject(this, &AC2UGameMode::CompleteContentSwitch);
}

void AC2UGameMode::CompleteContentSwitch()
{
	FCoreDelegates::OnEndFrame.Remove(ContentSwitchHandle);
	ContentSwitchHandle.Reset();
	const bool bOpenReplay = !PendingScene.IsEmpty();
	if (!FPaths::FileExists(PendingMapPath) || (bOpenReplay && !FPaths::FileExists(PendingScene)))
	{
		FinishImport(TEXT("准备好的地图或录像文件不见了。"));
		return;
	}

	// Runtime glTF texture and mesh creation needs extra committed memory even
	// after the previous scene is destroyed. Keep the current view on low headroom.
	constexpr uint64 MinimumSwitchCommit = 4ull * 1024 * 1024 * 1024;
	if (FPlatformMemory::GetStats().AvailableVirtual < MinimumSwitchCommit)
	{
		UEngine::TrimMemory();
	}
	if (FPlatformMemory::GetStats().AvailableVirtual < MinimumSwitchCommit)
	{
		LogSwitchMemory(TEXT("deferred for low commit headroom"));
		FinishImport(TEXT("系统可用内存不足，无法切换地图。请重启查看器或关闭其他程序后再试。"));
		return;
	}

	UE_LOG(LogC2UGame, Log, TEXT("Switching content: %s -> %s"), *ActiveMapName, *PendingMap);
	LogSwitchMemory(TEXT("before release"));
	ReleaseActiveContent();
	// Like engine level travel, purge UObject resources and flush deferred RHI frees before allocating the new map.
	UEngine::TrimMemory();
	LogSwitchMemory(TEXT("after trim"));

	FString Error;
	const bool bOpened = bOpenReplay ? OpenReplay(PendingScene, PendingMapPath, true, Error, true) : OpenSelectedMap(Error);
	if (!bOpened)
	{
		UE_LOG(LogC2UGame, Warning, TEXT("Could not load %s: %s"), *PendingMap, *Error);
		UEngine::TrimMemory();
		FinishImport(Error);
		return;
	}
	LogSwitchMemory(TEXT("after load"));
	FinishImport(bOpenReplay ? TEXT("录像已就绪 · ") + FPaths::GetCleanFilename(PendingDemo) + AssetWarning
		: TEXT("地图已就绪 · ") + ActiveMapName);
}

void AC2UGameMode::ReleaseActiveContent()
{
	for (FConstPlayerControllerIterator It = GetWorld()->GetPlayerControllerIterator(); It; ++It)
	{
		if (APlayerController* PC = It->Get())
		{
			if (APawn* Pawn = PC->GetPawn())
			{
				PC->SetViewTarget(Pawn);
			}
		}
	}
	if (IsValid(Replay))
	{
		if (AC2UMapActor* OldMap = Replay->GetMap(); IsValid(OldMap))
		{
			OldMap->Destroy();
		}
		Replay->Destroy();
	}
	Replay = nullptr;
	if (IsValid(PreviewMap))
	{
		PreviewMap->Destroy();
	}
	PreviewMap = nullptr;
	ActiveScenePath.Reset();
	ActiveMapName.Reset();
	Rounds.Reset();
}

void AC2UGameMode::FinishImport(const FString& Status)
{
	ImportStatus = Status;
	ImportJob = EImportJob::None;
	if (!PendingScene.IsEmpty() && PendingScene != ActiveScenePath)
	{
		IFileManager::Get().Delete(*PendingScene, false, true);
		IFileManager::Get().Delete(*(PendingScene + TEXT(".agents.json")), false, true);
	}
	PendingDemo.Reset();
	PendingScene.Reset();
	PendingMap.Reset();
	PendingMapPath.Reset();
	AssetWarning.Reset();
}

bool AC2UGameMode::OpenReplay(const FString& ScenePath, const FString& MapPath, bool bRequireMap, FString& OutError, bool bUseSwitchMemoryBudget)
{
	AC2UReplayActor* NewReplay = GetWorld()->SpawnActorDeferred<AC2UReplayActor>(AC2UReplayActor::StaticClass(), FTransform::Identity);
	if (!NewReplay)
	{
		OutError = TEXT("无法创建回放对象。");
		return false;
	}
	NewReplay->SceneFile.FilePath = ScenePath;
	NewReplay->MapFile.FilePath = MapPath;
	NewReplay->ViewPlayerIndex = -1;
	NewReplay->bAutoPlay = false;
	NewReplay->bSpawnSky = false;
	NewReplay->FinishSpawning(FTransform::Identity);
	if (!NewReplay->LoadScene(ScenePath, OutError))
	{
		NewReplay->Destroy();
		return false;
	}
	AC2UMapActor* NewMap = NewReplay->LoadMapForScene(true, OutError, bUseSwitchMemoryBudget);
	if (!NewMap && bRequireMap)
	{
		NewReplay->Destroy();
		return false;
	}
	if (bWaxyWetReflectionsEnabled && NewMap)
	{
		NewMap->PrepareWetReflectionMaterials();
	}
	Replay = NewReplay;
	for (AC2UPlayerProxy* Proxy : Replay->GetProxies()) { Proxy->SetReplayXRayEnabled(bReplayXRayEnabled); }
	ActiveScenePath = ScenePath;
	ActiveMapName = C2U::ToFString(Replay->GetScene()->Meta.MapName);
	IndexRounds();
	SetMapLightsEnabled(bMapLightsEnabled);
	Replay->SetPlaying(true);
	StartupError.Reset();
	if (NewMap && Sky)
	{
		Sky->UpdateSky();
	}

	for (AC2UPlayerProxy* Proxy : Replay->GetProxies())
	{
		if (Proxy && !Proxy->IsHidden())
		{
			const FRotator Look(-10.0, Proxy->GetActorRotation().Yaw, 0.0);
			const FVector From = Proxy->PovCamera->GetComponentLocation() - Look.Vector() * 400.0 + FVector(0, 0, 120);
			PlaceFreeCamera(From, Look);
			break;
		}
	}
	return true;
}

bool AC2UGameMode::OpenSelectedMap(FString& OutError)
{
	AC2UMapActor* NewMap = GetWorld()->SpawnActor<AC2UMapActor>();
	if (!NewMap)
	{
		OutError = TEXT("无法创建地图对象。");
		return false;
	}
	NewMap->bBuildCollision = true;
	NewMap->bUseSwitchMemoryBudget = true;
	if (!NewMap->LoadMap(PendingMapPath, OutError))
	{
		NewMap->Destroy();
		return false;
	}
	if (bWaxyWetReflectionsEnabled)
	{
		NewMap->PrepareWetReflectionMaterials();
	}
	PreviewMap = NewMap;
	ActiveMapName = PendingMap;
	SetMapLightsEnabled(bMapLightsEnabled);
	StartupError.Reset();
	if (Sky)
	{
		Sky->UpdateSky();
	}
	const FBox Bounds = PreviewMap->GetMapBounds();
	if (Bounds.IsValid)
	{
		const FVector Center = Bounds.GetCenter();
		const FVector From(Center.X, Center.Y - Bounds.GetExtent().Y * 0.45, Bounds.Max.Z + 350.0);
		PlaceFreeCamera(From, (Center - From).Rotation());
	}
	return true;
}

void AC2UGameMode::PlaceFreeCamera(const FVector& From, const FRotator& Look) const
{
	for (FConstPlayerControllerIterator It = GetWorld()->GetPlayerControllerIterator(); It; ++It)
	{
		if (APlayerController* PC = It->Get())
		{
			if (APawn* Pawn = PC->GetPawn())
			{
				Pawn->SetActorLocation(From);
				if (UFloatingPawnMovement* Move = Pawn->FindComponentByClass<UFloatingPawnMovement>())
				{
					Move->MaxSpeed = 1500.f;
				}
				PC->SetViewTarget(Pawn);
			}
			PC->SetControlRotation(Look);
		}
	}
}

void AC2UGameMode::IndexRounds()
{
	Rounds.Reset();
	const C2U::FScene& Scene = *Replay->GetScene();
	for (const C2U::FEvent& Event : Scene.Events)
	{
		if (Event.Tick > Scene.Meta.LastTick)
		{
			break;
		}
		if (Event.Name == "round_start" && (Rounds.IsEmpty() || Rounds.Last().Start < Event.Tick))
		{
			Rounds.AddDefaulted_GetRef().Start = Event.Tick;
		}
		if (!Rounds.IsEmpty())
		{
			FRound& Round = Rounds.Last();
			if (Event.Name == "round_freeze_end" && !Round.Live.IsSet() && !Round.End.IsSet())
			{
				Round.Live = Event.Tick;
			}
			if (Event.Name == "round_end" && !Round.End.IsSet())
			{
				Round.End = Event.Tick;
			}
		}
	}
}

int32 AC2UGameMode::FindCurrentRound() const
{
	return Replay ? Algo::UpperBoundBy(Rounds, Replay->GetPlaybackTick(), &FRound::Start) - 1 : INDEX_NONE;
}

void AC2UGameMode::GetRoundTime(int32& OutNumber, double& OutSeconds) const
{
	const int32 Index = FindCurrentRound();
	OutNumber = Index + 1;
	OutSeconds = 0.0;
	if (Index != INDEX_NONE)
	{
		const FRound& Round = Rounds[Index];
		const double LastTick = Round.End.IsSet() ? FMath::Min(Replay->GetPlaybackTick(), static_cast<double>(Round.End.GetValue())) : Replay->GetPlaybackTick();
		OutSeconds = FMath::Max(0.0, LastTick - Round.Live.Get(Round.Start)) / FMath::Max(1.f, Replay->GetScene()->Meta.TickRate);
	}
}

void AC2UGameMode::SeekRound(int32 Direction)
{
	if (Replay && !Rounds.IsEmpty())
	{
		const int32 Index = FMath::Clamp(FindCurrentRound() + Direction, 0, Rounds.Num() - 1);
		Replay->SetPlaybackTick(FMath::Max(Rounds[Index].Start, Replay->GetScene()->Meta.FirstTick));
	}
}

bool AC2UGameMode::IsLumenEnabled() const
{
	return GetRenderSetting(LumenGI) != 0 && GetRenderSetting(LumenReflections) != 0;
}

void AC2UGameMode::SetLumenEnabled(bool bEnabled)
{
	SetRenderSetting(LumenGI, bEnabled ? 1 : 0);
	SetRenderSetting(LumenReflections, bEnabled || bWaxyWetReflectionsEnabled ? 1 : 0);
}

bool AC2UGameMode::SupportsLiveHWRT() const
{
	return IsRayTracingEnabled();
}

bool AC2UGameMode::IsHWRTRequested() const
{
	return bHWRTRequested;
}

bool AC2UGameMode::IsHWRTActive() const
{
	return IsLumenEnabled() && SupportsLiveHWRT() && GetRenderSetting(LumenHWRT) != 0;
}

void AC2UGameMode::SetHWRTRequested(bool bEnabled)
{
	bHWRTRequested = bEnabled;
	if (SupportsLiveHWRT())
	{
		SetRenderSetting(LumenHWRT, bEnabled || bWaxyWetReflectionsEnabled ? 1 : 0);
	}
	if (GConfig)
	{
		GConfig->SetBool(ViewerSettings, TEXT("LumenHWRT"), bEnabled, GGameUserSettingsIni);
		GConfig->Flush(false, GGameUserSettingsIni);
	}
}

FText AC2UGameMode::GetHWRTStatus() const
{
	if (!SupportsLiveHWRT())
	{
		if (FParse::Param(FCommandLine::Get(), TEXT("noraytracing")))
		{
			return FText::FromString(bHWRTRequested ? TEXT("待生效 · 用光追模式重新启动后开启") : TEXT("仅软件光追 · 当前以无光追模式启动"));
		}
		return FText::FromString(TEXT("不可用 · 需要支持光追的显卡和 DX12"));
	}
	return FText::FromString(!IsLumenEnabled() ? TEXT("未启用 · Lumen 已关闭") :
		(IsHWRTActive() ? TEXT("当前 · 硬件光追 Lumen") : TEXT("当前 · 软件 Lumen")));
}

bool AC2UGameMode::IsHitLightingEnabled() const
{
	return GetRenderSetting(HitLighting) != 0;
}

void AC2UGameMode::SetHitLightingEnabled(bool bEnabled)
{
	SetRenderSetting(HitLighting, bEnabled ? 1 : 0);
}

void AC2UGameMode::SetMapLightsEnabled(bool bEnabled)
{
	bMapLightsEnabled = bEnabled;
	if (AC2UMapActor* Map = GetMap())
	{
		Map->SetLightIntensityScale(bEnabled ? MapLightScale : 0.f);
	}
}

void AC2UGameMode::SetMapLightScale(float Scale)
{
	MapLightScale = FMath::Clamp(Scale, 0.f, 4.f);
	SetMapLightsEnabled(bMapLightsEnabled);
}

bool AC2UGameMode::IsRecordingProcess()
{
	static const bool bRecording = [] { FString Dir; return FParse::Value(FCommandLine::Get(), TEXT("C2URecord="), Dir) && !Dir.IsEmpty(); }();
	return bRecording;
}

void AC2UGameMode::PublishRecordProgress(int32 FramesDone) const
{
	if (RecordProgressPath.IsEmpty())
	{
		return;
	}
	// Same snapshot format as the clip script: v1 <phase> <done> <total>, replaced atomically.
	const FString Temp = RecordProgressPath + TEXT(".ue.tmp");
	const FString Line = FString::Printf(TEXT("v1 %s %d %d\n"), RecordState == ERecordState::Record || RecordState == ERecordState::Finish
		? TEXT("rendering") : TEXT("loading"), FramesDone, RecordFrameCount);
	if (FFileHelper::SaveStringToFile(Line, *Temp, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
	{
		IFileManager::Get().Move(*RecordProgressPath, *Temp, /*Replace=*/true, /*EvenIfReadOnly=*/true);
	}
}

float AC2UGameMode::GetRecordedMotionBlurScale() const
{
	return IsRecordingProcess() ? 1.f + 2.f * (RecordFps - 30) / 90.f : 1.f;
}

void AC2UGameMode::TickRecording()
{
	if (RecordState == ERecordState::Off)
	{
		return;
	}
	const C2U::FScene* Scene = Replay ? Replay->GetScene() : nullptr;
	switch (RecordState)
	{
	case ERecordState::WaitReplay:
		if (Scene && !Replay->GetProxies().IsEmpty())
		{
			const double TickRate = Scene->Meta.TickRate;
			const double Remaining = (double(Scene->Meta.LastTick) - Scene->Meta.FirstTick) / TickRate - RecordStart;
			const double Seconds = RecordSeconds > 0.0 ? FMath::Min(RecordSeconds, Remaining) : Remaining;
			if (Seconds > 0.0 && bRecordStylized) { RecordSpeedRamp = FC2UClipSpeedRamp::Make(Seconds); }
			const double Frames = (bRecordStylized && Seconds > 0.0 ? RecordSpeedRamp.OutputDuration() : Seconds) * RecordFps;
			const double NearestFrame = FMath::RoundToDouble(Frames);
			// Ignore roundoff at an integral frame boundary while keeping any positive subframe clip.
			const double FrameCount = NearestFrame >= 1.0 && FMath::IsNearlyEqual(Frames, NearestFrame, 1.e-7)
				? NearestFrame : FMath::CeilToDouble(Frames);
			if (!FMath::IsFinite(TickRate) || TickRate <= 0.0 || !FMath::IsFinite(RecordStart) || RecordStart < 0.0
				|| !FMath::IsFinite(RecordSeconds) || !FMath::IsFinite(FrameCount) || FrameCount < 1.0 || FrameCount > MAX_int32)
			{
				UE_LOG(LogTemp, Error, TEXT("C2U movie: the clip range is empty"));
				FPlatformMisc::RequestExitWithStatus(false, 2);
				RecordState = ERecordState::Off;
				return;
			}
			RecordFrameCount = static_cast<int32>(FrameCount);
			RecordStartTick = Scene->Meta.FirstTick + RecordStart * TickRate;
			RecordSourceDuration = Seconds;
			if (bRecordStylized)
			{
				const auto Players = Replay->GetProxies();
				const int32 Slot = RecordPov - 1;
				const uint64 SteamId = Players.IsValidIndex(Slot) ? uint64(Players[Slot]->SteamId) : 0;
				for (const C2U::FEvent& Event : Scene->Events)
				{
					if (Event.Name != "player_death") { continue; }
					const auto* Attacker = Event.Find("attacker_steamid");
					const auto* Victim = Event.Find("user_steamid");
					const auto ReadId = [](const C2U::FValue* Id) -> uint64
					{
						return !Id ? 0 : Id->Kind == C2U::FValue::EKind::Str ? FCStringAnsi::Strtoui64(Id->Str.c_str(), nullptr, 10)
							: Id->Kind == C2U::FValue::EKind::Int ? uint64(Id->Int) : 0;
					};
					const double Offset = (Event.Tick - RecordStartTick) / TickRate;
					if (SteamId && ReadId(Attacker) == SteamId && ReadId(Victim) != SteamId && Offset >= 0.0 && Offset < Seconds)
					{
						RecordKillFlashes.Add(RecordSpeedRamp.ToOutput(Offset));
					}
				}
			}
			Replay->SetPlaying(false);
			Replay->SetPlaybackTick(RecordStartTick);
			RecordWarmupFrames = 0;
			RecordState = ERecordState::Warmup;
			const TArray<AC2UPlayerProxy*> Proxies = Replay->GetProxies();
			const FString Name = Proxies.IsValidIndex(RecordPov - 1) && Proxies[RecordPov - 1] ? Proxies[RecordPov - 1]->PlayerName : FString(TEXT("free camera"));
			// render-clip.ps1 reads the frame count from this line.
			UE_LOG(LogTemp, Display, TEXT("C2U movie: player %d %s, %d frames at %d fps"), RecordPov, *Name, RecordFrameCount, RecordFps);
			PublishRecordProgress(0);
		}
		break;
	case ERecordState::Warmup:
	{
		// The first-person view needs the player alive at the start; retry while settling.
		if (RecordPov > 0)
		{
			AActor* Target = GetWorld()->GetFirstPlayerController() ? GetWorld()->GetFirstPlayerController()->GetViewTarget() : nullptr;
			const TArray<AC2UPlayerProxy*> Proxies = Replay->GetProxies();
			if (Proxies.IsValidIndex(RecordPov - 1) && Target != Proxies[RecordPov - 1])
			{
				Replay->ViewPlayer(RecordPov - 1);
			}
		}
		bool bCompiling = false;
#if WITH_EDITOR
		bCompiling = (GShaderCompilingManager && GShaderCompilingManager->IsCompiling())
			|| FAssetCompilingManager::Get().GetNumRemainingAssets() > 0;
#endif
		// Two seconds of held frames: auto exposure adapts and the rain and ripples fill in.
		if (++RecordWarmupFrames >= 2 * RecordFps && !bCompiling)
		{
			FString AudioError;
			const double OutputDuration = double(RecordFrameCount) / RecordFps;
			const TOptional<FC2UClipSpeedRamp> AudioRamp = bRecordStylized ? TOptional<FC2UClipSpeedRamp>(RecordSpeedRamp) : TOptional<FC2UClipSpeedRamp>();
			if (!Replay->BeginCaptureAudio(FPaths::GetPath(RecordDir) / TEXT("audio.wav"),
				bRecordStylized ? RecordSourceDuration : OutputDuration, AudioError, AudioRamp, OutputDuration))
			{
				UE_LOG(LogC2UGame, Error, TEXT("Could not start clip audio: %s"), *AudioError);
				RecordState = ERecordState::Off;
				FPlatformMisc::RequestExitWithStatus(false, 3);
				break;
			}
			Replay->SetPlaying(true);
			RecordState = ERecordState::Record;
		}
		else
		{
			break;
		}
	}
	[[fallthrough]];
	case ERecordState::Record:
		if (RecordRequested != RecordCaptured)
		{
			UE_LOG(LogTemp, Error, TEXT("C2U movie: no viewport screenshot received for frame %d"), RecordCaptured);
			RecordWriteFailed->Store(true);
			Replay->SetPlaying(false);
			RecordState = ERecordState::Finish;
			break;
		}
		// Anchor each frame to the clip start so the first frame is exact and rounding does not accumulate.
		{
			const double OutputTime = double(RecordRequested) / RecordFps;
			const double SourceTime = bRecordStylized ? RecordSpeedRamp.ToSource(OutputTime) : OutputTime;
			Replay->AdvanceCaptureTick(RecordStartTick + SourceTime * Scene->Meta.TickRate);
			if (bRecordStylized)
			{
				double Flash = 0.0;
				for (double Peak : RecordKillFlashes)
				{
					const double Delta = OutputTime - Peak;
					if (Delta > -0.12 && Delta < 0.35)
					{
						Flash = FMath::Max(Flash, Delta < 0.0 ? FMath::SmoothStep(-0.12, 0.0, Delta)
							: 1.0 - FMath::SmoothStep(0.0, 0.35, Delta));
					}
				}

				if (Sky) { Sky->SetClipExposureFilter(float(0.9 * Flash)); }
				if (APlayerController* PC = GetWorld()->GetFirstPlayerController(); PC && PC->PlayerCameraManager)
				{
					const float Reveal = float(FMath::SmoothStep(0.0, 0.6, OutputTime));
					PC->PlayerCameraManager->SetManualCameraFade(1.f - Reveal, FLinearColor::Black, false);
				}
			}
		}
		// Capture the game viewport at the end of its draw, including the HUD.
		FScreenshotRequest::RequestScreenshot(RecordDir / TEXT("unused.png"), /*bShowUI=*/true,
			/*bAddFilenameSuffix=*/false, /*bHdrScreenshot=*/false, FIntRect(), /*bInRestrictToGameViewport=*/true);
		++RecordRequested;
		break;
	case ERecordState::Finish:
		if (RecordWrites->Load() == 0)
		{
			PublishRecordProgress(RecordCaptured);
			bool bFailed = RecordWriteFailed->Load();
			if (!bFailed)
			{
				// Capture audio events in the final frame interval, after all video frames have been drawn.
				Replay->SetPlaying(true);
				Replay->AdvanceCaptureTick(RecordStartTick + (bRecordStylized ? RecordSourceDuration : double(RecordFrameCount) / RecordFps) * Scene->Meta.TickRate);
				Replay->SetPlaying(false);
				FString AudioError;
				bFailed = !Replay->FinishCaptureAudio(AudioError);
				if (bFailed) { UE_LOG(LogC2UGame, Error, TEXT("Could not finish clip audio: %s"), *AudioError); }
			}
			UE_LOG(LogTemp, Display, TEXT("C2U movie: %d frames written%s"), RecordCaptured, bFailed ? TEXT(" with errors") : TEXT(""));
			RecordState = ERecordState::Off;
			FPlatformMisc::RequestExitWithStatus(false, bFailed ? 3 : 0);
		}
		break;
	default:
		break;
	}
}

void AC2UGameMode::OnRecordShot(int32 Width, int32 Height, const TArray<FColor>& Pixels)
{
	if (RecordState != ERecordState::Record || RecordCaptured >= RecordRequested)
	{
		return;
	}
	if (Pixels.Num() != int64(Width) * Height
		|| (RecordResolution != FIntPoint::ZeroValue && RecordResolution != FIntPoint(Width, Height)))
	{
		UE_LOG(LogTemp, Error, TEXT("C2U movie: viewport captured %dx%d (%d pixels), expected %dx%d"),
			Width, Height, Pixels.Num(), RecordResolution.X, RecordResolution.Y);
		RecordWriteFailed->Store(true);
		Replay->SetPlaying(false);
		RecordState = ERecordState::Finish;
		return;
	}
	const FString File = RecordDir / FString::Printf(TEXT("frame-%06d.jpg"), RecordCaptured);
	++RecordCaptured;
	RecordWrites->IncrementExchange();
	auto WriteFrame = [Frame = TArray<FColor>(Pixels), Width, Height, File, Writes = RecordWrites, Failed = RecordWriteFailed]() mutable
	{
		for (FColor& Pixel : Frame)
		{
			Pixel.A = 255;
		}
		TArray64<uint8> Jpeg;
		if (!FImageUtils::CompressImage(Jpeg, TEXT("jpg"), FImageView(Frame.GetData(), Width, Height), 92)
			|| !FFileHelper::SaveArrayToFile(Jpeg, *File))
		{
			Failed->Store(true);
		}
		Writes->DecrementExchange();
	};
	// Bound the number of full-resolution pixel buffers if JPEG encoding or storage gets behind.
	if (RecordWrites->Load() > 3)
	{
		WriteFrame();
	}
	else
	{
		Async(EAsyncExecution::ThreadPool, MoveTemp(WriteFrame));
	}
	if (RecordCaptured == 1 || RecordCaptured % 120 == 0 || RecordCaptured == RecordFrameCount)
	{
		const auto Memory = FPlatformMemory::GetStats();
		UE_LOG(LogTemp, Display, TEXT("C2U recording memory at frame %d: process commit %llu MiB, system commit remaining %llu MiB"),
			RecordCaptured, static_cast<unsigned long long>(Memory.UsedVirtual / (1024 * 1024)),
			static_cast<unsigned long long>(Memory.AvailableVirtual / (1024 * 1024)));
	}
	if (RecordCaptured == 1 || RecordCaptured % 10 == 0 || RecordCaptured == RecordFrameCount)
	{
		PublishRecordProgress(RecordCaptured);
	}
	if (RecordCaptured >= RecordFrameCount)
	{
		Replay->SetPlaying(false);
		RecordState = ERecordState::Finish;
	}
}

float AC2UGameMode::GetNightLift() const
{
	return Sky ? Sky->NightLift : 0.5f;
}

void AC2UGameMode::SetNightLift(float Lift)
{
	if (!Sky)
	{
		return;
	}
	Sky->SetNightLift(Lift);
	if (GConfig)
	{
		GConfig->SetFloat(ViewerSettings, TEXT("NightLift"), Sky->NightLift, GGameUserSettingsIni);
		GConfig->Flush(false, GGameUserSettingsIni);
	}
}

void AC2UGameMode::SetReplayXRayEnabled(bool bEnabled)
{
	if (IsRecordingProcess()) { return; }
	if (bEnabled && !ReplayXRayPostProcess)
	{
		UMaterialInterface* Outline = LoadObject<UMaterialInterface>(nullptr,
			TEXT("/Game/C2U/Materials/M_C2U_ReplayXRay.M_C2U_ReplayXRay"));
		if (!Outline) { return; }
		ReplayXRayPostProcess = NewObject<UPostProcessComponent>(this);
		ReplayXRayPostProcess->bUnbound = true;
		ReplayXRayPostProcess->AddOrUpdateBlendable(Outline, 1.0f);
		ReplayXRayPostProcess->RegisterComponent();
	}
	bReplayXRayEnabled = bEnabled;
	if (ReplayXRayPostProcess) { ReplayXRayPostProcess->bEnabled = bEnabled; }
	if (Replay)
	{
		for (AC2UPlayerProxy* Proxy : Replay->GetProxies()) { Proxy->SetReplayXRayEnabled(bEnabled); }
	}
}

void AC2UGameMode::SetWaxyWetReflectionsEnabled(bool bEnabled)
{
	bWaxyWetReflectionsEnabled = bEnabled;
	if (Sky) { Sky->SetWetReflectionQuality(bEnabled); }
	SetRenderSetting(LumenReflections, bEnabled || GetRenderSetting(LumenGI) != 0 ? 1 : 0);
	if (SupportsLiveHWRT()) { SetRenderSetting(LumenHWRT, bEnabled || bHWRTRequested ? 1 : 0); }
	if (AC2UMapActor* Map = GetMap(); bEnabled && Map)
	{
		Map->PrepareWetReflectionMaterials();
	}
	if (UC2UWetnessSubsystem* Wetness = GetWorld()->GetSubsystem<UC2UWetnessSubsystem>())
	{
		Wetness->SetWaxyWetReflectionsEnabled(bEnabled);
	}
	if (GConfig)
	{
		GConfig->SetBool(ViewerSettings, WaxyWetReflectionsSetting, bEnabled, GGameUserSettingsIni);
		GConfig->Flush(false, GGameUserSettingsIni);
	}
}
