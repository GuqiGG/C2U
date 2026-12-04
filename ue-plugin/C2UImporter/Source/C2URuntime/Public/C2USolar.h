// Sun and moon positions for the time-of-day system. Plain C++ so it can be
// unit-tested without the engine (ue-plugin/tests/scene_reader_test.cpp).

#pragma once

namespace C2U
{
	struct FSkyPosition
	{
		// Degrees above the horizon (negative = below).
		double ElevationDeg = 0.0;
		// Compass bearing in degrees: 0 = north, 90 = east, 180 = south, 270 = west.
		double AzimuthDeg = 0.0;
	};

	// Sun position for local solar time (12.0 = the sun is highest) on DayOfYear
	// (1..365) at LatitudeDeg (positive = north). Uses the standard declination /
	// hour-angle model; accurate to well under a degree, which is plenty for lighting.
	FSkyPosition ComputeSunPosition(double LatitudeDeg, int DayOfYear, double SolarHours);

	// A simplified moon: opposite the sun in the sky (full moon), so there is a
	// soft key light at night. Not an ephemeris.
	FSkyPosition ComputeMoonPosition(double LatitudeDeg, int DayOfYear, double SolarHours);
}
