// UniPlanetFrames.h
// D-311: a planet's frames in the tree (UniFrame.h), on the universe clock.
//
//   Star      fixed in the universe, at its coordinate
//   Orbit     the planet's centre on its orbit; does not turn: for flight about the planet
//   Surface   at the centre, turning with the planet: for what stands on it (the one the UE world
//             is pinned to on a planet)
//
// Engine-agnostic (no UE includes). Checked by T1.frame.planet (tests/test_frame.cpp).

#pragma once

#include "UniFrame.h"
#include "UniSpin.h"
#include "UniSystem.h"

#include <cmath>

namespace UniCore
{
	/** A planet's velocity about its star, cm/s (PlanetOffset's rate, in closed form). */
	inline FVec3d PlanetVelocity(const FPlanet& P, double TimeS)
	{
		if (!(P.PeriodS > 0.0)) { return FVec3d{}; }
		const double E = KeplerSolve(MeanAnomalyAt(P, TimeS), P.Ecc);
		const double Edot = SysConst::TwoPi / P.PeriodS / (1.0 - P.Ecc * std::cos(E));
		const double Vx = -P.SemiMajorCm * std::sin(E) * Edot;
		const double Vy = P.SemiMajorCm * std::sqrt(1.0 - P.Ecc * P.Ecc) * std::cos(E) * Edot;
		const double Co = std::cos(P.Node), So = std::sin(P.Node);
		const double Cw = std::cos(P.Peri), Sw = std::sin(P.Peri);
		const double Ci = std::cos(P.Inc), Si = std::sin(P.Inc);
		return FVec3d{
			(Co * Cw - So * Sw * Ci) * Vx + (-Co * Sw - So * Cw * Ci) * Vy,
			(So * Cw + Co * Sw * Ci) * Vx + (-So * Sw + Co * Cw * Ci) * Vy,
			(Sw * Si) * Vx + (Cw * Si) * Vy };
	}

	struct FPlanetFrames
	{
		FFrameId Star = kNoFrame;
		FFrameId Orbit = kNoFrame;
		FFrameId Surface = kNoFrame;
		bool IsValid() const { return Surface != kNoFrame; }
	};

	/** Moves a planet's frames to time TimeS. */
	inline void UpdatePlanetFrames(FFrameTree& Tree, const FPlanetFrames& F, const FPlanet& P, const FPlanetDay& Day, double TimeS)
	{
		FFrameState O;
		O.Pos = ToExact(PlanetOffset(P, TimeS));
		O.Vel = PlanetVelocity(P, TimeS);
		Tree.SetState(F.Orbit, O);
		FFrameState S;
		S.Rot = QYaw(PlanetSpinAt(Day, TimeS));
		S.AngVel = FVec3d{ 0.0, 0.0, Day.PeriodS > 0.0 ? SpinConst::TwoPi / Day.PeriodS : 0.0 };
		Tree.SetState(F.Surface, S);
	}

	/** Hangs a planet's frames in the tree, at time TimeS. */
	inline FPlanetFrames AddPlanetFrames(FFrameTree& Tree, const FCoord& StarCoord, const FPlanet& P, const FPlanetDay& Day, double TimeS)
	{
		FPlanetFrames F;
		FFrameState S;
		S.Pos = ToExact(StarCoord);
		F.Star = Tree.Add(kUniverseFrame, EFrameMotion::Fixed, false, S);
		F.Orbit = Tree.Add(F.Star, EFrameMotion::Rails, false, FFrameState{});
		F.Surface = Tree.Add(F.Orbit, EFrameMotion::Rails, true, FFrameState{});
		UpdatePlanetFrames(Tree, F, P, Day, TimeS);
		return F;
	}
}
