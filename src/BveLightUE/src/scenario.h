// Which scenario BVE has loaded, and the BveLightUE settings that belong to it.
//
// BVE reads its scenario, map and station list files through CreateFileW. BveLightUE notes the
// names of the text files it opens (a jump slot of kernel32 is redirected in memory; nothing on
// disk is changed) and reads the same files again to find:
//   - the scenario file and the map file in use
//   - the time of day the scenario starts at (first row with a time of the station list the map loads)
//   - BveLightUE's own settings, written by the author of the scenario (see docs/SUN.md):
//       in the scenario file, as comment lines:   ;BveLightUE.Heading = 350
//       or in a file next to it:                  <scenario file name>.bvelightue.ini
//       or next to the map file:                  <map file name>.bvelightue.ini
//       or, written by the heading window when the scenario's folder cannot be written to, in
//       BveLightUEScenarios\<scenario file name>_<hash of its path>.bvelightue.ini next to this DLL
//     each key from the first of these places that has it (the scenario file first)
#pragma once
#include "panel.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bl {

// Rules that give structures of a route a light or change how a texture is shown (docs/LIGHTS.md).
// They are matched against file names: of the structure (.x) for lights, of the texture for materials.
struct LightRule {
    std::wstring pattern;         // lower case, with * and ?
    bool spot = false;
    float color[3] = {1.0f, 0.95f, 0.86f};
    float intensity = 300;        // 0 = no light (to exclude files a wider pattern would catch)
    float radius = 18;            // metres
    float offset[3] = {0, 0, 0};  // from the centre of the structure, metres (x right, y up, z ahead)
    float dir[3] = {0, -1, 0};    // spot lights: where it points, in the structure's axes
    float cone = 60;              // spot lights: half angle, degrees
    bool shadow = false;
    bool general = false;         // from bvelightue-rules.ini: matched by a usual file name only, weak evidence
};
struct MaterialRule {
    std::wstring pattern;
    float emissive = 0;           // glow: this much of the texture's own colour is added as light
    float brightness = 1;         // multiplies the colour
    int shadow = -1;              // 0 = casts no shadow, 1 = casts one, -1 = as usual
};
struct Rules {
    std::vector<LightRule> lights;
    std::vector<MaterialRule> materials;
    const LightRule* lightFor(const std::wstring& path) const;
    const MaterialRule* materialFor(const std::wstring& path) const;
};

// How the own track turns along the route, from the map's curve statements (Curve.Begin / End /
// BeginTransition / Interpolate, Legacy.Curve, Legacy.Turn). Nodes in distance order; between two nodes
// the curvature changes linearly, a step is two nodes at the same distance.
struct TrackTurns {
    std::vector<double> s, k, a;  // distance (m), curvature there (1/m, + = to the right), turn so far (radians, + = clockwise)
    // Turn of the track at a distance since the first curve statement, radians (+ = to the right).
    double at(double dist) const;
};

// One stop of the route (the VR instrument HUD, docs/VR.md): where the map puts it
// (Station[key].Put at that distance) and what the station list says of it. arrSec / depSec are
// seconds of the day, -1 when the list has no such time (a passing station, or no list row).
struct StationStop {
    double dist = 0;        // metres along the track
    std::wstring key, name;
    double arrSec = -1, depSec = -1;
};
// One SpeedLimit.Begin (kmh > 0) or SpeedLimit.End (kmh = -1) of the map, at its distance.
struct SpeedLimitMark {
    double dist = 0;
    double kmh = -1;
};

struct ScenarioInfo {
    Rules rules;                  // of the scenario, the map and bvelightue-rules.ini, in that order
    std::string rulesFrom;
    bool found = false;           // a map file was identified
    std::wstring scenarioPath;    // empty when the scenario file could not be told apart
    std::wstring mapPath;
    std::string settingsFrom;     // where the BveLightUE settings were read from, for the log
    std::wstring title;           // the scenario file's Title, for the heading window
    std::wstring firstStation;    // name in the first row with a time of the station list (where the train starts)
    // Where the heading window (BveLightUESettings.dll, Heading.cs) writes: the scenario's own .bvelightue.ini
    // (the map's when the scenario file is not known), the map's for "do not ask for this route", and a
    // file in BveLightUE's own folder (BveLightUEScenarios) for a scenario folder that cannot be written to.
    // All three are read as settings, see loadScenarioInfo.
    std::wstring headingFile, routeFile, headingFallback;

