#pragma once

#include "Templates/Function.h"
#include "Widgets/SLeafWidget.h"

struct ImGuiContext;

// The draw callback runs between ImGui::NewFrame() and ImGui::Render().
class SC2UImGuiSurface final : public SLeafWidget
{
public:
	SLATE_BEGIN_ARGS(SC2UImGuiSurface)
		: _Interactive(true)
	{
	}
		SLATE_ARGUMENT(TFunction<void()>, OnDraw)
		SLATE_ATTRIBUTE(bool, Interactive)
	SLATE_END_ARGS()

	SC2UImGuiSurface();
	~SC2UImGuiSurface() override;
	void Construct(const FArguments& InArgs);

private:
	virtual FVector2D ComputeDesiredSize(float) const override { return FVector2D::ZeroVector; }
	virtual bool ComputeVolatility() const override { return true; }
	virtual void Tick(const FGeometry& Geometry, double CurrentTime, float DeltaTime) override;
	virtual int32 OnPaint(const FPaintArgs& Args, const FGeometry& Geometry, const FSlateRect& CullingRect,
		FSlateWindowElementList& Elements, int32 LayerId, const FWidgetStyle& Style, bool bParentEnabled) const override;

	virtual bool SupportsKeyboardFocus() const override;
	virtual FReply OnFocusReceived(const FGeometry& Geometry, const FFocusEvent& Event) override;
	virtual void OnFocusLost(const FFocusEvent& Event) override;
	virtual FReply OnKeyDown(const FGeometry& Geometry, const FKeyEvent& Event) override;
	virtual FReply OnKeyUp(const FGeometry& Geometry, const FKeyEvent& Event) override;
	virtual FReply OnKeyChar(const FGeometry& Geometry, const FCharacterEvent& Event) override;
	virtual void OnMouseEnter(const FGeometry& Geometry, const FPointerEvent& Event) override;
	virtual void OnMouseLeave(const FPointerEvent& Event) override;
	virtual FReply OnMouseMove(const FGeometry& Geometry, const FPointerEvent& Event) override;
	virtual FReply OnMouseButtonDown(const FGeometry& Geometry, const FPointerEvent& Event) override;
	virtual FReply OnMouseButtonUp(const FGeometry& Geometry, const FPointerEvent& Event) override;
	virtual FReply OnMouseButtonDoubleClick(const FGeometry& Geometry, const FPointerEvent& Event) override;
	virtual FReply OnMouseWheel(const FGeometry& Geometry, const FPointerEvent& Event) override;
	virtual void OnMouseCaptureLost(const FCaptureLostEvent& Event) override;

	bool AcceptsInput() const;
	bool WantsPointerAt(const FVector2f& Position) const;
	FReply HandleKey(const FKeyEvent& Event, bool bDown);
	void ReleaseMouseButtons();

	struct FFontAtlas;
	TUniquePtr<FFontAtlas> FontAtlas;
	ImGuiContext* Context = nullptr;
	TFunction<void()> Draw;
	TAttribute<bool> Interactive;
	uint8 PressedMouseButtons = 0;
	bool bWasInteractive = true;
};
