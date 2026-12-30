#include "C2UReplayAudio.h"

#include "Algo/BinarySearch.h"
#include "C2UCombatEffects.h"
#include "C2UPlayerProxy.h"
#include "C2UReplayActor.h"
#include "C2USceneFile.h"
#include "C2UWeaponModel.h"
#include "Engine/World.h"
#include "GameFramework/PlayerController.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"

#include <algorithm>

DEFINE_LOG_CATEGORY_STATIC(LogC2UReplayAudio, Log, All);

namespace
{
// Primary 30 fps draw clips from animation/anims/viewmodel/knife and pistol/_default_pistol.
// The demo does not identify the rare alternate knife draw animation.
constexpr FC2UAudioMarker KnifeDraw[] = {
	{0, TEXT("Weapon_Knife.Draw.Med")},
	{0, TEXT("Weapon_Knife.Draw.Gear")}};
constexpr FC2UAudioMarker M9Draw[] = {
	{0, TEXT("Weapon_Knife.Draw.Gear")},
	{0, TEXT("Weapon_Knife.Draw.Large.Teeth")},
	{0, TEXT("Weapon_Knife.Draw.Large")},
	{1, TEXT("Weapon_Knife.Draw.Turn")},
	{9, TEXT("Weapon_Knife.Draw.Turn")},
	{18, TEXT("Knife.Catch.SoftGrab")}};
constexpr FC2UAudioMarker BowieDraw[] = {
	{0, TEXT("Weapon_Knife.Draw.Large.Teeth")},
	{0, TEXT("Weapon_Knife.Draw.Gear")},
	{0, TEXT("KnifeBowie.draw")},
	{8, TEXT("Weapon_Knife.Inspect.Turn")},
	{13, TEXT("Weapon_Knife.Inspect.Turn")},
	{15, TEXT("Knife.Catch.SoftGrab")},
	{17, TEXT("Knife.Catch.Quiet")}};
constexpr FC2UAudioMarker TacticalDraw[] = {
	{0, TEXT("Weapon_Knife.Draw.Large.Teeth")},
	{0, TEXT("Weapon_Knife.Draw.Gear")},
	{0, TEXT("Weapon_Knife.Draw.Large")},
	{4, TEXT("Weapon_Knife.Inspect.Turn")},
	{6, TEXT("Weapon_Knife.Inspect.Turn")},
	{10, TEXT("Weapon_Knife.Inspect.Turn")},
	{14, TEXT("Knife.Catch.SoftGrab")},
	{15, TEXT("Knife.Catch")}};
constexpr FC2UAudioMarker BayonetDraw[] = {
	{0, TEXT("Weapon_Knife.Draw.Large")},
	{3, TEXT("Weapon_Knife.Draw.Gear")},
	{8, TEXT("Weapon_Knife.Inspect.Turn")},
	{11, TEXT("Weapon_Knife.Outdoor.Gear.Shake")},
	{16, TEXT("Weapon_Knife.Inspect.Turn")},
	{23, TEXT("Knife.Catch.SoftGrab")}};
constexpr FC2UAudioMarker CssDraw[] = {
	{0, TEXT("Weapon_Knife.Deploy")},
	{15, TEXT("Knife.Catch.SoftGrab")},
	{16, TEXT("Knife.Catch")}};
constexpr FC2UAudioMarker GutDraw[] = {
	{0, TEXT("Weapon_Knife.Draw.Gear")},
	{0, TEXT("Weapon_Knife.Draw.Large")},
	{1, TEXT("Weapon_Knife.Inspect.Turn")},
	{4, TEXT("Weapon_Knife.Inspect.Turn")},
	{9, TEXT("Weapon_Knife.Inspect.Turn")},
	{11, TEXT("Weapon_Knife.Inspect.Turn")},
	{15, TEXT("Knife.Catch.SoftGrab")},
	{16, TEXT("Knife.Catch")}};
constexpr FC2UAudioMarker CordDraw[] = {
	{0, TEXT("Weapon_Knife.Draw.Med")},
	{0, TEXT("Weapon_Knife.Draw.Gear")},
	{15, TEXT("Inspect.Gear.UltraSmall")},
	{16, TEXT("Knife.Catch.SoftGrab")},
	{17, TEXT("Knife.Catch")}};
constexpr FC2UAudioMarker FlipDraw[] = {
	{0, TEXT("ButterflyKnife.Gloves")},
	{0, TEXT("Knife.Flip.Draw")},
	{11, TEXT("Knife.Flip.Draw.End")},
	{12, TEXT("KnifeNavaja.Open")}};
constexpr FC2UAudioMarker PushDraw[] = {
	{0, TEXT("KnifePush.Draw.Light")},
	{0, TEXT("Weapon_Knife.Draw.Gear")},
	{7, TEXT("Weapon_Knife.Draw.Turn")},
	{10, TEXT("KnifePush.Draw.Light")},
	{13, TEXT("Knife.Catch.SoftGrab.Quiet")},
	{14, TEXT("Knife.Catch")},
	{16, TEXT("Weapon_Knife.Draw.Turn")},
	{20, TEXT("Knife.Catch.SoftGrab.Quiet")},
	{21, TEXT("Knife.Catch")}};
constexpr FC2UAudioMarker CanisDraw[] = {
	{0, TEXT("Weapon_Knife.Draw.Large")},
	{5, TEXT("Weapon_Knife.Draw.Gear")},
	{14, TEXT("Knife.Catch.SoftGrab")},
	{15, TEXT("Knife.Catch")}};
constexpr FC2UAudioMarker KukriDraw[] = {
	{0, TEXT("Weapon_Knife.Draw.Turn")},
	{0, TEXT("Knife.Catch.SoftGrab")},
	{0, TEXT("Weapon_Knife.Draw.Large")},
	{11, TEXT("Knife.Catch.SoftGrab")},
	{12, TEXT("Knife.Catch")},
	{13, TEXT("Knife.Catch.SoftGrab")}};
constexpr FC2UAudioMarker TalonDraw[] = {
	{0, TEXT("Weapon_Knife.Draw.Gear")},
	{0, TEXT("Weapon_Knife.Draw.Small")},
	{10, TEXT("KnifeNavaja.Handling.Q")},
	{11, TEXT("Weapon_Knife.Inspect.Turn")},
	{15, TEXT("Knife.Catch.SoftGrab")},
	{16, TEXT("Knife.Catch.Quiet")},
	{22, TEXT("Knife.Catch")}};
constexpr FC2UAudioMarker UrsusDraw[] = {
	{0, TEXT("Weapon_Knife.Draw.Med")},
	{0, TEXT("Weapon_Knife.Draw.Gear")},
	{13, TEXT("Knife.Catch")}};
constexpr FC2UAudioMarker NavajaDraw[] = {
	{0, TEXT("KnifeNavaja.Grab")},
	{0, TEXT("KnifeNavaja.Draw")},
	{10, TEXT("KnifeNavaja.Open")},
	{12, TEXT("KnifeNavaja.Draw.Click")},
	{14, TEXT("KnifeNavaja.Flick")}};
constexpr FC2UAudioMarker OutdoorDraw[] = {
	{0, TEXT("Weapon_Knife.Draw.Gear")},
	{2, TEXT("Knife.Stilleto.Flip.03")},
	{3, TEXT("Weapon_Knife.Inspect.Swish")},
	{6, TEXT("Weapon_Knife.Outdoor.Draw.Click")},
	{17, TEXT("Knife.Catch")},
	{19, TEXT("Weapon_Knife.Outdoor.Gear.Shake")},
	{27, TEXT("Weapon_Knife.Outdoor.Gear.Shake")},
	{30, TEXT("Weapon_Knife.Outdoor.Gear.Shake")}};
constexpr FC2UAudioMarker FalchionDraw[] = {
	{0, TEXT("ButterflyKnife.T.Movement")},
	{0, TEXT("KnifeFalchion.draw")},
	{12, TEXT("KnifeFalchion.Draw.Click")}};
constexpr FC2UAudioMarker KarambitDraw[] = {
	{0, TEXT("Weapon_Knife.Draw.Small")},
	{0, TEXT("Weapon_Knife.Draw.Gear")},
	{4, TEXT("Weapon_Knife.Inspect.Swish")},
	{5, TEXT("Weapon_Knife.Inspect.Turn")},
	{7, TEXT("Weapon_Knife.Inspect.Turn")},
	{13, TEXT("Knife.Catch.SoftGrab")},
	{15, TEXT("KnifeKarambit.Catch")}};
constexpr FC2UAudioMarker SkeletonDraw[] = {
	{0, TEXT("Weapon_Knife.Draw.Small")},
	{0, TEXT("Weapon_Knife.Draw.Gear")},
	{0, TEXT("Weapon_Knife.Skeleton.Spin")},
	{6, TEXT("Weapon_Knife.Skeleton.Spin")},
	{12, TEXT("Weapon_Knife.Skeleton.Spin")},
	{21, TEXT("Knife.Catch")}};
constexpr FC2UAudioMarker StilettoDraw[] = {
	{0, TEXT("KnifeNavaja.Draw")},
	{5, TEXT("Knife.Stilleto.Draw.01")},
	{12, TEXT("Knife.Stilleto.Draw.End")}};
constexpr FC2UAudioMarker ButterflyDraw[] = {
	{0, TEXT("ButterflyKnife.T.Movement")},
	{0, TEXT("ButterflyKnife.Gloves")},
	{6, TEXT("ButterflyKnife.draw01")},
	{7, TEXT("ButterflyKnife.T.Spins")},
	{19, TEXT("ButterflyKnife.N.End")}};
constexpr FC2UAudioMarker UspDraw[] = {
	{3, TEXT("Weapon_USP.Draw")},
	{9, TEXT("Weapon_USP.Slideback_Q")},
	{14, TEXT("Weapon_USP.Sliderelease_Q")}};
constexpr FC2UAudioMarker UspReload[] = {
	{13, TEXT("Weapon_USP.Clipout")},
	{21, TEXT("Weapon_USP.Clipin")},
	{27, TEXT("Weapon_USP.AddAmmo")},
	{41, TEXT("Weapon_USP.Slideback")},
	{46, TEXT("Weapon_USP.Sliderelease")}};
constexpr FC2UAudioMarker UspReloadEmpty[] = {
	{7, TEXT("Weapon_USP.Clipout")},
	{24, TEXT("Weapon_USP.Clipin")},
	{30, TEXT("Weapon_USP.AddAmmo")},
	{43, TEXT("Weapon_USP.Sliderelease")}};
struct FHitEvents
{
	const TCHAR* Onlooker;
	const TCHAR* Attacker;
	const TCHAR* Victim;
};

// Indexed by fatal, head, and armor bits (in that order).
constexpr FHitEvents HitEvents[] = {
	{TEXT("Player.DamageBody.Onlooker"), TEXT("Player.DamageBody.AttackerFeedback"),
		TEXT("Player.DamageBody.Victim")},
	{TEXT("Player.DamageBodyArmor.Onlooker"), TEXT("Player.DamageBodyArmor.AttackerFeedback"),
		TEXT("Player.DamageBodyArmor.Victim")},
	{TEXT("Player.DamageHeadShot.Onlooker"), TEXT("Player.DamageHeadShot.AttackerFeedback"),
		TEXT("Player.DamageHeadShot.Victim")},
	{TEXT("Player.DamageHeadShotArmor.Onlooker"), TEXT("Player.DamageHeadShotArmor.AttackerFeedback"),
		TEXT("Player.DamageHeadShotArmor.Victim")},
	{TEXT("Player.DeathBody.Onlooker"), TEXT("Player.DeathBody.AttackerFeedback"),
		TEXT("Player.DeathBody.Victim")},
	{TEXT("Player.DeathBodyArmor.Onlooker"), TEXT("Player.DeathBodyArmor.AttackerFeedback"),
		TEXT("Player.DeathBodyArmor.Victim")},
	{TEXT("Player.DeathHeadShot.Onlooker"), TEXT("Player.DeathHeadShot.AttackerFeedback"),
		TEXT("Player.DeathHeadShot.Victim")},
	{TEXT("Player.DeathHeadShotArmor.Onlooker"), TEXT("Player.DeathHeadShotArmor.AttackerFeedback"),
		TEXT("Player.DeathHeadShotArmor.Victim")},
};

constexpr FC2UAudioMarker AwpDraw[] = {{0, TEXT("Weapon_AWP.Draw")}, {10, TEXT("Weapon_AWP.BoltBack_Q")},
	{20, TEXT("Weapon_AWP.BoltForward_Q")}};
constexpr FC2UAudioMarker AwpShot[] = {{18, TEXT("Weapon_AWP.BoltBack_Q")}, {26, TEXT("Weapon_AWP.BoltForward_Q")}};
constexpr FC2UAudioMarker ScoutShot[] = {{21, TEXT("Weapon_SSG08.BoltBack")}, {29, TEXT("Weapon_SSG08.BoltForward")}};
constexpr FC2UAudioMarker AkInspect[] = {{2, TEXT("Weapon_AK47.WeaponMove3")}, {66, TEXT("Weapon_AK47.WeaponMove1")},
	{105, TEXT("Weapon_AK47.WeaponMove2")}};
constexpr FC2UAudioMarker KnifeInspect[] = {{0, TEXT("Inspect.Gear.UltraSmall")}, {6, TEXT("Weapon_Knife.Inspect.Turn")},
	{53, TEXT("Inspect.Gear.UltraSmall")}, {104, TEXT("Inspect.Gear.UltraSmall")}, {156, TEXT("Inspect.Gear.UltraSmall")},
	{161, TEXT("Weapon_Knife.Inspect.Turn")}};
constexpr FC2UAudioMarker AkReload[] = {{11, TEXT("Weapon_AK47.Clipout")}, {21, TEXT("Weapon_AK47.Inspect_F100")},
	{32, TEXT("Weapon_AK47.Clipin")}, {48, TEXT("Weapon_AK47.BoltPull")}, {50, TEXT("Weapon_AK47.Inspect_F245")}};
constexpr FC2UAudioMarker AwpReload[] = {{11, TEXT("Weapon_AWP.Clipout")}, {46, TEXT("Weapon_AWP.Clipin")},
	{60, TEXT("Weapon_AWP.Cliphit")}, {79, TEXT("Weapon_AWP.BoltBack")}, {89, TEXT("Weapon_AWP.BoltForward")}};
}

