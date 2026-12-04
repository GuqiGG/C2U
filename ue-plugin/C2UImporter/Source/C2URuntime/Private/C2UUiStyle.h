// Shared look of the viewer UI: frosted panels, Chinese-capable fonts and the small set of
// controls the panels use. Asset-free (Slate only), so the packaged renderer needs no UMG.

#pragma once

#include "CoreMinimal.h"
#include "Fonts/SlateFontInfo.h"
#include "Styling/SlateTypes.h"
#include "Widgets/SWidget.h"

class SButton;
class SSlider;

namespace C2UUi
{
	enum class EWeight : uint8 { Regular, Bold };

	// Microsoft YaHei UI from the user's Windows (no font is shipped), the engine's
	// DroidSansFallback otherwise. Both cover Chinese and Latin text.
	FSlateFontInfo Font(int32 Size, EWeight Weight = EWeight::Regular);

	// Palette.
	extern const FLinearColor Ink;      // primary text
	extern const FLinearColor Muted;    // secondary text
	extern const FLinearColor Faint;    // captions, disabled
	extern const FLinearColor Accent;   // values, active state
	extern const FLinearColor Warm;     // clip end marker, warnings

	// Frosted glass: background blur + tint, soft shadow, no outline.
	TSharedRef<SWidget> Glass(const TSharedRef<SWidget>& Content, const FMargin& Padding = FMargin(18, 16), float Radius = 16.f);

	TSharedRef<SWidget> Label(const TAttribute<FText>& Text, int32 Size = 11, const FLinearColor& Color = Ink, EWeight Weight = EWeight::Regular);
	TSharedRef<SWidget> Label(const TCHAR* Text, int32 Size = 11, const FLinearColor& Color = Ink, EWeight Weight = EWeight::Regular);

	// Small uppercase-style section caption with a hairline under it.
	TSharedRef<SWidget> Section(const TCHAR* Title);

	// Soft rounded button. bPrimary uses the accent fill.
	TSharedRef<SButton> Button(const TAttribute<FText>& Text, const FOnClicked& OnClick,
		const TAttribute<bool>& Enabled = true, bool bPrimary = false, const TAttribute<FText>& Tooltip = FText());
	TSharedRef<SButton> Button(const TCHAR* Text, const FOnClicked& OnClick,
		const TAttribute<bool>& Enabled = true, bool bPrimary = false, const TCHAR* Tooltip = nullptr);

	// Toggle row: name (and optional note) on the left, a pill switch on the right.
	TSharedRef<SWidget> Switch(const TCHAR* Name, TFunction<bool()> Read, TFunction<void(bool)> Write,
		const TAttribute<bool>& Enabled = true, const TCHAR* Note = nullptr);

	TSharedRef<SSlider> Slider(const TAttribute<float>& Value, const FOnFloatValueChanged& Change, const TAttribute<bool>& Enabled = true);

	const FButtonStyle& ButtonStyle(bool bPrimary = false);
	const FComboButtonStyle& ComboStyle();
	const FTableRowStyle& MenuRowStyle();

	FText Clock(double Hours);
	FString Duration(double Seconds);
}
