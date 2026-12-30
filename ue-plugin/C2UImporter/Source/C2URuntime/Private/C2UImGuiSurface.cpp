#include "C2UImGuiSurface.h"

#include "Engine/Texture2D.h"
#include "Framework/Application/SlateApplication.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMisc.h"
#include "Input/Reply.h"
#include "Layout/Clipping.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Rendering/DrawElements.h"
#include "Rendering/SlateRenderer.h"
#include "Styling/WidgetStyle.h"
#include "TextureResource.h"
#include "UObject/StrongObjectPtr.h"

THIRD_PARTY_INCLUDES_START
#include "imgui.h"
#include "imgui_internal.h"
THIRD_PARTY_INCLUDES_END

namespace
{
class FC2UImGuiContextScope
{
public:
	explicit FC2UImGuiContextScope(ImGuiContext* Context)
		: Previous(ImGui::GetCurrentContext())
	{
		ImGui::SetCurrentContext(Context);
	}

	~FC2UImGuiContextScope()
	{
		ImGui::SetCurrentContext(Previous);
	}

private:
	ImGuiContext* Previous;
};

constexpr ImTextureID FontTextureId = 1;

void C2ULoadImGuiFont(ImFontAtlas& Atlas)
{
	const FString EngineFont = FPaths::EngineContentDir() / TEXT("Slate/Fonts/DroidSansFallback.ttf");
#if PLATFORM_WINDOWS
	const FString WindowsFonts = FPlatformMisc::GetEnvironmentVariable(TEXT("WINDIR")) / TEXT("Fonts");
	const FString FontPaths[] = { WindowsFonts / TEXT("msyh.ttc"), EngineFont };
#else
	const FString FontPaths[] = { EngineFont };
#endif
	for (const FString& Path : FontPaths)
	{
		TArray<uint8> FontBytes;
		if (!FFileHelper::LoadFileToArray(FontBytes, *Path, FILEREAD_Silent) || FontBytes.IsEmpty())
		{
			continue;
		}

		// Load through UE so Windows paths can contain Unicode. ImGui owns the copy.
		void* Data = ImGui::MemAlloc(FontBytes.Num());
		FMemory::Memcpy(Data, FontBytes.GetData(), FontBytes.Num());
		if (Atlas.AddFontFromMemoryTTF(Data, FontBytes.Num(), 18.0f, nullptr,
			Atlas.GetGlyphRangesChineseFull()) && Atlas.Build())
		{
			return;
		}
		Atlas.Clear();
	}
	Atlas.AddFontDefault();
}

void C2UQueueImGuiModifiers(ImGuiIO& IO, const FInputEvent& Event)
{
	IO.AddKeyEvent(ImGuiMod_Ctrl, Event.IsControlDown());
	IO.AddKeyEvent(ImGuiMod_Shift, Event.IsShiftDown());
	IO.AddKeyEvent(ImGuiMod_Alt, Event.IsAltDown());
	IO.AddKeyEvent(ImGuiMod_Super, Event.IsCommandDown());
}

FVector2f C2UQueueImGuiMousePosition(ImGuiIO& IO, const FGeometry& Geometry, const FPointerEvent& Event)
{
	const FVector2f Position = Geometry.AbsoluteToLocal(Event.GetScreenSpacePosition());
	IO.AddMousePosEvent(Position.X, Position.Y);
	return Position;
}

int32 C2UImGuiMouseButton(const FKey& Key)
{
	const FKey* const MouseKeys[] = {
		&EKeys::LeftMouseButton, &EKeys::RightMouseButton, &EKeys::MiddleMouseButton,
		&EKeys::ThumbMouseButton, &EKeys::ThumbMouseButton2
	};
	for (int32 Index = 0; Index < UE_ARRAY_COUNT(MouseKeys); ++Index)
	{
		if (Key == *MouseKeys[Index])
		{
			return Index;
		}
	}
	return INDEX_NONE;
}

ImGuiKey C2UImGuiKey(const FKey& Key)
{
	static const TMap<FKey, ImGuiKey> Keys = {
		{ EKeys::Tab, ImGuiKey_Tab }, { EKeys::Left, ImGuiKey_LeftArrow }, { EKeys::Right, ImGuiKey_RightArrow },
		{ EKeys::Up, ImGuiKey_UpArrow }, { EKeys::Down, ImGuiKey_DownArrow }, { EKeys::PageUp, ImGuiKey_PageUp },
		{ EKeys::PageDown, ImGuiKey_PageDown }, { EKeys::Home, ImGuiKey_Home }, { EKeys::End, ImGuiKey_End },
		{ EKeys::Insert, ImGuiKey_Insert }, { EKeys::Delete, ImGuiKey_Delete }, { EKeys::BackSpace, ImGuiKey_Backspace },
		{ EKeys::SpaceBar, ImGuiKey_Space }, { EKeys::Enter, ImGuiKey_Enter }, { EKeys::Escape, ImGuiKey_Escape },
		{ EKeys::LeftControl, ImGuiKey_LeftCtrl }, { EKeys::RightControl, ImGuiKey_RightCtrl },
		{ EKeys::LeftShift, ImGuiKey_LeftShift }, { EKeys::RightShift, ImGuiKey_RightShift },
		{ EKeys::LeftAlt, ImGuiKey_LeftAlt }, { EKeys::RightAlt, ImGuiKey_RightAlt },
		{ EKeys::LeftCommand, ImGuiKey_LeftSuper }, { EKeys::RightCommand, ImGuiKey_RightSuper },
		{ EKeys::Zero, ImGuiKey_0 }, { EKeys::One, ImGuiKey_1 }, { EKeys::Two, ImGuiKey_2 },
		{ EKeys::Three, ImGuiKey_3 }, { EKeys::Four, ImGuiKey_4 }, { EKeys::Five, ImGuiKey_5 },
		{ EKeys::Six, ImGuiKey_6 }, { EKeys::Seven, ImGuiKey_7 }, { EKeys::Eight, ImGuiKey_8 }, { EKeys::Nine, ImGuiKey_9 },
		{ EKeys::A, ImGuiKey_A }, { EKeys::B, ImGuiKey_B }, { EKeys::C, ImGuiKey_C }, { EKeys::D, ImGuiKey_D },
		{ EKeys::E, ImGuiKey_E }, { EKeys::F, ImGuiKey_F }, { EKeys::G, ImGuiKey_G }, { EKeys::H, ImGuiKey_H },
		{ EKeys::I, ImGuiKey_I }, { EKeys::J, ImGuiKey_J }, { EKeys::K, ImGuiKey_K }, { EKeys::L, ImGuiKey_L },
		{ EKeys::M, ImGuiKey_M }, { EKeys::N, ImGuiKey_N }, { EKeys::O, ImGuiKey_O }, { EKeys::P, ImGuiKey_P },
		{ EKeys::Q, ImGuiKey_Q }, { EKeys::R, ImGuiKey_R }, { EKeys::S, ImGuiKey_S }, { EKeys::T, ImGuiKey_T },
		{ EKeys::U, ImGuiKey_U }, { EKeys::V, ImGuiKey_V }, { EKeys::W, ImGuiKey_W }, { EKeys::X, ImGuiKey_X },
		{ EKeys::Y, ImGuiKey_Y }, { EKeys::Z, ImGuiKey_Z },
		{ EKeys::F1, ImGuiKey_F1 }, { EKeys::F2, ImGuiKey_F2 }, { EKeys::F3, ImGuiKey_F3 }, { EKeys::F4, ImGuiKey_F4 },
		{ EKeys::F5, ImGuiKey_F5 }, { EKeys::F6, ImGuiKey_F6 }, { EKeys::F7, ImGuiKey_F7 }, { EKeys::F8, ImGuiKey_F8 },
		{ EKeys::F9, ImGuiKey_F9 }, { EKeys::F10, ImGuiKey_F10 }, { EKeys::F11, ImGuiKey_F11 }, { EKeys::F12, ImGuiKey_F12 },
		{ EKeys::Apostrophe, ImGuiKey_Apostrophe }, { EKeys::Comma, ImGuiKey_Comma }, { EKeys::Hyphen, ImGuiKey_Minus },
		{ EKeys::Period, ImGuiKey_Period }, { EKeys::Slash, ImGuiKey_Slash }, { EKeys::Semicolon, ImGuiKey_Semicolon },
		{ EKeys::Equals, ImGuiKey_Equal }, { EKeys::LeftBracket, ImGuiKey_LeftBracket },
		{ EKeys::RightBracket, ImGuiKey_RightBracket }, { EKeys::Backslash, ImGuiKey_Backslash }, { EKeys::Tilde, ImGuiKey_GraveAccent },
		{ EKeys::CapsLock, ImGuiKey_CapsLock }, { EKeys::ScrollLock, ImGuiKey_ScrollLock },
		{ EKeys::NumLock, ImGuiKey_NumLock }, { EKeys::Pause, ImGuiKey_Pause },
		{ EKeys::NumPadZero, ImGuiKey_Keypad0 }, { EKeys::NumPadOne, ImGuiKey_Keypad1 }, { EKeys::NumPadTwo, ImGuiKey_Keypad2 },
		{ EKeys::NumPadThree, ImGuiKey_Keypad3 }, { EKeys::NumPadFour, ImGuiKey_Keypad4 }, { EKeys::NumPadFive, ImGuiKey_Keypad5 },
		{ EKeys::NumPadSix, ImGuiKey_Keypad6 }, { EKeys::NumPadSeven, ImGuiKey_Keypad7 }, { EKeys::NumPadEight, ImGuiKey_Keypad8 },
		{ EKeys::NumPadNine, ImGuiKey_Keypad9 }, { EKeys::Decimal, ImGuiKey_KeypadDecimal }, { EKeys::Divide, ImGuiKey_KeypadDivide },
		{ EKeys::Multiply, ImGuiKey_KeypadMultiply }, { EKeys::Subtract, ImGuiKey_KeypadSubtract }, { EKeys::Add, ImGuiKey_KeypadAdd }
	};
	return Keys.FindRef(Key);
}
}

