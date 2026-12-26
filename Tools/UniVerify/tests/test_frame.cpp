// test_frame.cpp
// D-311 (SHIPS.md §2, phase S0): nested frames of reference and the world's pin (UniFrame.h), a
// planet's frames (UniPlanetFrames.h).
//   exact     the offsets: against the coordinates' own arithmetic at random coordinates across the
//             universe; a ship 1 cm from a station agrees to the bit at any distance from the origin.
//   resolve   random trees 5 deep: A in B, then B in A, is no change; through the root gives the same
//             as through the nearest common ancestor; velocities against a finite difference of the
//             positions, every link moving and turning.
//   reparent  a frame hung under another keeps its universal state, and comes back; no cycles; a
//             removed frame's children stay where they are; stale ids are refused.
//   planet    a planet's frames on the clock: the centre is PlanetCentreAt's; the velocity the
//             orbit's rate; the pinned world's origin, turn and camera those of D-293 / D-299 as built
//             (LocalToUniversal, FWorldTurn) over an orbit, entered at any time; the ground still.
//   pin       which frame the world is pinned to in SHIPS.md §2's cases, by both policies; pinning in
//             place turns nothing; pinning aligned returns the turn that keeps the view.
//   turned    the world turned about the view (TurnAbout, uu.World.Spin): over 20,000 frames of any
//             rates the view keeps its universal place, and a body 5,000 km off its distance.
//   reach     how far from a turning frame's centre positions hold: the arm's rounding, at a planet's
//             surface, an astronomical unit and a parsec (why ships reparent off a surface).

#include "../src/UniTest.h"
#include "UniFrame.h"
#include "UniLocalFrame.h"
#include "UniPlanetFrames.h"
#include "UniPlanetProps.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

using namespace UniCore;

namespace
{
	double Range(Uni::FTestRng& R, double A, double B) { return A + (B - A) * R.Unit(); }
	double LogRange(Uni::FTestRng& R, double A, double B) { return A * std::pow(B / A, R.Unit()); }

	FVec3d RandVec(Uni::FTestRng& R, double Len)
	{
		FVec3d V{ Range(R, -1.0, 1.0), Range(R, -1.0, 1.0), Range(R, -1.0, 1.0) };
		const double L = std::max(Length(V), 1.0e-6);
		return FVec3d{ V.X * Len / L, V.Y * Len / L, V.Z * Len / L };
	}

	FQuatd RandTurn(Uni::FTestRng& R) { return QAxisAngle(RandVec(R, 1.0), Range(R, -3.1, 3.1)); }

	FCoord RandCoord(Uni::FTestRng& R)
	{
		FCoord C;
		for (int I = 0; I < 3; ++I) { C.SetAxis(I, FU128::Make(R.U32(), R.U32(), R.U32(), R.U32())); }
		return C;
	}

	double Gap(const FExactVec& A, const FExactVec& B) { return Length(ToDouble(ESub(A, B))); }

	/** How far apart two turns are, radians (small angles; either sign of a quaternion). */
	double TurnGap(const FQuatd& A, const FQuatd& B)
	{
		const FQuatd D = QMul(QInv(A), B);
		return 2.0 * std::sqrt(D.X * D.X + D.Y * D.Y + D.Z * D.Z);
	}

	FFrameState RandState(Uni::FTestRng& R, double Dist)
	{
		FFrameState S;
		S.Pos = ToExact(RandVec(R, Dist));
		S.Rot = RandTurn(R);
		S.Vel = RandVec(R, 1.0e-4 * Dist);
		S.AngVel = RandVec(R, Range(R, 0.0, 0.2));
		return S;
	}

	/** The state Dt later at constant rates (exact for a constant turn rate). */
	FFrameState Advance(const FFrameState& S, double Dt)
	{
		FFrameState O = S;
		O.Pos = EAdd(S.Pos, ToExact(FVec3d{ S.Vel.X * Dt, S.Vel.Y * Dt, S.Vel.Z * Dt }));
		const double W = Length(S.AngVel);
		if (W > 0.0) { O.Rot = QNormalize(QMul(QAxisAngle(FVec3d{ S.AngVel.X / W, S.AngVel.Y / W, S.AngVel.Z / W }, W * Dt), S.Rot)); }
		return O;
	}

