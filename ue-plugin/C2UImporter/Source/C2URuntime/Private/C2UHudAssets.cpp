#include "C2UHudAssets.h"

#include "C2UReplaySmoke.h"
#include "C2USceneData.h"
#include "C2USceneFile.h"
#include "C2UWeaponModel.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"

#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
#endif

#include <algorithm>
#include <charconv>

namespace
{
uint64 EventSteamId(const C2U::FEvent& Event, const char* Key)
{
	const C2U::FValue* Value = Event.Find(Key);
	if (!Value)
	{
		return 0;
	}
	if (Value->Kind == C2U::FValue::EKind::Int)
	{
		return Value->Int > 0 ? static_cast<uint64>(Value->Int) : 0;
	}
	if (Value->Kind == C2U::FValue::EKind::Str)
	{
		uint64 Id = 0;
		const char* End = Value->Str.data() + Value->Str.size();
		const auto Parsed = std::from_chars(Value->Str.data(), End, Id);
		return Parsed.ec == std::errc() && Parsed.ptr == End ? Id : 0;
	}
	return 0;
}

bool IsPlayerZoom(const C2U::FEvent& Event, const C2U::FPlayerTrack& Track)
{
	if (Event.Name != "weapon_zoom")
	{
		return false;
	}
	const uint64 Id = EventSteamId(Event, "user_steamid");
	if (Track.SteamId != 0 || Id != 0)
	{
		return Track.SteamId == Id;
	}
	const C2U::FValue* Name = Event.Find("user_name");
	return Name && Name->Kind == C2U::FValue::EKind::Str && !Track.Name.empty() && Name->Str == Track.Name;
}

bool HasSecondZoom(const C2U::FScene& Scene, const C2U::FPlayerTrack& Track, int16 Weapon, double Tick)
{
	const auto SampleEnd = std::upper_bound(Track.Ticks.begin(), Track.Ticks.end(), Tick);
	if (SampleEnd == Track.Ticks.begin())
	{
		return false;
	}

	// Look only within this uninterrupted scope. A switch, death, or missing track data
	// cannot carry an earlier zoom press into the current state.
	size_t Start = static_cast<size_t>(SampleEnd - Track.Ticks.begin() - 1);
	while (Start > 0 && Track.Alive[Start - 1] && Track.Scoped[Start - 1]
		&& Track.Weapon[Start - 1] == Weapon && Track.Ticks[Start] - Track.Ticks[Start - 1] <= C2U::MaxInterpGapTicks)
	{
		--Start;
	}

	const auto EventEnd = std::upper_bound(Scene.Events.begin(), Scene.Events.end(), Tick,
		[](double At, const C2U::FEvent& Event) { return At < Event.Tick; });
	for (auto It = EventEnd; It != Scene.Events.begin();)
	{
		--It;
		if (It->Tick <= Track.Ticks[Start])
		{
			break;
		}
		if (IsPlayerZoom(*It, Track))
		{
			return true;
		}
	}
	return false;
}
}

C2U::FReplayScope C2U::SampleReplayScope(const FScene& Scene, int32 PlayerIndex, double Tick, const FPlayerSample& Sample)
{
	if (!Sample.bValid || !Sample.bAlive || !Sample.bScoped || Sample.Weapon < 0 || PlayerIndex < 0
		|| static_cast<size_t>(Sample.Weapon) >= Scene.Weapons.size() || static_cast<size_t>(PlayerIndex) >= Scene.Players.size())
	{
		return {};
	}

	// Default zoom FOVs from the installed CS2 scripts/weapons.vdata. The dot optics on
	// AUG and SG keep their 3D viewmodel. The four sniper rifles use the HUD lens.
	const uint32 Definition = Sample.WeaponDefIndex.value_or(0);
	const FString Name = ToFString(Scene.Weapons[Sample.Weapon]);
	const FString Key = C2UWeaponCacheKey(Name);
	if (Definition == 8 || Definition == 39 || Key == TEXT("aug") || Key == TEXT("sg556"))
	{
		return {45.f, false};
	}
	const bool bAWP = Definition == 9 || Key == TEXT("awp");
	const bool bOtherSniper = Definition == 11 || Definition == 38 || Definition == 40
		|| Key == TEXT("ssg08") || Key == TEXT("ssg 08") || Key == TEXT("g3sg1") || Key == TEXT("scar20");
	if (bAWP || bOtherSniper)
	{
		const bool bSecondZoom = HasSecondZoom(Scene, Scene.Players[PlayerIndex], Sample.Weapon, Tick);
		return {bSecondZoom ? (bAWP ? 10.f : 15.f) : 40.f, true};
	}
	return {};
}

