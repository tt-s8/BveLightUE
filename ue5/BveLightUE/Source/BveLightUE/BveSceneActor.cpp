#include "BveSceneActor.h"
#include "BveSceneActorPrivate.h"
#include "DynamicRHI.h"
#include "RHIGlobals.h"
#include "RenderTimer.h"

#include "BveFeatures.h"
#include "BveVr.h"
#include "BveLink.h"
#include "BveTwoSidedRt.h"
#include "Async/Async.h"

#include "Camera/CameraActor.h"
#include "Camera/CameraComponent.h"
#include "Components/DirectionalLightComponent.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Components/SkyAtmosphereComponent.h"
#include "Components/VolumetricCloudComponent.h"
#include "Curves/CurveFloat.h"
#include "Components/SkyLightComponent.h"
#include "Components/PointLightComponent.h"
#include "Components/SpotLightComponent.h"
#include "Components/RectLightComponent.h"
#include "Components/ExponentialHeightFogComponent.h"
#include "Engine/ExponentialHeightFog.h"
#include "Engine/DirectionalLight.h"
#include "Engine/Engine.h"
#include "Engine/GameViewportClient.h"
#include "Engine/SkyLight.h"
#include "Engine/StaticMesh.h"
#include "Engine/Texture2D.h"
#include "Engine/World.h"
#include "GameFramework/PlayerController.h"
#include "HAL/PlatformTime.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialParameterCollection.h"
#include "Materials/MaterialParameterCollectionInstance.h"
#include "MeshDescription.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "ShaderCompiler.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshOperations.h"
#include "TextureResource.h"
#include "UnrealClient.h"

DEFINE_LOG_CATEGORY(LogBve);

// the engine's atmosphere, for the test steps of ApplySweep (aerial perspective)
TWeakObjectPtr<USkyAtmosphereComponent> GBveAtmosphere;

namespace
{
// The camera does not go this far in one frame on a ride: 50 m (ApplyFrame). (At 130 km/h a frame would have to
// take 1.4 s; a jump within the same scenery that is shorter brings few new objects into range.)
const double kJumpStepCm = 5000.0;
// A twin group (edge fade) that has been empty for this long is destroyed: a minute of FadeClock. (At a tenth of
// that - the wait after which an empty group is taken out of the scene at 100 frames a second - the kinds that
// come round every few seconds were made anew each time: 2,700 twins made and dropped in two minutes.)
const double kTwinDropSec = 60.0;
}  // namespace

// ---------------------------------------------------------------- game mode

ABveGameMode::ABveGameMode()
{
	DefaultPawnClass = nullptr;
}

void ABveGameMode::StartPlay()
{
	Super::StartPlay();
	FString Value;
	if (FParse::Value(FCommandLine::Get(), TEXT("-BlScene="), Value) || FParse::Value(FCommandLine::Get(), TEXT("-BveLink="), Value))
	{
		GetWorld()->SpawnActor<ABveSceneActor>();
	}
}

// ---------------------------------------------------------------- scene actor

ABveSceneActor::ABveSceneActor()
{
	PrimaryActorTick.bCanEverTick = true;
	RootComponent = CreateDefaultSubobject<USceneComponent>(TEXT("Root"));
	RootComponent->SetMobility(EComponentMobility::Static);
}

ABveSceneActor::~ABveSceneActor() = default;

// The component of a group: made when the first object of its mesh and material is listed, once both have arrived.
// bFade: the group's twin, for the objects that are fading in (BveSceneActor.h, edge fade) - the same in everything
// but the material, which is the fade twin, and one custom data float for each instance: how far it has come in.
bool ABveSceneActor::MakeGroupComponent(FGroup& G, const blf::Instance& In, bool bFade)
{
	const bool bSky = (In.flags & blf::INST_SKY) != 0;
	const bool bDynamic = (In.flags & blf::INST_DYNAMIC) != 0;
	TObjectPtr<UStaticMesh>* Mesh = MeshById.Find(In.mesh);
	TObjectPtr<UMaterialInstanceDynamic>* Mat = MaterialById.Find(In.material);
	if (!Mesh || !Mat)
	{
		return false;  // not arrived yet: shown from a later frame on
	}
	UMaterialInterface* Material = bFade ? FadeMaterialFor(In.material) : Mat->Get();
	if (!Material)
	{
		return false;  // (no fade twin to be had: the caller lists the object in its own group)
	}
	// (route objects: two-sided for ray tracing only, BveTwoSidedRt.h; the sky dome is not traced)
	UInstancedStaticMeshComponent* Comp = bSky ? NewObject<UInstancedStaticMeshComponent>(this) : NewObject<UBveRtTwoSidedIsm>(this);
	// Objects that move (other trains, the own train, the sky dome around the camera) are
	// movable components: the engine then writes motion vectors for them, which the
	// temporal anti-aliasing needs to keep them sharp.
	Comp->SetMobility((bSky || bDynamic) ? EComponentMobility::Movable : EComponentMobility::Static);
	Comp->SetStaticMesh(*Mesh);
	Comp->SetMaterial(0, Material);
	if (bFade)
	{
		Comp->SetNumCustomDataFloats(1);  // (0 for an instance until it is written: not drawn)
	}
	Comp->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	Comp->SetCanEverAffectNavigation(false);
	// Route objects are often modelled with the visible side only (the inside of a tunnel,
	// a wall seen from the track): they must still stop the sun from the other side.
	Comp->bCastShadowAsTwoSided = true;
	if (const blf::Material* Rec = MaterialRecords.Find(In.material))
	{
		if (Rec->flags & blf::MAT_NO_SHADOW)
		{
			Comp->SetCastShadow(false);
		}
	}
	if (bSky)
	{
		Comp->SetCastShadow(false);
		Comp->bAffectDynamicIndirectLighting = false;
		Comp->bVisibleInRayTracing = false;
		// far behind everything else: scaled up around the camera, which does not change how it looks
		const float Radius = FMath::Max((*Mesh)->GetBounds().SphereRadius, 1.f);
		G.SkyScale = FMath::Max(1.f, 3.0e6f / Radius);  // about 30 km
		SkyInvScale = 1.f / G.SkyScale;
		AppliedFogScale = -1.f;
		if (UMaterialInterface* SkyParent = LoadObject<UMaterialInterface>(nullptr, TEXT("/Game/BVE/Materials/M_Bve_Sky.M_Bve_Sky")))
		{
			UMaterialInstanceDynamic* SkyMID = UMaterialInstanceDynamic::Create(SkyParent, this);
			if (const blf::Material* Rec = MaterialRecords.Find(In.material))
			{
				BindTexture(SkyMID, *Rec);
				FLinearColor Tint = GammaToLinear(Rec->diffuse, 1.f);
				SkyBaseTints.Add(Tint);  // (its colour of the hour: ApplyGatedLights, this same tick - AppliedSkyScale below)
				// (the mean of the whole picture, as the background test takes it; the sender's smallest level -
				// one texel, a corner one when it sends a single level - only if that is not there)
				const FLinearColor* Mean = TextureAll.Find(Rec->texture);
				Mean = Mean ? Mean : TextureMean.Find(Rec->texture);
				if (Mean)
				{
					G.SkyMeanPart = FLinearColor(Mean->R * Tint.R, Mean->G * Tint.G, Mean->B * Tint.B, 1.f);
					SkyMeanSum += G.SkyMeanPart;
					UpdateSkyLightColor();
				}
			}
			else
			{
				SkyBaseTints.Add(FLinearColor::White);
			}
			SkyMaterials.Add(SkyMID);
			SkyToneRev.Add(0);  // (the colour table: PublishToneCurve, from the fog update this part forces)
			AppliedSkyScale = -1.0e9f;  // a new dome part: every part is tinted anew (a part made at sunset stayed untinted for seconds)
			G.SkyMID = SkyMID;
			Comp->SetMaterial(0, SkyMID);
		}
	}
	Comp->SetupAttachment(RootComponent);
	G.bDynamic = bDynamic && !bSky;
	G.bSky = bSky;
	G.bFade = bFade;
	// Moving objects in components of their own (bSoloDynamic): the group's component never gets an instance,
	// it only carries the mesh and the material for them, and stays out of the scene (in it, it was one more
	// empty component to look at every frame for each kind of object that ever moved).
	if (!(G.bDynamic && bSoloDynamic))
	{
		Comp->RegisterComponent();
	}
	Components.Add(Comp);
	G.Component = Comp;
	if (bFade)
	{
		FadeGroupKeys.AddUnique(GroupKey(In.mesh, In.material, In.flags | kInstFadeTwin));
	}
	return true;
}

// Is this object, listed now, fading in (BveSceneActor.h, edge fade)? One that is new - not shown in the last
// frame, not kept, not in the first list of a new world - and far away starts to.
bool ABveSceneActor::FadesIn(const blf::Instance& In, const UStaticMesh* Mesh, const FVector& CamPos, bool bWorldStart)
{
	++FadeAsked;
	if (KeptIdSet.Contains(In.id))
	{
		// kept behind the camera, and shown there by its own group at full coverage - also one that went while it
		// was still fading in: it has come in
		FadeStart.Remove(In.id);
		return false;
	}
	if (FFade* Fade = FadeStart.Find(In.id))
	{
		// (once it has come in, the frame's sweep takes it off the list; one that was not listed for some frames
		// goes on from where the time has brought it)
		Fade->Seen = FadeTick;
		return FadeClock - Fade->Start < (double)EdgeFadeSec;
	}
	if (ShownIds.Contains(In.id))
	{
		return false;
	}
	++FadeAskedNew;  // not shown in the last frame
	// How far away: the nearest point of the box around its shape - not its origin, which may lie hundreds of
	// metres from the shape (a far backdrop, the plate at a tunnel's end; the keeping behind the camera found the same).
	const FBoxSphereBounds Bounds = Mesh ? Mesh->GetBounds() : FBoxSphereBounds(ForceInit);
	const FMatrix World = ToUnrealMatrix(In.world);
	if (FMath::IsNearlyZero(World.RotDeterminant(), 1.0e-12))
	{
		return false;  // (flattened along an axis - a flat sign can be: its matrix cannot be turned round to ask the distance; at once)
	}
	const FVector Nearest = World.TransformPosition(Bounds.GetBox().GetClosestPointTo(World.InverseTransformPosition(CamPos)));
	if (FVector::DistSquared(Nearest, CamPos) < FMath::Square((double)EdgeFadeFromM * 100.0))
	{
		++FadeNewNear;  // (ApplyFrame: many of these in a frame are a scene put up)
		return false;   // appears near the camera: at once (it stays "new" for no longer than this frame)
	}
	if (bWorldStart)
	{
		return false;
	}
	if (const double* Went = GoneIds.Find(In.id))
	{
		if (FadeClock - *Went <= kFadeGoneSec)
		{
			++FadeBackTotal;
			return false;  // it had come in, and was not listed for a moment
		}
	}
	FFade& Fade = FadeStart.Add(In.id);
	Fade.Start = FadeClock;
	Fade.Seen = FadeTick;
	// (whether something stood at its place until a moment ago is asked once the frame's list is complete: ApplyFrame)
	FadeNewScratch.Add(FFadeNew{In.id, In.mesh, World.GetOrigin()});
	return true;
}