	FPlanet TestPlanet(Uni::FTestRng& R)
	{
		FPlanet P;
		P.Seed = R.U32();
		P.Type = EPlanetType::Rocky;
		P.SemiMajorCm = LogRange(R, 5.0e11, 6.0e13);
		P.Ecc = Range(R, 0.0, 0.4);
		P.Inc = Range(R, 0.0, 0.1);
		P.Node = Range(R, 0.0, 6.28);
		P.Peri = Range(R, 0.0, 6.28);
		P.MeanAnomaly0 = Range(R, 0.0, 6.28);
		P.PeriodS = SysConst::TwoPi * std::sqrt(P.SemiMajorCm * P.SemiMajorCm * P.SemiMajorCm / SysConst::GMSun);
		P.RadiusCm = Range(R, 2.5e8, 1.15e9);
		return P;
	}
}

UNI_TEST(frame, exact)
{
	Uni::FTestRng R(0xF3A0);
	size_t Bad = 0, BadRound = 0;
	double WorstD = 0.0;
	for (int I = 0; I < 200000; ++I)
	{
		const FCoord A = RandCoord(R), B = RandCoord(R);
		const FExactVec D = ESub(ToExact(A), ToExact(B));
		const FVec3d Want = UniCore::ToDouble(UniCore::Sub(A, B));
		const FVec3d Got = ToDouble(D);
		WorstD = std::max(WorstD, Length(VSub(Got, Want)) / std::max(Length(Want), 1.0));
		FCoord Back;
		FVec3f Fr;
		ToCoord(EAdd(ToExact(B), D), Back, Fr);
		if (Back != A || Fr.X != 0.0f || Fr.Y != 0.0f || Fr.Z != 0.0f) { ++BadRound; }
		// AddDisplacement's carry, and its fraction to float.
		const FVec3d V = RandVec(R, LogRange(R, 0.01, 1.0e27));
		FCoord C = A;
		FVec3f F{};
		AddDisplacement(C, F, V);
		FCoord C2;
		FVec3f F2;
		ToCoord(EAdd(ToExact(A), ToExact(V)), C2, F2);
		if (C != C2 || F.X != F2.X || F.Y != F2.Y || F.Z != F2.Z) { ++Bad; }
	}
	// A ship 1.25 cm from a station, both a random place's children, through the root.
	size_t Near = 0;
	for (int I = 0; I < 2000; ++I)
	{
		FFrameTree T;
		FFrameState S, H;
		S.Pos = ToExact(RandCoord(R), FVec3d{ R.Unit(), R.Unit(), R.Unit() });
		H.Pos = EAdd(S.Pos, ToExact(FVec3d{ 1.25, 0.0, 0.0 }));
		const FFrameId Station = T.Add(kUniverseFrame, EFrameMotion::Simulated, true, S);
		const FFrameId Ship = T.Add(kUniverseFrame, EFrameMotion::Simulated, true, H);
		FFrameState O;
		T.Resolve(Ship, Station, O);
		const FVec3d D = ToDouble(O.Pos);
		if (std::fabs(D.X - 1.25) > 1.0e-15 || D.Y != 0.0 || D.Z != 0.0) { ++Near; }
	}
	const bool bOk = Bad == 0 && BadRound == 0 && Near == 0 && WorstD < 3.0e-16;
	Uni::Check(1, "T1.frame.exact", "D-311 frames' offsets: AddDisplacement's to the bit and the coordinates' differences to double's rounding, across the universe; a ship 1.25 cm from a station reads so anywhere")
		.Metric("worst_rel", WorstD)
		.Pass(bOk, Uni::Fmt("200,000 random pairs: difference within %.1e of itself, %zu not returning, %zu unlike AddDisplacement; 2,000 stations: %zu off", WorstD, BadRound, Bad, Near));
}