struct SC2UImGuiSurface::FFontAtlas
{
	TStrongObjectPtr<UTexture2D> Texture;
	FSlateBrush Brush;
};

SC2UImGuiSurface::SC2UImGuiSurface() = default;

SC2UImGuiSurface::~SC2UImGuiSurface()
{
	if (Context)
	{
		ImGui::DestroyContext(Context);
	}
}

void SC2UImGuiSurface::Construct(const FArguments& InArgs)
{
	Draw = InArgs._OnDraw;
	Interactive = InArgs._Interactive;
	SetCanTick(true);

	FC2UImGuiContextScope RestoreContext(ImGui::GetCurrentContext());
	IMGUI_CHECKVERSION();
	Context = ImGui::CreateContext();
	ImGui::SetCurrentContext(Context);
	ImGuiIO& IO = ImGui::GetIO();
	IO.IniFilename = nullptr;
	IO.LogFilename = nullptr;
	IO.BackendPlatformName = "C2U Slate";
	IO.BackendRendererName = "C2U Slate CustomVerts";
	IO.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset;
	IO.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
	IO.ConfigNavCaptureKeyboard = false;

	C2ULoadImGuiFont(*IO.Fonts);
	unsigned char* Pixels = nullptr;
	int Width = 0;
	int Height = 0;
	IO.Fonts->GetTexDataAsRGBA32(&Pixels, &Width, &Height);
	if (Pixels)
	{
		// The regular ImGui atlas is white with coverage in alpha, so BGRA and RGBA match.
		const TConstArrayView64<uint8> Image(Pixels, static_cast<int64>(Width) * Height * 4);
		if (UTexture2D* Texture = UTexture2D::CreateTransient(Width, Height, PF_B8G8R8A8))
		{
			FTexture2DMipMap& Mip = Texture->GetPlatformData()->Mips[0];
			void* Dest = Mip.BulkData.Lock(LOCK_READ_WRITE);
			FMemory::Memcpy(Dest, Image.GetData(), Image.Num());
			Mip.BulkData.Unlock();
			Texture->NeverStream = true;
			Texture->SRGB = false;
			Texture->Filter = TF_Bilinear;
			Texture->AddressX = TA_Clamp;
			Texture->AddressY = TA_Clamp;
			Texture->UpdateResource();

			FontAtlas = MakeUnique<FFontAtlas>();
			FontAtlas->Texture.Reset(Texture);
			FontAtlas->Brush.ImageType = ESlateBrushImageType::FullColor;
			FontAtlas->Brush.SetResourceObject(Texture);
			FontAtlas->Brush.SetImageSize(FVector2f(Width, Height));
			IO.Fonts->SetTexID(FontTextureId);
			IO.Fonts->ClearTexData();
		}
	}
}

