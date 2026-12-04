#include "C2UViewerHUD.h"

#include "C2UHudAssets.h"
#include "C2UGameMode.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "C2UPlayerController.h"
#include "C2UPlayerProxy.h"
#include "C2UReplayActor.h"
#include "C2UUiStyle.h"
#include "CanvasItem.h"
#include "Brushes/SlateImageBrush.h"
#include "Brushes/SlateRoundedBoxBrush.h"
#include "Engine/Canvas.h"
#include "Engine/GameViewportClient.h"
#include "Engine/LocalPlayer.h"
#include "Engine/Texture2D.h"
#include "Fonts/FontMeasure.h"
#include "Framework/Application/SlateApplication.h"
#include "ImageUtils.h"
#include "Misc/Paths.h"
#include "Rendering/DrawElements.h"
#include "Rendering/SlateRenderer.h"
#include "Styling/CoreStyle.h"
#include "Widgets/SLeafWidget.h"

namespace
{
int32 FindViewedPlayer(const AC2UReplayActor& Replay, const AC2UPlayerController& Controller)
{
	return Replay.GetSpectatorPlayerIndex(Controller.GetViewTarget());
}

FLinearColor TeamColor(uint8 Team)
{
	if (Team == 2)
	{
		return FLinearColor(FColor(241, 195, 108));
	}
	if (Team == 3)
	{
		return FLinearColor(FColor(145, 193, 246));
	}
	return FLinearColor(FColor(222, 228, 235));
}

UTexture2D* LoadScopeTexture(const FString& ImageRoot, const TCHAR* Filename)
{
	if (ImageRoot.IsEmpty())
	{
		return nullptr;
	}
	const FString Path = ImageRoot / TEXT("hud/scope") / Filename;
	UTexture2D* Texture = FPaths::FileExists(Path) ? FImageUtils::ImportFileAsTexture2D(Path) : nullptr;
	if (Texture)
	{
		Texture->AddressX = TA_Clamp;
		Texture->AddressY = TA_Clamp;
		Texture->UpdateResource();
	}
	return Texture;
}

class SC2UReplayOverlay final : public SLeafWidget
{
public:
	SLATE_BEGIN_ARGS(SC2UReplayOverlay) {}
		SLATE_ARGUMENT(AC2UViewerHUD*, HUD)
		SLATE_ARGUMENT(AC2UPlayerController*, Controller)
		SLATE_ARGUMENT(FString, ImageRoot)
	SLATE_END_ARGS()

	void Construct(const FArguments& Args)
	{
		HUD = Args._HUD;
		Controller = Args._Controller;
		ImageRoot = Args._ImageRoot;
	}

	virtual bool ComputeVolatility() const override { return true; }
	virtual FVector2D ComputeDesiredSize(float) const override { return FVector2D::ZeroVector; }