namespace
{
constexpr uint8 TerroristSide = 2;
constexpr uint8 CounterTerroristSide = 3;

uint8 ScoreSideAt(const C2U::FPlayerTrack& Track, int32 Tick)
{
	const auto End = std::upper_bound(Track.Ticks.begin(), Track.Ticks.end(), Tick);
	if (End == Track.Ticks.begin())
	{
		return 0;
	}
	const size_t Index = static_cast<size_t>(End - Track.Ticks.begin() - 1);
	return Tick - static_cast<int64>(Track.Ticks[Index]) <= C2U::MaxInterpGapTicks ? Track.Team[Index] : 0;
}
}

void C2U::FReplayScoreTimeline::Build(const FScene& Scene)
{
	Entries.Reset();
	bHasResults = false;
	FReplayScore Score;
	TSet<int64> ScoredRounds;
	std::vector<uint8> PreviousSides(Scene.Players.size());

	for (const FEvent& Event : Scene.Events)
	{
		if (Event.Name == "round_start")
		{
			int32 Switched[4] = {};
			int32 Stayed[4] = {};
			for (size_t Index = 0; Index < Scene.Players.size(); ++Index)
			{
				const uint8 Current = ScoreSideAt(Scene.Players[Index], Event.Tick);
				uint8& Previous = PreviousSides[Index];
				if (Current != TerroristSide && Current != CounterTerroristSide)
				{
					Previous = 0;
					continue;
				}
				if (Previous != 0)
				{
					++(Previous == Current ? Stayed : Switched)[Previous];
				}
				Previous = Current;
			}
			// Identify a side swap by recurring players in both cohorts, not by a fixed
			// round number (which would break with overtime and other match formats).
			if (Switched[TerroristSide] > Stayed[TerroristSide]
				&& Switched[CounterTerroristSide] > Stayed[CounterTerroristSide])
			{
				Swap(Score.T, Score.CT);
				Entries.Add({Event.Tick, Score});
			}
		}
		else if (Event.Name == "round_end")
		{
			const FValue* Winner = Event.Find("winner");
			if (!Winner || Winner->Kind != FValue::EKind::Str || (Winner->Str != "T" && Winner->Str != "CT"))
			{
				continue;
			}
			if (const FValue* Round = Event.Find("round"); Round && Round->Kind == FValue::EKind::Int && Round->Int > 0)
			{
				if (ScoredRounds.Contains(Round->Int))
				{
					continue;
				}
				ScoredRounds.Add(Round->Int);
			}
			++(Winner->Str == "T" ? Score.T : Score.CT);
			Entries.Add({Event.Tick, Score});
			bHasResults = true;
		}
	}
}

C2U::FReplayScore C2U::FReplayScoreTimeline::Sample(double Tick) const
{
	if (!FMath::IsFinite(Tick) || Entries.IsEmpty())
	{
		return {};
	}
	const FEntry* Begin = Entries.GetData();
	const FEntry* End = std::upper_bound(Begin, Begin + Entries.Num(), Tick,
		[](double At, const FEntry& Entry) { return At < Entry.Tick; });
	return End != Begin ? (End - 1)->Score : FReplayScore{};
}

