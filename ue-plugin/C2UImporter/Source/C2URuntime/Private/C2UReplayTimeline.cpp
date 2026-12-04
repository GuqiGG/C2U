#include "C2UReplayTimeline.h"
#include "C2UGameMode.h"
#include "C2UPlayerController.h"
#include "C2UReplayActor.h"
#include "C2USceneFile.h"
#include "C2UUiStyle.h"
#include "Widgets/Input/SComboButton.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "Engine/World.h"
#include "Brushes/SlateRoundedBoxBrush.h"
#include "Rendering/DrawElements.h"
#include "Styling/CoreStyle.h"
#include "Widgets/Layout/SBackgroundBlur.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Text/STextBlock.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/SLeafWidget.h"
#include "Framework/Application/SlateApplication.h"

namespace
{
FString Timecode(double Tick, const C2U::FScene& Scene)
{
	const int32 Seconds = FMath::Max(0, FMath::FloorToInt32((Tick - Scene.Meta.FirstTick) / FMath::Max(1.f, Scene.Meta.TickRate)));
	return FString::Printf(TEXT("%02d:%02d"), Seconds / 60, Seconds % 60);
}

class SRoundTrack final : public SLeafWidget
{
public:
	SLATE_BEGIN_ARGS(SRoundTrack) {}
		SLATE_ARGUMENT(TWeakObjectPtr<AC2UPlayerController>, Controller)
		SLATE_ATTRIBUTE(TOptional<double>, Start)
		SLATE_ATTRIBUTE(TOptional<double>, End)
	SLATE_END_ARGS()
	void Construct(const FArguments& Args) { Controller = Args._Controller; Start = Args._Start; End = Args._End; }
	virtual bool ComputeVolatility() const override { return true; }
	virtual FVector2D ComputeDesiredSize(float) const override { return FVector2D(100, 34); }
	virtual int32 OnPaint(const FPaintArgs&, const FGeometry& G, const FSlateRect&, FSlateWindowElementList& Draw,
		int32 Layer, const FWidgetStyle&, bool) const override
	{
		const auto* Replay = Controller.IsValid() ? Controller->Replay() : nullptr;
		const auto* Scene = Replay ? Replay->GetScene() : nullptr;
		if (!Scene) { return Layer; }
		if (IndexedReplay.Get() != Replay)
		{
			IndexedReplay = Replay;
			Rounds.Reset();
			for (const auto& E : Scene->Events)
			{
				if (E.Name == "round_start" && E.Tick >= Scene->Meta.FirstTick && E.Tick <= Scene->Meta.LastTick && (Rounds.IsEmpty() || E.Tick > Rounds.Last()))
				{
					Rounds.Add(E.Tick);
				}
			}
		}
		const float W = FMath::Max(1.f, float(G.GetLocalSize().X) - 8.f);
		const double Duration = FMath::Max(1., double(Scene->Meta.LastTick) - Scene->Meta.FirstTick);
		const auto X = [&](double Tick) { return 4.f + W * float(FMath::Clamp((Tick - Scene->Meta.FirstTick) / Duration, 0., 1.)); };
		const auto Rect = [&](int32 Z, float L, float T, float Width, float H, const FLinearColor& Color)
		{
			FSlateDrawElement::MakeBox(Draw, Z, G.ToPaintGeometry(FVector2f(FMath::Max(0.f, Width), H), FSlateLayoutTransform(FVector2f(L, T))),
				FCoreStyle::Get().GetBrush(TEXT("WhiteBrush")), ESlateDrawEffect::None, Color);
		};
		Rect(Layer, 4.f, 19.f, W, 6.f, FLinearColor(1.f,1.f,1.f,.10f));
		const double Now = Replay->GetPlaybackTick();
		const FSlateFontInfo Font = C2UUi::Font(9);
		float LabelEdge = 0.f;
		for (int32 I = 0; I < Rounds.Num(); ++I)
		{
			const float Left = X(Rounds[I]);
			const float Right = X(Rounds.IsValidIndex(I + 1) ? Rounds[I + 1] : Scene->Meta.LastTick);
			const bool bCurrent = Now >= Rounds[I] && (!Rounds.IsValidIndex(I + 1) || Now < Rounds[I + 1]);
			Rect(Layer + 1, Left, 19.f, FMath::Max(0.f, Right - Left - 2.f), 6.f, bCurrent ? FLinearColor(.47f,.86f,.82f,.85f) : FLinearColor(1.f,1.f,1.f,.22f));
			if (Left >= LabelEdge && Right - Left >= 16.f)
			{
				FSlateDrawElement::MakeText(Draw, Layer + 2, G.ToPaintGeometry(FVector2f(FMath::Max(16.f, Right-Left), 16.f), FSlateLayoutTransform(FVector2f(Left + 1.f, 1.f))),
					FString::Printf(TEXT("%d"), I+1), Font, ESlateDrawEffect::None, bCurrent ? C2UUi::Accent : C2UUi::Faint);
				LabelEdge = Left + 18.f;
			}
		}
		const auto A = Start.Get({});
		const auto B = End.Get({});
		if (A && B) { Rect(Layer + 2, X(FMath::Min(*A,*B)), 17.f, FMath::Abs(X(*B)-X(*A)), 10.f, FLinearColor(.96f,.76f,.42f,.45f)); }
		if (A) { Rect(Layer + 3, X(*A)-1.f, 13.f, 2.f, 18.f, C2UUi::Accent); }
		if (B) { Rect(Layer + 3, X(*B)-1.f, 13.f, 2.f, 18.f, C2UUi::Warm); }
		Rect(Layer + 4, X(Now)-1.5f, 12.f, 3.f, 20.f, FLinearColor::White);
		return Layer + 4;
	}
	virtual FReply OnMouseButtonDown(const FGeometry& G, const FPointerEvent& E) override
	{
		if (E.GetEffectingButton() != EKeys::LeftMouseButton || !Seek(G,E)) { return FReply::Unhandled(); }
		if (auto* Replay = Controller.IsValid() ? Controller->Replay() : nullptr) { Replay->SetScrubbing(true); }
		return FReply::Handled().CaptureMouse(SharedThis(this));
	}
	virtual FReply OnMouseMove(const FGeometry& G, const FPointerEvent& E) override
	{
		return HasMouseCapture() && Seek(G,E) ? FReply::Handled() : FReply::Unhandled();
	}
	virtual FReply OnMouseButtonUp(const FGeometry& G, const FPointerEvent& E) override
	{
		if (!HasMouseCapture() || E.GetEffectingButton() != EKeys::LeftMouseButton) { return FReply::Unhandled(); }
		Seek(G,E);
		if (auto* Replay = Controller.IsValid() ? Controller->Replay() : nullptr) { Replay->SetScrubbing(false); }
		return FReply::Handled().ReleaseMouseCapture();
	}
	virtual void OnMouseCaptureLost(const FCaptureLostEvent& Event) override
	{
		if (auto* Replay = Controller.IsValid() ? Controller->Replay() : nullptr) { Replay->SetScrubbing(false); }
	}
private:
	bool Seek(const FGeometry& G, const FPointerEvent& E)
	{
		auto* Replay = Controller.IsValid() ? Controller->Replay() : nullptr;
		const auto* Scene = Replay ? Replay->GetScene() : nullptr;
		if (!Scene) { return false; }
		const double Fraction = FMath::Clamp((G.AbsoluteToLocal(E.GetScreenSpacePosition()).X - 4.) / FMath::Max(1., G.GetLocalSize().X - 8.), 0., 1.);
		const double Tick = FMath::RoundToDouble(FMath::Lerp(double(Scene->Meta.FirstTick), double(Scene->Meta.LastTick), Fraction));
		Replay->SetPlaying(false);
		if (Tick != Replay->GetPlaybackTick()) { Replay->SetPlaybackTick(Tick); }
		return true;
	}
	TWeakObjectPtr<AC2UPlayerController> Controller;
	mutable TWeakObjectPtr<const AC2UReplayActor> IndexedReplay;
	mutable TArray<int32> Rounds;
	TAttribute<TOptional<double>> Start, End;
};
}

