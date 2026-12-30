#pragma once

#include "CoreMinimal.h"

struct FC2UClipSpeedRamp
{
	static constexpr double EndSpeed = 0.03;
	double Normal = 0.0;
	double Ramp = 0.0;
	double Hold = 0.0;

	static FC2UClipSpeedRamp Make(double SourceDuration)
	{
		constexpr double RampSeconds = 2.25;
		constexpr double HoldSeconds = 0.25;
		constexpr double Tail = RampSeconds * (1.0 + EndSpeed) * 0.5 + HoldSeconds * EndSpeed;
		const double Scale = FMath::Min(1.0, SourceDuration / Tail);
		return {FMath::Max(0.0, SourceDuration - Tail * Scale), RampSeconds * Scale, HoldSeconds * Scale};
	}

	double OutputDuration() const { return Normal + Ramp + Hold; }

	double ToSource(double Output) const
	{
		if (Output <= Normal) { return Output; }
		const double U = FMath::Clamp((Output - Normal) / Ramp, 0.0, 1.0);
		// Cosine-eased velocity has zero acceleration at both joins. Integrate it to sample source time.
		const double Integral = (1.0 + EndSpeed) * 0.5 * U
			+ (1.0 - EndSpeed) * 0.5 * FMath::Sin(UE_DOUBLE_PI * U) / UE_DOUBLE_PI;
		return Normal + Ramp * Integral + FMath::Max(0.0, Output - Normal - Ramp) * EndSpeed;
	}

	double ToOutput(double Source) const
	{
		if (Source <= Normal) { return Source; }
		const double RampEnd = ToSource(Normal + Ramp);
		if (Source >= RampEnd) { return Normal + Ramp + (Source - RampEnd) / EndSpeed; }
		double Low = Normal, High = Normal + Ramp;
		for (int32 I = 0; I < 30; ++I)
		{
			const double Mid = (Low + High) * 0.5;
			if (ToSource(Mid) < Source) { Low = Mid; }
			else { High = Mid; }
		}
		return (Low + High) * 0.5;
	}
};
