// The scene actor's environment (BveSceneActor.h), set up once with the first frame: the look, the sun, the engine's
// sky, the sky light, the fog, the camera, the plugs, the head light, the exposure, the tone curve, the ways of
// drawing light, and the features in files of their own (BveFeatures.h); with the engine sky's colour, the state
// handed to the features, and the optional lens effects.
#include "BveSceneActor.h"
#include "BveSceneActorPrivate.h"

#include "BveFeatures.h"
#include "BveLink.h"

#include "Camera/CameraActor.h"
#include "Camera/CameraComponent.h"
#include "Components/DirectionalLightComponent.h"
#include "Components/ExponentialHeightFogComponent.h"
#include "Components/SkyAtmosphereComponent.h"
#include "Components/SkyLightComponent.h"
#include "Components/SpotLightComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/DirectionalLight.h"
#include "Engine/Engine.h"
#include "Engine/ExponentialHeightFog.h"
#include "Engine/SkyLight.h"
#include "Engine/StaticMesh.h"
#include "Engine/Texture2D.h"
#include "Engine/World.h"
#include "GameFramework/PlayerController.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialParameterCollection.h"
#include "MeshDescription.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshOperations.h"
#include "TextureResource.h"

void ABveSceneActor::SetupEnvironment()
{
	bEnvironmentReady = true;
	UWorld* World = GetWorld();

	// Small light units: the sun of an ordinary day is SunLux, and the exposure is set so that a
	// white surface in that sun ends up just below white.
	float SunLux = 8.f, ExposureEV = 1.2f, SkyIntensity = 0.6f, SunAngle = 1.2f;
	float Toe = 0.3f, Slope = 0.8f;
	SetupLook(SunLux, ExposureEV, SkyIntensity, SunAngle, Toe, Slope);

	SetupSun(World, SunAngle);

	SetupEngineSky(World);

	SetupSkyLight(World, SkyIntensity);

	SetupFog(World);

	Camera = World->SpawnActor<ACameraActor>(FVector::ZeroVector, FRotator::ZeroRotator);
	UCameraComponent* Cam = Camera->GetCameraComponent();
	Cam->SetConstraintAspectRatio(false);  // the projection comes from BVE (FBveViewExtension)

	SetupFogMaterial(Cam);

	SetupPlugs();

	SetupHeadlight(Cam);

	FPostProcessSettings& PP = Cam->PostProcessSettings;
	SetupExposure(PP, ExposureEV);
	SetupToneCurve(PP, Toe, Slope);
	SetupLightingMethods(PP);
	Cam->PostProcessBlendWeight = 1.f;

	ViewExtension = FSceneViewExtensions::NewExtension<FBveViewExtension>();
	if (APlayerController* PC = World->GetFirstPlayerController())
	{
		PC->SetViewTarget(Camera);
	}

	SetupFeatures();
}

// The look and the arguments that set the light, the fog and the exposure up; the light units, the exposure curve
// and the look's parameter collection. What the later parts of SetupEnvironment take from it comes back in the
// arguments.
void ABveSceneActor::SetupLook(float& SunLux, float& ExposureEV, float& SkyIntensity, float& SunAngle, float& Toe, float& Slope)
{
	// Two looks ([UE] Look in bvelightue.ini). "bve": the game's own brightness everywhere, with
	// shadows added. "real" (the default): closer to a photograph - less of the game's flat
	// ambient light and more light bounced by the engine, darker shade and tunnels, a camera that
	// opens up further in the dark, the engine's film curve, bloom and a slight vignette.
	bRealLook = RealLookArg();
	if (bRealLook)
	{
		AmbientScale = 0.55f;
		// 1.5 with the sun's bounce at 12 (SunBounce): the two are tuned together, so that shade and the
		// whole scene come out about as bright as in the game (with 0.55 and next to no bounce: clearly darker)
		SkyIntensity = 1.5f;  // (1.0 before the dome became about 1.8 times brighter in scene values, 2026-11-29)
		if (!bKeepSky)
		{
			// The engine's sky is light, not a picture: the sky light is what the atmosphere gives, no more
			// (2026-12-02, docs/LIGHTING_REDESIGN.md 4.2; with SkyLum 5 below it was 7.5 times that - shade as bright
			// as in the game, but after sunset the whole outdoors three stops too bright against every lamp).
			SkyIntensity = 1.f;
		}
		ExposureEV = 0.9f;
		// Underground it is dark: the camera does not open up (it even closes a little, which also
		// takes down the game's flat ambient light), and little of the game's sun gets in. What is
		// seen in a tunnel is mostly what the head light reaches.
		AdaptEV = -0.5f;
		RouteLightGain = 0.3f;  // the route's lamps (tunnel lamps lit a white tunnel as bright as day)
		FillOutside = 0.f;
		FillInside = 0.15f;
		SunAngle = 1.0f;  // the real sun is 0.53 degrees; a little more, so that shadows visibly soften away from what casts them
		// The engine's own film curve (FilmToe 0.55, FilmSlope 0.88, its defaults): the user chose the
		// standard Unreal look over the softer curve tuned before (0.4 / 0.85), 2026-12-01.
		Toe = 0.55f;
		Slope = 0.88f;
		// The sun's bounce at its plain strength (it was 12: bounced light looked as good as absent,
		// but that was a mistaken test - with the sky light at 0 the bounce is as the calculation
		// says, 2026-11-30), and the light no longer switches in tunnels (bLightFollowsEnclosure).
		SunBounce = bKeepSky ? 1.25f : 1.f;  // (with the engine's sky: the bounce as it is, docs/LIGHTING_REDESIGN.md 4.2)
		bLightFollowsEnclosure = false;
		// stage 2: daylight at its own scale, exposure by what the camera sees (BveSceneActor.h). 256 times
		// the lamps' scale since 2026-12-01 (32 before): the real ratio is some hundreds, and with the route's
		// boards two-sided for ray tracing (BveTwoSidedRt.h) tunnels and stations stay as bright at 512 as at 1.
		DayGain = 256.f;
		bMetered = true;
		// No ambient floor (2026-12-01, the user: the dark made by the engine's sky light, Lumen and the lamps, not
		// by light the engine does not have). Tunnels without lamps are lit by the head light alone and the
		// camera opens further for them (the curve's node at -11); stations get more contrast. -BlFloor=1: as before.
		FloorGain = 0.f;
	}
	else
	{
		AdaptEV = 0.3f;  // the fill light already brings the game's brightness into tunnels
	}
	UE_LOG(LogBve, Display, TEXT("look: %s"), bRealLook ? TEXT("real") : TEXT("bve"));
	FParse::Value(FCommandLine::Get(), TEXT("-BlSun="), SunLux);
	FParse::Value(FCommandLine::Get(), TEXT("-BlExposure="), ExposureEV);
	FParse::Value(FCommandLine::Get(), TEXT("-BlSky="), SkyIntensity);
	FParse::Value(FCommandLine::Get(), TEXT("-BlSunAngle="), SunAngle);
	FParse::Value(FCommandLine::Get(), TEXT("-BlAdapt="), AdaptEV);
	FParse::Value(FCommandLine::Get(), TEXT("-BlSunShare="), SunShareScale);
	FParse::Value(FCommandLine::Get(), TEXT("-BlParkAfter="), ParkAfterFrames);
	FParse::Value(FCommandLine::Get(), TEXT("-BlAmbient="), AmbientScale);
	FParse::Value(FCommandLine::Get(), TEXT("-BlFloor="), FloorGain);
	FParse::Value(FCommandLine::Get(), TEXT("-BlFogMode="), FogModeArg);
	FParse::Value(FCommandLine::Get(), TEXT("-BlFogDarkAt="), FogDarkAt);
	FParse::Value(FCommandLine::Get(), TEXT("-BlFogThick="), FogThickArg);
	{
		int32 FogSkyOpen = bFogSkyOpen ? 1 : 0;
		FParse::Value(FCommandLine::Get(), TEXT("-BlFogSkyOpen="), FogSkyOpen);
		bFogSkyOpen = FogSkyOpen != 0;
	}
	FloorGain = FMath::Max(FloorGain, 0.f);
	FParse::Value(FCommandLine::Get(), TEXT("-BlHeadlight="), HeadlightCd);
	FParse::Value(FCommandLine::Get(), TEXT("-BlHighBeam="), HighBeam.Candela);
	LowBeam.Candela = HeadlightCd;
	FParse::Value(FCommandLine::Get(), TEXT("-BlFogGain="), FogGain);
	FParse::Value(FCommandLine::Get(), TEXT("-BlLights="), RouteLightGain);
	FParse::Value(FCommandLine::Get(), TEXT("-BlLampGain="), LampGain);
	FParse::Value(FCommandLine::Get(), TEXT("-BlLampBarnDeg="), LampBarnDeg);
	FParse::Value(FCommandLine::Get(), TEXT("-BlLampBarnCm="), LampBarnCm);
	FParse::Value(FCommandLine::Get(), TEXT("-BlPaintedMinCm="), PaintedMinCm);
	FParse::Value(FCommandLine::Get(), TEXT("-BlPaintedGain="), PaintedGain);
	PaintedMinCm = FMath::Clamp(PaintedMinCm, 0.f, 200.f);
	LampBarnDeg = FMath::Clamp(LampBarnDeg, 0.f, 90.f);
	LampBarnCm = FMath::Clamp(LampBarnCm, 0.f, 200.f);
	FParse::Value(FCommandLine::Get(), TEXT("-BlSignalGain="), SignalGain);
	FParse::Value(FCommandLine::Get(), TEXT("-BlPaintedGlow="), PaintedGlow);
	{
		// The route's fog (BveSceneActor.h bFog): drawn in the game's look, not in the real look unless asked for
		// ([UE] RouteFog = 1, -BlRouteFog=1). -BlNoFog: never.
		int32 RouteFog = -1;
		FParse::Value(FCommandLine::Get(), TEXT("-BlRouteFog="), RouteFog);
		bFog = !FParse::Param(FCommandLine::Get(), TEXT("BlNoFog")) && (RouteFog >= 0 ? RouteFog != 0 : !bRealLook);
		UE_LOG(LogBve, Display, TEXT("fog: the route's fog is %s"), bFog ? TEXT("drawn") : TEXT("not drawn"));
	}
	FParse::Value(FCommandLine::Get(), TEXT("-BlFogScale="), FogScale);
	FogScale = FMath::Clamp(FogScale, 0.05f, 4.f);
	ParseUnits();
	SunLuxBase = SunLux * Units;  // (the ambient floor follows it, BveSceneActor.h Units)
	{
		FParse::Value(FCommandLine::Get(), TEXT("-BlDayGain="), DayGain);
		DayGain = FMath::Clamp(DayGain, 1.f, 1024.f);
		int32 Meter = bMetered ? 1 : 0;
		FParse::Value(FCommandLine::Get(), TEXT("-BlMeter="), Meter);
		bMetered = Meter != 0;
		FParse::Value(FCommandLine::Get(), TEXT("-BlNightStops="), NightStops);
		FParse::Value(FCommandLine::Get(), TEXT("-BlOpenSec="), OpenSeconds);
		FParse::Value(FCommandLine::Get(), TEXT("-BlCloseSec="), CloseSeconds);
		BuildExposureCurve();
		const float DayStops = -FMath::Log2(DayGain);
		ExposureStops = DayStops;  // starts as for daylight; in the dark it opens within a second
		InvExposure = DayGain * Units;
		LookParams = LoadObject<UMaterialParameterCollection>(nullptr, TEXT("/Game/BVE/Materials/MPC_Bve.MPC_Bve"));
		if (!LookParams)
		{
			UE_LOG(LogBve, Warning, TEXT("MPC_Bve is missing (an older package?): surfaces drawn without lighting keep one brightness"));
		}
	}
}