TArrayView<const FC2UAudioMarker> C2UReplayAudioMarkers(const FString& Weapon, EC2UReplayCue Action, bool bEmptyClip)
{
	switch (Action)
	{
	case EC2UReplayCue::Draw:
		if (Weapon == TEXT("awp")) { return MakeArrayView(AwpDraw); }
		if (Weapon == TEXT("usp_silencer")) { return MakeArrayView(UspDraw); }
		if (Weapon == TEXT("knife")) { return MakeArrayView(KnifeDraw); }
		if (Weapon == TEXT("knife_t")) { return MakeArrayView(KnifeDraw); }
		if (Weapon == TEXT("knife_m9_bayonet")) { return MakeArrayView(M9Draw); }
		if (Weapon == TEXT("knife_survival_bowie")) { return MakeArrayView(BowieDraw); }
		if (Weapon == TEXT("knife_tactical")) { return MakeArrayView(TacticalDraw); }
		if (Weapon == TEXT("bayonet")) { return MakeArrayView(BayonetDraw); }
		if (Weapon == TEXT("knife_css")) { return MakeArrayView(CssDraw); }
		if (Weapon == TEXT("knife_gut")) { return MakeArrayView(GutDraw); }
		if (Weapon == TEXT("knife_cord")) { return MakeArrayView(CordDraw); }
		if (Weapon == TEXT("knife_flip")) { return MakeArrayView(FlipDraw); }
		if (Weapon == TEXT("knife_push")) { return MakeArrayView(PushDraw); }
		if (Weapon == TEXT("knife_canis")) { return MakeArrayView(CanisDraw); }
		if (Weapon == TEXT("knife_kukri")) { return MakeArrayView(KukriDraw); }
		if (Weapon == TEXT("knife_widowmaker")) { return MakeArrayView(TalonDraw); }
		if (Weapon == TEXT("knife_ursus")) { return MakeArrayView(UrsusDraw); }
		if (Weapon == TEXT("knife_gypsy_jackknife")) { return MakeArrayView(NavajaDraw); }
		if (Weapon == TEXT("knife_outdoor")) { return MakeArrayView(OutdoorDraw); }
		if (Weapon == TEXT("knife_falchion")) { return MakeArrayView(FalchionDraw); }
		if (Weapon == TEXT("knife_karambit")) { return MakeArrayView(KarambitDraw); }
		if (Weapon == TEXT("knife_skeleton")) { return MakeArrayView(SkeletonDraw); }
		if (Weapon == TEXT("knife_stiletto")) { return MakeArrayView(StilettoDraw); }
		if (Weapon == TEXT("knife_butterfly")) { return MakeArrayView(ButterflyDraw); }
		break;
	case EC2UReplayCue::Shot:
		if (Weapon == TEXT("awp")) { return MakeArrayView(AwpShot); }
		if (Weapon == TEXT("ssg08")) { return MakeArrayView(ScoutShot); }
		break;
	case EC2UReplayCue::Inspect:
		if (Weapon == TEXT("ak47")) { return MakeArrayView(AkInspect); }
		if (Weapon == TEXT("knife") || Weapon == TEXT("knife_t")) { return MakeArrayView(KnifeInspect); }
		break;
	case EC2UReplayCue::Reload:
		if (Weapon == TEXT("usp_silencer")) { return bEmptyClip ? MakeArrayView(UspReloadEmpty) : MakeArrayView(UspReload); }
		if (Weapon == TEXT("ak47")) { return MakeArrayView(AkReload); }
		if (Weapon == TEXT("awp")) { return MakeArrayView(AwpReload); }
		break;
	default:
		break;
	}
	return {};
}

