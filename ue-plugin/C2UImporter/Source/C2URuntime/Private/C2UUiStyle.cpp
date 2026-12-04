#include "C2UUiStyle.h"

#include "Brushes/SlateRoundedBoxBrush.h"
#include "Fonts/CompositeFont.h"
#include "HAL/PlatformMisc.h"
#include "Misc/Paths.h"
#include "Rendering/DrawElements.h"
#include "Rendering/SlateResourceHandle.h"
#include "Styling/CoreStyle.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SSlider.h"
#include "Widgets/Layout/SBackgroundBlur.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/SLeafWidget.h"
#include "Widgets/SOverlay.h"
#include "Widgets/Text/STextBlock.h"

namespace C2UUi
{
const FLinearColor Ink(0.93f, 0.95f, 0.97f);
const FLinearColor Muted(0.70f, 0.75f, 0.80f);
const FLinearColor Faint(0.47f, 0.52f, 0.57f);
const FLinearColor Accent(0.47f, 0.86f, 0.82f);
const FLinearColor Warm(0.96f, 0.76f, 0.42f);

namespace
{
const FVector2D TextShadowOffset(0.f, 1.f);
const FLinearColor TextShadow(0.f, 0.f, 0.f, 0.55f);

const FSlateRoundedBoxBrush& Brush(const FLinearColor& Color, float Radius)
{
	// Brushes must outlive the widgets; keep one per (colour, radius).
	static TMap<FString, TUniquePtr<FSlateRoundedBoxBrush>> Cache;
	const FString Key = Color.ToString() + FString::SanitizeFloat(Radius);
	TUniquePtr<FSlateRoundedBoxBrush>& Entry = Cache.FindOrAdd(Key);
	if (!Entry)
	{
		Entry = MakeUnique<FSlateRoundedBoxBrush>(Color, Radius);
	}
	return *Entry;
}

// A soft drop shadow drawn as a hollow rounded mesh around the panel (no outline).
class SSoftShadow final : public SLeafWidget
{
public:
	SLATE_BEGIN_ARGS(SSoftShadow) { _Visibility = EVisibility::HitTestInvisible; }
		SLATE_ARGUMENT(float, Radius)
	SLATE_END_ARGS()

	void Construct(const FArguments& Args) { Radius = Args._Radius; }

private:
	virtual FVector2D ComputeDesiredSize(float) const override { return FVector2D::ZeroVector; }

	virtual int32 OnPaint(const FPaintArgs&, const FGeometry& Geometry, const FSlateRect&,
		FSlateWindowElementList& DrawElements, int32 LayerId, const FWidgetStyle& Style, bool) const override
	{
		const FVector2f Size(Geometry.GetLocalSize());
		const float R = FMath::Min(Radius, 0.5f * FMath::Min(Size.X, Size.Y));
		if (R <= 0.f)
		{
			return LayerId;
		}
		constexpr int32 CornerSteps = 8;
		constexpr int32 RingSize = 4 * (CornerSteps + 1);
		constexpr float Alpha[] = { 0.30f, 0.17f, 0.075f, 0.022f, 0.f };
		constexpr int32 Rings = UE_ARRAY_COUNT(Alpha);
		const FVector2f Centers[] = { { R, R }, { Size.X - R, R }, { Size.X - R, Size.Y - R }, { R, Size.Y - R } };
		const FSlateRenderTransform& Transform = Geometry.GetAccumulatedRenderTransform();
		TArray<FSlateVertex> Vertices;
		TArray<SlateIndex> Indices;
		for (int32 Ring = 0; Ring < Rings; ++Ring)
		{
			const float Spread = static_cast<float>(Ring) / (Rings - 1);
			const FColor Color = FLinearColor(0.f, 0.f, 0.f, Alpha[Ring] * Style.GetColorAndOpacityTint().A).ToFColor(false);
			for (int32 Corner = 0; Corner < 4; ++Corner)
			{
				for (int32 Step = 0; Step <= CornerSteps; ++Step)
				{
					float Sin, Cos;
					FMath::SinCos(&Sin, &Cos, (Corner - 2.f + static_cast<float>(Step) / CornerSteps) * UE_HALF_PI);
					const FVector2f P = Centers[Corner] + FVector2f(Cos, Sin) * (R + 20.f * Spread) + FVector2f(0.f, 7.f * Spread);
					Vertices.Add(FSlateVertex::Make<ESlateVertexRounding::Disabled>(Transform, P, FVector4f(0, 0, 1, 1), FVector2f::ZeroVector, Color));
				}
			}
			if (Ring > 0)
			{
				for (int32 Point = 0; Point < RingSize; ++Point)
				{
					const int32 Next = (Point + 1) % RingSize;
					const SlateIndex In = (Ring - 1) * RingSize + Point, Out = Ring * RingSize + Point;
					const SlateIndex InNext = (Ring - 1) * RingSize + Next, OutNext = Ring * RingSize + Next;
					Indices.Append({ In, Out, InNext, InNext, Out, OutNext });
				}
			}
		}
		FSlateDrawElement::MakeCustomVerts(DrawElements, LayerId, FSlateResourceHandle(), Vertices, Indices, nullptr, 0, 0);
		return LayerId;
	}