float ABveSceneActor::FadeCoverage(uint32 Id)
{
	FFade* Fade = FadeStart.Find(Id);
	if (!Fade)
	{
		return 1.f;
	}
	Fade->Seen = FadeTick;
	return FMath::Clamp((float)((FadeClock - Fade->Start) / (double)EdgeFadeSec), 0.f, 1.f);
}

void ABveSceneActor::ApplyFrame(const uint8* Body)
{
	const blf::Frame* Frame = (const blf::Frame*)Body;
	const blf::Instance* Instances = (const blf::Instance*)(Frame + 1);
	ApplyFrameInputs(Frame);

	ApplyFrameCameraMatrix(Frame);

	const FVector CamPos = CameraToWorldMatrix.GetOrigin();
	const FVector CamForward = CameraToWorldMatrix.GetUnitAxis(EAxis::X);
	AheadPoints.Reset();
	BehindPoints.Reset();
	// where things stand, for the plugs at the ends of what is drawn (PlacePlugs)
	auto NotePoint = [&](const FVector& P)
	{
		const FVector D = P - CamPos;
		const double Dist = D.Size();
		if (Dist > 500.0)
		{
			const double Cos = (D | CamForward) / Dist;
			if (Cos > 0.7)
			{
				AheadPoints.Add(P);
			}
			else if (Cos < -0.5)
			{
				BehindPoints.Add(P);
			}
		}
	};

	// The scene was replaced (a jump to a station or by distance, a view change, another scenario): the sender
	// says so - it starts a new world then (blf::Frame::world), and what was kept is in the coordinates of the old
	// one. The camera moving 50 m in one frame was the test before, but the camera of a new world is back at the
	// origin, so a jump made near a world's start was never seen and the objects kept from the last place stood
	// around the new one (walls of another station showed up after a jump). (Guessing it here from how much of
	// the list is new also took the growing list of a loading scenario for a jump.)
	// (Found before the list is read: what a new world lists first does not fade in. What follows from it for
	// the things kept and the groups comes after the list, below.)
	const uint32 World = Frame->world;
	const double CamStep = FVector::Dist(CamPos, LastCameraPos);
	bool bJumped = false, bNewScenario = false;
	if (World == 0)
	{
		bJumped = CamStep > kJumpStepCm;  // a sender that does not tell (a scene file): 50 m in one frame is a jump, not a ride
	}
	else if (LastWorld != 0 && World != LastWorld)
	{
		bJumped = true;
		bNewScenario = (World >> 24) != (LastWorld >> 24);  // BVE loaded a scenario (another one, or the same again)
	}
	// Edge fade (BveSceneActor.h): the time this frame's fades are worked out for. What a new world lists while it
	// comes up appears at once, as BVE shows a new place; and nothing of the last world is fading any more (the
	// numbers start anew with the world: one of them may be another object's now).
	// "While it comes up" is EdgeFadeHoldSec from the world's first frame, not that frame alone: BVE does not
	// list a new place in one frame. After a jump the first frame of the new world has a handful of objects (11
	// of 2,300 on one route) and the next one the rest; a scenario that loads lists more and more for about
	// a second. With the first frame alone, the far half of every new place dissolved in after each jump.
	const double FadeLast = FadeNow;
	FadeNow = FPlatformTime::Seconds();
	++FadeTick;
	FadeNewScratch.Reset();
	FadeAsked = FadeAskedNew = FadeNewNear = 0;
	// A jump within the same scenery is a new place as well: the sender goes on with the world when enough of
	// it is still there (775 m further on that route: a third of the draws), and what the jump brought into
	// range - 2,500 of 3,300 objects there - is not "coming into range far away". The camera does not go 50 m in
	// one frame on a ride (kJumpStepCm, the same measure as for a sender that does not tell its worlds, above).
	// What was fading in is there at once as well: it was far away where the camera was, not where it is now.
	const bool bWorldFirst = bJumped || !bSeenFrame;
	const bool bCameraJumped = bSeenFrame && CamStep > kJumpStepCm;
	FadeClock += FMath::Clamp(FadeNow - FadeLast, 0.0, 0.1);
	if (bWorldFirst || bCameraJumped)
	{
		FadeStart.Reset();
		FadeHoldFrom = FadeClock;
	}
	if (bWorldFirst)
	{
		GoneIds.Reset();  // (numbers of another world)
	}
	const bool bWorldStart = bWorldFirst || bCameraJumped || FadeClock - FadeHoldFrom < (double)EdgeFadeHoldSec;

	// ---- instances: the whole list every frame; only groups whose transforms changed are touched
	PlacedInstances = 0;
	FrameSkyMax = -1.f;
	for (uint32 I = 0; I < Frame->instanceCount; ++I)
	{
		const blf::Instance& In = Instances[I];
		const bool bSky = (In.flags & blf::INST_SKY) != 0;
		const bool bDynamic = (In.flags & blf::INST_DYNAMIC) != 0;
		if (bSky)
		{
			// how bright this part of the route's sky is: its texture's mean colour (or white) times the
			// brighter of its diffuse and emissive colour (a black background is often a black texture
			// on an emissive white material)
			float Lum = 1.f;
			if (const blf::Material* Rec = MaterialRecords.Find(In.material))
			{
				FLinearColor Mean = FLinearColor::White;
				if (Rec->texture != blf::kNone)
				{
					// (the mean of the whole picture in linear light; the sender's smallest level - one texel, and
					// a corner one when it sends a single level - only if that is not there)
					const FLinearColor* M = TextureAll.Find(Rec->texture);
					M = M ? M : TextureMean.Find(Rec->texture);
					Mean = M ? *M : FLinearColor::White;  // (not arrived yet: counts as bright)
				}
				// (both in linear light: the emissive colour is gamma-encoded like the diffuse one)
				const FLinearColor D = GammaToLinear(Rec->diffuse, 1.f);
				const FLinearColor E = GammaToLinear(Rec->emissive, 1.f);
				const float Col = FMath::Max(FMath::Max3(D.R, D.G, D.B), FMath::Max3(E.R, E.G, E.B));
				Lum = Mean.GetLuminance() * FMath::Max(Col, 0.f);
			}
			FrameSkyMax = FMath::Max(FrameSkyMax, Lum);
		}
		if (bSky && !bKeepSky)
		{
			continue;
		}
		const uint32 Flags = In.flags & ~kInstFadeTwin;  // (that bit is this side's own: GroupKey)
		FGroup* List = &Groups.FindOrAdd(GroupKey(In.mesh, In.material, Flags));  // the group it is listed in
		if (!List->Component && !MakeGroupComponent(*List, In, /*bFade*/ false))
		{
			continue;  // its mesh or material has not arrived yet: shown from a later frame on
		}
		if (bSky)
		{
			// BVE's matrix places the dome relative to the camera
			List->Next.Emplace(ToUnrealMatrix(In.world) * FScaleMatrix(List->SkyScale) * CameraToWorldMatrix);
			List->NextIds.Add(0);
		}
		else
		{
			if (In.id == 0 && !bWarnedNoId)
			{
				// (every object has a number since link version 13 / scene file version 6: blformat.h)
				bWarnedNoId = true;
				UE_LOG(LogBve, Error, TEXT("an object without a number in the frame (mesh %u): the sender does not keep to the format"), In.mesh);
			}
			// Edge fade (BveSceneActor.h): an object that is fading in is listed in the twin of its group. One that
			// stands at the place of its group's list it had in the last frame was shown then, and is not fading
			// (what fades is not in this list) - the usual case, settled without a look-up. A moving object in a
			// component of its own stays in its group whatever FadesIn says: its component wears the fade twin
			// (the update of the moving objects below).
			const bool bAtItsPlace = bEdgeFade && In.id != 0 && List->ListedIds.IsValidIndex(List->NextIds.Num()) && List->ListedIds[List->NextIds.Num()] == In.id;
			FadeAsked += bAtItsPlace ? 1 : 0;  // (counted with those FadesIn is asked about: the objects of this frame, ApplyFrame)
			if (bEdgeFade && In.id != 0 && !bAtItsPlace
				&& FadesIn(In, List->Component->GetStaticMesh(), CamPos, bWorldStart) && !(List->bDynamic && bSoloDynamic))
			{
				FGroup& Twin = Groups.FindOrAdd(GroupKey(In.mesh, In.material, Flags | kInstFadeTwin));  // (the map may move: List is found again)
				if (Twin.Component || MakeGroupComponent(Twin, In, /*bFade*/ true))
				{
					List = &Twin;
				}
				else
				{
					// no fade twin to be had (FadeMaterialFor says why): it appears at once
					FadeStart.Remove(In.id);
					List = Groups.Find(GroupKey(In.mesh, In.material, Flags));
				}
			}
			List->Next.Emplace(ToUnrealMatrix(In.world));
			List->NextIds.Add(In.id);
			if (bPlugs && !bDynamic)
			{
				NotePoint(List->Next.Last().GetTranslation());
			}
		}
		++PlacedInstances;
	}
	if (FrameSkyMax >= 0.f)
	{
		RouteSkyLum = FrameSkyMax;  // (frames that draw no dome keep what the last one showed)
	}
	UpdatedGroups = 0;
	int32 ParkedThisFrame = 0;
	// what has gone out of sight behind the camera is kept for a while (KeepBehindM, BveSceneActor.h)
	const double KeepSq = FMath::Square((double)KeepBehindM * 100.0);
	KeptInstances = 0;
	// Is the object of this number in the frame - in any group: an object that began to move is listed in
	// another one than the one it stood in. The set is filled only in a frame that asks: one in which a
	// standing object came or went, or something is kept (the same test as in the loop below). It is filled
	// here, before that loop empties the groups' lists one by one.
	// With the edge fade a frame also asks whenever the list of any group has changed, the moving objects' too:
	// the set then says what was shown, for the frames that follow (ShownIds, BveSceneActor.h).
	FrameIds.Reset();
	bool bAsked = false;
	if (KeepSq > 0.0 || bEdgeFade)
	{
		for (const TPair<uint64, FGroup>& Each : Groups)
		{
			const FGroup& G = Each.Value;
			if (G.Component && !G.bSky
				&& ((KeepSq > 0.0 && !G.bDynamic && (G.Kept.Num() > 0 || G.ListedIds != G.NextIds)) || (bEdgeFade && G.ListedIds != G.NextIds)))
			{
				bAsked = true;
				break;
			}
		}
		if (bAsked)
		{
			FrameIds.Reserve(PlacedInstances);
			for (const TPair<uint64, FGroup>& Each : Groups)
			{
				for (uint32 Listed : Each.Value.NextIds)
				{
					FrameIds.Add(Listed);
				}
			}
		}
	}
	auto InFrame = [this](uint32 Id) { return FrameIds.Contains(Id); };
	// The scene was replaced (bJumped, found above): nothing kept holds in the new world.
	if (bJumped)
	{
		if (bCutOnJump && ViewExtension.IsValid())
		{
			// another place: the engine starts its exposure (and its histories) anew, as at a cut in a film
			ViewExtension->CutFrames = 2;
		}
		bSnapSkyCut = true;  // (the daylight of the place left says nothing here: ApplyDarkness takes the new place's)
		int32 Dropped = 0, ToPark = 0;
		KeptIdSet.Reset();
		for (TPair<uint64, FGroup>& Pair : Groups)
		{
			FGroup& G = Pair.Value;
			if (!G.Component)
			{
				continue;
			}
			Dropped += G.Kept.Num();
			G.Kept.Reset();
			G.KeptIds.Reset();
			G.KeptAt.Reset();
			// (the numbers start anew with the world: no place of a moving object is anybody's any more)
			for (uint32& Slot : G.SlotIds)
			{
				Slot = 0;
			}
			// What the new place does not list is unlikely to come back soon (the same pole a few metres on does,
			// the last station's building does not): it is taken out now, a few a frame (below), not after
			// ParkAfterFrames - some walls of the last place went only then, 10 s later.
			if (ParkAfterFrames > 0 && !G.bParked && !G.bDynamic && G.Next.Num() == 0)
			{
				G.bParkSoon = true;
				++ToPark;
			}
		}
		if (bNewScenario && FrameSkyMax < 0.f)
		{
			RouteSkyLum = -1.f;  // the last route's sky dome says nothing about this one
		}
		UE_LOG(LogBve, Display, TEXT("world %u -> %u (scenario load %u -> %u): %d kept dropped, %d empty groups parked over the next frames"), LastWorld & 0xFFFFFF,
			World & 0xFFFFFF, LastWorld >> 24, World >> 24, Dropped, ToPark);
	}
	else
	{
		CamOdo += FMath::Min(CamStep, kJumpStepCm);  // (the step of a jump is not a way the camera has come)
	}
	if (!bSeenFrame || bNewScenario)
	{
		bSeenFrame = true;
		// The first pictures of a session or of a scenario are cuts for the engine in any case (BveSceneActor.h
		// StartUntil). (An ordinary jump is not: BveSceneActor.h bCutOnJump.)
		StartUntil = FPlatformTime::Seconds() + 2.5;
	}
	if (FPlatformTime::Seconds() < StartUntil)
	{
		bSnapSkyCut = true;
		if (ViewExtension.IsValid())
		{
			ViewExtension->CutFrames = FMath::Max(ViewExtension->CutFrames, 1);
		}
	}
	LastWorld = World;
	LastCameraPos = CamPos;
	const double KeepOdo = ((double)KeepBehindM + 50.0) * 100.0;
	// Does an object the game no longer lists lie behind the camera, within reach - is it one to keep?
	// All of it behind the camera, not its origin alone: the game stops listing an object when the train
	// has passed its origin, and the object itself may stand far ahead of that (a plate that closes
	// the far end of a tunnel can have its origin hundreds of metres before its shape; kept by its
	// origin it would be a black wall across the track that the game never shows from there).
	auto GoneBehind = [&](const FTransform& T, const FBoxSphereBounds& Bounds)
	{
		const FVector D = T.GetTranslation() - CamPos;
		// the farthest point of its box along the view direction
		const FVector Centre = T.TransformPosition(Bounds.Origin) - CamPos;
		const FVector Scale = T.GetScale3D();
		const FQuat Rot = T.GetRotation();
		const double Reach = FMath::Abs((Rot.GetAxisX() | CamForward) * Scale.X) * Bounds.BoxExtent.X
			+ FMath::Abs((Rot.GetAxisY() | CamForward) * Scale.Y) * Bounds.BoxExtent.Y
			+ FMath::Abs((Rot.GetAxisZ() | CamForward) * Scale.Z) * Bounds.BoxExtent.Z;
		return (D | CamForward) < 0.0 && (Centre | CamForward) + Reach < 0.0 && D.SizeSquared() < KeepSq;
	};
	// Edge fade: the standing objects that were shown in the last frame and are not listed now. Their numbers are
	// remembered for a moment (GoneIds: listed again within it - a lamp that flashes, an object at the far end
	// of the range that BVE lists in one frame and not in the next - one of them is there at once, it had come in).
	// And what began to fade in this frame at the place of one that went in this very frame has not come into
	// range either: it took that object's place (a signal that changes its aspect is another object at the same
	// place) - there at once as well, drawn by the twin at full coverage in this frame and listed in its own group
	// from the next. An object that goes while it is still fading in keeps its entry in FadeStart instead: listed
	// again, it goes on from where the time has brought it. Before the groups are gone through: that loop takes
	// the lists over.
	if (bEdgeFade && bAsked && !bJumped)
	{
		auto Cell = [](const FVector& P, double Shift)
		{
			return FIntVector(FMath::FloorToInt32((P.X + Shift) / kFadeGoneCell), FMath::FloorToInt32((P.Y + Shift) / kFadeGoneCell),
				FMath::FloorToInt32((P.Z + Shift) / kFadeGoneCell));
		};
		// More objects have appeared near the camera in this frame than were shown in the last one: the scene has
		// been put up or replaced - what comes into range by the train's motion appears far away, at the edge of
		// the range, not near the camera (a train or a station that comes into range in one frame, however many
		// parts it has, is none of this). Nothing of such a frame has come into range. (A scenario that loads
		// brings its first objects and, seconds later and in one frame, the scenery to them: the same world to the
		// sender, and the hold after the world's first frame is long over. 70 far objects dissolved in at the
		// start of one route.) What began to fade in this frame is there at once - drawn by the twin at full
		// coverage in this frame, listed in its own group from the next - and the hold begins anew for what
		// follows; also while a hold is running.
		if (FadeNewNear > FadeAsked - FadeAskedNew)
		{
			for (const FFadeNew& New : FadeNewScratch)
			{
				FadeStart.Remove(New.Id);
			}
			if (++FadeBurstTotal <= 10)
			{
				UE_LOG(LogBve, Display, TEXT("edge fade: %d objects appear near the camera (%d of the %d listed are new) - a scene put up, not objects coming into range: nothing fades in (%d would have)"),
					FadeNewNear, FadeAskedNew, FadeAsked, FadeNewScratch.Num());
			}
			FadeNewScratch.Reset();
			FadeHoldFrom = FadeClock;
		}
		GoneCellScratch.Reset();
		for (const TPair<uint64, FGroup>& Each : Groups)
		{
			const FGroup& G = Each.Value;
			if (!G.Component || G.bSky || G.bDynamic || G.ListedIds == G.NextIds || G.Listed.Num() != G.ListedIds.Num())
			{
				continue;
			}
			for (int32 L = 0; L < G.Listed.Num(); ++L)
			{
				const uint32 Id = G.ListedIds[L];
				// (of a twin group: only what it showed in full - an object that took another's place a frame ago; one
				// that goes while it fades in keeps its entry in FadeStart instead)
				if (Id != 0 && !InFrame(Id) && !(G.bFade && FadeStart.Contains(Id)))
				{
					GoneIds.Add(Id, FadeClock);
					GoneCellScratch.Add(Cell(G.Listed[L].GetTranslation(), 0.0), FGone{Id, (uint32)(Each.Key >> 32)});  // (GroupKey: the mesh)
				}
			}
		}
		for (const FFadeNew& New : FadeNewScratch)
		{
			// (the cell it would be entered in, and the neighbours half a cell away: within 12.5 cm at least)
			const FIntVector Low = Cell(New.At, -0.5 * kFadeGoneCell);
			const FGone* Was = nullptr;
			for (int32 K = 0; K < 8 && !Was; ++K)
			{
				Was = GoneCellScratch.Find(Low + FIntVector(K & 1, (K >> 1) & 1, (K >> 2) & 1));
			}
			if (Was)
			{
				FadeStart.Remove(New.Id);
				if (++FadeAtOnceTotal <= 20)
				{
					UE_LOG(LogBve, Display, TEXT("edge fade: object %u (mesh %u) appears at once, %.0f m away, where object %u (mesh %u) stood in the last frame"), New.Id, New.Mesh,
						FVector::Dist(New.At, CamPos) / 100.0, Was->Id, Was->Mesh);
				}
			}
		}
		for (auto It = GoneIds.CreateIterator(); It; ++It)
		{
			if (FadeClock - It->Value > kFadeGoneSec)
			{
				It.RemoveCurrent();
			}
		}
	}
	// An object the game stopped listing while it was still fading in is kept like any other - by its own group,
	// where it stands solid: a twin group keeps nothing. Handed over here, before the groups are gone through, so
	// that it is there in this very frame whichever of the two groups comes first below.
	if (KeepSq > 0.0 && !bJumped)
	{
		for (const uint64 Key : FadeGroupKeys)
		{
			const FGroup* Twin = Groups.Find(Key);
			FGroup* Own = Groups.Find(Key & ~kFadeKeyBit);
			if (!Twin || !Own || !Twin->Component || !Own->Component || Twin->bDynamic || Twin->ListedIds == Twin->NextIds)
			{
				continue;
			}
			const UStaticMesh* KeepMesh = Twin->Component->GetStaticMesh();
			const FBoxSphereBounds KeepBounds = KeepMesh ? KeepMesh->GetBounds() : FBoxSphereBounds(ForceInit);
			for (int32 L = 0; L < Twin->Listed.Num(); ++L)
			{
				if (!InFrame(Twin->ListedIds[L]) && GoneBehind(Twin->Listed[L], KeepBounds))
				{
					Own->Kept.Add(Twin->Listed[L]);
					Own->KeptIds.Add(Twin->ListedIds[L]);
					Own->KeptAt.Add(CamOdo);
					KeptIdSet.Add(Twin->ListedIds[L]);
				}
			}
		}
	}
	TwinDropScratch.Reset();
	for (TPair<uint64, FGroup>& Pair : Groups)
	{
		FGroup& G = Pair.Value;
		if (!G.Component)
		{
			continue;
		}
		if (KeepSq > 0.0 && !G.bSky && !G.bDynamic)
		{
			// (Kept, KeptIds and KeptAt go together: one entry of each for a kept object, and its number in KeptIdSet.
			// After a jump all are empty.)
			auto DropKept = [this, &G](const auto& Gone)
			{
				int32 To = 0;
				for (int32 K = 0; K < G.Kept.Num(); ++K)
				{
					if (Gone(K))
					{
						KeptIdSet.Remove(G.KeptIds[K]);
					}
					else
					{
						if (To != K)
						{
							G.Kept[To] = G.Kept[K];
							G.KeptIds[To] = G.KeptIds[K];
							G.KeptAt[To] = G.KeptAt[K];
						}
						++To;
					}
				}
				G.Kept.SetNum(To, EAllowShrinking::No);
				G.KeptIds.SetNum(To, EAllowShrinking::No);
				G.KeptAt.SetNum(To, EAllowShrinking::No);
			};
			// The sender lists it again - here (the train backed up) or as a moving object, or it was placed anew:
			// its own is enough. Asked every frame: the object may have come back in another group.
			if (G.Kept.Num() > 0)
			{
				DropKept([&](int32 K) { return InFrame(G.KeptIds[K]); });
			}
			const int32 Listed = G.Next.Num();
			const bool bCameOrWent = G.ListedIds != G.NextIds;
			if (bCameOrWent || (Listed > 0 && FMemory::Memcmp(G.Listed.GetData(), G.Next.GetData(), Listed * sizeof(FTransform)) != 0))
			{
				// listed last frame and no longer: kept when it lies behind the camera, within reach (GoneBehind).
				// (Not by a twin group: what was fading in there has been handed to its own group, above.)
				const UStaticMesh* KeepMesh = G.Component->GetStaticMesh();
				const FBoxSphereBounds KeepBounds = KeepMesh ? KeepMesh->GetBounds() : FBoxSphereBounds(ForceInit);
				for (int32 L = 0; bCameOrWent && !bJumped && !G.bFade && L < G.Listed.Num(); ++L)
				{
					const FTransform& T = G.Listed[L];
					if (!InFrame(G.ListedIds[L]) && GoneBehind(T, KeepBounds))
					{
						G.Kept.Add(T);
						G.KeptIds.Add(G.ListedIds[L]);
						G.KeptAt.Add(CamOdo);
						KeptIdSet.Add(G.ListedIds[L]);
					}
				}
				G.Listed = G.Next;
				G.ListedIds = G.NextIds;
			}
			if (G.Kept.Num() > 0)
			{
				// out of reach - or kept for longer than the camera's way allows (CamOdo, BveSceneActor.h): the train
				// standing or going to and fro keeps things for good otherwise, should a replaced scene go unnoticed
				DropKept([&](int32 K) { return FVector::DistSquared(G.Kept[K].GetTranslation(), CamPos) > KeepSq || CamOdo - G.KeptAt[K] > KeepOdo; });
				G.Next.Append(G.Kept);
				KeptInstances += G.Kept.Num();
				if (bPlugs)
				{
					for (const FTransform& T : G.Kept)
					{
						NotePoint(T.GetTranslation());
					}
				}
			}
		}
		else if (bEdgeFade && !G.bSky && (G.ListedIds != G.NextIds || bJumped))  // (a new world gives the same numbers to other objects)
		{
			// (what it listed, for the edge fade of the next frame: the moving objects, and everything when nothing is
			// kept - of standing objects also where, for the places of what went)
			G.ListedIds = G.NextIds;
			if (!G.bDynamic)
			{
				G.Listed = G.Next;
			}
		}
		if (G.bDynamic)
		{
			// The list comes in drawing order, which changes as the cars of a passing train come into
			// view and leave it. Each object keeps the place it had in the last frame - the place of its
			// number - so that its motion vector is its own; without this the temporal anti-aliasing smears
			// passing trains. A place nobody claims is shrunk to nothing and given to an object that comes
			// later; the places above the highest one in use go once they have been unused for TrimAfterFrames
			// (TrimPlaces). (Until 2026-12-05 an object took the place of the nearest one of the last frame
			// within 5 m: the parts of a car changed places with their neighbours'. Until 2026-12-07 no place
			// ever went: every object that had moved for a moment kept one until BVE gave its mesh back.)
			// A group with no place and nothing listed has nothing to do.
			if (G.Current.Num() > 0 || G.Next.Num() > 0)
			{
				// the places of this frame: the last frame's, with this frame's objects put into them
				TArray<FTransform>& Slots = PlaceScratch;
				Slots.Reset();
				Slots.Append(G.Current);
				G.Used.SetNumZeroed(Slots.Num());
				G.SlotIds.SetNumZeroed(Slots.Num());
				int32 OldEnd = Slots.Num();  // above the highest place in use in the last frame
				while (OldEnd > 0 && !G.Used[OldEnd - 1])
				{
					--OldEnd;
				}
				TArray<uint8>& Claimed = ClaimedScratch;
				TArray<uint8>& Fresh = FreshScratch;
				Claimed.Reset();
				Fresh.Reset();
				Claimed.SetNumZeroed(Slots.Num());
				Fresh.SetNumZeroed(Slots.Num());
				TMap<uint32, int32>& PlaceOf = PlaceOfScratch;
				PlaceOf.Reset();
				for (int32 S = 0; S < Slots.Num(); ++S)
				{
					if (G.Used[S] && G.SlotIds[S] != 0)
					{
						PlaceOf.Add(G.SlotIds[S], S);
					}
				}
				int32 FreeFrom = 0;
				for (int32 N = 0; N < G.Next.Num(); ++N)
				{
					const uint32 Id = G.NextIds[N];
					const int32* Had = PlaceOf.Find(Id);
					int32 Best = Had && !Claimed[*Had] ? *Had : -1;
					if (Best < 0)
					{
						// new here: a place nobody held in the last frame (its last picture is not this object's)
						for (; FreeFrom < Claimed.Num() && (Claimed[FreeFrom] || G.Used[FreeFrom]); ++FreeFrom)
						{
						}
						if (FreeFrom == Claimed.Num())
						{
							Slots.AddDefaulted();
							G.Used.Add(0);
							G.SlotIds.Add(0);
							Claimed.Add(0);
							Fresh.Add(0);
						}
						Best = FreeFrom;
						Fresh[Best] = 1;
					}
					Slots[Best] = G.Next[N];
					Claimed[Best] = 1;
					G.SlotIds[Best] = Id;
				}
				int32 NewEnd = 0;  // above the highest place in use now
				for (int32 S = 0; S < Slots.Num(); ++S)
				{
					if (!Claimed[S] && G.Used[S])
					{
						Slots[S].SetScale3D(FVector(1.0e-3));
						G.SlotIds[S] = 0;
					}
					G.Used[S] = Claimed[S];
					NewEnd = Claimed[S] ? S + 1 : NewEnd;
				}
				G.Next.Reset();
				G.Next.Append(Slots);
				// How long the places above the highest one in use have all been unused: one more frame - unless one of
				// them was in use in the last frame (the highest place in use came down), then this is their first.
				if (NewEnd == G.Next.Num())
				{
					G.IdleTailFrames = 0;
				}
				else
				{
					G.IdleTailFrames = NewEnd < OldEnd ? 1 : G.IdleTailFrames + 1;
				}
				if (G.IdleTailFrames >= TrimAfterFrames)
				{
					TrimPlaces(G, NewEnd);
				}
			}
			if (bSoloDynamic)
			{
				// One component of its own per moving object: the engine keeps each component's last
				// transform by itself, so the motion vectors are right whatever happens to the list.
				// (Instances of one component did not get reliable motion: passing trains smeared.)
				bool bChanged = G.Next.Num() != G.Current.Num();
				for (int32 S = 0; S < G.Next.Num(); ++S)
				{
					if (!G.Solo.IsValidIndex(S))
					{
						UStaticMeshComponent* C = NewObject<UStaticMeshComponent>(this);
						C->SetMobility(EComponentMobility::Movable);
						C->SetStaticMesh(G.Component->GetStaticMesh());
						C->SetMaterial(0, G.Component->GetMaterial(0));
						C->SetCollisionEnabled(ECollisionEnabled::NoCollision);
						C->SetCanEverAffectNavigation(false);
						C->bCastShadowAsTwoSided = true;
						C->SetCastShadow(G.Component->CastShadow);
						C->SetupAttachment(RootComponent);
						C->RegisterComponent();
						SoloComponents.Add(C);
						G.Solo.Add(C);
					}
					const bool bShow = G.Used[S] != 0;
					if (bShow && (!G.Current.IsValidIndex(S) || !G.Current[S].Equals(G.Next[S], 0.0)))
					{
						G.Solo[S]->SetWorldTransform(G.Next[S]);
						bChanged = true;
					}
					if (bShow && FreshScratch[S])
					{
						// another object than the one this component showed last: it has not come from there
						G.Solo[S]->ResetSceneVelocity();
					}
					// Edge fade (BveSceneActor.h): while a moving object fades in, its component wears the material's
					// fade twin, and how far it has come is the component's custom primitive data 0 (the twin's
					// "Coverage"). Looked up only for a place that has taken another object or is fading; when the
					// object has come in - or has gone - the component gets the material itself back.
					const bool bWasFading = G.SoloFade.IsValidIndex(S) && G.SoloFade[S] != 0;
					if (bWasFading || (bEdgeFade && bShow && FreshScratch[S]))
					{
						const float Coverage = bShow ? FadeCoverage(G.SlotIds[S]) : 1.f;
						UMaterialInterface* Twin = Coverage < 1.f ? FadeMaterialFor((uint32)(Pair.Key & 0x0FFFFFFFu)) : nullptr;  // (GroupKey)
						if (Twin)
						{
							if (!bWasFading)
							{
								G.SoloFade.SetNumZeroed(FMath::Max(G.SoloFade.Num(), S + 1));
								G.SoloFade[S] = 1;
								G.Solo[S]->SetMaterial(0, Twin);
							}
							G.Solo[S]->SetCustomPrimitiveDataFloat(0, Coverage);
							bChanged = true;
						}
						else if (bWasFading)
						{
							G.SoloFade[S] = 0;
							G.Solo[S]->SetMaterial(0, G.Component->GetMaterial(0));
							bChanged = true;
						}
					}
					if (G.Solo[S]->IsVisible() != bShow)
					{
						G.Solo[S]->SetVisibility(bShow);
						bChanged = true;
					}
				}
				UpdatedGroups += bChanged ? 1 : 0;
				Swap(G.Current, G.Next);
				G.Next.Reset();
				G.NextIds.Reset();
				continue;
			}
		}
		const int32 Old = G.Current.Num(), New = G.Next.Num();
		// A component stays when its last instance has gone (the same thing may come back: the next
		// catenary pole, the next sleeper piece). But as the train goes on they pile up - thousands
		// of components after a few minutes - and each one is
		// looked at every frame for drawing, shadows and ray tracing. One that has been empty for a
		// while is taken out of the scene, a few a frame, and put back when it is needed again.
		if (New == 0 && Old == 0)
		{
			// A twin group is there for what fades in. Empty, it is taken out of the scene like any group (below),
			// and after kTwinDropSec it goes altogether - its component and the group itself - to be made again
			// when an object of its kind next fades in. (Kept, they piled up with the way ridden: one for every kind
			// of object that ever came into range, 1,600 after three minutes, each one gone through every frame.)
			if (G.bFade)
			{
				if (G.TwinEmptySince < 0.0)
				{
					G.TwinEmptySince = FadeClock;
				}
				if ((FadeClock - G.TwinEmptySince >= kTwinDropSec || G.bParkSoon) && ParkedThisFrame < 8)
				{
					TwinDropScratch.Add(Pair.Key);
					++ParkedThisFrame;
					G.Next.Reset();
					G.NextIds.Reset();
					continue;
				}
			}
			// (bParkSoon: empty since the scene was replaced - not worth the wait)
			if (!G.bParked && ParkAfterFrames > 0 && (++G.EmptyFrames >= ParkAfterFrames || G.bParkSoon) && ParkedThisFrame < 8 && G.Component->IsRegistered())
			{
				G.Component->UnregisterComponent();
				G.bParkSoon = false;
				G.bParked = true;
				++ParkedGroups;
				++ParkedThisFrame;
			}
			G.Next.Reset();
			G.NextIds.Reset();
			continue;
		}
		G.EmptyFrames = 0;
		G.TwinEmptySince = -1.0;
		if (New > 0)
		{
			G.bParkSoon = false;  // the new place has it as well
		}
		if (G.bParked && New > 0)
		{
			G.Component->RegisterComponent();
			G.bParked = false;
			--ParkedGroups;
		}
		const bool bSame = Old == New && (New == 0 || FMemory::Memcmp(G.Current.GetData(), G.Next.GetData(), New * sizeof(FTransform)) == 0);
		if (!bSame)
		{
			const int32 Common = FMath::Min(Old, New);
			if (Common > 0)
			{
				G.Component->BatchUpdateInstancesTransforms(0, TArrayView<const FTransform>(G.Next.GetData(), Common), /*bWorldSpace*/ true,
					/*bMarkRenderStateDirty*/ true,
					// Things that do not move only change places in the list (as the train goes on, objects
					// come into drawing range and leave it): "teleport", so that the engine does not take the
					// reshuffle for motion. Without it the whole scene went soft while driving.
					/*bTeleport*/ !G.bDynamic);
			}
			if (New > Old)
			{
				G.Component->AddInstances(TArray<FTransform>(G.Next.GetData() + Old, New - Old), false, /*bWorldSpace*/ true);
			}
			for (int32 I = Old - 1; I >= New; --I)
			{
				G.Component->RemoveInstance(I);
			}
			Swap(G.Current, G.Next);
			++UpdatedGroups;
		}
		if (G.bFade && New > 0)
		{
			// A twin group (edge fade): how far each of its objects has come in, as the instance's custom data 0,
			// which the material's fade twin reads. Written every frame - everything in this group is on its way -
			// in one call. Not "mark render state dirty": that has the engine build the component's whole scene
			// proxy anew, every frame here; the component's own record of changed instances sends the new values
			// by themselves (FInstanceDataManager::CustomDataChanged marks the instances dirty). (The numbers go
			// entry by entry with the instances: a twin group keeps nothing, and moving objects have theirs by place.)
			const TArray<uint32>& Ids = G.bDynamic ? G.SlotIds : G.NextIds;
			FadeScratch.Reset();
			for (int32 I = 0; I < New; ++I)
			{
				// (a place nobody has - number 0, moving objects without components of their own - draws nothing)
				FadeScratch.Add(!Ids.IsValidIndex(I) ? 1.f : Ids[I] ? FadeCoverage(Ids[I]) : 0.f);
			}
			if (!G.Component->SetCustomData(0, New - 1, FadeScratch, /*bMarkRenderStateDirty*/ false) && !bWarnedFadeData)
			{
				// (not written: the instances keep coverage 0 and are not drawn until they have come in)
				bWarnedFadeData = true;
				UE_LOG(LogBve, Error, TEXT("edge fade: the coverage of %d instances was not taken by their component (it has %d, %d values each)"), New,
					G.Component->GetInstanceCount(), G.Component->NumCustomDataFloats);
			}
		}
		G.Next.Reset();
		G.NextIds.Reset();
	}
	if (PlacesTrimmed > 0)
	{
		// the components of the places taken away (TrimPlaces), out of the list in one pass
		SoloComponents.RemoveAllSwap([](const TObjectPtr<UStaticMeshComponent>& C) { return !IsValid(C); }, EAllowShrinking::No);
	}
	if (TwinDropScratch.Num() > 0)
	{
		for (const uint64 Key : TwinDropScratch)
		{
			if (FGroup* G = Groups.Find(Key))
			{
				DestroyGroup(*G, /*bReleased*/ false);
				Groups.Remove(Key);
				++TwinsDroppedTotal;
				FadeGroupKeys.RemoveSingleSwap(Key, EAllowShrinking::No);
			}
		}
		TwinDropScratch.Reset();
		Components.RemoveAllSwap([](const TObjectPtr<UInstancedStaticMeshComponent>& C) { return !IsValid(C); }, EAllowShrinking::No);
	}
	// Edge fade, the end of the frame. Off the list of the fading: what has come in - by the time, whether it is
	// listed in this frame or not (one that is not goes on the list of what went a moment ago: listed again
	// soon, it is there at once). And when the frame filled the set of its numbers, that set is what the next
	// frames take as shown (the old one is emptied at the start of the next).
	for (auto It = FadeStart.CreateIterator(); It; ++It)
	{
		if (FadeClock - It->Value.Start >= (double)EdgeFadeSec)
		{
			if (It->Value.Seen != FadeTick)
			{
				GoneIds.Add(It->Key, FadeClock);
			}
			It.RemoveCurrent();
		}
	}
	if (bAsked && bEdgeFade)
	{
		Swap(ShownIds, FrameIds);
	}

	ApplyFrameView(Frame, Instances);

	ApplyFrameDaylight(Frame);

	ApplyFrameFog(Frame);
}

