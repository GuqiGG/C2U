#include "C2UReplayTimeline.h"

#include "C2UGameMode.h"
#include "C2UPlayerController.h"
#include "C2UReplayActor.h"
#include "Containers/StringConv.h"
#include "Engine/World.h"
#include "imgui.h"

#include <cstdio>

namespace
{
FString FormatDuration(double Seconds)
{
	const int32 Whole = FMath::FloorToInt32(FMath::Max(0.0, Seconds));
	return FString::Printf(TEXT("%02d:%02d"), Whole / 60, Whole % 60);
}

FString Timecode(double Tick, const C2U::FScene& Scene)
{
	return FormatDuration((Tick - Scene.Meta.FirstTick) / FMath::Max(1.f, Scene.Meta.TickRate));
}
}

FC2UReplayTimeline::~FC2UReplayTimeline()
{
	FinishScrubbing();
}

void FC2UReplayTimeline::FinishScrubbing()
{
	AC2UReplayActor* Replay = ScrubReplay.Get();
	ScrubReplay.Reset();
	if (Replay)
	{
		Replay->SetScrubbing(false);
	}
}

void FC2UReplayTimeline::DrawTrack(AC2UReplayActor& Replay, const C2U::FScene& Scene, bool bInteractive)
{
	const float LabelHeight = ImGui::GetTextLineHeight();
	const float Height = LabelHeight * 2.f;
	const float Width = FMath::Max(1.f, ImGui::GetContentRegionAvail().x);
	const float Inset = FMath::Min(4.f, Width * 0.25f);
	const ImVec2 Origin = ImGui::GetCursorScreenPos();
	const float TrackWidth = Width - 2.f * Inset;
	const double FirstTick = Scene.Meta.FirstTick;
	const double LastTick = Scene.Meta.LastTick;
	const double Duration = FMath::Max(1., LastTick - FirstTick);
	const auto TickToX = [&](double Tick)
	{
		return Origin.x + Inset + TrackWidth * float(FMath::Clamp((Tick - FirstTick) / Duration, 0., 1.));
	};

	if (bInteractive)
	{
		ImGui::InvisibleButton("##RoundTrack", ImVec2(Width, Height));
		if (ImGui::IsItemActivated() && ImGui::IsMouseDown(ImGuiMouseButton_Left))
		{
			Replay.SetPlaying(false);
			Replay.SetScrubbing(true);
			ScrubReplay = &Replay;
		}

		const bool bDragging = ImGui::IsItemActive() && ImGui::IsMouseDown(ImGuiMouseButton_Left);
		const ImVec2 Mouse = ImGui::GetMousePos();
		if (ScrubReplay.Get() == &Replay)
		{
			if ((bDragging || ImGui::IsMouseReleased(ImGuiMouseButton_Left)) && ImGui::IsMousePosValid(&Mouse))
			{
				const double Fraction = FMath::Clamp((double(Mouse.x) - TickToX(FirstTick)) / TrackWidth, 0., 1.);
				const double Tick = FMath::RoundToDouble(FMath::Lerp(FirstTick, LastTick, Fraction));
				if (Tick != Replay.GetPlaybackTick())
				{
					Replay.SetPlaybackTick(Tick);
				}
			}
			if (!bDragging)
			{
				FinishScrubbing();
			}
		}
	}
	else
	{
		ImGui::Dummy(ImVec2(Width, Height));
	}

	ImDrawList* Draw = ImGui::GetWindowDrawList();
	const float TrackCenter = Origin.y + LabelHeight * 1.5f;
	const float TrackHalfHeight = LabelHeight * 0.19f;
	const ImU32 Accent = ImGui::GetColorU32(ImGuiCol_SliderGrabActive);
	const ImU32 Warm = IM_COL32(245, 194, 107, 255);
	const double Now = Replay.GetPlaybackTick();
	Draw->AddRectFilled(ImVec2(TickToX(FirstTick), TrackCenter - TrackHalfHeight),
		ImVec2(Origin.x + Width - Inset, TrackCenter + TrackHalfHeight), ImGui::GetColorU32(ImGuiCol_FrameBg));

	for (int32 Index = 0; Index < Rounds.Num(); ++Index)
	{
		const bool bHasNext = Rounds.IsValidIndex(Index + 1);
		const double NextTick = bHasNext ? Rounds[Index + 1] : LastTick;
		const bool bCurrent = Now >= Rounds[Index] && (!bHasNext || Now < NextTick);
		const float Left = TickToX(Rounds[Index]);
		const float Right = TickToX(NextTick);
		const ImU32 SegmentColor = bCurrent ? Accent : IM_COL32(255, 255, 255, 72);
		Draw->AddRectFilled(ImVec2(Left, TrackCenter - TrackHalfHeight),
			ImVec2(FMath::Max(Left + 1.f, Right - 2.f), TrackCenter + TrackHalfHeight), SegmentColor);

		char Label[16];
		std::snprintf(Label, sizeof(Label), "%d", Index + 1);
		if (Right - Left >= ImGui::CalcTextSize(Label).x + 4.f)
		{
			Draw->AddText(ImVec2(Left + 1.f, Origin.y), bCurrent ? Accent : ImGui::GetColorU32(ImGuiCol_TextDisabled), Label);
		}
	}

	if (Start.IsSet() && End.IsSet())
	{
		Draw->AddRectFilled(ImVec2(TickToX(FMath::Min(*Start, *End)), TrackCenter - TrackHalfHeight - 2.f),
			ImVec2(TickToX(FMath::Max(*Start, *End)), TrackCenter + TrackHalfHeight + 2.f), IM_COL32(245, 194, 107, 114));
	}
	const auto DrawMarker = [&](double Tick, ImU32 Color, float Thickness)
	{
		const float X = TickToX(Tick);
		Draw->AddLine(ImVec2(X, Origin.y + LabelHeight), ImVec2(X, Origin.y + Height), Color, Thickness);
	};
	if (Start.IsSet()) { DrawMarker(*Start, Accent, 2.f); }
	if (End.IsSet()) { DrawMarker(*End, Warm, 2.f); }
	DrawMarker(Now, ImGui::GetColorU32(ImGuiCol_Text), 3.f);
}

