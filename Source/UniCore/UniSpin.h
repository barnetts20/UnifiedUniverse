// UniSpin.h
// D-299 (SHIPS_PLANETS.md §6, first cut): planets turn about the universe's +Z axis, and the world
// turns with the planet whose frame it is in, so that planet stands still in the world while its sun
// and sky go round.
//
// THE WORLD'S TURN. The UE world and the universe share their axes until a planet's frame is
// entered; from then on they differ by a turn about +Z, the world's yaw:
//     universal displacement = RotateYaw(world displacement, Yaw).
// In a planet's frame the yaw follows the planet's spin (Yaw = spin + a constant fixed on entry), so
// the planet's turn in the world (spin - Yaw) is constant: the ground, the pawn on it and every
// physics body stay put. Out of a frame the yaw holds where it was: nothing in the world turns when
// the frame is left or entered, and the sky does not jump. Every mapping between the world and the
// universe (the camera, placement, the light's direction, the renderer's view basis) goes through it.
//
// THE DAY. A planet's spin period is set from the day wanted at its surface: the sun returns once a
// solar day, so the planet turns once in 1 / (1 / day + 1 / orbit): the sun's longitude about +Z
// goes once round a year at any inclination below 90 degrees (the orbits are prograde about +Z;
// a retrograde one takes the year off). The axis is +Z for every
// planet for now: the obliquity is the orbit's inclination (0-4 degrees), so the seasons are faint.
//
// EACH PLANET ITS OWN DAY (D-306, §6). A planet's solar day and its turn at the epoch are drawn from
// its seed on their own channels (PLANET_DAY, PLANET_SPIN_PHASE): rocky planets 10-100 hours and
// giants 9-20 hours, log-uniform; a planet close in on a prograde orbit (rocky under 30 days, a giant
// under 5) is tidally locked: it turns once an orbit, the same face to its star, its sun standing
// still in its sky. One planet can be given the set day instead, at no turn at the epoch (the home
// planet: uu.Planet.DayHours), or every planet (seeded days off: D-299 as it was). Tilts come later
// (a tilt makes the world's turn a full rotation, not a yaw).
//
// Engine-agnostic (no UE includes). Checked by T1.frame.spin (tests/test_spin.cpp).

#pragma once

#include "UniCoord.h"
#include "UniSystem.h"

#include <cmath>

namespace UniCore
{
	namespace SpinConst
	{
		constexpr double TwoPi = 6.283185307179586476925286766559;
		constexpr double EarthDayS = 86400.0;
		constexpr double HourS = 3600.0;
		// D-306: the seeded days (hours, log-uniform) and the tidal lock's reach (orbit, days).
		constexpr double RockyDayMinH = 10.0;
		constexpr double RockyDayMaxH = 100.0;
		constexpr double GiantDayMinH = 9.0;
		constexpr double GiantDayMaxH = 20.0;
		constexpr double RockyLockOrbitDays = 30.0;
		constexpr double GiantLockOrbitDays = 5.0;
	}

	/** An angle into [0, 2 pi). */
	inline double WrapAngle(double A)
	{
		A = std::fmod(A, SpinConst::TwoPi);
		return A < 0.0 ? A + SpinConst::TwoPi : A;
	}

	/** A vector turned about +Z by A radians (X towards Y: UE's yaw). */
	inline FVec3d RotateYaw(const FVec3d& V, double A)
	{
		const double C = std::cos(A), S = std::sin(A);
		return FVec3d{ V.X * C - V.Y * S, V.X * S + V.Y * C, V.Z };
	}

	/** The turn period about +Z that gives a mean solar day of SolarDayS on an orbit of
	 *  OrbitPeriodS, prograde about +Z or not (the sun's longitude goes once round the year, either
	 *  way). The solar day itself where the orbit is unknown, or where a retrograde orbit outruns
	 *  the day. */
	inline double SiderealPeriodS(double SolarDayS, double OrbitPeriodS, bool bPrograde)
	{
		if (SolarDayS <= 0.0) { return 0.0; }
		const double Rate = 1.0 / SolarDayS + (OrbitPeriodS > 0.0 ? (bPrograde ? 1.0 : -1.0) / OrbitPeriodS : 0.0);
		return Rate > 0.0 ? 1.0 / Rate : SolarDayS;
	}

	/** A planet's turn period for a mean solar day of SolarDayS. */
	inline double PlanetSpinPeriodS(const FPlanet& P, double SolarDayS)
	{
		return SiderealPeriodS(SolarDayS, P.PeriodS, std::cos(P.Inc) >= 0.0);
	}

	/** D-306: a planet's day. */
	struct FPlanetDay
	{
		double SolarDayS = 0.0;   // the mean solar day (0: none: locked, or not turning)
		double PeriodS = 0.0;     // its turn about +Z (0: it does not turn)
		double Phase0 = 0.0;      // its turn at t = 0, radians
		bool bLocked = false;     // tidally locked: one turn an orbit
		bool bSet = false;        // the set day (not drawn from its seed)