// The head of ApplyFrame: the head light's state and the testing replacement of the route's light, which the rest
// of the frame reads (ApplyFrameDaylight).
void ABveSceneActor::ApplyFrameInputs(const blf::Frame* Frame)
{
	// head light: switched by the player in BVE. A scene file has no such state: low beam there.
	HeadlightState = Link ? FMath::Min<uint32>(Frame->headlight, blf::HEADLIGHT_HIGH) : (uint32)blf::HEADLIGHT_LOW;
	ApplyHeadlightBeam();

	// testing: -BlForceAmbient= -BlForceSun= replace the route's light (to look at night on a day route)
	{
		static float ForcedA = -1.f, ForcedD = -1.f;
		static bool bParsed = false;
		if (!bParsed)
		{
			bParsed = true;
			FParse::Value(FCommandLine::Get(), TEXT("-BlForceAmbient="), ForcedA);
			FParse::Value(FCommandLine::Get(), TEXT("-BlForceSun="), ForcedD);
		}
		if (ForcedA >= 0.f)
		{
			blf::Frame* Mutable = const_cast<blf::Frame*>(Frame);
			for (int32 K = 0; K < 3; ++K)
			{
				Mutable->ambient[K] = ForcedA;
				Mutable->sunDiffuse[K] = FMath::Max(ForcedD, 0.f);
			}
		}
	}
}

