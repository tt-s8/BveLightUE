// VR display: see BveVr.h and docs/VR.md.
#include "BveVr.h"
#include "BveFeatures.h"

#include "BveLink.h"

#include "Camera/CameraActor.h"
#include "Camera/CameraComponent.h"
#include "Components/SceneComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/Texture2D.h"
#include "HeadMountedDisplayFunctionLibrary.h"  // XRBase module (UE 5.3+)
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"
#include "MeshDescription.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshOperations.h"

#include "Windows/AllowWindowsPlatformTypes.h"
#include <windows.h>  // GetAsyncKeyState (the recenter key, polled: the focus is on BVE)
#include "Windows/HideWindowsPlatformTypes.h"

DEFINE_LOG_CATEGORY_STATIC(LogBveVr, Log, All);

namespace
{
bool bHmdWasEnabled = false;   // the HMD has been up at least once (the first recentre is done)
bool bRecenterKeyWasDown = false;
double NextEnableTryAt = 0.0;  // FPlatformTime::Seconds() of the next EnableHMD retry

void Recenter(const TCHAR* Why)
{
	// Eye-level tracking origin: the head's place and facing now become the driver's eye point
	// and the way the train faces. Yaw 0: no extra turn.
	UHeadMountedDisplayFunctionLibrary::ResetOrientationAndPosition(0.f);
	UE_LOG(LogBveVr, Display, TEXT("vr: recentred (%s)"), Why);
}

// ---- the cab panel's board (phase 2, docs/VR.md) ----
// Where the board stands, from the driver's eye point: the defaults put the whole BVE picture
// (the panel picture is the full frame: window above, panel below) 70 cm ahead, 110 cm wide,
// its centre 10 cm below the eye, top tilted away like a desk. Each can be given on the command
// line ([UE] Args) for a vehicle whose panel sits elsewhere: -BlVrPanelDist=, -BlVrPanelWidth=,
// -BlVrPanelDrop= (centimetres), -BlVrPanelTilt= (degrees, top away), -BlVrPanel=0 (no board).
constexpr float kPanelDistanceCm = 70.f;
constexpr float kPanelWidthCm = 110.f;
constexpr float kPanelDropCm = 10.f;
constexpr float kPanelTiltDeg = 12.f;

UStaticMeshComponent* PanelBoard = nullptr;
UMaterialInstanceDynamic* PanelMaterial = nullptr;
UTexture2D* PanelTexture = nullptr;   // held here: copies into it may be in flight (CopyLatestPanel)
FIntPoint PanelTextureSize = FIntPoint::ZeroValue;
bool bPanelShown = false;

void SetupPanel(FBveFeatureState& State)
{
	int32 PanelOn = 1;
	FParse::Value(FCommandLine::Get(), TEXT("-BlVrPanel="), PanelOn);
	if (!PanelOn || !State.Camera || !State.Camera->GetRootComponent())
	{
		return;
	}
	float Distance = kPanelDistanceCm, Width = kPanelWidthCm, Drop = kPanelDropCm, Tilt = kPanelTiltDeg;
	FParse::Value(FCommandLine::Get(), TEXT("-BlVrPanelDist="), Distance);
	FParse::Value(FCommandLine::Get(), TEXT("-BlVrPanelWidth="), Width);
	FParse::Value(FCommandLine::Get(), TEXT("-BlVrPanelDrop="), Drop);
	FParse::Value(FCommandLine::Get(), TEXT("-BlVrPanelTilt="), Tilt);
	Distance = FMath::Clamp(Distance, 20.f, 300.f);
	Width = FMath::Clamp(Width, 20.f, 400.f);
	// The board's height follows the panel picture's shape once it is known (TickPanel scales the
	// component); the mesh is 1 x 1 in the YZ plane, facing the eye (-X), UVs as the picture.
	FMeshDescription MD;
	FStaticMeshAttributes Attr(MD);
	Attr.Register();
	TVertexAttributesRef<FVector3f> Positions = Attr.GetVertexPositions();
	TVertexInstanceAttributesRef<FVector2f> UVs = Attr.GetVertexInstanceUVs();
	const FPolygonGroupID Group = MD.CreatePolygonGroup();
	Attr.GetPolygonGroupMaterialSlotNames()[Group] = TEXT("M0");
	// bottom-left, bottom-right, top-right, top-left as the driver sees them (+Y is the right)
	const FVector3f Corner[4] = {FVector3f(0.f, -0.5f, -0.5f), FVector3f(0.f, 0.5f, -0.5f),
		FVector3f(0.f, 0.5f, 0.5f), FVector3f(0.f, -0.5f, 0.5f)};
	const FVector2f CornerUv[4] = {FVector2f(0.f, 1.f), FVector2f(1.f, 1.f), FVector2f(1.f, 0.f), FVector2f(0.f, 0.f)};
	FVertexID V[4];
	for (int32 K = 0; K < 4; ++K)
	{
		V[K] = MD.CreateVertex();
		Positions[V[K]] = Corner[K];
	}
	const int32 Tri[2][3] = {{0, 1, 2}, {0, 2, 3}};
	for (int32 T = 0; T < 2; ++T)
	{
		FVertexInstanceID I[3];
		for (int32 K = 0; K < 3; ++K)
		{
			I[K] = MD.CreateVertexInstance(V[Tri[T][K]]);
			UVs.Set(I[K], 0, CornerUv[Tri[T][K]]);
		}
		MD.CreateTriangle(Group, {I[0], I[1], I[2]});
	}
	FStaticMeshOperations::ComputeTriangleTangentsAndNormals(MD);
	FStaticMeshOperations::ComputeTangentsAndNormals(MD, EComputeNTBsFlags::Normals | EComputeNTBsFlags::Tangents);
	UStaticMesh* Mesh = NewObject<UStaticMesh>(State.Owner, NAME_None, RF_Transient);
	FStaticMaterial Slot(nullptr, TEXT("M0"));
	Slot.UVChannelData = FMeshUVChannelInfo(1.f);
	Mesh->GetStaticMaterials().Add(Slot);
	UStaticMesh::FBuildMeshDescriptionsParams Params;
	Params.bFastBuild = true;
	Params.bMarkPackageDirty = false;
	Params.bCommitMeshDescription = false;
	Params.bBuildSimpleCollision = false;
	Mesh->BuildFromMeshDescriptions({&MD}, Params);

	// Unlit and translucent, two-sided: the picture as BVE drew it (premultiplied colour, alpha =
	// coverage), its brightness following the exposure like the other unlit materials.
	UMaterialInterface* Parent = LoadObject<UMaterialInterface>(nullptr,
		TEXT("/Game/BVE/Materials/M_Bve_Unlit_Translucent_2S.M_Bve_Unlit_Translucent_2S"));
	if (!Parent)
	{
		UE_LOG(LogBveVr, Warning, TEXT("vr: panel material missing - no cab panel in the headset"));
		return;
	}
	PanelMaterial = UMaterialInstanceDynamic::Create(Parent, State.Owner);
	PanelBoard = NewObject<UStaticMeshComponent>(State.Camera);
	PanelBoard->SetMobility(EComponentMobility::Movable);
	PanelBoard->SetStaticMesh(Mesh);
	PanelBoard->SetMaterial(0, PanelMaterial);
	PanelBoard->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	PanelBoard->SetCanEverAffectNavigation(false);
	PanelBoard->SetCastShadow(false);
	PanelBoard->SetReceivesDecals(false);
	// On the camera actor (the eye point rig), not the HMD-locked component: the board stays with
	// the cab while the head moves. Pitch negative tilts the top away from the eye.
	PanelBoard->SetupAttachment(State.Camera->GetRootComponent());
	PanelBoard->SetRelativeLocation(FVector(Distance, 0.f, -Drop));
	PanelBoard->SetRelativeRotation(FRotator(-Tilt, 0.f, 0.f));
	PanelBoard->SetRelativeScale3D(FVector(1.f, Width, Width * 9.f / 16.f));  // until the picture's shape is known
	PanelBoard->SetVisibility(false);  // until the first panel picture arrives (TickPanel)
	PanelBoard->RegisterComponent();
	UE_LOG(LogBveVr, Display, TEXT("vr: cab panel board %.0f cm ahead, %.0f cm wide, drop %.0f cm, tilt %.0f deg"),
		Distance, Width, Drop, Tilt);
}

void TickPanel(const FBveFeatureState& State)
{
	if (!PanelBoard || !State.Link)
	{
		return;
	}
	const FIntPoint Size = State.Link->PanelSize();
	if (Size == FIntPoint::ZeroValue)
	{
		if (bPanelShown)
		{
			bPanelShown = false;
			PanelBoard->SetVisibility(false);
		}
		return;
	}
	if (Size != PanelTextureSize)
	{
		// The panel picture's size (BVE's window) or a new generation: a texture of that size, and
		// the board's height from its shape. Textures are rooted and kept (a size changes rarely):
		// a copy into the old one may still be in flight on the render thread.
		UTexture2D* New = UTexture2D::CreateTransient(Size.X, Size.Y, PF_B8G8R8A8);
		if (!New)
		{
			return;
		}
		New->AddToRoot();
		New->SRGB = true;
		New->NeverStream = true;
		New->AddressX = TA_Clamp;
		New->AddressY = TA_Clamp;
		New->UpdateResource();
		PanelTexture = New;
		PanelTextureSize = Size;
		PanelMaterial->SetTextureParameterValue(TEXT("Tex"), PanelTexture);
		const FVector Scale = PanelBoard->GetRelativeScale3D();
		PanelBoard->SetRelativeScale3D(FVector(Scale.X, Scale.Y, Scale.Y * (float)Size.Y / (float)Size.X));
		UE_LOG(LogBveVr, Display, TEXT("vr: cab panel picture %dx%d"), Size.X, Size.Y);
	}
	State.Link->CopyLatestPanel(PanelTexture);
	if (!bPanelShown)
	{
		bPanelShown = true;
		PanelBoard->SetVisibility(true);
	}
}
}  // namespace