// The sun, and the fill sun of the game's look (BveSceneActor.h FillSun).
void ABveSceneActor::SetupSun(UWorld* World, float SunAngle)
{
	Sun = World->SpawnActor<ADirectionalLight>();
	UDirectionalLightComponent* SunComp = Cast<UDirectionalLightComponent>(Sun->GetLightComponent());
	SunComp->SetMobility(EComponentMobility::Movable);
	SunComp->SetIntensity(SunLuxBase);
	SunComp->SetAtmosphereSunLight(!bKeepSky);
	// a sun somewhat larger than the real one: shadows get visibly softer away from what casts them
	SunComp->SetLightSourceAngle(SunAngle);
	FParse::Value(FCommandLine::Get(), TEXT("-BlSunBounce="), SunBounce);
	{
		int32 Switch = bLightFollowsEnclosure ? 1 : 0;
		FParse::Value(FCommandLine::Get(), TEXT("-BlLightSwitch="), Switch);
		bLightFollowsEnclosure = Switch != 0;
	}
	SunComp->SetIndirectLightingIntensity(SunBounce);
	FParse::Value(FCommandLine::Get(), TEXT("-BlFillOut="), FillOutside);
	FParse::Value(FCommandLine::Get(), TEXT("-BlFillIn="), FillInside);
	FillOutside = FMath::Clamp(FillOutside, 0.f, 0.9f);
	// (the share inside enclosed places only counts where the light follows the enclosure - the game look; in the
	// real look that left a light of strength 0 that was set up again every frame)
	if (FillOutside > 0.f || (FillInside > 0.f && bLightFollowsEnclosure))
	{
		FillSun = World->SpawnActor<ADirectionalLight>();
		UDirectionalLightComponent* FillComp = Cast<UDirectionalLightComponent>(FillSun->GetLightComponent());
		FillComp->SetMobility(EComponentMobility::Movable);
		FillComp->SetCastShadows(false);
		// no highlights from it: seen at a flat angle (the track bed ahead) they lay a grey veil
		// over dark textures, which the game's lighting does not have
		FillComp->SetSpecularScale(0.f);
		FillComp->SetAtmosphereSunLight(false);
		FillComp->SetIntensity(0.f);
	}
}