struct FC2UReplayAudioTimeline
{
	TArray<FC2UReplayCue> Cues;
	TWeakObjectPtr<const AActor> View;
	int32 NextCue = 0;
};

const AActor* AC2UReplayActor::ReplayAudioView() const
{
	const APlayerController* Controller = GetWorld() ? GetWorld()->GetFirstPlayerController() : nullptr;
	return Controller ? Controller->GetViewTarget() : CaptureViewPlayer.Get();
}

void AC2UReplayActor::IndexReplayAudio()
{
	ReplayAudio = MakeShared<FC2UReplayAudioTimeline>();
	auto& Cues = ReplayAudio->Cues;
	const double Rate = Scene->Meta.TickRate;
	if (Rate <= 0.0 || !FMath::IsFinite(Rate))
	{
		return;
	}

	for (int32 Player = 0; Player < Players.Num(); ++Player)
	{
		const auto& Track = Scene->Players[Player];
		const auto& Presentation = Players[Player];
		for (size_t I = 1; I < Track.Num(); ++I)
		{
			const auto& Previous = Track.Position[I - 1];
			const auto& Now = Track.Position[I];
			const FVector Start(Previous.X, Previous.Y, Previous.Z);
			const FVector End(Now.X, Now.Y, Now.Z);
			const int32 Gap = Track.Ticks[I] - Track.Ticks[I - 1];
			if (!Track.Alive[I] || !Track.Alive[I - 1] || Gap <= 0 || Gap > C2U::MaxInterpGapTicks
				|| FVector::DistSquared(Start, End) > FMath::Square(C2U::TeleportDistanceCm))
			{
				continue;
			}
			if (Presentation.Motion[I].Landing == Track.Ticks[I])
			{
				Cues.Add({static_cast<double>(Track.Ticks[I]), TEXT("Land_Concrete.StepLeft"), EC2UReplayCue::Land,
					Player, 0.7f, End + FVector(0, 0, 20)});
			}
			const double A = 2.0 * Presentation.Motion[I - 1].GaitCycles;
			const double B = 2.0 * Presentation.Motion[I].GaitCycles;
			if (B <= A)
			{
				continue;
			}
			// The scene has no surface identifier. Use the original concrete variants as the fallback.
			for (double Boundary = FMath::FloorToDouble(A) + 1.0; Boundary <= B; Boundary += 1.0)
			{
				const double Alpha = (Boundary - A) / (B - A);
				const double StepTick = Track.Ticks[I - 1] + Alpha * Gap;
				// Walking is discrete: use the last recorded state at the phase crossing.
				// Silent crossings still advance the visual gait phase.
				const size_t State = StepTick < Track.Ticks[I] ? I - 1 : I;
				if (Track.Walking[State]) { continue; }
				const TCHAR* Step = Track.Team[State] == 2 ? TEXT("T_Concrete.StepLeft") : TEXT("CT_Concrete.StepLeft");
				const bool bQuiet = FMath::Lerp(Track.DuckAmount[I - 1], Track.DuckAmount[I], static_cast<float>(Alpha)) >= 0.65f;
				Cues.Add({StepTick, Step, EC2UReplayCue::Step, Player,
					bQuiet ? 0.20f : 0.60f, FMath::Lerp(Start, End, Alpha) + FVector(0, 0, 20)});
			}
		}

		const auto AddAction = [&](int32 Start, EC2UReplayCue Action)
		{
			if (Track.Ticks.empty() || Start < Track.Ticks.front() || Start > Track.Ticks.back())
			{
				return;
			}
			const auto StartSample = C2U::SamplePlayer(Track, Start);
			if (!StartSample.bAlive || !WeaponNames.IsValidIndex(StartSample.Weapon))
			{
				return;
			}
			const auto Markers = C2UReplayAudioMarkers(C2UWeaponCacheKey(WeaponNames[StartSample.Weapon]), Action, StartSample.ClipAmmo == 0);
			const auto HasAction = [Start](const TArray<int32>& Ticks, double End, bool bIncludeStart)
			{
				const int32 Index = bIncludeStart ? Algo::LowerBound(Ticks, Start) : Algo::UpperBound(Ticks, Start);
				return Ticks.IsValidIndex(Index) && Ticks[Index] <= End;
			};
			for (const auto& Marker : Markers)
			{
				const double Tick = Start + Marker.Frame * Rate / 30.0;
				const auto Sample = C2U::SamplePlayer(Track, Tick);
				if (Tick > Track.Ticks.back() || !Sample.bAlive || Sample.Weapon != StartSample.Weapon
					|| HasAction(RoundStarts, Tick, false)
					|| HasAction(Presentation.WeaponChanges, Tick, false)
					|| HasAction(Presentation.Shots, Tick, Action != EC2UReplayCue::Shot)
					|| HasAction(Presentation.Reloads, Tick, Action != EC2UReplayCue::Reload)
					|| (Action == EC2UReplayCue::Inspect && (StartSample.bScoped || Sample.bScoped
						|| HasAction(Presentation.Inspects, Tick, false))))
				{
					break;
				}
				const auto First = std::lower_bound(Track.Ticks.begin(), Track.Ticks.end(), Start);
				const auto Last = std::upper_bound(First, Track.Ticks.end(), Tick);
				const auto BeginState = First - Track.Ticks.begin();
				const auto EndState = Last - Track.Ticks.begin();
				if (std::find(Track.Alive.begin() + BeginState, Track.Alive.begin() + EndState, 0) != Track.Alive.begin() + EndState
					|| (Action == EC2UReplayCue::Inspect
						&& std::find(Track.Scoped.begin() + BeginState, Track.Scoped.begin() + EndState, 1) != Track.Scoped.begin() + EndState))
				{
					break;
				}
				Cues.Add({Tick, Marker.Event, Action, Player, 0.8f,
					FVector(Sample.Position.X, Sample.Position.Y, Sample.Position.Z) + FVector(0, 0, 120 - 40 * Sample.DuckAmount)});
			}
		};
		for (int32 Tick : Presentation.WeaponChanges) { AddAction(Tick, EC2UReplayCue::Draw); }
		for (int32 Tick : Presentation.Shots) { AddAction(Tick, EC2UReplayCue::Shot); }
		for (int32 Tick : Presentation.Reloads) { AddAction(Tick, EC2UReplayCue::Reload); }
		for (int32 Tick : Presentation.Inspects) { AddAction(Tick, EC2UReplayCue::Inspect); }
	}
	TMap<uint64, int32> PlayerBySteamId;
	for (int32 Player = 0; Player < Players.Num(); ++Player)
	{
		const uint64 SteamId = Scene->Players[Player].SteamId;
		if (SteamId != 0) { PlayerBySteamId.Add(SteamId, Player); }
	}
	const auto FindPlayer = [&PlayerBySteamId](const C2U::FEvent& Event, const char* Key) -> int32
	{
		const auto* Id = Event.Find(Key);
		if (!Id) { return INDEX_NONE; }
		const uint64 SteamId = Id->Kind == C2U::FValue::EKind::Str ? FCStringAnsi::Strtoui64(Id->Str.c_str(), nullptr, 10)
			: Id->Kind == C2U::FValue::EKind::Int && Id->Int > 0 ? static_cast<uint64>(Id->Int) : 0;
		const int32* Index = PlayerBySteamId.Find(SteamId);
		return Index ? *Index : INDEX_NONE;
	};
	for (const auto& Event : Scene->Events)
	{
		if (Event.Name == "player_hurt")
		{
			const int32 Victim = FindPlayer(Event, "user_steamid");
			const int32 Attacker = FindPlayer(Event, "attacker_steamid");
			const auto* Group = Event.Find("hitgroup");
			const auto* Damage = Event.Find("dmg_health");
			const auto* ArmorDamage = Event.Find("dmg_armor");
			const auto* Health = Event.Find("health");
			const auto* Weapon = Event.Find("weapon");
			if (!Players.IsValidIndex(Victim) || !Players.IsValidIndex(Attacker) || Victim == Attacker
				|| !Group || Group->Kind != C2U::FValue::EKind::Str || !Damage || Damage->Kind != C2U::FValue::EKind::Int
				|| Damage->Int <= 0 || !Weapon || Weapon->Kind != C2U::FValue::EKind::Str)
			{
				continue;
			}
			const FString WeaponKey = C2UWeaponCacheKey(C2U::ToFString(Weapon->Str));
			if (WeaponKey.IsEmpty() || WeaponKey.StartsWith(TEXT("knife")) || WeaponKey == TEXT("bayonet")
				|| WeaponKey.Contains(TEXT("grenade")) || WeaponKey == TEXT("inferno") || WeaponKey == TEXT("molotov")
				|| WeaponKey == TEXT("flashbang") || WeaponKey == TEXT("decoy") || WeaponKey == TEXT("taser")
				|| WeaponKey == TEXT("world") || WeaponKey == TEXT("c4"))
			{
				continue;
			}
			const bool bHead = Group->Str == "head";
			const bool bLeg = Group->Str == "left_leg" || Group->Str == "right_leg";
			if (!bHead && !bLeg && Group->Str != "chest" && Group->Str != "stomach"
				&& Group->Str != "left_arm" && Group->Str != "right_arm" && Group->Str != "neck")
			{
				continue;
			}
			const auto& Track = Scene->Players[Victim];
			if (Track.Ticks.empty() || Event.Tick < Track.Ticks.front() || Event.Tick > Track.Ticks.back()) { continue; }
			const auto Sample = C2U::SamplePlayer(Track, Event.Tick);
			const bool bFatal = Health && Health->Kind == C2U::FValue::EKind::Int && Health->Int == 0;
			// Remaining armor does not reveal whether the victim had a helmet. Use actual armor damage.
			const bool bArmor = ArmorDamage && ArmorDamage->Kind == C2U::FValue::EKind::Int && ArmorDamage->Int > 0;
			const auto& Sounds = HitEvents[(bFatal ? 4 : 0) | (bHead ? 2 : 0) | (bArmor ? 1 : 0)];
			const float Height = bHead ? 160.f : bLeg ? 45.f : Group->Str == "stomach" ? 92.f : 120.f;
			Cues.Add({static_cast<double>(Event.Tick), Sounds.Onlooker, EC2UReplayCue::Hit, Victim, 1.f,
				FVector(Sample.Position.X, Sample.Position.Y, Sample.Position.Z) + FVector(0, 0, Height * (1.f - 0.30f * Sample.DuckAmount)),
				Attacker, Sounds.Attacker, Sounds.Victim});
		}
		else if (Event.Name == "hegrenade_detonate")
		{
			const auto* Position = Event.Find("position");
			if (Position && Position->Kind == C2U::FValue::EKind::Vec3)
			{
				const auto& P = Position->Vec3;
				Cues.Add({static_cast<double>(Event.Tick), TEXT("BaseGrenade.Explode"), EC2UReplayCue::Explosion,
					INDEX_NONE, 1.f, FVector(P.X, P.Y, P.Z)});
			}
		}
	}
	Cues.StableSort([](const auto& A, const auto& B) { return A.Tick < B.Tick; });
	if (FParse::Param(FCommandLine::Get(), TEXT("C2UReplayAudioTrace")))
	{
		UE_LOG(LogC2UReplayAudio, Log, TEXT("Indexed %d replay audio cues"), Cues.Num());
	}
}

