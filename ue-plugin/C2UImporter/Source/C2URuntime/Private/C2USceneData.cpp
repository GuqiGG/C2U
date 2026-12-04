#include "C2USceneData.h"

#include "C2UMsgPack.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <functional>

namespace C2U
{
	namespace
	{
		using FReader = FMsgPackReader;

		// Reads an array, calling ReadElem(Reader, Out.emplace_back()) for each item.
		template <typename T, typename F>
		bool ReadArray(FReader& R, std::vector<T>& Out, F ReadElem)
		{
			uint32_t Count;
			if (!R.ReadArrayHeader(Count)) return false;
			// Every element takes at least one byte; don't trust a bogus length for reserve().
			Out.clear();
			Out.reserve(std::min<size_t>(Count, R.Remaining()));
			for (uint32_t I = 0; I < Count; ++I)
			{
				Out.emplace_back();
				if (!ReadElem(R, Out.back())) return false;
			}
			return true;
		}

		template <typename T, typename F>
		bool ReadOptionalArray(FReader& R, std::vector<std::optional<T>>& Out, F ReadElem)
		{
			return ReadArray(R, Out, [ReadElem](FReader& Reader, std::optional<T>& Value)
			{
				if (Reader.PeekNil()) return Reader.ReadNil();
				return std::invoke(ReadElem, Reader, Value.emplace());
			});
		}

		bool ReadVec3(FReader& R, FVec3f& Out)
		{
			uint32_t Count;
			if (!R.ReadArrayHeader(Count)) return false;
			if (Count != 3) return R.Fail("expected a 3-element vector");
			return R.ReadFloat(Out.X) && R.ReadFloat(Out.Y) && R.ReadFloat(Out.Z);
		}

		template <typename T>
		bool ReadIntAs(FReader& R, T& Out, int64_t Min, int64_t Max)
		{
			int64_t V;
			if (!R.ReadInt(V)) return false;
			if (V < Min || V > Max) return R.Fail("integer out of range");
			Out = static_cast<T>(V);
			return true;
		}

		bool ReadI32(FReader& R, int32_t& Out) { return ReadIntAs(R, Out, INT32_MIN, INT32_MAX); }
		bool ReadI16(FReader& R, int16_t& Out) { return ReadIntAs(R, Out, INT16_MIN, INT16_MAX); }
		bool ReadU8(FReader& R, uint8_t& Out) { return ReadIntAs(R, Out, 0, UINT8_MAX); }
		bool ReadU32(FReader& R, uint32_t& Out) { return ReadIntAs(R, Out, 0, UINT32_MAX); }
		bool ReadF32(FReader& R, float& Out) { return R.ReadFloat(Out); }
		bool ReadStr(FReader& R, std::string& Out) { return R.ReadString(Out); }

		bool ReadStickerIds(FReader& R, std::vector<uint32_t>& Out) { return ReadArray(R, Out, ReadU32); }

		bool ReadBoolByte(FReader& R, uint8_t& Out)
		{
			bool B;
			if (!R.ReadBool(B)) return false;
			Out = B ? 1 : 0;
			return true;
		}

		// Iterates a map with string keys; OnField returns false on error. Unknown keys must be skipped by OnField.
		template <typename F>
		bool ReadStruct(FReader& R, F OnField)
		{
			uint32_t Count;
			if (!R.ReadMapHeader(Count)) return false;
			std::string Key;
			for (uint32_t I = 0; I < Count; ++I)
			{
				if (!R.ReadString(Key)) return false;
				if (!OnField(Key)) return false;
			}
			return true;
		}

		bool ReadMeta(FReader& R, FSceneMeta& M)
		{
			return ReadStruct(R, [&](const std::string& K)
			{
				if (K == "map_name") return R.ReadString(M.MapName);
				if (K == "tick_rate") return R.ReadFloat(M.TickRate);
				if (K == "first_tick") return ReadI32(R, M.FirstTick);
				if (K == "last_tick") return ReadI32(R, M.LastTick);
				if (K == "source_demo") return R.ReadString(M.SourceDemo);
				if (K == "generator") return R.ReadString(M.Generator);
				if (K == "server_name")
				{
					if (R.PeekNil()) { M.bHasServerName = false; return R.ReadNil(); }
					M.bHasServerName = true;
					return R.ReadString(M.ServerName);
				}
				return R.Skip();
			});
		}