// The engine's sky (-BlUeSky): the atmosphere, the sphere that draws it, the moon.
void ABveSceneActor::SetupEngineSky(UWorld* World)
{
	if (!bKeepSky)
	{
		// The engine's own sky. With BVE's sky dome it is left out: its haze is not shadowed (it
		// glows blue in tunnels), and the route's fog already does that job.
		AActor* Atmosphere = World->SpawnActor<AActor>();
		USkyAtmosphereComponent* AtmosphereComp = NewObject<USkyAtmosphereComponent>(Atmosphere);
		Atmosphere->SetRootComponent(AtmosphereComp);
		// The sky of the atmosphere, exposed like the ground, is a dull dark blue (a quarter as bright
		// as sunlit white, which is what it is; a photograph is usually exposed for more sky).
		// 1 in the real look since 2026-12-02 (docs/LIGHTING_REDESIGN.md 4.2): the sky as bright as the atmosphere
		// makes it. (5 before, and still in the bve look: about as bright as a typical sky picture of a route - a
		// look, paid for after sunset, when the sky is all the light there is.)
		float SkyLum = bRealLook ? 1.f : 5.f;
		FParse::Value(FCommandLine::Get(), TEXT("-BlSkyLum="), SkyLum);
		AtmosphereComp->SetSkyLuminanceFactor(FLinearColor(SkyLum, SkyLum, SkyLum));
		// The engine's haze between the camera and the route's objects (aerial perspective) starts beyond
		// what the game draws: within it the route's own fog is the haze (M_Bve_Fog), and the engine's is
		// lit by the sun everywhere, shadows or not - its froxels are kilometres deep, so the sun's shadows
		// on the air (tried) do not reach it. In a tunnel it was the only daylight left: the far end of
		// every tunnel glowed blue. In the open it made no difference to be seen. The sky is not affected.
		float AerialStartKm = 3.f;
		FParse::Value(FCommandLine::Get(), TEXT("-BlAerialStartKm="), AerialStartKm);
		AtmosphereComp->SetAerialPerspectiveStartDepth(FMath::Max(AerialStartKm, 0.1f));
		// for trying out the band under the horizon between the route's objects (2026-12-02): the planet's ground
		// colour (0-255, the engine's default is about 102) and the factor on sky and haze together
		{
			int32 Albedo = -1;
			FParse::Value(FCommandLine::Get(), TEXT("-BlGroundAlbedo="), Albedo);
			if (Albedo >= 0)
			{
				const uint8 A = (uint8)FMath::Clamp(Albedo, 0, 255);
				AtmosphereComp->SetGroundAlbedo(FColor(A, A, A));
			}
			float ApLum = -1.f;
			FParse::Value(FCommandLine::Get(), TEXT("-BlApLum="), ApLum);
			if (ApLum > 0.f)
			{
				AtmosphereComp->SetSkyAndAerialPerspectiveLuminanceFactor(FLinearColor(ApLum, ApLum, ApLum));
			}
		}
		AtmosphereComp->RegisterComponent();
		GBveAtmosphere = AtmosphereComp;
		// The sky itself from a sphere with the atmosphere's colours (BveSceneActor.h SkySphere): below the
		// horizon it shows the sky just above it, as BVE's dome does, not the planet's dark ground.
		{
			int32 Sphere = 1;
			FParse::Value(FCommandLine::Get(), TEXT("-BlSkySphere="), Sphere);
			UStaticMesh* Mesh = Sphere ? LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Sphere.Sphere")) : nullptr;
			UMaterialInterface* Mat = Sphere ? LoadObject<UMaterialInterface>(nullptr, TEXT("/Game/BVE/Materials/M_Bve_EngineSky.M_Bve_EngineSky")) : nullptr;
			if (Mesh && Mat)
			{
				SkySphere = NewObject<UStaticMeshComponent>(Atmosphere);
				SkySphere->SetMobility(EComponentMobility::Movable);
				SkySphere->SetStaticMesh(Mesh);
				SkySphere->SetMaterial(0, Mat);
				SkySphere->SetWorldScale3D(FVector(100000.f));  // 100 km across (the basic sphere is 1 m): beyond everything the route draws
				SkySphere->SetCastShadow(false);
				SkySphere->SetAffectDistanceFieldLighting(false);
				SkySphere->bAffectDynamicIndirectLighting = false;
				SkySphere->SetCollisionEnabled(ECollisionEnabled::NoCollision);
				SkySphere->SetupAttachment(AtmosphereComp);
				SkySphere->SetUsingAbsoluteLocation(true);
				SkySphere->SetUsingAbsoluteScale(true);
				SkySphere->RegisterComponent();
				UE_LOG(LogBve, Display, TEXT("engine sky: drawn by a sphere (sky below the horizon too)"));
			}
			else if (Sphere)
			{
				UE_LOG(LogBve, Warning, TEXT("engine sky: M_Bve_EngineSky or the sphere is missing, the atmosphere draws the sky"));
			}
		}
		// clouds and weather: BveClouds.cpp (called with the other features at the end of SetupEnvironment)
		FParse::Value(FCommandLine::Get(), TEXT("-BlMoon="), MoonLux);
		if (MoonLux > 0.f)
		{
			Moon = World->SpawnActor<ADirectionalLight>();
			UDirectionalLightComponent* MoonComp = Cast<UDirectionalLightComponent>(Moon->GetLightComponent());
			MoonComp->SetMobility(EComponentMobility::Movable);
			MoonComp->SetIntensity(0.f);
			MoonComp->SetLightColor(FLinearColor(0.62f, 0.76f, 1.f));
			MoonComp->SetAtmosphereSunLight(true);
			MoonComp->SetAtmosphereSunLightIndex(1);
			MoonComp->SetLightSourceAngle(1.5f);
			MoonComp->SetVisibility(false);
		}
	}
}

void ABveSceneActor::SetupSkyLight(UWorld* World, float SkyIntensity)
{
	// The sky light captures what is in the sky every frame: BVE's sky dome when it is shown
	// (the colour of the route's sky becomes the colour of the shade), else the atmosphere.
	ASkyLight* SkyLight = World->SpawnActor<ASkyLight>();
	USkyLightComponent* SkyComp = SkyLight->GetLightComponent();
	SkyComp->SetMobility(EComponentMobility::Movable);
	SkyComp->SetRealTimeCapture(true);
	SkyComp->SetIntensity(SkyIntensity);
	SkyOutside = SkyIntensity;
	SkyLightComp = SkyComp;
	FParse::Value(FCommandLine::Get(), TEXT("-BlSkyNeutral="), SkyNeutral);
	FParse::Value(FCommandLine::Get(), TEXT("-BlSkyInside="), SkyInside);
	UpdateSkyLightColor();
}

// The engine's fog (hidden: the route's fog is the post-process material, SetupFogMaterial, unless -BlExpFog).
void ABveSceneActor::SetupFog(UWorld* World)
{
	bExpFog = FParse::Param(FCommandLine::Get(), TEXT("BlExpFog"));
	FParse::Value(FCommandLine::Get(), TEXT("-BlFogK="), FogDisplayScale);
	if (!(FMath::IsFinite(FogDisplayScale) && FogDisplayScale > 0.f))
	{
		UE_LOG(LogBve, Warning, TEXT("-BlFogK=%g is not a scale (above 0): 1 is used"), FogDisplayScale);
		FogDisplayScale = 1.f;
	}
	Fog = World->SpawnActor<AExponentialHeightFog>();
	{
		UExponentialHeightFogComponent* FogComp = Fog->GetComponent();
		FogComp->SetMobility(EComponentMobility::Movable);
		FogComp->SetFogHeightFalloff(0.001f);                 // the same at every height, like the game's fog
		FogComp->SetFogCutoffDistance(2.0e6f);                // not on the sky dome (it is 30 km away)
		FogComp->SetFogMaxOpacity(1.f);
		FogComp->SetDirectionalInscatteringColor(FLinearColor::Black);
		FogComp->SetVisibility(false);
	}
}

// The route's fog as a post-process material on the camera (M_Bve_Fog, UpdateFogMaterial).
void ABveSceneActor::SetupFogMaterial(UCameraComponent* Cam)
{
	if (!bExpFog)
	{
		if (UMaterialInterface* FogParent = LoadObject<UMaterialInterface>(nullptr, TEXT("/Game/BVE/Materials/M_Bve_Fog.M_Bve_Fog")))
		{
			FogMaterial = UMaterialInstanceDynamic::Create(FogParent, this);
			// off until the route's fog is known: a cut-off at 0 passes every pixel on as it is (a negative value is
			// the dome material's sign and would send the whole picture through the dome's colour conversion)
			FogMaterial->SetScalarParameterValue(TEXT("FogCut"), 0.f);
			// weight 0: no pass at all until it draws something (UpdateFogMaterial sets the weight)
			Cam->PostProcessSettings.WeightedBlendables.Array.Add(FWeightedBlendable(0.f, FogMaterial));
		}
		else
		{
			UE_LOG(LogBve, Warning, TEXT("M_Bve_Fog is missing: using the engine's fog"));
			bExpFog = true;
		}
	}
}

