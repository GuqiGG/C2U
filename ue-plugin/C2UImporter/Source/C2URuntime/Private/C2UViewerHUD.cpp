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
#include "Layout/Clipping.h"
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
		SLATE_ARGUMENT(bool, KillFeedOnly)
	SLATE_END_ARGS()

	void Construct(const FArguments& Args)
	{
		HUD = Args._HUD;
		Controller = Args._Controller;
		ImageRoot = Args._ImageRoot;
		bKillFeedOnly = Args._KillFeedOnly;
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

		const AC2UGameMode* Mode = bKillFeedOnly ? PC->GetWorld()->GetAuthGameMode<AC2UGameMode>() : nullptr;
		const float MotionBlurScale = Mode ? Mode->GetRecordedMotionBlurScale() : 1.f;
		const double Tick = Replay->GetPlaybackTick();
		const int32 Viewed = FindViewedPlayer(*Replay, *PC);
		const auto Rows = C2U::SampleReplayKillFeed(*Scene, Tick, Viewed);

		const FVector2f Bounds = UE::Slate::CastToVector2f(Geometry.GetLocalSize());
		const float Unit = FMath::Clamp(Bounds.Y / 1080.f, 0.55f, 3.f);
		// Leave space on the right for the entrance and its trail.
		const float RightInset = FMath::Min(64.f * Unit, Bounds.X * 0.08f);
		const float Right = Bounds.X - RightInset;
		const float RowHeight = 31.f * Unit;
		const float Gap = 4.f * Unit;
		const float Padding = 12.f * Unit;
		const float IconHeight = 24.f * Unit;
		const float MaxNameWidth = FMath::Clamp((Bounds.X - 230.f * Unit) / 3.f, 20.f * Unit, 160.f * Unit);
		const FSlateFontInfo Font = C2UUi::Font(FMath::Max(8, FMath::RoundToInt(13.f * Unit)), C2UUi::EWeight::Bold);
		const FSlateFontInfo KillFont = FCoreStyle::GetDefaultFontStyle(TEXT("Bold"), FMath::Max(8, FMath::RoundToInt(12.f * Unit)));
		const TSharedRef<FSlateFontMeasure> FontMeasure = FSlateApplication::Get().GetRenderer()->GetFontMeasureService();
		const auto Measure = [&FontMeasure](const FString& Text, const FSlateFontInfo& Style)
		{
			return FVector2f(FontMeasure->Measure(FStringView(Text), Style));
		};
		const auto ClipName = [&Measure, MaxNameWidth](FString Name, const FSlateFontInfo& Style)
		{
			Name.ReplaceInline(TEXT("\r"), TEXT(" "));
			Name.ReplaceInline(TEXT("\n"), TEXT(" "));
			Name.ReplaceInline(TEXT("\t"), TEXT(" "));
			if (Name.Len() <= 64 && Measure(Name, Style).X <= MaxNameWidth)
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
				if (Measure(ShortName, Style).X <= MaxNameWidth)
				{
					return ShortName;
				}
			}
			return FString(TEXT("\u2026"));
		};
		const auto Box = [&Geometry, &DrawElements](int32 BoxLayer, const FSlateBrush& Brush,
			float X, float Y, float Width, float Height, FLinearColor Tint, ESlateDrawEffect Effects = ESlateDrawEffect::None)
		{
			FSlateDrawElement::MakeBox(DrawElements, BoxLayer,
				Geometry.ToPaintGeometry(FVector2f(Width, Height), FSlateLayoutTransform(FVector2f(X, Y))),
				&Brush, Effects, Tint);
		};

		if (!bKillFeedOnly)
		{
			if (ScoreReplay.Get() != Replay || ScoreScene != Scene)
			{
				ScoreTimeline.Build(*Scene);
				ScoreReplay = Replay;
				ScoreScene = Scene;
			}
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
					const FVector2f Size = Measure(Text, Font);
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
			const FString Name = Watched ? ClipName(Watched->PlayerName, Font) : FString(TEXT("自由视角"));
			const uint8 Team = Watched && static_cast<size_t>(Viewed) < Scene->Players.size()
				? C2U::SamplePlayer(Scene->Players[Viewed], Tick).Team : 0;
			const float CardWidth = FMath::Min(280.f * Unit, Bounds.X - 24.f * Unit);
			const float CardHeight = 61.f * Unit;
			const float CardX = (Bounds.X - CardWidth) * 0.5f;
			// Above the playback bar (SC2UReplayTimeline), which is up to ~170 px tall with the panel open.
			const float CardY = Bounds.Y - CardHeight - 186.f;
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
		}
		if (Rows.IsEmpty())
		{
			return Layer + 1;
		}
		DrawElements.PushClip(FSlateClippingZone(Geometry));
		const auto DeathNoticeTeamColor = [](uint8 Team)
		{
			return FLinearColor(Team == 2 ? FColor(234, 190, 84) : Team == 3 ? FColor(111, 156, 230) : FColor::White);
		};
		const FSlateRoundedBoxBrush Notice(FLinearColor::White, 3.f * Unit);
		float Y = 75.f * Unit;
		// Sampling walks backwards to bound the search, while Panorama stacks new notices below older ones.
		for (int32 RowIndex = Rows.Num() - 1; RowIndex >= 0; --RowIndex)
		{
			const C2U::FReplayKill& Row = Rows[RowIndex];
			const FSlateFontInfo& Style = Row.bViewedKiller ? KillFont : Font;
			struct FPart
			{
				FString Text;
				const FSlateVectorImageBrush* Icon = nullptr;
				FVector2f Size = FVector2f::ZeroVector;
				FLinearColor Color = FLinearColor::White;
			};
			TArray<FPart, TInlineAllocator<16>> Parts;
			const auto AddText = [&Parts, &Measure, &Style](const FString& Text, FLinearColor Color)
			{
				if (!Text.IsEmpty())
				{
					Parts.Add({Text, nullptr, Measure(Text, Style), Color});
				}
			};
			const auto AddIcon = [&Parts, &AddText, IconHeight](const FSlateVectorImageBrush* Icon, const FString& Fallback = FString())
			{
				if (Icon)
				{
					const FVector2f NativeSize = UE::Slate::CastToVector2f(Icon->ImageSize);
					Parts.Add({FString(), Icon, NativeSize * (IconHeight / NativeSize.Y), FLinearColor::White});
				}
				else
				{
					AddText(Fallback, FLinearColor::White);
				}
			};
			const auto AddModifier = [this, &AddIcon](bool bShow, const TCHAR* Filename)
			{
				if (bShow)
				{
					AddIcon(LoadIcon(FString(TEXT("hud/deathnotice/")) + Filename));
				}
			};

			AddModifier(Row.bRevenge, TEXT("revenge.svg"));
			AddModifier(Row.bDominated, TEXT("domination.svg"));
			AddModifier(Row.bAttackerBlind, TEXT("blind_kill.svg"));
			AddText(ClipName(Row.Attacker, Style), DeathNoticeTeamColor(Row.AttackerTeam));
			if (!Row.Assister.IsEmpty())
			{
				AddText(TEXT("+"), FLinearColor::White);
				if (Row.bFlashAssist)
				{
					AddIcon(LoadIcon(TEXT("icons/equipment/flashbang_assist.svg")));
				}
				AddText(ClipName(Row.Assister, Style), DeathNoticeTeamColor(Row.AssisterTeam));
			}
			AddModifier(Row.bAttackerInAir, TEXT("inairkill.svg"));
			if (!Row.bSuicide)
			{
				const FSlateVectorImageBrush* Weapon = Row.WeaponIcon.IsEmpty() ? nullptr
					: LoadIcon(TEXT("icons/equipment/") + Row.WeaponIcon + TEXT(".svg"));
				const FString WeaponText = Row.WeaponIcon.IsEmpty() ? FString(TEXT("\u00b7")) : Row.WeaponIcon.Left(16).ToUpper();
				AddIcon(Weapon, WeaponText);
			}
			AddModifier(Row.bNoScope, TEXT("noscope.svg"));
			AddModifier(Row.bThroughSmoke, TEXT("smoke_kill.svg"));
			AddModifier(Row.bPenetrated, TEXT("penetrate.svg"));
			if (Row.bHeadshot)
			{
				AddIcon(LoadIcon(TEXT("hud/deathnotice/icon_headshot.svg")), TEXT("HS"));
			}
			if (Row.bSuicide)
			{
				AddIcon(LoadIcon(TEXT("hud/deathnotice/icon_suicide.svg")), TEXT("\u00b7"));
			}
			AddText(ClipName(Row.Victim, Style), DeathNoticeTeamColor(Row.VictimTeam));

			float Width = Padding * 2.f + Gap * (Parts.Num() - 1);
			for (const FPart& Part : Parts)
			{
				Width += Part.Size.X;
			}
			constexpr double EntryDuration = 0.24;
			const float Remaining = static_cast<float>(1.0 - FMath::Clamp(Row.AgeSeconds / EntryDuration, 0.0, 1.0));
			const float RemainingSquared = FMath::Square(Remaining);
			const float EntryOffset = (Width + RightInset + 2.f * Unit) * RemainingSquared * Remaining;
			const float Left = Right - Width + EntryOffset;
			const ESlateDrawEffect Effects = Remaining > 0.f ? ESlateDrawEffect::NoPixelSnapping : ESlateDrawEffect::None;
			const FLinearColor PanelColor = Row.bViewedVictim ? FLinearColor(FColor(99, 6, 6, 210))
				: FLinearColor(0.f, 0.f, 0.f, Row.bViewedKiller ? 231.f / 255.f : 160.f / 255.f);
			const auto DrawPanel = [&](int32 PanelLayer, float PanelX, float Opacity)
			{
				const FLinearColor Tint = PanelColor.CopyWithNewOpacity(PanelColor.A * Opacity);
				if (Row.bViewedKiller)
				{
					FLinearColor BorderColor(FColor(225, 0, 0));
					BorderColor.A = Opacity;
					const FSlateRoundedBoxBrush KillerNotice(FLinearColor::White, 3.f * Unit, BorderColor, 2.f * Unit);
					Box(PanelLayer, KillerNotice, PanelX, Y, Width, RowHeight, Tint, Effects);
				}
				else
				{
					Box(PanelLayer, Notice, PanelX, Y, Width, RowHeight, Tint, Effects);
				}
			};
			const auto DrawParts = [&](int32 PartLayer, float PartLeft, float Opacity, bool bDrawShadow)
			{
				float X = PartLeft + Padding;
				for (const FPart& Part : Parts)
				{
					const FLinearColor Tint = Part.Color.CopyWithNewOpacity(Part.Color.A * Opacity);
					const float Top = Y + (RowHeight - Part.Size.Y) * 0.5f;
					if (Part.Icon)
					{
						Box(PartLayer, *Part.Icon, X, Top - Unit, Part.Size.X, Part.Size.Y, Tint, Effects);
					}
					else
					{
						const FVector2f Position(X, Top + Unit);
						if (bDrawShadow)
						{
							FSlateDrawElement::MakeText(DrawElements, PartLayer - 1,
								Geometry.ToPaintGeometry(Part.Size, FSlateLayoutTransform(Position + FVector2f(Unit, Unit))),
								Part.Text, Style, Effects, FLinearColor(0.f, 0.f, 0.f, Opacity));
						}
						FSlateDrawElement::MakeText(DrawElements, PartLayer,
							Geometry.ToPaintGeometry(Part.Size, FSlateLayoutTransform(Position)), Part.Text, Style, Effects, Tint);
					}
					X += Part.Size.X + Gap;
				}
			};

			// The speed of the cubic slide falls with the square of the remaining time.
			// Paint only to the right of the leading row and taper the sample weights with distance.
			const float TrailLength = 44.f * Unit * RemainingSquared * MotionBlurScale;
			if (TrailLength > Unit && Left < Bounds.X)
			{
				constexpr int32 TrailSamples = 7;
				for (int32 Index = TrailSamples; Index > 0; --Index)
				{
					const float Fraction = static_cast<float>(Index) / TrailSamples;
					const float SampleLeft = Left + TrailLength * Fraction;
					const float Opacity = Row.Opacity * Remaining * FMath::Lerp(0.20f, 0.025f, Fraction);
					DrawPanel(Layer + 1, SampleLeft, Opacity);
					DrawParts(Layer + 3, SampleLeft, Opacity, false);
				}
			}
			DrawPanel(Layer + 2, Left, Row.Opacity);
			DrawParts(Layer + 5, Left, Row.Opacity, true);
			Y += RowHeight + 3.f * Unit;
		}
		DrawElements.PopClip();
		return Layer + 5;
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
			Icons.Add(RelativePath);
			return nullptr;
		}
		return Icons.Add(RelativePath, MakeUnique<FSlateVectorImageBrush>(Path, Size)).Get();
	}

	TWeakObjectPtr<AC2UViewerHUD> HUD;
	TWeakObjectPtr<AC2UPlayerController> Controller;
	FString ImageRoot;
	bool bKillFeedOnly = false;
	mutable TWeakObjectPtr<AC2UReplayActor> ScoreReplay;
	mutable const C2U::FScene* ScoreScene = nullptr;
	mutable C2U::FReplayScoreTimeline ScoreTimeline;
	mutable TMap<FString, TUniquePtr<FSlateVectorImageBrush>> Icons;
};
}

