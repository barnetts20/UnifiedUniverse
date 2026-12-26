// UniFrame.h
// D-311 (SHIPS.md §2, phase S0): nested frames of reference, and the one the UE world is pinned to.
//
// THE TREE. A frame (a star, a planet's orbit, its turning surface, a ship, a docked shuttle) stores
// only its state in its PARENT's axes: offset, turn, velocity, angular velocity. Nothing propagates:
// when a ship moves, its own link changes and no other. Where one thing is from another is asked
// for (Resolve): both are composed up to their nearest common ancestor and differenced there.
// Id 0 is the universe (the root): a root child's offset is its universal coordinate.
//
// EXACTNESS. Offsets are whole centimetres (128-bit, as the coordinates) plus a fraction in double.
// Composing through a parent that has not turned, and differencing, stay integer: exact anywhere in
// the universe. PITFALL: through a TURNED parent the arm goes through double, so it rounds by about
// 1e-15 of its length: a few 1e-2 cm at an astronomical unit, tens of metres at a parsec. So a turning
// frame (a planet's surface) should hold only what is near it: past its reach, Reparent to the
// planet's orbit frame, which does not turn, or to the star's.
//
// THE PIN. The UE world is bound to one frame: universal = NodePos + Turn(world), with
// Turn = NodeRot * Mount. The pinned frame is still in the world whatever it does in the universe,
// so what stands in it needs no compensation. Mount is fixed at the moment of pinning, either so
// that nothing in the world turns (a planet), or so that the frame's own axes are the world's
// (a ship: its floor stays on -Z); the second returns the turn every actor must be given.
//
// Engine-agnostic (no UE includes). Checked by T1.frame.* (tests/test_frame.cpp).

#pragma once

#include "UniCoord.h"

#include <cmath>
#include <map>

namespace UniCore
{
	// ======================================================================================
	// Vectors and turns, in double
	// ======================================================================================

	inline FVec3d VAdd(const FVec3d& A, const FVec3d& B) { return FVec3d{ A.X + B.X, A.Y + B.Y, A.Z + B.Z }; }
	inline FVec3d VSub(const FVec3d& A, const FVec3d& B) { return FVec3d{ A.X - B.X, A.Y - B.Y, A.Z - B.Z }; }
	inline FVec3d VCross(const FVec3d& A, const FVec3d& B)
	{
		return FVec3d{ A.Y * B.Z - A.Z * B.Y, A.Z * B.X - A.X * B.Z, A.X * B.Y - A.Y * B.X };
	}

	/** A turn (unit quaternion). QMul(A, B) turns by B, then by A. */
	struct FQuatd
	{
		double X = 0.0, Y = 0.0, Z = 0.0, W = 1.0;

		/** Exactly no turn: the paths that must stay integer test this. */
		bool IsIdentity() const { return X == 0.0 && Y == 0.0 && Z == 0.0; }
	};

	inline FQuatd QMul(const FQuatd& A, const FQuatd& B)
	{
		return FQuatd{
			A.W * B.X + A.X * B.W + A.Y * B.Z - A.Z * B.Y,
			A.W * B.Y - A.X * B.Z + A.Y * B.W + A.Z * B.X,
			A.W * B.Z + A.X * B.Y - A.Y * B.X + A.Z * B.W,
			A.W * B.W - A.X * B.X - A.Y * B.Y - A.Z * B.Z };
	}

	inline FQuatd QInv(const FQuatd& Q) { return FQuatd{ -Q.X, -Q.Y, -Q.Z, Q.W }; }

	inline FQuatd QNormalize(const FQuatd& Q)
	{
		const double L = std::sqrt(Q.X * Q.X + Q.Y * Q.Y + Q.Z * Q.Z + Q.W * Q.W);
		return L > 0.0 ? FQuatd{ Q.X / L, Q.Y / L, Q.Z / L, Q.W / L } : FQuatd{};
	}