UNI_TEST(frame, resolve)
{
	Uni::FTestRng R(0xF3A1);
	double WorstInv = 0.0, WorstRoot = 0.0, WorstVel = 0.0, WorstAng = 0.0, WorstTurn = 0.0;
	const double Dist[5] = { 1.0e13, 1.0e9, 1.0e5, 1.0e4, 1.0e2 };
	for (int I = 0; I < 5000; ++I)
	{
		// Two branches under one star, up to 5 deep.
		FFrameTree T;
		FFrameState Star;
		Star.Pos = ToExact(RandCoord(R));
		const FFrameId Root = T.Add(kUniverseFrame, EFrameMotion::Fixed, false, Star);
		FFrameId End[2] = { Root, Root };
		std::vector<FFrameId> All;
		const int Shared = int(R.U32() % 3u);
		for (int L = 0; L < 5; ++L)
		{
			if (L < Shared) { End[0] = End[1] = T.Add(End[0], EFrameMotion::Rails, true, RandState(R, Dist[L])); All.push_back(End[0]); }
			else { for (FFrameId& E : End) { E = T.Add(E, EFrameMotion::Simulated, true, RandState(R, Dist[L])); All.push_back(E); } }
		}
		FFrameState Ab, Ba, Ar, Br;
		T.Resolve(End[0], End[1], Ab);
		T.Resolve(End[1], End[0], Ba);
		const double Scale = std::max(Length(ToDouble(Ab.Pos)), 1.0);
		const FFrameState Id = Compose(Ab, Ba);
		WorstInv = std::max(WorstInv, Length(ToDouble(Id.Pos)) / Scale);
		WorstInv = std::max(WorstInv, TurnGap(Id.Rot, FQuatd{}));
		T.Resolve(End[0], kUniverseFrame, Ar);
		T.Resolve(End[1], kUniverseFrame, Br);
		const FFrameState Via = Relative(Ar, Br);
		// Through the root both arms pass the star's axes: the rounding is of the longest arm.
		WorstRoot = std::max(WorstRoot, Gap(Via.Pos, Ab.Pos) / 1.0e13);
		WorstTurn = std::max(WorstTurn, TurnGap(Via.Rot, Ab.Rot));
		// Velocity: the resolved position a little earlier and later, every link moved.
		const double H = 1.0e-3;
		FFrameTree T0 = T, T1 = T;
		for (const FFrameId N : All)
		{
			T0.SetState(N, Advance(T.Find(N)->State, -H));
			T1.SetState(N, Advance(T.Find(N)->State, H));
		}
		FFrameState S0, S1;
		T0.Resolve(End[0], End[1], S0);
		T1.Resolve(End[0], End[1], S1);
		const FVec3d Dp = ToDouble(ESub(S1.Pos, S0.Pos));
		const FVec3d Fd{ Dp.X / (2.0 * H), Dp.Y / (2.0 * H), Dp.Z / (2.0 * H) };
		WorstVel = std::max(WorstVel, Length(VSub(Fd, Ab.Vel)) / std::max(Length(Ab.Vel), 1.0e-9 * Scale));
		// The turn's rate: S1.Rot S0.Rot^-1 over 2 H is the angular velocity in B's axes.
		FQuatd Dq = QMul(S1.Rot, QInv(S0.Rot));
		if (Dq.W < 0.0) { Dq = FQuatd{ -Dq.X, -Dq.Y, -Dq.Z, -Dq.W }; }
		const FVec3d Fw{ Dq.X / H, Dq.Y / H, Dq.Z / H };
		WorstAng = std::max(WorstAng, Length(VSub(Fw, Ab.AngVel)));
	}
	const bool bOk = WorstInv < 1.0e-14 && WorstRoot < 1.0e-14 && WorstTurn < 1.0e-14 && WorstVel < 2.0e-6 && WorstAng < 2.0e-6;
	Uni::Check(1, "T1.frame.resolve", "D-311 one frame in another across a tree: there and back no change, the common ancestor's answer the root's, linear and angular velocity a finite difference's with every link moving and turning")
		.Metric("vel_rel", WorstVel)
		.Pass(bOk, Uni::Fmt("5,000 trees 5 deep: there and back %.1e, by the root %.1e of the longest arm, turn %.1e rad; velocity %.1e of itself, turn rate %.1e rad/s from finite differences", WorstInv, WorstRoot, WorstTurn, WorstVel, WorstAng));
}