void AC2UViewerHUD::InitializeReplayHUD(AC2UPlayerController& Controller, bool bKillFeedOnly)
{
	ULocalPlayer* Player = Controller.GetLocalPlayer();
	if (!Player || !Player->ViewportClient)
	{
		return;
	}
	const FString ImageRoot = C2U::LoadLocalHudImages();
	if (!bKillFeedOnly)
	{
		ScopeCircle = LoadScopeTexture(ImageRoot, TEXT("scope_circle_png.png"));
		ScopeLens = LoadScopeTexture(ImageRoot, TEXT("scope_lens_tga.png"));
		ScopeBlur = LoadScopeTexture(ImageRoot, TEXT("scope_line_blur_tga.png"));
	}
	ReplayOverlay = SNew(SC2UReplayOverlay).HUD(this).Controller(&Controller).ImageRoot(ImageRoot)
		.KillFeedOnly(bKillFeedOnly).Visibility(EVisibility::HitTestInvisible);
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
	APlayerController* OwningController = GetOwningPlayerController();
	AC2UPlayerController* Controller = Cast<AC2UPlayerController>(OwningController);
	const AC2UReplayActor* Replay = Controller ? Controller->Replay() : nullptr;
	const bool bKillFeedOnly = AC2UGameMode::IsRecordingProcess();
	if (bKillFeedOnly)
	{
		if (!ReplayOverlay && IsValid(Replay) && Replay->GetScene())
		{
			InitializeReplayHUD(*Controller, true);
		}
		return;
	}
	Super::DrawHUD();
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
	if (!ReplayOverlay && IsValid(Replay) && Replay->GetScene())
	{
		InitializeReplayHUD(*Controller, false);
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