    bool hasHeading = false;
    double headingDeg = 0;        // compass direction the train faces at the start (0 = north, 90 = east)
    // Not given: the place is the origin of the Japanese geodetic datum (Azabudai, Tokyo:
    // 35 39 29.1572 N, 139 44 28.8869 E), the date is today's (the computer's own date when the
    // scenario is read), and the clock is the zone time of the longitude (+9 h there).
    double latitudeDeg = 35.658099, longitudeDeg = 139.741358;
    bool hasTimeZone = false;
    double timeZoneHours = 0;     // as given (BveLightUE.TimeZone); zoneHours() is what is used
    double zoneHours() const { return hasTimeZone ? timeZoneHours : (double)(long long)(longitudeDeg / 15.0 + (longitudeDeg < 0 ? -0.5 : 0.5)); }
    bool hasDate = false;
    int month = 0, day = 0;       // 0: not given - today's date is used (loadScenarioInfo, sunPosition)
    bool hasStart = false;
    double startSec = 12 * 3600;  // time of day at the start of the scenario, seconds
    bool startFromStations = false;
    double timeScale = 1;
    bool sunFromRoute = false;    // BveLightUE.Sun = route: keep the light of the route file
    bool askHeading = true;       // BveLightUE.AskHeading = no: the heading window does not ask for this scenario / route
    int wiperPanel = -1;          // BveLightUE.WiperPanel: index of the ATS panel value that is the vehicle's wiper position (-1: not given)
    std::wstring vehiclePath;     // the vehicle file in use (the scenario's Vehicle; of several, the one BVE opened); empty: not known
    std::string vehicleFrom;      // how it was told (or why not), for the log
    // Structures the map's signal list names: normalised full path of a structure file (normalizePath)
    // -> 1 = signal head, 2 = glow of a signal. Empty when the map loads no signal list.
    std::unordered_map<std::wstring, uint8_t> signalModels;
    std::string signalsFrom;      // the signal list read and what was found in it, for the log
    // Structures that are cars of the map's other trains, as the map itself declares them: its Train.Add /
    // Train[key].Load statements name train files, a train file lists structure keys, the map's structure
    // lists give their files. Normalised full paths, as signalModels' keys. Empty when the map has no
    // other trains. (BVE authors also build level crossing lamps, ships and cars on the road as "trains":
    // those are in here as well.)
    std::unordered_set<std::wstring> trainModels;
    std::string trainsFrom;       // the train files read and what was found in them, for the log
    TrackTurns turns;             // empty when the map has no curves (or could not be read)
    std::string turnsFrom;        // what was read and skipped, for the log
    // For the VR instrument HUD (docs/VR.md), in distance order: the stops the map puts
    // (Station[key].Put, named and timed from the station list) and its speed limit marks
    // (SpeedLimit.Begin/End). Empty when the map has none (or could not be read). The signal
    // aspects' limits (Section.SetSpeedLimit) are not in here: which aspect shows is not known.
    std::vector<StationStop> stops;
    std::vector<SpeedLimitMark> speedLimits;
    std::string hudFrom;          // what was found, for the log
};

void installFileHook();

