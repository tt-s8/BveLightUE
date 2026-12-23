// Settings while BVE runs (blformat.h, "Settings while BVE runs"; 2026-12-01).
//
// The application's settings are its -Bl... arguments. BVE hands over the arguments as they are now
// whenever a setting changes ([UE] keys of bvelightue.ini, [UE] Args). Here they are compared with the
// arguments in force. When everything that changed is something the engine can change while it runs,
// the command line is replaced (every FParse::Value of the application then reads the new values) and
// the parts concerned are set up again; otherwise BVE is asked to start the application again, and the
// new application is sent the whole scene.
//
// Applied here, while the application runs:
//   -BlQuality -BlDlss -BlFsr -BlScreenPercent -BlTsrHistory   quality preset, DLSS, FSR, render size (ApplyScaling)
//   -BlWeather -BlCloud* -BlRain* -BlEngineSkyBlue      clouds, rain, the sun's share, the sky light's tint
//   -BlLocalExp -BlLeHigh -BlLeShadow -BlShaft*          local exposure, light shafts (BvePost)
//   -BlVol*                                              volumetric fog (BveVolumetric)
//   -BlTwilight -BlFogScale -BlLights -BlLampGain -BlSignalGain   values read every frame
// Everything else (the look, the sky, the lens effects, the exposure and light constants that the set-up
// works into many places) asks for a new start.
#include "BveSceneActor.h"
#include "BveFeatures.h"
#include "BveLink.h"
#include "BveDLSS.h"
#if BVE_WITH_DLSS
#include "DLSSLibrary.h"
#endif

#include "Engine/Engine.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformTime.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "UnrealClient.h"
#include <atomic>

DEFINE_LOG_CATEGORY_STATIC(LogBveSettings, Log, All);

namespace BveSettingsDetail
{
	// Whitespace-separated tokens; double quotes keep spaces inside a token.
	TArray<FString> Tokenize(const FString& Line)
	{
		TArray<FString> Tokens;
		FString Cur;
		bool bQuote = false;
		for (TCHAR Ch : Line)
		{
			if (Ch == TEXT('"'))
			{
				bQuote = !bQuote;
				Cur.AppendChar(Ch);
			}
			else if (!bQuote && FChar::IsWhitespace(Ch))
			{
				if (!Cur.IsEmpty())
				{
					Tokens.Add(Cur);
					Cur.Reset();
				}
			}
			else
			{
				Cur.AppendChar(Ch);
			}
		}
		if (!Cur.IsEmpty())
		{
			Tokens.Add(Cur);
		}
		return Tokens;
	}

	// "-Name=value" -> "-name=", "-Flag" -> "-flag", anything else -> itself (lower case)
	FString KeyOf(const FString& Token, FString* Value = nullptr)
	{
		int32 Eq = INDEX_NONE;
		if (Token.StartsWith(TEXT("-")) && Token.FindChar(TEXT('='), Eq))
		{
			if (Value)
			{
				*Value = Token.Mid(Eq + 1);
			}
			return Token.Left(Eq + 1).ToLower();
		}
		if (Value)
		{
			Value->Reset();
		}
		return Token.ToLower();
	}

	TMap<FString, FString> ParseArgs(const FString& Line)
	{
		TMap<FString, FString> Out;
		for (const FString& T : Tokenize(Line))
		{
			FString Value;
			const FString Key = KeyOf(T, &Value);
			Out.Add(Key, Value);
		}
		return Out;
	}

	enum ELive : uint32
	{
		LiveScaling = 1,
		LiveWeather = 2,
		LivePost = 4,
		LiveVolumetric = 8,
		LiveValue = 16,   // a value read every frame (LiveDefaults holds what it is without its argument)
		LiveVr = 32       // VR controller assignments / learn mode: BveVr re-reads them (learn mode saves them itself)
	};

