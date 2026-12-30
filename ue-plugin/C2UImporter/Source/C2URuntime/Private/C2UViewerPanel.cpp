#include "C2UViewerPanel.h"

#include "C2UGameMode.h"
#include "C2UImGuiSurface.h"
#include "C2UPlayerController.h"
#include "C2UReplayActor.h"
#include "C2USkyActor.h"
#include "Engine/World.h"
#include "Framework/Application/SlateApplication.h"
#include "imgui.h"

#if PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
#include <commdlg.h>
#include "Windows/HideWindowsPlatformTypes.h"
#endif

namespace
{
constexpr ImGuiWindowFlags FixedPanel = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings;

void Text(const FString& Value)
{
	ImGui::TextWrapped("%s", TCHAR_TO_UTF8(*Value));
}
}

void SC2UViewerPanel::Construct(const FArguments& Args)
{
	Controller = Args._Controller;
	ChildSlot
	[
		SNew(SC2UImGuiSurface)
		.OnDraw(TFunction<void()>([this] { Draw(); }))
		.Interactive(TAttribute<bool>::CreateLambda([this] { return Controller.IsValid() && Controller->IsPanelOpen(); }))
	];
}

void SC2UViewerPanel::Tick(const FGeometry& Geometry, double Now, float Delta)
{
	SCompoundWidget::Tick(Geometry, Now, Delta);
	if (AC2UGameMode* Mode = GameMode(); Mode && !bRequestedMaps && !Mode->IsImportBusy())
	{
		bRequestedMaps = true;
		if (Mode->GetAvailableMaps().IsEmpty()) { Mode->RefreshMaps(); }
	}
	if (bBrowseRequested)
	{
		bBrowseRequested = false;
		BrowseDemo();
	}
}