UNI_TEST(frame, reparent)
{
	Uni::FTestRng R(0xF3A2);
	double WorstPos = 0.0, WorstVel = 0.0, WorstTurn = 0.0, WorstBack = 0.0;
	size_t Bad = 0;
	for (int I = 0; I < 5000; ++I)
	{
		FFrameTree T;
		FFrameState Star;
		Star.Pos = ToExact(RandCoord(R));
		const FFrameId S = T.Add(kUniverseFrame, EFrameMotion::Fixed, false, Star);
		FFrameState O;
		O.Pos = ToExact(RandVec(R, 1.5e13));
		O.Vel = RandVec(R, 3.0e6);
		const FFrameId Orbit = T.Add(S, EFrameMotion::Rails, false, O);
		FFrameState G;
		G.Rot = QYaw(Range(R, 0.0, 6.28));
		G.AngVel = FVec3d{ 0.0, 0.0, 7.3e-5 };
		const FFrameId Ground = T.Add(Orbit, EFrameMotion::Rails, true, G);
		FFrameState Sh;
		Sh.Pos = ToExact(RandVec(R, 6.4e8));
		Sh.Rot = RandTurn(R);
		const FFrameId Ship = T.Add(Ground, EFrameMotion::Fixed, true, Sh);
		FFrameState C;
		C.Pos = ToExact(RandVec(R, 500.0));
		const FFrameId Crew = T.Add(Ship, EFrameMotion::Simulated, false, C);

		FFrameState Before, Crew0, After, Crew1;
		T.Resolve(Ship, kUniverseFrame, Before);
		T.Resolve(Crew, kUniverseFrame, Crew0);
		// Takeoff, then out of the planet's reach.
		if (!T.Reparent(Ship, Orbit) || !T.Reparent(Ship, S)) { ++Bad; }
		T.Resolve(Ship, kUniverseFrame, After);
		T.Resolve(Crew, kUniverseFrame, Crew1);
		WorstPos = std::max({ WorstPos, Gap(Before.Pos, After.Pos), Gap(Crew0.Pos, Crew1.Pos) });
		WorstVel = std::max(WorstVel, Length(VSub(Before.Vel, After.Vel)));
		WorstTurn = std::max(WorstTurn, TurnGap(Before.Rot, After.Rot));
		// Back down: at rest on the ground where it was, not carrying the planet's turn.
		if (!T.Reparent(Ship, Ground)) { ++Bad; }
		const FFrameState& Now = T.Find(Ship)->State;
		WorstBack = std::max({ WorstBack, Gap(Now.Pos, Sh.Pos), Length(Now.Vel) });
		// No cycles; the universe hangs from nothing.
		if (T.Reparent(Ground, Ship) || T.Reparent(Ship, Ship) || T.Reparent(Ship, Crew) || T.Reparent(kUniverseFrame, S)) { ++Bad; }
		// The ship gone: its crew hangs where it floated.
		T.Resolve(Crew, kUniverseFrame, Crew0);
		T.Remove(Ship);
		T.Resolve(Crew, kUniverseFrame, Crew1);
		if (Gap(Crew0.Pos, Crew1.Pos) > 1.0e-5 || T.Find(Crew)->Parent != Ground) { ++Bad; }
		FFrameState X;
		if (T.IsValid(Ship) || T.Resolve(Ship, S, X) || T.Add(Ship, EFrameMotion::Fixed, false, X) != kNoFrame || T.SetState(Ship, X)) { ++Bad; }
	}
	const bool bOk = Bad == 0 && WorstPos < 1.0e-5 && WorstVel < 1.0e-5 && WorstTurn < 1.0e-14 && WorstBack < 1.0e-2;
	Uni::Check(1, "T1.frame.reparent", "D-311 takeoff, leaving a planet and landing: a frame hung under another keeps its universal place, velocity and turn, and what is in it too; no cycles; a removed frame's children stay; stale ids refused")
		.Pass(bOk, Uni::Fmt("5,000 flights: place %.1e cm, velocity %.1e cm/s, turn %.1e rad; back on the ground %.1e (cm, cm/s); %zu rule failures", WorstPos, WorstVel, WorstTurn, WorstBack, Bad));
}