void ABveSceneActor::SetupPlugs()
{
	// The plugs for the two open ends of what the game draws (PlacePlugs, BveSceneActor.h).
	{
		int32 Plugs = 1;
		FParse::Value(FCommandLine::Get(), TEXT("-BlPlug="), Plugs);
		bPlugs = Plugs != 0 && DayGain > 1.f;
		UMaterialInterface* PlugParent = bPlugs ? LoadObject<UMaterialInterface>(nullptr, TEXT("/Game/BVE/Materials/M_Bve_Unlit_Opaque_2S.M_Bve_Unlit_Opaque_2S")) : nullptr;
		if (PlugParent)
		{
			// a square metre across the x axis
			FMeshDescription MD;
			FStaticMeshAttributes Attr(MD);
			Attr.Register();
			TVertexAttributesRef<FVector3f> Positions = Attr.GetVertexPositions();
			TVertexInstanceAttributesRef<FVector2f> UVs = Attr.GetVertexInstanceUVs();
			const FPolygonGroupID Group = MD.CreatePolygonGroup();
			Attr.GetPolygonGroupMaterialSlotNames()[Group] = TEXT("M0");
			const FVector3f Corner[4] = {FVector3f(0.f, -50.f, -50.f), FVector3f(0.f, 50.f, -50.f), FVector3f(0.f, 50.f, 50.f), FVector3f(0.f, -50.f, 50.f)};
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
					UVs.Set(I[K], 0, FVector2f(0.f, 0.f));
				}
				MD.CreateTriangle(Group, {I[0], I[1], I[2]});
			}
			FStaticMeshOperations::ComputeTriangleTangentsAndNormals(MD);
			FStaticMeshOperations::ComputeTangentsAndNormals(MD, EComputeNTBsFlags::Normals | EComputeNTBsFlags::Tangents);
			PlugMesh = NewObject<UStaticMesh>(this, NAME_None, RF_Transient);
			FStaticMaterial Slot(nullptr, TEXT("M0"));
			Slot.UVChannelData = FMeshUVChannelInfo(1.f);
			PlugMesh->GetStaticMaterials().Add(Slot);
			UStaticMesh::FBuildMeshDescriptionsParams Params;
			Params.bFastBuild = true;
			Params.bMarkPackageDirty = false;
			Params.bCommitMeshDescription = false;
			Params.bBuildSimpleCollision = false;
			PlugMesh->BuildFromMeshDescriptions({&MD}, Params);
			UMaterialInstanceDynamic* Black = UMaterialInstanceDynamic::Create(PlugParent, this);
			Black->SetVectorParameterValue(TEXT("Tint"), FLinearColor(0.f, 0.f, 0.f, 1.f));
			auto MakePlug = [&]() -> UStaticMeshComponent*
			{
				UStaticMeshComponent* C = NewObject<UStaticMeshComponent>(this);
				C->SetMobility(EComponentMobility::Movable);
				C->SetStaticMesh(PlugMesh);
				C->SetMaterial(0, Black);
				C->SetCollisionEnabled(ECollisionEnabled::NoCollision);
				C->SetCanEverAffectNavigation(false);
				C->SetCastShadow(false);
				// not drawn, no shadow - but in the way of bounced light and the light of the sky
				C->SetHiddenInGame(true);
				C->bAffectIndirectLightingWhileHidden = true;
				C->SetupAttachment(RootComponent);
				C->SetWorldTransform(FTransform(FQuat::Identity, FVector(0.0, 0.0, -1.0e7), FVector(1.0e-3)));
				C->RegisterComponent();
				return C;
			};
			PlugAhead = MakePlug();
			PlugBehind = MakePlug();
		}
		else
		{
			bPlugs = false;
		}
	}
}

void ABveSceneActor::SetupHeadlight(UCameraComponent* Cam)
{
	// Head light of the own train: rides with the camera, a little ahead of and below the driver's
	// eye. It is what one sees by in tunnels and at night.
	if (HeadlightCd > 0.f)
	{
		Headlight = NewObject<USpotLightComponent>(Camera);
		Headlight->SetMobility(EComponentMobility::Movable);
		Headlight->SetupAttachment(Cam);
		Headlight->ComponentTags.AddUnique(BveLightUETag::HeadBeam());  // (copied to the second lamp by DuplicateObject)
		float HeadFwd = 260.f, HeadDown = 120.f;  // cm from the eye
		FParse::Value(FCommandLine::Get(), TEXT("-BlHeadFwd="), HeadFwd);
		FParse::Value(FCommandLine::Get(), TEXT("-BlHeadDown="), HeadDown);
		Headlight->SetRelativeLocation(FVector(HeadFwd, 0.f, -HeadDown));
		Headlight->SetRelativeRotation(FRotator(LowBeam.PitchDeg, 0.f, 0.f));
		Headlight->SetIntensityUnits(ELightUnits::Candelas);
		Headlight->SetIntensity(LowBeam.Candela * Units);
		Headlight->SetLightColor(FLinearColor(1.f, 0.93f, 0.80f));
		Headlight->SetAttenuationRadius(35000.f);  // 350 m: the high beam is meant to show what is far ahead
		Headlight->SetInnerConeAngle(LowBeam.InnerDeg);
		Headlight->SetOuterConeAngle(LowBeam.OuterDeg);
		Headlight->SetSourceRadius(8.f);
		Headlight->SetCastShadows(!FParse::Param(FCommandLine::Get(), TEXT("BlHeadNoShadow")));
		// the second lamp (BveSceneActor.h LowBeam): -BlHeadSep=0 keeps one round cone as before
		FParse::Value(FCommandLine::Get(), TEXT("-BlHeadSep="), HeadSepCm);
		FParse::Value(FCommandLine::Get(), TEXT("-BlHeadShare="), HeadLampShare);
		FParse::Value(FCommandLine::Get(), TEXT("-BlLowToe="), LowBeam.ToeDeg);
		FParse::Value(FCommandLine::Get(), TEXT("-BlHighToe="), HighBeam.ToeDeg);
		if (HeadSepCm > 0.f)
		{
			HeadlightRight = DuplicateObject<USpotLightComponent>(Headlight, Camera);
			HeadlightRight->SetupAttachment(Cam);
			HeadlightRight->SetRelativeLocation(FVector(HeadFwd, HeadSepCm * 0.5f, -HeadDown));
			Headlight->SetRelativeLocation(FVector(HeadFwd, -HeadSepCm * 0.5f, -HeadDown));
			HeadlightRight->RegisterComponent();
		}
		else
		{
			HeadLampShare = 1.f;
			LowBeam = {LowBeam.Candela, LowBeam.PitchDeg, 3.f, 11.f, 0.f};
			HighBeam = {HighBeam.Candela, HighBeam.PitchDeg, 2.5f, 7.f, 0.f};
		}
		Headlight->RegisterComponent();
		// The lamp's stray light: a wide, weak cone without shadows. In footage from real cabs the
		// pillars and walls right beside the train show warm patches although the beam itself is
		// narrow and aimed at the track.
		FParse::Value(FCommandLine::Get(), TEXT("-BlHeadSpill="), HeadSpillShare);
		if (HeadSpillShare > 0.f)
		{
			HeadSpill = NewObject<USpotLightComponent>(Camera);
			HeadSpill->SetMobility(EComponentMobility::Movable);
			HeadSpill->SetupAttachment(Cam);
			HeadSpill->ComponentTags.AddUnique(BveLightUETag::HeadSpill());
			HeadSpill->SetRelativeLocation(FVector(HeadFwd, 0.f, -HeadDown));
			HeadSpill->SetRelativeRotation(FRotator(-4.f, 0.f, 0.f));
			HeadSpill->SetIntensityUnits(ELightUnits::Candelas);
			HeadSpill->SetIntensity(0.f);
			HeadSpill->SetLightColor(FLinearColor(1.f, 0.93f, 0.80f));
			HeadSpill->SetAttenuationRadius(6000.f);
			HeadSpill->SetInnerConeAngle(0.f);
			HeadSpill->SetOuterConeAngle(38.f);
			HeadSpill->SetSourceRadius(8.f);
			HeadSpill->SetCastShadows(false);
			HeadSpill->RegisterComponent();
		}
	}
}