void SC2UImGuiSurface::Tick(const FGeometry& Geometry, double CurrentTime, float DeltaTime)
{
	if (!FontAtlas || !Draw)
	{
		return;
	}

	FC2UImGuiContextScope Scope(Context);
	ImGuiIO& IO = ImGui::GetIO();
	const bool bInteractive = AcceptsInput();
	if (bInteractive != bWasInteractive)
	{
		bWasInteractive = bInteractive;
		constexpr ImGuiConfigFlags DisabledInputs = ImGuiConfigFlags_NoMouse | ImGuiConfigFlags_NoKeyboard;
		if (bInteractive)
		{
			IO.ConfigFlags &= ~DisabledInputs;
			IO.AddFocusEvent(true);
			if (IsHovered() && FSlateApplication::IsInitialized())
			{
				const FVector2f Position = Geometry.AbsoluteToLocal(FSlateApplication::Get().GetCursorPos());
				IO.AddMousePosEvent(Position.X, Position.Y);
			}
		}
		else
		{
			IO.ClearEventsQueue();
			PressedMouseButtons = 0;
			IO.ConfigFlags |= DisabledInputs;
			IO.AddFocusEvent(false);
		}
	}

	const FVector2f Size = Geometry.GetLocalSize();
	IO.DisplaySize = ImVec2(Size.X, Size.Y);
	IO.DeltaTime = FMath::Max(DeltaTime, UE_SMALL_NUMBER);
	ImGui::NewFrame();
	Draw();
	ImGui::Render();
	static bool bReportedDraw = false;
	const ImDrawData* Data = ImGui::GetDrawData();
	if (!bReportedDraw && Data && Data->TotalVtxCount > 0)
	{
		bReportedDraw = true;
		UE_LOG(LogTemp, Display, TEXT("C2U ImGui: %.0fx%.0f, %d vertices"), Size.X, Size.Y, Data->TotalVtxCount);
	}
}

