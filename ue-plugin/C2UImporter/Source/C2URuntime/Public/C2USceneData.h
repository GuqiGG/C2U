// C2U scene data and reader.
//
// Mirrors crates/c2u-scene/src/lib.rs. Plain standard C++ (no Unreal types) so
// it can be unit-tested outside the engine; the editor module converts it into
// actors and sequencer tracks.
//
// All spatial data is already in UE space: centimetres, X forward / Y right /
// Z up, angles in degrees with UE sign conventions.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace C2U
{
	inline constexpr const char* FormatTag = "c2u-scene";
	inline constexpr uint32_t FormatVersion = 1;

	struct FVec3f
	{
		float X = 0.f;
		float Y = 0.f;
		float Z = 0.f;
	};

	struct FSceneMeta
	{
		std::string MapName;
		float TickRate = 64.f;
		int32_t FirstTick = 0;
		int32_t LastTick = 0;
		std::string SourceDemo;
		bool bHasServerName = false;
		std::string ServerName;
		std::string Generator;
	};

	// One player's state over time. Optional columns may be empty. Other columns align with Ticks.
	struct FPlayerTrack
	{
		uint64_t SteamId = 0;
		std::string Name;
		std::vector<int32_t> Ticks;
		std::vector<FVec3f> Position;   // feet, cm
		std::vector<FVec3f> Velocity;   // cm/s
		std::vector<float> Yaw;         // degrees
		std::vector<float> Pitch;       // degrees, positive = looking up
		std::vector<float> DuckAmount;  // 0 standing .. 1 crouched
		std::vector<int32_t> Health;
		std::vector<int32_t> Armor;
		std::vector<uint8_t> Alive;     // bools stored as 0/1
		std::vector<uint8_t> Airborne;
		std::vector<uint8_t> Scoped;
		std::vector<uint8_t> Walking;
		std::vector<uint8_t> Team;      // 2 = T, 3 = CT
		std::vector<int16_t> Weapon;    // index into FScene::Weapons, -1 = none
		std::vector<std::optional<uint64_t>> Buttons; // previous movement-service button mask
		std::vector<std::optional<bool>> Reloading;
		std::vector<std::optional<bool>> HoldingLookAtWeapon;
		std::vector<std::optional<int32_t>> ClipAmmo;
		std::vector<std::optional<uint32_t>> AgentDefIndex; // raw m_nPawnCharacterDefIndex
		std::vector<std::optional<std::string>> AgentModelPath; // VPK-relative path
		std::vector<std::optional<uint64_t>> AgentModelHandle;
		std::vector<std::optional<uint32_t>> WeaponDefIndex;
		std::vector<std::optional<uint32_t>> WeaponPaintKit;
		std::vector<std::optional<uint32_t>> WeaponPaintSeed;
		std::vector<std::optional<float>> WeaponWear;
		std::vector<std::optional<int32_t>> WeaponStatTrak;
		std::vector<std::optional<std::vector<uint32_t>>> WeaponStickers;
		std::vector<std::optional<uint32_t>> GloveDefIndex;
		std::vector<std::optional<uint32_t>> GlovePaintKit;
		std::vector<std::optional<uint32_t>> GlovePaintSeed;
		std::vector<std::optional<float>> GloveWear;

		size_t Num() const { return Ticks.size(); }
	};

	struct FValue
	{
		enum class EKind : uint8_t { Nil, Bool, Int, Float, Str, Vec3 };

		EKind Kind = EKind::Nil;
		bool Bool = false;
		int64_t Int = 0;
		double Float = 0.0;
		std::string Str;
		FVec3f Vec3;
	};

	struct FEvent
	{
		int32_t Tick = 0;
		std::string Name;
		std::vector<std::pair<std::string, FValue>> Fields;

		// nullptr if the event has no such field.
		const FValue* Find(const char* FieldName) const;
	};

	struct FScene
	{
		std::string Format;
		uint32_t Version = 0;
		FSceneMeta Meta;
		std::vector<std::string> Weapons;
		std::vector<FPlayerTrack> Players;
		std::vector<FEvent> Events; // sorted by tick
	};

	// Decodes a .c2u file (MessagePack with named fields) and validates it.
	// Unknown keys are skipped so newer writers stay readable. Never throws;
	// on failure returns false and describes the problem in OutError.
	bool ReadScene(const uint8_t* Data, size_t Size, FScene& OutScene, std::string& OutError);

	// The same invariants as the Rust side's Scene::validate.
	bool ValidateScene(const FScene& Scene, std::string& OutError);

	// A player's state at an arbitrary (fractional) tick.
	struct FPlayerSample
	{
		bool bValid = false; // false only for an empty track
		FVec3f Position;
		FVec3f Velocity;
		float Yaw = 0.f;
		float Pitch = 0.f;
		float DuckAmount = 0.f;
		int32_t Health = 0;
		int32_t Armor = 0;
		bool bAlive = false;
		bool bAirborne = false;
		bool bScoped = false;
		bool bWalking = false;
		uint8_t Team = 0;
		int16_t Weapon = -1;
		std::optional<uint64_t> Buttons;
		std::optional<bool> Reloading;
		std::optional<bool> HoldingLookAtWeapon;
		std::optional<int32_t> ClipAmmo;
		std::optional<uint32_t> AgentDefIndex;
		std::optional<std::string> AgentModelPath;
		std::optional<uint64_t> AgentModelHandle;
		std::optional<uint32_t> WeaponDefIndex;
		std::optional<uint32_t> WeaponPaintKit;
		std::optional<uint32_t> WeaponPaintSeed;
		std::optional<float> WeaponWear;
		std::optional<int32_t> WeaponStatTrak;
		std::optional<std::vector<uint32_t>> WeaponStickers;
		std::optional<uint32_t> GloveDefIndex;
		std::optional<uint32_t> GlovePaintKit;
		std::optional<uint32_t> GlovePaintSeed;
		std::optional<float> GloveWear;
	};

	// Samples further apart than this many ticks are not interpolated (the
	// player was missing in between, e.g. dead or disconnected).
	inline constexpr int32_t MaxInterpGapTicks = 8;
	// A jump larger than this (cm) between neighbouring samples is a teleport
	// (round restart, respawn) and is not interpolated either.
	inline constexpr float TeleportDistanceCm = 256.f;

	// Interpolates position, velocity, view angles and duck amount between the
	// two samples around Tick; discrete state (health, team, alive, ...) comes
	// from the earlier one. Ticks outside the track clamp to its ends.
	FPlayerSample SamplePlayer(const FPlayerTrack& Track, double Tick);
}