	/** V turned by Q. */
	inline FVec3d QRotate(const FQuatd& Q, const FVec3d& V)
	{
		if (Q.IsIdentity()) { return V; }
		const FVec3d U{ Q.X, Q.Y, Q.Z };
		FVec3d T = VCross(U, V);
		T = FVec3d{ 2.0 * T.X, 2.0 * T.Y, 2.0 * T.Z };
		const FVec3d C = VCross(U, T);
		return FVec3d{ V.X + Q.W * T.X + C.X, V.Y + Q.W * T.Y + C.Y, V.Z + Q.W * T.Z + C.Z };
	}

	/** A turn by Angle radians about a unit axis, right-handed in the formula's sense: about +Z it
	 *  takes X towards Y, UE's yaw (UniSpin.h's RotateYaw). */
	inline FQuatd QAxisAngle(const FVec3d& Axis, double Angle)
	{
		const double S = std::sin(0.5 * Angle);
		return FQuatd{ Axis.X * S, Axis.Y * S, Axis.Z * S, std::cos(0.5 * Angle) };
	}

	inline FQuatd QYaw(double Angle) { return QAxisAngle(FVec3d{ 0.0, 0.0, 1.0 }, Angle); }

	/** The yaw of a turn about +Z, in [0, 2 pi). Of any other turn it is not the whole turn. */
	inline double QYawOf(const FQuatd& Q)
	{
		constexpr double TwoPi = 6.283185307179586476925286766559;
		const double A = 2.0 * std::atan2(Q.Z, Q.W);
		const double M = std::fmod(A, TwoPi);
		return M < 0.0 ? M + TwoPi : M;
	}

	// ======================================================================================
	// Exact offsets
	// ======================================================================================

	/** Per axis: whole centimetres (two's complement, 128-bit) plus a fraction in [0, 1). */
	struct FExactVec
	{
		FU128 W[3];
		double F[3] = { 0.0, 0.0, 0.0 };
	};

	/** An integer-valued double as 128-bit two's complement (as AddDisplacement's carry). */
	inline FU128 WholeToS128(double N)
	{
		const double A = std::fabs(N);
		if (A < 9.0e18) { return FU128::FromI64(i64(N)); }
		int E;
		const double Fr = std::frexp(A, &E);
		const FU128 M = Shl(FU128::FromU64(u64(std::ldexp(Fr, 53))), E - 53);
		return N < 0.0 ? Neg(M) : M;
	}

	/** Moves V's whole part out of the fraction, leaving it in [0, 1). */
	inline void SetExactAxis(FExactVec& Out, int I, const FU128& Whole, double V)
	{
		double N = std::floor(V);
		double F = V - N;
		if (F >= 1.0) { F = 0.0; N += 1.0; }
		Out.W[I] = Add(Whole, WholeToS128(N));
		Out.F[I] = F;
	}

	inline FExactVec ToExact(const FVec3d& V)
	{
		FExactVec R;
		SetExactAxis(R, 0, FU128{}, V.X);
		SetExactAxis(R, 1, FU128{}, V.Y);
		SetExactAxis(R, 2, FU128{}, V.Z);
		return R;
	}

	/** A universal coordinate as a root child's offset. */
	inline FExactVec ToExact(const FCoord& C, const FVec3d& Fraction = FVec3d{})
	{
		const double Fr[3] = { Fraction.X, Fraction.Y, Fraction.Z };
		FExactVec R;
		for (int I = 0; I < 3; ++I) { SetExactAxis(R, I, C.Axis(I), Fr[I]); }
		return R;
	}

	inline FExactVec EAdd(const FExactVec& A, const FExactVec& B)
	{
		FExactVec R;
		for (int I = 0; I < 3; ++I) { SetExactAxis(R, I, Add(A.W[I], B.W[I]), A.F[I] + B.F[I]); }
		return R;
	}

	inline FExactVec ESub(const FExactVec& A, const FExactVec& B)
	{
		FExactVec R;
		for (int I = 0; I < 3; ++I) { SetExactAxis(R, I, Sub(A.W[I], B.W[I]), A.F[I] - B.F[I]); }
		return R;
	}