		bool ReadPlayer(FReader& R, FPlayerTrack& P)
		{
			return ReadStruct(R, [&](const std::string& K)
			{
				if (K == "steamid") return R.ReadUInt64(P.SteamId);
				if (K == "name") return R.ReadString(P.Name);
				if (K == "ticks") return ReadArray(R, P.Ticks, ReadI32);
				if (K == "position") return ReadArray(R, P.Position, ReadVec3);
				if (K == "velocity") return ReadArray(R, P.Velocity, ReadVec3);
				if (K == "yaw") return ReadArray(R, P.Yaw, ReadF32);
				if (K == "pitch") return ReadArray(R, P.Pitch, ReadF32);
				if (K == "duck_amount") return ReadArray(R, P.DuckAmount, ReadF32);
				if (K == "health") return ReadArray(R, P.Health, ReadI32);
				if (K == "armor") return ReadArray(R, P.Armor, ReadI32);
				if (K == "alive") return ReadArray(R, P.Alive, ReadBoolByte);
				if (K == "airborne") return ReadArray(R, P.Airborne, ReadBoolByte);
				if (K == "scoped") return ReadArray(R, P.Scoped, ReadBoolByte);
				if (K == "walking") return ReadArray(R, P.Walking, ReadBoolByte);
				if (K == "team") return ReadArray(R, P.Team, ReadU8);
				if (K == "weapon") return ReadArray(R, P.Weapon, ReadI16);
				if (K == "buttons") return ReadOptionalArray(R, P.Buttons, &FReader::ReadUInt64);
				if (K == "reloading") return ReadOptionalArray(R, P.Reloading, &FReader::ReadBool);
				if (K == "holding_look_at_weapon") return ReadOptionalArray(R, P.HoldingLookAtWeapon, &FReader::ReadBool);
				if (K == "clip_ammo") return ReadOptionalArray(R, P.ClipAmmo, ReadI32);
				if (K == "agent_def_index") return ReadOptionalArray(R, P.AgentDefIndex, ReadU32);
				if (K == "agent_model_path") return ReadOptionalArray(R, P.AgentModelPath, ReadStr);
				if (K == "agent_model_handle") return ReadOptionalArray(R, P.AgentModelHandle, &FReader::ReadUInt64);
				if (K == "weapon_def_index") return ReadOptionalArray(R, P.WeaponDefIndex, ReadU32);
				if (K == "weapon_paint_kit") return ReadOptionalArray(R, P.WeaponPaintKit, ReadU32);
				if (K == "weapon_paint_seed") return ReadOptionalArray(R, P.WeaponPaintSeed, ReadU32);
				if (K == "weapon_wear") return ReadOptionalArray(R, P.WeaponWear, ReadF32);
				if (K == "weapon_stattrak") return ReadOptionalArray(R, P.WeaponStatTrak, ReadI32);
				if (K == "weapon_stickers") return ReadOptionalArray(R, P.WeaponStickers, ReadStickerIds);
				if (K == "glove_def_index") return ReadOptionalArray(R, P.GloveDefIndex, ReadU32);
				if (K == "glove_paint_kit") return ReadOptionalArray(R, P.GlovePaintKit, ReadU32);
				if (K == "glove_paint_seed") return ReadOptionalArray(R, P.GlovePaintSeed, ReadU32);
				if (K == "glove_wear") return ReadOptionalArray(R, P.GloveWear, ReadF32);
				return R.Skip();
			});
		}

		// Event field values are serde-untagged on the Rust side: the encoding decides the kind.
		bool ReadValue(FReader& R, FValue& V)
		{
			switch (R.PeekType())
			{
			case FReader::EType::Nil: V.Kind = FValue::EKind::Nil; return R.ReadNil();
			case FReader::EType::Bool: V.Kind = FValue::EKind::Bool; return R.ReadBool(V.Bool);
			case FReader::EType::Int: V.Kind = FValue::EKind::Int; return R.ReadInt(V.Int);
			case FReader::EType::Float: V.Kind = FValue::EKind::Float; return R.ReadNumber(V.Float);
			case FReader::EType::Str: V.Kind = FValue::EKind::Str; return R.ReadString(V.Str);
			case FReader::EType::Array: V.Kind = FValue::EKind::Vec3; return ReadVec3(R, V.Vec3);
			default:
				// Unknown kinds from a newer writer: keep the event, drop the value.
				V.Kind = FValue::EKind::Nil;
				return R.Skip();
			}
		}

