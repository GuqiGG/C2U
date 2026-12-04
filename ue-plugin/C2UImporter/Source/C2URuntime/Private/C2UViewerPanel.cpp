#include "C2UViewerPanel.h"

#include "C2UGameMode.h"
#include "C2UPlayerController.h"
#include "C2UReplayActor.h"
#include "C2UReplayTimeline.h"
#include "C2USceneFile.h"
#include "C2USkyActor.h"
#include "C2UUiStyle.h"
#include "Engine/World.h"
#include "Framework/Application/SlateApplication.h"
#include "Misc/App.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SComboBox.h"
#include "Widgets/Input/SSlider.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/SOverlay.h"
#include "Widgets/Text/STextBlock.h"

#if PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
#include <commdlg.h>
#include "Windows/HideWindowsPlatformTypes.h"
#endif

using namespace C2UUi;

namespace
{
constexpr float PanelWidth = 348.f;
constexpr float MaxLightScale = 4.f;
constexpr float BottomBarClearance = 132.f;

const FComboBoxStyle& MapComboStyle()
{
	static const FComboBoxStyle Style = FComboBoxStyle(FCoreStyle::Get().GetWidgetStyle<FComboBoxStyle>("ComboBox"))
		.SetComboButtonStyle(ComboStyle()).SetContentPadding(FMargin(12, 7));
	return Style;
}

// A row: label on the left, value on the right, then a full-width slider under them.
TSharedRef<SWidget> SliderRow(const TCHAR* Name, const TAttribute<FText>& Value, const TSharedRef<SWidget>& Slider)
{
	return SNew(SVerticalBox)
		+ SVerticalBox::Slot().AutoHeight()
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().FillWidth(1.f).VAlign(VAlign_Bottom)[Label(Name, 11, Ink)]
			+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Bottom)[Label(Value, 11, Accent, EWeight::Bold)]
		]
		+ SVerticalBox::Slot().AutoHeight().Padding(0, 6, 0, 2)[Slider];
}
}

