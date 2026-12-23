// VR display: see BveVr.h and docs/VR.md.
#include "BveVr.h"
#include "BveFeatures.h"

#include "BveLink.h"

#include "Camera/CameraActor.h"
#include "Camera/CameraComponent.h"
#include "Components/SceneComponent.h"
#include "CanvasItem.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/Canvas.h"
#include "Engine/CanvasRenderTarget2D.h"
#include "Engine/StaticMesh.h"
#include "Engine/LocalPlayer.h"
#include "Engine/Texture2D.h"
#include "EnhancedInputSubsystems.h"  // code-built mapping context for the controllers (below)
#include "EnhancedPlayerInput.h"
#include "InputAction.h"
#include "InputMappingContext.h"
#include "GameFramework/PlayerController.h"
#include "HeadMountedDisplayFunctionLibrary.h"  // XRBase module (UE 5.3+)
#include "InputCoreTypes.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"
#include "MeshDescription.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Misc/ConfigCacheIni.h"  // GConfig (the OpenXR interaction profiles in force, logged)
#include "Misc/Paths.h"
#include "Framework/Application/SlateApplication.h"  // the HUD font measure (below)
#include "Fonts/FontMeasure.h"
#include "Fonts/CompositeFont.h"  // FCompositeFont (the HUD text, from a system font file)
#include "Styling/CoreStyle.h"  // FCoreStyle::GetDefaultFontStyle (the HUD fallback font)
#include "Styling/SlateTypes.h"  // FSlateFontInfo (the HUD text, drawn from a system font file)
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
// What stands in front of the eye point (phase 2.2): the cab panel, the instrument HUD (text),
// or nothing. F11 / left grip cycles panel -> HUD -> hidden -> panel.
enum class EVrBoard : int32 { Panel = 0, Hud = 1, Hidden = 2 };
EVrBoard BoardMode = EVrBoard::Panel;
bool bPanelKeyWasDown = false;
int32 PanelToggleVk = 0x7A;      // F11; -BlVrPanelKey=<virtual-key code>, 0 = no key

UStaticMeshComponent* HudBoard = nullptr;
UStaticMesh* BoardMesh = nullptr;          // the 1x1 quad both boards share (SetupPanel makes it)
UMaterialInterface* BoardParent = nullptr; // M_Bve_Unlit_Translucent_2S
UCanvasRenderTarget2D* HudTarget = nullptr;
FString HudText;                 // what the HUD board shows now (rebuilt at 10 Hz in TickHud)
double HudNextTextAt = 0.0;

void ApplyPanelVisibility()
{
	const bool bPanel = bPanelShown && BoardMode == EVrBoard::Panel;
	if (PanelBoard)
	{
		PanelBoard->SetVisibility(bPanel);
	}
	if (PanelBacking)
	{
		PanelBacking->SetVisibility(bPanel);
	}
	if (HudBoard)
	{
		HudBoard->SetVisibility(BoardMode == EVrBoard::Hud);
	}
}

void TogglePanel(const TCHAR* Why)
{
	BoardMode = BoardMode == EVrBoard::Panel ? EVrBoard::Hud
		: BoardMode == EVrBoard::Hud ? EVrBoard::Hidden : EVrBoard::Panel;
	ApplyPanelVisibility();
	if (BoardMode == EVrBoard::Hud)
	{
		// Redraw at once (the text may be stale from before, and the first draw must not wait
		// for the text to change), and say so in the log if there is no board to show.
		HudNextTextAt = 0.0;
		if (HudTarget)
		{
			HudTarget->UpdateResource();
		}
		if (!HudBoard)
		{
			UE_LOG(LogBveVr, Warning, TEXT("vr: instrument HUD asked for but its board was not made (see the setup lines above; -BlVrHud=0?)"));
		}
	}
	UE_LOG(LogBveVr, Display, TEXT("vr: board %s (%s)"),
		BoardMode == EVrBoard::Panel ? TEXT("cab panel") : BoardMode == EVrBoard::Hud ? TEXT("instrument HUD") : TEXT("hidden"), Why);
}

