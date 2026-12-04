// Standalone test for the plugin's .c2u reader (no Unreal Engine needed).
//
// Build and run: ue-plugin/tests/run_tests.ps1
// Usage: scene_reader_test <scene.c2u> [expected.json-summary]
//
// 1. Decodes the given scene and prints a summary (compared against the
//    Rust side's output by run_tests.ps1).
// 2. Feeds every truncation and many corruptions of the file to the reader
//    and checks it fails cleanly instead of crashing.

#include "C2USceneData.h"
#include "C2USolar.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <random>
#include <vector>

using namespace C2U;

static int Failures = 0;

#define EXPECT(Cond)                                                        \
	do                                                                      \
	{                                                                       \
		if (!(Cond))                                                        \
		{                                                                   \
			std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #Cond);     \
			++Failures;                                                     \
		}                                                                   \
	} while (0)

static void PrintSummary(const FScene& S)
{
	std::printf("map=%s\n", S.Meta.MapName.c_str());
	std::printf("tick_rate=%g first_tick=%d last_tick=%d\n", S.Meta.TickRate, S.Meta.FirstTick, S.Meta.LastTick);
	std::printf("server=%s\n", S.Meta.bHasServerName ? S.Meta.ServerName.c_str() : "<none>");
	std::printf("weapons=%zu players=%zu events=%zu\n", S.Weapons.size(), S.Players.size(), S.Events.size());
	for (const FPlayerTrack& P : S.Players)
	{
		std::printf("player steamid=%llu samples=%zu\n", static_cast<unsigned long long>(P.SteamId), P.Num());
	}
	if (!S.Players.empty() && S.Players[0].Num() > 1000)
	{
		const FPlayerTrack& P = S.Players[0];
		const size_t I = 1000;
		std::printf("p0[1000] tick=%d pos=%.3f,%.3f,%.3f yaw=%.3f pitch=%.3f hp=%d team=%d weapon=%d alive=%d\n",
			P.Ticks[I], P.Position[I].X, P.Position[I].Y, P.Position[I].Z, P.Yaw[I], P.Pitch[I],
			P.Health[I], P.Team[I], P.Weapon[I], P.Alive[I]);
	}
	for (const FEvent& E : S.Events)
	{
		if (E.Name == "smokegrenade_detonate")
		{
			const FValue* Pos = E.Find("position");
			const FValue* User = E.Find("user_name");
			if (Pos && Pos->Kind == FValue::EKind::Vec3)
			{
				std::printf("smoke tick=%d pos=%.3f,%.3f,%.3f user_is_str=%d\n", E.Tick, Pos->Vec3.X, Pos->Vec3.Y,
					Pos->Vec3.Z, User && User->Kind == FValue::EKind::Str);
			}
			break;
		}
	}
	for (const FEvent& E : S.Events)
	{
		if (E.Name == "player_death")
		{
			const FValue* Hs = E.Find("headshot");
			const FValue* Dmg = E.Find("dmg_health");
			const FValue* Dist = E.Find("distance");
			std::printf("death tick=%d headshot=%d dmg=%lld distance=%.3f\n", E.Tick,
				Hs && Hs->Kind == FValue::EKind::Bool && Hs->Bool,
				Dmg && Dmg->Kind == FValue::EKind::Int ? static_cast<long long>(Dmg->Int) : -1LL,
				Dist && Dist->Kind == FValue::EKind::Float ? Dist->Float : -1.0);
			break;
		}
	}
}

static void FuzzTruncations(const std::vector<uint8_t>& Bytes)
{
	// Every prefix shorter than the file must be rejected. Checking all prefixes of a
	// 30 MB file is slow, so test all short ones and a spread of long ones.
	size_t Tested = 0;
	for (size_t Len = 0; Len < Bytes.size(); Len = Len < 4096 ? Len + 1 : Len + Bytes.size() / 97 + 1)
	{
		FScene S;
		std::string Err;
		EXPECT(!ReadScene(Bytes.data(), Len, S, Err));
		EXPECT(!Err.empty());
		++Tested;
	}
	std::printf("truncation: %zu prefixes rejected cleanly\n", Tested);
}