UNI_TEST(frame, planet)
{
	Uni::FTestRng R(0xF3A3);
	double WorstCentre = 0.0, WorstVel = 0.0, WorstYaw = 0.0, WorstCam = 0.0, WorstGround = 0.0, WorstOther = 0.0;
	size_t CentreBits = 0, Steps = 0;
	for (int I = 0; I < 400; ++I)
	{
		const FCoord Star = RandCoord(R);
		const FPlanet P = TestPlanet(R), Q = TestPlanet(R);
		const FPlanetDay Day = PlanetDayOf(P, 86400.0, (I & 1) != 0), DayQ = PlanetDayOf(Q, 86400.0, false);
		const double T0 = Range(R, 0.0, 1.0e9);
		const double Dt = P.PeriodS / 50.0;
		// The world as it was built (D-293, D-299) and as the tree gives it, already turned some way
		// by an earlier planet, entering at T0.
		FWorldTurn Old;
		FWorldPin Pin;
		Old.Yaw = Range(R, 0.0, 6.28);
		Pin.Turn = QYaw(Old.Yaw);
		FFrameTree Tree;
		const FPlanetFrames F = AddPlanetFrames(Tree, Star, P, Day, T0);
		FFrameState S;
		Tree.Resolve(F.Surface, kUniverseFrame, S);
		Pin.PinInPlace(F.Surface, S.Rot);
		const FQuatd Ground0 = Pin.PinnedTurn();
		const FVec3d View = RandVec(R, P.RadiusCm * Range(R, 1.0, 3.0));
		for (int K = 0; K <= 50; ++K)
		{
			const double Time = T0 + Dt * K;
			FCoord O;
			FVec3f Of;
			PlanetCentreAt(Star, P, Time, O, Of);
			Old.Follow(P.Seed, PlanetSpinAt(Day, Time));
			UpdatePlanetFrames(Tree, F, P, Day, Time);
			Tree.Resolve(F.Surface, kUniverseFrame, S);
			Pin.Follow(S.Rot);
			FCoord O2;
			FVec3f Of2;
			ToCoord(S.Pos, O2, Of2);
			++Steps;
			CentreBits += (O == O2 && Of.X == Of2.X && Of.Y == Of2.Y && Of.Z == Of2.Z) ? 1u : 0u;
			WorstCentre = std::max(WorstCentre, Length(FrameShift(O, Of, O2, Of2)));
			double Dy = std::fabs(QYawOf(Pin.Turn) - Old.Yaw);
			Dy = std::min(Dy, SpinConst::TwoPi - Dy);
			WorstYaw = std::max(WorstYaw, Dy);
			// The camera: the origin plus the view turned.
			const FVec3d V = Old.ToUniversal(View), V2 = Pin.ToUniversal(View);
			FVec3f Cf, Cf2;
			const FCoord C = LocalToUniversal(O, FVec3d{ V.X + double(Of.X), V.Y + double(Of.Y), V.Z + double(Of.Z) }, Cf);
			const FCoord C2 = LocalToUniversal(O2, FVec3d{ V2.X + double(Of2.X), V2.Y + double(Of2.Y), V2.Z + double(Of2.Z) }, Cf2);
			WorstCam = std::max(WorstCam, Length(FrameShift(C, Cf, C2, Cf2)));
			// The ground's turn in the world: the constant one, and as any body's.
			WorstGround = std::max({ WorstGround, TurnGap(Pin.BodyTurn(S.Rot), Ground0), TurnGap(Ground0, QYaw(Old.BodyYaw(P.Seed, PlanetSpinAt(Day, Time)))) });
			// Another planet's turn in the world.
			WorstOther = std::max(WorstOther, TurnGap(Pin.BodyTurn(QYaw(PlanetSpinAt(DayQ, Time))), QYaw(Old.BodyYaw(Q.Seed, PlanetSpinAt(DayQ, Time)))));
			// The orbit's velocity.
			const double H = P.PeriodS * 1.0e-5;
			const FVec3d A = PlanetOffset(P, Time - H), B = PlanetOffset(P, Time + H);
			const FVec3d Fd{ (B.X - A.X) / (2.0 * H), (B.Y - A.Y) / (2.0 * H), (B.Z - A.Z) / (2.0 * H) };
			FFrameState Or;
			Tree.Resolve(F.Orbit, kUniverseFrame, Or);
			WorstVel = std::max(WorstVel, Length(VSub(Fd, Or.Vel)) / Length(Or.Vel));
		}
	}
	const bool bOk = WorstCentre < 1.0e-6 && WorstYaw < 1.0e-14 && WorstCam < 1.0e-5 && WorstGround < 1.0e-14 && WorstOther < 1.0e-14 && WorstVel < 1.0e-7;
	Uni::Check(1, "T1.frame.planet", "D-311 a planet's frames: the pinned world's origin, turn, camera and bodies' turns those of D-293 / D-299 (PlanetCentreAt, FWorldTurn) over an orbit, entered at any time with the world turned any way; the ground still; the orbit's velocity its rate")
		.Metric("camera_cm", WorstCam)
		.Pass(bOk, Uni::Fmt("400 planets, %zu times: centre %.1e cm (%zu to the bit), turn %.1e rad, camera %.1e cm, ground %.1e rad, another planet's turn %.1e rad; velocity %.1e of itself from finite differences", Steps, WorstCentre, CentreBits, WorstYaw, WorstCam, WorstGround, WorstOther, WorstVel));
}