int32 SC2UImGuiSurface::OnPaint(const FPaintArgs& Args, const FGeometry& Geometry, const FSlateRect& CullingRect,
	FSlateWindowElementList& Elements, int32 LayerId, const FWidgetStyle& Style, bool bParentEnabled) const
{
	if (!FontAtlas || !FSlateApplication::IsInitialized())
	{
		return LayerId;
	}

	FC2UImGuiContextScope Scope(Context);
	const ImDrawData* Data = ImGui::GetDrawData();
	FSlateRenderer* Renderer = FSlateApplication::Get().GetRenderer();
	if (!Data || !Renderer)
	{
		return LayerId;
	}
	const FSlateResourceHandle FontResource = Renderer->GetResourceHandle(FontAtlas->Brush);
	if (!FontResource.IsValid())
	{
		return LayerId;
	}

	const FSlateRenderTransform& Transform = Geometry.GetAccumulatedRenderTransform();
	const float Opacity = FMath::Clamp(Style.GetColorAndOpacityTint().A, 0.0f, 1.0f);
	TArray<FSlateVertex> Vertices;
	TArray<SlateIndex> Indices;
	int32 NextLayer = LayerId;
	for (const ImDrawList* List : Data->CmdLists)
	{
		for (const ImDrawCmd& Command : List->CmdBuffer)
		{
			if (Command.UserCallback)
			{
				if (Command.UserCallback != ImDrawCallback_ResetRenderState)
				{
					Command.UserCallback(List, &Command);
				}
				continue;
			}
			if (Command.ElemCount == 0 || Command.GetTexID() != FontTextureId)
			{
				continue;
			}

			const FVector2f Min(FMath::Max(0.0f, Command.ClipRect.x - Data->DisplayPos.x),
				FMath::Max(0.0f, Command.ClipRect.y - Data->DisplayPos.y));
			const FVector2f Max(FMath::Min(Data->DisplaySize.x, Command.ClipRect.z - Data->DisplayPos.x),
				FMath::Min(Data->DisplaySize.y, Command.ClipRect.w - Data->DisplayPos.y));
			if (Min.X >= Max.X || Min.Y >= Max.Y)
			{
				continue;
			}

			// Rebase each command to its referenced vertex span, including ImGui's 64K rollover.
			const ImDrawIdx* SourceIndices = List->IdxBuffer.Data + Command.IdxOffset;
			ImDrawIdx FirstVertex = SourceIndices[0];
			ImDrawIdx LastVertex = SourceIndices[0];
			for (unsigned int Index = 1; Index < Command.ElemCount; ++Index)
			{
				FirstVertex = FMath::Min(FirstVertex, SourceIndices[Index]);
				LastVertex = FMath::Max(LastVertex, SourceIndices[Index]);
			}
			Vertices.Reset(static_cast<int32>(LastVertex) - FirstVertex + 1);
			for (unsigned int Index = FirstVertex; Index <= LastVertex; ++Index)
			{
				const ImDrawVert& Vertex = List->VtxBuffer[Command.VtxOffset + Index];
				const FColor Color(
					static_cast<uint8>((Vertex.col >> IM_COL32_R_SHIFT) & 0xff),
					static_cast<uint8>((Vertex.col >> IM_COL32_G_SHIFT) & 0xff),
					static_cast<uint8>((Vertex.col >> IM_COL32_B_SHIFT) & 0xff),
					static_cast<uint8>(FMath::RoundToInt(((Vertex.col >> IM_COL32_A_SHIFT) & 0xff) * Opacity)));
				FSlateVertex SlateVertex = FSlateVertex::Make(Transform,
					FVector2f(Vertex.pos.x - Data->DisplayPos.x, Vertex.pos.y - Data->DisplayPos.y),
					FVector2f(Vertex.uv.x, Vertex.uv.y), Color, FColor::Transparent);
				SlateVertex.MaterialTexCoords = FVector2f::ZeroVector;
				SlateVertex.PixelSize[0] = 0;
				SlateVertex.PixelSize[1] = 0;
				Vertices.Add(SlateVertex);
			}
			Indices.Reset(Command.ElemCount);
			for (unsigned int Index = 0; Index < Command.ElemCount; ++Index)
			{
				Indices.Add(static_cast<SlateIndex>(SourceIndices[Index] - FirstVertex));
			}

			const FGeometry Clip = Geometry.MakeChild(Max - Min, FSlateLayoutTransform(Min));
			Elements.PushClip(FSlateClippingZone(Clip));
			FSlateDrawElement::MakeCustomVerts(Elements, NextLayer++, FontResource, Vertices, Indices,
				nullptr, 0, 0, ESlateDrawEffect::None);
			Elements.PopClip();
		}
	}
	return FMath::Max(LayerId, NextLayer - 1);
}