void SC2UViewerPanel::Draw()
{
	AC2UPlayerController* PC = Controller.Get();
	if (!PC) { return; }

	AC2UGameMode* Mode = GameMode();
	AC2USkyActor* Sky = PC->Sky();
	const bool bOpen = PC->IsPanelOpen();
	const ImVec2 View = ImGui::GetIO().DisplaySize;
	if (View.x < 80.f || View.y < 80.f) { return; }
	const float Margin = 18.f;
	const float BarHeight = FMath::Min(bOpen ? 152.f : 100.f, View.y * 0.42f);
	const ImGuiWindowFlags InputFlags = bOpen ? ImGuiWindowFlags_None : ImGuiWindowFlags_NoInputs;
	const ImGuiWindowFlags Passive = FixedPanel | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_AlwaysAutoResize;

	if (bOpen)
	{
		ImGui::SetNextWindowPos(ImVec2(Margin, Margin));
		ImGui::SetNextWindowSize(ImVec2(FMath::Min(344.f, View.x - Margin * 2), FMath::Max(80.f, View.y - BarHeight - Margin * 3)));
		if (ImGui::Begin("C2U##Settings", nullptr, FixedPanel))
		{
			ImGui::TextUnformatted( TCHAR_TO_UTF8(TEXT("回放控制")));
			ImGui::SameLine(); ImGui::TextDisabled("Tab / M");
			if (Mode)
			{
				ImGui::BeginDisabled(Mode->IsImportBusy());
				if (ImGui::Button(TCHAR_TO_UTF8(TEXT("打开录像")), ImVec2(-FLT_MIN, 0))) { bBrowseRequested = true; }
				const FString Map = Mode->GetActiveMapName();
				ImGui::SetNextItemWidth(-FLT_MIN);
				if (ImGui::BeginCombo("##Map", Map.IsEmpty() ? TCHAR_TO_UTF8(TEXT("浏览地图")) : TCHAR_TO_UTF8(*Map)))
				{
					for (const FString& Option : Mode->GetAvailableMaps())
					{
						if (ImGui::Selectable(TCHAR_TO_UTF8(*Option), Option == Map)) { Mode->SelectMap(Option); }
					}
					ImGui::EndCombo();
				}
				ImGui::EndDisabled();
				if (!Mode->GetImportStatus().IsEmpty()) { Text(Mode->GetImportStatus()); }

				const AC2UReplayActor* Replay = Mode->GetReplay();
				ImGui::BeginDisabled(Mode->IsImportBusy() || !Replay || !Replay->GetScene());
				bool bXRay = Mode->IsReplayXRayEnabled();
				if (ImGui::Checkbox(TCHAR_TO_UTF8(TEXT("观战透视")), &bXRay)) { Mode->SetReplayXRayEnabled(bXRay); }
				ImGui::EndDisabled();
			}

			ImGui::SeparatorText(TCHAR_TO_UTF8(TEXT("天气与时间")));
			if (Sky)
			{
				float Hours = Sky->TimeOfDay;
				const FString Clock = FString::Printf(TEXT("%02d:%02d"), int32(Hours), FMath::FloorToInt((Hours - int32(Hours)) * 60.f));
				ImGui::SetNextItemWidth(-FLT_MIN);
				if (ImGui::SliderFloat("##Time", &Hours, 0.f, 23.999f, "", ImGuiSliderFlags_NoInput)) { Sky->SetTimeOfDay(Hours); }
				ImGui::TextUnformatted(TCHAR_TO_UTF8(*Clock));
				constexpr float Times[] = {6.f, 12.f, 18.f, 22.f};
				for (int32 I = 0; I < UE_ARRAY_COUNT(Times); ++I)
				{
					if (I) { ImGui::SameLine(); }
					const FString Label = FString::Printf(TEXT("%02d:00"), int32(Times[I]));
					if (ImGui::SmallButton(TCHAR_TO_UTF8(*Label))) { Sky->SetTimeOfDay(Times[I]); }
				}
				bool Clouds = Sky->bClouds;
				if (ImGui::Checkbox(TCHAR_TO_UTF8(TEXT("云层")), &Clouds)) { Sky->bClouds = Clouds; Sky->UpdateSky(); }
				ImGui::SameLine();
				bool Storm = Sky->IsStormEnabled();
				if (ImGui::Checkbox(TCHAR_TO_UTF8(TEXT("暴雨")), &Storm)) { Sky->SetStormEnabled(Storm); }
				if (Mode)
				{
					float Lift = Mode->GetNightLift() * 100.f;
					if (ImGui::SliderFloat(TCHAR_TO_UTF8(TEXT("夜间补光")), &Lift, 0.f, 100.f, "%.0f%%", ImGuiSliderFlags_NoInput)) { Mode->SetNightLift(Lift * .01f); }
				}
			}
			if (Mode)
			{
				bool WaxyWetReflections = Mode->AreWaxyWetReflectionsEnabled();
				if (ImGui::Checkbox(TCHAR_TO_UTF8(TEXT("地面与墙面湿亮反射")), &WaxyWetReflections))
				{
					Mode->SetWaxyWetReflectionsEnabled(WaxyWetReflections);
				}

				ImGui::SeparatorText(TCHAR_TO_UTF8(TEXT("光照")));
				ImGui::BeginDisabled(!Mode->GetMap());
				bool Lights = Mode->AreMapLightsEnabled();
				if (ImGui::Checkbox(TCHAR_TO_UTF8(TEXT("地图灯具")), &Lights)) { Mode->SetMapLightsEnabled(Lights); }
				ImGui::BeginDisabled(!Lights);
				float Scale = Mode->GetMapLightScale();
				if (ImGui::SliderFloat(TCHAR_TO_UTF8(TEXT("灯光强度")), &Scale, 0.f, 4.f, "%.2fx", ImGuiSliderFlags_NoInput)) { Mode->SetMapLightScale(Scale); }
				ImGui::EndDisabled();
				ImGui::EndDisabled();
				bool Lumen = Mode->IsLumenEnabled();
				if (ImGui::Checkbox("Lumen", &Lumen)) { Mode->SetLumenEnabled(Lumen); }
				bool RayTracing = Mode->IsHWRTRequested();
				if (ImGui::Checkbox(TCHAR_TO_UTF8(TEXT("硬件光追")), &RayTracing)) { Mode->SetHWRTRequested(RayTracing); }
				ImGui::BeginDisabled(!Mode->IsHWRTActive());
				bool Hit = Mode->IsHWRTActive() && Mode->IsHitLightingEnabled();
				if (ImGui::Checkbox("Hit Lighting", &Hit)) { Mode->SetHitLightingEnabled(Hit); }
				ImGui::EndDisabled();
				Text(Mode->GetHWRTStatus().ToString());
			}
		}
		ImGui::End();
	}

	if (Mode && !Mode->StartupError.IsEmpty())
	{
		ImGui::SetNextWindowPos(ImVec2(View.x * .5f, Margin), ImGuiCond_Always, ImVec2(.5f, 0));
		ImGui::SetNextWindowSize(ImVec2(FMath::Min(480.f, View.x - Margin * 2), 0.f));
		if (ImGui::Begin("##StartupError", nullptr, Passive)) { Text(Mode->StartupError); }
		ImGui::End();
	}
	if (PC->IsHelpVisible())
	{
		ImGui::SetNextWindowPos(ImVec2(View.x - Margin, View.y * .48f), ImGuiCond_Always, ImVec2(1, .5f));
		if (ImGui::Begin("##Shortcuts", nullptr, Passive))
		{
			ImGui::TextUnformatted( TCHAR_TO_UTF8(TEXT("快捷键")));
			Text(TEXT("Tab / M    控制面板\nK / P    播放 / 暂停\nJ / L    后退 / 前进 5 秒\n方向键    切换玩家 / 跳过阵亡镜头\n1–0    选择玩家\nF    自由镜头\nI    检视武器\nT / G    调整时间\nV / U    云层 / 暴雨\nH    收起快捷键"));
		}
		ImGui::End();
	}

	ImGui::SetNextWindowPos(ImVec2(Margin, View.y - BarHeight - Margin));
	ImGui::SetNextWindowSize(ImVec2(View.x - Margin * 2, BarHeight));
	if (ImGui::Begin("##Playback", nullptr, FixedPanel | InputFlags | ImGuiWindowFlags_NoScrollbar))
	{
		Timeline.Draw(*PC);
	}
	ImGui::End();
}

AC2UGameMode* SC2UViewerPanel::GameMode() const
{
	UWorld* World = Controller.IsValid() ? Controller->GetWorld() : nullptr;
	return World ? World->GetAuthGameMode<AC2UGameMode>() : nullptr;
}

void SC2UViewerPanel::BrowseDemo()
{
#if PLATFORM_WINDOWS
	if (AC2UGameMode* Mode = GameMode(); Mode && !Mode->IsImportBusy())
	{
		TArray<WCHAR> Path;
		Path.SetNumZeroed(32768);
		OPENFILENAMEW Dialog{};
		Dialog.lStructSize = sizeof(Dialog);
		Dialog.hwndOwner = static_cast<HWND>(const_cast<void*>(FSlateApplication::Get().FindBestParentWindowHandleForDialogs(SharedThis(this))));
		Dialog.lpstrFilter = L"CS2 录像 (*.dem)\0*.dem\0\0";
		Dialog.lpstrFile = Path.GetData();
		Dialog.nMaxFile = Path.Num();
		Dialog.lpstrTitle = L"打开本地 CS2 录像";
		Dialog.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_DONTADDTORECENT;
		if (::GetOpenFileNameW(&Dialog)) { Mode->ImportDemo(FString(Path.GetData())); }
	}
#endif
}