void SC2UReplayTimeline::Construct(const FArguments& Args)
{
	Controller = Args._Controller;
	const auto Replay = [this]() { return Controller.IsValid() ? Controller->Replay() : nullptr; };
	const auto Mode = [this]() -> AC2UGameMode* { return Controller.IsValid() && Controller->GetWorld() ? Controller->GetWorld()->GetAuthGameMode<AC2UGameMode>() : nullptr; };
	const auto CurrentSelection = [this, Replay]() { const auto* R = Replay(); return R && SelectionReplay.Get() == R && SelectionScene == R->GetScene(); };
	const auto Mark = [this, Replay, CurrentSelection](bool bStart)
	{
		if (auto* R = Replay(); R && R->GetScene())
		{
			if (!CurrentSelection()) { Start.Reset(); End.Reset(); SelectionReplay = R; SelectionScene = R->GetScene(); }
			(bStart ? Start : End) = R->GetPlaybackTick();
		}
		return FReply::Handled();
	};
	const auto MarkLabel = [this, Replay, CurrentSelection](bool bStart)
	{
		const auto& Value = bStart ? Start : End;
		const FString Label = CurrentSelection() && Value ? Timecode(*Value, *Replay()->GetScene()) : TEXT("--:--");
		return FText::FromString((bStart ? FString(TEXT("起点  ")) : FString(TEXT("终点  "))) + Label);
	};
	const auto SelectedPlayer = [this, Replay]() -> int32
	{
		const auto* R = Replay();
		return R && PickerReplay.Get() == R ? RenderPlayer : INDEX_NONE;
	};
	using namespace C2UUi;
	const auto HasScene = TAttribute<bool>::CreateLambda([Replay] { return Replay() && Replay()->GetScene(); });
	const auto PanelOpen = [this] { return Controller.IsValid() && Controller->IsPanelOpen(); };
	const auto Seek = [Mode](int32 Direction)
	{
		return FOnClicked::CreateLambda([Mode, Direction] { if (auto* M = Mode()) M->SeekRound(Direction); return FReply::Handled(); });
	};
	const auto Speed = [Replay](float Rate)
	{
		// The current rate is drawn in the accent colour.
		return SNew(SButton).ButtonStyle(&ButtonStyle())
			.ContentPadding(FMargin(9, 5)).IsFocusable(false).IsEnabled_Lambda([Replay] { return Replay() && Replay()->GetScene(); })
			.OnClicked_Lambda([Replay, Rate] { if (auto* R = Replay()) R->PlaybackRate = Rate; return FReply::Handled(); })
			[
				SNew(STextBlock).Font(Font(10, EWeight::Bold)).Text(FText::FromString(FString::Printf(TEXT("%g×"), Rate)))
				.ColorAndOpacity_Lambda([Replay, Rate] { const auto* R = Replay(); return FSlateColor(R && FMath::IsNearlyEqual(R->PlaybackRate, Rate) ? Accent : Muted); })
			];
	};
	const auto Round = TAttribute<FText>::CreateLambda([Mode]
	{
		int32 Number = 0;
		double Seconds = 0.0;
		if (const auto* M = Mode()) M->GetRoundTime(Number, Seconds);
		return FText::FromString(Number > 0 ? FString::Printf(TEXT("第 %d 回合 · %s"), Number, *Duration(Seconds)) : FString(TEXT("回合 —")));
	});
	const auto Time = TAttribute<FText>::CreateLambda([Replay]
	{
		const auto* R = Replay();
		const auto* S = R ? R->GetScene() : nullptr;
		return S ? FText::FromString(Timecode(R->GetPlaybackTick(), *S) + TEXT("  /  ") + Timecode(S->Meta.LastTick, *S)) : FText::FromString(TEXT("未加载录像"));
	});

	ChildSlot
	[
		Glass(SNew(SVerticalBox)
			// Transport.
			+ SVerticalBox::Slot().AutoHeight()
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 6, 0)
				[Button(TEXT("◀ 上一回合"), Seek(-1), HasScene)]
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 6, 0)
				[
					SNew(SBox).WidthOverride(84)
					[
						Button(TAttribute<FText>::CreateLambda([Replay] { return FText::FromString(Replay() && Replay()->IsPlaying() ? TEXT("暂停") : TEXT("播放")); }),
							FOnClicked::CreateLambda([Replay] { if (auto* R = Replay()) R->SetPlaying(!R->IsPlaying()); return FReply::Handled(); }), HasScene, true)
					]
				]
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 18, 0)
				[Button(TEXT("下一回合 ▶"), Seek(1), HasScene)]
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 18, 0)[Label(Round, 13, Ink, EWeight::Bold)]
				+ SHorizontalBox::Slot().FillWidth(1.f).VAlign(VAlign_Center)[Label(Time, 12, Muted)]
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 8, 0)[Label(TEXT("速度"), 10, Faint)]
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 3, 0)[Speed(0.25f)]
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 3, 0)[Speed(0.5f)]
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 3, 0)[Speed(1.f)]
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 3, 0)[Speed(2.f)]
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)[Speed(4.f)]
			]
			// Rounds and the playhead (click or drag to seek).
			+ SVerticalBox::Slot().AutoHeight().Padding(0, 8, 0, 0)
			[
				SNew(SRoundTrack).Controller(Controller)
				.Start_Lambda([this, CurrentSelection] { return CurrentSelection() ? Start : TOptional<double>(); })
				.End_Lambda([this, CurrentSelection] { return CurrentSelection() ? End : TOptional<double>(); })
			]
			// Clip export (with the panel open).
			+ SVerticalBox::Slot().AutoHeight().Padding(0, 8, 0, 0)
			[
				SNew(SHorizontalBox).Visibility_Lambda([PanelOpen] { return PanelOpen() ? EVisibility::SelfHitTestInvisible : EVisibility::Collapsed; })
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 12, 0)[Label(TEXT("导出片段"), 11, Faint, EWeight::Bold)]
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 6, 0)
				[Button(TAttribute<FText>::CreateLambda([MarkLabel] { return MarkLabel(true); }), FOnClicked::CreateLambda([Mark] { return Mark(true); }), HasScene, false, FText::FromString(TEXT("把当前时间设为片段起点")))]
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 6, 0)
				[Button(TAttribute<FText>::CreateLambda([MarkLabel] { return MarkLabel(false); }), FOnClicked::CreateLambda([Mark] { return Mark(false); }), HasScene, false, FText::FromString(TEXT("把当前时间设为片段终点")))]
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 6, 0)
				[
					SNew(SComboButton).ComboButtonStyle(&ComboStyle()).IsFocusable(false).HasDownArrow(true)
					.IsEnabled_Lambda([Replay] { return Replay() && Replay()->GetScene(); })
					.OnGetMenuContent_Lambda([this, Replay]() -> TSharedRef<SWidget>
					{
						TSharedRef<SVerticalBox> List = SNew(SVerticalBox);
						auto* R = Replay();
						if (const auto* Scene = R ? R->GetScene() : nullptr)
						{
							for (size_t I = 0; I < Scene->Players.size(); ++I)
							{
								List->AddSlot().AutoHeight()
								[
									SNew(SButton).ButtonStyle(&ButtonStyle()).ContentPadding(FMargin(12, 6)).IsFocusable(false)
									.OnClicked_Lambda([this, Owner = TWeakObjectPtr<AC2UReplayActor>(R), I]
									{
										PickerReplay = Owner;
										RenderPlayer = static_cast<int32>(I);
										FSlateApplication::Get().DismissAllMenus();
										return FReply::Handled();
									})
									[SNew(STextBlock).Font(Font(11)).Text(FText::FromString(FString::Printf(TEXT("%d  %s"), int32(I) + 1, *C2U::ToFString(Scene->Players[I].Name))))]
								];
							}
						}
						return SNew(SBox).MinDesiredWidth(200.f).Padding(4)[List];
					})
					.ButtonContent()
					[
						SNew(SBox).WidthOverride(120)
						[
							SNew(STextBlock).Font(Font(11)).OverflowPolicy(ETextOverflowPolicy::Ellipsis).Text_Lambda([Replay, SelectedPlayer]
							{
								const int32 Index = SelectedPlayer();
								return FText::FromString(Index >= 0 ? C2U::ToFString(Replay()->GetScene()->Players[Index].Name) : FString(TEXT("选择玩家视角")));
							})
						]
					]
				]
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 12, 0)
				[
					Button(TEXT("导出 MP4"), FOnClicked::CreateLambda([this, Mode, CurrentSelection, SelectedPlayer]
					{
						if (CurrentSelection() && Start && End && *End > *Start && Mode())
						{
							Mode()->RenderClip(*Start, *End, SelectedPlayer());
						}
						return FReply::Handled();
					}), TAttribute<bool>::CreateLambda([this, CurrentSelection, Mode, SelectedPlayer]
					{
						return SelectedPlayer() >= 0 && CurrentSelection() && Start && End && *End > *Start && Mode() && !Mode()->IsClipRenderBusy();
					}), true)
				]
				+ SHorizontalBox::Slot().FillWidth(1.f).VAlign(VAlign_Center)
				[
					SNew(STextBlock).Font(Font(10)).ColorAndOpacity(Muted).OverflowPolicy(ETextOverflowPolicy::Ellipsis)
					.Text_Lambda([Mode] { auto* M = Mode(); return M ? FText::FromString(M->GetClipRenderStatus()) : FText::GetEmpty(); })
				]
			], FMargin(18, 12), 14.f)
	];
}
