#include "C2UOfflineAudioMixer.h"

#include "Engine/Attenuation.h"
#include "HAL/FileManager.h"
#include "Misc/Paths.h"
#include "Serialization/Archive.h"
#include "Sound/AudioSettings.h"

namespace
{
	constexpr int32 MixRate = 48000;
	constexpr int32 BytesPerFrame = 4;
	constexpr int32 MixBlockFrames = 512;
	constexpr int64 MaxWavFrames = (static_cast<int64>(MAX_uint32) - 36) / BytesPerFrame;

	void WriteHeader(FArchive& Archive, uint32 DataBytes)
	{
		uint8 Header[44] = {};
		const auto WriteId = [&Header](int32 Offset, const ANSICHAR* Id)
		{
			FMemory::Memcpy(Header + Offset, Id, 4);
		};
		const auto WriteLittleEndian = [&Header](int32 Offset, uint32 Value, int32 ByteCount)
		{
			for (int32 Byte = 0; Byte < ByteCount; ++Byte)
			{
				Header[Offset + Byte] = static_cast<uint8>(Value >> (8 * Byte));
			}
		};
		WriteId(0, "RIFF");
		WriteLittleEndian(4, DataBytes + 36, 4);
		WriteId(8, "WAVE");
		WriteId(12, "fmt ");
		WriteLittleEndian(16, 16, 4); // PCM format chunk size
		WriteLittleEndian(20, 1, 2); // PCM format tag
		WriteLittleEndian(22, 2, 2); // Channels
		WriteLittleEndian(24, MixRate, 4);
		WriteLittleEndian(28, MixRate * BytesPerFrame, 4);
		WriteLittleEndian(32, BytesPerFrame, 2);
		WriteLittleEndian(34, 16, 2); // Bits per sample
		WriteId(36, "data");
		WriteLittleEndian(40, DataBytes, 4);
		Archive.Serialize(Header, sizeof(Header));
	}

	float ReadSample(const TArray<uint8>& PCM, int32 SampleIndex)
	{
		int16 Value;
		FMemory::Memcpy(&Value, PCM.GetData() + SampleIndex * sizeof(Value), sizeof(Value));
		return Value * (1.0f / 32768.0f);
	}
}

FC2UOfflineAudioMixer::FC2UOfflineAudioMixer() = default;

FC2UOfflineAudioMixer::~FC2UOfflineAudioMixer()
{
	Writer.Reset();
	if (!TemporaryPath.IsEmpty())
	{
		IFileManager::Get().Delete(*TemporaryPath);
	}
}

bool FC2UOfflineAudioMixer::Open(const FString& WavPath, double StartTimeSeconds, double EndTimeSeconds, FString& OutError, TOptional<FC2UClipSpeedRamp> InSpeedRamp, double OutputDuration)
{
	OutError.Reset();
	StartTime = StartTimeSeconds;
	EndTime = EndTimeSeconds;
	SpeedRamp = InSpeedRamp;
	const double FrameCount = (SpeedRamp ? OutputDuration : EndTime - StartTime) * MixRate;
	if (WavPath.IsEmpty() || !FMath::IsFinite(FrameCount) || FrameCount < 0.5 || FrameCount >= MaxWavFrames + 0.5)
	{
		OutError = TEXT("Invalid audio output path or duration for stereo PCM RIFF/WAV");
		return false;
	}
	TotalFrames = FMath::RoundToInt64(FrameCount);
	OutputPath = FPaths::ConvertRelativePathToFull(WavPath);
	const FString Directory = FPaths::GetPath(OutputPath);
	IFileManager& Files = IFileManager::Get();
	if (!Files.DirectoryExists(*Directory) && !Files.MakeDirectory(*Directory, true))
	{
		OutError = FString::Printf(TEXT("Could not create WAV output directory: %s"), *Directory);
		return false;
	}
	TemporaryPath = FPaths::CreateTempFilename(*Directory, TEXT("C2UAudio-"));
	Writer.Reset(Files.CreateFileWriter(*TemporaryPath));
	if (Writer)
	{
		WriteHeader(*Writer, static_cast<uint32>(TotalFrames * BytesPerFrame));
	}
	if (!Writer || Writer->IsError())
	{
		OutError = FString::Printf(TEXT("Could not open WAV for writing: %s"), *OutputPath);
		return false;
	}

	const UAudioSettings* AudioSettings = GetDefault<UAudioSettings>();
	bEqualPowerPan = AudioSettings->PanningMethod == EPanningMethod::EqualPower;
	switch (AudioSettings->MonoChannelUpmixMethod)
	{
	case EMonoChannelUpmixMethod::Linear:
		MonoUpmixGain = 0.5f;
		break;
	case EMonoChannelUpmixMethod::EqualPower:
		MonoUpmixGain = 0.70710678f;
		break;
	default:
		MonoUpmixGain = 1.0f;
		break;
	}
	return true;
}