	float Radius = 16.f;
};
}

FSlateFontInfo Font(int32 Size, EWeight Weight)
{
	static const TSharedRef<const FCompositeFont> Composite = []
	{
		const FString Windows = FPlatformMisc::GetEnvironmentVariable(TEXT("WINDIR")) / TEXT("Fonts");
		const FString Engine = FPaths::EngineContentDir() / TEXT("Slate/Fonts");
		TSharedRef<FCompositeFont> Result = MakeShared<FCompositeFont>();
		const FString Regular = Windows / TEXT("msyh.ttc");
		const FString Bold = Windows / TEXT("msyhbd.ttc");
		if (FPaths::FileExists(Regular))
		{
			// Face 1 of the YaHei collections is "Microsoft YaHei UI" (UI metrics).
			const auto AddFace = [&Result](const TCHAR* Name, const FString& File)
			{
				FTypefaceEntry& Entry = Result->DefaultTypeface.Fonts.Emplace_GetRef(FName(Name));
				Entry.Font = FFontData(File, EFontHinting::Default, EFontLoadingPolicy::LazyLoad, 1);
			};
			AddFace(TEXT("Regular"), Regular);
			AddFace(TEXT("Bold"), FPaths::FileExists(Bold) ? Bold : Regular);
		}
		else
		{
			Result->DefaultTypeface.AppendFont(TEXT("Regular"), Engine / TEXT("Roboto-Regular.ttf"), EFontHinting::Default, EFontLoadingPolicy::LazyLoad);
			Result->DefaultTypeface.AppendFont(TEXT("Bold"), Engine / TEXT("Roboto-Bold.ttf"), EFontHinting::Default, EFontLoadingPolicy::LazyLoad);
		}
		// Any glyph the main face lacks (CJK without YaHei, symbols) comes from here.
		Result->FallbackTypeface.Typeface.AppendFont(TEXT("Regular"), Engine / TEXT("DroidSansFallback.ttf"), EFontHinting::Default, EFontLoadingPolicy::LazyLoad);
		return Result;
	}();
	return FSlateFontInfo(Composite, Size, Weight == EWeight::Bold ? FName(TEXT("Bold")) : FName(TEXT("Regular")));
}

TSharedRef<SWidget> Glass(const TSharedRef<SWidget>& Content, const FMargin& Padding, float Radius)
{
	return SNew(SOverlay)
		+ SOverlay::Slot()[SNew(SSoftShadow).Radius(Radius)]
		+ SOverlay::Slot()
		[
			// Frosted glass: a strong blur of what is behind, a light cool tint (so the blurred
			// colours still show through) and a faint white sheen. No outline.
			SNew(SBackgroundBlur).Padding(FMargin(0)).bApplyAlphaToBlur(false)
			.BlurStrength(64.f).BlurRadius(TOptional<int32>(191)).CornerRadius(FVector4(Radius, Radius, Radius, Radius))
			.LowQualityFallbackBrush(&Brush(FLinearColor(0.05f, 0.065f, 0.085f, 0.86f), Radius))
			[
				SNew(SBorder).BorderImage(&Brush(FLinearColor(0.02f, 0.03f, 0.045f, 0.14f), Radius)).Padding(0)
				[
					// Milky frost: a clearly visible white haze over the blur.
					SNew(SBorder).BorderImage(&Brush(FLinearColor(0.85f, 0.9f, 1.f, 0.11f), Radius)).Padding(Padding)
					[
						Content
					]
				]
			]
		];
}

TSharedRef<SWidget> Label(const TAttribute<FText>& Text, int32 Size, const FLinearColor& Color, EWeight Weight)
{
	return SNew(STextBlock).Text(Text).Font(Font(Size, Weight)).ColorAndOpacity(Color)
		.ShadowOffset(TextShadowOffset).ShadowColorAndOpacity(TextShadow);
}

TSharedRef<SWidget> Label(const TCHAR* Text, int32 Size, const FLinearColor& Color, EWeight Weight)
{
	return Label(FText::FromString(Text), Size, Color, Weight);
}

TSharedRef<SWidget> Section(const TCHAR* Title)
{
	return SNew(SVerticalBox)
		+ SVerticalBox::Slot().AutoHeight().Padding(0, 14, 0, 6)[Label(Title, 10, Faint, EWeight::Bold)]
		+ SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 8)
		[
			SNew(SBox).HeightOverride(1.f)[SNew(SImage).Image(&Brush(FLinearColor(1.f, 1.f, 1.f, 0.07f), 0.f))]
		];
}