	virtual int32 OnPaint(const FPaintArgs&, const FGeometry& Geometry, const FSlateRect&,
		FSlateWindowElementList& DrawElements, int32 Layer, const FWidgetStyle&, bool) const override
	{
		const AC2UViewerHUD* Viewer = HUD.Get();
		const AC2UPlayerController* PC = Controller.Get();
		AC2UReplayActor* Replay = PC ? PC->Replay() : nullptr;
		const C2U::FScene* Scene = IsValid(Replay) ? Replay->GetScene() : nullptr;
		if (!Viewer || !Viewer->bShowHUD || Viewer->bShowDebugInfo || !Scene)
		{
			return Layer;
		}

		if (ScoreReplay.Get() != Replay || ScoreScene != Scene)
		{
			ScoreTimeline.Build(*Scene);
			ScoreReplay = Replay;
			ScoreScene = Scene;
		}
		const double Tick = Replay->GetPlaybackTick();
		const int32 Viewed = FindViewedPlayer(*Replay, *PC);
		const auto Rows = C2U::SampleReplayKillFeed(*Scene, Tick, Viewed);

		const FVector2f Bounds = UE::Slate::CastToVector2f(Geometry.GetLocalSize());
		const float Unit = FMath::Clamp(Bounds.Y / 1080.f, 0.55f, 3.f);
		const float Right = Bounds.X - 20.f * Unit;
		const float RowHeight = 29.f * Unit;
		const float Gap = 7.f * Unit;
		const float Padding = 9.f * Unit;
		const float IconHeight = 20.f * Unit;
		const float MaxNameWidth = FMath::Clamp((Bounds.X - 160.f * Unit) * 0.4f, 20.f * Unit, 220.f * Unit);
		const FSlateFontInfo Font = C2UUi::Font(FMath::Max(8, FMath::RoundToInt(13.f * Unit)), C2UUi::EWeight::Bold);
		const TSharedRef<FSlateFontMeasure> FontMeasure = FSlateApplication::Get().GetRenderer()->GetFontMeasureService();
		const auto Measure = [&FontMeasure, &Font](const FString& Text)
		{
			return FVector2f(FontMeasure->Measure(FStringView(Text), Font));
		};
		const auto ClipName = [&Measure, MaxNameWidth](FString Name)
		{
			Name.ReplaceInline(TEXT("\r"), TEXT(" "));
			Name.ReplaceInline(TEXT("\n"), TEXT(" "));
			Name.ReplaceInline(TEXT("\t"), TEXT(" "));
			if (Name.Len() <= 64 && Measure(Name).X <= MaxNameWidth)
			{
				return Name;
			}
			for (int32 Count = FMath::Min(64, Name.Len()); Count > 0; --Count)
			{
				if (Name[Count - 1] >= 0xd800 && Name[Count - 1] <= 0xdbff)
				{
					continue;
				}
				FString ShortName = Name.Left(Count) + TEXT("\u2026");
				if (Measure(ShortName).X <= MaxNameWidth)
				{
					return ShortName;
				}
			}
			return FString(TEXT("\u2026"));
		};
		const auto Box = [&Geometry, &DrawElements](int32 BoxLayer, const FSlateBrush& Brush,
			float X, float Y, float Width, float Height, FLinearColor Tint)
		{
			FSlateDrawElement::MakeBox(DrawElements, BoxLayer,
				Geometry.ToPaintGeometry(FVector2f(Width, Height), FSlateLayoutTransform(FVector2f(X, Y))),
				&Brush, ESlateDrawEffect::None, Tint);
		};

		static const FSlateRoundedBoxBrush Background(FLinearColor::White, 5.f);
		if (ScoreTimeline.HasResults())
		{
			const auto Score = ScoreTimeline.Sample(Tick);
			const float CellWidth = 72.f * Unit;
			const float Height = 32.f * Unit;
			const float Top = 18.f * Unit;
			const float Center = Bounds.X * 0.5f;
			Box(Layer, Background, Center - CellWidth, Top, 2.f * CellWidth, Height,
				FLinearColor(0.017f, 0.025f, 0.037f, 0.89f));
			const auto DrawSide = [&](const FString& Text, float Mid, uint8 Team)
			{
				const FVector2f Size = Measure(Text);
				const FVector2f Position(Mid - Size.X * 0.5f, Top + (Height - Size.Y) * 0.5f);
				FSlateDrawElement::MakeText(DrawElements, Layer + 1,
					Geometry.ToPaintGeometry(Size, FSlateLayoutTransform(Position)), Text, Font,
					ESlateDrawEffect::None, TeamColor(Team));
			};
			DrawSide(FString::Printf(TEXT("T  %d"), Score.T), Center - CellWidth * 0.5f, 2);
			DrawSide(FString::Printf(TEXT("CT  %d"), Score.CT), Center + CellWidth * 0.5f, 3);
		}
		const auto Players = Replay->GetProxies();
		const AC2UPlayerProxy* Watched = Players.IsValidIndex(Viewed) ? Players[Viewed] : nullptr;
		const bool bDeathView = Watched && PC->GetViewTarget() != Watched;
		const FString Caption = Watched ? (bDeathView ? TEXT("阵亡视角") : TEXT("正在观战")) : TEXT("镜头");
		const FString Name = Watched ? ClipName(Watched->PlayerName) : FString(TEXT("自由视角"));
		const uint8 Team = Watched && static_cast<size_t>(Viewed) < Scene->Players.size()
			? C2U::SamplePlayer(Scene->Players[Viewed], Tick).Team : 0;
		const float CardWidth = FMath::Min(280.f * Unit, Bounds.X - 24.f * Unit);
		const float CardHeight = 61.f * Unit;
		const float CardX = (Bounds.X - CardWidth) * 0.5f;
		// Above the playback bar (SC2UReplayTimeline), which is up to ~170 px tall with the panel open.
		// A clip recording has no bar: the card sits near the bottom edge, as in CS2.
		const float CardY = Bounds.Y - CardHeight - (AC2UGameMode::IsRecordingProcess() ? 40.f * Unit : 186.f);
		if (CardWidth > 48.f * Unit && CardY >= 0.f)
		{
			Box(Layer, Background, CardX, CardY, CardWidth, CardHeight, FLinearColor(0.03f, 0.04f, 0.055f, 0.72f));
			const FSlateFontInfo CaptionFont = C2UUi::Font(FMath::Max(7, FMath::RoundToInt(10.f * Unit)));
			const FSlateFontInfo NameFont = C2UUi::Font(FMath::Max(10, FMath::RoundToInt(19.f * Unit)), C2UUi::EWeight::Bold);
			const auto DrawLabel = [&](FString Text, const FSlateFontInfo& Style, float Offset, FLinearColor Color)
			{
				const float MaxWidth = CardWidth - 24.f * Unit;
				const auto SizeOf = [&](const FString& Value) { return FVector2f(FontMeasure->Measure(FStringView(Value), Style)); };
				const FString Original = Text;
				for (int32 Length = Original.Len(); Length > 0 && SizeOf(Text).X > MaxWidth; )
				{
					--Length;
					if (Length > 0 && (Original[Length - 1] >= 0xd800 && Original[Length - 1] <= 0xdbff)) { --Length; }
					Text = Original.Left(Length) + TEXT("\u2026");
				}
				const FVector2f Size = SizeOf(Text);
				if (Size.X <= MaxWidth)
				{
					FSlateDrawElement::MakeText(DrawElements, Layer + 1, Geometry.ToPaintGeometry(Size,
						FSlateLayoutTransform(FVector2f(CardX + (CardWidth - Size.X) * 0.5f, CardY + Offset * Unit))),
						Text, Style, ESlateDrawEffect::None, Color);
				}
			};
			DrawLabel(Caption, CaptionFont, 9.f, FLinearColor(0.62f, 0.67f, 0.72f));
			DrawLabel(Name, NameFont, 24.f, TeamColor(Team));
		}
		float Y = 64.f * Unit;
		for (const C2U::FReplayKill& Row : Rows)
		{
			struct FPart
			{
				FString Text;
				const FSlateVectorImageBrush* Icon = nullptr;
				FVector2f Size = FVector2f::ZeroVector;
				FLinearColor Color = FLinearColor::White;
			};
			TArray<FPart, TInlineAllocator<4>> Parts;
			const auto AddText = [&Parts, &Measure](const FString& Text, FLinearColor Color)
			{
				if (!Text.IsEmpty())
				{
					Parts.Add({Text, nullptr, Measure(Text), Color});
				}
			};
			const auto AddIcon = [&Parts, &AddText, IconHeight, Unit](const FSlateVectorImageBrush* Icon, const FString& Fallback)
			{
				if (Icon)
				{
					const FVector2f NativeSize = UE::Slate::CastToVector2f(Icon->ImageSize);
					const float Scale = FMath::Min(94.f * Unit / NativeSize.X, IconHeight / NativeSize.Y);
					Parts.Add({FString(), Icon, NativeSize * Scale, FLinearColor::White});
				}
				else
				{
					AddText(Fallback, FLinearColor(FColor(210, 217, 226)));
				}
			};

			AddText(ClipName(Row.Attacker), TeamColor(Row.AttackerTeam));
			if (Row.bSuicide)
			{
				AddIcon(LoadIcon(TEXT("hud/deathnotice/icon_suicide.svg")), TEXT("\u00b7"));
			}
			else
			{
				const FSlateVectorImageBrush* Weapon = Row.WeaponIcon.IsEmpty() ? nullptr
					: LoadIcon(TEXT("icons/equipment/") + Row.WeaponIcon + TEXT(".svg"));
				const FString WeaponText = Row.WeaponIcon.IsEmpty() ? FString(TEXT("\u00b7")) : Row.WeaponIcon.Left(16).ToUpper();
				AddIcon(Weapon, WeaponText);
			}
			if (Row.bHeadshot)
			{
				AddIcon(LoadIcon(TEXT("hud/deathnotice/icon_headshot.svg")), TEXT("HS"));
			}
			AddText(ClipName(Row.Victim), TeamColor(Row.VictimTeam));

			float Width = Padding * 2.f + Gap * (Parts.Num() - 1);
			for (const FPart& Part : Parts)
			{
				Width += Part.Size.X;
			}
			const float Left = Right - Width;
			const FLinearColor PanelColor = Row.bViewedPlayerInvolved
				? FLinearColor(0.036f, 0.055f, 0.076f, 0.93f * Row.Opacity)
				: FLinearColor(0.017f, 0.025f, 0.037f, 0.81f * Row.Opacity);
			Box(Layer, Background, Left, Y, Width, RowHeight, PanelColor);
			float X = Left + Padding;
			for (const FPart& Part : Parts)
			{
				FLinearColor Tint = Part.Color;
				Tint.A *= Row.Opacity;
				const float Top = Y + (RowHeight - Part.Size.Y) * 0.5f;
				if (Part.Icon)
				{
					Box(Layer + 1, *Part.Icon, X, Top, Part.Size.X, Part.Size.Y, Tint);
				}
				else
				{
					FSlateDrawElement::MakeText(DrawElements, Layer + 1,
						Geometry.ToPaintGeometry(Part.Size, FSlateLayoutTransform(FVector2f(X, Top))),
						Part.Text, Font, ESlateDrawEffect::None, Tint);
				}
				X += Part.Size.X + Gap;
			}
			Y += RowHeight + 4.f * Unit;
		}
		return Layer + 1;
	}

private:
	const FSlateVectorImageBrush* LoadIcon(const FString& RelativePath) const
	{
		if (ImageRoot.IsEmpty())
		{
			return nullptr;
		}
		if (const TUniquePtr<FSlateVectorImageBrush>* Cached = Icons.Find(RelativePath))
		{
			return Cached->Get();
		}
		const FString Path = ImageRoot / RelativePath;
		const FVector2f Size = C2U::HudSvgSize(Path);
		if (Size.X <= 0.f || Size.Y <= 0.f)
		{
			return nullptr;
		}
		return Icons.Add(RelativePath, MakeUnique<FSlateVectorImageBrush>(Path, Size)).Get();
	}