		bool ReadEvent(FReader& R, FEvent& E)
		{
			return ReadStruct(R, [&](const std::string& K)
			{
				if (K == "tick") return ReadI32(R, E.Tick);
				if (K == "name") return R.ReadString(E.Name);
				if (K == "fields")
				{
					uint32_t Count;
					if (!R.ReadMapHeader(Count)) return false;
					E.Fields.clear();
					E.Fields.reserve(std::min<size_t>(Count, R.Remaining()));
					for (uint32_t I = 0; I < Count; ++I)
					{
						E.Fields.emplace_back();
						if (!R.ReadString(E.Fields.back().first)) return false;
						if (!ReadValue(R, E.Fields.back().second)) return false;
					}
					return true;
				}
				return R.Skip();
			});
		}

		bool ReadSceneRoot(FReader& R, FScene& S)
		{
			return ReadStruct(R, [&](const std::string& K)
			{
				if (K == "format") return R.ReadString(S.Format);
				if (K == "version")
				{
					int64_t V;
					if (!R.ReadInt(V)) return false;
					if (V < 0 || V > UINT32_MAX) return R.Fail("bad version");
					S.Version = static_cast<uint32_t>(V);
					// Bail out before decoding a layout we may not understand.
					if (S.Version != FormatVersion)
					{
						return R.Fail("unsupported scene version " + std::to_string(S.Version) +
							" (this plugin reads version " + std::to_string(FormatVersion) + ")");
					}
					return true;
				}
				if (K == "meta") return ReadMeta(R, S.Meta);
				if (K == "weapons") return ReadArray(R, S.Weapons, ReadStr);
				if (K == "players") return ReadArray(R, S.Players, ReadPlayer);
				if (K == "events") return ReadArray(R, S.Events, ReadEvent);
				return R.Skip();
			});
		}
	}

	const FValue* FEvent::Find(const char* FieldName) const
	{
		for (const auto& Field : Fields)
		{
			if (Field.first == FieldName) return &Field.second;
		}
		return nullptr;
	}

	bool ReadScene(const uint8_t* Data, size_t Size, FScene& OutScene, std::string& OutError)
	{
		OutScene = FScene();
		FReader R(Data, Size);
		if (!ReadSceneRoot(R, OutScene))
		{
			OutError = R.GetError();
			return false;
		}
		if (!R.AtEnd())
		{
			OutError = "trailing bytes after scene (at byte " + std::to_string(R.Offset()) + ")";
			return false;
		}
		return ValidateScene(OutScene, OutError);
	}