bool SC2UImGuiSurface::AcceptsInput() const
{
	return FontAtlas && IsEnabled() && Interactive.Get();
}

bool SC2UImGuiSurface::SupportsKeyboardFocus() const
{
	return AcceptsInput();
}

bool SC2UImGuiSurface::WantsPointerAt(const FVector2f& Position) const
{
	// A popup also needs clicks outside it, so it can close them out before the game receives them.
	if (PressedMouseButtons || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel))
	{
		return true;
	}

	const ImVec2 Point(Position.X, Position.Y);
	for (const ImGuiWindow* Window : Context->Windows)
	{
		if (Window->Active && !Window->Hidden && !(Window->Flags & ImGuiWindowFlags_NoMouseInputs) &&
			Window->OuterRectClipped.Contains(Point))
		{
			return true;
		}
	}
	return false;
}

FReply SC2UImGuiSurface::OnFocusReceived(const FGeometry& Geometry, const FFocusEvent& Event)
{
	if (!AcceptsInput())
	{
		return FReply::Unhandled();
	}
	FC2UImGuiContextScope Scope(Context);
	ImGui::GetIO().AddFocusEvent(true);
	return FReply::Handled();
}

void SC2UImGuiSurface::OnFocusLost(const FFocusEvent& Event)
{
	FC2UImGuiContextScope Scope(Context);
	ImGui::GetIO().AddFocusEvent(false);
	ReleaseMouseButtons();
}