	/** Rounded to double: to the shorter way round the universe, as the coordinates' Sub. */
	inline FVec3d ToDouble(const FExactVec& A)
	{
		return FVec3d{ S128ToDouble(A.W[0]) + A.F[0], S128ToDouble(A.W[1]) + A.F[1], S128ToDouble(A.W[2]) + A.F[2] };
	}

	/** A root child's offset as a universal coordinate and its fraction (float, as the coordinates
	 *  carry it). */
	inline void ToCoord(const FExactVec& A, FCoord& OutCoord, FVec3f& OutFraction)
	{
		float* Fr[3] = { &OutFraction.X, &OutFraction.Y, &OutFraction.Z };
		for (int I = 0; I < 3; ++I)
		{
			FU128 Whole = A.W[I];
			float F = float(A.F[I]);
			if (F >= 1.0f) { F = 0.0f; Whole = Add(Whole, FU128::FromU64(1)); }
			OutCoord.SetAxis(I, Whole);
			*Fr[I] = F;
		}
	}

	// ======================================================================================
	// Frame states
	// ======================================================================================

	/** A frame in another's axes: where its origin is, how it is turned, how both change. */
	struct FFrameState
	{
		FExactVec Pos;      // cm
		FQuatd Rot;         // its axes -> the other's
		FVec3d Vel;         // of its origin, cm/s
		FVec3d AngVel;      // rad/s
	};

	/** C, given in P's frame, in the frame P is given in. */
	inline FFrameState Compose(const FFrameState& P, const FFrameState& C)
	{
		FFrameState R;
		FVec3d Arm = ToDouble(C.Pos);
		if (P.Rot.IsIdentity())
		{
			R.Pos = EAdd(P.Pos, C.Pos);   // exact
			R.Rot = C.Rot;
		}
		else
		{
			Arm = QRotate(P.Rot, Arm);
			R.Pos = EAdd(P.Pos, ToExact(Arm));
			R.Rot = QNormalize(QMul(P.Rot, C.Rot));
		}
		R.Vel = VAdd(VAdd(P.Vel, VCross(P.AngVel, Arm)), QRotate(P.Rot, C.Vel));
		R.AngVel = VAdd(P.AngVel, QRotate(P.Rot, C.AngVel));
		return R;
	}

	/** A seen from B, both given in one frame: Compose(B, Relative(A, B)) is A. */
	inline FFrameState Relative(const FFrameState& A, const FFrameState& B)
	{
		FFrameState R;
		const FExactVec D = ESub(A.Pos, B.Pos);
		const FVec3d Arm = ToDouble(D);
		const FQuatd Inv = QInv(B.Rot);
		if (B.Rot.IsIdentity())
		{
			R.Pos = D;   // exact
			R.Rot = A.Rot;
		}
		else
		{
			R.Pos = ToExact(QRotate(Inv, Arm));
			R.Rot = QNormalize(QMul(Inv, A.Rot));
		}
		R.Vel = QRotate(Inv, VSub(VSub(A.Vel, B.Vel), VCross(B.AngVel, Arm)));
		R.AngVel = QRotate(Inv, VSub(A.AngVel, B.AngVel));
		return R;
	}

	// ======================================================================================
	// The tree
	// ======================================================================================

	using FFrameId = u32;
	constexpr FFrameId kUniverseFrame = 0;          // the root
	constexpr FFrameId kNoFrame = 0xFFFFFFFFu;

	enum class EFrameMotion : u32
	{
		Fixed,       // at rest in its parent: a star, a landed ship, a docked shuttle
		Rails,       // a function of the clock: an orbit, a planet's turn
		Simulated,   // moved by its own integrator: a ship in flight
	};