static void FuzzCorruptions(const std::vector<uint8_t>& Bytes)
{
	// Flip random bytes near the start (where the structure lives) and anywhere.
	// The reader may accept or reject the result; it just must not crash or hang.
	std::mt19937 Rng(12345);
	const size_t Head = std::min<size_t>(Bytes.size(), 65536);
	int Accepted = 0;
	const int Rounds = 300;
	for (int Round = 0; Round < Rounds; ++Round)
	{
		std::vector<uint8_t> Copy(Bytes.begin(), Bytes.begin() + static_cast<std::ptrdiff_t>(Head));
		for (int Flip = 0; Flip < 1 + Round % 8; ++Flip)
		{
			Copy[Rng() % Copy.size()] = static_cast<uint8_t>(Rng());
		}
		FScene S;
		std::string Err;
		Accepted += ReadScene(Copy.data(), Copy.size(), S, Err) ? 1 : 0;
	}
	std::printf("corruption: %d rounds survived (%d accepted)\n", Rounds, Accepted);
}

static void TestHandBuilt()
{
	// {"format":"c2u-scene","version":2} must be refused with a version error.
	const uint8_t V2[] = {0x82, 0xa6, 'f', 'o', 'r', 'm', 'a', 't', 0xa9, 'c', '2', 'u', '-', 's', 'c', 'e', 'n', 'e',
		0xa7, 'v', 'e', 'r', 's', 'i', 'o', 'n', 0x02};
	FScene S;
	std::string Err;
	EXPECT(!ReadScene(V2, sizeof V2, S, Err));
	EXPECT(Err.find("version") != std::string::npos);

	// Minimal valid scene with an unknown extra key, which must be skipped.
	const uint8_t Min[] = {0x83, 0xa6, 'f', 'o', 'r', 'm', 'a', 't', 0xa9, 'c', '2', 'u', '-', 's', 'c', 'e', 'n', 'e',
		0xa7, 'v', 'e', 'r', 's', 'i', 'o', 'n', 0x01,
		0xa5, 'e', 'x', 't', 'r', 'a', 0x92, 0x81, 0xa1, 'k', 0xc3, 0xcb, 0, 0, 0, 0, 0, 0, 0, 0};
	Err.clear();
	EXPECT(ReadScene(Min, sizeof Min, S, Err));
	EXPECT(Err.empty());

	// Wrong format tag.
	const uint8_t Bad[] = {0x82, 0xa6, 'f', 'o', 'r', 'm', 'a', 't', 0xa3, 'x', 'y', 'z',
		0xa7, 'v', 'e', 'r', 's', 'i', 'o', 'n', 0x01};
	EXPECT(!ReadScene(Bad, sizeof Bad, S, Err));
}

static bool Near(float A, float B, float Eps = 1e-3f)
{
	return A > B - Eps && A < B + Eps;
}

static void TestSampling()
{
	FPlayerTrack T;
	auto Push = [&T](int32_t Tick, FVec3f Pos, float Yaw, bool bAlive, int32_t Hp)
	{
		T.Ticks.push_back(Tick);
		T.Position.push_back(Pos);
		T.Velocity.push_back({});
		T.Yaw.push_back(Yaw);
		T.Pitch.push_back(0.f);
		T.DuckAmount.push_back(0.f);
		T.Health.push_back(Hp);
		T.Armor.push_back(0);
		T.Alive.push_back(bAlive ? 1 : 0);
		T.Airborne.push_back(0);
		T.Scoped.push_back(0);
		T.Walking.push_back(0);
		T.Team.push_back(2);
		T.Weapon.push_back(-1);
	};
	Push(10, {0, 0, 0}, 170.f, true, 100);
	Push(11, {10, 20, 0}, -170.f, true, 90);    // yaw wraps through 180
	Push(12, {2000, 0, 0}, 0.f, true, 90);      // teleport
	Push(30, {2000, 100, 0}, 0.f, true, 90);    // long gap
	Push(31, {2000, 110, 0}, 0.f, false, 0);    // died

	EXPECT(!SamplePlayer(FPlayerTrack(), 5.0).bValid);

	FPlayerSample S = SamplePlayer(T, 10.5);
	EXPECT(S.bValid);
	EXPECT(Near(S.Position.X, 5.f) && Near(S.Position.Y, 10.f));
	EXPECT(Near(S.Yaw, 180.f) || Near(S.Yaw, -180.f)); // short way, not through 0
	EXPECT(S.Health == 100);                         // discrete state from the earlier sample

	S = SamplePlayer(T, 10.25);
	EXPECT(Near(S.Yaw, 175.f));

	S = SamplePlayer(T, 11.5); // teleport: hold the earlier sample
	EXPECT(Near(S.Position.X, 10.f));

	S = SamplePlayer(T, 20.0); // gap of 18 ticks: hold
	EXPECT(Near(S.Position.X, 2000.f) && Near(S.Position.Y, 0.f));

	S = SamplePlayer(T, 30.5); // alive -> dead: hold
	EXPECT(S.bAlive && Near(S.Position.Y, 100.f));

	EXPECT(Near(SamplePlayer(T, -100.0).Position.X, 0.f)); // clamps
	S = SamplePlayer(T, 1000.0);
	EXPECT(!S.bAlive && Near(S.Position.Y, 110.f));

	S = SamplePlayer(T, 11.0); // exact tick
	EXPECT(Near(S.Position.X, 10.f) && S.Health == 90);
}

