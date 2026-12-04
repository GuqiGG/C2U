#include "C2USolar.h"

#include <cmath>

namespace C2U
{
	namespace
	{
		constexpr double Pi = 3.14159265358979323846;
		constexpr double DegToRad = Pi / 180.0;
		constexpr double RadToDeg = 180.0 / Pi;

		// Position of a body with the given declination and hour angle (degrees).
		FSkyPosition Horizontal(double LatitudeDeg, double DeclinationDeg, double HourAngleDeg)
		{
			const double Lat = LatitudeDeg * DegToRad;
			const double Dec = DeclinationDeg * DegToRad;
			const double H = HourAngleDeg * DegToRad;

			double SinElevation = std::sin(Lat) * std::sin(Dec) + std::cos(Lat) * std::cos(Dec) * std::cos(H);
			SinElevation = SinElevation > 1.0 ? 1.0 : (SinElevation < -1.0 ? -1.0 : SinElevation);

			// Azimuth measured from south, positive towards west; then turned into a compass bearing.
			const double FromSouth = std::atan2(std::sin(H), std::cos(H) * std::sin(Lat) - std::tan(Dec) * std::cos(Lat));
			double Azimuth = FromSouth * RadToDeg + 180.0;
			Azimuth = std::fmod(Azimuth, 360.0);
			if (Azimuth < 0.0) Azimuth += 360.0;

			return {std::asin(SinElevation) * RadToDeg, Azimuth};
		}

		double SunDeclinationDeg(int DayOfYear)
		{
			// Cooper's formula.
			return 23.44 * std::sin(DegToRad * (360.0 / 365.0) * (284 + DayOfYear));
		}
	}

	FSkyPosition ComputeSunPosition(double LatitudeDeg, int DayOfYear, double SolarHours)
	{
		return Horizontal(LatitudeDeg, SunDeclinationDeg(DayOfYear), 15.0 * (SolarHours - 12.0));
	}

	FSkyPosition ComputeMoonPosition(double LatitudeDeg, int DayOfYear, double SolarHours)
	{
		return Horizontal(LatitudeDeg, -SunDeclinationDeg(DayOfYear), 15.0 * (SolarHours - 12.0) + 180.0);
	}
}
