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
#include "GameFramework/PlayerController.h"
#include "HeadMountedDisplayFunctionLibrary.h"  // XRBase module (UE 5.3+)
#include "InputCoreTypes.h"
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
constexpr float kPanelWidthCm = 100.f;  // was 110: less magnification of a window-sized picture
constexpr float kPanelDropCm = 12.f;
constexpr float kPanelTiltDeg = 12.f;

UStaticMeshComponent* PanelBoard = nullptr;
UStaticMeshComponent* PanelBacking = nullptr;  // dark board just behind the panel (contrast)
UMaterialInstanceDynamic* PanelMaterial = nullptr;
UTexture2D* PanelTexture = nullptr;   // held here: copies into it may be in flight (CopyLatestPanel)
FIntPoint PanelTextureSize = FIntPoint::ZeroValue;
bool bPanelShown = false;        // a panel picture has arrived
bool bPanelUserVisible = true;   // F11 / left grip toggles this
bool bPanelKeyWasDown = false;
int32 PanelToggleVk = 0x7A;      // F11; -BlVrPanelKey=<virtual-key code>, 0 = no key

void ApplyPanelVisibility()
{
	const bool bVisible = bPanelShown && bPanelUserVisible;
	if (PanelBoard)
	{
		PanelBoard->SetVisibility(bVisible);
	}
	if (PanelBacking)
	{
		PanelBacking->SetVisibility(bVisible);
	}
}