static void TestSolar()
{
	// Equinox (day 80), equator, noon: sun straight overhead.
	EXPECT(Near(static_cast<float>(ComputeSunPosition(0.0, 80, 12.0).ElevationDeg), 90.f, 1.0f));

	// 40N at the equinox: noon elevation = 90 - 40 = 50, due south.
	FSkyPosition S = ComputeSunPosition(40.0, 80, 12.0);
	EXPECT(Near(static_cast<float>(S.ElevationDeg), 50.f, 1.0f));
	EXPECT(Near(static_cast<float>(S.AzimuthDeg), 180.f, 1.0f));

	// Equinox sunrise ~6:00 due east, sunset ~18:00 due west.
	S = ComputeSunPosition(40.0, 80, 6.0);
	EXPECT(Near(static_cast<float>(S.ElevationDeg), 0.f, 1.5f) && Near(static_cast<float>(S.AzimuthDeg), 90.f, 2.0f));
	S = ComputeSunPosition(40.0, 80, 18.0);
	EXPECT(Near(static_cast<float>(S.ElevationDeg), 0.f, 1.5f) && Near(static_cast<float>(S.AzimuthDeg), 270.f, 2.0f));

	// Midsummer (day 172) at 31.6N (Marrakesh): noon elevation = 90 - 31.6 + 23.44 = 81.8.
	EXPECT(Near(static_cast<float>(ComputeSunPosition(31.6, 172, 12.0).ElevationDeg), 81.8f, 1.0f));

	// Midnight: sun well below the horizon, moon up.
	EXPECT(ComputeSunPosition(31.6, 172, 0.0).ElevationDeg < -30.0);
	EXPECT(ComputeMoonPosition(31.6, 172, 0.0).ElevationDeg > 30.0);

	// Southern hemisphere at noon: the sun is due north.
	EXPECT(Near(static_cast<float>(ComputeSunPosition(-33.9, 172, 12.0).AzimuthDeg), 0.f, 1.0f) ||
		Near(static_cast<float>(ComputeSunPosition(-33.9, 172, 12.0).AzimuthDeg), 360.f, 1.0f));

	// Morning is east of the meridian, afternoon west.
	EXPECT(ComputeSunPosition(31.6, 172, 9.0).AzimuthDeg < 180.0);
	EXPECT(ComputeSunPosition(31.6, 172, 15.0).AzimuthDeg > 180.0);
}

int main(int Argc, char** Argv)
{
	TestHandBuilt();
	TestSampling();
	TestSolar();

	if (Argc >= 2)
	{
		std::ifstream In(Argv[1], std::ios::binary);
		if (!In)
		{
			std::printf("cannot open %s\n", Argv[1]);
			return 2;
		}
		std::vector<uint8_t> Bytes((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
		FScene S;
		std::string Err;
		const bool Ok = ReadScene(Bytes.data(), Bytes.size(), S, Err);
		EXPECT(Ok);
		if (!Ok)
		{
			std::printf("read error: %s\n", Err.c_str());
		}
		else
		{
			PrintSummary(S);
		}
		FuzzTruncations(Bytes);
		FuzzCorruptions(Bytes);
	}

	std::printf(Failures == 0 ? "ALL PASSED\n" : "%d FAILURE(S)\n", Failures);
	return Failures == 0 ? 0 : 1;
}
