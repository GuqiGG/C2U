#pragma once

#include "CoreMinimal.h"
#include "C2UClipSpeedRamp.h"

class FArchive;
struct FBaseAttenuationSettings;

struct FC2UCombatAudioSample
{
	TArray<uint8> PCM;
	int32 Rate = 0;
	int32 Channels = 0;
};

// A forward-only writer. Voices hold shared PCM and are discarded when their sample ends.
class FC2UOfflineAudioMixer
{
public:
	FC2UOfflineAudioMixer();
	~FC2UOfflineAudioMixer();

	bool Open(const FString& WavPath, double StartTimeSeconds, double EndTimeSeconds, FString& OutError, TOptional<FC2UClipSpeedRamp> SpeedRamp = {}, double OutputDuration = 0.0);
	bool AddVoice(double TimeSeconds, TSharedPtr<const FC2UCombatAudioSample> Sample, const FVector& Position,
		const FBaseAttenuationSettings* Attenuation, float Gain, float Pitch);
	void Advance(double TimeSeconds, const FTransform& Listener);
	bool Finish(FString& OutError);

private:
	struct FVoice
	{
		TSharedPtr<const FC2UCombatAudioSample> Sample;
		FVector Position;
		// Owned by the combat actor's retained sound attenuation assets. Null denotes a 2D voice.
		const FBaseAttenuationSettings* Attenuation;
		int64 StartFrame;
		int64 EndFrame;
		double SourceFramesPerOutputFrame;
		float Gain;
	};

	int64 ToFrame(double TimeSeconds) const;
	FVector2f ChannelGains(const FVoice& Voice, const FVector& ListenerPosition, const FQuat& ListenerRotation) const;
	void RenderTo(int64 EndFrame, const FTransform& Listener);

	TUniquePtr<FArchive> Writer;
	TArray<FVoice> Voices;
	FString OutputPath;
	FString TemporaryPath;
	FString Error;
	FTransform LastListener = FTransform::Identity;
	TOptional<FC2UClipSpeedRamp> SpeedRamp;
	double StartTime = 0.0;
	double EndTime = 0.0;
	int64 TotalFrames = 0;
	int64 WrittenFrames = 0;
	float MonoUpmixGain = 1.0f;
	bool bEqualPowerPan = true;
	bool bHasListener = false;
};