	TWeakObjectPtr<AC2UViewerHUD> HUD;
	TWeakObjectPtr<AC2UPlayerController> Controller;
	FString ImageRoot;
	mutable TWeakObjectPtr<AC2UReplayActor> ScoreReplay;
	mutable const C2U::FScene* ScoreScene = nullptr;
	mutable C2U::FReplayScoreTimeline ScoreTimeline;
	mutable TMap<FString, TUniquePtr<FSlateVectorImageBrush>> Icons;
};
}

void AC2UViewerHUD::InitializeReplayHUD(AC2UPlayerController& Controller)
{
	ULocalPlayer* Player = Controller.GetLocalPlayer();
	if (!Player || !Player->ViewportClient)
	{
		return;
	}
	const FString ImageRoot = C2U::LoadLocalHudImages();
	ScopeCircle = LoadScopeTexture(ImageRoot, TEXT("scope_circle_png.png"));
	ScopeLens = LoadScopeTexture(ImageRoot, TEXT("scope_lens_tga.png"));
	ScopeBlur = LoadScopeTexture(ImageRoot, TEXT("scope_line_blur_tga.png"));
	bLoadedScopeAssets = true;
	ReplayOverlay = SNew(SC2UReplayOverlay).HUD(this).Controller(&Controller).ImageRoot(ImageRoot).Visibility(EVisibility::HitTestInvisible);
	OverlayPlayer = Player;
	Player->ViewportClient->AddViewportWidgetForPlayer(Player, ReplayOverlay.ToSharedRef(), 5);
}