void TogglePanel(const TCHAR* Why)
{
	bPanelUserVisible = !bPanelUserVisible;
	ApplyPanelVisibility();
	UE_LOG(LogBveVr, Display, TEXT("vr: cab panel %s (%s)"), bPanelUserVisible ? TEXT("shown") : TEXT("hidden"), Why);
}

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
	FParse::Value(FCommandLine::Get(), TEXT("-BlVrPanelKey="), PanelToggleVk);
	// The picture's colour is premultiplied by its alpha (blformat.h), and the translucent
	// material multiplies by the alpha again when blending, so half-transparent parts (the
	// timetable overlay, glass) come out washed out over a bright view. Tint compensates:
	// its alpha scales the opacity, its colour the brightness. A dark backing board behind
	// the panel (alpha -BlVrPanelBacking=, 0 = none) restores contrast for white overlays.
	float PanelAlpha = 1.35f, PanelGain = 1.1f, PanelBackingAlpha = 0.30f;
	FParse::Value(FCommandLine::Get(), TEXT("-BlVrPanelAlpha="), PanelAlpha);
	FParse::Value(FCommandLine::Get(), TEXT("-BlVrPanelGain="), PanelGain);
	FParse::Value(FCommandLine::Get(), TEXT("-BlVrPanelBacking="), PanelBackingAlpha);
	PanelAlpha = FMath::Clamp(PanelAlpha, 0.1f, 3.f);
	PanelGain = FMath::Clamp(PanelGain, 0.1f, 3.f);
	PanelBackingAlpha = FMath::Clamp(PanelBackingAlpha, 0.f, 0.9f);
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
	PanelMaterial->SetVectorParameterValue(TEXT("Tint"), FLinearColor(PanelGain, PanelGain, PanelGain, PanelAlpha));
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
	if (PanelBackingAlpha > 0.f)
	{
		// Same mesh and parent material, black with the backing alpha, 1.5 cm behind the panel.
		// Its texture parameter stays the parent's white, so it is a plain dark board.
		UMaterialInstanceDynamic* BackingMaterial = UMaterialInstanceDynamic::Create(Parent, State.Owner);
		BackingMaterial->SetVectorParameterValue(TEXT("Tint"), FLinearColor(0.f, 0.f, 0.f, PanelBackingAlpha));
		PanelBacking = NewObject<UStaticMeshComponent>(State.Camera);
		PanelBacking->SetMobility(EComponentMobility::Movable);
		PanelBacking->SetStaticMesh(Mesh);
		PanelBacking->SetMaterial(0, BackingMaterial);
		PanelBacking->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		PanelBacking->SetCanEverAffectNavigation(false);
		PanelBacking->SetCastShadow(false);
		PanelBacking->SetReceivesDecals(false);
		PanelBacking->SetupAttachment(State.Camera->GetRootComponent());
		PanelBacking->SetRelativeLocation(FVector(Distance + 1.5f, 0.f, -Drop));
		PanelBacking->SetRelativeRotation(FRotator(-Tilt, 0.f, 0.f));
		PanelBacking->SetRelativeScale3D(PanelBoard->GetRelativeScale3D());
		PanelBacking->SetVisibility(false);
		PanelBacking->RegisterComponent();
	}
	UE_LOG(LogBveVr, Display, TEXT("vr: cab panel board %.0f cm ahead, %.0f cm wide, drop %.0f cm, tilt %.0f deg, alpha %.2f, gain %.2f, backing %.2f"),
		Distance, Width, Drop, Tilt, PanelAlpha, PanelGain, PanelBackingAlpha);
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
			ApplyPanelVisibility();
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
		New->Filter = TF_Trilinear;  // no mip chain (the picture is copied in every frame), but
		                             // trilinear keeps the minified board from shimmering as much
		New->AddressX = TA_Clamp;
		New->AddressY = TA_Clamp;
		New->UpdateResource();
		PanelTexture = New;
		PanelTextureSize = Size;
		PanelMaterial->SetTextureParameterValue(TEXT("Tex"), PanelTexture);
		const FVector Scale = PanelBoard->GetRelativeScale3D();
		const FVector NewScale(Scale.X, Scale.Y, Scale.Y * (float)Size.Y / (float)Size.X);
		PanelBoard->SetRelativeScale3D(NewScale);
		if (PanelBacking)
		{
			PanelBacking->SetRelativeScale3D(NewScale);
		}
		UE_LOG(LogBveVr, Display, TEXT("vr: cab panel picture %dx%d"), Size.X, Size.Y);
	}
	State.Link->CopyLatestPanel(PanelTexture);
	if (!bPanelShown)
	{
		bPanelShown = true;
		ApplyPanelVisibility();
	}
}
// ---- Quest controller driving (phase 2.1, docs/VR.md) ----
// The motion controllers are polled through the player controller's input state (the OpenXR
// plug-in reports them as the MotionController_* keys) and turned into BVE key presses with
// SendInput: the keyboard focus is on the BVE window, so the keys go there. If BVE runs as
// administrator and this application does not, Windows blocks the injection (UIPI) - run both
// at the same level. Nothing here runs without -BveVR, and -BlVrController=0 turns it off.
// Default mapping (BVE's default keys; one-handle unless -BlVrOneHandle=0):
//   right stick up/down   Z / A          power notch up / toward neutral
//   left stick down/up    Q / A          brake notch up / toward neutral (one-handle)
//                         . / ,          brake notch up / down (two-handle, -BlVrOneHandle=0)
//   right trigger (hold)  Enter          horn
//   left trigger (hold)   Space          ATS acknowledgement
//   A / B                 Up / Down      reverser forward / backward
//   X / Y                 Delete / End   safety-system reset (as the vehicle defines them)
//   left grip             (internal)     cab panel shown/hidden, like F11
//   right grip            (internal)     recentre, like F12
// Each BVE key can be changed: -BlVrKeyPowerUp=Z -BlVrKeyPowerDown=A -BlVrKeyBrakeUp=Q
// -BlVrKeyBrakeDown=A -BlVrKeyHorn=Enter -BlVrKeyAts=Space -BlVrKeyReverserF=Up
// -BlVrKeyReverserB=Down -BlVrKeyReset1=Delete -BlVrKeyReset2=End (a letter/digit, or Enter,
// Space, Comma, Period, Up, Down, Left, Right, Home, End, Delete, Backspace, F1-F12).
struct FControllerKeys
{
	bool bEnabled = true;
	bool bOneHandle = true;
	WORD PowerUp = 'Z', PowerDown = 'A', BrakeUp = 'Q', BrakeDown = 'A';
	WORD Horn = VK_RETURN, Ats = VK_SPACE;
	WORD ReverserF = VK_UP, ReverserB = VK_DOWN;
	WORD Reset1 = VK_DELETE, Reset2 = VK_END;
	bool bParsed = false;
};
FControllerKeys ControllerKeys;
bool bControllerSeen = false;
double NextStickAt[2] = {0.0, 0.0};       // right, left: next notch repeat (FPlatformTime::Seconds)
bool bButtonWasDown[8] = {};               // A, B, X, Y, left grip, right grip, right trigger, left trigger
struct FPendingKeyUp { WORD Vk; double At; };
TArray<FPendingKeyUp> PendingKeyUps;