bool BveVr::Enabled()
{
	static const bool bEnabled = FParse::Param(FCommandLine::Get(), TEXT("BveVR"));
	return bEnabled;
}

void BveVr::Setup(FBveFeatureState& State)
{
	if (!Enabled())
	{
		return;
	}
	// The engine also starts in VR with -vr on the command line (docs/VR.md tells the user to give
	// both); enabling here as well covers the headset connecting after the start (Tick retries).
	UHeadMountedDisplayFunctionLibrary::EnableHMD(true);
	// Seated: the origin is the eye, not the floor. The eye point itself comes from BVE.
	UHeadMountedDisplayFunctionLibrary::SetTrackingOrigin(EHMDTrackingOrigin::Local);

	if (State.Camera)
	{
		UCameraComponent* Cam = State.Camera->GetCameraComponent();
		if (Cam)
		{
			Cam->bLockToHmd = true;
			// Not BVE's field of view: the stereo projection is the headset's. This value only
			// reaches the mono mirror and the rain volume's sizing (BveRain.cpp).
			Cam->SetFieldOfView(90.f);
			// What hangs on the camera component (the headlight, SetupHeadlight) would follow the
			// head once the component carries the HMD pose. Move it to the camera actor (the eye
			// point rig), keeping its offset: at this point the component is still at the actor's
			// origin, so the relative transform means the same there.
			if (USceneComponent* Root = State.Camera->GetRootComponent())
			{
				TArray<USceneComponent*> Children;
				Cam->GetChildrenComponents(false, Children);
				for (USceneComponent* Child : Children)
				{
					Child->AttachToComponent(Root, FAttachmentTransformRules::KeepRelativeTransform);
				}
			}
		}
	}
	SetupPanel(State);
	UE_LOG(LogBveVr, Display, TEXT("vr: -BveVR given, HMD %s"),
		UHeadMountedDisplayFunctionLibrary::IsHeadMountedDisplayEnabled() ? TEXT("enabled") : TEXT("not up yet (retrying)"));
}