void FC2UReplayTimeline::Draw(AC2UPlayerController& PC)
{
	AC2UReplayActor* Replay = PC.Replay();
	const C2U::FScene* Scene = Replay ? Replay->GetScene() : nullptr;
	const bool bPanelOpen = PC.IsPanelOpen();
	UWorld* World = PC.GetWorld();
	AC2UGameMode* Mode = World ? World->GetAuthGameMode<AC2UGameMode>() : nullptr;
	if (IndexedReplay.Get() != Replay || IndexedScene != Scene)
	{
		FinishScrubbing();
		IndexedReplay = Replay;
		IndexedScene = Scene;
		Rounds.Reset();
		Start.Reset();
		End.Reset();
		RenderPlayer = INDEX_NONE;
		if (Scene)
		{
			for (const auto& Event : Scene->Events)
			{
				if (Event.Name == "round_start" && Event.Tick >= Scene->Meta.FirstTick && Event.Tick <= Scene->Meta.LastTick
					&& (Rounds.IsEmpty() || Event.Tick > Rounds.Last()))
				{
					Rounds.Add(Event.Tick);
				}
			}
		}
	}
	if (!bPanelOpen || !Scene)
	{
		FinishScrubbing();
	}
	if (!Scene)
	{
		if (Mode && !Mode->GetClipRenderStatus().IsEmpty())
		{
			const FTCHARToUTF8 Status(*Mode->GetClipRenderStatus());
			if (const TOptional<float> Progress = Mode->GetClipProgress(); Mode->IsClipRenderBusy() && Progress.IsSet())
			{
				ImGui::ProgressBar(*Progress, ImVec2(-1.f, 0.f), Status.Get());
			}
			else
			{
				ImGui::TextUnformatted(Status.Get());
			}
		}
		else
		{
			ImGui::TextUnformatted(TCHAR_TO_UTF8(TEXT("未加载录像")));
		}
		return;
	}

	ImGui::PushID(this);
	ImGui::BeginDisabled(!bPanelOpen);
	if (ImGui::Button(TCHAR_TO_UTF8(TEXT("上一回合"))) && Mode) { Mode->SeekRound(-1); }
	ImGui::SameLine();
	const TCHAR* PlayLabel = Replay->IsPlaying() ? TEXT("暂停###Playback") : TEXT("播放###Playback");
	if (ImGui::Button(TCHAR_TO_UTF8(PlayLabel))) { Replay->SetPlaying(!Replay->IsPlaying()); }
	ImGui::SameLine();
	if (ImGui::Button(TCHAR_TO_UTF8(TEXT("下一回合"))) && Mode) { Mode->SeekRound(1); }
	ImGui::SameLine();
	ImGui::SetNextItemWidth(ImGui::GetFontSize() * 5.5f);
	const FString RateLabel = FString::Printf(TEXT("%g×"), Replay->PlaybackRate);
	if (ImGui::BeginCombo("##PlaybackRate", TCHAR_TO_UTF8(*RateLabel)))
	{
		for (float Rate : {0.25f, 0.5f, 1.f, 2.f, 4.f})
		{
			const FString Label = FString::Printf(TEXT("%g×"), Rate);
			const bool bSelected = FMath::IsNearlyEqual(Replay->PlaybackRate, Rate);
			if (ImGui::Selectable(TCHAR_TO_UTF8(*Label), bSelected)) { Replay->PlaybackRate = Rate; }
			if (bSelected) { ImGui::SetItemDefaultFocus(); }
		}
		ImGui::EndCombo();
	}
	ImGui::SetItemTooltip("%s", TCHAR_TO_UTF8(TEXT("播放速度")));
	ImGui::EndDisabled();

	int32 RoundNumber = 0;
	double RoundSeconds = 0.;
	if (Mode) { Mode->GetRoundTime(RoundNumber, RoundSeconds); }
	const FString Round = RoundNumber > 0
		? FString::Printf(TEXT("第 %d 回合 · %s"), RoundNumber, *FormatDuration(RoundSeconds))
		: FString(TEXT("回合 —"));
	const FString Time = Round + TEXT("    ") + Timecode(Replay->GetPlaybackTick(), *Scene)
		+ TEXT(" / ") + Timecode(Scene->Meta.LastTick, *Scene);
	const FTCHARToUTF8 Utf8Time(*Time);
	const float TimeWidth = ImGui::CalcTextSize(Utf8Time.Get()).x;
	const float RowRight = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
	if (RowRight - TimeWidth >= ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x)
	{
		ImGui::SameLine();
		ImGui::SetCursorScreenPos(ImVec2(RowRight - TimeWidth, ImGui::GetCursorScreenPos().y));
		ImGui::AlignTextToFramePadding();
	}
	ImGui::TextUnformatted(Utf8Time.Get());
	DrawTrack(*Replay, *Scene, bPanelOpen);

	if (bPanelOpen)
	{
		const FString StartLabel = TEXT("起点  ") + (Start.IsSet() ? Timecode(*Start, *Scene) : FString(TEXT("--:--"))) + TEXT("###ClipStart");
		if (ImGui::Button(TCHAR_TO_UTF8(*StartLabel))) { Start = Replay->GetPlaybackTick(); }
		ImGui::SetItemTooltip("%s", TCHAR_TO_UTF8(TEXT("把当前时间设为片段起点")));
		ImGui::SameLine();
		const FString EndLabel = TEXT("终点  ") + (End.IsSet() ? Timecode(*End, *Scene) : FString(TEXT("--:--"))) + TEXT("###ClipEnd");
		if (ImGui::Button(TCHAR_TO_UTF8(*EndLabel))) { End = Replay->GetPlaybackTick(); }
		ImGui::SetItemTooltip("%s", TCHAR_TO_UTF8(TEXT("把当前时间设为片段终点")));
		ImGui::SameLine();
		const bool bHasPlayer = RenderPlayer >= 0 && static_cast<size_t>(RenderPlayer) < Scene->Players.size();
		const char* PlayerName = bHasPlayer ? Scene->Players[RenderPlayer].Name.c_str() : nullptr;
		ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12.f);
		if (ImGui::BeginCombo("##ClipPlayer", PlayerName ? PlayerName : TCHAR_TO_UTF8(TEXT("选择玩家视角")), ImGuiComboFlags_HeightLarge))
		{
			for (size_t Index = 0; Index < Scene->Players.size(); ++Index)
			{
				const int32 PlayerIndex = static_cast<int32>(Index);
				ImGui::PushID(PlayerIndex);
				const bool bSelected = RenderPlayer == PlayerIndex;
				const FString Label = FString::Printf(TEXT("%d  %s"), PlayerIndex + 1, UTF8_TO_TCHAR(Scene->Players[Index].Name.c_str()));
				if (ImGui::Selectable(TCHAR_TO_UTF8(*Label), bSelected)) { RenderPlayer = PlayerIndex; }
				if (bSelected) { ImGui::SetItemDefaultFocus(); }
				ImGui::PopID();
			}
			ImGui::EndCombo();
		}
		ImGui::SameLine();
		ImGui::BeginDisabled(Mode && Mode->IsClipRenderBusy());
		if (ImGui::Button(TCHAR_TO_UTF8(TEXT("导出设置")))) { ImGui::OpenPopup("ClipSettings"); }
		if (ImGui::BeginPopup("ClipSettings"))
		{
			const char* ResolutionLabel = ExportSettings.Resolution.Y == 2160 ? "4K UHD" : nullptr;
			const FString ResolutionText = FString::Printf(TEXT("%dp"), ExportSettings.Resolution.Y);
			ImGui::SetNextItemWidth(ImGui::GetFontSize() * 5.5f);
			if (ImGui::BeginCombo("##ClipResolution", ResolutionLabel ? ResolutionLabel : TCHAR_TO_UTF8(*ResolutionText)))
			{
				const FIntPoint Resolutions[] = {{1280, 720}, {1920, 1080}, {2560, 1440}, {3840, 2160}};
				for (const FIntPoint& Resolution : Resolutions)
				{
					const FString Label = Resolution.Y == 2160 ? TEXT("4K UHD (3840×2160)") : FString::Printf(TEXT("%dp"), Resolution.Y);
					const bool bSelected = ExportSettings.Resolution == Resolution;
					if (ImGui::Selectable(TCHAR_TO_UTF8(*Label), bSelected)) { ExportSettings.Resolution = Resolution; }
					if (bSelected) { ImGui::SetItemDefaultFocus(); }
				}
				ImGui::EndCombo();
			}
			ImGui::SetItemTooltip("%s", TCHAR_TO_UTF8(TEXT("导出分辨率")));
			const FString FpsText = FString::Printf(TEXT("%d fps"), ExportSettings.Fps);
			ImGui::SetNextItemWidth(ImGui::GetFontSize() * 5.5f);
			if (ImGui::BeginCombo("##ClipFps", TCHAR_TO_UTF8(*FpsText)))
			{
				for (int32 Fps : {24, 30, 48, 60, 90, 120})
				{
					const FString Label = FString::Printf(TEXT("%d fps"), Fps);
					const bool bSelected = ExportSettings.Fps == Fps;
					if (ImGui::Selectable(TCHAR_TO_UTF8(*Label), bSelected)) { ExportSettings.Fps = Fps; }
					if (bSelected) { ImGui::SetItemDefaultFocus(); }
				}
				ImGui::EndCombo();
			}
			ImGui::SetItemTooltip("%s", TCHAR_TO_UTF8(TEXT("导出帧率")));
			const auto BitrateLabel = [](int32 Mbps) -> FString
			{
				return Mbps == 0 ? TEXT("自动码率") : FString::Printf(TEXT("%d Mbps"), Mbps);
			};
			ImGui::SetNextItemWidth(ImGui::GetFontSize() * 7.f);
			if (ImGui::BeginCombo("##ClipBitrate", TCHAR_TO_UTF8(*BitrateLabel(ExportSettings.BitrateMbps))))
			{
				for (int32 Mbps : {0, 8, 12, 20, 35, 50, 80, 120, 160, 200})
				{
					const bool bSelected = ExportSettings.BitrateMbps == Mbps;
					if (ImGui::Selectable(TCHAR_TO_UTF8(*BitrateLabel(Mbps)), bSelected)) { ExportSettings.BitrateMbps = Mbps; }
					if (bSelected) { ImGui::SetItemDefaultFocus(); }
				}
				ImGui::EndCombo();
			}
			ImGui::SetItemTooltip("%s", TCHAR_TO_UTF8(TEXT("目标视频码率；自动保留原画质设置")));
			ImGui::Checkbox(TCHAR_TO_UTF8(TEXT("变速过场")), &ExportSettings.bStylized);
			ImGui::EndPopup();
		}
		ImGui::EndDisabled();
		ImGui::SameLine();
		const bool bCanExport = Mode && !Mode->IsClipRenderBusy() && bHasPlayer && Start.IsSet() && End.IsSet() && *End > *Start;
		ImGui::BeginDisabled(!bCanExport);
		if (ImGui::Button(TCHAR_TO_UTF8(TEXT("导出 MP4")))) { Mode->RenderClip(*Start, *End, RenderPlayer, ExportSettings); }
		ImGui::EndDisabled();

		if (Mode && !Mode->GetClipRenderStatus().IsEmpty())
		{
			const FString& Status = Mode->GetClipRenderStatus();
			const FTCHARToUTF8 Utf8Status(*Status);
			const TOptional<float> Progress = Mode->GetClipProgress();
			if (Mode->IsClipRenderBusy() && Progress.IsSet())
			{
				ImGui::ProgressBar(*Progress, ImVec2(-1.f, 0.f), Utf8Status.Get());
			}
			else
			{
				ImGui::TextUnformatted(Utf8Status.Get());
			}
			ImGui::SetItemTooltip("%s", Utf8Status.Get());
		}
	}
	ImGui::PopID();
}
