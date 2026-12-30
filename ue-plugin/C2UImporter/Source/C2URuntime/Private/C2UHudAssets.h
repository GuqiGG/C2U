#pragma once

#include "CoreMinimal.h"

namespace C2U
{
	struct FScene;
	struct FPlayerSample;

	struct FReplayScope
	{
		float FieldOfView = 90.f;
		bool bSniperOverlay = false;

		bool HasOverlay() const { return bSniperOverlay; }
	};

	// The camera and HUD share a sample of the same recorded tick. No presentation state is stored.
	FReplayScope SampleReplayScope(const FScene& Scene, int32 PlayerIndex, double Tick, const FPlayerSample& Sample);

	struct FReplayScore
	{
		int32 T = 0;
		int32 CT = 0;
	};

	// Scores are indexed by current side, not by the team's starting side.
	class FReplayScoreTimeline
	{
	public:
		void Build(const FScene& Scene);
		FReplayScore Sample(double Tick) const;
		bool HasResults() const { return bHasResults; }

	private:
		struct FEntry
		{
			int32 Tick;
			FReplayScore Score;
		};
		TArray<FEntry> Entries;
		bool bHasResults = false;
	};

	struct FReplayKill
	{
		FString Attacker;
		FString Assister;
		FString Victim;
		FString WeaponIcon;
		uint8 AttackerTeam = 0;
		uint8 AssisterTeam = 0;
		uint8 VictimTeam = 0;
		double AgeSeconds = 0.0;
		float Opacity = 1.f;
		bool bHeadshot = false;
		bool bSuicide = false;
		bool bViewedKiller = false;
		bool bViewedVictim = false;
		bool bFlashAssist = false;
		bool bAttackerBlind = false;
		bool bAttackerInAir = false;
		bool bNoScope = false;
		bool bThroughSmoke = false;
		bool bPenetrated = false;
		bool bRevenge = false;
		bool bDominated = false;
	};

	using FReplayKillFeed = TArray<FReplayKill, TInlineAllocator<5>>;
	FReplayKillFeed SampleReplayKillFeed(const FScene& Scene, double Tick, int32 ViewedPlayer);

	// Absolute directory corresponding to panorama/images inside the locally extracted VPK.
	FString LoadLocalHudImages();
	FVector2f HudSvgSize(const FString& Path);
}