void AC2UViewerHUD::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	if (ULocalPlayer* Player = OverlayPlayer.Get(); Player && Player->ViewportClient && ReplayOverlay)
	{
		Player->ViewportClient->RemoveViewportWidgetForPlayer(Player, ReplayOverlay.ToSharedRef());
	}
	ReplayOverlay.Reset();
	OverlayPlayer.Reset();
	Super::EndPlay(EndPlayReason);
}

void AC2UViewerHUD::DrawHUD()
{
	Super::DrawHUD();
	APlayerController* OwningController = GetOwningPlayerController();
	AC2UPlayerController* Controller = Cast<AC2UPlayerController>(OwningController);
	const AC2UPlayerProxy* Player = OwningController ? Cast<AC2UPlayerProxy>(OwningController->GetViewTarget()) : nullptr;
	if (!Canvas || Canvas->ClipX <= 0.f || Canvas->ClipY <= 0.f)
	{
		return;
	}
	if (const auto* Mode = GetWorld() ? GetWorld()->GetAuthGameMode<AC2UGameMode>() : nullptr; Mode && Mode->IsClipRenderBusy())
	{
		// Export card with a live preview of the latest rendered frame.
		const float W = FMath::Min(680.f, Canvas->ClipX * 0.86f);
		const float PreviewW = W - 32.f;
		const float PreviewH = PreviewW * 9.f / 16.f;
		const float H = 100.f + PreviewH + 12.f;
		const float X = (Canvas->ClipX - W) * 0.5f;
		const float Y = FMath::Max(16.f, (Canvas->ClipY - H) * 0.5f);
		DrawRect(FLinearColor(0.018f, 0.025f, 0.033f, 0.94f), X, Y, W, H);
		FCanvasTextItem Title(FVector2D(X + 16.f, Y + 13.f), FText::FromString(TEXT("正在导出片段")), C2UUi::Font(16, C2UUi::EWeight::Bold), FLinearColor::White);
		Canvas->DrawItem(Title);
		const float PreviewY = Y + 48.f;
		DrawRect(FLinearColor(0.f, 0.f, 0.f, 1.f), X + 16.f, PreviewY, PreviewW, PreviewH);
		if (UTexture2D* Preview = Mode->GetClipPreview())
		{
			FCanvasTileItem Tile(FVector2D(X + 16.f, PreviewY), Preview->GetResource(), FVector2D(PreviewW, PreviewH), FLinearColor::White);
			Tile.BlendMode = SE_BLEND_Opaque;
			Canvas->DrawItem(Tile);
		}
		else
		{
			FCanvasTextItem Waiting(FVector2D(X + 16.f + PreviewW * 0.5f - 60.f, PreviewY + PreviewH * 0.5f - 10.f),
				FText::FromString(TEXT("等待第一帧…")), C2UUi::Font(12), FLinearColor(0.6f, 0.65f, 0.7f));
			Canvas->DrawItem(Waiting);
		}
		const float InfoY = PreviewY + PreviewH + 12.f;
		FCanvasTextItem Detail(FVector2D(X + 16.f, InfoY), FText::FromString(Mode->GetClipRenderStatus()), C2UUi::Font(11), FLinearColor(0.80f, 0.85f, 0.89f));
		Canvas->DrawItem(Detail);
		if (const auto Fraction = Mode->GetClipProgress(); Fraction.IsSet())
		{
			DrawRect(FLinearColor(0.10f, 0.14f, 0.17f), X + 16.f, InfoY + 28.f, W - 32.f, 4.f);
			if (*Fraction > 0.f) { DrawRect(FLinearColor(0.32f, 0.76f, 0.66f), X + 16.f, InfoY + 28.f, (W - 32.f) * *Fraction, 4.f); }
		}
		return;
	}
	const AC2UReplayActor* Replay = Controller ? Controller->Replay() : nullptr;
	if (IsValid(Replay) && Replay->GetScene() && !bLoadedScopeAssets)
	{
		InitializeReplayHUD(*Controller);
	}
	if (!Player || Player->IsHidden())
	{
		return;
	}
	if (ScopeCircle && IsValid(Replay))
	{
		const int32 Index = FindViewedPlayer(*Replay, *Controller);
		const C2U::FScene* Scene = Replay->GetScene();
		if (Scene && Index != INDEX_NONE && static_cast<size_t>(Index) < Scene->Players.size())
		{
			const double Tick = Replay->GetPlaybackTick();
			const C2U::FPlayerSample Sample = C2U::SamplePlayer(Scene->Players[Index], Tick);
			const C2U::FReplayScope Scope = C2U::SampleReplayScope(*Scene, Index, Tick, Sample);
			if (Scope.HasOverlay())
			{
				DrawScope();
				return;
			}
			if (Scope.FieldOfView < 90.f)
			{
				// The AUG and SG supply their own reticle on the viewmodel.
				return;
			}
		}
	}
	DrawCrosshair();
}

