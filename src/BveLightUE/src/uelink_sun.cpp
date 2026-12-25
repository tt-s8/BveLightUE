// The sun by the time of day on the link (docs/SUN.md): the scenario in use, the heading window with its two
// exports for the settings assembly, the sun's place for the frame and the compass from the track.
#include "uelink.h"

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <mutex>
#include <string>

namespace bl {

// ---------------------------------------------------------------- sun by the time of day

// Replaces the route's fixed light direction by the sun's position for the time of day, when the
// scenario says which way the train faces at the start (docs/SUN.md).
//
// Our world starts with the camera at the origin looking along +z, so at the start the compass
// direction of +z is the heading from the scenario. A later world (after a jump or a view change
// the world is started anew) takes over the direction the camera had in the old one, or, with BVE's
// position and the map's curves, the direction the track has there (followTrack). (The route's
// light cannot serve as a compass: BVE keeps it fixed relative to the camera.)
//
// Called at the start of every frame that draws the scene, before any of its objects is looked at.
// A scenario load shows by the files BVE has read (a map, then models - scenario.cpp:
// scenarioLoadSeen), not by what the camera tracking makes of the picture: the frames of a loading
// screen never come here, and the same scenario loaded again may draw the same objects at the same
// places. The scenario and the world start over in this same frame. (The camera tracking may start
// one more world a frame or two later, when every model drawn is new; the scenario number in
// blf::Frame::world changes once.)
void UeLink::ensureScenario() {
    if (!scnLoaded_ || scenarioLoadSeen()) {
        const ScenarioInfo info = loadScenarioInfo();
        const bool same = scnLoaded_ && info.found && info.mapPath == scn_.mapPath && info.scenarioPath == scn_.scenarioPath;
        if (scnLoaded_) {
            forceNewWorld_ = "BVE has read a map file and models (a scenario was loaded)";
            forcedByScenario_ = true;
        }
        scnLoaded_ = true;  // ([Sun] keys: readSettings, at the start and after each change)
        // a scenario was loaded - another one or the same again: told to the application (blf::Frame::world),
        // which starts over with what it gathered along the route
        ++scnSerial_;
        {
            // Rules and signals of another scenario: nothing remembered from the last one holds. The
            // same scenario read again is taken the same way - its files may have been edited in
            // between (a heading, a rule), and its clock, compass and track fix start over as well
            // (review 2026-11-30: they went on from the last run, the sun stood wrong).
            // Every answer of lightsFor goes with them, and the meshes that are drawn again - BVE may keep
            // their buffers - are asked anew (MeshLook::scn against scnSerial_, just counted up; the
            // remembered draws are void by resolveEpoch_). The lamps found by their looks too: whether a
            // part is looked at at all, and with which condition, depends on the rules and the signal list.
            ++resolveEpoch_;
            meshLights_.clear();
            lightBuffers_.clear();
            ruleRejected_.clear();
            standIn_.clear();
            vbLamps_.clear();
            vbPainted_.clear();
            lampTextures_.clear();
            paintedTextures_.clear();
            scn_ = info;
            if (lampDumpOn_) dumpOpen();
            clockStart_ = nowSec();
            atsBaseValid_ = false;
            worldHeading_ = scn_.headingDeg;
            headingFromLight_ = !scn_.hasHeading;
            startLocValid_ = false;
            callsAtLoad_ = atsClock().calls;
            trackBaseValid_ = trackFixPending_ = false;
            log("track: %s", scn_.turnsFrom.c_str());
            log("scenario: %s | map: %s%s", scn_.scenarioPath.empty() ? "(not identified)" : narrow(scn_.scenarioPath).c_str(),
                scn_.found ? narrow(scn_.mapPath).c_str() : "(not identified)", same ? " (read again)" : "");
            // the date the sun uses: the settings' [Sun] Date, else the scenario's, else today's
            const int dateM = iniMonth_ ? iniMonth_ : scn_.month, dateD = iniMonth_ ? iniDay_ : scn_.day;
            const char* dateFrom = iniMonth_ ? " ([Sun] Date)" : scn_.hasDate ? "" : " (today)";
            if (sunMode_ == 2)
                log("sun by time of day: off ([Sun] ByTime = off)");
            else if (!scn_.hasHeading && !scn_.sunFromRoute && sunMode_ == 1)
                log("sun by time of day: on without a heading - at the start the sun stands where the route's light does (latitude %.3f, longitude %.3f, time zone %+.1f h, date %d/%d%s)",
                    scn_.latitudeDeg, scn_.longitudeDeg, scn_.zoneHours(), dateM, dateD, dateFrom);
            else if (scn_.hasHeading && !scn_.sunFromRoute)
                log("sun by time of day: heading %.1f, latitude %.3f, longitude %.3f, time zone %+.1f h%s, date %d/%d%s, start %02d:%02d:%02d (%s), settings from %s",
                    scn_.headingDeg, scn_.latitudeDeg, scn_.longitudeDeg, scn_.zoneHours(), scn_.hasTimeZone ? "" : " (from the longitude)", dateM, dateD,
                    dateFrom, (int)(scn_.startSec / 3600), (int)(scn_.startSec / 60) % 60,
                    (int)scn_.startSec % 60, scn_.startFromStations ? "station list" : scn_.hasStart ? "settings" : "default", scn_.settingsFrom.c_str());
            else
                log("sun by time of day: off (%s)", scn_.sunFromRoute ? "BveLightUE.Sun = route" : "the scenario has no BveLightUE.Heading");
            log("signals: %s", scn_.signalsFrom.empty() ? "no signal list" : scn_.signalsFrom.c_str());
            if (config().vrMode) log("vr hud: %s", scn_.hudFrom.empty() ? "no stops or speed limits read" : scn_.hudFrom.c_str());
            log("trains: %s", scn_.trainsFrom.empty() ? "the map names no train files" : scn_.trainsFrom.c_str());
            trainCarFiles_.clear();
            trainCarParts_ = trainCarPartsLogged_ = 0;
            signalMeshes_.clear();
            signalLights_.clear();
            log("rules: %zu for lights, %zu for materials (%s)", scn_.rules.lights.size(), scn_.rules.materials.size(),
                scn_.rulesFrom.empty() ? "no rules file" : scn_.rulesFrom.c_str());
            publishHeadingAsk();
            logFlush();
        }
    }
    applyHeadingAnswer();
    writeVrHud();
}

// The VR instrument HUD (docs/VR.md): see uelink.h. The next stop is the first Station.Put more
// than 5 m ahead (so the one just left does not stay "next" while standing at it, and the
// distance counts down through zero as the train reaches the stop position). The speed limit in
// force is the last SpeedLimit.Begin not yet ended; the next limit is the next Begin ahead. The
// signal aspects' limits are not known here and are not shown.
void UeLink::writeVrHud() {
    if (!ctrl_ || !config().vrMode) return;
    const double now = nowSec();
    if (now < hudNextAt_) return;
    hudNextAt_ = now + 0.1;
    blf::HudInfo hud{};
    const AtsClock ck = atsClock();
    if (ck.valid) {
        hud.flags |= blf::HUD_SPEED;
        hud.speedKmh = ck.speed;
        hud.locationM = ck.location;
        hud.timeMs = ck.timeMs;
        hud.powerNotch = ck.powerNotch;
        hud.brakeNotch = ck.brakeNotch;
        hud.reverser = ck.reverser;
        if (ck.powerNotch >= 0 || ck.brakeNotch >= 0) hud.flags |= blf::HUD_HANDLES;
        const auto& stops = scn_.stops;
        size_t next = stops.size();
        for (size_t i = 0; i < stops.size(); ++i)
            if (stops[i].dist > ck.location - 5.0) { next = i; break; }
        auto putName = [](char* dst, const std::wstring& name) {
            const std::string utf8 = narrow(name);
            const size_t n = std::min(utf8.size(), size_t(63));
            memcpy(dst, utf8.data(), n);
            dst[n] = 0;
        };
        if (next < stops.size()) {
            hud.flags |= blf::HUD_NEXT_STOP;
            hud.nextStopDistM = float(stops[next].dist - ck.location);
            putName(hud.station, stops[next].name);
            hud.arrSec = int32_t(stops[next].arrSec);
            hud.depSec = int32_t(stops[next].depSec);
            if (stops[next].arrSec >= 0 || stops[next].depSec >= 0) hud.flags |= blf::HUD_STOP_TIMES;
            if (next + 1 < stops.size()) {
                hud.flags |= blf::HUD_AFTER;
                putName(hud.afterStation, stops[next + 1].name);
                hud.afterArrSec = int32_t(stops[next + 1].arrSec);
            }
        }
        double inForce = -1;
        for (const auto& mark : scn_.speedLimits) {
            if (mark.dist <= ck.location) {
                inForce = mark.kmh;
            } else if (mark.kmh > 0 && !(hud.flags & blf::HUD_NEXT_LIMIT)) {
                hud.flags |= blf::HUD_NEXT_LIMIT;
                hud.nextLimitDistM = float(mark.dist - ck.location);
                hud.nextLimitKmh = float(mark.kmh);
            }
        }
        if (inForce > 0) {
            hud.flags |= blf::HUD_LIMIT;
            hud.speedLimitKmh = float(inForce);
        }
    }
    hud.seq = ++hudSeq_ * 2 - 1;  // odd while writing
    ctrl_->hud = hud;
    ctrl_->hud.seq = hud.seq + 1;  // even: whole
}

// ---------------------------------------------------------------- the heading window
//
// A scenario without a heading leaves the sun where the route's light is (docs/SUN.md). After such a
// load the settings assembly (BveLightUESettings.dll, Heading.cs - it runs on BVE's .NET runtime in this
// process) asks the player for the direction the train faces at the start: it polls BveLightUE_HeadingAsk
// about once a second, shows a small window of its own thread, writes the answer into the scenario's
// .bvelightue.ini (so that the next load has it) and hands it back through BveLightUE_HeadingAnswer, which
// the next frame takes over (applyHeadingAnswer). Nothing here waits for the window: BVE runs on.
namespace {
std::mutex g_headingMx;
uint32_t g_askSerial = 0;     // scenario load the window is to ask for; 0 = nothing to ask
std::wstring g_askText;       // key=value lines for the window
uint32_t g_answerSerial = 0;  // an answer for this load, not taken over yet (0 = none)
double g_answerDeg = 0;
}  // namespace

void withdrawHeadingAsk() {
    std::lock_guard<std::mutex> lk(g_headingMx);
    g_askSerial = 0;
    g_askText.clear();
}

void UeLink::publishHeadingAsk() {
    const bool ask = askHeading_ && sunMode_ != 2 && scn_.found && !scn_.hasHeading && !scn_.sunFromRoute && scn_.askHeading;
    std::lock_guard<std::mutex> lk(g_headingMx);
    g_answerSerial = 0;  // an answer for the scenario before does not count for this one
    g_askSerial = 0;
    g_askText.clear();
    if (!ask) {
        if (scn_.found && !scn_.hasHeading && !scn_.sunFromRoute)
            log("sun by time of day: no heading, not asked (%s)", sunMode_ == 2 ? "[Sun] ByTime = off" : !askHeading_ ? "[Sun] AskHeading = 0" : "AskHeading = no in the scenario's settings");
        return;
    }
    // one value per line: none of them can hold a line break (paths, a title, a station name)
    auto line = [](const wchar_t* k, const std::wstring& v) { return std::wstring(k) + L"=" + v + L"\n"; };
    g_askText = line(L"serial", std::to_wstring(scnSerial_)) + line(L"scenario", scn_.scenarioPath) + line(L"map", scn_.mapPath) +
                line(L"title", scn_.title) + line(L"station", scn_.firstStation) + line(L"file", scn_.headingFile) +
                line(L"route", scn_.routeFile) + line(L"fallback", scn_.headingFallback);
    g_askSerial = scnSerial_;
    log("sun by time of day: no heading - the heading window asks for one (it would be written to %s)", narrow(scn_.headingFile).c_str());
}

void UeLink::applyHeadingAnswer() {
    double deg;
    {
        std::lock_guard<std::mutex> lk(g_headingMx);
        if (!g_answerSerial) return;
        const bool mine = g_answerSerial == scnSerial_;
        g_answerSerial = 0;
        if (!mine) return;  // for a scenario loaded before this one (its file has the heading for the next load)
        deg = g_answerDeg;
    }
    const double kDeg = 180.0 / 3.14159265358979323846;
    deg = std::fmod(std::fmod(deg, 360.0) + 360.0, 360.0);
    // worldHeading_ began at the scenario's heading (0 when it gives none) and each new world added how far
    // the camera had turned (uetrack.cpp, newWorld): shifting it by the difference puts every world right.
    // A heading taken from the route's light ([Sun] ByTime = on) replaced it in whatever world was current:
    // then it is set as for the first world. Either way the track, when it can, sets it once more (below).
    const bool tookLight = sunMode_ == 1 && !headingFromLight_;
    worldHeading_ = tookLight ? deg : worldHeading_ + deg - scn_.headingDeg;
    scn_.hasHeading = true;
    scn_.headingDeg = deg;
    scn_.settingsFrom += std::string(scn_.settingsFrom.empty() ? "" : ", ") + "the heading window";
    headingFromLight_ = false;
    // with the map's curves and BVE's position at the start: followTrack at its next call (the base set here
    // is the compass direction where the map's turn is 0)
    trackBaseValid_ = trackFixPending_ = false;
    const bool byTrack = trackOn_ && startLocValid_ && !scn_.turns.s.empty();
    if (byTrack) {
        trackBase_ = deg - scn_.turns.at(startLoc_ - trackLag_) * kDeg;
        trackBaseValid_ = trackFixPending_ = true;
        trackFixCalls_ = 0;
    }
    log("sun by time of day: heading %.1f from the heading window%s", deg,
        byTrack ? " - the track sets the direction where the train is now" : tookLight ? " (no track to follow: right as long as the first world lasts)" : "");
}

void UeLink::sunByTime(blf::Frame& fr) {
    const double kRad = 3.14159265358979323846 / 180.0;
    const AtsClock ck = atsClock();
    if (ck.valid != clockFromAts_) {
        clockFromAts_ = ck.valid;
        if (ck.valid) log("clock: from the ATS plugin, %02d:%02d:%02d at %.0f m", ck.timeMs / 3600000, ck.timeMs / 60000 % 60, ck.timeMs / 1000 % 60, ck.location);
        else log(atsBaseValid_ ? "clock: the ATS plugin is silent - its last time is kept" : "clock: the ATS plugin is silent - the start time plus the time passed is used");
    }
    // On when the scenario says which way the train faces (BveLightUE.Heading), or when asked for
    // ([Sun] ByTime = on): then the heading is chosen so that at the first moment the sun stands at
    // the compass direction of the route's own light, and from there it moves with the clock.
    // where the train starts: the first fresh call of the plugin after the load (for a heading given later)
    if (!startLocValid_ && ck.valid && ck.calls > callsAtLoad_ + 1) startLoc_ = ck.location, startLocValid_ = true;
    sunActive = sunMode_ != 2 && !scn_.sunFromRoute && (sunMode_ == 1 || (scn_.found && scn_.hasHeading));
    if (!sunActive) return;

    // The time of day: BVE's own clock when the vehicle has an ATS plugin (it follows jumps to
    // other stations, pauses and fast forward); else the start time plus the time that has passed.
    double t = scn_.startSec + iniOffsetMin_ * 60.0 + (nowSec() - clockStart_) * scn_.timeScale * iniTimeScale_;
    // Once the plugin has given the time in this run, its last value is kept while it is silent (a
    // pause, a menu): falling back to the start time plus the time passed made the sun jump.
    if (ck.valid || (atsBaseValid_ && ck.calls > 0)) {
        const double scale = scn_.timeScale * iniTimeScale_;
        if (!atsBaseValid_) atsBase_ = ck.timeMs / 1000.0, atsBaseValid_ = true;
        t = atsBase_ + (ck.timeMs / 1000.0 - atsBase_) * scale + iniOffsetMin_ * 60.0;
    }
    t = std::fmod(std::fmod(t, 86400.0) + 86400.0, 86400.0);
    double el, az;
    sunPosition(scn_, t, &el, &az, iniMonth_, iniDay_);
    if (headingFromLight_) {
        const double lx = -fr.sunDir[0], lz = -fr.sunDir[2];  // towards the route's light, in our world
        if (fr.hasSun && lx * lx + lz * lz > 0.0025) {
            // at the scenario's own time: a time offset then moves the sun away from the route's light
            double el0, az0;
            sunPosition(scn_, std::fmod(std::fmod(t - iniOffsetMin_ * 60.0, 86400.0) + 86400.0, 86400.0), &el0, &az0, iniMonth_, iniDay_);
            worldHeading_ = az0 - std::atan2(lx, lz) / kRad;
            headingFromLight_ = false;
            log("sun by time of day: heading %.1f taken from the route's light (sun at azimuth %.1f, elevation %.1f now)", worldHeading_, az, el);
        } else if (!fr.hasSun) {
            headingFromLight_ = false;  // a route without a light: the heading stays 0
        }
    }
    if (trackOn_) followTrack(ck);
    const double th = (az - worldHeading_) * kRad, ce = std::cos(el * kRad);
    fr.sunDir[0] = (float)(-std::sin(th) * ce);
    fr.sunDir[1] = (float)(-std::sin(el * kRad));
    fr.sunDir[2] = (float)(-std::cos(th) * ce);
    fr.hasSun = 1;
    fr.sunByTime = 1;
    fr.sunElevationDeg = (float)el;
    fr.timeOfDaySec = (float)t;
    sunElevation = el;
    sunAzimuth = az;
    timeOfDay = t;
}

// The train's compass direction from the track. Once the heading is known (BveLightUE.Heading, or taken
// from the route's light), the compass direction where the map's turn is 0 follows from the camera:
// the camera looks along the track, so its compass direction is worldHeading_ + its yaw in our world.
// From then on, at BVE's position s, the camera faces trackBase_ + turn(s), so our world's +z faces
// that minus the camera's yaw. A new world (a jump to another station; nothing carries the old one
// over) takes that at once; while driving, the slow drift of the camera tracking is taken out.
// Without BVE's position (no ATS plugin) or without curves in the map nothing changes.
void UeLink::followTrack(const AtsClock& ck) {
    const double kDeg = 180.0 / 3.14159265358979323846;
    if (trackResets != trackResetsSeen_) {
        trackResetsSeen_ = trackResets;
        trackFixPending_ = true;
        trackFixCalls_ = ck.calls;
    }
    // two calls of the plugin after the new world started: BVE's position is the new one
    if (scn_.turns.s.empty() || headingFromLight_ || !ck.valid || ck.calls < trackFixCalls_ + 2) return;
    const double camYaw = std::atan2(viewInv_[8], viewInv_[10]) * kDeg;
    const double turn = scn_.turns.at(ck.location - trackLag_) * kDeg;
    if (!trackBaseValid_) {
        trackBase_ = worldHeading_ + camYaw - turn;
        trackBaseValid_ = true;
        trackFixPending_ = false;
        log("track: the train faces %.1f at %.0f m (the map's turn there %.1f): compass from the track from now on", worldHeading_ + camYaw,
            ck.location, turn);
        return;
    }
    const double want = trackBase_ + turn - camYaw;
    const double err = want - worldHeading_ - 360.0 * std::floor((want - worldHeading_ + 180.0) / 360.0);
    if (trackFixPending_) {
        trackFixPending_ = false;
        log("track: new world at %.0f m: heading %.1f from the track (%.1f from the camera's turn, off by %.1f)", ck.location, worldHeading_ + err,
            worldHeading_, err);
        worldHeading_ += err;
        return;
    }
    // Drift: small differences only, while moving (a look around in the cab turns the camera but not
    // the track - that is no drift), taken out over half a minute so that the sun does not visibly move.
    const double now = nowSec(), dt = std::min(now - trackDriftAt_, 0.5);
    trackDriftAt_ = now;
    if (ck.speed > 5.0f && std::fabs(err) < 5.0 && dt > 0) worldHeading_ += err * dt / 30.0;
    if (trackLogSec_ > 0 && now - trackLogAt_ >= trackLogSec_) {
        trackLogAt_ = now;
        // turn and cam compared between two lines of the same world: how well the map's curves match
        log("track: s=%.1f turn=%.2f cam=%.2f hdg=%.2f err=%.2f v=%.0f world=%u", ck.location, turn, camYaw, worldHeading_, err, ck.speed, trackResets);
    }
}

}  // namespace bl