void ABveSceneActor::SetupExposure(FPostProcessSettings& PP, float ExposureEV)
{
	// Exposure. The real look: the engine's own automatic exposure with the scene actor's law as its compensation
	// curve (BuildEngineExposure, 2026-12-02). The bve look: fixed in daylight; in the dark (tunnels, night) it
	// opens up by at most AdaptEV stops (ApplyDarkness). (The engine's histogram metering cost over 10 ms a
	// frame here when it was tried in 2026-11; the basic metering is what is used.)
	FParse::Value(FCommandLine::Get(), TEXT("-BlAe="), AeMode);        // 0 = never meter, 1 = basic, 2 = histogram
	if (AeMode == 0)
	{
		// the engine's manual exposure applies the compensation curve's table as well: the engine's own
		// exposure (BuildEngineExposure) would put the law on top of a fixed exposure
		bEngineAe = false;
	}
	FParse::Value(FCommandLine::Get(), TEXT("-BlAeFix="), AeFixEV);
	FParse::Value(FCommandLine::Get(), TEXT("-BlAeShift="), AeShift);
	FParse::Value(FCommandLine::Get(), TEXT("-BlAeUp="), AeUp);
	FParse::Value(FCommandLine::Get(), TEXT("-BlAeDown="), AeDown);
	FParse::Value(FCommandLine::Get(), TEXT("-BlAeSpeedUp="), AeSpeedUp);
	FParse::Value(FCommandLine::Get(), TEXT("-BlNightEV="), NightEV);
	FParse::Value(FCommandLine::Get(), TEXT("-BlHeadDayEV="), HeadDayEV);
	FParse::Value(FCommandLine::Get(), TEXT("-BlTunnelFog="), TunnelFogDisplay);
	PP.bOverride_AutoExposureMethod = true;
	PP.AutoExposureMethod = AeMode == 2 ? AEM_Histogram : AeMode == 1 ? AEM_Basic : AEM_Manual;
	PP.bOverride_AutoExposureMinBrightness = true;
	ParseUnits();
	PP.bOverride_AutoExposureMaxBrightness = true;
	// (min, max, bias and the speeds: below, for the engine's own exposure or for the scene actor's own exposure)
	// Metering looks at the middle of the picture, a little above the centre: where the line ahead
	// is in almost every cab. The rest is behind BVE's cab panel in the end, and it holds things
	// nobody sees that are bright in a tunnel - the track right in front of the train in the head
	// light, a platform wall beside the cab: the exposure closed down for them and the tunnel
	// ahead went black.
	// (Not lower than this: the head light's own light on the track would be metered, and the
	// exposure would close down whenever the lamp is switched on.)
	// (Wider since 2026-11-30, 0.22 x 0.16 before: at the end of a platform the narrow window saw only the
	// dark tunnel ahead, the camera opened all the way and the lamp-lit walls beside came out much brighter
	// than in the game.)
	float MeterX = 0.5f, MeterY = 0.20f, MeterW = 0.30f, MeterH = 0.22f;  // centre and size, as shares of the picture
	FParse::Value(FCommandLine::Get(), TEXT("-BlMeterY="), MeterY);
	FParse::Value(FCommandLine::Get(), TEXT("-BlMeterW="), MeterW);
	FParse::Value(FCommandLine::Get(), TEXT("-BlMeterH="), MeterH);
	if (AeMode > 0 && MeterW > 0.f && MeterH > 0.f)
	{
		const int32 N = 64;
		MeterMask = UTexture2D::CreateTransient(N, N, PF_B8G8R8A8);
		MeterMask->SRGB = false;
		MeterMask->NeverStream = true;
		FByteBulkData& Bulk = MeterMask->GetPlatformData()->Mips[0].BulkData;
		uint8* Px = (uint8*)Bulk.Lock(LOCK_READ_WRITE);
		for (int32 Y = 0; Y < N; ++Y)
		{
			for (int32 X = 0; X < N; ++X)
			{
				const float DX = ((X + 0.5f) / N - MeterX) / MeterW, DY = ((Y + 0.5f) / N - MeterY) / MeterH;
				const uint8 W = (uint8)(255.f * FMath::Exp(-(DX * DX + DY * DY)));
				uint8* P = Px + (Y * N + X) * 4;
				P[0] = P[1] = P[2] = W;
				P[3] = 255;
			}
		}
		Bulk.Unlock();
		MeterMask->UpdateResource();
		PP.bOverride_AutoExposureMeterMask = true;
		PP.AutoExposureMeterMask = MeterMask;
	}
	if (MeterLowPercent >= 0.f && MeterHighPercent >= MeterLowPercent)
	{
		PP.bOverride_AutoExposureLowPercent = true;
		PP.AutoExposureLowPercent = FMath::Clamp(MeterLowPercent, 0.f, 100.f);
		PP.bOverride_AutoExposureHighPercent = true;
		PP.AutoExposureHighPercent = FMath::Clamp(MeterHighPercent, 0.f, 100.f);
	}
	PP.bOverride_AutoExposureSpeedUp = true;
	PP.bOverride_AutoExposureSpeedDown = true;
	PP.bOverride_AutoExposureApplyPhysicalCameraExposure = true;
	PP.AutoExposureApplyPhysicalCameraExposure = false;
	PP.bOverride_AutoExposureBias = true;
	ExposureEVBase = ExposureEV;
	if (bEngineAe && bMetered)
	{
		// The real look: the engine exposes by itself, by the same curve. BuildEngineExposure sets min, max, bias,
		// the compensation curve and both speeds (what the branch below would write is all overwritten there).
		BuildEngineExposure(PP);
	}
	else
	{
		// the scene actor's own exposure: the bve look's window (gen 1), or the one it works out itself (stage 2,
		// -BlEngineAe=0 / -BlAe=0, or -BlMeter=1 / -BlDayGain= above 1 with the bve look)
		PP.AutoExposureMinBrightness = AeFixEV + UnitStops;   // EV100 (the project extends the luminance range): min = max = fixed
		PP.AutoExposureMaxBrightness = AeFixEV + UnitStops;
		PP.AutoExposureSpeedUp = AeSpeedUp;
		PP.AutoExposureSpeedDown = 4.f;
		if (bMetered || DayGain > 1.f)
		{
			// the exposure is worked out by ApplyDarkness and pinned as the engine's own exposure value
			// (the bve look, or -BlEngineAe=0): the engine only meters, and follows at once. (In the real look
			// the engine exposes by itself, and BuildEngineExposure sets its speeds.)
			PP.AutoExposureSpeedUp = 60.f;
			PP.AutoExposureSpeedDown = 60.f;
		}
		PP.AutoExposureBias = -ExposureEV;
		if (bMetered || DayGain > 1.f)
		{
			// the whole exposure as the engine's own exposure value, no bias (ApplyDarkness)
			PP.AutoExposureMinBrightness = PP.AutoExposureMaxBrightness = ExposureEV100();
			PP.AutoExposureBias = 0.f;
		}
	}
}