const FButtonStyle& ButtonStyle(bool bPrimary)
{
	static const FButtonStyle Plain = FButtonStyle()
		.SetNormal(Brush(FLinearColor(1.f, 1.f, 1.f, 0.07f), 9.f))
		.SetHovered(Brush(FLinearColor(1.f, 1.f, 1.f, 0.13f), 9.f))
		.SetPressed(Brush(FLinearColor(1.f, 1.f, 1.f, 0.04f), 9.f))
		.SetDisabled(Brush(FLinearColor(1.f, 1.f, 1.f, 0.03f), 9.f))
		.SetNormalPadding(FMargin(0)).SetPressedPadding(FMargin(0, 1, 0, 0))
		.SetNormalForeground(Ink).SetHoveredForeground(Ink).SetPressedForeground(Ink).SetDisabledForeground(Faint);
	static const FButtonStyle Primary = FButtonStyle(Plain)
		.SetNormal(Brush(FLinearColor(0.16f, 0.55f, 0.53f, 0.85f), 9.f))
		.SetHovered(Brush(FLinearColor(0.21f, 0.64f, 0.61f, 0.92f), 9.f))
		.SetPressed(Brush(FLinearColor(0.12f, 0.45f, 0.43f, 0.92f), 9.f));
	return bPrimary ? Primary : Plain;
}

const FComboButtonStyle& ComboStyle()
{
	static const FComboButtonStyle Style = FComboButtonStyle(FCoreStyle::Get().GetWidgetStyle<FComboButtonStyle>("ComboButton"))
		.SetButtonStyle(ButtonStyle())
		.SetMenuBorderBrush(Brush(FLinearColor(0.05f, 0.065f, 0.085f, 0.97f), 10.f))
		.SetMenuBorderPadding(FMargin(4))
		.SetContentPadding(FMargin(12, 7));
	return Style;
}

const FTableRowStyle& MenuRowStyle()
{
	static const FTableRowStyle Style = FTableRowStyle(FCoreStyle::Get().GetWidgetStyle<FTableRowStyle>("TableView.Row"))
		.SetEvenRowBackgroundBrush(Brush(FLinearColor::Transparent, 6.f))
		.SetOddRowBackgroundBrush(Brush(FLinearColor::Transparent, 6.f))
		.SetEvenRowBackgroundHoveredBrush(Brush(FLinearColor(1.f, 1.f, 1.f, 0.09f), 6.f))
		.SetOddRowBackgroundHoveredBrush(Brush(FLinearColor(1.f, 1.f, 1.f, 0.09f), 6.f))
		.SetActiveBrush(Brush(FLinearColor(0.16f, 0.55f, 0.53f, 0.6f), 6.f))
		.SetActiveHoveredBrush(Brush(FLinearColor(0.21f, 0.64f, 0.61f, 0.7f), 6.f))
		.SetInactiveBrush(Brush(FLinearColor(0.16f, 0.55f, 0.53f, 0.4f), 6.f))
		.SetInactiveHoveredBrush(Brush(FLinearColor(0.21f, 0.64f, 0.61f, 0.5f), 6.f))
		.SetTextColor(Ink).SetSelectedTextColor(Ink);
	return Style;
}

TSharedRef<SButton> Button(const TAttribute<FText>& Text, const FOnClicked& OnClick,
	const TAttribute<bool>& Enabled, bool bPrimary, const TAttribute<FText>& Tooltip)
{
	return SNew(SButton).ButtonStyle(&ButtonStyle(bPrimary)).ContentPadding(FMargin(14, 7))
		.HAlign(HAlign_Center).VAlign(VAlign_Center).IsEnabled(Enabled).IsFocusable(false)
		.ToolTipText(Tooltip).OnClicked(OnClick)
		[
			SNew(STextBlock).Text(Text).Font(Font(11, bPrimary ? EWeight::Bold : EWeight::Regular))
		];
}