#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UReplayScoreTest, "C2U.Runtime.ReplayScore",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UReplayScoreTest::RunTest(const FString& Parameters)
{
	C2U::FScene Scene;
	const auto AddRound = [&Scene](int32 Tick, const char* Name, int32 Round, const char* Winner = nullptr)
	{
		C2U::FEvent& Event = Scene.Events.emplace_back();
		Event.Tick = Tick;
		Event.Name = Name;
		C2U::FValue Number;
		Number.Kind = C2U::FValue::EKind::Int;
		Number.Int = Round;
		Event.Fields.emplace_back("round", Number);
		if (Winner)
		{
			C2U::FValue Side;
			Side.Kind = C2U::FValue::EKind::Str;
			Side.Str = Winner;
			Event.Fields.emplace_back("winner", Side);
		}
	};

	// Match the payload and tick boundaries of the imported Spirit vs HEROIC Mirage demo.
	constexpr int32 Starts[] = {1016, 9771, 16911, 23169, 29661, 37645, 48984, 57034, 64595, 70840,
		77615, 86003, 95336, 102167, 108275, 114433, 118446, 129545, 138350, 146837, 155467, 161601, 169536};
	constexpr int32 Ends[] = {9323, 16463, 22721, 29213, 37197, 48536, 56586, 64147, 70392, 77167,
		85555, 91848, 101719, 107827, 113985, 117998, 129097, 137902, 146389, 155019, 161153, 169088, 178085};
	constexpr bool TWin[] = {false, false, false, true, true, true, true, false, false, false, false, false,
		false, false, false, false, false, false, false, true, false, true, false};
	AddRound(0, "round_start", 1);
	for (int32 Index = 0; Index < UE_ARRAY_COUNT(Starts); ++Index)
	{
		AddRound(Starts[Index], "round_start", Index + 1);
		AddRound(Ends[Index], "round_end", Index + 1, TWin[Index] ? "T" : "CT");
	}
	for (const uint8 Side : {TerroristSide, CounterTerroristSide})
	{
		C2U::FPlayerTrack& Track = Scene.Players.emplace_back();
		Track.Ticks.push_back(0);
		Track.Team.push_back(Side);
		for (int32 Index = 0; Index < UE_ARRAY_COUNT(Starts); ++Index)
		{
			Track.Ticks.push_back(Starts[Index]);
			Track.Team.push_back(Index < 12 ? Side : TerroristSide + CounterTerroristSide - Side);
		}
	}

	C2U::FReplayScoreTimeline Timeline;
	Timeline.Build(Scene);
	TestTrue(TEXT("Valid round_end results enable the score"), Timeline.HasResults());
	const auto CheckScore = [this, &Timeline](double Tick, int32 T, int32 CT)
	{
		const C2U::FReplayScore Score = Timeline.Sample(Tick);
		TestEqual(FString::Printf(TEXT("T at tick %.2f"), Tick), Score.T, T);
		TestEqual(FString::Printf(TEXT("CT at tick %.2f"), Tick), Score.CT, CT);
	};
	CheckScore(9322.75, 0, 0);
	CheckScore(9323, 0, 1);
	CheckScore(95335.75, 4, 8);
	CheckScore(95336, 8, 4);
	CheckScore(101719, 8, 5);
	CheckScore(178085, 10, 13);
	CheckScore(95335.75, 4, 8); // Seek backwards across halftime.
	CheckScore(0, 0, 0);

	Scene.Events.clear();
	Scene.Players.clear();
	AddRound(10, "round_end", 1, "draw");
	AddRound(11, "round_end", 2);
	Timeline.Build(Scene);
	TestFalse(TEXT("Unknown and absent winners cannot produce a result"), Timeline.HasResults());
	CheckScore(178085, 0, 0);
	AddRound(12, "round_end", 3, "CT");
	AddRound(13, "round_end", 3, "CT");
	Timeline.Build(Scene);
	CheckScore(13, 0, 1);
	return true;
}
#endif