void ABveSceneActor::SetupToneCurve(FPostProcessSettings& PP, float Toe, float Slope)
{
	// A softer tone curve than the engine's default: the default darkens everything below middle
	// grey, and the game's textures are painted to be shown as they are. Surfaces in the shade
	// keep their detail, as in footage from a real cab.
	{
		// (Testing: another curve. Only values the engine's formula has a curve for: the camera and the colour
		// table, BuildToneCurve, must go by the same ones.)
		float ToeArg = Toe, SlopeArg = Slope;
		FParse::Value(FCommandLine::Get(), TEXT("-BlToe="), ToeArg);
		FParse::Value(FCommandLine::Get(), TEXT("-BlSlope="), SlopeArg);
		if (FMath::IsFinite(ToeArg) && ToeArg >= 0.f && ToeArg <= 0.95f && FMath::IsFinite(SlopeArg) && SlopeArg >= 0.1f && SlopeArg <= 2.f)
		{
			Toe = ToeArg;
			Slope = SlopeArg;
		}
		else
		{
			UE_LOG(LogBve, Warning, TEXT("-BlToe=%g -BlSlope=%g: outside 0..0.95 / 0.1..2, the look's %g / %g are used"), ToeArg, SlopeArg, Toe, Slope);
		}
	}
	PP.bOverride_FilmToe = true;
	PP.FilmToe = Toe;
	PP.bOverride_FilmSlope = true;
	PP.FilmSlope = Slope;
	PP.bOverride_MotionBlurAmount = true;
	PP.MotionBlurAmount = 0.f;
	if (bRealLook)
	{
		PP.bOverride_BloomIntensity = true;
		PP.BloomIntensity = 0.675f;  // the engine's default (0.9 before 2026-12-01; the user chose the standard look)
		PP.bOverride_VignetteIntensity = true;
		PP.VignetteIntensity = 0.35f;
		PP.bOverride_ColorContrast = true;
		PP.ColorContrast = FVector4(1.03, 1.03, 1.03, 1.0);
		PP.bOverride_ColorSaturation = true;
		PP.ColorSaturation = FVector4(1.05, 1.05, 1.05, 1.0);
	}
	else
	{
		PP.bOverride_VignetteIntensity = true;
		PP.VignetteIntensity = 0.f;
	}
	ApplyLensEffects(PP);
	if (FParse::Param(FCommandLine::Get(), TEXT("BlToneCal")))
	{
		// Testing the colour table (docs/U1_DESIGN.md): the tone curve alone - no grade and nothing from the lens,
		// so that -BlFogTest=<v> has to show v. (Local exposure is BvePost's: -BlLocalExp=0. Nothing else gives
		// the camera settings, so "not overridden" is the engine's neutral value.)
#define BVE_PP_OFF(Name) PP.bOverride_##Name = false
		BVE_PP_OFF(WhiteTemp); BVE_PP_OFF(WhiteTint);
		BVE_PP_OFF(ColorSaturation); BVE_PP_OFF(ColorContrast); BVE_PP_OFF(ColorGamma); BVE_PP_OFF(ColorGain); BVE_PP_OFF(ColorOffset);
		BVE_PP_OFF(ColorSaturationShadows); BVE_PP_OFF(ColorContrastShadows); BVE_PP_OFF(ColorGammaShadows); BVE_PP_OFF(ColorGainShadows); BVE_PP_OFF(ColorOffsetShadows);
		BVE_PP_OFF(ColorSaturationMidtones); BVE_PP_OFF(ColorContrastMidtones); BVE_PP_OFF(ColorGammaMidtones); BVE_PP_OFF(ColorGainMidtones); BVE_PP_OFF(ColorOffsetMidtones);
		BVE_PP_OFF(ColorSaturationHighlights); BVE_PP_OFF(ColorContrastHighlights); BVE_PP_OFF(ColorGammaHighlights); BVE_PP_OFF(ColorGainHighlights); BVE_PP_OFF(ColorOffsetHighlights);
#undef BVE_PP_OFF
		PP.bOverride_BloomIntensity = true;
		PP.BloomIntensity = 0.f;
		PP.bOverride_VignetteIntensity = true;
		PP.VignetteIntensity = 0.f;
		PP.bOverride_FilmGrainIntensity = true;
		PP.FilmGrainIntensity = 0.f;
		PP.bOverride_LensFlareIntensity = true;
		PP.LensFlareIntensity = 0.f;
		UE_LOG(LogBve, Display, TEXT("tone calibration (-BlToneCal): no grade, bloom, vignette, grain or lens flare"));
	}
	BuildToneCurve(PP);  // (after everything that writes the Film settings)
}

void ABveSceneActor::SetupLightingMethods(FPostProcessSettings& PP)
{
	// The lamps of the route are many (64 at a time): the engine's way of drawing many lights at a
	// fixed cost (MegaLights): faster than the usual way of drawing lights, and close to drawing no
	// lamps at all. -BlMegaLights=0 switches it off. Shadows for every lamp (-BlRouteShadows) cost
	// little in a tunnel but much at a station: off unless asked for.
	bRouteShadows = FParse::Param(FCommandLine::Get(), TEXT("BlRouteShadows"));
	{
		int32 On = 1;
		FParse::Value(FCommandLine::Get(), TEXT("-BlLampShadows="), On);
		bLampShadows = On != 0;
		FParse::Value(FCommandLine::Get(), TEXT("-BlLampShadowAhead="), LampShadowAheadM);
		FParse::Value(FCommandLine::Get(), TEXT("-BlLampShadowBehind="), LampShadowBehindM);
	}
	int32 MegaLights = 1;
	FParse::Value(FCommandLine::Get(), TEXT("-BlMegaLights="), MegaLights);
	PP.bOverride_bMegaLights = true;
	PP.bMegaLights = MegaLights != 0;
	// how strong the light is that has bounced off something or comes from the sky (-BlIndirect=)
	FParse::Value(FCommandLine::Get(), TEXT("-BlIndirect="), IndirectGain);
	PP.bOverride_IndirectLightingIntensity = true;
	PP.IndirectLightingIntensity = IndirectGain;
	PP.bOverride_DynamicGlobalIlluminationMethod = true;
	PP.DynamicGlobalIlluminationMethod = EDynamicGlobalIlluminationMethod::Lumen;
	PP.bOverride_ReflectionMethod = true;
	// Ray-traced reflections are off unless asked for (-BlReflections): the game's surfaces are all
	// rough (0.85), nothing mirrors, and the pass cost 0.4 ms a frame.
	PP.ReflectionMethod = FParse::Param(FCommandLine::Get(), TEXT("BlReflections")) ? EReflectionMethod::Lumen : EReflectionMethod::None;
	// Meshes made at run time have no Lumen cards, so the surface cache holds nothing for them:
	// with it, everything out of direct sun light is black. Lighting has to be computed where
	// the rays hit (measured 2026-11-28, docs/U1_DESIGN.md section 10).
	PP.bOverride_LumenRayLightingMode = true;
	PP.LumenRayLightingMode = ELumenRayLightingModeOverride::HitLighting;
	{
		// for finding out what the bounced light does: -BlLumenMode=1 (lighting of what the rays hit from
		// the surface cache), 2 (hit lighting for reflections only); -BlGi=0 (no global illumination at all)
		int32 LumenMode = 0, Gi = 1;
		FParse::Value(FCommandLine::Get(), TEXT("-BlLumenMode="), LumenMode);
		FParse::Value(FCommandLine::Get(), TEXT("-BlGi="), Gi);
		if (LumenMode == 1)
		{
			PP.LumenRayLightingMode = ELumenRayLightingModeOverride::SurfaceCache;
		}
		else if (LumenMode == 2)
		{
			PP.LumenRayLightingMode = ELumenRayLightingModeOverride::HitLightingForReflections;
		}
		if (Gi == 0)
		{
			PP.DynamicGlobalIlluminationMethod = EDynamicGlobalIlluminationMethod::None;
		}
	}
}