WORD ParseVk(const TCHAR* Arg, WORD Default)
{
	FString Value;
	if (!FParse::Value(FCommandLine::Get(), Arg, Value) || Value.IsEmpty())
	{
		return Default;
	}
	Value = Value.ToUpper();
	if (Value.Len() == 1)
	{
		const TCHAR C = Value[0];
		if ((C >= 'A' && C <= 'Z') || (C >= '0' && C <= '9'))
		{
			return (WORD)C;
		}
		if (C == ',') { return VK_OEM_COMMA; }
		if (C == '.') { return VK_OEM_PERIOD; }
		return Default;
	}
	static const struct { const TCHAR* Name; WORD Vk; } Named[] = {
		{TEXT("ENTER"), VK_RETURN}, {TEXT("SPACE"), VK_SPACE}, {TEXT("COMMA"), VK_OEM_COMMA},
		{TEXT("PERIOD"), VK_OEM_PERIOD}, {TEXT("UP"), VK_UP}, {TEXT("DOWN"), VK_DOWN},
		{TEXT("LEFT"), VK_LEFT}, {TEXT("RIGHT"), VK_RIGHT}, {TEXT("HOME"), VK_HOME},
		{TEXT("END"), VK_END}, {TEXT("DELETE"), VK_DELETE}, {TEXT("BACKSPACE"), VK_BACK},
		{TEXT("ESCAPE"), VK_ESCAPE}, {TEXT("TAB"), VK_TAB}};
	for (const auto& N : Named)
	{
		if (Value == N.Name)
		{
			return N.Vk;
		}
	}
	if (Value[0] == 'F')
	{
		const int32 N = FCString::Atoi(*Value.Mid(1));
		if (N >= 1 && N <= 12)
		{
			return (WORD)(VK_F1 + N - 1);
		}
	}
	return Default;
}

void SendKey(WORD Vk, bool bDown)
{
	if (!Vk)
	{
		return;
	}
	INPUT Input = {};
	Input.type = INPUT_KEYBOARD;
	Input.ki.wVk = Vk;
	Input.ki.dwFlags = bDown ? 0 : KEYEVENTF_KEYUP;
	// Extended keys (arrows, Home/End/Delete) need the flag or BVE may read the numpad twins.
	if (Vk == VK_UP || Vk == VK_DOWN || Vk == VK_LEFT || Vk == VK_RIGHT || Vk == VK_HOME ||
		Vk == VK_END || Vk == VK_DELETE || Vk == VK_PRIOR || Vk == VK_NEXT)
	{
		Input.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
	}
	SendInput(1, &Input, sizeof(INPUT));
}

void TapKey(WORD Vk)
{
	SendKey(Vk, true);
	PendingKeyUps.Add({Vk, FPlatformTime::Seconds() + 0.06});
}