namespace
{
constexpr double KillLifetime = 5.0;
constexpr double ViewedPlayerKillLifetime = 7.5;
constexpr double KillFadeTime = 1.0;
constexpr int32 MaxKillRows = 5;

FString EventText(const C2U::FEvent& Event, const char* Key)
{
	const C2U::FValue* Value = Event.Find(Key);
	return Value && Value->Kind == C2U::FValue::EKind::Str ? C2U::ToFString(Value->Str) : FString();
}

bool EventFlag(const C2U::FEvent& Event, const char* Key)
{
	const C2U::FValue* Value = Event.Find(Key);
	return Value && ((Value->Kind == C2U::FValue::EKind::Bool && Value->Bool)
		|| (Value->Kind == C2U::FValue::EKind::Int && Value->Int > 0));
}

int32 FindTrack(const C2U::FScene& Scene, uint64 Id, const FString& Name)
{
	for (size_t Index = 0; Index < Scene.Players.size(); ++Index)
	{
		const C2U::FPlayerTrack& Track = Scene.Players[Index];
		if (Id != 0 ? Track.SteamId == Id : Track.SteamId == 0 && !Name.IsEmpty() && C2U::ToFString(Track.Name) == Name)
		{
			return static_cast<int32>(Index);
		}
	}
	return INDEX_NONE;
}

void ResolveParticipant(const C2U::FScene& Scene, int32 Index, int32 Tick, FString& Name, uint8& OutTeam)
{
	if (Index == INDEX_NONE)
	{
		return;
	}
	const C2U::FPlayerTrack& Track = Scene.Players[Index];
	if (Name.IsEmpty())
	{
		Name = C2U::ToFString(Track.Name);
	}
	// Team is a column on the recording timeline, including halftime team changes.
	const auto End = std::upper_bound(Track.Ticks.begin(), Track.Ticks.end(), Tick);
	if (End != Track.Ticks.begin())
	{
		OutTeam = Track.Team[End - Track.Ticks.begin() - 1];
	}
}

FString KillWeaponIcon(const C2U::FEvent& Event)
{
	FString Key = C2UWeaponCacheKey(EventText(Event, "weapon"));
	// Event data must never become a path outside the extracted equipment directory.
	if (Key.IsEmpty() || Key.Len() > 48)
	{
		return {};
	}
	for (TCHAR Character : Key)
	{
		if (!((Character >= 'a' && Character <= 'z') || (Character >= '0' && Character <= '9') || Character == '_'))
		{
			return {};
		}
	}
	return Key;
}

float SvgDimension(const FString& Root, const TCHAR* Attribute)
{
	const int32 Start = Root.Find(Attribute, ESearchCase::CaseSensitive);
	if (Start == INDEX_NONE)
	{
		return 0.f;
	}
	// The installed Panorama SVGs use unitless or px dimensions. FCString handles both.
	return FCString::Atof(*Root.Mid(Start + FCString::Strlen(Attribute)));
}
}

C2U::FReplayKillFeed C2U::SampleReplayKillFeed(const FScene& Scene, double Tick, int32 ViewedPlayer)
{
	FReplayKillFeed Rows;
	if (!FMath::IsFinite(Tick) || !FMath::IsFinite(Scene.Meta.TickRate) || Scene.Meta.TickRate <= 0.f)
	{
		return Rows;
	}

	const auto EventEnd = std::upper_bound(Scene.Events.begin(), Scene.Events.end(), Tick,
		[](double At, const FEvent& Event) { return At < Event.Tick; });
	for (auto It = EventEnd; It != Scene.Events.begin() && Rows.Num() < MaxKillRows;)
	{
		const FEvent& Event = *--It;
		const double Age = (Tick - Event.Tick) / Scene.Meta.TickRate;
		if (Age >= ViewedPlayerKillLifetime || Event.Name == "round_start")
		{
			break;
		}
		if (Event.Name != "player_death")
		{
			continue;
		}

		FReplayKill Row;
		Row.Victim = EventText(Event, "user_name");
		Row.Attacker = EventText(Event, "attacker_name");
		const uint64 VictimId = EventSteamId(Event, "user_steamid");
		const uint64 AttackerId = EventSteamId(Event, "attacker_steamid");
		const int32 Victim = FindTrack(Scene, VictimId, Row.Victim);
		const int32 Attacker = FindTrack(Scene, AttackerId, Row.Attacker);
		Row.bViewedVictim = ViewedPlayer != INDEX_NONE && ViewedPlayer == Victim;
		Row.bViewedKiller = ViewedPlayer != INDEX_NONE && ViewedPlayer == Attacker && !Row.bViewedVictim;
		const double Lifetime = Row.bViewedKiller || Row.bViewedVictim ? ViewedPlayerKillLifetime : KillLifetime;
		if (Age >= Lifetime)
		{
			continue;
		}
		ResolveParticipant(Scene, Victim, Event.Tick, Row.Victim, Row.VictimTeam);
		ResolveParticipant(Scene, Attacker, Event.Tick, Row.Attacker, Row.AttackerTeam);
		if (Row.Victim.IsEmpty())
		{
			continue;
		}

		Row.bSuicide = Attacker != INDEX_NONE && Victim == Attacker;
		Row.bSuicide |= VictimId != 0 && VictimId == AttackerId;
		if (Row.bSuicide)
		{
			Row.Attacker.Reset();
		}
		else if (!Row.Attacker.IsEmpty())
		{
			Row.Assister = EventText(Event, "assister_name");
			const int32 Assister = FindTrack(Scene, EventSteamId(Event, "assister_steamid"), Row.Assister);
			ResolveParticipant(Scene, Assister, Event.Tick, Row.Assister, Row.AssisterTeam);
		}
		Row.WeaponIcon = KillWeaponIcon(Event);
		Row.bHeadshot = EventFlag(Event, "headshot");
		Row.bFlashAssist = EventFlag(Event, "assistedflash");
		Row.bAttackerBlind = EventFlag(Event, "attackerblind");
		Row.bAttackerInAir = EventFlag(Event, "attackerinair");
		Row.bNoScope = EventFlag(Event, "noscope");
		Row.bThroughSmoke = EventFlag(Event, "thrusmoke");
		Row.bPenetrated = EventFlag(Event, "penetrated");
		Row.bRevenge = EventFlag(Event, "revenge");
		Row.bDominated = EventFlag(Event, "dominated");
		Row.AgeSeconds = Age;
		Row.Opacity = static_cast<float>(FMath::Clamp((Lifetime - Age) / KillFadeTime, 0.0, 1.0));
		Rows.Add(MoveTemp(Row));
	}
	return Rows;
}