int64 FC2UOfflineAudioMixer::ToFrame(double TimeSeconds) const
{
	const double Offset = TimeSeconds - StartTime;
	return FMath::RoundToInt64((SpeedRamp ? SpeedRamp->ToOutput(Offset) : Offset) * MixRate);
}

bool FC2UOfflineAudioMixer::AddVoice(double TimeSeconds, TSharedPtr<const FC2UCombatAudioSample> Sample,
	const FVector& Position, const FBaseAttenuationSettings* Attenuation, float Gain, float Pitch)
{
	if (!Error.IsEmpty() || !Sample || Sample->PCM.IsEmpty() || Sample->Rate <= 0 ||
		(Sample->Channels != 1 && Sample->Channels != 2) || !FMath::IsFinite(TimeSeconds) || TimeSeconds >= EndTime ||
		!FMath::IsFinite(Gain) || Gain <= 0.0f || !FMath::IsFinite(Pitch) || Pitch <= 0.0f)
	{
		return false;
	}
	const int32 SourceFrames = Sample->PCM.Num() / (Sample->Channels * sizeof(int16));
	const double Step = static_cast<double>(Sample->Rate) * Pitch / MixRate;
	const int64 Duration = FMath::CeilToInt64(SourceFrames / Step);
	if (TimeSeconds < StartTime - (Duration + 1.0) / MixRate)
	{
		return false;
	}
	const int64 FirstFrame = ToFrame(TimeSeconds);
	const int64 LastFrame = FMath::Min(FirstFrame + Duration, TotalFrames);
	if (LastFrame <= FMath::Max<int64>(0, FirstFrame))
	{
		return false;
	}
	if (FirstFrame < WrittenFrames && WrittenFrames > 0)
	{
		Error = FString::Printf(TEXT("Audio cue at %.9f s arrived after samples through %.9f s had been written"),
			TimeSeconds, StartTime + static_cast<double>(WrittenFrames) / MixRate);
		return false;
	}
	Voices.Add({MoveTemp(Sample), Position, Attenuation, FirstFrame, LastFrame, Step, Gain});
	return true;
}

FVector2f FC2UOfflineAudioMixer::ChannelGains(const FVoice& Voice, const FVector& ListenerPosition, const FQuat& ListenerRotation) const
{
	if (!Voice.Attenuation)
	{
		const float Gain = Voice.Gain * (Voice.Sample->Channels == 1 ? MonoUpmixGain : 1.0f);
		return FVector2f(Gain, Gain);
	}
	const float Gain = Voice.Gain * Voice.Attenuation->Evaluate(FTransform(Voice.Position), ListenerPosition);
	const FVector Local = ListenerRotation.UnrotateVector(Voice.Position - ListenerPosition);
	const double HorizontalSize = FMath::Sqrt(FMath::Square(Local.X) + FMath::Square(Local.Y));
	const float Right = HorizontalSize > UE_SMALL_NUMBER
		? static_cast<float>(0.5 + 0.5 * Local.Y / HorizontalSize) : 0.5f;
	if (bEqualPowerPan)
	{
		return FVector2f(Gain * FMath::Sqrt(FMath::Max(0.0f, 1.0f - Right)), Gain * FMath::Sqrt(FMath::Max(0.0f, Right)));
	}
	return FVector2f(Gain * (1.0f - Right), Gain * Right);
}

void FC2UOfflineAudioMixer::Advance(double TimeSeconds, const FTransform& Listener)
{
	if (!Error.IsEmpty())
	{
		return;
	}
	if (!FMath::IsFinite(TimeSeconds) || Listener.ContainsNaN() || !Listener.GetRotation().IsNormalized())
	{
		Error = TEXT("Invalid audio listener pose or replay time");
		return;
	}
	const int64 Frame = ToFrame(FMath::Clamp(TimeSeconds, StartTime, EndTime));
	if (Frame < WrittenFrames)
	{
		Error = TEXT("Offline audio requires monotonically advancing replay time");
		return;
	}
	if (!bHasListener)
	{
		LastListener = Listener;
		bHasListener = true;
	}
	RenderTo(Frame, Listener);
	LastListener = Listener;
}