	bool ValidateScene(const FScene& S, std::string& OutError)
	{
		if (S.Format != FormatTag)
		{
			OutError = "not a C2U scene (format = \"" + S.Format + "\")";
			return false;
		}
		if (S.Version != FormatVersion)
		{
			OutError = "unsupported scene version " + std::to_string(S.Version);
			return false;
		}
		for (const FPlayerTrack& P : S.Players)
		{
			const size_t N = P.Ticks.size();
			const std::pair<const char*, size_t> Columns[] = {
				{"position", P.Position.size()}, {"velocity", P.Velocity.size()},
				{"yaw", P.Yaw.size()}, {"pitch", P.Pitch.size()},
				{"duck_amount", P.DuckAmount.size()}, {"health", P.Health.size()},
				{"armor", P.Armor.size()}, {"alive", P.Alive.size()},
				{"airborne", P.Airborne.size()}, {"scoped", P.Scoped.size()},
				{"walking", P.Walking.size()}, {"team", P.Team.size()},
				{"weapon", P.Weapon.size()},
				{"buttons", P.Buttons.empty() ? N : P.Buttons.size()},
				{"reloading", P.Reloading.empty() ? N : P.Reloading.size()},
				{"holding_look_at_weapon", P.HoldingLookAtWeapon.empty() ? N : P.HoldingLookAtWeapon.size()},
				{"clip_ammo", P.ClipAmmo.empty() ? N : P.ClipAmmo.size()},
				{"agent_def_index", P.AgentDefIndex.empty() ? N : P.AgentDefIndex.size()},
				{"agent_model_path", P.AgentModelPath.empty() ? N : P.AgentModelPath.size()},
				{"agent_model_handle", P.AgentModelHandle.empty() ? N : P.AgentModelHandle.size()},
				{"weapon_def_index", P.WeaponDefIndex.empty() ? N : P.WeaponDefIndex.size()},
				{"weapon_paint_kit", P.WeaponPaintKit.empty() ? N : P.WeaponPaintKit.size()},
				{"weapon_paint_seed", P.WeaponPaintSeed.empty() ? N : P.WeaponPaintSeed.size()},
				{"weapon_wear", P.WeaponWear.empty() ? N : P.WeaponWear.size()},
				{"weapon_stattrak", P.WeaponStatTrak.empty() ? N : P.WeaponStatTrak.size()},
				{"weapon_stickers", P.WeaponStickers.empty() ? N : P.WeaponStickers.size()},
				{"glove_def_index", P.GloveDefIndex.empty() ? N : P.GloveDefIndex.size()},
				{"glove_paint_kit", P.GlovePaintKit.empty() ? N : P.GlovePaintKit.size()},
				{"glove_paint_seed", P.GlovePaintSeed.empty() ? N : P.GlovePaintSeed.size()},
				{"glove_wear", P.GloveWear.empty() ? N : P.GloveWear.size()},
			};
			for (const auto& Column : Columns)
			{
				if (Column.second != N)
				{
					OutError = "player " + P.Name + ": column `" + Column.first + "` has " +
						std::to_string(Column.second) + " rows, `ticks` has " + std::to_string(N);
					return false;
				}
			}
			for (size_t I = 1; I < N; ++I)
			{
				if (P.Ticks[I - 1] >= P.Ticks[I])
				{
					OutError = "player " + P.Name + ": ticks not strictly increasing";
					return false;
				}
			}
			for (int16_t W : P.Weapon)
			{
				if (W < -1 || W >= static_cast<int64_t>(S.Weapons.size()))
				{
					OutError = "player " + P.Name + ": weapon index " + std::to_string(W) + " out of range";
					return false;
				}
			}
		}
		for (size_t I = 1; I < S.Events.size(); ++I)
		{
			if (S.Events[I - 1].Tick > S.Events[I].Tick)
			{
				OutError = "events not sorted by tick";
				return false;
			}
		}
		return true;
	}
	namespace
	{
		FPlayerSample SampleAt(const FPlayerTrack& T, size_t I)
		{
			FPlayerSample S;
			S.bValid = true;
			S.Position = T.Position[I];
			S.Velocity = T.Velocity[I];
			S.Yaw = T.Yaw[I];
			S.Pitch = T.Pitch[I];
			S.DuckAmount = T.DuckAmount[I];
			S.Health = T.Health[I];
			S.Armor = T.Armor[I];
			S.bAlive = T.Alive[I] != 0;
			S.bAirborne = T.Airborne[I] != 0;
			S.bScoped = T.Scoped[I] != 0;
			S.bWalking = T.Walking[I] != 0;
			S.Team = T.Team[I];
			S.Weapon = T.Weapon[I];
			if (!T.Buttons.empty()) S.Buttons = T.Buttons[I];
			if (!T.Reloading.empty()) S.Reloading = T.Reloading[I];
			if (!T.HoldingLookAtWeapon.empty()) S.HoldingLookAtWeapon = T.HoldingLookAtWeapon[I];
			if (!T.ClipAmmo.empty()) S.ClipAmmo = T.ClipAmmo[I];
			if (!T.AgentDefIndex.empty()) S.AgentDefIndex = T.AgentDefIndex[I];
			if (!T.AgentModelPath.empty()) S.AgentModelPath = T.AgentModelPath[I];
			if (!T.AgentModelHandle.empty()) S.AgentModelHandle = T.AgentModelHandle[I];
			if (!T.WeaponDefIndex.empty()) S.WeaponDefIndex = T.WeaponDefIndex[I];
			if (!T.WeaponPaintKit.empty()) S.WeaponPaintKit = T.WeaponPaintKit[I];
			if (!T.WeaponPaintSeed.empty()) S.WeaponPaintSeed = T.WeaponPaintSeed[I];
			if (!T.WeaponWear.empty()) S.WeaponWear = T.WeaponWear[I];
			if (!T.WeaponStatTrak.empty()) S.WeaponStatTrak = T.WeaponStatTrak[I];
			if (!T.WeaponStickers.empty()) S.WeaponStickers = T.WeaponStickers[I];
			if (!T.GloveDefIndex.empty()) S.GloveDefIndex = T.GloveDefIndex[I];
			if (!T.GlovePaintKit.empty()) S.GlovePaintKit = T.GlovePaintKit[I];
			if (!T.GlovePaintSeed.empty()) S.GlovePaintSeed = T.GlovePaintSeed[I];
			if (!T.GloveWear.empty()) S.GloveWear = T.GloveWear[I];
			return S;
		}

