// VR display: see BveVr.h and docs/VR.md.
#include "BveVr.h"
#include "BveFeatures.h"

#include "Camera/CameraActor.h"
#include "Camera/CameraComponent.h"
#include "Components/SceneComponent.h"
#include "HeadMountedDisplayFunctionLibrary.h"  // XRBase module (UE 5.3+)
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"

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
	UE_LOG(LogBveVr, Display, TEXT("vr: -BveVR given, HMD %s"),
		UHeadMountedDisplayFunctionLibrary::IsHeadMountedDisplayEnabled() ? TEXT("enabled") : TEXT("not up yet (retrying)"));
}

void BveVr::Tick(const FBveFeatureState& State)
{
	if (!Enabled())
	{
		return;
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
	// F12: recentre. Polled, because the keyboard focus is on the BVE window. (F12 is not used by
	// BVE or by BveLightUE's own keys unless the user gave it to a developer key.)
	const bool bDown = (GetAsyncKeyState(VK_F12) & 0x8000) != 0;
	if (bDown && !bRecenterKeyWasDown)
	{
		Recenter(TEXT("F12"));
	}
	bRecenterKeyWasDown = bDown;
}