void FC2UOfflineAudioMixer::RenderTo(int64 EndFrame, const FTransform& Listener)
{
	const int64 SegmentStart = WrittenFrames;
	while (WrittenFrames < EndFrame && Error.IsEmpty())
	{
		const int32 BlockSize = static_cast<int32>(FMath::Min<int64>(MixBlockFrames, EndFrame - WrittenFrames));
		const int64 BlockEnd = WrittenFrames + BlockSize;
		FVector2f Mix[MixBlockFrames];
		for (int32 FrameIndex = 0; FrameIndex < BlockSize; ++FrameIndex)
		{
			Mix[FrameIndex] = FVector2f::ZeroVector;
		}
		const auto ListenerAt = [&](int64 Frame, FVector& Position, FQuat& Rotation)
		{
			const double Alpha = static_cast<double>(Frame - SegmentStart) / (EndFrame - SegmentStart);
			Position = FMath::Lerp(LastListener.GetLocation(), Listener.GetLocation(), Alpha);
			Rotation = FQuat::Slerp(LastListener.GetRotation(), Listener.GetRotation(), Alpha);
		};
		for (const FVoice& Voice : Voices)
		{
			const int64 First = FMath::Max(WrittenFrames, Voice.StartFrame);
			const int64 Last = FMath::Min(BlockEnd, Voice.EndFrame);
			if (First >= Last)
			{
				continue;
			}
			FVector ListenerPosition;
			FQuat ListenerRotation;
			ListenerAt(First, ListenerPosition, ListenerRotation);
			const FVector2f FirstGains = ChannelGains(Voice, ListenerPosition, ListenerRotation);
			ListenerAt(Last, ListenerPosition, ListenerRotation);
			const FVector2f GainStep = (ChannelGains(Voice, ListenerPosition, ListenerRotation) - FirstGains) /
				static_cast<float>(Last - First);
			const FC2UCombatAudioSample& Sample = *Voice.Sample;
			const int32 Channels = Sample.Channels;
			const int32 LastSourceFrame = Sample.PCM.Num() / (Channels * sizeof(int16)) - 1;
			const bool bMixToMono = Voice.Attenuation && Channels == 2;
			for (int64 Frame = First; Frame < Last; ++Frame)
			{
				const double Source = (Frame - Voice.StartFrame) * Voice.SourceFramesPerOutputFrame;
				const int32 A = FMath::Min(static_cast<int32>(Source), LastSourceFrame);
				const int32 B = FMath::Min(A + 1, LastSourceFrame);
				const float Alpha = static_cast<float>(Source - A);
				const float Left = FMath::Lerp(ReadSample(Sample.PCM, A * Channels), ReadSample(Sample.PCM, B * Channels), Alpha);
				const float Right = Channels == 2
					? FMath::Lerp(ReadSample(Sample.PCM, A * Channels + 1), ReadSample(Sample.PCM, B * Channels + 1), Alpha)
					: Left;
				const FVector2f Value = bMixToMono ? FVector2f((Left + Right) * 0.5f) : FVector2f(Left, Right);
				Mix[Frame - WrittenFrames] += Value * (FirstGains + GainStep * static_cast<float>(Frame - First));
			}
		}
		uint8 PCM[MixBlockFrames * BytesPerFrame];
		for (int32 Frame = 0; Frame < BlockSize; ++Frame)
		{
			for (int32 Channel = 0; Channel < 2; ++Channel)
			{
				const int32 Offset = Frame * BytesPerFrame + Channel * sizeof(int16);
				const float Value = FMath::Clamp(Mix[Frame][Channel], -1.0f, 32767.0f / 32768.0f);
				const uint16 Quantized = static_cast<uint16>(FMath::RoundToInt32(Value * 32768.0f));
				PCM[Offset] = static_cast<uint8>(Quantized);
				PCM[Offset + 1] = static_cast<uint8>(Quantized >> 8);
			}
		}
		Writer->Serialize(PCM, BlockSize * BytesPerFrame);
		if (Writer->IsError())
		{
			Error = FString::Printf(TEXT("Could not write PCM data to %s"), *OutputPath);
			return;
		}
		WrittenFrames = BlockEnd;
		Voices.RemoveAll([BlockEnd](const FVoice& Voice) { return Voice.EndFrame <= BlockEnd; });
	}
}

bool FC2UOfflineAudioMixer::Finish(FString& OutError)
{
	if (!bHasListener && !Voices.IsEmpty())
	{
		Error = TEXT("Offline audio contains cues but was never given a listener pose");
	}
	RenderTo(TotalFrames, LastListener);
	if (!Writer->Close() && Error.IsEmpty())
	{
		Error = FString::Printf(TEXT("Could not close WAV output: %s"), *OutputPath);
	}
	Writer.Reset();
	if (Error.IsEmpty())
	{
		if (IFileManager::Get().Move(*OutputPath, *TemporaryPath))
		{
			TemporaryPath.Reset();
		}
		else
		{
			Error = FString::Printf(TEXT("Could not move completed WAV into place: %s"), *OutputPath);
		}
	}
	OutError = Error;
	return Error.IsEmpty();
}