UNI_TEST(frame, pin)
{
	Uni::FTestRng R(0xF3A4);
	const EPinPolicy Deep = EPinPolicy::DeepestMoving, Outer = EPinPolicy::OutermostMoving;
	size_t Bad = 0;
	std::string Which;
	auto Want = [&](bool bOk, const char* What) { if (!bOk) { ++Bad; Which += std::string(" [") + What + "]"; } };
	FFrameTree T;
	const FFrameId Star = T.Add(kUniverseFrame, EFrameMotion::Fixed, false, FFrameState{});
	const FFrameId Orbit = T.Add(Star, EFrameMotion::Rails, false, FFrameState{});
	const FFrameId Ground = T.Add(Orbit, EFrameMotion::Rails, true, FFrameState{});
	const FFrameId Ship = T.Add(Ground, EFrameMotion::Fixed, true, FFrameState{});
	const FFrameId Pilot = T.Add(Ship, EFrameMotion::Simulated, false, FFrameState{});
	const FFrameId Shuttle = T.Add(Ship, EFrameMotion::Fixed, true, FFrameState{});
	Want(T.SelectPin(Star, Deep) == kNoFrame && T.SelectPin(kUniverseFrame, Deep) == kNoFrame && T.SelectPin(kNoFrame, Deep) == kNoFrame, "in space alone: inertial");
	Want(T.SelectPin(Ground, Deep) == Ground && T.SelectPin(Ground, Outer) == Ground, "on foot on a planet: the planet");
	Want(T.SelectPin(Pilot, Deep) == Ground && T.SelectPin(Pilot, Outer) == Ground, "in a landed ship: the planet");
	T.SetMotion(Ship, EFrameMotion::Simulated);
	Want(T.SelectPin(Pilot, Deep) == Ship, "flying in air, deepest: the ship");
	Want(T.SelectPin(Pilot, Outer) == Ground, "flying in air, outermost (D-287): the planet");
	T.Reparent(Ship, Star);
	Want(T.SelectPin(Pilot, Deep) == Ship && T.SelectPin(Pilot, Outer) == Ship, "in space: the ship");
	Want(T.SelectPin(Shuttle, Deep) == Ship && T.SelectPin(Shuttle, Outer) == Ship, "in a docked shuttle: its carrier");
	T.SetMotion(Shuttle, EFrameMotion::Simulated);
	T.Reparent(Shuttle, Star);
	Want(T.SelectPin(Shuttle, Deep) == Shuttle, "launched: the shuttle");

	// Pinning: in place nothing in the world turns, and the pinned frame's turn in the world stays;
	// aligned, the frame's axes are the world's, and the turn returned keeps every direction.
	double WorstPlace = 0.0, WorstAlign = 0.0, WorstKeep = 0.0;
	for (int I = 0; I < 20000; ++I)
	{
		FWorldPin P;
		P.Turn = RandTurn(R);
		const FQuatd Start = P.Turn;
		const FQuatd Node = RandTurn(R);
		const FVec3d V = RandVec(R, 1.0);
		P.PinInPlace(1u, Node);
		P.Follow(Node);
		WorstPlace = std::max(WorstPlace, TurnGap(P.Turn, Start));
		const FQuatd Later = RandTurn(R);
		P.Follow(Later);
		WorstPlace = std::max(WorstPlace, TurnGap(P.BodyTurn(Later), P.PinnedTurn()));
		const FVec3d U = P.ToUniversal(V);
		const FQuatd Give = P.PinAligned(2u, Node);
		WorstKeep = std::max(WorstKeep, Length(VSub(P.ToUniversal(QRotate(Give, V)), U)));
		WorstAlign = std::max(WorstAlign, TurnGap(P.BodyTurn(Node), FQuatd{}));
		const FQuatd Held = P.Turn;
		P.Release();
		P.Follow(Later);   // nothing pinned: the turn holds
		WorstPlace = std::max(WorstPlace, TurnGap(P.Turn, Held));
	}
	const bool bOk = Bad == 0 && WorstPlace < 1.0e-14 && WorstAlign < 1.0e-14 && WorstKeep < 1.0e-14;
	Uni::Check(1, "T1.frame.pin", "D-311 the world's pin: the frame chosen on foot, landed, flying in air (by either policy), in space, docked and launched; pinned in place nothing in the world turns, pinned aligned the turn returned keeps every direction; released, it holds")
		.Pass(bOk, Uni::Fmt("8 cases, %zu wrong%s; 20,000 pins: in place %.1e rad, aligned %.1e rad, directions kept %.1e", Bad, Which.c_str(), WorstPlace, WorstAlign, WorstKeep));
}