void AC2UViewerHUD::DrawScope()
{
	const float W = Canvas->ClipX;
	const float H = Canvas->ClipY;
	const float Size = FMath::Min(W, H);
	const float Left = (W - Size) * 0.5f;
	const float Top = (H - Size) * 0.5f;
	const FLinearColor Black = FLinearColor::Black;
	if (Left > 0.f)
	{
		DrawRect(Black, 0.f, 0.f, Left, H);
		DrawRect(Black, Left + Size, 0.f, Left, H);
	}
	if (Top > 0.f)
	{
		DrawRect(Black, 0.f, 0.f, W, Top);
		DrawRect(Black, 0.f, Top + Size, W, Top);
	}

	if (ScopeLens)
	{
		DrawTexture(ScopeLens, Left, Top, Size, Size, 0.f, 0.f, 1.f, 1.f, FLinearColor(1.f, 1.f, 1.f, 0.75f));
	}
	const float MidX = W * 0.5f;
	const float MidY = H * 0.5f;
	const float Unit = FMath::Max(1.f, Size / 1080.f);
	if (ScopeBlur)
	{
		// The source blur varies across the texture's U axis. Rotate the vertical line
		// to obtain the horizontal one while keeping both centered on the optical axis.
		const float BlurWidth = 6.f * Unit;
		DrawTexture(ScopeBlur, MidX - BlurWidth * 0.5f, Top, BlurWidth, Size, 0.f, 0.f, 1.f, 1.f,
			FLinearColor(1.f, 1.f, 1.f, 0.70f));
		DrawTexture(ScopeBlur, MidX - BlurWidth * 0.5f, Top, BlurWidth, Size, 0.f, 0.f, 1.f, 1.f,
			FLinearColor(1.f, 1.f, 1.f, 0.70f), BLEND_Translucent, 1.f, false, 90.f, FVector2D(0.5, 0.5));
	}
	DrawRect(Black, MidX - Unit * 0.5f, Top, Unit, Size);
	DrawRect(Black, Left, MidY - Unit * 0.5f, Size, Unit);
	DrawTexture(ScopeCircle, Left, Top, Size, Size, 0.f, 0.f, 1.f, 1.f);
}

void AC2UViewerHUD::DrawCrosshair()
{
	const float X = Canvas->ClipX * 0.5f;
	const float Y = Canvas->ClipY * 0.5f;
	const float Unit = FMath::Max(1.0f, Canvas->ClipY / 1080.0f);
	const float Gap = 3.0f * Unit;
	const float Reach = 9.0f * Unit;
	const auto DrawCross = [this, X, Y, Gap, Reach](const FLinearColor& Color, float Width)
	{
		DrawLine(X - Reach, Y, X - Gap, Y, Color, Width);
		DrawLine(X + Gap, Y, X + Reach, Y, Color, Width);
		DrawLine(X, Y - Reach, X, Y - Gap, Color, Width);
		DrawLine(X, Y + Gap, X, Y + Reach, Color, Width);
	};
	DrawCross(FLinearColor(0.f, 0.f, 0.f, 0.8f), 3.f * Unit);
	DrawCross(FLinearColor(0.73f, 1.f, 0.72f, 0.98f), Unit);
}