FReply SC2UImGuiSurface::HandleKey(const FKeyEvent& Event, bool bDown)
{
	if (!AcceptsInput())
	{
		return FReply::Unhandled();
	}

	FC2UImGuiContextScope Scope(Context);
	ImGuiIO& IO = ImGui::GetIO();
	C2UQueueImGuiModifiers(IO, Event);
	const ImGuiKey Key = C2UImGuiKey(Event.GetKey());
	if (Key == ImGuiKey_None)
	{
		return FReply::Unhandled();
	}
	IO.AddKeyEvent(Key, bDown);
	return IO.WantCaptureKeyboard ? FReply::Handled() : FReply::Unhandled();
}

FReply SC2UImGuiSurface::OnKeyDown(const FGeometry& Geometry, const FKeyEvent& Event)
{
	return HandleKey(Event, true);
}

FReply SC2UImGuiSurface::OnKeyUp(const FGeometry& Geometry, const FKeyEvent& Event)
{
	return HandleKey(Event, false);
}

FReply SC2UImGuiSurface::OnKeyChar(const FGeometry& Geometry, const FCharacterEvent& Event)
{
	if (!AcceptsInput())
	{
		return FReply::Unhandled();
	}
	FC2UImGuiContextScope Scope(Context);
	ImGuiIO& IO = ImGui::GetIO();
	if (!IO.WantTextInput)
	{
		return FReply::Unhandled();
	}
	if constexpr (sizeof(TCHAR) == 2)
	{
		IO.AddInputCharacterUTF16(static_cast<ImWchar16>(Event.GetCharacter()));
	}
	else
	{
		IO.AddInputCharacter(static_cast<unsigned int>(Event.GetCharacter()));
	}
	return FReply::Handled();
}

void SC2UImGuiSurface::OnMouseEnter(const FGeometry& Geometry, const FPointerEvent& Event)
{
	SLeafWidget::OnMouseEnter(Geometry, Event);
	if (AcceptsInput())
	{
		FC2UImGuiContextScope Scope(Context);
		C2UQueueImGuiMousePosition(ImGui::GetIO(), Geometry, Event);
	}
}

void SC2UImGuiSurface::OnMouseLeave(const FPointerEvent& Event)
{
	SLeafWidget::OnMouseLeave(Event);
	if (!PressedMouseButtons && Context)
	{
		FC2UImGuiContextScope Scope(Context);
		ImGui::GetIO().AddMousePosEvent(-FLT_MAX, -FLT_MAX);
	}
}