FString C2U::LoadLocalHudImages()
{
	// Check a modifier absent from the older cache to bring existing installs forward.
	const FString DeathNotice = LoadReplayVisualAsset(TEXT("panorama/images/hud/deathnotice/inairkill.svg"),
		TEXT("panorama/images/hud/scope/*,panorama/images/hud/deathnotice/*,panorama/images/icons/equipment/*"));
	const FString Headshot = DeathNotice.IsEmpty()
		? LoadReplayVisualAsset(TEXT("panorama/images/hud/deathnotice/icon_headshot.svg"),
			TEXT("panorama/images/hud/deathnotice/icon_headshot.vsvg_c,panorama/images/hud/deathnotice/icon_suicide.vsvg_c,panorama/images/icons/equipment/*"))
		: DeathNotice;
	const FString Scope = LoadReplayVisualAsset(TEXT("panorama/images/hud/scope/scope_circle_png.png"),
		TEXT("panorama/images/hud/scope/*"));
	const FString& Reference = Headshot.IsEmpty() ? Scope : Headshot;
	return Reference.IsEmpty() ? FString() : FPaths::GetPath(FPaths::GetPath(FPaths::GetPath(Reference)));
}

FVector2f C2U::HudSvgSize(const FString& Path)
{
	const int64 FileSize = IFileManager::Get().FileSize(*Path);
	FString Svg;
	if (FileSize <= 0 || FileSize > 256 * 1024 || !FFileHelper::LoadFileToString(Svg, *Path))
	{
		return FVector2f::ZeroVector;
	}
	const int32 Start = Svg.Find(TEXT("<svg"), ESearchCase::CaseSensitive);
	const int32 End = Svg.Find(TEXT(">"), ESearchCase::CaseSensitive, ESearchDir::FromStart, Start + 1);
	if (Start == INDEX_NONE || End == INDEX_NONE)
	{
		return FVector2f::ZeroVector;
	}
	const FString Root = Svg.Mid(Start, End - Start);
	const float Width = SvgDimension(Root, TEXT("width=\""));
	const float Height = SvgDimension(Root, TEXT("height=\""));
	return Width > 0.f && Width <= 1024.f && Height > 0.f && Height <= 1024.f
		? FVector2f(Width, Height) : FVector2f(32.f, 32.f);
}