// The camera's place for this frame (CameraToWorldMatrix), before the instances: the route's dome is placed by it.
void ABveSceneActor::ApplyFrameCameraMatrix(const blf::Frame* Frame)
{
	// the camera first: the sky dome is placed around it
	const FMatrix ViewMatrix = ToUnrealMatrix(Frame->view);
	CameraToWorldMatrix = ViewMatrix.Inverse();
	if (SkySphere)
	{
		SkySphere->SetWorldLocation(CameraToWorldMatrix.GetOrigin());
	}
}

// After the instances: the environment on the first frame, the camera and its projection, and what is placed by
// the camera (the plugs, the measuring discs, the enclosure test, the route's lamps).
void ABveSceneActor::ApplyFrameView(const blf::Frame* Frame, const blf::Instance* Instances)
{
	// ---- camera, projection, sun
	if (!bEnvironmentReady)
	{
		SetupEnvironment();
	}
	// VR display (docs/VR.md): the stereo projection and the field of view are the headset's, so
	// BVE's projection is not handed over. The camera actor still goes to the driver's eye point;
	// the headset's pose is added by the camera component (bLockToHmd, BveVr.cpp).
	if (ViewExtension.IsValid() && !BveVr::Enabled())
	{
		ViewExtension->SetBveProjection(Frame->proj);
	}
	if (Camera)
	{
		// BVE view matrix: world -> camera. The camera sits at its inverse.
		const FTransform CameraToWorld(CameraToWorldMatrix);
		Camera->SetActorTransform(FTransform(CameraToWorld.GetRotation(), CameraToWorld.GetLocation()));
		if (!BveVr::Enabled())
		{
			Camera->GetCameraComponent()->SetFieldOfView(FMath::RadiansToDegrees(2.f * FMath::Atan(1.f / FMath::Max(Frame->proj[0], 1e-6f))));
		}
	}
	PlacePlugs();
	CardProj[0] = Frame->proj[0];
	CardProj[1] = Frame->proj[5];
	CardProj[2] = Frame->proj[8];
	CardProj[3] = Frame->proj[9];
	PlaceCards();
	MeasureEnclosure(Frame, Instances);  // starts a measurement when the last one is done
	PlaceRouteLights((const blf::Light*)(Instances + Frame->instanceCount), Frame->lightCount);
}