FReply SC2UImGuiSurface::OnMouseMove(const FGeometry& Geometry, const FPointerEvent& Event)
{
	if (!AcceptsInput())
	{
		return FReply::Unhandled();
	}
	FC2UImGuiContextScope Scope(Context);
	const FVector2f Position = C2UQueueImGuiMousePosition(ImGui::GetIO(), Geometry, Event);
	return WantsPointerAt(Position) ? FReply::Handled() : FReply::Unhandled();
}

FReply SC2UImGuiSurface::OnMouseButtonDown(const FGeometry& Geometry, const FPointerEvent& Event)
{
	if (!AcceptsInput())
	{
		return FReply::Unhandled();
	}
	FC2UImGuiContextScope Scope(Context);
	ImGuiIO& IO = ImGui::GetIO();
	const FVector2f Position = C2UQueueImGuiMousePosition(IO, Geometry, Event);
	const int32 Button = C2UImGuiMouseButton(Event.GetEffectingButton());
	if (Button == INDEX_NONE || !WantsPointerAt(Position))
	{
		return FReply::Unhandled();
	}

	C2UQueueImGuiModifiers(IO, Event);
	IO.AddMouseButtonEvent(Button, true);
	PressedMouseButtons |= 1 << Button;
	return FReply::Handled().CaptureMouse(AsShared()).SetUserFocus(AsShared(), EFocusCause::Mouse);
}

FReply SC2UImGuiSurface::OnMouseButtonDoubleClick(const FGeometry& Geometry, const FPointerEvent& Event)
{
	return OnMouseButtonDown(Geometry, Event);
}

FReply SC2UImGuiSurface::OnMouseButtonUp(const FGeometry& Geometry, const FPointerEvent& Event)
{
	const int32 Button = C2UImGuiMouseButton(Event.GetEffectingButton());
	if (Button == INDEX_NONE || !(PressedMouseButtons & (1 << Button)))
	{
		return !AcceptsInput() && HasMouseCapture()
			? FReply::Handled().ReleaseMouseCapture() : FReply::Unhandled();
	}

	FC2UImGuiContextScope Scope(Context);
	ImGuiIO& IO = ImGui::GetIO();
	C2UQueueImGuiMousePosition(IO, Geometry, Event);
	C2UQueueImGuiModifiers(IO, Event);
	IO.AddMouseButtonEvent(Button, false);
	PressedMouseButtons &= ~(1 << Button);
	return PressedMouseButtons ? FReply::Handled() : FReply::Handled().ReleaseMouseCapture();
}

FReply SC2UImGuiSurface::OnMouseWheel(const FGeometry& Geometry, const FPointerEvent& Event)
{
	if (!AcceptsInput())
	{
		return FReply::Unhandled();
	}
	FC2UImGuiContextScope Scope(Context);
	ImGuiIO& IO = ImGui::GetIO();
	const FVector2f Position = C2UQueueImGuiMousePosition(IO, Geometry, Event);
	if (!WantsPointerAt(Position))
	{
		return FReply::Unhandled();
	}
	C2UQueueImGuiModifiers(IO, Event);
	IO.AddMouseWheelEvent(0.0f, Event.GetWheelDelta());
	return FReply::Handled();
}

void SC2UImGuiSurface::OnMouseCaptureLost(const FCaptureLostEvent& Event)
{
	ReleaseMouseButtons();
}

void SC2UImGuiSurface::ReleaseMouseButtons()
{
	if (PressedMouseButtons && Context)
	{
		FC2UImGuiContextScope Scope(Context);
		ImGuiIO& IO = ImGui::GetIO();
		for (int32 Button = 0; Button < ImGuiMouseButton_COUNT; ++Button)
		{
			if (PressedMouseButtons & (1 << Button))
			{
				IO.AddMouseButtonEvent(Button, false);
			}
		}
		PressedMouseButtons = 0;
	}
}