	// the values read every frame (LiveValue); CheckSettings' Now[] goes entry by entry with them
	const TCHAR* const ValueKeys[] = {TEXT("-bltwilight="), TEXT("-blfogscale="), TEXT("-bllights="), TEXT("-bllampgain="), TEXT("-blsignalgain=")};

	// 0: changing it needs a new start of the application
	uint32 LiveKind(const FString& K)
	{
		if (K == TEXT("-blquality=") || K == TEXT("-bldlss=") || K == TEXT("-blfsr=") || K == TEXT("-blscreenpercent=") || K == TEXT("-bltsrhistory="))
		{
			return LiveScaling;
		}
		if (K == TEXT("-blweather=") || K.StartsWith(TEXT("-blcloud")) || K.StartsWith(TEXT("-blrain")) || K == TEXT("-blengineskyblue="))
		{
			return LiveWeather;
		}
		if (K == TEXT("-bllocalexp=") || K == TEXT("-bllehigh=") || K == TEXT("-blleshadow=") || K.StartsWith(TEXT("-blshaft")))
		{
			return LivePost;
		}
		if (K.StartsWith(TEXT("-blvol")))
		{
			return LiveVolumetric;
		}
		if (K.StartsWith(TEXT("-blvrkey")) || K == TEXT("-blvrlearn="))
		{
			return LiveVr;
		}
		for (const TCHAR* Key : ValueKeys)
		{
			if (K == Key)
			{
				return LiveValue;
			}
		}
		return 0;
	}

	// what ApplyScaling sets: put back to the engine's values before it sets them again
	const TCHAR* const ScalingVars[] = {
		TEXT("sg.GlobalIlluminationQuality"), TEXT("sg.ReflectionQuality"), TEXT("sg.ShadowQuality"), TEXT("sg.PostProcessQuality"),
		TEXT("sg.EffectsQuality"), TEXT("sg.ShadingQuality"), TEXT("r.ScreenPercentage"), TEXT("r.TSR.History.ScreenPercentage"),
		TEXT("r.Tonemapper.Sharpen")};

	// Set by ApplyScaling at code priority, above the scalability groups: taken back with Unset, so
	// that the group's value shows again (a restore by console command pinned them above the groups,
	// and a later quality change could not move them - review 2026-12-04).
	const TCHAR* const LumenProbeVars[] = {TEXT("r.Lumen.ScreenProbeGather.DownsampleFactor"), TEXT("r.Lumen.ScreenProbeGather.IntegrateDownsampleFactor")};

	void ExecList(UWorld* World, const FString& List, const TCHAR* What)
	{
		TArray<FString> Items;
		List.ParseIntoArray(Items, TEXT(";"));
		for (FString& C : Items)
		{
			C.ReplaceInline(TEXT("+"), TEXT(" "));
			GEngine->Exec(World, *C);
			UE_LOG(LogBveSettings, Display, TEXT("%s: %s"), What, *C);
		}
	}
}