// The route's light of this frame: the levels of the day, the sun, the moon.
void ABveSceneActor::ApplyFrameDaylight(const blf::Frame* Frame)
{
	// ---- light of the route. In the game a white surface shows as "ambient + sun" in the sun and
	// as "ambient" in the shade (gamma-encoded values). Here the sun (with shadows) and the light
	// of the sky come from the engine; SunLux is the sun of a route with ordinary daylight.
	const float SunMax = FMath::Max3(Frame->sunDiffuse[0], Frame->sunDiffuse[1], Frame->sunDiffuse[2]);
	const float AmbMax = FMath::Max3(Frame->ambient[0], Frame->ambient[1], Frame->ambient[2]);
	const float RouteLevel = Frame->hasSun ? GammaToLinear(AmbMax + SunMax) : GammaToLinear(AmbMax);

	// Sun by the time of day (docs/SUN.md): the direction comes computed from BVE's side; here the
	// strength and colour of the sun and the brightness of sky, ambient light and fog follow its
	// height. A route that is already dark (a night route) is not darkened twice.
	// (Only what the frame says is taken here. The strength of sun and moon and the dome's colour are written by
	// ApplyGatedLights, which ApplyDarkness calls right after it has worked out the daylight gate for this tick -
	// from this frame's background and fog. Written here, they used the gate of the tick before: the first picture
	// of a session that starts in a tunnel was sunlit, and a second copy of the gate stood here against that.)
	float SunHeight = 1.f;  // share of the sun's full strength
	FLinearColor SunTint = FLinearColor::White;
	float Level = RouteLevel;
	RouteLightLevel = RouteLevel;
	if (Frame->sunByTime)
	{
		const float El = Frame->sunElevationDeg;
		SunHeight = FMath::SmoothStep(-1.f, 15.f, El);
		const float Warm = 1.f - FMath::SmoothStep(0.f, 22.f, El);  // low sun: orange
		SunTint = FLinearColor(1.f, FMath::Lerp(1.f, 0.55f, Warm), FMath::Lerp(1.f, 0.25f, Warm));
		if (!bKeepSky)
		{
			// the engine's atmosphere reddens and dims the low sun by itself
			SunTint = FLinearColor::White;
			SunHeight = FMath::SmoothStep(-4.f, 0.f, El);
			if (bTwilight)
			{
				// Below the horizon the sun still lights the air above (the glow after sunset, the
				// red band on the horizon), but not the ground: the engine's atmosphere lets no sun
				// light through the planet. So it keeps shining until the end of nautical twilight;
				// its light on the ground fades with the atmosphere's own transmittance.
				SunHeight = FMath::SmoothStep(-18.f, -12.f, El);
			}
		}
		SunWarm = Warm * FMath::SmoothStep(-10.f, -2.f, El);  // gone again deep in the night
		SunElevationNow = El;
		float Daylight = FMath::Lerp(0.04f, 1.f, FMath::SmoothStep(-8.f, 6.f, El));
		if (bTwilight)
		{
			// The light of the day in stops under full daylight: about 1.5 at sunset, 3.5 at the end of
			// civil twilight (-6 degrees), the night's level by the end of nautical twilight (-12). Before,
			// all of it was gone at -8 and 06:00 in November looked like the middle of the night.
			const float Stops = El >= 6.f ? 0.f : El >= 0.f ? 1.5f * (6.f - El) / 6.f : El >= -6.f ? 1.5f + 2.f * (-El) / 6.f : 3.5f + 1.2f * FMath::Min((-6.f - El) / 6.f, 1.f);
			Daylight = FMath::Max(FMath::Pow(2.f, -Stops), 0.04f);
		}
		Level = FMath::Min(RouteLevel, Daylight);
	}
	if (!Frame->sunByTime)
	{
		SunWarm = 0.f;
		SunElevationNow = 45.f;
	}
	SunHeightNow = SunHeight;
	bSunByTimeNow = Frame->sunByTime != 0;
	DayScale = Level / FMath::Max(RouteLevel, 0.02f);
	LightLevel = Level;
	// Daylight's own scale (stage 2). The game's light levels are colours on the screen: a night
	// route's 3 % of daylight is what a camera opened for the night shows, not how little light
	// there is. So the gain falls with the level, to 1 where the level is NightStops under
	// daylight: night keeps the units of the lamps, and what a lamp does to it stays as it was.
	// With the engine's sky and the sun by the time of day, though, the atmosphere makes the light of
	// the hour itself: the low sun dimmed and reddened, after sunset the sky lit from below the horizon
	// and the ground lit by that sky alone, all in the units of daylight. The gain then stays (only the
	// route's own light can take it down), and the exposure meters what the atmosphere leaves, as it
	// does in a tunnel. Until 2026-12-01 the gain fell with the hour as well - the dusk dimmed twice -
	// and the ground was as dark as the night from the start of civil twilight.
	const bool bAtmosphereHour = Frame->sunByTime && !bKeepSky && bTwilight;
	// (With the sun as it is - bSunPhysical - and the time of day, the route's light settings do not scale the
	// daylight at all: a route set up at half the usual levels would get a tenth of the sun at noon. Without the
	// time of day they are all there is to say that a route is a night route, and they stay. This holds with
	// -BlTwilight=0 as well: the twilight is about the dusk, not about whether the route's settings scale the day.)
	const bool bSunAsItIsByHour = Frame->sunByTime && bSunPhysical && !bKeepSky;
	const float GainLevel = bSunAsItIsByHour ? 1.f : bAtmosphereHour ? RouteLevel : Level;
	DayGainNow = DayGain <= 1.f ? 1.f : FMath::Pow(DayGain, FMath::Clamp(1.f + FMath::Log2(FMath::Max(GainLevel, 1.0e-4f)) / FMath::Max(NightStops, 0.5f), 0.f, 1.f));
	{
		// The game's ambient term is added as a floor on top of the engine's light, so that places
		// the engine's light cannot reach (tunnels, deep shade) are not black.
		const float K = AmbientScale * FloorGain * SunLuxBase / PI * DayScale;
		const FLinearColor A = GammaToLinear(Frame->ambient, 1.f);
		const FLinearColor Want(K * A.R, K * A.G, K * A.B);
		if (FMath::Abs(Want.R - AmbientFloor.R) + FMath::Abs(Want.G - AmbientFloor.G) + FMath::Abs(Want.B - AmbientFloor.B) > 0.004f)
		{
			AmbientFloor = Want;
			for (const TPair<uint32, blf::Material>& M : MaterialRecords)
			{
				// (the material and, if it has one, its fade twin)
				for (TObjectPtr<UMaterialInstanceDynamic>* MID : {MaterialById.Find(M.Key), FadeMaterialById.Find(M.Key)})
				{
					if (MID)
					{
						(*MID)->SetVectorParameterValue(TEXT("EmissiveTint"), EmissiveFor(M.Value));
					}
				}
			}
		}
	}
	bLightInputs = true;
	if (Sun && Frame->hasSun)
	{
		const FVector Dir = FVector(ToUnrealVector(Frame->sunDir)).GetSafeNormal();
		// never from below the horizon - except for the engine's atmosphere at twilight (down to -18 degrees)
		const double MaxUp = (bTwilight && !bKeepSky && Frame->sunByTime) ? 0.31 : 0.03;
		if (!Dir.IsNearlyZero() && Dir.Z < MaxUp)
		{
			// Only when it has really moved (0.05 degrees): every change, however small, makes the
			// engine draw all shadow maps again instead of reusing them (about 1 ms a frame). The
			// sender keeps the direction fixed in the world, so this only happens after a jump or
			// with the sun by the time of day.
			if (FVector::DotProduct(Sun->GetActorForwardVector(), Dir) < 0.9999996)
			{
				Sun->SetActorRotation(Dir.Rotation());
			}
		}
		// what the sun adds on a white surface, relative to ordinary daylight (ambient 0.55 + sun 0.55)
		// The floor is only AmbientScale of the game's ambient light (the engine's own bounced and sky
		// light make up the rest in the shade); in the sun the total must still be the game's, so the
		// sun gets what the floor leaves out.
		// With the engine's sky the sun is the sun (bSunPhysical): one strength, whatever the route's light settings.
		const bool bSunAsItIs = bSunPhysical && !bKeepSky;
		const float SunShareByRoute = FMath::Clamp((GammaToLinear(AmbMax + SunMax) - AmbientScale * GammaToLinear(AmbMax)) / 0.73f, 0.f, 1.6f) * SunShareScale;
		// (without the time of day the route's own light is what tells a night route - or one without any sun -
		// from a day: never more than the fixed share, but as little as the route says)
		const float SunShare = !bSunAsItIs ? SunShareByRoute : Frame->sunByTime ? SunShareFixed : FMath::Min(SunShareFixed, SunShareByRoute);
		SunLuxOpen = SunLuxBase * SunShare * SunHeight * WeatherSun * DayGainNow;  // (x LightFade: ApplyGatedLights)
		if (SunMax > 1e-4f || bSunAsItIs)
		{
			// (white as it is: the atmosphere reddens the low sun and colours the sky; a route's light colour, which
			// may be strongly tinted all day, would tint the ground and the sky)
			const FLinearColor C = bSunAsItIs ? FLinearColor::White
				: FLinearColor(Frame->sunDiffuse[0] / SunMax * SunTint.R, Frame->sunDiffuse[1] / SunMax * SunTint.G, Frame->sunDiffuse[2] / SunMax * SunTint.B);
			Sun->GetLightComponent()->SetLightColor(C);
			if (FillSun)
			{
				FillSun->GetLightComponent()->SetLightColor(C);
			}
		}
		if (FillSun)
		{
			if (!FillSun->GetActorRotation().Equals(Sun->GetActorRotation(), 1.0e-4))
			{
				FillSun->SetActorRotation(Sun->GetActorRotation());
			}
		}
	}
	else
	{
		SunLuxOpen = 0.f;
	}
	if (Moon)
	{
		// up from the end of dusk on, on the side of the sky away from the sun, 40 degrees high
		const float Night = (Frame->sunByTime && Frame->hasSun) ? 1.f - FMath::SmoothStep(-10.f, -4.f, Frame->sunElevationDeg) : 0.f;
		MoonLuxOpen = MoonLux * Units * Night * WeatherSun;  // (x LightFade: ApplyGatedLights)
		if (MoonLuxOpen > 0.f)
		{
			FVector Flat = FVector(ToUnrealVector(Frame->sunDir));
			Flat.Z = 0.0;
			if (Flat.Normalize())
			{
				// the sun's light travels along Flat (seen from above): the moon stands where it travels to
				const FVector Dir = (-Flat * 0.766 - FVector(0.0, 0.0, 0.643)).GetSafeNormal();
				if (FVector::DotProduct(Moon->GetActorForwardVector(), Dir) < 0.99996)  // half a degree: the shadows are not drawn again for less
				{
					Moon->SetActorRotation(Dir.Rotation());
				}
			}
		}
	}
}