void SC2UViewerPanel::Construct(const FArguments& InArgs)
{
	Controller = InArgs._Controller;
	SetVisibility(EVisibility::SelfHitTestInvisible);
	const auto Mode = [this] { return GameMode(); };
	const auto Sky = [this]() -> AC2USkyActor* { return Controller.IsValid() ? Controller->Sky() : nullptr; };
	const auto Replay = [this]() -> AC2UReplayActor* { return Controller.IsValid() ? Controller->Replay() : nullptr; };
	const auto PanelOpen = [this] { return Controller.IsValid() && Controller->IsPanelOpen(); };
	const auto When = [](auto Fn) { return TAttribute<bool>::CreateLambda(Fn); };
	const auto Show = [](auto Fn) { return TAttribute<EVisibility>::CreateLambda([Fn] { return Fn() ? EVisibility::SelfHitTestInvisible : EVisibility::Collapsed; }); };
	const auto Bound = [](auto Fn) { return TAttribute<FText>::CreateLambda(Fn); };

	const auto CanImport = When([Mode] { const auto* M = Mode(); return M && !M->IsImportBusy(); });
	const auto HasMap = When([Mode] { return Mode() && Mode()->GetMap(); });
	const auto HasSky = When([Sky] { return Sky() != nullptr; });
	const auto SetTime = [Sky](float Hours)
	{
		return FOnClicked::CreateLambda([Sky, Hours] { if (auto* S = Sky()) S->SetTimeOfDay(Hours); return FReply::Handled(); });
	};

	// --- Settings panel (left, only while the pointer is out) -----------------------------
	const TSharedRef<SWidget> Settings = SNew(SVerticalBox)
		// Header.
		+ SVerticalBox::Slot().AutoHeight()
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().FillWidth(1.f).VAlign(VAlign_Center)[Label(TEXT("C2U 回放"), 17, Ink, EWeight::Bold)]
			+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)[Label(TEXT("Tab 收起"), 10, Faint)]
		]
		+ SVerticalBox::Slot().AutoHeight().Padding(0, 2, 0, 0)
		[
			Label(Bound([Mode]
			{
				const auto* M = Mode();
				return FText::FromString(M && !M->GetActiveMapName().IsEmpty() ? TEXT("当前地图 · ") + M->GetActiveMapName() : FString(TEXT("尚未加载地图")));
			}), 10, Muted)
		]

		// Content: demo and map.
		+ SVerticalBox::Slot().AutoHeight()[Section(TEXT("内容"))]
		+ SVerticalBox::Slot().AutoHeight()
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().FillWidth(1.f).Padding(0, 0, 8, 0)
			[
				Button(TEXT("打开录像…"), FOnClicked::CreateSP(this, &SC2UViewerPanel::BrowseDemo), CanImport, true,
					TEXT("选择本地 CS2 录像文件（.dem）"))
			]
			+ SHorizontalBox::Slot().FillWidth(1.f)
			[
				SAssignNew(MapPicker, SComboBox<TSharedPtr<FString>>).ComboBoxStyle(&MapComboStyle()).ButtonStyle(&ButtonStyle()).ItemStyle(&MenuRowStyle())
				.ContentPadding(FMargin(12, 7))
				.OptionsSource(&MapOptions).MaxListHeight(280.f).IsFocusable(false)
				.IsEnabled_Lambda([Mode] { return Mode() && !Mode()->IsImportBusy(); })
				.OnGenerateWidget_Lambda([](TSharedPtr<FString> Item) -> TSharedRef<SWidget>
				{
					return SNew(SBox).Padding(FMargin(10, 5))[Label(FText::FromString(Item ? *Item : FString()), 11, Ink)];
				})
				.OnSelectionChanged_Lambda([Mode](TSharedPtr<FString> Item, ESelectInfo::Type Type)
				{
					if (auto* M = Mode(); M && Item && Type != ESelectInfo::Direct) M->SelectMap(*Item);
				})
				.ToolTipText(FText::FromString(TEXT("不加载录像，直接浏览本机 CS2 的地图")))
				[
					SNew(STextBlock).Font(Font(11)).Text(FText::FromString(TEXT("浏览地图")))
				]
			]
		]
		+ SVerticalBox::Slot().AutoHeight().Padding(0, 8, 0, 0)
		[
			SNew(STextBlock).Font(Font(10)).ColorAndOpacity(Muted).AutoWrapText(true)
			.Text_Lambda([Mode] { const auto* M = Mode(); return FText::FromString(M ? M->GetImportStatus() : FString()); })
		]

		// Environment: time of day, clouds, rain.
		+ SVerticalBox::Slot().AutoHeight()[Section(TEXT("环境"))]
		+ SVerticalBox::Slot().AutoHeight()
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().FillWidth(1.f).VAlign(VAlign_Center)[Label(TEXT("时间"), 11, Ink)]
			+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
			[
				Label(Bound([Sky] { return Sky() ? Clock(Sky()->TimeOfDay) : FText::FromString(TEXT("--:--")); }), 22, Ink, EWeight::Bold)
			]
		]
		+ SVerticalBox::Slot().AutoHeight().Padding(0, 4, 0, 8)
		[
			Slider(TAttribute<float>::CreateLambda([Sky] { return Sky() ? FMath::Fmod(Sky()->TimeOfDay, 24.f) / 24.f : 0.f; }),
				FOnFloatValueChanged::CreateLambda([Sky](float V) { if (auto* S = Sky()) S->SetTimeOfDay(FMath::Min(V * 24.f, 23.f + 59.f / 60.f)); }), HasSky)
		]
		+ SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 6)
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().FillWidth(1.f).Padding(0, 0, 5, 0)[Button(TEXT("清晨"), SetTime(6.5f), HasSky, false, TEXT("06:30"))]
			+ SHorizontalBox::Slot().FillWidth(1.f).Padding(0, 0, 5, 0)[Button(TEXT("正午"), SetTime(12.f), HasSky, false, TEXT("12:00"))]
			+ SHorizontalBox::Slot().FillWidth(1.f).Padding(0, 0, 5, 0)[Button(TEXT("黄昏"), SetTime(18.75f), HasSky, false, TEXT("18:45"))]
			+ SHorizontalBox::Slot().FillWidth(1.f)[Button(TEXT("夜晚"), SetTime(21.5f), HasSky, false, TEXT("21:30"))]
		]
		+ SVerticalBox::Slot().AutoHeight()
		[
			Switch(TEXT("云层"), [Sky] { return Sky() && Sky()->bClouds; },
				[Sky](bool b) { if (auto* S = Sky()) { S->bClouds = b; S->UpdateSky(); } }, HasSky)
		]
		+ SVerticalBox::Slot().AutoHeight()
		[
			Switch(TEXT("暴雨"), [Sky] { return Sky() && Sky()->IsStormEnabled(); },
				[Sky](bool b) { if (auto* S = Sky()) S->SetStormEnabled(b); }, HasSky, TEXT("雨幕、湿润地面和雨声"))
		]
		+ SVerticalBox::Slot().AutoHeight().Padding(0, 6, 0, 0)
		[
			// Night exposure floor: how far the camera may brighten a dark night (also in exports).
			SliderRow(TEXT("夜间亮度"),
				Bound([Mode] { return FText::FromString(Mode() ? FString::Printf(TEXT("%d%%"), FMath::RoundToInt(Mode()->GetNightLift() * 100.f)) : FString(TEXT("—"))); }),
				Slider(TAttribute<float>::CreateLambda([Mode] { return Mode() ? Mode()->GetNightLift() : 0.f; }),
					FOnFloatValueChanged::CreateLambda([Mode](float V) { if (auto* M = Mode()) M->SetNightLift(V); }), HasSky))
		]

		// Lights: the map's own fixtures.
		+ SVerticalBox::Slot().AutoHeight()[Section(TEXT("灯光"))]
		+ SVerticalBox::Slot().AutoHeight()
		[
			Switch(TEXT("地图灯具"), [Mode] { return Mode() && Mode()->AreMapLightsEnabled(); },
				[Mode](bool b) { if (auto* M = Mode()) M->SetMapLightsEnabled(b); }, HasMap, TEXT("地图自带的路灯和室内灯，全天常亮"))
		]
		+ SVerticalBox::Slot().AutoHeight().Padding(0, 6, 0, 0)
		[
			SliderRow(TEXT("亮度"),
				Bound([Mode] { return FText::FromString(Mode() ? FString::Printf(TEXT("%.2f×"), Mode()->GetMapLightScale()) : FString(TEXT("—"))); }),
				Slider(TAttribute<float>::CreateLambda([Mode] { return Mode() ? Mode()->GetMapLightScale() / MaxLightScale : 0.f; }),
					FOnFloatValueChanged::CreateLambda([Mode](float V) { if (auto* M = Mode()) M->SetMapLightScale(V * MaxLightScale); }),
					When([Mode] { return Mode() && Mode()->GetMap() && Mode()->AreMapLightsEnabled(); })))
		]

		// Rendering quality.
		+ SVerticalBox::Slot().AutoHeight()[Section(TEXT("画质"))]
		+ SVerticalBox::Slot().AutoHeight()
		[
			Switch(TEXT("Lumen 全局光照"), [Mode] { return Mode() && Mode()->IsLumenEnabled(); },
				[Mode](bool b) { if (auto* M = Mode()) M->SetLumenEnabled(b); }, true, TEXT("间接光和反射，关掉更省显存"))
		]
		+ SVerticalBox::Slot().AutoHeight()
		[
			Switch(TEXT("硬件光线追踪"), [Mode] { return Mode() && Mode()->IsHWRTRequested(); },
				[Mode](bool b) { if (auto* M = Mode()) M->SetHWRTRequested(b); }, true, TEXT("下次启动生效"))
		]
		+ SVerticalBox::Slot().AutoHeight()
		[
			Switch(TEXT("光追命中光照"), [Mode] { return Mode() && Mode()->IsHWRTActive() && Mode()->IsHitLightingEnabled(); },
				[Mode](bool b) { if (auto* M = Mode()) M->SetHitLightingEnabled(b); },
				When([Mode] { return Mode() && Mode()->IsHWRTActive(); }), TEXT("反射更准确，最吃性能"))
		]
		+ SVerticalBox::Slot().AutoHeight().Padding(0, 4, 0, 0)
		[
			SNew(STextBlock).Font(Font(9)).ColorAndOpacity(Faint).AutoWrapText(true)
			.Text_Lambda([Mode] { const auto* M = Mode(); return M ? M->GetHWRTStatus() : FText::GetEmpty(); })
		];

	// --- Status chip (top right, always) ------------------------------------------------------
	const TSharedRef<SWidget> Status = SNew(SHorizontalBox)
		+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
		[
			Label(Bound([Mode, Replay]
			{
				FString Text;
				if (const auto* M = Mode(); M && !M->GetActiveMapName().IsEmpty())
				{
					Text = M->GetActiveMapName();
				}
				if (const auto* R = Replay(); R && R->GetScene())
				{
					Text += FString::Printf(TEXT("   %s %.3g×"), R->IsPlaying() ? TEXT("播放") : TEXT("暂停"), R->PlaybackRate);
				}
				return FText::FromString(Text.IsEmpty() ? FString(TEXT("C2U")) : Text);
			}), 11, Ink)
		]
		+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(12, 0, 0, 0)
		[
			Label(Bound([] { const double Dt = FApp::GetDeltaTime(); return FText::FromString(Dt > 0.0 ? FString::Printf(TEXT("%.0f FPS"), 1.0 / Dt) : FString()); }), 11, Accent, EWeight::Bold)
		]
		+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(12, 0, 0, 0)
		[
			SNew(SBox).Visibility_Lambda([PanelOpen] { return PanelOpen() ? EVisibility::Collapsed : EVisibility::SelfHitTestInvisible; })
			[Label(TEXT("Tab 打开面板 · H 快捷键"), 10, Faint)]
		];

	// --- Shortcut card (H) -------------------------------------------------------------------
	const auto Key = [](const TCHAR* Keys, const TCHAR* What)
	{
		return SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().AutoWidth().Padding(0, 3)[SNew(SBox).WidthOverride(104)[Label(Keys, 11, Accent, EWeight::Bold)]]
			+ SHorizontalBox::Slot().FillWidth(1.f).Padding(0, 3)[Label(What, 11, Ink)];
	};
	const TSharedRef<SWidget> Help = SNew(SVerticalBox)
		+ SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 6)[Label(TEXT("快捷键"), 14, Ink, EWeight::Bold)]
		+ SVerticalBox::Slot().AutoHeight()[Key(TEXT("WASD + 鼠标"), TEXT("自由飞行"))]
		+ SVerticalBox::Slot().AutoHeight()[Key(TEXT("E / Q"), TEXT("上升 / 下降，按住 Shift 加速"))]
		+ SVerticalBox::Slot().AutoHeight()[Key(TEXT("K 或 P"), TEXT("播放 / 暂停"))]
		+ SVerticalBox::Slot().AutoHeight()[Key(TEXT("J / L"), TEXT("后退 / 前进 5 秒（按住连续）"))]
		+ SVerticalBox::Slot().AutoHeight()[Key(TEXT("[ / ]"), TEXT("减速 / 加速播放"))]
		+ SVerticalBox::Slot().AutoHeight()[Key(TEXT("1 … 0"), TEXT("第一人称观看 1–10 号玩家"))]
		+ SVerticalBox::Slot().AutoHeight()[Key(TEXT("← / →"), TEXT("切换存活玩家 / 跳过阵亡镜头"))]
		+ SVerticalBox::Slot().AutoHeight()[Key(TEXT("F"), TEXT("回到自由视角"))]
		+ SVerticalBox::Slot().AutoHeight()[Key(TEXT("I"), TEXT("暂停时预览检视动作"))]
		+ SVerticalBox::Slot().AutoHeight()[Key(TEXT("T / G"), TEXT("时间 +15 / −15 分钟"))]
		+ SVerticalBox::Slot().AutoHeight()[Key(TEXT("V / U"), TEXT("开关云层 / 暴雨"))]
		+ SVerticalBox::Slot().AutoHeight()[Key(TEXT("Tab 或 M"), TEXT("显示鼠标，打开控制面板"))]
		+ SVerticalBox::Slot().AutoHeight()[Key(TEXT("H"), TEXT("显示 / 隐藏本说明"))];

	ChildSlot
	[
		SNew(SOverlay).Visibility(EVisibility::SelfHitTestInvisible)
		// Settings panel.
		+ SOverlay::Slot().HAlign(HAlign_Left).VAlign(VAlign_Top).Padding(FMargin(24, 24, 0, BottomBarClearance))
		[
			SNew(SBox).WidthOverride(PanelWidth).Visibility(Show(PanelOpen))
			[
				Glass(Settings, FMargin(20, 18))
			]
		]
		// Startup problems (no demo, map missing...).
		+ SOverlay::Slot().HAlign(HAlign_Center).VAlign(VAlign_Top).Padding(FMargin(0, 20, 0, 0))
		[
			SNew(SBox).MaxDesiredWidth(560.f).Visibility(Show([Mode] { return Mode() && !Mode()->StartupError.IsEmpty(); }))
			[
				Glass(SNew(STextBlock).Font(Font(11, EWeight::Bold)).ColorAndOpacity(Warm).AutoWrapText(true)
					.Text_Lambda([Mode] { return FText::FromString(Mode() ? Mode()->StartupError : FString()); }), FMargin(16, 10), 12.f)
			]
		]
		// Status chip: bottom right, above the playback bar (the kill feed owns the top right).
		+ SOverlay::Slot().HAlign(HAlign_Right).VAlign(VAlign_Bottom).Padding(FMargin(0, 0, 24, 186))
		[
			Glass(Status, FMargin(14, 8), 12.f)
		]
		// Shortcut card.
		+ SOverlay::Slot().HAlign(HAlign_Right).VAlign(VAlign_Center).Padding(FMargin(0, 0, 24, 60))
		[
			SNew(SBox).WidthOverride(330.f).Visibility(Show([this] { return Controller.IsValid() && Controller->IsHelpVisible(); }))
			[
				Glass(Help, FMargin(18, 14))
			]
		]
		// Playback bar.
		+ SOverlay::Slot().HAlign(HAlign_Fill).VAlign(VAlign_Bottom).Padding(FMargin(24, 0, 24, 20))
		[
			SNew(SC2UReplayTimeline).Controller(Controller)
		]
	];
}