	struct FFrameNode
	{
		FFrameId Parent = kUniverseFrame;
		EFrameMotion Motion = EFrameMotion::Fixed;
		bool bCanPin = false;   // something to stand in: a planet's surface, a ship
		FFrameState State;      // in the parent's axes
	};

	/** Which of the frames someone is in the world is pinned to. */
	enum class EPinPolicy : u32
	{
		DeepestMoving,     // the innermost that moves in its parent: a ship in flight, air or space
		OutermostMoving,   // D-287: the outermost: the planet, for a ship flying in its air
	};

	class FFrameTree
	{
	public:
		/** Ids are never reused, so a stale one is unknown rather than another frame. kNoFrame: the
		 *  parent is unknown. */
		FFrameId Add(FFrameId Parent, EFrameMotion Motion, bool bCanPin, const FFrameState& State)
		{
			if (!IsValid(Parent)) { return kNoFrame; }
			FFrameNode N;
			N.Parent = Parent;
			N.Motion = Motion;
			N.bCanPin = bCanPin;
			N.State = State;
			const FFrameId Id = NextId++;
			Nodes[Id] = N;
			return Id;
		}

		/** Its children go to its parent, keeping their universal states. */
		bool Remove(FFrameId Id)
		{
			const auto It = Nodes.find(Id);
			if (It == Nodes.end()) { return false; }
			const FFrameNode N = It->second;
			for (auto& KV : Nodes)
			{
				if (KV.second.Parent == Id && KV.first != Id)
				{
					KV.second.State = Compose(N.State, KV.second.State);
					KV.second.Parent = N.Parent;
				}
			}
			Nodes.erase(Id);
			return true;
		}

		void Clear() { Nodes.clear(); }
		size_t Num() const { return Nodes.size(); }
		bool IsValid(FFrameId Id) const { return Id == kUniverseFrame || Nodes.count(Id) != 0; }

		const FFrameNode* Find(FFrameId Id) const
		{
			const auto It = Nodes.find(Id);
			return It == Nodes.end() ? nullptr : &It->second;
		}

		bool SetState(FFrameId Id, const FFrameState& State)
		{
			const auto It = Nodes.find(Id);
			if (It == Nodes.end()) { return false; }
			It->second.State = State;
			return true;
		}

		bool SetMotion(FFrameId Id, EFrameMotion Motion)
		{
			const auto It = Nodes.find(Id);
			if (It == Nodes.end()) { return false; }
			It->second.Motion = Motion;
			return true;
		}

		/** Whether A is B or above it. */
		bool IsAncestor(FFrameId A, FFrameId B) const
		{
			for (;;)
			{
				if (A == B) { return true; }
				const FFrameNode* N = Find(B);
				if (!N) { return false; }
				B = N->Parent;
			}
		}

		/** The nearest frame above both (either itself, if it is above the other). */
		FFrameId CommonAncestor(FFrameId A, FFrameId B) const
		{
			while (!IsAncestor(A, B)) { A = Find(A)->Parent; }
			return A;
		}

		/** A's state in B's frame, whichever way round they hang. */
		bool Resolve(FFrameId A, FFrameId B, FFrameState& Out) const
		{
			if (!IsValid(A) || !IsValid(B)) { return false; }
			const FFrameId C = CommonAncestor(A, B);
			const FFrameState Sa = Up(A, C);
			Out = B == C ? Sa : Relative(Sa, Up(B, C));
			return true;
		}

		/** Hangs a frame under another (takeoff, docking, leaving a system), its universal state kept:
		 *  nothing is seen to move. False: unknown, or the new parent is inside the frame. */
		bool Reparent(FFrameId Id, FFrameId NewParent)
		{
			if (Id == kUniverseFrame || !Find(Id) || !IsValid(NewParent) || IsAncestor(Id, NewParent)) { return false; }
			FFrameState S;
			if (!Resolve(Id, NewParent, S)) { return false; }
			FFrameNode& N = Nodes[Id];
			N.Parent = NewParent;
			N.State = S;
			return true;
		}