		/** The day its clocks follow (its weather's: the turn its Coriolis assumes): the solar day,
		 *  or a locked planet's turn. 0: it does not turn. */
		double ClockDayS() const { return bLocked ? PeriodS : SolarDayS; }
	};

	/** D-306: a planet's day. SetDayS <= 0: no planet turns. bSetDay: this planet takes the set day
	 *  SetDayS at no turn at the epoch (the home planet; every planet with seeded days off). Else its
	 *  own, from its seed (the header). */
	inline FPlanetDay PlanetDayOf(const FPlanet& P, double SetDayS, bool bSetDay)
	{
		FPlanetDay D;
		if (!(SetDayS > 0.0)) { return D; }
		const bool bPrograde = std::cos(P.Inc) >= 0.0;
		if (bSetDay)
		{
			D.bSet = true;
			D.SolarDayS = SetDayS;
			D.PeriodS = SiderealPeriodS(SetDayS, P.PeriodS, bPrograde);
			return D;
		}
		const bool bRocky = P.Type == EPlanetType::Rocky;
		const double LockS = SpinConst::EarthDayS * (bRocky ? SpinConst::RockyLockOrbitDays : SpinConst::GiantLockOrbitDays);
		D.Phase0 = double(UniHlsl::Uni_RollRange(P.Seed, ChannelId("PLANET_SPIN_PHASE"), 0.0f, 1.0f, 1.0f, 0.0f)) * SpinConst::TwoPi;
		if (bPrograde && P.PeriodS > 0.0 && P.PeriodS < LockS)
		{
			D.bLocked = true;
			D.PeriodS = P.PeriodS;
			return D;
		}
		const double MinH = bRocky ? SpinConst::RockyDayMinH : SpinConst::GiantDayMinH;
		const double MaxH = bRocky ? SpinConst::RockyDayMaxH : SpinConst::GiantDayMaxH;
		const double U = double(UniHlsl::Uni_RollRange(P.Seed, ChannelId("PLANET_DAY"), 0.0f, 1.0f, 1.0f, 0.0f));
		D.SolarDayS = SpinConst::HourS * MinH * std::exp(U * std::log(MaxH / MinH));
		D.PeriodS = SiderealPeriodS(D.SolarDayS, P.PeriodS, bPrograde);
		return D;
	}

	/** A planet's turn about +Z at time TimeS (s; UniverseTime): Phase0 at t = 0, one turn a
	 *  PeriodS. The period's whole turns are taken out in double first (fmod is exact), so the angle
	 *  keeps full precision at any time. A period of 0 or less: no spin. */
	inline double SpinAngle(double TimeS, double PeriodS, double Phase0 = 0.0)
	{
		if (!(PeriodS > 0.0)) { return WrapAngle(Phase0); }
		const double InTurn = std::fmod(TimeS, PeriodS);
		return WrapAngle(Phase0 + SpinConst::TwoPi * (InTurn / PeriodS));
	}

	/** D-306: a planet's turn at TimeS for its day. */
	inline double PlanetSpinAt(const FPlanetDay& D, double TimeS)
	{
		return D.PeriodS > 0.0 ? SpinAngle(TimeS, D.PeriodS, D.Phase0) : 0.0;
	}

	/** The world's turn against the universe's axes (see the header). D-311: the engine now keeps it as
	 *  UniFrame.h's FWorldPin, a full turn; this yaw is the reference T1.frame.planet checks it by. */
	struct FWorldTurn
	{
		double Yaw = 0.0;          // universal = RotateYaw(world, Yaw)
		bool bFollowing = false;   // in a planet's frame: Yaw follows its spin
		u32 Body = 0;              // the planet followed
		double Offset = 0.0;       // Yaw - its spin while following

		/** In the frame of planet BodyId, whose spin is now Spin: the yaw follows it. The first call
		 *  for a planet fixes the offset at the current yaw, so the yaw does not jump. */
		void Follow(u32 BodyId, double Spin)
		{
			if (!bFollowing || Body != BodyId)
			{
				Offset = WrapAngle(Yaw - Spin);
				bFollowing = true;
				Body = BodyId;
			}
			Yaw = WrapAngle(Spin + Offset);
		}

		/** Out of a frame: the yaw holds. */
		void Hold() { bFollowing = false; Body = 0; }

		/** Back to the universe's axes (a new start: nothing in the world to keep). */
		void Reset() { *this = FWorldTurn(); }

		FVec3d ToUniversal(const FVec3d& World) const { return Yaw == 0.0 ? World : RotateYaw(World, Yaw); }
		FVec3d ToWorld(const FVec3d& Universal) const { return Yaw == 0.0 ? Universal : RotateYaw(Universal, -Yaw); }

		/** Planet BodyId's turn in the world (its actor's yaw) at its spin Spin: exactly constant for
		 *  the planet followed (from the offset, not from two angles that round apart). */
		double BodyYaw(u32 BodyId, double Spin) const { return (bFollowing && BodyId == Body) ? WrapAngle(-Offset) : WrapAngle(Spin - Yaw); }
	};
}