void SetupPanel(FBveFeatureState& State)
{
	int32 PanelOn = 1;
	FParse::Value(FCommandLine::Get(), TEXT("-BlVrPanel="), PanelOn);
	if (!State.Camera || !State.Camera->GetRootComponent())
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
	BoardMesh = Mesh;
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
	BoardParent = Parent;
	if (!PanelOn)
	{
		// No cab panel board, but the mesh and material above are shared with the instrument
		// HUD board (SetupHud), which must still work on its own.
		UE_LOG(LogBveVr, Display, TEXT("vr: cab panel board off (-BlVrPanel=0); the instrument HUD board is unaffected"));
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
		// The panel picture's size (the headset's resolution, blformat.h panelWidth) or a new
		// generation: a texture of that size, and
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
// ---- the instrument HUD (phase 2.2, docs/VR.md) ----
// A text board in place of the cab panel (the middle of the F11 cycle): speed, clock, next stop
// with its scheduled times and the distance to it, the speed limit in force and the next one.
// The numbers come from BVE through Control::hud (blformat.h, written by the d3d9 side from the
// ATS plugin and the map/station list); what is not known shows as "--". The text is drawn into a
// canvas render target with a Japanese system font file (the project has no font asset; the
// engine's default would draw station names through a Chinese-style fallback). -BlVrHudDist=,
// -BlVrHudWidth=, -BlVrHudDrop=, -BlVrHudTilt= (cm/degrees, as the panel's), -BlVrHud=0 (none).
// The board is head-locked by default (-BlVrHudHeadLocked=0 for the old world-fixed board):
// it hangs on the camera component, whose relative transform the engine writes the HMD pose
// into (bLockToHmd), so the board keeps a fixed place in the view however the head moves, with
// no lag or jitter of its own - the same pose that renders the view carries it. The distance,
// width, drop and tilt then read from the head instead of from the eye point. The cab panel
// board stays world-fixed on the eye point rig either way.
// Sized for the headset, as the panel picture is (docs/VR.md): the board (62 cm wide 65 cm ahead
// by default) spans about 51 degrees, some 1000-1400 px of a Quest 3S eye depending on Link's
// render resolution, so 1600 px wide keeps the text at the eye's resolution with margin.
constexpr int32 kHudTexW = 1600, kHudTexH = 1000;

// The HUD text font. The engine default is the default: on the real machine the board
// showed its dark ground with no text at all while the Japanese system font measured
// fine (442x197), i.e. measuring worked but the glyphs never reached the canvas render
// target (the system font's atlas is not uploaded for a canvas that no Slate widget
// draws). The engine font's atlas is always resident, so it is the reliable path;
// station names then draw through the engine's fallback. -BlVrHudSystemFont=1 opts back
// into the Japanese system font file (YuGothM etc.) for comparison.
FSlateFontInfo HudFont(float Size)
{
	static int32 UseSystem = -1;
	if (UseSystem < 0)
	{
		UseSystem = 0;
		FParse::Value(FCommandLine::Get(), TEXT("-BlVrHudSystemFont="), UseSystem);
		UE_LOG(LogBveVr, Display, TEXT("vr: HUD font %s"),
			UseSystem ? TEXT("system font (-BlVrHudSystemFont=1)") : TEXT("engine default"));
	}
	if (!UseSystem)
	{
		return FCoreStyle::GetDefaultFontStyle(TEXT("Regular"), int32(Size));
	}
	static FString FontPath;
	static bool bLooked = false;
	if (!bLooked)
	{
		bLooked = true;
		const TCHAR* Candidates[] = {TEXT("C:/Windows/Fonts/YuGothM.ttc"), TEXT("C:/Windows/Fonts/meiryo.ttc"),
			TEXT("C:/Windows/Fonts/msgothic.ttc"), TEXT("C:/Windows/Fonts/BIZ-UDGothicR.ttc")};
		for (const TCHAR* C : Candidates)
		{
			if (FPaths::FileExists(C))
			{
				FontPath = C;
				break;
			}
		}
		UE_LOG(LogBveVr, Display, TEXT("vr: HUD system font file %s"),
			FontPath.IsEmpty() ? TEXT("(none - engine default)") : *FontPath);
	}
	if (!FontPath.IsEmpty())
	{
		// Built once and kept: the composite font is what the deprecated path constructor made.
		static TSharedPtr<const FCompositeFont> CompositeFont;
		if (!CompositeFont)
		{
			CompositeFont = MakeShared<FCompositeFont>(FName(TEXT("Regular")), FontPath,
				EFontHinting::Default, EFontLoadingPolicy::LazyLoad);
		}
		return FSlateFontInfo(CompositeFont, int32(Size));
	}
	return FCoreStyle::GetDefaultFontStyle(TEXT("Regular"), int32(Size));  // engine default
}

void DrawHud(UCanvas* Canvas, int32 Width, int32 Height)
{
	if (!Canvas)
	{
		return;
	}
	static bool bDrewOnce = false;
	if (!bDrewOnce)
	{
		bDrewOnce = true;
		UE_LOG(LogBveVr, Display, TEXT("vr: instrument HUD first drawn (%dx%d)"), Width, Height);
	}
	// No ground tile: the render target's ClearColor (set in SetupHud) is the dark ground.
	// A full-board tile was drawn here before and the board came out ground-only on the
	// real machine; with the tile gone there is nothing that can cover the text, whatever
	// order the canvas batches flush in.
	TArray<FString> Lines;
	HudText.ParseIntoArrayLines(Lines);
	float Y = 28.f;
	for (int32 I = 0; I < Lines.Num(); ++I)
	{
		const float Size = I == 0 ? 92.f : 44.f;  // the speed first and largest
		FSlateFontInfo Font = HudFont(Size);
		if (I == 0)
		{
			// Say once whether the chosen font measures; if it does not, fall back to the
			// engine font so at least the speed line shows.
			static int32 FontCheck = -1;  // -1 unknown, 0 unusable, 1 usable
			if (FontCheck < 0 && FSlateApplication::IsInitialized())
			{
				const FVector2D Measured = FSlateApplication::Get().GetRenderer()->GetFontMeasureService()->Measure(Lines[I], Font);
				FontCheck = Measured.X > 1.f ? 1 : 0;
				UE_LOG(LogBveVr, Display, TEXT("vr: HUD font measure %.0fx%.0f for the first line (%s)"),
					Measured.X, Measured.Y, FontCheck ? TEXT("usable") : TEXT("unusable - engine font fallback"));
			}
			if (FontCheck == 0)
			{
				Font = FCoreStyle::GetDefaultFontStyle(TEXT("Regular"), int32(Size));
			}
		}
		FCanvasTextItem Item(FVector2D(40.f, Y), FText::FromString(Lines[I]), Font,
			I == 0 ? FLinearColor(1.f, 1.f, 1.f, 1.f) : FLinearColor(0.85f, 0.92f, 1.f, 1.f));
		Item.EnableShadow(FLinearColor(0.f, 0.f, 0.f, 0.9f));
		Canvas->DrawItem(Item);
		Y += Size * 1.45f;
	}
}

}  // namespace

void UBveVrHudCanvas::OnHudUpdate(UCanvas* Canvas, int32 Width, int32 Height)
{
	DrawHud(Canvas, Width, Height);
}

namespace
{
void SetupHud(FBveFeatureState& State)
{
	int32 HudOn = 1;
	FParse::Value(FCommandLine::Get(), TEXT("-BlVrHud="), HudOn);
	if (!HudOn || !State.Camera || !State.Camera->GetRootComponent() || !BoardMesh || !BoardParent)
	{
		return;
	}
	float Distance = 65.f, Width = 62.f, Drop = 16.f, Tilt = 12.f;
	FParse::Value(FCommandLine::Get(), TEXT("-BlVrHudDist="), Distance);
	FParse::Value(FCommandLine::Get(), TEXT("-BlVrHudWidth="), Width);
	FParse::Value(FCommandLine::Get(), TEXT("-BlVrHudDrop="), Drop);
	FParse::Value(FCommandLine::Get(), TEXT("-BlVrHudTilt="), Tilt);
	int32 HeadLocked = 1;
	FParse::Value(FCommandLine::Get(), TEXT("-BlVrHudHeadLocked="), HeadLocked);
	Distance = FMath::Clamp(Distance, 20.f, 300.f);
	Width = FMath::Clamp(Width, 20.f, 300.f);
	HudTarget = UCanvasRenderTarget2D::CreateCanvasRenderTarget2D(State.World, UCanvasRenderTarget2D::StaticClass(), kHudTexW, kHudTexH);
	if (!HudTarget)
	{
		return;
	}
	// Opaque ground from the start: a canvas render target's alpha channel is not written the
	// way the panel picture's is, so with the translucent board material the whole HUD could
	// come out invisible (opacity = texture alpha = 0). The HUD board therefore uses the
	// opaque unlit material below and the ground is drawn fully opaque.
	HudTarget->ClearColor = FLinearColor(0.02f, 0.03f, 0.05f, 1.f);
	HudText = TEXT("-- km/h\n速度・位置を取得できません\n(ATSプラグインなし?)");  // shown until TickHud has numbers
	static UBveVrHudCanvas* HudCanvas = nullptr;
	if (!HudCanvas)
	{
		HudCanvas = NewObject<UBveVrHudCanvas>();
		HudCanvas->AddToRoot();
	}
	HudTarget->OnCanvasRenderTargetUpdate.AddDynamic(HudCanvas, &UBveVrHudCanvas::OnHudUpdate);
	HudTarget->UpdateResource();
	UMaterialInterface* HudParentMaterial = LoadObject<UMaterialInterface>(nullptr,
		TEXT("/Game/BVE/Materials/M_Bve_Unlit_Opaque_2S.M_Bve_Unlit_Opaque_2S"));
	if (!HudParentMaterial)
	{
		UE_LOG(LogBveVr, Warning, TEXT("vr: opaque HUD material missing - falling back to the translucent board material"));
		HudParentMaterial = BoardParent;
	}
	UMaterialInstanceDynamic* Material = UMaterialInstanceDynamic::Create(HudParentMaterial, State.Owner);
	Material->SetVectorParameterValue(TEXT("Tint"), FLinearColor(1.f, 1.f, 1.f, 1.f));
	Material->SetTextureParameterValue(TEXT("Tex"), HudTarget);
	HudBoard = NewObject<UStaticMeshComponent>(State.Camera);
	HudBoard->SetMobility(EComponentMobility::Movable);
	HudBoard->SetStaticMesh(BoardMesh);
	HudBoard->SetMaterial(0, Material);
	HudBoard->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	HudBoard->SetCanEverAffectNavigation(false);
	HudBoard->SetCastShadow(false);
	HudBoard->SetReceivesDecals(false);
	// Head-locked (the default): on the camera component, which carries the HMD pose, so the
	// board sits at a fixed place in the view (ahead and below the gaze by Distance/Drop) and
	// follows the head exactly - Setup has already moved the headlight off that component, and
	// this board is added after that, so it stays. World-fixed (-BlVrHudHeadLocked=0): on the
	// camera actor's root (the eye point rig), like the cab panel board.
	USceneComponent* HudParent = State.Camera->GetRootComponent();
	if (HeadLocked)
	{
		if (UCameraComponent* Cam = State.Camera->GetCameraComponent())
		{
			HudParent = Cam;
		}
	}
	HudBoard->SetupAttachment(HudParent);
	HudBoard->SetRelativeLocation(FVector(Distance, 0.f, -Drop));
	HudBoard->SetRelativeRotation(FRotator(-Tilt, 0.f, 0.f));
	HudBoard->SetRelativeScale3D(FVector(1.f, Width, Width * float(kHudTexH) / float(kHudTexW)));
	HudBoard->SetVisibility(false);
	HudBoard->RegisterComponent();
	UE_LOG(LogBveVr, Display, TEXT("vr: instrument HUD board %.0f cm ahead, %.0f cm wide, drop %.0f cm, tilt %.0f deg, %s"),
		Distance, Width, Drop, Tilt,
		HudParent == State.Camera->GetRootComponent() ? TEXT("world-fixed at the eye point") : TEXT("head-locked"));
}

FString HudClock(int32 Sec)
{
	if (Sec < 0)
	{
		return TEXT("--:--:--");
	}
	return FString::Printf(TEXT("%02d:%02d:%02d"), Sec / 3600, (Sec / 60) % 60, Sec % 60);
}

void TickHud(const FBveFeatureState& State)
{
	if (!HudBoard || !HudTarget || BoardMode != EVrBoard::Hud)
	{
		return;
	}
	const double Now = FPlatformTime::Seconds();
	if (Now < HudNextTextAt)
	{
		return;
	}
	HudNextTextAt = Now + 0.1;  // 10 Hz: the numbers change no faster than they can be read
	blf::HudInfo Hud{};
	bool bHave = false;
	if (State.Link && State.Link->Control)
	{
		// seq odd = being rewritten: take the block only when it is whole and unchanged across
		const uint32 Seq1 = State.Link->Control->hud.seq;
		if (Seq1 != 0 && (Seq1 & 1) == 0)
		{
			Hud = State.Link->Control->hud;
			bHave = State.Link->Control->hud.seq == Seq1;
		}
	}
	FString Text;
	if (!bHave || !(Hud.flags & blf::HUD_SPEED))
	{
		Text = TEXT("-- km/h\n速度・位置を取得できません\n(ATSプラグインなし?)");
	}
	else
	{
		Text = FString::Printf(TEXT("%.0f km/h    %s"), Hud.speedKmh, *HudClock(Hud.timeMs / 1000));
		if (Hud.flags & blf::HUD_NEXT_STOP)
		{
			const FString Name = FString(UTF8_TO_TCHAR(Hud.station));
			Text += FString::Printf(TEXT("\n次は %s  あと %.0f m"), *Name, Hud.nextStopDistM);
			if (Hud.flags & blf::HUD_STOP_TIMES)
			{
				Text += FString::Printf(TEXT("\n着 %s  発 %s"), *HudClock(Hud.arrSec), *HudClock(Hud.depSec));
			}
			// the stop position as a mark: how far short of / past the target, once close
			if (Hud.nextStopDistM < 300.f)
			{
				Text += Hud.nextStopDistM >= 0.f
					? FString::Printf(TEXT("\n停止位置まで %.1f m"), Hud.nextStopDistM)
					: FString::Printf(TEXT("\n停止位置を %.1f m 過ぎています"), -Hud.nextStopDistM);
			}
			if (Hud.flags & blf::HUD_AFTER)
			{
				Text += FString::Printf(TEXT("\nその次 %s  着 %s"), UTF8_TO_TCHAR(Hud.afterStation), *HudClock(Hud.afterArrSec));
			}
		}
		else
		{
			Text += TEXT("\n次の停車駅 --");
		}
		if (Hud.flags & blf::HUD_LIMIT)
		{
			Text += FString::Printf(TEXT("\n制限 %.0f km/h"), Hud.speedLimitKmh);
		}
		else
		{
			Text += TEXT("\n制限 --");
		}
		if (Hud.flags & blf::HUD_NEXT_LIMIT)
		{
			Text += FString::Printf(TEXT("  (%.0f m先 %.0f km/h)"), Hud.nextLimitDistM, Hud.nextLimitKmh);
		}
	}
	// Redraw on change, and also twice a second regardless: the first draw can race the
	// font loading, and with a static text ("-- km/h") nothing would ever redraw it.
	static double NextForcedRedrawAt = 0.0;
	if (Text != HudText || Now >= NextForcedRedrawAt)
	{
		HudText = Text;
		NextForcedRedrawAt = Now + 0.5;
		HudTarget->UpdateResource();  // redraws through OnCanvasRenderTargetUpdate
	}
}

// ---- Quest controller driving (phase 2.1, docs/VR.md) ----
// The motion controllers are polled and turned into BVE key presses with SendInput. Three
// things must line up for the OpenXR plug-in to report them, and each was missing at some
// point, so all three are now done explicitly:
//  1. The keys are the EKeys OculusTouch_* ones (OculusTouch_Right_Trigger_Axis and kin).
//     FOpenXRInput::BuildActions (UE 5.8 engine source) builds legacy actions from every
//     EKeys key, but SuggestBindingForKey only binds a key whose name is four tokens,
//     Profile_Hand_Identifier_Component, with a valid profile name. The old
//     MotionController_Right_TriggerAxis names are three tokens and match no profile, so
//     they were never bound and every value stayed at zero on the real machine
//     (2026-12-23) however they were mapped. Config/DefaultInput.ini also maps the
//     OculusTouch_* keys (legacy mappings) for the same reason.
//  2. Config/DefaultEngine.ini names the interaction profiles (Oculus Touch first), so the
//     runtime binds the Quest controllers to those actions.
//  3. The values are read by polling APlayerController::GetInputAnalogKeyState/
//     IsInputKeyDown (the legacy actions inject through the message handler) and through a
//     code-built Enhanced Input mapping context on the same keys; the two are merged,
//     whichever sees a control wins. The OculusTouch_* keys are real EKeys members, so no
//     registration is needed (RegisterControllerKeys is a checked no-op for them).
// Gamepad-style input is
// polled by Slate whether or not this window has the focus (Slate.RequireFocusForGamepadInput
// defaults to false), so BVE keeping the keyboard focus is fine, and the injected keys go to
// the BVE window. If BVE runs as
// administrator and this application does not, Windows blocks the injection (UIPI) - run both
// at the same level. Nothing here runs without -BveVR, and -BlVrController=0 turns it off.
// Default mapping (BVE's default keys; one-handle unless -BlVrOneHandle=0). The triggers are
// the main driving controls (phase 2.2): hold one and the notches keep coming, faster the
// deeper it is pressed and the longer it is held - a handful of notches at once, as asked.
//   right trigger (hold)  Z            power notch up, repeating (analog: depth = speed)
//   left trigger (hold)   Q / .        brake notch up, repeating (one-/two-handle)
//   right stick up/down   Z / A        power notch up / toward neutral, repeating
//   left stick down/up    Q / A        brake notch up / toward neutral (one-handle)
//                         . / ,        brake notch up / down (two-handle, -BlVrOneHandle=0)
//   A (hold)              Enter        horn
//   B (hold)              Space        ATS acknowledgement
//   X / Y                 Up / Down    reverser forward / backward
//   right/left stick click Delete/End  safety-system reset (as the vehicle defines them)
//   left grip             (internal)   board cycle: cab panel -> instrument HUD -> hidden
//   right grip            (internal)   recentre, like F12
// The grips are assignable too: -BlVrKeyLeftGrip= / -BlVrKeyRightGrip= take BoardCycle,
// Recenter, None, or a key name (then that key is tapped). All four triggers (the two index
// triggers and the two grips) appear in the settings window's VR tab.
// Holding a grip while a stick is over repeats at the fastest rate from the start.
// Repeat timing: -BlVrRepeatStart=<sec> (first interval, 0.20), -BlVrRepeatMin=<sec> (fastest,
// 0.045), -BlVrRepeatAccel=<sec> (held time to reach the fastest, 0.9).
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
	// The grips (the other two triggers): an internal action or a key, -BlVrKeyLeftGrip= /
	// -BlVrKeyRightGrip= (BoardCycle / Recenter / None, or a key name as the others).
	enum class EGripAction : int32 { BoardCycle, Recenter, None, Key };
	EGripAction LeftGripAction = EGripAction::BoardCycle;
	EGripAction RightGripAction = EGripAction::Recenter;
	WORD LeftGripVk = 0, RightGripVk = 0;
	bool bParsed = false;
};
FControllerKeys ControllerKeys;
bool bControllerSeen = false;
double NextStickAt[2] = {0.0, 0.0};       // right, left stick: next notch repeat
double StickHeldSince[2] = {0.0, 0.0};
double NextTriggerAt[2] = {0.0, 0.0};     // right (power), left (brake) trigger
double TriggerHeldSince[2] = {0.0, 0.0};
float RepeatStart = 0.20f, RepeatMin = 0.045f, RepeatAccel = 0.9f;  // -BlVrRepeat...= (seconds)
// A, B, X, Y, left grip, right grip, right stick click, left stick click
bool bButtonWasDown[8] = {};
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

void ParseGrip(const TCHAR* Arg, FControllerKeys::EGripAction& Action, WORD& Vk)
{
	FString Value;
	if (!FParse::Value(FCommandLine::Get(), Arg, Value) || Value.IsEmpty())
	{
		return;
	}
	if (Value.Equals(TEXT("BoardCycle"), ESearchCase::IgnoreCase)) { Action = FControllerKeys::EGripAction::BoardCycle; return; }
	if (Value.Equals(TEXT("Recenter"), ESearchCase::IgnoreCase)) { Action = FControllerKeys::EGripAction::Recenter; return; }
	if (Value.Equals(TEXT("None"), ESearchCase::IgnoreCase)) { Action = FControllerKeys::EGripAction::None; return; }
	Vk = ParseVk(Arg, 0);
	Action = Vk ? FControllerKeys::EGripAction::Key : FControllerKeys::EGripAction::None;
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


// Code-built Enhanced Input for the controllers (see the comment above): one action per
// control, mapped from the OculusTouch_* keys, added to the local player's subsystem
// once a player controller exists. No input assets in the project.
struct FControllerInput
{
	bool bTried = false;
	bool bReady = false;
	UInputAction* RightTrigger = nullptr;
	UInputAction* LeftTrigger = nullptr;
	UInputAction* RightStickY = nullptr;
	UInputAction* LeftStickY = nullptr;
	UInputAction* Buttons[8] = {};  // A, B, X, Y, left grip, right grip, right/left stick click
};
FControllerInput ControllerInput;

void RegisterControllerKeys()
{
	// The OculusTouch_* keys are real EKeys members in UE 5.8, so this registers nothing;
	// kept as a checked no-op (and a log line) in case a future engine renames them.
	static const struct { const TCHAR* Name; bool bAxis; } Keys[] = {
		{TEXT("OculusTouch_Right_Trigger_Axis"), true},
		{TEXT("OculusTouch_Left_Trigger_Axis"), true},
		{TEXT("OculusTouch_Right_Thumbstick_Y"), true},
		{TEXT("OculusTouch_Left_Thumbstick_Y"), true},
		{TEXT("OculusTouch_Right_A_Click"), false},
		{TEXT("OculusTouch_Right_B_Click"), false},
		{TEXT("OculusTouch_Left_X_Click"), false},
		{TEXT("OculusTouch_Left_Y_Click"), false},
		{TEXT("OculusTouch_Left_Grip_Click"), false},
		{TEXT("OculusTouch_Right_Grip_Click"), false},
		{TEXT("OculusTouch_Right_Thumbstick_Click"), false},
		{TEXT("OculusTouch_Left_Thumbstick_Click"), false}};
	int32 Registered = 0;
	for (const auto& K : Keys)
	{
		const FKey Key(K.Name);
		if (!EKeys::GetKeyDetails(Key))
		{
			const FKeyDetails::EKeyFlags Flags = K.bAxis
				? static_cast<FKeyDetails::EKeyFlags>(FKeyDetails::Axis1D | FKeyDetails::GamepadKey)
				: FKeyDetails::GamepadKey;
			EKeys::AddKey(FKeyDetails(Key, FText::FromString(K.Name), Flags, TEXT("MotionController")));
			++Registered;
		}
	}
	UE_LOG(LogBveVr, Display, TEXT("vr: controller keys %s (%d of 12 registered here)"),
		Registered ? TEXT("registered with EKeys") : TEXT("already registered"), Registered);
}

void SetupControllerInput(APlayerController* PC)
{
	FControllerInput& CI = ControllerInput;
	if (CI.bTried || !PC)
	{
		return;
	}
	// Say what the OpenXR plug-in was told to bind through (Config/DefaultEngine.ini): if
	// only the Khronos Simple profile is listed here, the ini array lost its "+" prefixes
	// and no trigger/face button can ever be reported (the 2026-12-23 real-machine case).
	{
		static bool bLoggedProfiles = false;
		if (!bLoggedProfiles)
		{
			bLoggedProfiles = true;
			TArray<FString> Profiles;
			GConfig->GetArray(TEXT("/Script/OpenXRInput.OpenXRInputSettings"), TEXT("InteractionProfiles"), Profiles, GEngineIni);
			UE_LOG(LogBveVr, Display, TEXT("vr: OpenXR interaction profiles in config: %s"),
				Profiles.Num() ? *FString::Join(Profiles, TEXT(", ")) : TEXT("(none - plug-in defaults)"));
			FString Mappable;
			GConfig->GetString(TEXT("/Script/OpenXRInput.OpenXRInputSettings"), TEXT("MappableInputConfigForXR"), Mappable, GEngineIni);
			UE_LOG(LogBveVr, Display, TEXT("vr: OpenXR mappable input config for XR: %s"),
				Mappable.IsEmpty() ? TEXT("(none - legacy mappings only)") : *Mappable);
		}
	}
	RegisterControllerKeys();
	ULocalPlayer* LocalPlayer = PC->GetLocalPlayer();
	UEnhancedInputLocalPlayerSubsystem* Subsystem =
		LocalPlayer ? LocalPlayer->GetSubsystem<UEnhancedInputLocalPlayerSubsystem>() : nullptr;
	if (!Subsystem)
	{
		UE_LOG(LogBveVr, Warning, TEXT("vr: no Enhanced Input subsystem (local player %s) - controllers rely on plain key polling"),
			LocalPlayer ? TEXT("present") : TEXT("missing"));
		return;
	}
	UInputMappingContext* Context = NewObject<UInputMappingContext>();
	Context->AddToRoot();
	auto MakeAction = [&](EInputActionValueType Type, const TCHAR* KeyName) {
		UInputAction* Action = NewObject<UInputAction>();
		Action->AddToRoot();
		Action->ValueType = Type;
		Context->MapKey(Action, FKey(KeyName));
		return Action;
	};
	CI.RightTrigger = MakeAction(EInputActionValueType::Axis1D, TEXT("OculusTouch_Right_Trigger_Axis"));
	CI.LeftTrigger = MakeAction(EInputActionValueType::Axis1D, TEXT("OculusTouch_Left_Trigger_Axis"));
	CI.RightStickY = MakeAction(EInputActionValueType::Axis1D, TEXT("OculusTouch_Right_Thumbstick_Y"));
	CI.LeftStickY = MakeAction(EInputActionValueType::Axis1D, TEXT("OculusTouch_Left_Thumbstick_Y"));
	static const TCHAR* ButtonKeys[8] = {
		TEXT("OculusTouch_Right_A_Click"), TEXT("OculusTouch_Right_B_Click"),
		TEXT("OculusTouch_Left_X_Click"), TEXT("OculusTouch_Left_Y_Click"),
		TEXT("OculusTouch_Left_Grip_Click"), TEXT("OculusTouch_Right_Grip_Click"),
		TEXT("OculusTouch_Right_Thumbstick_Click"), TEXT("OculusTouch_Left_Thumbstick_Click")};
	for (int32 I = 0; I < 8; ++I)
	{
		CI.Buttons[I] = MakeAction(EInputActionValueType::Boolean, ButtonKeys[I]);
	}
	Subsystem->AddMappingContext(Context, 100);
	CI.bTried = true;  // only once it worked: a missing subsystem early on is retried in Tick
	CI.bReady = true;
	UE_LOG(LogBveVr, Display, TEXT("vr: controller Enhanced Input context added (player input: %s)"),
		PC->PlayerInput ? *PC->PlayerInput->GetClass()->GetName() : TEXT("(none)"));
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
		ParseGrip(TEXT("-BlVrKeyLeftGrip="), K.LeftGripAction, K.LeftGripVk);
		ParseGrip(TEXT("-BlVrKeyRightGrip="), K.RightGripAction, K.RightGripVk);
		FParse::Value(FCommandLine::Get(), TEXT("-BlVrRepeatStart="), RepeatStart);
		FParse::Value(FCommandLine::Get(), TEXT("-BlVrRepeatMin="), RepeatMin);
		FParse::Value(FCommandLine::Get(), TEXT("-BlVrRepeatAccel="), RepeatAccel);
		RepeatStart = FMath::Clamp(RepeatStart, 0.03f, 1.f);
		RepeatMin = FMath::Clamp(RepeatMin, 0.02f, RepeatStart);
		RepeatAccel = FMath::Clamp(RepeatAccel, 0.1f, 5.f);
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
	// The OculusTouch_* EKeys names: the only form FOpenXRInput::SuggestBindingForKey
	// binds (Profile_Hand_Identifier_Component; see the comment at TickController).
	static const FKey KeyRightThumbstickY(TEXT("OculusTouch_Right_Thumbstick_Y"));
	static const FKey KeyLeftThumbstickY(TEXT("OculusTouch_Left_Thumbstick_Y"));
	static const FKey KeyRightTriggerAxis(TEXT("OculusTouch_Right_Trigger_Axis"));
	static const FKey KeyLeftTriggerAxis(TEXT("OculusTouch_Left_Trigger_Axis"));
	static const FKey KeyRightFace1(TEXT("OculusTouch_Right_A_Click"));
	static const FKey KeyRightFace2(TEXT("OculusTouch_Right_B_Click"));
	static const FKey KeyLeftFace1(TEXT("OculusTouch_Left_X_Click"));
	static const FKey KeyLeftFace2(TEXT("OculusTouch_Left_Y_Click"));
	static const FKey KeyLeftGrip(TEXT("OculusTouch_Left_Grip_Click"));
	static const FKey KeyRightGrip(TEXT("OculusTouch_Right_Grip_Click"));
	static const FKey KeyRightThumbstick(TEXT("OculusTouch_Right_Thumbstick_Click"));
	static const FKey KeyLeftThumbstick(TEXT("OculusTouch_Left_Thumbstick_Click"));
	const float RightY = PC->GetInputAnalogKeyState(KeyRightThumbstickY);
	const float LeftY = PC->GetInputAnalogKeyState(KeyLeftThumbstickY);
	const float TriggerAxis[2] = {
		PC->GetInputAnalogKeyState(KeyRightTriggerAxis),
		PC->GetInputAnalogKeyState(KeyLeftTriggerAxis)};
	bool Buttons[8] = {
		PC->IsInputKeyDown(KeyRightFace1),   // A: horn (hold)
		PC->IsInputKeyDown(KeyRightFace2),   // B: ATS (hold)
		PC->IsInputKeyDown(KeyLeftFace1),    // X: reverser forward
		PC->IsInputKeyDown(KeyLeftFace2),    // Y: reverser backward
		PC->IsInputKeyDown(KeyLeftGrip),
		PC->IsInputKeyDown(KeyRightGrip),
		PC->IsInputKeyDown(KeyRightThumbstick),    // click: reset 1
		PC->IsInputKeyDown(KeyLeftThumbstick)};    // click: reset 2
	// Merge the Enhanced Input reading (the primary source; plain polling above is the
	// fallback): whichever source sees a control wins.
	SetupControllerInput(PC);
	float MergedRightY = RightY, MergedLeftY = LeftY;
	float MergedTrigger[2] = {TriggerAxis[0], TriggerAxis[1]};
	if (ControllerInput.bReady)
	{
		if (UEnhancedPlayerInput* Enhanced = Cast<UEnhancedPlayerInput>(PC->PlayerInput))
		{
			auto Axis = [&](UInputAction* Action) { return Enhanced->GetActionValue(Action).Get<float>(); };
			const float EiRightY = Axis(ControllerInput.RightStickY);
			const float EiLeftY = Axis(ControllerInput.LeftStickY);
			if (FMath::Abs(EiRightY) > FMath::Abs(MergedRightY)) { MergedRightY = EiRightY; }
			if (FMath::Abs(EiLeftY) > FMath::Abs(MergedLeftY)) { MergedLeftY = EiLeftY; }
			MergedTrigger[0] = FMath::Max(MergedTrigger[0], Axis(ControllerInput.RightTrigger));
			MergedTrigger[1] = FMath::Max(MergedTrigger[1], Axis(ControllerInput.LeftTrigger));
			for (int32 I = 0; I < 8; ++I)
			{
				Buttons[I] = Buttons[I] || Enhanced->GetActionValue(ControllerInput.Buttons[I]).Get<bool>();
			}
		}
	}
	// Simple diagnostic (-BlVrControllerDebug=1): the raw OculusTouch_* values once a
	// second, so whether input arrives at all can be judged from the log alone. Off by
	// default; the not-received log below always carries the merged raw values too.
	{
		static int32 ControllerDebug = -1;
		if (ControllerDebug < 0)
		{
			ControllerDebug = 0;
			FParse::Value(FCommandLine::Get(), TEXT("-BlVrControllerDebug="), ControllerDebug);
		}
		static double NextDebugLogAt = 0.0;
		if (ControllerDebug && Now >= NextDebugLogAt)
		{
			NextDebugLogAt = Now + 1.0;
			static const FKey KeyRightGripAxis(TEXT("OculusTouch_Right_Grip_Axis"));
			static const FKey KeyLeftGripAxis(TEXT("OculusTouch_Left_Grip_Axis"));
			UE_LOG(LogBveVr, Display,
				TEXT("vr: controller debug R trig %.2f L trig %.2f R grip %.2f L grip %.2f R stickY %.2f L stickY %.2f A %d B %d X %d Y %d"),
				MergedTrigger[0], MergedTrigger[1],
				PC->GetInputAnalogKeyState(KeyRightGripAxis), PC->GetInputAnalogKeyState(KeyLeftGripAxis),
				MergedRightY, MergedLeftY,
				Buttons[0] ? 1 : 0, Buttons[1] ? 1 : 0, Buttons[2] ? 1 : 0, Buttons[3] ? 1 : 0);
		}
	}
	if (!bControllerSeen &&
		(FMath::Abs(MergedRightY) > 0.1f || FMath::Abs(MergedLeftY) > 0.1f || MergedTrigger[0] > 0.1f || MergedTrigger[1] > 0.1f ||
			Buttons[0] || Buttons[1] || Buttons[2] || Buttons[3] || Buttons[4] || Buttons[5] || Buttons[6] || Buttons[7]))
	{
		bControllerSeen = true;
		UE_LOG(LogBveVr, Display, TEXT("vr: controller input received (right trigger %.2f, left trigger %.2f, right stick Y %.2f, left stick Y %.2f)"),
			MergedTrigger[0], MergedTrigger[1], MergedRightY, MergedLeftY);
	}
	if (!bControllerSeen)
	{
		// Until the first input arrives, say so now and then (and what the raw state is), so a
		// log with no "controller input received" also shows that the polling itself ran. A
		// handful of lines at most: every 15 s, five times.
		static double NextWaitingLogAt = 0.0;
		static int32 WaitingLogsLeft = 5;
		if (WaitingLogsLeft > 0 && Now >= NextWaitingLogAt)
		{
			--WaitingLogsLeft;
			NextWaitingLogAt = Now + 15.0;
			int32 ButtonMask = 0;
			for (int32 I = 0; I < 8; ++I) { if (Buttons[I]) { ButtonMask |= 1 << I; } }
			UE_LOG(LogBveVr, Display, TEXT("vr: controller input not received yet (right trigger %.2f, left trigger %.2f, right stick Y %.2f, left stick Y %.2f, buttons 0x%02x, enhanced input %s, HMD %s connected=%s; is the headset worn, the controllers awake and Link connected?)"),
				MergedTrigger[0], MergedTrigger[1], MergedRightY, MergedLeftY, ButtonMask,
				ControllerInput.bReady ? TEXT("ready") : TEXT("not ready"),
				*UHeadMountedDisplayFunctionLibrary::GetHMDDeviceName().ToString(),
				UHeadMountedDisplayFunctionLibrary::IsHeadMountedDisplayConnected() ? TEXT("yes") : TEXT("no"));
		}
	}
	// The repeat interval while a control is held: starts at RepeatStart, reaches RepeatMin after
	// RepeatAccel seconds held, and is scaled by how far the control is over (Depth 0..1 past the
	// dead zone): fully over is the fastest from the start. Holding a grip forces the fastest.
	const bool bGripBoost = Buttons[4] || Buttons[5];
	auto RepeatInterval = [&](double HeldSince, float Depth) {
		const float Held = float(Now - HeldSince);
		float Interval = FMath::Lerp(RepeatStart, RepeatMin, FMath::Clamp(Held / RepeatAccel, 0.f, 1.f));
		Interval *= FMath::Lerp(1.6f, 0.55f, FMath::Clamp(Depth, 0.f, 1.f));
		return double(bGripBoost ? RepeatMin : FMath::Max(Interval, RepeatMin));
	};
	// Triggers, the main driving controls: hold for notch after notch (right = power, left =
	// brake). One notch at once past the dead zone, then repeats, faster the deeper and longer.
	const WORD TriggerVk[2] = {K.PowerUp, K.BrakeUp};
	for (int32 Side = 0; Side < 2; ++Side)
	{
		const float Axis = MergedTrigger[Side];
		if (Axis < 0.25f)
		{
			NextTriggerAt[Side] = 0.0;
			TriggerHeldSince[Side] = 0.0;
			continue;
		}
		if (TriggerHeldSince[Side] == 0.0)
		{
			TriggerHeldSince[Side] = Now;
		}
		if (Now >= NextTriggerAt[Side])
		{
			TapKey(TriggerVk[Side]);
			NextTriggerAt[Side] = Now + RepeatInterval(TriggerHeldSince[Side], (Axis - 0.25f) / 0.75f);
		}
	}
	// Sticks: the same repeating, both ways (toward neutral included).
	const float StickY[2] = {MergedRightY, MergedLeftY};
	const WORD StickUp[2] = {K.PowerUp, K.BrakeDown};
	const WORD StickDown[2] = {K.PowerDown, K.BrakeUp};
	for (int32 Side = 0; Side < 2; ++Side)
	{
		const float Y = StickY[Side];
		if (FMath::Abs(Y) < 0.55f)
		{
			NextStickAt[Side] = 0.0;
			StickHeldSince[Side] = 0.0;
			continue;
		}
		if (StickHeldSince[Side] == 0.0)
		{
			StickHeldSince[Side] = Now;
		}
		if (Now >= NextStickAt[Side])
		{
			TapKey(Y > 0.f ? StickUp[Side] : StickDown[Side]);
			NextStickAt[Side] = Now + RepeatInterval(StickHeldSince[Side], (FMath::Abs(Y) - 0.55f) / 0.45f);
		}
	}
	// Buttons: A/B hold their key (horn / ATS), X/Y and the stick clicks tap on the press edge.
	if (Buttons[0] != bButtonWasDown[0])
	{
		SendKey(K.Horn, Buttons[0]);
	}
	if (Buttons[1] != bButtonWasDown[1])
	{
		SendKey(K.Ats, Buttons[1]);
	}
	const WORD TapVk[4] = {K.ReverserF, K.ReverserB, K.Reset1, K.Reset2};
	for (int32 I = 0; I < 4; ++I)
	{
		if (Buttons[2 + I] && !bButtonWasDown[2 + I])
		{
			TapKey(TapVk[I]);
		}
	}
	auto GripPressed = [&](FControllerKeys::EGripAction Action, WORD Vk, const TCHAR* Why) {
		switch (Action)
		{
		case FControllerKeys::EGripAction::BoardCycle: TogglePanel(Why); break;
		case FControllerKeys::EGripAction::Recenter: Recenter(Why); break;
		case FControllerKeys::EGripAction::Key: TapKey(Vk); break;
		case FControllerKeys::EGripAction::None: break;
		}
	};
	if (Buttons[4] && !bButtonWasDown[4])
	{
		GripPressed(K.LeftGripAction, K.LeftGripVk, TEXT("left grip"));
	}
	if (Buttons[5] && !bButtonWasDown[5])
	{
		GripPressed(K.RightGripAction, K.RightGripVk, TEXT("right grip"));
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
	SetupHud(State);
	// Register the controller keys and mapping context as early as a player controller
	// exists, before the HMD session settles: the OpenXR actions are built from the declared
	// mappings when the session starts, so the earlier everything is declared, the better.
	// TickController retries until it succeeds.
	if (State.World)
	{
		if (APlayerController* PC = State.World->GetFirstPlayerController())
		{
			SetupControllerInput(PC);
		}
	}
	// The mirror window on the monitor is the operator's side screen: keep the mouse
	// cursor visible over it (the game input mode hides it by default).
	if (State.World)
	{
		if (APlayerController* PC = State.World->GetFirstPlayerController())
		{
			PC->bShowMouseCursor = true;
		}
	}
	{
		// DLSS super resolution in VR (docs/VR.md): BveSettings turns it on from -BlDlss= as usual
		// and the BveDLSS view extension now scales both eyes; say so here so the log shows
		// whether it was asked for. Frame generation stays off in VR (the d3d9 side forces it).
		FString Dlss;
		FParse::Value(FCommandLine::Get(), TEXT("-BlDlss="), Dlss);
		UE_LOG(LogBveVr, Display, TEXT("vr: DLSS super resolution %s (look for 'DLSS ... on' and 'stereo view family' in the log)"),
			Dlss.IsEmpty() || Dlss.Equals(TEXT("off"), ESearchCase::IgnoreCase) ? TEXT("not asked for (-BlDlss= is empty/off)")
				: *FString::Printf(TEXT("asked for ('%s')"), *Dlss));
	}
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
	TickHud(State);
	// Keep the cursor visible over the mirror window even after it takes focus (the game
	// input mode hides it on activation; Setup alone is not enough, and the player
	// controller may not exist yet at Setup time).
	if (State.World)
	{
		if (APlayerController* PC = State.World->GetFirstPlayerController())
		{
			if (!PC->bShowMouseCursor)
			{
				PC->bShowMouseCursor = true;
			}
		}
	}
	// F11: cycle cab panel -> instrument HUD -> hidden (polled like F12; -BlVrPanelKey= changes it).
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