void ABveSceneActor::SetupFeatures()
{
	// features in files of their own (BveFeatures.h)
	FillFeatureState(0.f);
	BveClouds::Setup(FeatureState);
	BveVolumetric::Setup(FeatureState);
	BveRain::Setup(FeatureState);
	BvePost::Setup(FeatureState);
	BveVr::Setup(FeatureState);  // VR display (-BveVR only, docs/VR.md)
	WeatherSun = FeatureState.WeatherSun;
	bFeaturesReady = true;
	// The engine's sky: the sky light is tinted against its colour as well (SkyNeutral, the weak
	// correction the user chose). The tint was taken from the route's dome only, so with the engine's
	// sky the shade and even sunlit ballast came out plainly blue and pale. The average assumed is that
	// of a typical clear blue sky dome (0.46 0.62 0.81); under clouds the sky is grey and the correction goes.
	if (!bKeepSky && SkyMeanSum.A <= 0.f)
	{
		ApplyEngineSkyTint();
	}
}

// One place for the engine sky's assumed colour, so the start and the live weather change cannot drift apart
// (the live path once missed the real look's override and tinted the shade again after a weather change)
void ABveSceneActor::ApplyEngineSkyTint()
{
	const FString W = FeatureState.Weather.ToLower();
	float Blue = (W == TEXT("cloudy")) ? 0.5f : (W == TEXT("overcast") || W == TEXT("rain") || W == TEXT("heavyrain")) ? 0.f : 1.f;
	if (bRealLook)
	{
		// The real look takes the sky light as the capture gives it (docs/LIGHTING_REDESIGN.md 4.2): shade under a
		// clear sky is blue. The correction against the blue also carried a quarter more light. -BlEngineSkyBlue=1: as before
		Blue = 0.f;
	}
	FParse::Value(FCommandLine::Get(), TEXT("-BlEngineSkyBlue="), Blue);
	Blue = FMath::Clamp(Blue, 0.f, 1.f);
	SkyMeanSum = FLinearColor(FMath::Lerp(1.f, 0.46f, Blue), FMath::Lerp(1.f, 0.62f, Blue), FMath::Lerp(1.f, 0.81f, Blue), 1.f);
	UpdateSkyLightColor();
}

void ABveSceneActor::FillFeatureState(float DeltaSeconds)
{
	FBveFeatureState& S = FeatureState;
	S.Owner = this;
	S.World = GetWorld();
	S.Sun = Sun;
	S.Fog = Fog;
	S.Camera = Camera;
	S.Link = Link.Get();
	S.SkyLight = SkyLightComp;
	S.bEngineSky = !bKeepSky;
	if (S.Weather.IsEmpty())
	{
		FString W;
		FParse::Value(FCommandLine::Get(), TEXT("-BlWeather="), W);
		S.Weather = W.ToLower();
	}
	S.DeltaSeconds = DeltaSeconds;
	S.Enclosed = Enclosed;
	S.SkyOpen = SkyOpen;
	S.Darkness = Darkness;
	S.LightLevel = LightLevel;
	S.DayScale = DayScale;
	S.SunHeight = SunHeightNow;
	S.SunElevationDeg = SunElevationNow;
	S.bSunByTime = bSunByTimeNow;
	if (Sun)
	{
		S.SunDirection = Sun->GetActorForwardVector();
	}
}