TSharedRef<SButton> Button(const TCHAR* Text, const FOnClicked& OnClick, const TAttribute<bool>& Enabled, bool bPrimary, const TCHAR* Tooltip)
{
	return Button(FText::FromString(Text), OnClick, Enabled, bPrimary, Tooltip ? FText::FromString(Tooltip) : FText());
}

TSharedRef<SWidget> Switch(const TCHAR* Name, TFunction<bool()> Read, TFunction<void(bool)> Write,
	const TAttribute<bool>& Enabled, const TCHAR* Note)
{
	const FSlateBrush* On = &Brush(FLinearColor(0.20f, 0.66f, 0.63f), 10.f);
	const FSlateBrush* Off = &Brush(FLinearColor(1.f, 1.f, 1.f, 0.16f), 10.f);
	const FSlateBrush* Thumb = &Brush(FLinearColor::White, 8.f);
	TSharedRef<SVerticalBox> Text = SNew(SVerticalBox)
		+ SVerticalBox::Slot().AutoHeight()[Label(Name, 11, Ink)];
	if (Note)
	{
		Text->AddSlot().AutoHeight().Padding(0, 1, 0, 0)[Label(Note, 9, Faint)];
	}
	return SNew(SButton).ButtonStyle(&FCoreStyle::Get().GetWidgetStyle<FButtonStyle>("NoBorder")).ContentPadding(FMargin(0, 5))
		.IsEnabled(Enabled).IsFocusable(false)
		.OnClicked_Lambda([Read, Write] { Write(!Read()); return FReply::Handled(); })
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().FillWidth(1.f).VAlign(VAlign_Center)[Text]
			+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
			[
				SNew(SBox).WidthOverride(38).HeightOverride(20)
				[
					SNew(SOverlay)
					+ SOverlay::Slot()[SNew(SImage).Image_Lambda([Read, On, Off] { return Read() ? On : Off; })]
					+ SOverlay::Slot().HAlign(HAlign_Left).VAlign(VAlign_Center).Padding(3, 0)
					[
						SNew(SImage).Image(Thumb).DesiredSizeOverride(FVector2D(14, 14))
						.RenderTransform_Lambda([Read] { return FSlateRenderTransform(FVector2D(Read() ? 18.f : 0.f, 0.f)); })
					]
				]
			]
		];
}

TSharedRef<SSlider> Slider(const TAttribute<float>& Value, const FOnFloatValueChanged& Change, const TAttribute<bool>& Enabled)
{
	static const FSliderStyle Style = FSliderStyle()
		.SetNormalBarImage(Brush(FLinearColor::White, 2.f)).SetHoveredBarImage(Brush(FLinearColor::White, 2.f))
		.SetDisabledBarImage(Brush(FLinearColor(1.f, 1.f, 1.f, 0.4f), 2.f))
		.SetNormalThumbImage(FSlateRoundedBoxBrush(FLinearColor::White, 7.f, FVector2f(14, 14)))
		.SetHoveredThumbImage(FSlateRoundedBoxBrush(FLinearColor::White, 8.f, FVector2f(16, 16)))
		.SetDisabledThumbImage(FSlateRoundedBoxBrush(FLinearColor(1.f, 1.f, 1.f, 0.4f), 7.f, FVector2f(14, 14)))
		.SetBarThickness(4.f);
	return SNew(SSlider).Style(&Style).SliderBarColor(FLinearColor(1.f, 1.f, 1.f, 0.18f)).SliderHandleColor(Accent)
		.IsFocusable(false).IsEnabled(Enabled).Value(Value).OnValueChanged(Change);
}

FText Clock(double Hours)
{
	const int32 Minutes = (FMath::RoundToInt32(Hours * 60.0) % 1440 + 1440) % 1440;
	return FText::FromString(FString::Printf(TEXT("%02d:%02d"), Minutes / 60, Minutes % 60));
}

FString Duration(double Seconds)
{
	const int32 Whole = FMath::FloorToInt32(FMath::Max(0.0, Seconds));
	return FString::Printf(TEXT("%02d:%02d"), Whole / 60, Whole % 60);
}
}