// The clock of the running scenario, as BVE passes it to the vehicle's ATS plugin every frame
// (see installAtsHook in atshook.cpp). valid: the plugin was called within the last two seconds.
struct AtsClock {
    bool valid = false;
    int timeMs = 0;        // time of day, milliseconds
    double location = 0;   // position along the track, metres
    float speed = 0;       // km/h
    uint32_t calls = 0;    // how often the plugin has been called so far
    // how often BVE has called the plugin's Initialize so far: the ATS plugin interface's call for a vehicle set
    // anew - at the start of a scenario and on every jump (to a station, by distance), where the clock jumps
    uint32_t inits = 0;
    // the mascon's notches as BVE tells them to the plugin (SetPower / SetBrake / SetReverser;
    // the brake also from Initialize): -1 / -2 until told. For the VR HUD (docs/VR.md).
    int powerNotch = -1, brakeNotch = -1, reverser = -2;
};
void installAtsHook();
AtsClock atsClock();
// Whether a vehicle's ATS plugin whose Elapse is watched is loaded now (a scenario without one has no clock
// of this kind; the plugin of the scenario before is unloaded with it).
bool atsPluginLoaded();
// The panel file the scenario's vehicle file names (its Panel line, relative to the vehicle file) and its
// needles moved by ATS panel values (panel.h). read: the panel file was read; note: why not, or what it
// holds, for the log. Read with the encoding handling of every BVE file here (its header, else UTF-8 or
// Shift_JIS).
struct VehiclePanel {
    bool read = false;
    std::wstring path;     // empty: not known
    std::string note;
    std::vector<PanelNeedle> needles;
    PanelThis panelThis;   // its [This]: the base picture and the numbers that place the panel
    std::vector<PanelSection> sections;  // every section (the rain on the glass finds the panel's place by some)
};
VehiclePanel readVehiclePanel(const ScenarioInfo& scn);
// An image file as a needle of that panel file names it (DaytimeImage, NighttimeImage; relative to the panel
// file's folder unless absolute), in normalizePath's form - the form the renderer compares the files BVE loads
// textures from with. Empty: none written (or no panel file).
std::wstring panelImagePath(const VehiclePanel& vp, const std::wstring& written);
// Known wiper plugins of the scenario's vehicle (a table in scenario.cpp, kKnownWipers): a hint only - which of
// several wiper indices of the panel to take, and the log. A plugin alone never chooses an index. Candidates are
// the DLLs the vehicle file names (Ats, Ats32, Ats64), the DLLs plugin loaders next to them list
// (detailmodules.txt, MetropiLoader.ini), and the modules loaded in this process whose file lies in the
// vehicle's folder tree. Names, version resources (metadata) and the plugins' settings files are read - nothing
// of a DLL is run or decoded.
struct WiperOutput {
    int panel = -1;
    double minimum = 0, maximum = 0;  // the values at rest .. at the far end (equal: not known) - the log's text only
};
struct WiperHint {
    std::string kind;      // the table row's name
    std::wstring dll;
    std::vector<WiperOutput> outputs;
    std::string text;      // for the log
};
struct WiperHints {
    std::vector<WiperHint> found;
    std::string note;      // what was looked at, or why nothing, for the log
};
WiperHints findWiperPlugins(const ScenarioInfo& scn);
// BVE has read a map file and then models since the last call of loadScenarioInfo: it loaded a scenario.
// The newest such pair counts, also when more maps were read after it (the list window).
bool scenarioLoadSeen();
// Reads the map in use once with the files it includes (one walk, file names evaluated like any
// value of the map language): signalModels / signalsFrom from its Signal.Load and Structure.Load,
// trainModels / trainsFrom from its Train statements and Structure.Load, turns / turnsFrom from its
// curves, the start time from its Station.Load. Missing or broken files leave them empty.
ScenarioInfo loadScenarioInfo();

// Lower case, backslashes, "." and ".." resolved, no trailing separator: the form of signalModels' keys.
std::wstring normalizePath(const std::wstring& path);

// Sun position: elevation above the horizon and compass azimuth (clockwise from north), degrees.
// month, day: a date to use instead of the scenario's (the settings' [Sun] Date); 0 = the scenario's
void sunPosition(const ScenarioInfo& s, double timeOfDaySec, double* elevationDeg, double* azimuthDeg, int month = 0, int day = 0);
// A date as BveLightUE.Date and [Sun] Date take it: 2019-03-16 or 3-16 (also with / or .). False when it is
// not one (an empty text included); month and day are then left as they were.
bool parseMonthDay(const std::wstring& text, int* month, int* day);

}  // namespace bl