void TickController(const FBveFeatureState& State)
{
	FControllerKeys& K = ControllerKeys;
	if (!K.bParsed)
	{
		K.bParsed = true;
		int32 On = 1, OneHandle = 1;
		FParse::Value(FCommandLine::Get(), TEXT("-BlVrController="), On);
		FParse::Value(FCommandLine::Get(), TEXT("-BlVrOneHandle="), OneHandle);
		K.bEnabled = On != 0;
		K.bOneHandle = OneHandle != 0;
		K.PowerUp = ParseVk(TEXT("-BlVrKeyPowerUp="), K.PowerUp);
		K.PowerDown = ParseVk(TEXT("-BlVrKeyPowerDown="), K.PowerDown);
		K.BrakeUp = ParseVk(TEXT("-BlVrKeyBrakeUp="), K.bOneHandle ? (WORD)'Q' : (WORD)VK_OEM_PERIOD);
		K.BrakeDown = ParseVk(TEXT("-BlVrKeyBrakeDown="), K.bOneHandle ? (WORD)'A' : (WORD)VK_OEM_COMMA);
		K.Horn = ParseVk(TEXT("-BlVrKeyHorn="), K.Horn);
		K.Ats = ParseVk(TEXT("-BlVrKeyAts="), K.Ats);
		K.ReverserF = ParseVk(TEXT("-BlVrKeyReverserF="), K.ReverserF);
		K.ReverserB = ParseVk(TEXT("-BlVrKeyReverserB="), K.ReverserB);
		K.Reset1 = ParseVk(TEXT("-BlVrKeyReset1="), K.Reset1);
		K.Reset2 = ParseVk(TEXT("-BlVrKeyReset2="), K.Reset2);
		if (K.bEnabled)
		{
			UE_LOG(LogBveVr, Display, TEXT("vr: controller driving on (%s handle; -BlVrController=0 turns it off)"),
				K.bOneHandle ? TEXT("one") : TEXT("two"));
		}
	}
	// Release tapped keys whose time has come, whatever else happens.
	const double Now = FPlatformTime::Seconds();
	for (int32 I = PendingKeyUps.Num() - 1; I >= 0; --I)
	{
		if (Now >= PendingKeyUps[I].At)
		{
			SendKey(PendingKeyUps[I].Vk, false);
			PendingKeyUps.RemoveAt(I);
		}
	}
	if (!K.bEnabled || !State.World)
	{
		return;
	}
	APlayerController* PC = State.World->GetFirstPlayerController();
	if (!PC)
	{
		return;
	}
	const float RightY = PC->GetInputAnalogKeyState(EKeys::MotionController_Right_Thumbstick_Y);
	const float LeftY = PC->GetInputAnalogKeyState(EKeys::MotionController_Left_Thumbstick_Y);
	const bool Buttons[8] = {
		PC->IsInputKeyDown(EKeys::MotionController_Right_FaceButton1),   // A
		PC->IsInputKeyDown(EKeys::MotionController_Right_FaceButton2),   // B
		PC->IsInputKeyDown(EKeys::MotionController_Left_FaceButton1),    // X
		PC->IsInputKeyDown(EKeys::MotionController_Left_FaceButton2),    // Y
		PC->IsInputKeyDown(EKeys::MotionController_Left_Grip1),
		PC->IsInputKeyDown(EKeys::MotionController_Right_Grip1),
		PC->IsInputKeyDown(EKeys::MotionController_Right_Trigger) ||
			PC->GetInputAnalogKeyState(EKeys::MotionController_Right_TriggerAxis) > 0.5f,
		PC->IsInputKeyDown(EKeys::MotionController_Left_Trigger) ||
			PC->GetInputAnalogKeyState(EKeys::MotionController_Left_TriggerAxis) > 0.5f};
	if (!bControllerSeen &&
		(FMath::Abs(RightY) > 0.1f || FMath::Abs(LeftY) > 0.1f || Buttons[0] || Buttons[1] || Buttons[2] ||
			Buttons[3] || Buttons[4] || Buttons[5] || Buttons[6] || Buttons[7]))
	{
		bControllerSeen = true;
		UE_LOG(LogBveVr, Display, TEXT("vr: controller input received"));
	}
	// Sticks: one notch at once past the dead zone, then repeats while held (faster fully over).
	const float StickY[2] = {RightY, LeftY};
	const WORD StickUp[2] = {K.PowerUp, K.BrakeDown};
	const WORD StickDown[2] = {K.PowerDown, K.BrakeUp};
	for (int32 Side = 0; Side < 2; ++Side)
	{
		const float Y = StickY[Side];
		if (FMath::Abs(Y) < 0.55f)
		{
			NextStickAt[Side] = 0.0;
			continue;
		}
		if (Now >= NextStickAt[Side])
		{
			TapKey(Y > 0.f ? StickUp[Side] : StickDown[Side]);
			NextStickAt[Side] = Now + (FMath::Abs(Y) > 0.9f ? 0.12 : 0.22);
		}
	}
	// Buttons: taps on the press edge, except the triggers, which hold their key while held.
	const WORD TapVk[4] = {K.ReverserF, K.ReverserB, K.Reset1, K.Reset2};
	for (int32 I = 0; I < 4; ++I)
	{
		if (Buttons[I] && !bButtonWasDown[I])
		{
			TapKey(TapVk[I]);
		}
	}
	if (Buttons[4] && !bButtonWasDown[4])
	{
		TogglePanel(TEXT("left grip"));
	}
	if (Buttons[5] && !bButtonWasDown[5])
	{
		Recenter(TEXT("right grip"));
	}
	if (Buttons[6] != bButtonWasDown[6])
	{
		SendKey(K.Horn, Buttons[6]);
	}
	if (Buttons[7] != bButtonWasDown[7])
	{
		SendKey(K.Ats, Buttons[7]);
	}
	for (int32 I = 0; I < 8; ++I)
	{
		bButtonWasDown[I] = Buttons[I];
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
	// F11: cab panel shown/hidden (polled like F12; -BlVrPanelKey= changes or disables it).
	if (PanelToggleVk > 0)
	{
		const bool bPanelKeyDown = (GetAsyncKeyState(PanelToggleVk) & 0x8000) != 0;
		if (bPanelKeyDown && !bPanelKeyWasDown)
		{
			TogglePanel(TEXT("F11"));
		}
		bPanelKeyWasDown = bPanelKeyDown;
	}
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
	TickController(State);
	// F12: recentre. Polled, because the keyboard focus is on the BVE window. (F12 is not used by
	// BVE or by BveLightUE's own keys unless the user gave it to a developer key.)
	const bool bDown = (GetAsyncKeyState(VK_F12) & 0x8000) != 0;
	if (bDown && !bRecenterKeyWasDown)
	{
		Recenter(TEXT("F12"));
	}
	bRecenterKeyWasDown = bDown;
}