// The heading window (BveLightUESettings.dll, P/Invoke by module name; see publishHeadingAsk). Returns the
// scenario load to ask for (0 = nothing to ask); buf gets its key=value lines (at most size - 1 characters).
extern "C" __declspec(dllexport) unsigned WINAPI BveLightUE_HeadingAsk(wchar_t* buf, int size) {
    std::lock_guard<std::mutex> lk(bl::g_headingMx);
    if (buf && size > 0) {
        const size_t n = bl::g_askSerial ? std::min(bl::g_askText.size(), (size_t)size - 1) : 0;
        if (n) wmemcpy(buf, bl::g_askText.c_str(), n);
        buf[n] = 0;
    }
    return bl::g_askSerial;
}

// The window's answer for load `serial`: give = 1 with a heading in degrees (taken over at the next
// frame), 0 = none (not now, or never for this route). Either way the window does not ask again for it.
extern "C" __declspec(dllexport) void WINAPI BveLightUE_HeadingAnswer(unsigned serial, int give, double deg) {
    {
        std::lock_guard<std::mutex> lk(bl::g_headingMx);
        if (serial == 0 || serial != bl::g_askSerial) return;
        bl::g_askSerial = 0;
        bl::g_askText.clear();
        if (give && std::isfinite(deg)) bl::g_answerSerial = serial, bl::g_answerDeg = deg;
    }
    bl::log("sun by time of day: the heading window answered %s", give ? "with a heading" : "without one");
    bl::logFlush();
}