// The route's fog of this frame (FogKey): what changed is logged and handed out by the next fog update.
void ABveSceneActor::ApplyFrameFog(const blf::Frame* Frame)
{
	// ---- fog
	{
		const float Key[8] = {Frame->fogEnabled ? 1.f : 0.f, Frame->fogStart, Frame->fogEnd, Frame->fogColor[0], Frame->fogColor[1], Frame->fogColor[2],
			(float)Frame->fogMode, Frame->fogDensity};
		if (FMemory::Memcmp(Key, FogKey, sizeof Key) != 0)
		{
			FMemory::Memcpy(FogKey, Key, sizeof Key);
			UE_LOG(LogBve, Display, TEXT("fog: on=%d kind=%u density=%.5f start=%.0f end=%.0f colour=(%.2f %.2f %.2f)"), Frame->fogEnabled ? 1 : 0, Frame->fogMode, Frame->fogDensity, Frame->fogStart, Frame->fogEnd,
				Frame->fogColor[0], Frame->fogColor[1], Frame->fogColor[2]);
			AppliedFogScale = -1.f;  // forces UpdateFogMaterial (it also sets the engine's fog with -BlExpFog)
		}
	}
}

bool ABveSceneActor::LoadSceneFile(const FString& Path)
{
	const double T0 = FPlatformTime::Seconds();
	TArray64<uint8> File;
	if (!FFileHelper::LoadFileToArray(File, *Path) || File.Num() < (int64)sizeof(blf::FileHeader))
	{
		UE_LOG(LogBve, Error, TEXT("cannot read %s"), *Path);
		return false;
	}
	const uint8* P = File.GetData();
	const uint8* End = P + File.Num();
	const blf::FileHeader* Header = (const blf::FileHeader*)P;
	if (Header->magic != blf::kMagic || (Header->version != blf::kVersion && Header->version != blf::kVersionNoIds))
	{
		UE_LOG(LogBve, Error, TEXT("%s is not a version %u (or %u) scene file"), *Path, blf::kVersion, blf::kVersionNoIds);
		return false;
	}
	const bool bNoIds = Header->version == blf::kVersionNoIds;
	P += sizeof(blf::FileHeader);
	const uint8* Frame = nullptr;
	while (P + sizeof(blf::RecordHeader) <= End)
	{
		const blf::RecordHeader* Rec = (const blf::RecordHeader*)P;
		const uint8* Body = P + sizeof(blf::RecordHeader);
		if (Body + Rec->bytes > End)
		{
			UE_LOG(LogBve, Error, TEXT("truncated record in %s"), *Path);
			break;
		}
		P = Body + Rec->bytes;
		switch (Rec->type)
		{
		case blf::REC_TEXTURE: AddTexture(Body); break;
		case blf::REC_MATERIAL: AddMaterial(Body); break;
		case blf::REC_MESH: AddMesh(Body); break;
		case blf::REC_FRAME: Frame = Body; break;
		default: break;
		}
	}
	if (!Frame)
	{
		UE_LOG(LogBve, Error, TEXT("no frame record in %s"), *Path);
		return false;
	}
	if (bNoIds)
	{
		// A file of the version before the object numbers: every instance of its one picture is an object of its
		// own, numbered in the order of the file - what a writer of the present version puts there.
		const blf::Frame* Head = (const blf::Frame*)Frame;
		blf::Instance* Instances = (blf::Instance*)(File.GetData() + (Frame - File.GetData()) + sizeof(blf::Frame));
		if ((const uint8*)(Instances + Head->instanceCount) <= End)
		{
			for (uint32 I = 0; I < Head->instanceCount; ++I)
			{
				Instances[I].id = (Instances[I].flags & blf::INST_SKY) ? 0 : I + 1;
			}
		}
	}
	ApplyFrame(Frame);
	LoadSummary = FString::Printf(TEXT("textures=%d meshes=%d triangles=%lld materials=%d components=%d instances=%d total=%.2fs"),
		TextureById.Num(), MeshById.Num(), Triangles, MaterialById.Num(), Components.Num(), PlacedInstances, FPlatformTime::Seconds() - T0);
	UE_LOG(LogBve, Display, TEXT("scene loaded: %s"), *LoadSummary);
	return true;
}

