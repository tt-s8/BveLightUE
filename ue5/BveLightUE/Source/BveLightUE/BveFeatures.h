// Features developed separately from BveSceneActor.cpp (2026-11-30): clouds and weather, volumetric
// fog and light shafts, rain. Each lives in a .cpp file of its own; BveSceneActor fills
// FBveFeatureState and calls Setup once (at the end of SetupEnvironment) and Tick every frame
// (after ApplyDarkness). State a feature keeps between frames lives in its own .cpp file (there is
// one scene actor).
#pragma once

#include "CoreMinimal.h"

class AActor;
class UWorld;
class ADirectionalLight;
class AExponentialHeightFog;
class ACameraActor;
class USkyLightComponent;
class FBveLink;

struct FBveFeatureState
{
	AActor* Owner = nullptr;               // the scene actor: components can be attached to it
	UWorld* World = nullptr;
	ADirectionalLight* Sun = nullptr;      // the sun (moved and set every frame by BveSceneActor)
	AExponentialHeightFog* Fog = nullptr;  // hidden: the route's fog is a post-process material (M_Bve_Fog)
	ACameraActor* Camera = nullptr;        // follows BVE's camera every frame
	FBveLink* Link = nullptr;              // the live link to BVE (null in a scene file); the VR panel reads it
	USkyLightComponent* SkyLight = nullptr;
	bool bEngineSky = false;               // the engine's sky atmosphere instead of the route's sky dome (-BlUeSky)
	FString Weather;                       // -BlWeather= as given, lower case ("" = not given)
	float DeltaSeconds = 0.f;
	float Enclosed = 0.f;                  // 0 outdoors .. 1 in a tunnel or an underground station (smoothed)
	float SkyOpen = 1.f;                   // share of the sky the camera's place is open to: 0 in a tunnel .. 1 in the open (smoothed)
	float Darkness = 0.f;                  // 0 daylight .. 1 enclosed or night (smoothed)
	float LightLevel = 1.f;                // the route's light: 1 = ordinary daylight
	float DayScale = 1.f;                  // sun by the time of day: share of the day's light left (1 by day)
	float SunHeight = 1.f;                 // share of the sun's full strength (0 below the horizon)
	float SunElevationDeg = 45.f;          // when the sun moves with the clock; else 45
	bool bSunByTime = false;
	FVector SunDirection = FVector(0.f, 0.f, -1.f);  // where the sunlight travels (Unreal world, unit)
	// Written by Setup: the share of the sun the clouds let through (BveSceneActor multiplies the sun with it)
	float WeatherSun = 1.f;
};

// Reapply (settings while BVE runs, BveSettings.cpp): undoes what Setup did and runs Setup again with
// the arguments in force now (the command line is replaced before). Defaults stay as Setup has them.
namespace BveClouds
{
	void Setup(FBveFeatureState& State);
	void Tick(const FBveFeatureState& State);
	void Reapply(FBveFeatureState& State);
}

namespace BveVolumetric
{
	void Setup(FBveFeatureState& State);
	void Tick(const FBveFeatureState& State);
	void Reapply(FBveFeatureState& State);  // also switches the sun's light shafts off first (BvePost::Reapply sets its own again)
}

// What kind of light a local light component is, as a component tag set where the scene actor makes or sets
// up the light (BveSceneLights.cpp, BveSceneEnvironment.cpp). Features read the tag instead of guessing the kind from sizes (radii).
// Untagged local lights are the route's lamps.
namespace BveLightUETag
{
	inline FName HeadBeam() { static const FName N(TEXT("BveHeadBeam")); return N; }    // the head light's beam (both lamps)
	inline FName HeadSpill() { static const FName N(TEXT("BveHeadSpill")); return N; }  // its wide stray light
	inline FName Signal() { static const FName N(TEXT("BveSignal")); return N; }        // a lit lamp of a signal
}

namespace BveRain
{
	void Setup(FBveFeatureState& State);
	void Tick(const FBveFeatureState& State);
	void Reapply(FBveFeatureState& State);
}

// VR display (BveVr.h): not a look feature like the others, but set up and ticked with them.
namespace BveVr
{
	void Setup(FBveFeatureState& State);
	void Tick(const FBveFeatureState& State);
}

namespace BvePost
{
	void Setup(FBveFeatureState& State);
	void Tick(const FBveFeatureState& State);
	void Reapply(FBveFeatureState& State);  // after BveVolumetric::Reapply (both set the sun's light shafts)
}
