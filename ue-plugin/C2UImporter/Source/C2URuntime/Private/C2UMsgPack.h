// Minimal bounds-checked MessagePack reader, just what .c2u files need.
// Spec: https://github.com/msgpack/msgpack/blob/master/spec.md

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace C2U
{
	class FMsgPackReader
	{
	public:
		FMsgPackReader(const uint8_t* InData, size_t InSize)
			: Data(InData), Size(InSize)
		{
		}

		bool Ok() const { return Error.empty(); }
		const std::string& GetError() const { return Error; }
		size_t Offset() const { return Pos; }
		size_t Remaining() const { return Size - Pos; }
		bool AtEnd() const { return Pos == Size; }

		bool Fail(const std::string& Message)
		{
			if (Error.empty())
			{
				Error = Message + " (at byte " + std::to_string(Pos) + ")";
			}
			return false;
		}

		bool PeekNil()
		{
			return Ok() && Pos < Size && Data[Pos] == 0xc0;
		}

		bool ReadNil()
		{
			uint8_t B;
			if (!Byte(B)) return false;
			return B == 0xc0 || Fail("expected nil");
		}

		bool ReadMapHeader(uint32_t& OutCount)
		{
			uint8_t B;
			if (!Byte(B)) return false;
			if ((B & 0xf0) == 0x80) { OutCount = B & 0x0f; return true; }
			if (B == 0xde) { uint16_t N; if (!BigEndian(N)) return false; OutCount = N; return true; }
			if (B == 0xdf) { return BigEndian(OutCount); }
			return Fail("expected map");
		}

		bool ReadArrayHeader(uint32_t& OutCount)
		{
			uint8_t B;
			if (!Byte(B)) return false;
			if ((B & 0xf0) == 0x90) { OutCount = B & 0x0f; return true; }
			if (B == 0xdc) { uint16_t N; if (!BigEndian(N)) return false; OutCount = N; return true; }
			if (B == 0xdd) { return BigEndian(OutCount); }
			return Fail("expected array");
		}

		bool ReadString(std::string& Out)
		{
			uint8_t B;
			if (!Byte(B)) return false;
			uint32_t Len = 0;
			if ((B & 0xe0) == 0xa0) { Len = B & 0x1f; }
			else if (B == 0xd9) { uint8_t N; if (!Byte(N)) return false; Len = N; }
			else if (B == 0xda) { uint16_t N; if (!BigEndian(N)) return false; Len = N; }
			else if (B == 0xdb) { if (!BigEndian(Len)) return false; }
			else { return Fail("expected string"); }
			if (Len > Remaining()) return Fail("string runs past end of file");
			Out.assign(reinterpret_cast<const char*>(Data + Pos), Len);
			Pos += Len;
			return true;
		}

		bool ReadBool(bool& Out)
		{
			uint8_t B;
			if (!Byte(B)) return false;
			if (B == 0xc2) { Out = false; return true; }
			if (B == 0xc3) { Out = true; return true; }
			return Fail("expected bool");
		}

		// Any integer encoding that fits in int64.
		bool ReadInt(int64_t& Out)
		{
			uint8_t B;
			if (!Byte(B)) return false;
			if (B <= 0x7f) { Out = B; return true; }
			if (B >= 0xe0) { Out = static_cast<int8_t>(B); return true; }
			switch (B)
			{
			case 0xcc: { uint8_t V; if (!Byte(V)) return false; Out = V; return true; }
			case 0xcd: { uint16_t V; if (!BigEndian(V)) return false; Out = V; return true; }
			case 0xce: { uint32_t V; if (!BigEndian(V)) return false; Out = V; return true; }
			case 0xcf:
			{
				uint64_t V;
				if (!BigEndian(V)) return false;
				if (V > static_cast<uint64_t>(INT64_MAX)) return Fail("integer too large");
				Out = static_cast<int64_t>(V);
				return true;
			}
			case 0xd0: { uint8_t V; if (!Byte(V)) return false; Out = static_cast<int8_t>(V); return true; }
			case 0xd1: { uint16_t V; if (!BigEndian(V)) return false; Out = static_cast<int16_t>(V); return true; }
			case 0xd2: { uint32_t V; if (!BigEndian(V)) return false; Out = static_cast<int32_t>(V); return true; }
			case 0xd3: { uint64_t V; if (!BigEndian(V)) return false; Out = static_cast<int64_t>(V); return true; }
			default: return Fail("expected integer");
			}
		}

		// Any non-negative integer encoding (for SteamIDs, which may exceed int64 in theory).
		bool ReadUInt64(uint64_t& Out)
		{
			if (Ok() && Pos < Size && Data[Pos] == 0xcf)
			{
				++Pos;
				return BigEndian(Out);
			}
			int64_t V;
			if (!ReadInt(V)) return false;
			if (V < 0) return Fail("expected unsigned integer");
			Out = static_cast<uint64_t>(V);
			return true;
		}

		// float32, float64, or an integer.
		bool ReadNumber(double& Out)
		{
			if (!Ok() || Pos >= Size) return Fail("unexpected end of file");
			const uint8_t B = Data[Pos];
			if (B == 0xca)
			{
				++Pos;
				uint32_t Bits;
				if (!BigEndian(Bits)) return false;
				float F;
				std::memcpy(&F, &Bits, sizeof F);
				Out = F;
				return true;
			}
			if (B == 0xcb)
			{
				++Pos;
				uint64_t Bits;
				if (!BigEndian(Bits)) return false;
				std::memcpy(&Out, &Bits, sizeof Out);
				return true;
			}
			int64_t I;
			if (!ReadInt(I)) return false;
			Out = static_cast<double>(I);
			return true;
		}

		bool ReadFloat(float& Out)
		{
			double D;
			if (!ReadNumber(D)) return false;
			Out = static_cast<float>(D);
			return true;
		}

		enum class EType : uint8_t { Nil, Bool, Int, Float, Str, Bin, Array, Map, Ext, Invalid };

		EType PeekType() const
		{
			if (!Ok() || Pos >= Size) return EType::Invalid;
			const uint8_t B = Data[Pos];
			if (B <= 0x7f || B >= 0xe0) return EType::Int;
			if (B <= 0x8f) return EType::Map;
			if (B <= 0x9f) return EType::Array;
			if (B <= 0xbf) return EType::Str;
			switch (B)
			{
			case 0xc0: return EType::Nil;
			case 0xc2: case 0xc3: return EType::Bool;
			case 0xc4: case 0xc5: case 0xc6: return EType::Bin;
			case 0xc7: case 0xc8: case 0xc9: return EType::Ext;
			case 0xca: case 0xcb: return EType::Float;
			case 0xd4: case 0xd5: case 0xd6: case 0xd7: case 0xd8: return EType::Ext;
			case 0xd9: case 0xda: case 0xdb: return EType::Str;
			case 0xdc: case 0xdd: return EType::Array;
			case 0xde: case 0xdf: return EType::Map;
			default:
				if (B >= 0xcc && B <= 0xd3) return EType::Int;
				return EType::Invalid; // 0xc1 is never used
			}
		}

		// Skips one complete value of any type.
		bool Skip(int Depth = 0)
		{
			if (Depth > 64) return Fail("nesting too deep");
			uint8_t B;
			if (!Byte(B)) return false;
			if (B <= 0x7f || B >= 0xe0 || B == 0xc0 || B == 0xc2 || B == 0xc3) return true;
			if ((B & 0xf0) == 0x80) return SkipItems(static_cast<uint64_t>(B & 0x0f) * 2, Depth);
			if ((B & 0xf0) == 0x90) return SkipItems(B & 0x0f, Depth);
			if ((B & 0xe0) == 0xa0) return Advance(B & 0x1f);
			switch (B)
			{
			case 0xcc: case 0xd0: return Advance(1);
			case 0xcd: case 0xd1: return Advance(2);
			case 0xca: case 0xce: case 0xd2: return Advance(4);
			case 0xcb: case 0xcf: case 0xd3: return Advance(8);
			case 0xd4: return Advance(2);
			case 0xd5: return Advance(3);
			case 0xd6: return Advance(5);
			case 0xd7: return Advance(9);
			case 0xd8: return Advance(17);
			case 0xc4: case 0xd9: { uint8_t N; return Byte(N) && Advance(N); }
			case 0xc5: case 0xda: { uint16_t N; return BigEndian(N) && Advance(N); }
			case 0xc6: case 0xdb: { uint32_t N; return BigEndian(N) && Advance(N); }
			case 0xc7: { uint8_t N; return Byte(N) && Advance(static_cast<uint64_t>(N) + 1); }
			case 0xc8: { uint16_t N; return BigEndian(N) && Advance(static_cast<uint64_t>(N) + 1); }
			case 0xc9: { uint32_t N; return BigEndian(N) && Advance(static_cast<uint64_t>(N) + 1); }
			case 0xdc: { uint16_t N; return BigEndian(N) && SkipItems(N, Depth); }
			case 0xdd: { uint32_t N; return BigEndian(N) && SkipItems(N, Depth); }
			case 0xde: { uint16_t N; return BigEndian(N) && SkipItems(static_cast<uint64_t>(N) * 2, Depth); }
			case 0xdf: { uint32_t N; return BigEndian(N) && SkipItems(static_cast<uint64_t>(N) * 2, Depth); }
			default: return Fail("invalid MessagePack type byte");
			}
		}

	private:
		bool Byte(uint8_t& Out)
		{
			if (!Ok()) return false;
			if (Pos >= Size) return Fail("unexpected end of file");
			Out = Data[Pos++];
			return true;
		}

		template <typename T>
		bool BigEndian(T& Out)
		{
			if (!Ok()) return false;
			if (Remaining() < sizeof(T)) return Fail("unexpected end of file");
			uint64_t V = 0;
			for (size_t I = 0; I < sizeof(T); ++I)
			{
				V = (V << 8) | Data[Pos + I];
			}
			Pos += sizeof(T);
			Out = static_cast<T>(V);
			return true;
		}

		bool Advance(uint64_t N)
		{
			if (!Ok()) return false;
			if (N > Remaining()) return Fail("value runs past end of file");
			Pos += static_cast<size_t>(N);
			return true;
		}

		bool SkipItems(uint64_t N, int Depth)
		{
			for (uint64_t I = 0; I < N; ++I)
			{
				if (!Skip(Depth + 1)) return false;
			}
			return true;
		}

		const uint8_t* Data;
		size_t Size;
		size_t Pos = 0;
		std::string Error;
	};
}