// Quality presets ([UE] Quality / ScreenPercent in bvelightue.ini). The engine's scalability
// groups: 0 low .. 3 epic. The picture is rendered at ScreenPercent of the window's size and
// scaled up (temporal super resolution): the main lever for speed.
// Called again when these settings change while BVE runs: everything it sets goes back to the
// engine's value first, so that a setting taken out leaves no trace.
void ABveSceneActor::ApplyScaling()
{
	using namespace BveSettingsDetail;
	if (!GEngine)
	{
		return;
	}
	UWorld* World = GetWorld();
	const bool bAgain = ScalingDefaults.Num() > 0;
	if (!bAgain)
	{
		// The engine saves the scalability groups into Saved\Config\...\GameUserSettings.ini when the
		// application ends and loads them at the next start: one run with -BlQuality=low would leave every
		// later run - and the user's own play - at quality 0, with Lumen's bounced light off and the sky
		// light unshadowed (tunnels much too bright). The application never keeps a
		// quality of its own between runs: it starts from epic (the engine's default here) and only
		// -BlQuality changes it.
		GEngine->Exec(World, TEXT("sg.ResolutionQuality 100"));  // a percentage, unlike the groups below (0 .. 3)
		for (const TCHAR* Group : {TEXT("sg.ViewDistanceQuality"), TEXT("sg.AntiAliasingQuality"), TEXT("sg.ShadowQuality"),
			TEXT("sg.GlobalIlluminationQuality"), TEXT("sg.ReflectionQuality"), TEXT("sg.PostProcessQuality"), TEXT("sg.TextureQuality"),
			TEXT("sg.EffectsQuality"), TEXT("sg.FoliageQuality"), TEXT("sg.ShadingQuality"), TEXT("sg.LandscapeQuality")})
		{
			GEngine->Exec(World, *FString::Printf(TEXT("%s 3"), Group));
		}
		GEngine->Exec(World, TEXT("r.ScreenPercentage 100"));
		for (const TCHAR* Name : ScalingVars)
		{
			if (IConsoleVariable* Var = IConsoleManager::Get().FindConsoleVariable(Name))
			{
				ScalingDefaults.Add(Name, Var->GetString());
			}
		}
	}
	else
	{
		for (const TPair<FString, FString>& D : ScalingDefaults)
		{
			GEngine->Exec(World, *FString::Printf(TEXT("%s %s"), *D.Key, *D.Value));
		}
		// what -BlCmds set before the preset (BeginPlay) may belong to a scalability group as well
		FString Cmds;
		if (FParse::Value(FCommandLine::Get(), TEXT("-BlCmds="), Cmds))
		{
			ExecList(World, Cmds, TEXT("command"));
		}
	}
	FString Quality;
	if (FParse::Value(FCommandLine::Get(), TEXT("-BlQuality="), Quality))
	{
		const int32 Level = Quality.Equals(TEXT("low"), ESearchCase::IgnoreCase) ? 0 : Quality.Equals(TEXT("medium"), ESearchCase::IgnoreCase) ? 1
			: Quality.Equals(TEXT("high"), ESearchCase::IgnoreCase) ? 2 : Quality.Equals(TEXT("epic"), ESearchCase::IgnoreCase) ? 3 : FCString::Atoi(*Quality);
		for (const TCHAR* Group : {TEXT("sg.GlobalIlluminationQuality"), TEXT("sg.ReflectionQuality"), TEXT("sg.ShadowQuality"), TEXT("sg.PostProcessQuality"),
			TEXT("sg.EffectsQuality"), TEXT("sg.ShadingQuality")})
		{
			GEngine->Exec(World, *FString::Printf(TEXT("%s %d"), Group, FMath::Clamp(Level, 0, 3)));
		}
		static const int32 kPercent[4] = {50, 67, 80, 100};
		GEngine->Exec(World, *FString::Printf(TEXT("r.ScreenPercentage %d"), kPercent[FMath::Clamp(Level, 0, 3)]));
		UE_LOG(LogBveSettings, Display, TEXT("quality preset %d"), Level);
	}
	// NVIDIA DLSS ([UE] Dlss in bvelightue.ini) takes the place of the engine's temporal super
	// resolution: the picture is drawn at the mode's share of the window's size and scaled up.
	// Two ways to it (docs/DLSS.md):
	//  - the DLSS the user installed (the settings window's installer; BVE passes its folder as
	//    -BlDlssDir=): our BveDLSS plug-in, through NVIDIA Streamline. In every build, and it wins
	//    where both are there (it then keeps NVIDIA's plug-in from starting: -ngxdisable).
	//  - NVIDIA's DLSS plug-in, where the application was built with it (BVE_WITH_DLSS, the
	//    development package; the one for distribution is built without it).
	// Without either, an RTX card, or a driver for it, the engine's own scaling stays, at the same
	// share - and an application with neither leaves the setting out: drawn as if none was chosen.
	FString Dlss;
	FParse::Value(FCommandLine::Get(), TEXT("-BlDlss="), Dlss);
	const bool bInstalled = BveDLSS::IsLoaded();
#if !BVE_WITH_DLSS
	if (!bInstalled && !Dlss.IsEmpty())
	{
		static bool bTold = false;
		if (!bTold)
		{
			UE_LOG(LogBveSettings, Display, TEXT("DLSS '%s': not installed (%s) and this build has no DLSS of its own - left out, the engine's TSR scales"), *Dlss,
				*BveDLSS::Describe());
			bTold = true;
		}
		Dlss.Reset();
	}
#endif
	const bool bDlssWanted = !Dlss.IsEmpty() && !Dlss.Equals(TEXT("off"), ESearchCase::IgnoreCase) && Dlss != TEXT("0");
	// whether DLSS really scales (for the probes below)
	bool bDlssWorks = false;
	if (bDlssWanted)
	{
		const float Share = Dlss.Equals(TEXT("dlaa"), ESearchCase::IgnoreCase) ? 100.f : Dlss.Equals(TEXT("balanced"), ESearchCase::IgnoreCase) ? 58.f
			: Dlss.Equals(TEXT("performance"), ESearchCase::IgnoreCase) ? 50.f : Dlss.Equals(TEXT("ultra"), ESearchCase::IgnoreCase) ? 33.34f : 66.67f;
		if (bInstalled)
		{
			bDlssWorks = BveDLSS::IsSupported();
			BveDLSS::SetEnabled(bDlssWorks);
			bDlssOn = bDlssWorks;
			UE_LOG(LogBveSettings, Display, TEXT("DLSS '%s' (installed): %s, %.0f%% - %s"), *Dlss, bDlssWorks ? TEXT("on") : TEXT("not available - engine scaling"), Share,
				*BveDLSS::Describe());
		}
#if BVE_WITH_DLSS
		else
		{
			bDlssWorks = UDLSSLibrary::IsDLSSSupported();
			if (bDlssWorks)
			{
				UDLSSLibrary::EnableDLSS(true);
				bDlssOn = true;
			}
			UE_LOG(LogBveSettings, Display, TEXT("DLSS '%s': %s, %.0f%% (support code %d)"), *Dlss, bDlssWorks ? TEXT("on") : TEXT("not available - engine scaling"), Share,
				int32(UDLSSLibrary::QueryDLSSSupport()));
		}
#endif
		GEngine->Exec(World, *FString::Printf(TEXT("r.ScreenPercentage %.2f"), Share));
	}
	else if (bDlssOn)
	{
		// switched off while BVE runs (at the start it is simply never switched on)
		if (bInstalled)
		{
			BveDLSS::SetEnabled(false);
		}
#if BVE_WITH_DLSS
		else
		{
			UDLSSLibrary::EnableDLSS(false);
		}
#endif
		bDlssOn = false;
		UE_LOG(LogBveSettings, Display, TEXT("DLSS off"));
	}
	// AMD FSR ([UE] Fsr in bvelightue.ini, docs/FSR.md): AMD's plug-in (Plugins/FSR) takes the place of
	// the engine's temporal super resolution, like DLSS. It runs on any Direct3D 12 card: FSR 4 on AMD
	// cards that have it, FSR 3 elsewhere (the plug-in chooses). DLSS wins where it really scales: FSR
	// stays off then. The plug-in is switched on and off through its console variables only (no link to
	// its modules), so the application also builds and runs without it: the setting is then left out.
	FString Fsr;
	FParse::Value(FCommandLine::Get(), TEXT("-BlFsr="), Fsr);
	const bool bFsrWanted = !Fsr.IsEmpty() && !Fsr.Equals(TEXT("off"), ESearchCase::IgnoreCase) && Fsr != TEXT("0");
	IConsoleVariable* FsrEnabled = IConsoleManager::Get().FindConsoleVariable(TEXT("r.FidelityFX.FSR.Enabled"));
	bool bFsrWorks = false;
	if (bFsrWanted && FsrEnabled && !bDlssWorks)
	{
		// the plug-in's modes: 0 native (anti-aliasing only), 1 quality 1.5x, 2 balanced 1.7x, 3 performance 2x, 4 ultra 3x
		const int32 Mode = Fsr.Equals(TEXT("native"), ESearchCase::IgnoreCase) ? 0 : Fsr.Equals(TEXT("balanced"), ESearchCase::IgnoreCase) ? 2
			: Fsr.Equals(TEXT("performance"), ESearchCase::IgnoreCase) ? 3 : Fsr.Equals(TEXT("ultra"), ESearchCase::IgnoreCase) ? 4 : 1;
		static const float kShare[5] = {100.f, 66.67f, 58.82f, 50.f, 33.34f};
		if (IConsoleVariable* Var = IConsoleManager::Get().FindConsoleVariable(TEXT("r.FidelityFX.FSR.QualityMode")))
		{
			Var->Set(Mode, ECVF_SetByCode);
		}
		FsrEnabled->Set(1, ECVF_SetByCode);
		GEngine->Exec(World, *FString::Printf(TEXT("r.ScreenPercentage %.2f"), kShare[Mode]));
		bFsrWorks = true;
		bFsrOn = true;
		UE_LOG(LogBveSettings, Display, TEXT("FSR '%s': on, mode %d, %.0f%%"), *Fsr, Mode, kShare[Mode]);
	}
	else
	{
		if (bFsrWanted)
		{
			UE_LOG(LogBveSettings, Display, TEXT("FSR '%s': %s"), *Fsr,
				!FsrEnabled ? TEXT("this build has no FSR plug-in - left out") : TEXT("DLSS is on - FSR stays off"));
		}
		if (FsrEnabled && (bFsrOn || !bAgain))
		{
			FsrEnabled->Set(0, ECVF_SetByCode);  // also at the start: whatever the plug-in's own settings say
		}
		if (bFsrOn)
		{
			bFsrOn = false;
			UE_LOG(LogBveSettings, Display, TEXT("FSR off"));
		}
	}
	int32 Percent = 0;
	if (FParse::Value(FCommandLine::Get(), TEXT("-BlScreenPercent="), Percent) && Percent > 0)
	{
		GEngine->Exec(World, *FString::Printf(TEXT("r.ScreenPercentage %d"), FMath::Clamp(Percent, 25, 100)));
	}
	else if (Quality.IsEmpty() && !bDlssWanted && !bFsrWorks)
	{
		// Nothing chosen: full size. Left alone, the engine picks a smaller size by itself on
		// large windows and scales up: sharp while standing, soft all over while driving.
		GEngine->Exec(World, TEXT("r.ScreenPercentage 100"));
	}
	// the history of the temporal anti-aliasing at twice the size, and some sharpening: both
	// keep fine texture (ballast, wires) crisp while the picture moves
	int32 History = 200;
	FParse::Value(FCommandLine::Get(), TEXT("-BlTsrHistory="), History);
	GEngine->Exec(World, *FString::Printf(TEXT("r.TSR.History.ScreenPercentage %d"), FMath::Clamp(History, 100, 200)));
	GEngine->Exec(World, TEXT("r.Tonemapper.Sharpen 0.6"));
	// Without DLSS the picture is drawn at full size, and the bounced light with it: coarser
	// (a probe every 32 pixels, gathered at half size) it costs 0.6-0.7 ms less and shade
	// measured the same to the digit (2026-11-29). With DLSS there was nothing to gain: the
	// scalability group's values stay.
	const bool bCoarseProbes = !bDlssWorks && !bFsrWorks;
	const int32 ProbeValues[2] = {32, 2};
	for (int32 i = 0; i < 2; ++i)
	{
		if (IConsoleVariable* Var = IConsoleManager::Get().FindConsoleVariable(LumenProbeVars[i]))
		{
			if (bCoarseProbes)
			{
				Var->Set(ProbeValues[i], ECVF_SetByCode);
			}
			else
			{
				Var->Unset(ECVF_SetByCode);
			}
		}
	}
	// -BlLate=...: like -BlCmds, but after everything above (to try other values for what is set here)
	FString Late;
	if (FParse::Value(FCommandLine::Get(), TEXT("-BlLate="), Late))
	{
		ExecList(World, Late, TEXT("late command"));
	}
	if (bAgain)
	{
		// the depth of field's kernel (ApplyLensEffects) is part of the post-processing group
		int32 Cine = 0;
		float Dof = 0.f;
		FParse::Value(FCommandLine::Get(), TEXT("-BlCine="), Cine);
		FParse::Value(FCommandLine::Get(), TEXT("-BlDof="), Dof);
		if (Cine >= 2 || Dof > 0.f)
		{
			GEngine->Exec(World, TEXT("r.DOF.Kernel.MaxForegroundRadius 0.015"));
			GEngine->Exec(World, TEXT("r.DOF.Kernel.MaxBackgroundRadius 0.015"));
			GEngine->Exec(World, TEXT("r.DOF.Gather.RingCount 4"));
		}
	}
}