		/** The frame to pin the world to for someone in Occupied: by the policy, of the frames it is
		 *  in that can be pinned and move in their parents. A landed ship does not move in the
		 *  planet's surface, so the planet is chosen; a docked shuttle's carrier likewise. kNoFrame:
		 *  none (the inertial frame). */
		FFrameId SelectPin(FFrameId Occupied, EPinPolicy Policy) const
		{
			FFrameId Best = kNoFrame;
			for (const FFrameNode* N = Find(Occupied); N; Occupied = N->Parent, N = Find(Occupied))
			{
				if (!N->bCanPin || N->Motion == EFrameMotion::Fixed) { continue; }
				Best = Occupied;
				if (Policy == EPinPolicy::DeepestMoving) { break; }
			}
			return Best;
		}

	private:
		/** A's state in its ancestor To. */
		FFrameState Up(FFrameId A, FFrameId To) const
		{
			FFrameState S;
			while (A != To)
			{
				const FFrameNode* N = Find(A);
				S = Compose(N->State, S);
				A = N->Parent;
			}
			return S;
		}

		std::map<FFrameId, FFrameNode> Nodes;
		FFrameId NextId = 1;
	};

	// ======================================================================================
	// The pin
	// ======================================================================================

	/** The UE world's turn against the universe's axes, and the frame it follows (the header). */
	struct FWorldPin
	{
		FQuatd Turn;                    // universal = Turn(world)
		FQuatd Mount;                   // while pinned: Turn = NodeRot * Mount
		FFrameId Node = kNoFrame;

		bool IsPinned() const { return Node != kNoFrame; }

		/** Pinned to a frame whose turn in the universe is NodeRot, the world's turn kept: nothing in
		 *  the world turns. */
		void PinInPlace(FFrameId Id, const FQuatd& NodeRot)
		{
			Node = Id;
			Mount = QNormalize(QMul(QInv(NodeRot), Turn));
		}

		/** Pinned with the frame's axes the world's. Returns the turn about the frame's origin that
		 *  every actor (and its velocity) must be given for the universe not to be seen to turn. */
		FQuatd PinAligned(FFrameId Id, const FQuatd& NodeRot)
		{
			const FQuatd Old = Turn;
			Node = Id;
			Mount = FQuatd{};
			Turn = NodeRot;
			return QNormalize(QMul(QInv(Turn), Old));
		}

		/** The pinned frame's turn now: the world's follows it. */
		void Follow(const FQuatd& NodeRot)
		{
			if (IsPinned()) { Turn = QNormalize(QMul(NodeRot, Mount)); }
		}

		/** Let go: the turn holds, so nothing in the world turns. */
		void Release() { Node = kNoFrame; Mount = FQuatd{}; }

		/** Back to the universe's axes (a new start: nothing in the world to keep). */
		void Reset() { *this = FWorldPin(); }

		FVec3d ToUniversal(const FVec3d& World) const { return QRotate(Turn, World); }
		FVec3d ToWorld(const FVec3d& Universal) const { return QRotate(QInv(Turn), Universal); }

		/** Turns the world by Dq (its own axes) about the world point Pivot, which keeps its universal
		 *  place to Origin's fraction (float): Origin and its fraction are where the world's origin
		 *  is, moved to suit. For what turns by its own hand: a pinned ship's rotation, a test. */
		void TurnAbout(const FVec3d& Pivot, const FQuatd& Dq, FCoord& Origin, FVec3f& Fraction)
		{
			const FVec3d Before = ToUniversal(Pivot);
			Turn = QNormalize(QMul(Turn, Dq));
			AddDisplacement(Origin, Fraction, VSub(Before, ToUniversal(Pivot)));
		}

		/** A body's turn in the world. The pinned frame's is Mount's inverse, exactly constant. */
		FQuatd BodyTurn(const FQuatd& BodyRot) const { return QNormalize(QMul(QInv(Turn), BodyRot)); }
		FQuatd PinnedTurn() const { return QInv(Mount); }
	};
}