UNI_TEST(frame, turned)
{
	Uni::FTestRng R(0xF3A6);
	double WorstView = 0.0, WorstFar = 0.0;
	for (int I = 0; I < 20; ++I)
	{
		FWorldPin P;
		FCoord Origin = RandCoord(R);
		FVec3f Fr{ float(R.Unit()), float(R.Unit()), float(R.Unit()) };
		const FVec3d View = RandVec(R, LogRange(R, 1.0, 1.0e8));
		auto Universal = [&](FVec3f& OutF)
		{
			const FVec3d V = P.ToUniversal(View);
			return LocalToUniversal(Origin, FVec3d{ V.X + double(Fr.X), V.Y + double(Fr.Y), V.Z + double(Fr.Z) }, OutF);
		};
		FVec3f F0;
		const FCoord C0 = Universal(F0);
		const FVec3d Body = RandVec(R, 5.0e8);   // from the view, in the universe's axes
		for (int K = 0; K < 1000; ++K)
		{
			P.TurnAbout(View, QAxisAngle(RandVec(R, 1.0), Range(R, 0.0, 0.05)), Origin, Fr);
			FVec3f F;
			const FCoord C = Universal(F);
			WorstView = std::max(WorstView, Length(FrameShift(C0, F0, C, F)));
			WorstFar = std::max(WorstFar, std::fabs(Length(P.ToWorld(Body)) - Length(Body)));
		}
	}
	const bool bOk = WorstView < 1.0e-3 && WorstFar < 1.0e-5;
	Uni::Check(1, "T1.frame.turned", "D-314 the world turned about the view, any way and at any rate, for 1,000 frames: the view keeps its universal place (1e-3 cm), a body 5,000 km off its distance (1e-5 cm)")
		.Pass(bOk, Uni::Fmt("20 x 1,000 turns: the view %.1e cm, the body's distance %.1e cm", WorstView, WorstFar));
}

UNI_TEST(frame, reach)
{
	Uni::FTestRng R(0xF3A5);
	const double Dist[3] = { 1.0e9, 1.496e13, 3.0857e18 };
	double Worst[3] = { 0.0, 0.0, 0.0 };
	for (int D = 0; D < 3; ++D)
	{
		for (int I = 0; I < 5000; ++I)
		{
			// Out to the universe through a turned frame and back into it.
			FFrameState P, C;
			P.Pos = ToExact(RandCoord(R));
			P.Rot = RandTurn(R);
			C.Pos = ToExact(RandVec(R, Dist[D]));
			Worst[D] = std::max(Worst[D], Gap(Relative(Compose(P, C), P).Pos, C.Pos));
		}
	}
	// The rule's grounds: fine near a planet and across a system, not between stars.
	const bool bOk = Worst[0] < 1.0e-5 && Worst[1] < 0.1 && Worst[2] > 10.0;
	Uni::Check(1, "T1.frame.reach", "D-311 how far a turning frame holds a place: under 1e-5 cm at 10,000 km, under 1 mm at 1 AU, not at a parsec (ships reparent to a frame that does not turn)")
		.Pass(bOk, Uni::Fmt("through a turned frame and back: %.1e cm at 10,000 km, %.1e cm at 1 AU, %.1e cm at 1 pc", Worst[0], Worst[1], Worst[2]));
}
