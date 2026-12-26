// UniPawnTrace.cpp
// uu.PawnTrace [seconds]: a diagnostic. Records the player's character for some seconds (10 by
// default), one row a frame after everything has ticked (what the frame draws), and writes
// Saved/UniPawnTrace.csv: where the capsule, its mesh, a bone and the camera are against each other,
// so a jitter seen in motion can be told by its part: the body's path, the mesh on it, the pose, or
// the camera's timing. Reads only; changes nothing.

#include "UnifiedUniverseModule.h"

#include "Camera/PlayerCameraManager.h"
#include "Components/CapsuleComponent.h"
#include "Components/PrimitiveComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/World.h"
#include "GameFramework/Character.h"
#include "GameFramework/CharacterMovementComponent.h"
#include "GameFramework/PlayerController.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformTime.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"

namespace UniPawnTrace
{
	struct FState
	{
		FDelegateHandle Handle;
		TWeakObjectPtr<UWorld> World;
		double EndAt = 0.0;
		bool bFirst = true;
		FVector Origin = FVector::ZeroVector;   // the capsule at the first row: rows are small numbers
		FVector Up = FVector::UpVector;
		FVector Fwd = FVector::ForwardVector;
		FVector Right = FVector::RightVector;
		FVector LastLoc = FVector::ZeroVector;
		TArray<FString> Rows;
	};

	static FState GState;

	static void Finish()
	{
		FWorldDelegates::OnWorldPostActorTick.Remove(GState.Handle);
		GState.Handle.Reset();
		const FString Path = FPaths::ProjectSavedDir() / TEXT("UniPawnTrace.csv");
		const bool bOk = FFileHelper::SaveStringArrayToFile(GState.Rows, *Path);
		UE_LOG(LogUnifiedUniverse, Log, TEXT("UnifiedUniverse: pawn trace: %d frames %s %s"), FMath::Max(GState.Rows.Num() - 1, 0), bOk ? TEXT("written to") : TEXT("NOT written to"), *Path);
		GState.Rows.Reset();
	}

	/** V on the trace's axes: along the ground (forward, right) and up. */
	static FString Axes(const FVector& V)
	{
		return FString::Printf(TEXT("%.5f,%.5f,%.5f"), FVector::DotProduct(V, GState.Fwd), FVector::DotProduct(V, GState.Right), FVector::DotProduct(V, GState.Up));
	}

	static void OnPostTick(UWorld* InWorld, ELevelTick, float DeltaSeconds)
	{
		if (!GState.World.IsValid()) { Finish(); return; }
		if (InWorld != GState.World.Get()) { return; }
		const APlayerController* PC = InWorld->GetFirstPlayerController();
		const ACharacter* Ch = PC ? Cast<ACharacter>(PC->GetPawn()) : nullptr;
		const UCharacterMovementComponent* Move = Ch ? Ch->GetCharacterMovement() : nullptr;
		const USkeletalMeshComponent* Mesh = Ch ? Ch->GetMesh() : nullptr;
		if (!Move || !Mesh || !PC->PlayerCameraManager || FPlatformTime::Seconds() > GState.EndAt) { Finish(); return; }

		const FVector Loc = Ch->GetActorLocation();
		if (GState.bFirst)
		{
			GState.bFirst = false;
			GState.Origin = Loc;
			GState.LastLoc = Loc;
			GState.Up = -Move->GetGravityDirection();
			GState.Fwd = FVector::VectorPlaneProject(PC->PlayerCameraManager->GetCameraRotation().Vector(), GState.Up).GetSafeNormal();
			GState.Right = FVector::CrossProduct(GState.Up, GState.Fwd);
			GState.Rows.Add(TEXT("frame,dt_ms,falling,loc_f,loc_r,loc_u,step_f,step_r,step_u,vel_f,vel_r,vel_u,mesh_f,mesh_r,mesh_u,pelvis_f,pelvis_r,pelvis_u,cam_f,cam_r,cam_u,camdir_f,camdir_r,camdir_u,actorfwd_f,actorfwd_r,actorfwd_u,actorup_f,actorup_r,actorup_u,meshfwd_f,meshfwd_r,meshfwd_u,grav_scale,grav_f,grav_r,grav_u,base"));
		}
		const FVector Cam = PC->PlayerCameraManager->GetCameraLocation();
		const UPrimitiveComponent* Base = Ch->GetMovementBase();
		FString Row = FString::Printf(TEXT("%llu,%.4f,%d,"), uint64(GFrameCounter), DeltaSeconds * 1000.0f, Move->IsFalling() ? 1 : 0);
		Row += Axes(Loc - GState.Origin) + TEXT(",");
		Row += Axes(Loc - GState.LastLoc) + TEXT(",");
		Row += Axes(Move->Velocity) + TEXT(",");
		Row += Axes(Mesh->GetComponentLocation() - Loc) + TEXT(",");
		Row += Axes(Mesh->GetSocketLocation(FName(TEXT("pelvis"))) - Loc) + TEXT(",");
		Row += Axes(Cam - Loc) + TEXT(",");
		Row += Axes(PC->PlayerCameraManager->GetCameraRotation().Vector()) + TEXT(",");
		Row += Axes(Ch->GetActorForwardVector()) + TEXT(",");
		Row += Axes(Ch->GetActorUpVector()) + TEXT(",");
		Row += Axes(Mesh->GetForwardVector()) + TEXT(",");
		Row += FString::Printf(TEXT("%.7f,"), Move->GravityScale);
		Row += Axes(Move->GetGravityDirection()) + TEXT(",");
		Row += Base ? Base->GetName() : FString(TEXT("none"));
		GState.Rows.Add(MoveTemp(Row));
		GState.LastLoc = Loc;
	}

	static void Start(const TArray<FString>& Args, UWorld* InWorld)
	{
		if (!InWorld || !InWorld->IsGameWorld()) { return; }
		if (GState.Handle.IsValid()) { Finish(); }
		const double Seconds = Args.Num() > 0 ? FMath::Clamp(FCString::Atod(*Args[0]), 1.0, 60.0) : 10.0;
		GState = FState();
		GState.World = InWorld;
		GState.EndAt = FPlatformTime::Seconds() + Seconds;
		GState.Handle = FWorldDelegates::OnWorldPostActorTick.AddStatic(&OnPostTick);
		UE_LOG(LogUnifiedUniverse, Log, TEXT("UnifiedUniverse: pawn trace: recording %.0f s"), Seconds);
	}

	static FAutoConsoleCommandWithWorldAndArgs GCommand(TEXT("uu.PawnTrace"),
		TEXT("Record the player's character for some seconds (default 10) to Saved/UniPawnTrace.csv: capsule, mesh, pelvis, camera and gravity, a row a frame."),
		FConsoleCommandWithWorldAndArgsDelegate::CreateStatic(&Start));
}