void BveVr::Tick(const FBveFeatureState& State)
{
	if (!Enabled())
	{
		return;
	}
	TickPanel(State);  // also while the HMD is not up yet: the board is ready when it comes up
	if (!UHeadMountedDisplayFunctionLibrary::IsHeadMountedDisplayEnabled())
	{
		// The headset (Quest Link) may come up after the application. Ask again once a second;
		// until then the application draws the mono mirror as usual, so BVE's picture and the
		// hang watch on the other side keep working.
		const double Now = FPlatformTime::Seconds();
		if (Now >= NextEnableTryAt)
		{
			NextEnableTryAt = Now + 1.0;
			UHeadMountedDisplayFunctionLibrary::EnableHMD(true);
			UHeadMountedDisplayFunctionLibrary::SetTrackingOrigin(EHMDTrackingOrigin::Local);
		}
		bHmdWasEnabled = false;
		return;
	}
	if (!bHmdWasEnabled)
	{
		bHmdWasEnabled = true;
		Recenter(TEXT("HMD came up"));
	}
	// F12: recentre. Polled, because the keyboard focus is on the BVE window. (F12 is not used by
	// BVE or by BveLightUE's own keys unless the user gave it to a developer key.)
	const bool bDown = (GetAsyncKeyState(VK_F12) & 0x8000) != 0;
	if (bDown && !bRecenterKeyWasDown)
	{
		Recenter(TEXT("F12"));
	}
	bRecenterKeyWasDown = bDown;
}