void ABveSceneActor::BeginPlay()
{
	Super::BeginPlay();
	if (GEngine)
	{
		GEngine->bEnableOnScreenDebugMessages = false;  // engine warnings must not end up in BVE's picture
		GEngine->Exec(GetWorld(), TEXT("DisableAllScreenMessages"));
		if (IConsoleVariable* Var = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Shadow.Virtual.AllowScreenOverflowMessages")))
		{
			Var->Set(0);
		}
	}
	// Surfaces seen at a flat angle (the track bed, far walls) keep their texture: the game draws
	// without mip maps, so every sleeper stays visible there. 16x anisotropic filtering comes closest.
	if (GEngine)
	{
		GEngine->Exec(GetWorld(), TEXT("r.MaxAnisotropy 16"));
		bSoloDynamic = !FParse::Param(FCommandLine::Get(), TEXT("BlNoSolo"));
		FParse::Value(FCommandLine::Get(), TEXT("-BlKeepBehind="), KeepBehindM);
		// edge fade (BveSceneActor.h): on in both looks - it does not depend on whether the route's fog is drawn
		{
			int32 EdgeFade = 1;
			FParse::Value(FCommandLine::Get(), TEXT("-BlEdgeFade="), EdgeFade);
			bEdgeFade = EdgeFade != 0;
			FParse::Value(FCommandLine::Get(), TEXT("-BlEdgeFadeSec="), EdgeFadeSec);
			EdgeFadeSec = FMath::Clamp(EdgeFadeSec, 0.1f, 10.f);
			FParse::Value(FCommandLine::Get(), TEXT("-BlEdgeFadeFromM="), EdgeFadeFromM);
			EdgeFadeFromM = FMath::Max(EdgeFadeFromM, 0.f);
			FParse::Value(FCommandLine::Get(), TEXT("-BlEdgeFadeHoldSec="), EdgeFadeHoldSec);
			EdgeFadeHoldSec = FMath::Clamp(EdgeFadeHoldSec, 0.f, 10.f);
			// The parents of the fade twins, every kind there is (BveSceneActor.h FadeParents). An application
			// packaged before they existed has none: one line, and everything appears at once as before.
			FadeParents.Reset();
			for (uint32 Kind = 0; bEdgeFade && Kind < 16; ++Kind)
			{
				const uint32 MaterialFlags = ((Kind & 4) ? (uint32)blf::MAT_LIT : 0u) | ((Kind & 8) ? (uint32)blf::MAT_TWO_SIDED : 0u);
				if (UMaterialInterface* Parent = ParentMaterial(Kind & 3, MaterialFlags, /*bFade*/ true))
				{
					FadeParents.AddUnique(Parent);  // (a lit additive material is drawn unlit: the same parent twice)
				}
				else
				{
					bEdgeFade = false;
					UE_LOG(LogBve, Warning, TEXT("edge fade: this application has no fade materials (M_Bve_..._Fade; packaged before they existed?) - off, objects appear at once"));
				}
			}
		}
		FParse::Value(FCommandLine::Get(), TEXT("-BlReleaseMs="), ReleaseMs);
		// Bounced light without the engine's world-space cache of far light (2026-11-30). The cache
		// keeps what its probes see, and a probe that comes to lie just outside a tunnel wall - a wall
		// here is one sheet of polygons with open air behind it - sees the whole sky; what it holds
		// is blended into the tunnel. With daylight at its own scale that was half of all the daylight
		// found in a tunnel. Without the cache the rays themselves go the whole way. -BlRadianceCache=1
		{
			int32 Cache = 0;
			FParse::Value(FCommandLine::Get(), TEXT("-BlRadianceCache="), Cache);
			GEngine->Exec(GetWorld(), *FString::Printf(TEXT("r.Lumen.ScreenProbeGather.RadianceCache %d"), Cache != 0 ? 1 : 0));
		}
		// -BlCmds=r.Some.Variable+1;r.Other+0.5  console commands for trying things out ("+" for the space)
		FString Cmds;
		if (FParse::Value(FCommandLine::Get(), TEXT("-BlCmds="), Cmds))
		{
			TArray<FString> List;
			Cmds.ParseIntoArray(List, TEXT(";"));
			for (FString& C : List)
			{
				C.ReplaceInline(TEXT("+"), TEXT(" "));
				GEngine->Exec(GetWorld(), *C);
				UE_LOG(LogBve, Display, TEXT("command: %s"), *C);
			}
		}
		// ... and one and a half steps towards the sharper mip level: sleepers and the like are fine
		// detail squeezed along the track, which the engine's choice of level blurs away
		float MipBias = -1.5f;
		FParse::Value(FCommandLine::Get(), TEXT("-BlMipBias="), MipBias);
		GEngine->Exec(GetWorld(), *FString::Printf(TEXT("r.MipMapLODBias %.2f"), MipBias));
	}
	// Quality presets, DLSS and render size: BveSettings.cpp (again when they change while BVE runs)
	ApplyScaling();
	bFlipWinding = !FParse::Param(FCommandLine::Get(), TEXT("BlNoFlip"));
	bKeepSky = !FParse::Param(FCommandLine::Get(), TEXT("BlUeSky"));
	{
		int32 Cut = 1;
		FParse::Value(FCommandLine::Get(), TEXT("-BlBlackSkyCut="), Cut);
		bBlackSkyCut = Cut != 0;
		FParse::Value(FCommandLine::Get(), TEXT("-BlBlackSkyLum="), BlackSkyLum);
		BlackSkyLum = FMath::Clamp(BlackSkyLum, 0.f, 0.2f);
		// (materials arrive before the environment is set up: what they take from the command line is read here)
		ParseUnits();
		FParse::Value(FCommandLine::Get(), TEXT("-BlPaintedGlow="), PaintedGlow);
		FParse::Value(FCommandLine::Get(), TEXT("-BlLitGlow="), LitGlowScale);
		FParse::Value(FCommandLine::Get(), TEXT("-BlSpecular="), SpecularLevel);
		FParse::Value(FCommandLine::Get(), TEXT("-BlBump="), BumpScale);
		int32 FogCut = -1, SkyLightFadeArg = 1, EngineAe = 1, CutOnJump = bCutOnJump ? 1 : 0, Card = 0;
		FParse::Value(FCommandLine::Get(), TEXT("-BlBlackFogCut="), FogCut);
		FParse::Value(FCommandLine::Get(), TEXT("-BlBlackFogLum="), BlackFogLum);
		FParse::Value(FCommandLine::Get(), TEXT("-BlSkyLightFade="), SkyLightFadeArg);
		bSkyLightFade = SkyLightFadeArg != 0;
		FParse::Value(FCommandLine::Get(), TEXT("-BlEngineAe="), EngineAe);
		bEngineAe = EngineAe != 0;
		FParse::Value(FCommandLine::Get(), TEXT("-BlAeClose="), AeCloseSpeed);
		FParse::Value(FCommandLine::Get(), TEXT("-BlAeOpen="), AeOpenSpeed);
		FParse::Value(FCommandLine::Get(), TEXT("-BlExposureComp="), ExposureComp);
		FParse::Value(FCommandLine::Get(), TEXT("-BlCutOnJump="), CutOnJump);
		bCutOnJump = CutOnJump != 0;
		FParse::Value(FCommandLine::Get(), TEXT("-BlCard="), Card);
		bCards = Card != 0;
		const bool bLookReal = RealLookArg();
		if (bLookReal)
		{
			// the real look (docs/LIGHTING_REDESIGN.md): the sun as it is, surfaces within the range of real
			// reflectances, the exposure law as one line
			bSunPhysical = true;
			AlbedoMin = 0.04f;
			if (!bKeepSky)
			{
				// (the line is fitted to what the meter reads under the engine's sky at its real brightness; with
				// the route's dome - a bright picture - the nodes of before stay: knee 7 opened a dome day by a stop)
				ExpK = 0.7f;
				ExpKnee = 7.f;
				ExpMax = 2.3f;
			}
		}
		int32 SunPhysical = bSunPhysical ? 1 : 0;
		FParse::Value(FCommandLine::Get(), TEXT("-BlSunPhysical="), SunPhysical);
		bSunPhysical = SunPhysical != 0;
		FParse::Value(FCommandLine::Get(), TEXT("-BlSunShareFixed="), SunShareFixed);
		FParse::Value(FCommandLine::Get(), TEXT("-BlAlbedoMin="), AlbedoMin);
		AlbedoMin = FMath::Clamp(AlbedoMin, 0.f, 0.5f);
		if (!bLookReal)
		{
			// (both belong to the real look: the bve look keeps the game's colours and light as they are)
			AlbedoMin = 0.f;
			bSunPhysical = false;
		}
		// (so does the fog as a sign of a tunnel - the bve look keeps its light where the route's fog is black -
		// unless it is asked for)
		bBlackFogCut = FogCut >= 0 ? FogCut != 0 : bLookReal;
		FParse::Value(FCommandLine::Get(), TEXT("-BlAlbedoBlack="), AlbedoBlack);
		FParse::Value(FCommandLine::Get(), TEXT("-BlExpK="), ExpK);
		FParse::Value(FCommandLine::Get(), TEXT("-BlExpKnee="), ExpKnee);
		FParse::Value(FCommandLine::Get(), TEXT("-BlExpMax="), ExpMax);
		FParse::Value(FCommandLine::Get(), TEXT("-BlMeterLow="), MeterLowPercent);
		FParse::Value(FCommandLine::Get(), TEXT("-BlMeterHigh="), MeterHighPercent);
	}
	{
		int32 Tw = 1;
		FParse::Value(FCommandLine::Get(), TEXT("-BlTwilight="), Tw);
		bTwilight = Tw != 0;
	}
	FParse::Value(FCommandLine::Get(), TEXT("-BlSkyGain="), SkyGain);
	FParse::Value(FCommandLine::Get(), TEXT("-BlUnlit="), UnlitGain);
	FParse::Value(FCommandLine::Get(), TEXT("-BlShot="), ShotPath);
	bQuitAfterShot = FParse::Param(FCommandLine::Get(), TEXT("BlQuit"));

	uint32 Pid = 0;
	FString Path;
	bool bOk = false;
	if (FParse::Value(FCommandLine::Get(), TEXT("-BveLink="), Pid) && Pid != 0)
	{
		int32 ExitCode = 0;
		Link = FBveLink::Open(Pid, &ExitCode);
		bOk = Link.IsValid();
		if (!bOk)
		{
			UE_LOG(LogBve, Error, TEXT("could not link to BVE process %u - exiting%s"), Pid, ExitCode == blf::kExitLinkVersion ? TEXT(" (link version mismatch)")
				: ExitCode == blf::kExitWrongAdapter ? TEXT(" (another graphics adapter than BVE's)") : TEXT(""));
			if (ExitCode != 0)
			{
				FPlatformMisc::RequestExitWithStatus(false, (uint8)ExitCode);
			}
			else
			{
				FPlatformMisc::RequestExit(false);
			}
		}
	}
	else if (FParse::Value(FCommandLine::Get(), TEXT("-BlScene="), Path))
	{
		bOk = LoadSceneFile(Path);
	}
	if (!bOk && !ShotPath.IsEmpty())
	{
		FFileHelper::SaveStringToFile(TEXT("load failed\n"), *(ShotPath + TEXT(".txt")));
		if (bQuitAfterShot)
		{
			FPlatformMisc::RequestExit(false);
		}
	}
}

void ABveSceneActor::EndPlay(const EEndPlayReason::Type Reason)
{
	Link.Reset();
	if (EnclosureFuture.IsValid())
	{
		EnclosureFuture.Wait();
	}
	Super::EndPlay(Reason);
}

void ABveSceneActor::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	++TotalFrames;
	SmoothedFrameMs = SmoothedFrameMs <= 0 ? DeltaSeconds * 1000.f : FMath::Lerp(SmoothedFrameMs, DeltaSeconds * 1000.f, 0.05f);

	if (Link)
	{
		if (Link->ShouldExit())
		{
			UE_LOG(LogBve, Display, TEXT("BVE is gone or asked us to exit"));
			Link.Reset();
			FPlatformMisc::RequestExit(false);
			return;
		}
		CheckSettings();  // settings changed while BVE runs (BveSettings.cpp)
		// new textures / meshes / materials, within a time budget so a loading burst does not stall the picture
		const double T0 = FPlatformTime::Seconds();
		const blf::RecordHeader* Rec;
		const uint8* Body;
		// 2.5 ms a frame (8 ms made the picture late whenever a station came into view; BVE then
		// shows the previous one again). While the scene is still empty, everything at once.
		static float RecordBudgetMs = 2.5f;
		static bool bBudgetParsed = false;
		if (!bBudgetParsed)
		{
			bBudgetParsed = true;
			FParse::Value(FCommandLine::Get(), TEXT("-BlRecordMs="), RecordBudgetMs);
		}
		const double Budget = (Components.Num() < 50 ? 30.0 : (double)RecordBudgetMs) / 1000.0;
		while (FPlatformTime::Seconds() - T0 < Budget && Link->PeekRecord(Rec, Body))
		{
			switch (Rec->type)
			{
			case blf::REC_TEXTURE: AddTexture(Body); break;
			case blf::REC_MATERIAL: AddMaterial(Body); break;
			case blf::REC_MESH: AddMesh(Body); break;
			case blf::REC_RELEASE: ReleaseRecord(Body); break;
			default: break;
			}
			Link->ConsumeRecord();
		}
		RecordSeconds += FPlatformTime::Seconds() - T0;
		TeardownSec = 0.0;  // (a new frame's ReleaseMs: ProcessReleases, then TrimPlaces in ApplyFrame)
		PlacesTrimmed = 0;
		ProcessReleases();  // instance groups of what BVE gave back, a few a frame
		// VR display: do not wait for BVE's next frame. The headset refreshes on its own clock
		// (72 Hz) and the head's pose must be sampled for every one of its frames; the scene
		// still updates when BVE sends a frame. The OpenXR frame wait paces this loop instead.
		Link->WaitForFrame(FrameSeq, BveVr::Enabled() ? 0.0 : 0.05);
		if (Link->ReadLatestFrame(FrameBuffer, FrameSeq))
		{
			ApplyFrame(FrameBuffer.GetData());
		}
		ApplyDarkness(DeltaSeconds);
		if (bFeaturesReady)
		{
			FillFeatureState(DeltaSeconds);
			BveClouds::Tick(FeatureState);
			BveVolumetric::Tick(FeatureState);
			BveRain::Tick(FeatureState);
			BvePost::Tick(FeatureState);
			BveVr::Tick(FeatureState);  // VR display (-BveVR only, docs/VR.md)
		}
		Link->TickOutput(FrameSeq, SmoothedFrameMs, SkyOpen);
		{
			// testing: -BlProfileAt=<seconds after the first frame> writes the engine's GPU profile to the log
			static float ProfileAt = -1.f;
			static bool bParsed = false, bDone = false;
			static double FirstFrame = 0.0;
			if (!bParsed)
			{
				bParsed = true;
				FParse::Value(FCommandLine::Get(), TEXT("-BlProfileAt="), ProfileAt);
			}
			if (ProfileAt > 0.f && !bDone && FrameSeq > 0)
			{
				if (FirstFrame == 0.0)
				{
					FirstFrame = FPlatformTime::Seconds();
				}
				else if (FPlatformTime::Seconds() - FirstFrame > ProfileAt)
				{
					bDone = true;
					GEngine->Exec(GetWorld(), TEXT("ProfileGPU"));
				}
			}
		}

		const double Now = FPlatformTime::Seconds();
		LogMemory(Now);
		if (Now - LastLog > 5.0)
		{
			LastLog = Now;
			UE_LOG(LogBve, Display, TEXT("link: frame=%u fps=%.0f meter=%.2f stops=%.2f gain=%.1f kept=%d plugs=%.0f/%.0f sky=%.2f enclosed=%.2f dark=%.2f light=%.2f lights=%d shadowed=%d textures=%d meshes=%d materials=%d components=%d parked=%d instances=%d updatedGroups=%d recordTime=%.2fs gpuMs=%.2f gameMs=%.2f renderMs=%.2f ahead=%.2f fading=%d fadeGroups=%d fadeBack=%d fadeAtOnce=%d fadeBurst=%d fadeNoTwin=%d twinsDropped=%d"),
				FrameSeq, SmoothedFrameMs > 0 ? 1000.f / SmoothedFrameMs : 0.f, MeterEV, ExposureStops, DayGainNow, KeptInstances, PlugAheadM, PlugBehindM, SkyOpen, Enclosed, Darkness, LightLevel, RouteLightsShown, RouteShadowsShown, TextureById.Num(), MeshById.Num(), MaterialById.Num(),
				Components.Num(), ParkedGroups, PlacedInstances, UpdatedGroups, RecordSeconds,
				// how long the graphics card and the two engine threads worked on the last frame (the wait for BVE's frame is part of gameMs)
				FPlatformTime::ToMilliseconds(RHIGetGPUFrameCycles(0)), FPlatformTime::ToMilliseconds(GGameThreadTime), FPlatformTime::ToMilliseconds(GRenderThreadTime), EnclosedAhead,
				// edge fade: the objects fading in now, the twin groups there are, and since the start: the objects that
				// were there at once because they had been listed a moment before (GoneIds) or took the place of
				// one that went in the same frame, those that could not fade in for want of a fade material (none
				// expected), and the twin groups destroyed
				FadeStart.Num(), FadeGroupKeys.Num(), FadeBackTotal, FadeAtOnceTotal, FadeBurstTotal, FadeNoTwinTotal, TwinsDroppedTotal);
		}
	}
	else if (bEnvironmentReady)
	{
		// A scene file (-BlScene, no live link): the frame was applied once, but the exposure, InvExposure in
		// MPC_Bve and the fog material are still worked out every frame, or the shot would show their start values
		ApplyDarkness(DeltaSeconds);
	}

	if (Camera)
	{
		if (APlayerController* PC = GetWorld()->GetFirstPlayerController())
		{
			if (PC->GetViewTarget() != Camera)
			{
				PC->SetViewTarget(Camera);
			}
		}
	}
	if (ShotPath.IsEmpty() || !Camera)
	{
		return;
	}

	// Wait until shaders are compiled, then let the lighting settle, then measure, then shoot.
	const bool bCompiling = GShaderCompilingManager && GShaderCompilingManager->IsCompiling();
	if (bCompiling || TotalFrames < 30)
	{
		SettledFrames = 0;
		return;
	}
	++SettledFrames;
	const int32 kSettle = 300, kMeasure = 600;
	if (SettledFrames == kSettle)
	{
		MeasureStart = FPlatformTime::Seconds();
		MeasureFrames = 0;
	}
	else if (SettledFrames > kSettle && SettledFrames <= kSettle + kMeasure)
	{
		++MeasureFrames;
	}
	if (SettledFrames == kSettle + kMeasure && !bShotRequested)
	{
		const double Ms = (FPlatformTime::Seconds() - MeasureStart) * 1000.0 / FMath::Max(MeasureFrames, 1);
		FIntPoint Size(0, 0);
		if (GEngine && GEngine->GameViewport && GEngine->GameViewport->Viewport)
		{
			Size = GEngine->GameViewport->Viewport->GetSizeXY();
		}
		const FString Text = FString::Printf(TEXT("%s\nframe=%.2fms fps=%.1f viewport=%dx%d\n"), *LoadSummary, Ms,
			Ms > 0 ? 1000.0 / Ms : 0.0, Size.X, Size.Y);
		FFileHelper::SaveStringToFile(Text, *(ShotPath + TEXT(".txt")));
		UE_LOG(LogBve, Display, TEXT("%s"), *Text);
		FScreenshotRequest::RequestScreenshot(ShotPath, false, false);
		bShotRequested = true;
	}
	if (bShotRequested && bQuitAfterShot && SettledFrames > kSettle + kMeasure + 30)
	{
		FPlatformMisc::RequestExit(false);
	}
}