void ABveSceneActor::CheckSettings()
{
	using namespace BveSettingsDetail;
	blf::Control* C = Link ? Link->Control : nullptr;
	// (not before the scene is set up: SetupEnvironment reads the arguments in force when it runs, and
	// the values it sets are the defaults of what changes live)
	if (!C || !bEnvironmentReady)
	{
		return;
	}
	if (!bSettingsBase)
	{
		// the arguments it started with: written by BVE before the start, never while it runs
		ANSICHAR Buf[blf::kArgsBytes];
		FMemory::Memcpy(Buf, C->launchArgs, blf::kArgsBytes);
		Buf[blf::kArgsBytes - 1] = 0;
		SettingsArgs = UTF8_TO_TCHAR(Buf);
		bSettingsBase = true;
		const TMap<FString, FString> Base = ParseArgs(SettingsArgs);
		const float Now[] = {bTwilight ? 1.f : 0.f, FogScale, RouteLightGain, LampGain, SignalGain};
		for (int32 I = 0; I < UE_ARRAY_COUNT(ValueKeys); ++I)
		{
			if (!Base.Contains(ValueKeys[I]))
			{
				LiveDefaults.Add(ValueKeys[I], Now[I]);
			}
		}
	}

	// sequence lock with the DLL (uelink.cpp writeArgs): volatile reads with acquire fences, so that the
	// second read is a real read after the copy
	const volatile uint32& SharedSeq = C->settingsSeq;
	const uint32 Seq = SharedSeq;
	if (Seq == 0 || (Seq & 1) || Seq == SettingsDone)
	{
		return;
	}
	std::atomic_thread_fence(std::memory_order_acquire);
	ANSICHAR Buf[blf::kArgsBytes];
	FMemory::Memcpy(Buf, C->settingsArgs, blf::kArgsBytes);
	Buf[blf::kArgsBytes - 1] = 0;
	std::atomic_thread_fence(std::memory_order_acquire);
	if (SharedSeq != Seq)
	{
		return;  // rewritten while copying: the next frame
	}
	SettingsDone = Seq;
	const FString New = UTF8_TO_TCHAR(Buf);
	auto Answer = [C, Seq](uint32 Result)
	{
		*(volatile uint32*)&C->settingsResult = Result;
		std::atomic_thread_fence(std::memory_order_release);
		*(volatile uint32*)&C->settingsDone = Seq;
	};

	const TMap<FString, FString> Old = ParseArgs(SettingsArgs);
	const TMap<FString, FString> Neu = ParseArgs(New);
	TArray<FString> Changed;
	for (const TPair<FString, FString>& P : Old)
	{
		const FString* V = Neu.Find(P.Key);
		if (!V || !V->Equals(P.Value, ESearchCase::CaseSensitive))
		{
			Changed.Add(P.Key);
		}
	}
	for (const TPair<FString, FString>& P : Neu)
	{
		if (!Old.Contains(P.Key))
		{
			Changed.Add(P.Key);
		}
	}
	if (Changed.Num() == 0)
	{
		Answer(blf::SETTINGS_LIVE);
		return;
	}
	uint32 Kinds = 0;
	FString NeedsStart;
	for (const FString& K : Changed)
	{
		const uint32 Kind = LiveKind(K);
		// a value given at the start and taken out now: what it would be without it is not known here
		if (Kind == 0 || (Kind == LiveValue && !Neu.Contains(K) && !LiveDefaults.Contains(K)))
		{
			NeedsStart = K;
			break;
		}
		Kinds |= Kind;
	}
	const FString List = FString::Join(Changed, TEXT(" "));
	if (!NeedsStart.IsEmpty())
	{
		UE_LOG(LogBveSettings, Display, TEXT("settings %u: changed %s - %s needs a new start of the application"), Seq, *List, *NeedsStart);
		Answer(blf::SETTINGS_RESTART);
		return;
	}

	// The command line: the old arguments out, the new ones in. Every FParse::Value reads them from now on.
	const double T0 = FPlatformTime::Seconds();
	FString Line;
	for (const FString& T : Tokenize(FCommandLine::Get()))
	{
		const FString K = KeyOf(T);
		if (!Old.Contains(K) && !Neu.Contains(K))
		{
			Line += T + TEXT(" ");
		}
	}
	Line += New;
	FCommandLine::Set(*Line);
	SettingsArgs = New;

	if (Kinds & LiveValue)
	{
		auto Value = [&](const TCHAR* Key, float Fallback) -> float
		{
			if (const FString* V = Neu.Find(Key))
			{
				return FCString::Atof(**V);
			}
			const float* D = LiveDefaults.Find(Key);
			return D ? *D : Fallback;
		};
		bTwilight = Value(TEXT("-bltwilight="), 1.f) != 0.f;
		FogScale = FMath::Clamp(Value(TEXT("-blfogscale="), FogScale), 0.05f, 4.f);
		AppliedFogScale = -1.f;  // the fog material is set again (UpdateFogMaterial)
		RouteLightGain = Value(TEXT("-bllights="), RouteLightGain);
		LampGain = Value(TEXT("-bllampgain="), LampGain);
		SignalGain = Value(TEXT("-blsignalgain="), SignalGain);
	}
	if (Kinds & LiveScaling)
	{
		ApplyScaling();
	}
	if ((Kinds & (LiveWeather | LivePost | LiveVolumetric)) && bFeaturesReady)
	{
		if (Kinds & LiveWeather)
		{
			FeatureState.Weather.Empty();  // read again from the command line
		}
		FillFeatureState(0.f);
		if (Kinds & LiveWeather)
		{
			BveClouds::Reapply(FeatureState);
			BveRain::Reapply(FeatureState);
			WeatherSun = FeatureState.WeatherSun;
			if (!bKeepSky)
			{
				// the sky light's tint against the engine sky's colour, by the same helper as SetupEnvironment
				ApplyEngineSkyTint();
			}
		}
		if (Kinds & (LivePost | LiveVolumetric))
		{
			BveVolumetric::Reapply(FeatureState);
			BvePost::Reapply(FeatureState);
		}
	}
	UE_LOG(LogBveSettings, Display, TEXT("settings %u: applied while running (%.1f ms): %s"), Seq, (FPlatformTime::Seconds() - T0) * 1000.0, *List);
	Answer(blf::SETTINGS_LIVE);
}