		float Lerp(float A, float B, float Alpha) { return A + (B - A) * Alpha; }

		FVec3f Lerp(const FVec3f& A, const FVec3f& B, float Alpha)
		{
			return {Lerp(A.X, B.X, Alpha), Lerp(A.Y, B.Y, Alpha), Lerp(A.Z, B.Z, Alpha)};
		}

		// Interpolates angles in degrees the short way round, result in (-180, 180].
		float LerpAngle(float A, float B, float Alpha)
		{
			float Delta = std::fmod(B - A, 360.f);
			if (Delta > 180.f) Delta -= 360.f;
			if (Delta < -180.f) Delta += 360.f;
			float Out = std::fmod(A + Delta * Alpha, 360.f);
			if (Out > 180.f) Out -= 360.f;
			if (Out <= -180.f) Out += 360.f;
			return Out;
		}

		float DistanceSquared(const FVec3f& A, const FVec3f& B)
		{
			const float DX = A.X - B.X, DY = A.Y - B.Y, DZ = A.Z - B.Z;
			return DX * DX + DY * DY + DZ * DZ;
		}
	}

	FPlayerSample SamplePlayer(const FPlayerTrack& T, double Tick)
	{
		const size_t N = T.Num();
		if (N == 0) return FPlayerSample();
		if (Tick <= T.Ticks.front()) return SampleAt(T, 0);
		if (Tick >= T.Ticks.back()) return SampleAt(T, N - 1);

		// First sample strictly after Tick; the one before it is <= Tick.
		const size_t Hi = static_cast<size_t>(
			std::upper_bound(T.Ticks.begin(), T.Ticks.end(), Tick,
				[](double Value, int32_t Element) { return Value < static_cast<double>(Element); }) -
			T.Ticks.begin());
		const size_t Lo = Hi - 1;

		FPlayerSample Out = SampleAt(T, Lo);
		const int32_t Gap = T.Ticks[Hi] - T.Ticks[Lo];
		const bool bSameLife = (T.Alive[Lo] != 0) == (T.Alive[Hi] != 0);
		const bool bTeleport = DistanceSquared(T.Position[Lo], T.Position[Hi]) > TeleportDistanceCm * TeleportDistanceCm;
		if (Gap > MaxInterpGapTicks || !bSameLife || bTeleport)
		{
			return Out;
		}

		const float Alpha = static_cast<float>((Tick - T.Ticks[Lo]) / Gap);
		Out.Position = Lerp(T.Position[Lo], T.Position[Hi], Alpha);
		Out.Velocity = Lerp(T.Velocity[Lo], T.Velocity[Hi], Alpha);
		Out.Yaw = LerpAngle(T.Yaw[Lo], T.Yaw[Hi], Alpha);
		Out.Pitch = Lerp(T.Pitch[Lo], T.Pitch[Hi], Alpha);
		Out.DuckAmount = Lerp(T.DuckAmount[Lo], T.DuckAmount[Hi], Alpha);
		return Out;
	}
}