void SC2UViewerPanel::Tick(const FGeometry& AllottedGeometry, const double InCurrentTime, const float InDeltaTime)
{
	SCompoundWidget::Tick(AllottedGeometry, InCurrentTime, InDeltaTime);
	const AC2UGameMode* Mode = GameMode();
	if (!Mode || !MapPicker)
	{
		return;
	}
	const TArray<FString>& AvailableMaps = Mode->GetAvailableMaps();
	// Find the installed maps once, in the background, so the picker is filled when opened.
	if (!bRequestedMaps && AvailableMaps.IsEmpty() && !Mode->IsImportBusy())
	{
		bRequestedMaps = true;
		const_cast<AC2UGameMode*>(Mode)->RefreshMaps();
	}
	bool bOptionsChanged = MapOptions.Num() != AvailableMaps.Num();
	for (int32 Index = 0; !bOptionsChanged && Index < AvailableMaps.Num(); ++Index)
	{
		bOptionsChanged = *MapOptions[Index] != AvailableMaps[Index];
	}
	if (bOptionsChanged)
	{
		MapPicker->ClearSelection();
		MapOptions.Reset(AvailableMaps.Num());
		for (const FString& Name : AvailableMaps)
		{
			MapOptions.Add(MakeShared<FString>(Name));
		}
		MapPicker->RefreshOptions();
	}
	// The combo is an action picker: clearing the selection lets the same map be retried.
	if (!Mode->IsImportBusy() && MapPicker->GetSelectedItem())
	{
		MapPicker->ClearSelection();
	}
}

AC2UGameMode* SC2UViewerPanel::GameMode() const
{
	UWorld* World = Controller.IsValid() ? Controller->GetWorld() : nullptr;
	return World ? World->GetAuthGameMode<AC2UGameMode>() : nullptr;
}

FReply SC2UViewerPanel::BrowseDemo()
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
		if (::GetOpenFileNameW(&Dialog))
		{
			Mode->ImportDemo(FString(Path.GetData()));
		}
	}
#endif
	return FReply::Handled();
}