// Optional effects for a filmed look ([UE] in bvelightue.ini, mapped by the launcher). Everything is
// off by default, and the look's own values stay as they are unless an argument names them: the
// picture is the same as without this function until something is asked for. Applied on top of
// the look (after it), so that the look's contrast and saturation are scaled, not replaced.
void ABveSceneActor::ApplyLensEffects(FPostProcessSettings& PP)
{
	const TCHAR* Cmd = FCommandLine::Get();
	// -BlCine=1|2: a set of the effects below in one go; any single argument still overrides its part
	int32 Cine = 0;
	FParse::Value(Cmd, TEXT("-BlCine="), Cine);
	// On by default (2026-11-29): the effects around light sources only - a lens flare and wider halos
	// for lamps, signals, head lights and the sun. The film grade stays off: it lifts the blacks
	// in a tunnel and the picture looks washed out.
	// (The lens flare is not: together with the wider halos it laid a blue veil and large arcs over a
	// dark tunnel. -BlLensFlare=0.3 or Cine switch it on.)
	float LensFlare = Cine >= 2 ? 0.6f : Cine == 1 ? 0.3f : 0.f;
	float MotionBlur = Cine >= 2 ? 0.5f : Cine == 1 ? 0.25f : 0.f;
	float Grain = Cine >= 2 ? 0.3f : Cine == 1 ? 0.15f : 0.f;
	float Fringe = Cine >= 2 ? 0.5f : 0.f;
	FString Grade = Cine >= 1 ? TEXT("film") : TEXT("none");
	float DofFstop = Cine >= 2 ? 4.f : 0.f;
	// Glare 0 by default since 2026-11-30 (the user's choice): its wide kernels (half to three times
	// the screen width) laid an even veil over the picture rather than halos - 30 % of the light
	// bloom added to the shade by day - while the halos close to lamps and signals come from the
	// engine's own bloom and stay (90-130 %). -BlGlare=0.5 brings the wide glow back.
	float Glare = 0.f, MotionBlurMax = 3.f, DofFocusM = 30.f;
	FParse::Value(Cmd, TEXT("-BlLensFlare="), LensFlare);
	FParse::Value(Cmd, TEXT("-BlGlare="), Glare);
	FParse::Value(Cmd, TEXT("-BlMotionBlur="), MotionBlur);
	FParse::Value(Cmd, TEXT("-BlMotionBlurMax="), MotionBlurMax);
	FParse::Value(Cmd, TEXT("-BlGrain="), Grain);
	FParse::Value(Cmd, TEXT("-BlFringe="), Fringe);
	FParse::Value(Cmd, TEXT("-BlGrade="), Grade);
	FParse::Value(Cmd, TEXT("-BlDof="), DofFstop);
	FParse::Value(Cmd, TEXT("-BlDofFocus="), DofFocusM);
	FString On;  // for the log line

	// ---- bloom: the look's intensity unless given. Always the standard (sum of Gaussians) method;
	// the convolution bloom (BloomMethod BM_FFT) is meant for cinematics and far too slow here.
	float Value = 0.f;
	if (FParse::Value(Cmd, TEXT("-BlBloom="), Value))
	{
		PP.bOverride_BloomIntensity = true;
		PP.BloomIntensity = FMath::Max(Value, 0.f);
		On += FString::Printf(TEXT(" bloom=%.2f"), PP.BloomIntensity);
	}
	if (FParse::Value(Cmd, TEXT("-BlBloomThreshold="), Value))
	{
		PP.bOverride_BloomThreshold = true;
		PP.BloomThreshold = Value;  // -1 = no threshold (the engine's default)
		On += FString::Printf(TEXT(" bloomthreshold=%.2f"), Value);
	}
	// -BlGlare=0..1: wider and stronger halos around bright sources. Maps to: BloomSizeScale
	// 4 -> 4 * (1 + 0.5 g); the tints of the three widest kernels (Bloom4..6Tint) times (1 + 2 g);
	// BloomIntensity times (1 + 0.3 g). The wide kernels carry little weight (tints about 0.06), so
	// only very bright pixels - lamps, signals, the sun, the sky in a tunnel mouth - get a visible
	// halo; ordinary surfaces hardly change.
	Glare = FMath::Clamp(Glare, 0.f, 1.f);
	if (Glare > 0.f)
	{
		const float Wide = 1.f + 2.f * Glare;
		PP.bOverride_BloomSizeScale = true;
		PP.BloomSizeScale = 4.f * (1.f + 0.5f * Glare);
		PP.bOverride_Bloom4Tint = true;
		PP.Bloom4Tint = FLinearColor(0.066f, 0.066f, 0.066f) * Wide;
		PP.bOverride_Bloom5Tint = true;
		PP.Bloom5Tint = FLinearColor(0.066f, 0.066f, 0.066f) * Wide;
		PP.bOverride_Bloom6Tint = true;
		PP.Bloom6Tint = FLinearColor(0.061f, 0.061f, 0.061f) * Wide;
		PP.bOverride_BloomIntensity = true;
		PP.BloomIntensity *= 1.f + 0.3f * Glare;
		On += FString::Printf(TEXT(" glare=%.2f"), Glare);
	}
	// (No lens dirt: BloomDirtMask needs a texture, and the project has none.)

	// ---- lens flare (image based, from the bloom's bright parts). Off by the engine's project
	// default (r.DefaultFeature.LensFlare 0). The threshold keeps it to what is far brighter than
	// any lit surface - lamps, signals, the sun - and small ghosts keep it from smearing.
	if (LensFlare > 0.f)
	{
		PP.bOverride_LensFlareIntensity = true;
		PP.LensFlareIntensity = LensFlare;
		PP.bOverride_LensFlareThreshold = true;
		PP.LensFlareThreshold = 10.f;
		PP.bOverride_LensFlareBokehSize = true;
		PP.LensFlareBokehSize = 2.f;
		On += FString::Printf(TEXT(" lensflare=%.2f"), LensFlare);
	}

	// ---- colour grade on top of the look. It must not touch FilmToe / FilmSlope / FilmShoulder:
	// the fog material (M_Bve_Fog) depends on the tone curve staying as the look sets it.
	// Global saturation and contrast are multiplied into what the look set (1 when it set nothing).
	float Sat = 1.f, Contrast = 1.f;
	if (Grade.Equals(TEXT("film"), ESearchCase::IgnoreCase))
	{
		// slightly lifted, faintly cool shadows, warmer highlights, a little less colour
		Sat = 0.92f;
		PP.bOverride_ColorOffsetShadows = true;
		PP.ColorOffsetShadows = FVector4(0.008, 0.008, 0.011, 0.0);
		PP.bOverride_ColorGainHighlights = true;
		PP.ColorGainHighlights = FVector4(1.03, 1.0, 0.95, 1.0);
	}
	else if (Grade.Equals(TEXT("vivid"), ESearchCase::IgnoreCase))
	{
		Sat = 1.15f;
		Contrast = 1.08f;
	}
	else if (Grade.Equals(TEXT("cool"), ESearchCase::IgnoreCase))
	{
		// white balance: the camera takes warmer light as white, so the picture turns bluer
		PP.bOverride_WhiteTemp = true;
		PP.WhiteTemp = 5900.f;
		Sat = 0.97f;
		PP.bOverride_ColorGainShadows = true;
		PP.ColorGainShadows = FVector4(0.98, 1.0, 1.03, 1.0);
	}
	else if (Grade.Equals(TEXT("warm"), ESearchCase::IgnoreCase))
	{
		PP.bOverride_WhiteTemp = true;
		PP.WhiteTemp = 7100.f;
		PP.bOverride_ColorGainHighlights = true;
		PP.ColorGainHighlights = FVector4(1.02, 1.0, 0.97, 1.0);
	}
	else
	{
		Grade = TEXT("none");
	}
	if (Sat != 1.f)
	{
		PP.bOverride_ColorSaturation = true;
		PP.ColorSaturation *= FVector4(Sat, Sat, Sat, 1.0);
	}
	if (Contrast != 1.f)
	{
		PP.bOverride_ColorContrast = true;
		PP.ColorContrast *= FVector4(Contrast, Contrast, Contrast, 1.0);
	}
	if (Grade != TEXT("none"))
	{
		On += TEXT(" grade=") + Grade.ToLower();
	}

	// ---- motion blur. The camera moves through a static world: static geometry gets its motion
	// from the depth and the camera's movement, so camera motion blur works for all of it. Objects
	// that move themselves (INST_DYNAMIC: other trains, the own train) are movable components and
	// write per-object velocity, so they are blurred by their own motion (and the own train, moving
	// with the camera, stays sharp).
	if (MotionBlur > 0.f)
	{
		PP.MotionBlurAmount = FMath::Clamp(MotionBlur, 0.f, 1.f);  // bOverride_ is already set (0 by default)
		PP.bOverride_MotionBlurMax = true;
		PP.MotionBlurMax = FMath::Max(MotionBlurMax, 0.f);  // per cent of the picture's width
		On += FString::Printf(TEXT(" motionblur=%.2f(max %.1f%%)"), PP.MotionBlurAmount, PP.MotionBlurMax);
	}

	// ---- depth of field: the engine's diaphragm DOF, focused DofFocusM ahead (the line ahead is in
	// focus, the cab's surroundings and the far horizon a little soft). Default sensor (APS-C).
	// The cost is kept modest with a smaller largest blur radius than the engine's 0.025 of the
	// picture and fewer gather rings. Set here (first frame), after BeginPlay's quality preset,
	// which would reset them (they are scalability variables).
	if (DofFstop > 0.f)
	{
		if (GEngine)
		{
			GEngine->Exec(GetWorld(), TEXT("r.DOF.Kernel.MaxForegroundRadius 0.015"));
			GEngine->Exec(GetWorld(), TEXT("r.DOF.Kernel.MaxBackgroundRadius 0.015"));
			GEngine->Exec(GetWorld(), TEXT("r.DOF.Gather.RingCount 4"));
		}
		PP.bOverride_DepthOfFieldEnabled = true;
		PP.DepthOfFieldEnabled = true;
		PP.bOverride_DepthOfFieldFstop = true;
		PP.DepthOfFieldFstop = DofFstop;
		PP.bOverride_DepthOfFieldFocalDistance = true;
		PP.DepthOfFieldFocalDistance = FMath::Max(DofFocusM, 1.f) * 100.f;  // centimetres
		On += FString::Printf(TEXT(" dof=f/%.1f@%.0fm"), DofFstop, FMath::Max(DofFocusM, 1.f));
	}

	// ---- film grain (5.8: FilmGrainScale replaces the old texel size) and chromatic aberration
	if (Grain > 0.f)
	{
		PP.bOverride_FilmGrainIntensity = true;
		PP.FilmGrainIntensity = Grain;
		PP.bOverride_FilmGrainIntensityShadows = true;
		PP.FilmGrainIntensityShadows = 1.f;
		PP.bOverride_FilmGrainIntensityHighlights = true;
		PP.FilmGrainIntensityHighlights = 0.5f;  // grain shows most in the dark parts, as on film
		PP.bOverride_FilmGrainScale = true;
		PP.FilmGrainScale = FVector2f(1.f, 1.f);
		On += FString::Printf(TEXT(" grain=%.2f"), Grain);
	}
	if (Fringe > 0.f)
	{
		PP.bOverride_SceneFringeIntensity = true;
		PP.SceneFringeIntensity = Fringe;
		On += FString::Printf(TEXT(" fringe=%.2f"), Fringe);
	}

	// ---- vignette: the look's unless given
	if (FParse::Value(Cmd, TEXT("-BlVignette="), Value))
	{
		PP.bOverride_VignetteIntensity = true;
		PP.VignetteIntensity = FMath::Clamp(Value, 0.f, 1.f);
		On += FString::Printf(TEXT(" vignette=%.2f"), PP.VignetteIntensity);
	}
	UE_LOG(LogBve, Display, TEXT("lens effects (cine %d):%s"), Cine, On.IsEmpty() ? TEXT(" none") : *On);
}