void AC2UReplayActor::UpdateReplayAudioView()
{
	if (!ReplayAudio || !IsValid(CombatEffects))
	{
		return;
	}
	const AActor* View = ReplayAudioView();
	if (ReplayAudio->View.Get() != View)
	{
		CombatEffects->StopReplayPovAudio();
		ReplayAudio->View = View;
	}
}

void AC2UReplayActor::AdvanceReplayAudio(double PreviousTick, bool bSeek, int32 RoundStart)
{
	if (!ReplayAudio || !IsValid(CombatEffects))
	{
		return;
	}
	UpdateReplayAudioView();
	const AActor* View = ReplayAudio->View.Get();
	const auto& Cues = ReplayAudio->Cues;
	int32& NextCue = ReplayAudio->NextCue;
	if (bSeek || !bPlaying)
	{
		NextCue = Algo::UpperBoundBy(Cues, CurrentTick, &FC2UReplayCue::Tick);
		return;
	}
	// Suppress stale cues after a frame hitch, but still consume them to preserve ordering.
	const bool bMixAudio = CombatEffects->IsOfflineAudioMixActive();
	if (bMixAudio && bCaptureAudioFirstFrame)
	{
		NextCue = Algo::UpperBoundBy(Cues, PreviousTick, &FC2UReplayCue::Tick);
	}
	const double OldestAudibleTick = bMixAudio ? PreviousTick : CurrentTick - Scene->Meta.TickRate * 0.15;
	const bool bTrace = FParse::Param(FCommandLine::Get(), TEXT("C2UReplayAudioTrace"));
	while (Cues.IsValidIndex(NextCue) && Cues[NextCue].Tick <= CurrentTick)
	{
		const int32 Seed = NextCue++;
		const FC2UReplayCue& Cue = Cues[Seed];
		if (Cue.Tick <= PreviousTick || Cue.Tick < RoundStart || Cue.Tick < OldestAudibleTick)
		{
			continue;
		}
		const bool bPlayerPov = View && Proxies.IsValidIndex(Cue.Player) && Proxies[Cue.Player].Get() == View;
		const bool bAttackerPov = View && Proxies.IsValidIndex(Cue.Attacker) && Proxies[Cue.Attacker].Get() == View;
		const bool bPov = bPlayerPov || bAttackerPov;
		const TCHAR* Event = bPlayerPov && Cue.VictimEvent ? Cue.VictimEvent
			: bAttackerPov && Cue.AttackerEvent ? Cue.AttackerEvent : Cue.Event;
		if (!bPov && (Cue.Action == EC2UReplayCue::Inspect || (Cue.Action == EC2UReplayCue::Step && Cue.Gain < 0.3f)))
		{
			continue;
		}
		const bool bPlayed = CombatEffects->PlayReplayAudio(Event, Cue.Position, Seed, bPov, Cue.Gain, ReplaySeconds(Cue.Tick));
		if (bTrace)
		{
			UE_LOG(LogC2UReplayAudio, Log, TEXT("tick=%.3f player=%d event=%s mode=%s pos=%s played=%d"),
				Cue.Tick, Cue.Player, Event, bPov ? TEXT("POV") : TEXT("world"), *Cue.Position.ToCompactString(), bPlayed);
		}
	}
}
