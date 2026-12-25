#include "common.h"
#include "scenario.h"

#include <psapi.h>
#pragma comment(lib, "version.lib")

#include <algorithm>
#include <cmath>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bl {
namespace {

using PFN_CreateFileW = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
PFN_CreateFileW g_realCreateFileW = nullptr;

// Every file open noted gets the next sequence number (g_seq), so the numbers give the order BVE read
// the files in. A run of model reads (.x) is noted once, at its first model: g_runStart, and a marker
// (an empty key) in g_fresh.
struct Opened {
    uint64_t last = 0;       // the last open
    uint64_t beforeRun = 0;  // the last open before the newest model run began (g_runStart); 0 = none
};
std::mutex g_mutex;
std::unordered_map<std::wstring, Opened> g_opened;  // full path, lower case -> its opens
uint64_t g_seq = 0;
std::vector<std::pair<uint64_t, std::wstring>> g_fresh;  // noted since they were last looked at (takeFresh): sequence number, key ("" = a model run began)
uint64_t g_modelSeq = 0;     // the newest open of a model file (.x)
uint64_t g_runStart = 0;     // the first model of the newest model run
uint64_t g_mapSeq = 0;       // the newest open of a map file among those looked at
uint64_t g_pairSeq = 0;      // the newest map looked at that models were read after: the newest scenario load
uint64_t g_loadSeenSeq = 0;  // g_pairSeq when loadScenarioInfo ran last
thread_local bool t_own = false;  // BveLightUE itself is reading: do not note it

std::wstring lower(std::wstring s) {
    for (wchar_t& c : s) c = (wchar_t)towlower(c);
    return s;
}

std::wstring fullPath(const std::wstring& p) {
    wchar_t buf[1024];
    DWORD n = GetFullPathNameW(p.c_str(), 1024, buf, nullptr);
    return (n > 0 && n < 1024) ? std::wstring(buf, n) : p;
}

HANDLE WINAPI Hook_CreateFileW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE tmpl) {
    HANDLE h = g_realCreateFileW(name, access, share, sa, disp, flags, tmpl);
    if (!t_own && h != INVALID_HANDLE_VALUE && name && (access & GENERIC_READ) && disp == OPEN_EXISTING) {
        const size_t len = wcslen(name);
        if (len > 2 && _wcsicmp(name + len - 2, L".x") == 0) {
            std::lock_guard<std::mutex> lock(g_mutex);
            const bool runStarts = g_modelSeq != g_seq;  // another file was noted since the last model
            g_modelSeq = ++g_seq;
            if (runStarts) {
                g_runStart = g_modelSeq;
                if (g_fresh.size() < 60000) g_fresh.push_back({g_modelSeq, std::wstring()});  // (room kept for these markers)
            }
        } else if (len > 4 && len < 1000 && (_wcsicmp(name + len - 4, L".txt") == 0 || _wcsicmp(name + len - 4, L".csv") == 0)) {
            std::wstring key = lower(fullPath(name));
            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_opened.size() < 50000) {
                Opened& o = g_opened[key];
                if (o.last && o.last < g_runStart) o.beforeRun = o.last;  // (o.last >= g_runStart: beforeRun already counts from this run)
                o.last = ++g_seq;
                if (g_fresh.size() < 50000) g_fresh.push_back({g_seq, std::move(key)});
            }
        }
    }
    return h;
}

struct OwnRead {
    OwnRead() { t_own = true; }
    ~OwnRead() { t_own = false; }
};

// The charset a BVE file names after ':' on its first line ("BveTs Map 2.02:shift_jis"), as a code
// page; 0 when it names none or one we do not know.
UINT headerCodePage(const char* p, int len) {
    std::string head;
    for (int i = 0; i < len && i < 200 && p[i] != '\r' && p[i] != '\n'; ++i) head += (char)tolower((unsigned char)p[i]);
    const size_t colon = head.find(':');
    if (colon == std::string::npos) return 0;
    size_t a = colon + 1;
    while (a < head.size() && (head[a] == ' ' || head[a] == '\t')) ++a;
    size_t b = a;
    while (b < head.size() && (isalnum((unsigned char)head[b]) || head[b] == '_' || head[b] == '-')) ++b;
    const std::string cs = head.substr(a, b - a);  // lists may pad the header with commas: "...:utf-8,,,"
    if (cs == "utf-8" || cs == "utf8") return CP_UTF8;
    if (cs == "shift_jis" || cs == "shift-jis" || cs == "sjis" || cs == "x-sjis" || cs == "cp932" || cs == "ms932" || cs == "windows-31j")
        return 932;
    return 0;
}

bool readBytes(const std::wstring& path, std::string* bytes, size_t maxBytes) {
    OwnRead own;
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0 && bytes->size() < maxBytes) bytes->append(buf, n);
    fclose(f);
    return true;
}

bool isUtf16(const std::string& b) { return b.size() >= 2 && (uint8_t)b[0] == 0xFF && (uint8_t)b[1] == 0xFE; }

// Bytes without BOM to text. cp 932 (a Shift-JIS header is believed: a short Shift-JIS text can happen
// to be valid UTF-8) or CP_UTF8 (a BOM) are used as they are; otherwise UTF-8 when the bytes are valid
// UTF-8, else Shift-JIS.
void decodeText(const char* p, int len, UINT cp, std::wstring* out) {
    int w = 0;
    if (cp != 932 && cp != CP_UTF8) {
        cp = CP_UTF8;
        w = len ? MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, p, len, nullptr, 0) : 0;
        if (len && w == 0) cp = 932;
    }
    if (len && w == 0) w = MultiByteToWideChar(cp, 0, p, len, nullptr, 0);
    out->resize(w);
    if (w) MultiByteToWideChar(cp, 0, p, len, out->data(), w);
}

// Whole file as text. BVE's files are UTF-8 or Shift-JIS (a few UTF-16).
bool readText(const std::wstring& path, std::wstring* out, size_t maxBytes = 8 << 20) {
    std::string bytes;
    if (!readBytes(path, &bytes, maxBytes)) return false;
    if (isUtf16(bytes)) {
        out->assign((const wchar_t*)(bytes.data() + 2), (bytes.size() - 2) / 2);
        return true;
    }
    const char* p = bytes.data();
    int len = (int)bytes.size();
    if (len >= 3 && (uint8_t)p[0] == 0xEF && (uint8_t)p[1] == 0xBB && (uint8_t)p[2] == 0xBF) p += 3, len -= 3;
    decodeText(p, len, headerCodePage(p, len) == 932 ? 932 : 0, out);
    return true;
}

enum Kind { K_OTHER, K_SCENARIO, K_MAP, K_STATIONS };

Kind kindOf(const std::wstring& path) {
    OwnRead own;
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return K_OTHER;
    char buf[160] = {};
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    std::string head;
    for (size_t i = 0; i < n; ++i)
        if (buf[i] != 0) head += (char)tolower((unsigned char)buf[i]);  // dropping zero bytes makes UTF-16 readable too
    const size_t eol = head.find_first_of("\r\n");
    if (eol != std::string::npos) head.resize(eol);
    if (head.find("bvets scenario") != std::string::npos) return K_SCENARIO;
    if (head.find("bvets station list") != std::string::npos) return K_STATIONS;
    if (head.find("bvets map") != std::string::npos) return K_MAP;
    return K_OTHER;
}

std::wstring trim(const std::wstring& s) {
    size_t a = 0, b = s.size();
    while (a < b && iswspace(s[a])) ++a;
    while (b > a && iswspace(s[b - 1])) --b;
    return s.substr(a, b - a);
}

std::vector<std::wstring> lines(const std::wstring& text) {
    std::vector<std::wstring> out;
    size_t a = 0;
    while (a <= text.size()) {
        size_t b = text.find_first_of(L"\r\n", a);
        if (b == std::wstring::npos) b = text.size();
        out.push_back(text.substr(a, b - a));
        a = b + 1;
    }
    return out;
}

std::wstring dirOf(const std::wstring& path) {
    const size_t p = path.find_last_of(L"\\/");
    return p == std::wstring::npos ? L"" : path.substr(0, p + 1);
}

bool parseTime(const std::wstring& v, double* sec) {
    int h = 0, m = 0, s = 0;
    const int n = swscanf(v.c_str(), L"%d:%d:%d", &h, &m, &s);
    if (n < 2 || h < 0 || h > 47 || m < 0 || m > 59 || s < 0 || s > 59) return false;
    *sec = h * 3600.0 + m * 60.0 + s;
    return true;
}

// One "Key = value" setting. Returns true when the key is one of BveLightUE's.
bool applySetting(ScenarioInfo& s, std::wstring key, const std::wstring& value) {
    key = lower(trim(key));
    static const std::wstring kPrefix = L"bvelightue.";  // its length is taken from the text, not written as a number
    if (key.rfind(kPrefix, 0) == 0) key = key.substr(kPrefix.size());
    const std::wstring v = trim(value);
    if (v.empty()) return false;
    double d = _wtof(v.c_str());
    if (key == L"heading") {
        s.headingDeg = d;
        s.hasHeading = true;
    } else if (key == L"latitude") {
        s.latitudeDeg = d;
    } else if (key == L"longitude") {
        s.longitudeDeg = d;
    } else if (key == L"timezone") {
        s.timeZoneHours = d;
        s.hasTimeZone = true;
    } else if (key == L"timescale") {
        if (d > 0) s.timeScale = d;
    } else if (key == L"date") {
        if (parseMonthDay(v, &s.month, &s.day)) s.hasDate = true;
    } else if (key == L"starttime") {
        double t;
        if (parseTime(v, &t)) s.startSec = t, s.hasStart = true, s.startFromStations = false;
    } else if (key == L"sun") {
        s.sunFromRoute = lower(v) == L"route" || lower(v) == L"fixed" || lower(v) == L"off";
    } else if (key == L"askheading") {
        const std::wstring l = lower(v);
        s.askHeading = !(l == L"no" || l == L"0" || l == L"off" || l == L"false");
    } else if (key == L"wiperpanel") {
        const int i = _wtoi(v.c_str());
        s.wiperPanel = i >= 0 && i <= 255 ? i : -1;
    } else {
        return false;
    }
    return true;
}

// Settings written as comment lines of a BVE file (";BveLightUE.Heading = 350") or as plain lines
// of a .bvelightue.ini file. Returns the number of settings found.
int readSettings(ScenarioInfo& s, const std::wstring& text, bool commentsOnly) {
    int count = 0;
    for (const std::wstring& raw : lines(text)) {
        std::wstring l = trim(raw);
        size_t i = 0;
        while (i < l.size() && (l[i] == L';' || l[i] == L'#' || l[i] == L'/' || iswspace(l[i]))) ++i;
        const bool comment = i > 0;
        l = l.substr(i);
        const bool prefixed = lower(l).rfind(L"bvelightue.", 0) == 0;
        if (commentsOnly ? !(comment && prefixed) : (comment && !prefixed)) continue;
        if (!l.empty() && l[0] == L'[') continue;
        const size_t eq = l.find(L'=');
        if (eq == std::wstring::npos) continue;
        std::wstring value = l.substr(eq + 1);
        const size_t sc = value.find(L';');  // a trailing ';' as in map files, or a comment
        if (sc != std::wstring::npos) value.resize(sc);
        if (applySetting(s, l.substr(0, eq), value)) ++count;
    }
    return count;
}

// A path that starts with a drive ("C:...") or two backslashes (a network path), longer than two characters:
// the test for file names in scenario, vehicle, panel and plugin loader files. Stricter than isAbsolute (below,
// for the file names of the map and the lists it loads): "C:" alone, one leading backslash and a leading slash
// do not count here.
bool isDriveOrUnc(const std::wstring& p) { return p.size() > 2 && (p[1] == L':' || (p[0] == L'\\' && p[1] == L'\\')); }

// The files a scenario file names in "Route = a.txt * 1 | b.txt * 2" (key "route": the maps; "vehicle":
// the vehicles), as full lower-case paths.
std::vector<std::wstring> routesOf(const std::wstring& scenarioPath, const std::wstring& text, const wchar_t* key = L"route") {
    std::vector<std::wstring> out;
    for (const std::wstring& raw : lines(text)) {
        const std::wstring l = trim(raw);
        const size_t eq = l.find(L'=');
        if (eq == std::wstring::npos || lower(trim(l.substr(0, eq))) != key) continue;
        std::wstring rest = l.substr(eq + 1);
        size_t a = 0;
        while (a <= rest.size()) {
            size_t b = rest.find(L'|', a);
            if (b == std::wstring::npos) b = rest.size();
            std::wstring one = rest.substr(a, b - a);
            const size_t star = one.find(L'*');
            if (star != std::wstring::npos) one.resize(star);
            one = trim(one);
            if (!one.empty()) {
                out.push_back(lower(fullPath(isDriveOrUnc(one) ? one : dirOf(scenarioPath) + one)));
            }
            a = b + 1;
        }
    }
    return out;
}

bool wildcard(const wchar_t* p, const wchar_t* t) {
    for (; *p; ++p, ++t) {
        if (*p == L'*') {
            while (*p == L'*') ++p;
            if (!*p) return true;
            for (; *t; ++t)
                if (wildcard(p, t)) return true;
            return false;
        }
        if (!*t || (*p != L'?' && *p != *t)) return false;
    }
    return !*t;
}

// A pattern without a folder is matched against the file name, one with a folder against the end of the path.
bool matches(const std::wstring& pattern, const std::wstring& path) {
    std::wstring low = lower(path);
    std::replace(low.begin(), low.end(), L'/', L'\\');
    if (pattern.find(L'\\') == std::wstring::npos) {
        const size_t cut = low.find_last_of(L'\\');
        return wildcard(pattern.c_str(), cut == std::wstring::npos ? low.c_str() : low.c_str() + cut + 1);
    }
    return wildcard((L"*" + pattern).c_str(), low.c_str());
}

void floats(const std::wstring& v, float* out, int n, float scale = 1) {
    size_t a = 0;
    for (int i = 0; i < n && a <= v.size(); ++i) {
        size_t b = v.find(L',', a);
        if (b == std::wstring::npos) b = v.size();
        out[i] = (float)_wtof(v.substr(a, b - a).c_str()) * scale;
        a = b + 1;
    }
}

// [Light <pattern>] and [Material <pattern>] sections of a rules file. Returns how many were read.
int readRules(Rules& rules, const std::wstring& text) {
    int count = 0;
    LightRule* light = nullptr;
    MaterialRule* mat = nullptr;
    // rules of one file keep their order; files read later come after (the first match wins)
    for (const std::wstring& raw : lines(text)) {
        const std::wstring l = trim(raw);
        if (l.empty() || l[0] == L';' || l[0] == L'#') continue;
        if (l[0] == L'[') {
            light = nullptr;
            mat = nullptr;
            const size_t end = l.find(L']');
            const std::wstring head = trim(l.substr(1, end == std::wstring::npos ? std::wstring::npos : end - 1));
            const size_t sp = head.find_first_of(L" \t");
            if (sp == std::wstring::npos) continue;
            const std::wstring kind = lower(head.substr(0, sp));
            std::wstring pattern = lower(trim(head.substr(sp + 1)));
            std::replace(pattern.begin(), pattern.end(), L'/', L'\\');
            if (pattern.empty()) continue;
            if (kind == L"light") {
                rules.lights.emplace_back();
                light = &rules.lights.back();
                light->pattern = pattern;
                ++count;
            } else if (kind == L"material") {
                rules.materials.emplace_back();
                mat = &rules.materials.back();
                mat->pattern = pattern;
                ++count;
            }
            continue;
        }
        const size_t eq = l.find(L'=');
        if (eq == std::wstring::npos || (!light && !mat)) continue;
        const std::wstring key = lower(trim(l.substr(0, eq)));
        std::wstring v = l.substr(eq + 1);
        const size_t sc = v.find(L';');
        if (sc != std::wstring::npos) v.resize(sc);
        v = trim(v);
        const float f = (float)_wtof(v.c_str());
        if (light) {
            if (key == L"type") light->spot = lower(v) == L"spot";
            else if (key == L"color" || key == L"colour") floats(v, light->color, 3, 1.0f / 255.0f);
            else if (key == L"intensity") light->intensity = f;
            else if (key == L"radius") light->radius = f;
            else if (key == L"offset") floats(v, light->offset, 3);
            else if (key == L"direction") floats(v, light->dir, 3);
            else if (key == L"cone") light->cone = f;
            else if (key == L"shadow") light->shadow = f != 0;
        } else {
            if (key == L"emissive") mat->emissive = f;
            else if (key == L"brightness") mat->brightness = f;
            else if (key == L"shadow") mat->shadow = f != 0 ? 1 : 0;
        }
    }
    return count;
}

bool fileExists(const std::wstring& p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

// Lower case for any script (towlower of the C locale only knows ASCII; file names can be Japanese
// or use full-width Latin letters).
std::wstring lowerAll(std::wstring s) {
    if (!s.empty()) CharLowerBuffW(s.data(), (DWORD)s.size());
    return s;
}

bool isAbsolute(const std::wstring& p) {
    return (p.size() >= 2 && p[1] == L':') || (!p.empty() && (p[0] == L'\\' || p[0] == L'/'));
}

// ---- the map: one walk over the map file and the files it includes (docs/SUN.md) ----
//
// Statements are read in file order (variables take their values in that order). Curve statements
// are noted with the distance they stand at (sorted by distance at the end: maps go back and forth
// in distance, as BVE does); Structure.Load, Signal.Load and Station.Load give the lists the map
// loads, Train.Add and Train[key].Load the files of its other trains. File names are values of the map
// language like any other (include $dir + 'a.txt';).

// Calls found(statement start, length) for each statement of a map file that starts with one of
// kWanted. Works on the raw bytes (UTF-8 or Shift-JIS: every byte that matters here - ' ; # / and
// line ends - is below 0x40, which no Shift-JIS trail byte is) or on UTF-16 text, so that a large map
// is not decoded as a whole.
//
// The statement is kept outside quotes lower case and without white space ("structure.load('"),
// quoted text as written. Statements end with ';'; '#' and "//" start a comment up to the end of the
// line. Once the start cannot become one of kWanted (the many Structure[...].Put lines), the rest of
// the statement is only skipped.
const char* const kWanted[] = {"include", "structure.load(", "signal.load(", "station.load(", "station[", "speedlimit.", "train.add(", "train[", "curve.", "legacy.", "$", "distance",
                               "0", "1", "2", "3", "4", "5", "6", "7", "8", "9", ".", "(", "-", "+"};
const int kWantedCount = (int)(sizeof kWanted / sizeof kWanted[0]);

template <class Ch, class Found>
void scanStatements(const Ch* text, size_t size, Found found) {
    const size_t kMaxStmt = 1024;
    std::basic_string<Ch> stmt;
    stmt.reserve(kMaxStmt);
    bool quote = false, comment = false, wanted = true;
    size_t i = 0;
    // The header line "BveTs Map 2.02" has no ';' after it: without this the first statement would be
    // glued to it.
    static const char kHead[] = "bvets";
    bool head = size >= 5;
    for (size_t k = 0; k < 5 && head; ++k) head = (unsigned)text[k] < 128 && tolower((int)text[k]) == kHead[k];
    if (head) {
        while (i < size && text[i] != '\r' && text[i] != '\n') ++i;
        if (i == size) return;
    }
    for (;; ++i) {
        const bool end = i >= size;
        const Ch c = end ? (Ch)';' : text[i];
        if (comment && !end) {
            if (c == '\n' || c == '\r') comment = false;
            continue;
        }
        if (quote && !end) {
            if (c == '\'' || c == '\n' || c == '\r') quote = false;  // an unclosed quote ends with its line
            if (wanted && stmt.size() < kMaxStmt) stmt += c;
            continue;
        }
        if (!end && (c == '#' || (c == '/' && i + 1 < size && text[i + 1] == '/'))) {
            comment = true;
            continue;
        }
        if (c == ';') {
            for (int w = 0; w < kWantedCount && wanted; ++w) {
                const size_t n = strlen(kWanted[w]);
                if (stmt.size() < n || !std::equal(kWanted[w], kWanted[w] + n, stmt.begin())) continue;
                found(stmt.data(), stmt.size());
                break;
            }
            stmt.clear();
            wanted = true;
            if (end) break;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == 0x3000) continue;
        if (c == '\'') quote = true;
        if (!wanted) continue;
        if (stmt.size() < kMaxStmt) stmt += (c >= 'A' && c <= 'Z') ? (Ch)(c + 32) : c;
        if (stmt.size() <= 16) {
            wanted = false;
            for (int k = 0; k < kWantedCount; ++k) {
                const char* w = kWanted[k];
                const size_t n = std::min(stmt.size(), strlen(w));
                if (std::equal(w, w + n, stmt.begin())) wanted = true;
            }
        }
    }
}

struct MapVal {
    double num = 0;
    std::wstring str;
    bool isStr = false;
};

// A value of the map language: numbers, 'text', $variables, distance, + - * / %, brackets and the
// functions of BveTs Map 2.0x. Works on a statement as scanStatements keeps it (no white space).
struct MapExpr {
    const wchar_t* p;
    const std::unordered_map<std::wstring, MapVal>& vars;
    double distance;
    bool ok = true;

    MapVal sum() {
        MapVal v = product();
        while (ok && (*p == L'+' || *p == L'-')) {
            const wchar_t op = *p++;
            MapVal r = product();
            if (op == L'+' && (v.isStr || r.isStr)) {
                v.str = text(v) + text(r);
                v.isStr = true;
            } else if (v.isStr || r.isStr) {
                ok = false;
            } else {
                v.num = op == L'+' ? v.num + r.num : v.num - r.num;
            }
        }
        return v;
    }
    MapVal product() {
        MapVal v = unary();
        while (ok && (*p == L'*' || *p == L'/' || *p == L'%')) {
            const wchar_t op = *p++;
            const MapVal r = unary();
            if (v.isStr || r.isStr) ok = false;
            else if (op == L'*') v.num *= r.num;
            else if (op == L'/') v.num = r.num != 0 ? v.num / r.num : 0;
            else v.num = r.num != 0 ? std::fmod(v.num, r.num) : 0;
        }
        return v;
    }
    MapVal unary() {
        if (*p == L'-' || *p == L'+') {
            const bool neg = *p++ == L'-';
            MapVal v = unary();
            if (v.isStr) ok = false;
            if (neg) v.num = -v.num;
            return v;
        }
        return primary();
    }
    MapVal primary() {
        MapVal v;
        const wchar_t c = *p;
        if (c == L'(') {
            ++p;
            v = sum();
            if (*p == L')') ++p;
            else ok = false;
        } else if (c == L'\'') {
            const wchar_t* q = wcschr(p + 1, L'\'');
            if (!q) q = p + wcslen(p);
            v.str.assign(p + 1, q);
            v.isStr = true;
            p = *q ? q + 1 : q;
        } else if (iswdigit(c) || c == L'.') {
            wchar_t* stop = nullptr;
            v.num = wcstod(p, &stop);
            if (stop == p) ok = false;
            p = stop;
        } else if (c == L'$' || iswalpha(c)) {
            const wchar_t* a = p++;
            while (iswalnum(*p) || *p == L'_') ++p;
            const std::wstring name(a, p);
            if (c == L'$') {
                const auto it = vars.find(name);
                if (it == vars.end()) ok = false;
                else v = it->second;
            } else if (name == L"distance") {
                v.num = distance;
            } else if (*p == L'(') {
                ++p;
                double args[2] = {0, 0};
                int n = 0;
                while (ok && *p && *p != L')') {
                    const MapVal x = sum();
                    if (x.isStr) ok = false;
                    if (n < 2) args[n] = x.num;
                    ++n;
                    if (*p == L',') ++p;
                    else if (*p != L')') ok = false;
                }
                if (*p == L')') ++p;
                else ok = false;
                const double x = args[0];
                if (name == L"abs") v.num = std::fabs(x);
                else if (name == L"ceil") v.num = std::ceil(x);
                else if (name == L"floor") v.num = std::floor(x);
                else if (name == L"sqrt") v.num = std::sqrt(std::max(x, 0.0));
                else if (name == L"exp") v.num = std::exp(x);
                else if (name == L"log") v.num = x > 0 ? std::log(x) : 0;
                else if (name == L"sin") v.num = std::sin(x);
                else if (name == L"cos") v.num = std::cos(x);
                else if (name == L"tan") v.num = std::tan(x);
                else if (name == L"atan") v.num = std::atan(x);
                else if (name == L"atan2") v.num = std::atan2(x, args[1]);
                else if (name == L"pow") v.num = std::pow(x, args[1]);
                else if (name == L"rand") v.num = 0;  // what BVE draws is not known; 0 keeps an index valid
                else ok = false;
            } else {
                ok = false;
            }
        } else {
            ok = false;
        }
        return v;
    }
    static std::wstring text(const MapVal& v) {
        if (v.isStr) return v.str;
        wchar_t buf[64];
        swprintf(buf, 64, L"%.15g", v.num);
        return buf;
    }
};

enum { TE_TRANSITION, TE_BEGIN, TE_END, TE_INTERPOLATE, TE_TURN };
struct TurnEvent {
    double s;
    uint8_t what;
    bool hasK;     // a radius was given (Interpolate / Begin without one keep the curvature)
    double k;      // curvature, 1/m; TE_TURN: the angle, radians
};

// Limits against absurd or cyclic includes. A file included again (a unit file repeated along the
// route) is read again - its statements stand at another distance - but counts once as a file; the
// reads have their own, much higher limit (a file that includes another twice, 16 deep, is 65536).
const int kMaxIncludeDepth = 16;
const size_t kMaxMapFiles = 256;
const int kMaxMapReads = 65536;
const size_t kMaxTrainFiles = 4096;  // train files followed in one map (a safety limit, far above what a map needs)
// Map files read again are kept in memory up to these sizes (bytes)
const size_t kKeepFileBytes = 1 << 20, kKeepTotalBytes = 64 << 20;

struct MapWalk {
    std::unordered_map<std::wstring, MapVal> vars;
    double distance = 0;
    std::vector<TurnEvent> events;
    std::vector<std::wstring> stack;           // the files being read (an include of one of them would never end)
    std::vector<std::wstring> files;           // the map files met, normalised, each once (also those missing)
    std::unordered_map<std::wstring, std::string> kept;  // bytes of map files, for a read again
    size_t keptBytes = 0;
    std::vector<std::wstring> structureLists;  // every Structure.Load, in the order the statements come
    std::wstring signalList, stationList;      // the last Signal.Load / Station.Load
    std::vector<std::wstring> stationLists;    // every Station.Load (the VR HUD merges their rows)
    // For the VR instrument HUD (docs/VR.md): Station[key].Put and SpeedLimit.Begin/End with the
    // distance they stand at, in the order the walk meets them (sorted by distance at the end).
    std::vector<std::pair<double, std::wstring>> stationPuts;
    std::vector<SpeedLimitMark> speedLimits;
    std::wstring rootDir;                      // the folder of the map the scenario names (the walk starts there)
    std::vector<std::wstring> trainFiles;      // the files Train.Add / Train[key].Load name, normalised, each once
    bool trainsLimited = false;                // more than kMaxTrainFiles: the rest was not noted
    int reads = 0, missing = 0, bad = 0, legacy = 0;
    bool limited = false;                      // an include was not followed because of a limit
    std::string badExample;
    std::unordered_map<std::string, int> skipped;  // curve / legacy statements not understood
};

// The arguments of a call statement, the bracket at `open`: split at commas outside brackets and
// quotes; an empty one is "not given".
std::vector<std::wstring> argsOf(const std::wstring& stmt, size_t open) {
    std::vector<std::wstring> args;
    int nest = 0;
    bool quote = false;
    std::wstring cur;
    for (size_t i = open + 1; i < stmt.size(); ++i) {
        const wchar_t c = stmt[i];
        if (c == L'\'') quote = !quote;
        if (!quote && c == L'(') ++nest;
        if (!quote && c == L')' && nest-- == 0) break;
        if (!quote && nest == 0 && c == L',') {
            args.push_back(cur);
            cur.clear();
            continue;
        }
        cur += c;
    }
    args.push_back(cur);
    return args;
}

void walkMap(const std::wstring& path, int depth, MapWalk& st);

void mapStatement(MapWalk& st, const std::wstring& stmt, const std::wstring& dir, int depth) {
    auto eval = [&](const std::wstring& e, MapVal* v) {
        MapExpr x{e.c_str(), st.vars, st.distance};
        *v = x.sum();
        return x.ok && *x.p == 0;
    };
    auto fail = [&] {
        if (st.bad++ == 0) st.badExample = narrow(stmt.substr(0, 80));
    };
    // A name: a text value. bare: the maps of BVE 5's first syntax ("BveTs Map 1.00" and before) write
    // names without quotes - Structure.Load(Structures.csv), Train.Add(t1, train\a.txt) - and have no
    // variables; such an argument is no value of the map language and is taken as it stands (in lower
    // case and without white space, as scanStatements keeps a statement outside quotes).
    auto nameOf = [&](const std::wstring& e, bool bare, std::wstring* name) {
        MapVal f;
        if (eval(e, &f) && f.isStr) {
            *name = trim(f.str);
            return true;
        }
        if (!bare || e.empty() || e.find_first_of(L"'$") != std::wstring::npos) return false;
        *name = e;
        return true;
    };
    // a file name, relative to the map file the statement is in
    auto fileOf = [&](const std::wstring& e, std::wstring* file, bool bare = false) {
        if (!nameOf(e, bare, file)) return false;
        if (!file->empty() && (*file)[0] != L'<') *file = normalizePath(isAbsolute(*file) ? *file : dir + *file);
        return true;
    };
    MapVal v;
    std::wstring file;
    if (stmt.compare(0, 7, L"include") == 0) {
        if (!fileOf(stmt.substr(7), &file)) return fail();
        if (file.empty() || file[0] == L'<') return;  // "<AtsEx::...>" is a plug-in directive
        walkMap(file, depth + 1, st);
        return;
    }
    static const wchar_t* const kLoads[] = {L"structure.load(", L"signal.load(", L"station.load("};
    for (int k = 0; k < 3; ++k) {
        const size_t n = wcslen(kLoads[k]);
        if (stmt.compare(0, n, kLoads[k]) != 0) continue;
        // A name without quotes is read for every list: BVE 5's first syntax writes them all
        // that way (Station.Load(Stations.csv);), and a quoted name is still a value first.
        const std::wstring arg = argsOf(stmt, n - 1)[0];
        if (!fileOf(arg, &file, true)) return fail();
        if (file.empty()) return;
        // A relative name in an included file of another folder: BVE takes it from the folder
        // of the map the scenario names (as with the train files below). Try that when the
        // file beside the statement is not there.
        if (!fileExists(file) && !st.rootDir.empty() && dir != st.rootDir) {
            std::wstring name;
            if (nameOf(arg, true, &name) && !name.empty() && !isAbsolute(name)) {
                const std::wstring fromRoot = normalizePath(st.rootDir + name);
                if (fileExists(fromRoot)) file = fromRoot;
            }
        }
        if (k == 0) st.structureLists.push_back(file);
        else if (k == 1) st.signalList = file;
        else {
            st.stationList = file;
            if (std::find(st.stationLists.begin(), st.stationLists.end(), file) == st.stationLists.end())
                st.stationLists.push_back(file);
        }
        return;
    }
    // The VR instrument HUD (docs/VR.md): where the stops are and where the speed limit changes.
    // Station[key].Put(door, margin1, margin2) puts the stop at the current distance; the key is
    // a value like any other ('a' + $n), ending at the first ']' outside quotes.
    if (stmt.compare(0, 8, L"station[") == 0) {
        size_t i = 8;
        for (bool quote = false; i < stmt.size() && (quote || stmt[i] != L']'); ++i)
            if (stmt[i] == L'\'') quote = !quote;
        if (stmt.compare(i, 6, L"].put(") == 0) {
            std::wstring key;
            if (nameOf(stmt.substr(8, i - 8), true, &key) && !key.empty())
                st.stationPuts.push_back({st.distance, key});
        }
        return;
    }
    if (stmt.compare(0, 11, L"speedlimit.") == 0) {
        const size_t open = stmt.find(L'(');
        const std::wstring name = stmt.substr(11, open == std::wstring::npos ? std::wstring::npos : open - 11);
        if (name == L"begin" && open != std::wstring::npos) {
            const std::vector<std::wstring> args = argsOf(stmt, open);
            if (!args.empty() && eval(args[0], &v) && !v.isStr && v.num > 0)
                st.speedLimits.push_back({st.distance, v.num});
        } else if (name == L"end") {
            st.speedLimits.push_back({st.distance, -1});
        }
        return;
    }
    // Other trains: Train.Add(trainKey, file, trackKey, direction) and Train[trainKey].Load(file,
    // trackKey, direction) name the train file. Train[..].Stop / Enable / SetTrack name none (they are
    // most of a map's train statements) and are passed over.
    if (stmt.compare(0, 6, L"train.") == 0 || stmt.compare(0, 6, L"train[") == 0) {
        size_t open = std::wstring::npos, arg = 0;
        if (stmt.compare(0, 10, L"train.add(") == 0) {
            open = 9, arg = 1;
        } else if (stmt[5] == L'[') {
            // the key is a value like any other ('a' + $n): it ends at the first ']' outside quotes
            size_t i = 6;
            for (bool quote = false; i < stmt.size() && (quote || stmt[i] != L']'); ++i)
                if (stmt[i] == L'\'') quote = !quote;
            if (stmt.compare(i, 7, L"].load(") == 0) open = i + 6;
        }
        if (open == std::wstring::npos) return;
        const std::vector<std::wstring> args = argsOf(stmt, open);
        std::wstring name;
        if (args.size() <= arg || !nameOf(args[arg], true, &name)) return fail();
        if (name.empty() || name[0] == L'<') return;
        // BVE takes the name from the folder of the map the scenario names, also when the statement
        // stands in an included file of another folder (a relative name in an included file is then
        // resolved from the map's folder, not from the included file's). When there is no such file,
        // the folder of the file the statement is in is tried.
        file = normalizePath(isAbsolute(name) ? name : st.rootDir + name);
        if (std::find(st.trainFiles.begin(), st.trainFiles.end(), file) != st.trainFiles.end()) return;
        if (!isAbsolute(name) && dir != st.rootDir && !fileExists(file)) {
            const std::wstring beside = normalizePath(dir + name);
            if (fileExists(beside)) file = beside;
            if (std::find(st.trainFiles.begin(), st.trainFiles.end(), file) != st.trainFiles.end()) return;
        }
        if (st.trainFiles.size() < kMaxTrainFiles) st.trainFiles.push_back(file);
        else st.trainsLimited = true;
        return;
    }
    if (stmt[0] == L'$') {
        size_t i = 1;
        while (i < stmt.size() && (iswalnum(stmt[i]) || stmt[i] == L'_')) ++i;
        if (i < stmt.size() && stmt[i] == L'=') {
            if (eval(stmt.substr(i + 1), &v)) st.vars[stmt.substr(0, i)] = v;
            else fail();
            return;
        }
    }
    const bool curve = stmt.compare(0, 6, L"curve.") == 0, legacy = stmt.compare(0, 7, L"legacy.") == 0;
    if (!curve && !legacy) {  // a distance
        if (eval(stmt, &v) && !v.isStr) st.distance = v.num;
        else fail();
        return;
    }
    const size_t open = stmt.find(L'(');
    const std::wstring name = stmt.substr(curve ? 6 : 7, open == std::wstring::npos ? std::wstring::npos : open - (curve ? 6 : 7));
    std::vector<std::wstring> args;
    if (open != std::wstring::npos) args = argsOf(stmt, open);
    TurnEvent e{st.distance, TE_BEGIN, false, 0};
    bool given = !args.empty() && !args[0].empty();
    if (given) {
        if (!eval(args[0], &v) || v.isStr) return fail();
        e.k = v.num != 0 ? 1.0 / v.num : 0.0;  // radius, + = to the right; 0 = straight
        e.hasK = true;
    }
    if (curve && name == L"begintransition") {
        e.what = TE_TRANSITION;
    } else if (curve && (name == L"begin" || name == L"begincircular" || name == L"change")) {
        e.what = TE_BEGIN;
    } else if (curve && name == L"end") {
        e.what = TE_END;
        e.k = 0, e.hasK = true;
    } else if (curve && name == L"interpolate") {
        e.what = TE_INTERPOLATE;
    } else if (legacy && name == L"curve") {
        e.what = TE_BEGIN;  // BVE 2/4 style: the radius changes here, without a transition
        ++st.legacy;
    } else if (legacy && name == L"turn") {
        if (!given) return fail();
        e.what = TE_TURN;
        e.k = std::atan(v.num);  // the track turns here by this slope, + = to the right
    } else {
        if (!(curve && (name == L"setgauge" || name == L"gauge" || name == L"setcenter" || name == L"setfunction")) &&
            !(legacy && (name == L"pitch" || name == L"fog")))
            ++st.skipped[narrow((curve ? L"curve." : L"legacy.") + name)];
        return;
    }
    st.events.push_back(e);
}

void walkMap(const std::wstring& path, int depth, MapWalk& st) {
    const std::wstring norm = normalizePath(path);
    if (std::find(st.stack.begin(), st.stack.end(), norm) != st.stack.end()) return;
    const bool met = std::find(st.files.begin(), st.files.end(), norm) != st.files.end();
    if (depth > kMaxIncludeDepth || (!met && st.files.size() >= kMaxMapFiles) || st.reads + st.missing >= kMaxMapReads) {
        st.limited = true;
        return;
    }
    if (!met) st.files.push_back(norm);
    const std::string* bytes;
    std::string own;
    const auto keep = st.kept.find(norm);
    if (keep != st.kept.end()) {
        bytes = &keep->second;  // (elements of an unordered_map stay where they are when others are added)
    } else {
        if (!readBytes(path, &own, 64 << 20)) {
            ++st.missing;
            return;
        }
        if (own.size() <= kKeepFileBytes && st.keptBytes + own.size() <= kKeepTotalBytes) {
            st.keptBytes += own.size();
            bytes = &st.kept.emplace(norm, std::move(own)).first->second;
        } else {
            bytes = &own;
        }
    }
    ++st.reads;
    st.stack.push_back(norm);
    const std::wstring dir = dirOf(path);
    if (isUtf16(*bytes)) {
        scanStatements((const wchar_t*)(bytes->data() + 2), (bytes->size() - 2) / 2,
                       [&](const wchar_t* a, size_t n) { mapStatement(st, std::wstring(a, n), dir, depth); });
    } else {
        const char* p = bytes->data();
        size_t len = bytes->size();
        UINT cp = 0;
        if (len >= 3 && (uint8_t)p[0] == 0xEF && (uint8_t)p[1] == 0xBB && (uint8_t)p[2] == 0xBF) p += 3, len -= 3, cp = CP_UTF8;
        if (!cp) cp = headerCodePage(p, (int)std::min(len, (size_t)256));
        scanStatements(p, len, [&](const char* a, size_t n) {
            std::wstring stmt;
            decodeText(a, (int)n, cp, &stmt);  // without a charset: UTF-8 if it is valid UTF-8, else Shift-JIS
            if (!stmt.empty()) mapStatement(st, stmt, dir, depth);
        });
    }
    st.stack.pop_back();
}

// The cells of one row of a BVE list file; empty for blank and comment lines. '#' and "//" start a
// comment anywhere in the line (seen as whole lines in real lists; a file name with '#' is unlikely).
std::vector<std::wstring> csvCells(const std::wstring& line) {
    std::vector<std::wstring> cells;
    std::wstring l = line;
    const size_t hash = l.find(L'#'), slashes = l.find(L"//");
    l.resize(std::min({l.size(), hash, slashes}));
    if (trim(l).empty()) return cells;
    size_t a = 0;
    while (a <= l.size()) {
        size_t b = l.find(L',', a);
        if (b == std::wstring::npos) b = l.size();
        std::wstring cell = trim(l.substr(a, b - a));
        if (cell.size() >= 2 && cell.front() == L'"' && cell.back() == L'"') cell = trim(cell.substr(1, cell.size() - 2));
        cells.push_back(std::move(cell));
        a = b + 1;
    }
    return cells;
}

// Rows of a list file after its "BveTs ... List" header line.
std::vector<std::vector<std::wstring>> listRows(const std::wstring& path) {
    std::vector<std::vector<std::wstring>> rows;
    std::wstring text;
    if (!readText(path, &text, 16 << 20)) return rows;
    bool header = true;
    for (const std::wstring& raw : lines(text)) {
        std::vector<std::wstring> cells = csvCells(raw);
        if (cells.empty()) continue;
        if (header) {
            header = false;
            if (lower(cells[0]).rfind(L"bvets", 0) == 0) continue;
        }
        rows.push_back(std::move(cells));
    }
    return rows;
}

}  // namespace

std::wstring normalizePath(const std::wstring& path) {
    std::wstring s = path;
    std::replace(s.begin(), s.end(), L'/', L'\\');
    if (s.compare(0, 4, L"\\\\?\\") == 0 && s.size() > 5 && s[5] == L':') s = s.substr(4);  // long path prefix
    std::wstring root;
    size_t i = 0;
    if (s.size() >= 2 && s[1] == L':') {
        root = s.substr(0, 2);
        i = 2;
        if (i < s.size() && s[i] == L'\\') root += L'\\', ++i;
    } else if (s.compare(0, 2, L"\\\\") == 0) {
        root = L"\\\\";  // \\server\share: server and share are taken as ordinary parts
        i = 2;
    } else if (!s.empty() && s[0] == L'\\') {
        root = L"\\";
        i = 1;
    }
    std::vector<std::wstring> parts;
    while (i <= s.size()) {
        size_t b = s.find(L'\\', i);
        if (b == std::wstring::npos) b = s.size();
        std::wstring part = s.substr(i, b - i);
        if (part == L"..") {
            if (!parts.empty() && parts.back() != L"..") parts.pop_back();
            else if (root.empty()) parts.push_back(part);  // a relative path keeps what it cannot resolve
        } else if (!part.empty() && part != L".") {
            parts.push_back(std::move(part));
        }
        i = b + 1;
    }
    std::wstring out = root;
    for (size_t k = 0; k < parts.size(); ++k) out += (k ? L"\\" : L"") + parts[k];
    if (out.size() > 1 && out.back() == L'\\' && !(out.size() == 3 && out[1] == L':')) out.pop_back();
    return lowerAll(out);
}

namespace {

// The structures of the lists the map loads: key (lower case) -> file. Rows "key,path", the path
// relative to the list. When a key is in several lists the last one wins - what BVE does is not known.
// Paths are normalised only for the few keys used (lists have thousands of rows). A list loaded again
// (its map file included again) is read once, at its last place: the keys come out the same.
// Read once per scenario load for the signal list and the train files, and not kept after it.
using StructureFiles = std::unordered_map<std::wstring, std::wstring>;
bool structureFilesFrom(const MapWalk& st, StructureFiles& structures, int* listCount) try {
    std::vector<std::wstring> lists;
    for (auto l = st.structureLists.rbegin(); l != st.structureLists.rend(); ++l)
        if (std::find(lists.begin(), lists.end(), *l) == lists.end()) lists.push_back(*l);
    std::reverse(lists.begin(), lists.end());
    for (const std::wstring& list : lists) {
        const std::wstring dir = dirOf(list);
        for (const auto& row : listRows(list)) {
            if (row.size() < 2 || row[0].empty() || row[1].empty()) continue;
            structures[lowerAll(row[0])] = isAbsolute(row[1]) ? row[1] : dir + row[1];
        }
    }
    *listCount = (int)lists.size();
    return true;
} catch (...) {  // out of memory on an absurd file: no signal lights and no train cars rather than a crash on BVE's thread
    structures.clear();
    *listCount = 0;
    return false;
}

// signalModels and signalsFrom from the lists the map loads
void signalModelsFrom(const MapWalk& st, const StructureFiles& structures, int listCount, ScenarioInfo& out) try {
    out.signalModels.clear();
    out.signalsFrom.clear();
    if (st.signalList.empty()) return;

    // Signal list: a row starting with a signal type lists the head structure of each aspect; the row
    // after it with an empty first cell lists the glow structures of the same aspects.
    std::vector<std::wstring> heads, glows;
    bool haveType = false;
    for (const auto& row : listRows(st.signalList)) {
        const bool glowRow = row[0].empty();
        if (!glowRow) haveType = true;
        else if (!haveType) continue;  // a padding row like ",,,,," before the first type
        for (size_t k = 1; k < row.size(); ++k)
            if (!row[k].empty()) (glowRow ? glows : heads).push_back(lowerAll(row[k]));
    }

    int nHeads = 0, nGlows = 0, missing = 0;
    for (const std::wstring& key : heads) {  // heads first: a model listed as both is a head
        const auto it = structures.find(key);
        if (it == structures.end()) ++missing;
        else if (out.signalModels.insert_or_assign(normalizePath(it->second), (uint8_t)1).second) ++nHeads;
    }
    for (const std::wstring& key : glows) {
        const auto it = structures.find(key);
        if (it == structures.end()) ++missing;
        else if (out.signalModels.emplace(normalizePath(it->second), (uint8_t)2).second) ++nGlows;
    }
    char buf[128];
    snprintf(buf, sizeof buf, ": %d signal heads, %d glows (%d keys not in the structure lists; %d map files, %d structure lists)",
             nHeads, nGlows, missing, (int)st.files.size(), listCount);
    out.signalsFrom = narrow(st.signalList) + buf;
} catch (...) {  // out of memory on an absurd file: no signal lights rather than a crash on BVE's thread
    out.signalModels.clear();
    out.signalsFrom = "signal list could not be read";
}

// The structure keys a train file lists. The file is text like the list files ("BveTs Train 0.01",
// "1.00", "1.01", with ":charset" or without), in sections:
//     [Structure]            one per model the train is made of
//     Key = sample_car       a key of the map's structure list
//     Distance = 0           (with Span and Z: where it rides)
//     [Sound3D]              its sounds: their Key names a sound, not a structure
// ';' and '#' start a comment, also after a section name or a value. False: the file cannot be read or
// has no "BveTs Train" header.
bool trainKeysOf(const std::wstring& path, std::vector<std::wstring>* keys) {
    std::wstring text;
    if (!readText(path, &text, 4 << 20)) return false;
    bool header = true, structure = false;
    for (const std::wstring& raw : lines(text)) {
        std::wstring l = raw;
        l.resize(std::min({l.size(), l.find(L';'), l.find(L'#'), l.find(L"//")}));
        l = trim(l);
        if (l.empty()) continue;
        if (header) {
            if (lower(l).rfind(L"bvets train", 0) != 0) return false;
            header = false;
            continue;
        }
        if (l[0] == L'[') {
            const size_t end = l.find(L']');
            structure = lower(trim(l.substr(1, end == std::wstring::npos ? std::wstring::npos : end - 1))) == L"structure";
            continue;
        }
        const size_t eq = l.find(L'=');
        if (!structure || eq == std::wstring::npos || lower(trim(l.substr(0, eq))) != L"key") continue;
        std::wstring key = lowerAll(trim(l.substr(eq + 1)));
        if (!key.empty()) keys->push_back(std::move(key));
    }
    return !header;
}

// trainModels and trainsFrom from the train files the map names and the lists it loads
void trainModelsFrom(const MapWalk& st, const StructureFiles& structures, int listCount, ScenarioInfo& out) try {
    out.trainModels.clear();
    out.trainsFrom.clear();
    if (st.trainFiles.empty()) return;
    int read = 0, unreadable = 0, missing = 0;
    std::unordered_set<std::wstring> keys;  // each key once: the trains of a map share their cars
    for (const std::wstring& file : st.trainFiles) {
        std::vector<std::wstring> found;
        if (!trainKeysOf(file, &found)) {
            ++unreadable;
            log("trains: the train file %s cannot be read (missing, or no \"BveTs Train\" header)", narrow(file).c_str());
            continue;
        }
        ++read;
        for (std::wstring& key : found) {
            const auto it = structures.find(key);
            if (!keys.insert(std::move(key)).second) continue;
            if (it == structures.end()) ++missing;
            else out.trainModels.insert(normalizePath(it->second));
        }
    }
    char buf[200];
    snprintf(buf, sizeof buf, "%d train files read (%d cannot be read%s), %zu structure keys, %zu models (%d keys not in the structure lists; %d structure lists)",
             read, unreadable, st.trainsLimited ? "; more train files than the limit, the rest not read" : "", keys.size(), out.trainModels.size(), missing, listCount);
    out.trainsFrom = buf;
} catch (...) {  // out of memory on an absurd file: no train cars known rather than a crash on BVE's thread
    out.trainModels.clear();
    out.trainsFrom = "the train files could not be read";
}

// turns and turnsFrom from the curve statements met
void trackTurnsFrom(MapWalk& st, ScenarioInfo& out) try {
    out.turns = TrackTurns();
    std::stable_sort(st.events.begin(), st.events.end(), [](const TurnEvent& x, const TurnEvent& y) { return x.s < y.s; });
    // Curve.Begin (and End) without a BeginTransition before it changes the curvature at once; after
    // one, the curvature changes linearly from the BeginTransition to it. Interpolate always changes
    // it linearly from the point before.
    TrackTurns& t = out.turns;
    auto push = [&](double s, double k, double turn) {
        const double a = t.a.empty() ? 0.0 : t.a.back() + 0.5 * (t.k.back() + k) * (s - t.s.back());
        t.s.push_back(s);
        t.k.push_back(k);
        t.a.push_back(a + turn);
    };
    double kLast = 0;
    bool transition = false;
    for (const TurnEvent& e : st.events) {
        if (t.s.empty()) push(e.s, 0, 0);
        const double k = e.hasK ? e.k : kLast;
        switch (e.what) {
        case TE_TRANSITION:
            push(e.s, kLast, 0);
            transition = true;
            break;
        case TE_BEGIN:
        case TE_END:
            if (!transition) push(e.s, kLast, 0);
            push(e.s, k, 0);
            kLast = k;
            transition = false;
            break;
        case TE_INTERPOLATE:
            push(e.s, k, 0);
            kLast = k;
            transition = false;
            break;
        case TE_TURN:
            push(e.s, kLast, e.k);
            break;
        }
    }
    char buf[400];
    std::string skipped;
    for (const auto& kv : st.skipped) skipped += " " + kv.first + " x" + std::to_string(kv.second);
    snprintf(buf, sizeof buf, "%zu curve statements (%d of them Legacy) in %d map files (%d missing), %zu nodes, %.1f deg from %.0f to %.0f m; "
             "%d statements not understood%s%s%s; skipped:%s",
             st.events.size(), st.legacy, st.reads, st.missing, t.s.size(), t.a.empty() ? 0.0 : t.a.back() * 57.29577951308232,
             t.s.empty() ? 0.0 : t.s.front(), t.s.empty() ? 0.0 : t.s.back(), st.bad, st.bad ? " (first: " : "", st.badExample.c_str(),
             st.bad ? ")" : "", skipped.empty() ? " none" : skipped.c_str());
    out.turnsFrom = buf;
    if (st.limited) {
        snprintf(buf, sizeof buf, "; includes not followed past a limit (%d deep, %zu files, %d reads)", kMaxIncludeDepth, kMaxMapFiles, kMaxMapReads);
        out.turnsFrom += buf;
    }
} catch (...) {  // out of memory on an absurd file: no turns rather than a crash on BVE's thread
    out.turns = TrackTurns();
    out.turnsFrom = "the map's curves could not be read";
}

}  // namespace

double TrackTurns::at(double dist) const {
    if (s.empty() || dist < s.front()) return 0;
    const size_t i = (size_t)(std::upper_bound(s.begin(), s.end(), dist) - s.begin()) - 1;
    const double x = dist - s[i];
    if (i + 1 >= s.size()) return a[i] + k[i] * x;
    const double len = s[i + 1] - s[i];
    return a[i] + k[i] * x + (len > 0 ? 0.5 * (k[i + 1] - k[i]) / len * x * x : 0.0);
}

const LightRule* Rules::lightFor(const std::wstring& path) const {
    for (const LightRule& r : lights)
        if (matches(r.pattern, path)) return &r;
    return nullptr;
}

const MaterialRule* Rules::materialFor(const std::wstring& path) const {
    for (const MaterialRule& r : materials)
        if (matches(r.pattern, path)) return &r;
    return nullptr;
}

void installFileHook() {
    // kernel32!CreateFileW is "jmp [slot]" into kernelbase: redirect the slot. Managed code (BVE)
    // reaches CreateFileW through this export.
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    auto* stub = k32 ? (const uint8_t*)GetProcAddress(k32, "CreateFileW") : nullptr;
    if (!stub || stub[0] != 0xFF || stub[1] != 0x25) {
        log("file hook: kernel32!CreateFileW is not a jump stub - scenario settings are not available");
        return;
    }
    int32_t disp;
    memcpy(&disp, stub + 2, 4);
    auto* slot = (ULONG_PTR*)(stub + 6 + disp);
    DWORD old;
    if (!VirtualProtect(slot, sizeof *slot, PAGE_READWRITE, &old)) {
        log("file hook: the jump slot cannot be changed (%lu)", GetLastError());
        return;
    }
    g_realCreateFileW = (PFN_CreateFileW)*slot;
    *slot = (ULONG_PTR)&Hook_CreateFileW;
    VirtualProtect(slot, sizeof *slot, old, &old);
    log("file hook installed (scenario, map and station list files are noted)");
}

// Known wiper plugins: see scenario.h. Only file names (of the vehicle's files and of loaded modules), the
// version resource of a candidate DLL (its metadata, GetFileVersionInfoW) and the plugin's own settings
// files are looked at - nothing of a DLL is run or decoded.
namespace {
struct KnownWiper {
    const char* name;           // for the log
    const wchar_t* prefix;      // told by the DLL's file name starting with this (lower case), or nullptr
    const wchar_t* product;     // ... or by its version resource's ProductName or FileDescription, or nullptr
    // the ini next to it (the DLL's path with ".dll" replaced by ".ini"): 1 = it must be there and have the
    // section `section` (or the key `key`), -1 = there must be none, 0 = not looked at
    int ini;
    const wchar_t* section;
    const wchar_t* key;
    struct Out {
        const wchar_t* panelKey;    // the ini's key ("section.key", lower case) that gives the index, or nullptr
        int panel;                  // the index when the ini does not give it
        double minimum, maximum;    // the values at rest .. at the far end (equal: not known)
        const wchar_t* maximumKey;  // the ini's key that gives `maximum`, or nullptr
    } outs[2];
};
const KnownWiper kKnownWipers[] = {
    // A: a DLL whose name starts with "wiper", with an ini of its own that has [DATA] OutPutPanel (and
    // Resolution): the wiper moves between 0 and Resolution (may be fractional); OutPutPanel 156 when not given.
    {"wiper plugin A", L"wiper", nullptr, 1, L"data", L"outputpanel",
     {{L"data.outputpanel", 156, 0, 0, L"data.resolution"}, {nullptr, -1, 0, 0, nullptr}}},
    // D: a DLL whose name starts with "wiper", with an ini that has [Index]: Left (96 when not given) toggles
    // 0 / 1, Right (97) 0 / -1 while it is on; the panel's needle springs make the sweep.
    {"wiper plugin D", L"wiper", nullptr, 1, L"index", nullptr,
     {{L"index.left", 96, 0, 1, nullptr}, {L"index.right", 97, 0, -1, nullptr}}},
    // B: a DLL whose name starts with "wiper", with no ini: panels that use it draw the wiper with an ats157
    // needle, Minimum 0, Maximum 1.
    {"wiper plugin B", L"wiper", nullptr, -1, nullptr, nullptr, {{nullptr, 157, 0, 1, nullptr}, {nullptr, -1, 0, 0, nullptr}}},
    // C: a general plug-in told by the product name of its version resource: ats156 = the wiper resting on the
    // right, ats157 its twin resting on the left, both 0..1.
    {"wiper plugin C", nullptr, L"\u30e1\u30c8\u30ed\u7dcf\u5408\u30d7\u30e9\u30b0\u30a4\u30f3", 0, nullptr, nullptr,
     {{nullptr, 156, 0, 1, nullptr}, {nullptr, 157, 0, 1, nullptr}}},
};

// ProductName and FileDescription of a file's version resource (empty when it has none)
std::vector<std::wstring> versionNames(const std::wstring& path) {
    std::vector<std::wstring> out;
    DWORD dummy = 0;
    const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &dummy);
    if (!size || size > (4u << 20)) return out;
    std::vector<uint8_t> data(size);
    if (!GetFileVersionInfoW(path.c_str(), 0, size, data.data())) return out;
    struct Lang { WORD lang, cp; }* langs = nullptr;
    UINT bytes = 0;
    if (!VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", (void**)&langs, &bytes) || !langs) return out;
    for (UINT i = 0; i < bytes / sizeof(Lang) && i < 8; ++i)
        for (const wchar_t* field : {L"ProductName", L"FileDescription"}) {
            wchar_t q[96];
            swprintf(q, 96, L"\\StringFileInfo\\%04x%04x\\%s", langs[i].lang, langs[i].cp, field);
            wchar_t* v = nullptr;
            UINT n = 0;
            if (VerQueryValueW(data.data(), q, (void**)&v, &n) && v && n) out.push_back(trim(std::wstring(v)));
        }
    return out;
}

bool endsWithDll(const std::wstring& lowName) { return lowName.size() > 4 && lowName.compare(lowName.size() - 4, 4, L".dll") == 0; }

std::wstring resolveFrom(const std::wstring& dir, std::wstring rel) {
    rel = trim(rel);
    if (rel.size() >= 2 && rel.front() == L'"' && rel.back() == L'"') rel = rel.substr(1, rel.size() - 2);
    return normalizePath(isDriveOrUnc(rel) ? rel : dir + rel);
}

// DLLs a plugin loader next to `dll` lists: detailmodules.txt (DetailManager: one path a line) and
// MetropiLoader.ini (values that are paths); every line or value ending in .dll, relative to that file
void loaderListed(const std::wstring& dll, std::vector<std::wstring>& out) {
    const std::wstring dir = dirOf(dll);
    for (const wchar_t* list : {L"detailmodules.txt", L"MetropiLoader.ini"}) {
        std::wstring text;
        if (!fileExists(dir + list) || !readText(dir + list, &text, 1 << 20)) continue;
        for (const std::wstring& raw : lines(text)) {
            std::wstring l = trim(raw);
            if (l.empty() || l[0] == L';' || l[0] == L'#' || l[0] == L'[') continue;
            const size_t eq = l.find(L'=');
            if (eq != std::wstring::npos) l = trim(l.substr(eq + 1));
            if (endsWithDll(lower(l))) out.push_back(resolveFrom(dir, l));
        }
    }
}

// An ini as "section.key" (lower case) -> value; sections alone as "section." -> ""
std::unordered_map<std::wstring, std::wstring> iniKeys(const std::wstring& text) {
    std::unordered_map<std::wstring, std::wstring> out;
    std::wstring section;
    for (const std::wstring& raw : lines(text)) {
        const std::wstring l = trim(raw);
        if (l.empty() || l[0] == L';' || l[0] == L'#') continue;
        if (l[0] == L'[') {
            const size_t close = l.find(L']');
            section = lower(trim(l.substr(1, close == std::wstring::npos ? std::wstring::npos : close - 1)));
            out[section + L"."];
            continue;
        }
        const size_t eq = l.find(L'=');
        if (eq == std::wstring::npos) continue;
        out[section + L"." + lower(trim(l.substr(0, eq)))] = trim(l.substr(eq + 1));
    }
    return out;
}

// The hint of the DLL at `path` when it is a known wiper plugin
bool matchKnown(const std::wstring& path, WiperHint* hint) {
    const size_t slash = path.find_last_of(L"\\/");
    const std::wstring name = lower(slash == std::wstring::npos ? path : path.substr(slash + 1));
    const std::wstring ini = path.substr(0, path.size() - 4) + L".ini";
    std::vector<std::wstring> names;
    bool namesRead = false, iniRead = false, iniThere = false;
    std::unordered_map<std::wstring, std::wstring> keys;
    for (const KnownWiper& k : kKnownWipers) {
        bool hit = k.prefix && name.rfind(k.prefix, 0) == 0;
        if (!hit && k.product) {
            if (!namesRead) names = versionNames(path), namesRead = true;
            for (const std::wstring& n : names) hit = hit || n == k.product;
        }
        if (!hit) continue;
        if (k.ini != 0 && !iniRead) {
            std::wstring text;
            iniThere = fileExists(ini) && readText(ini, &text, 1 << 20);
            if (iniThere) keys = iniKeys(text);
            iniRead = true;
        }
        if (k.ini < 0 && iniThere) continue;
        if (k.ini > 0 && !(iniThere && ((k.section && keys.count(std::wstring(k.section) + L".")) ||
                                       (k.key && std::any_of(keys.begin(), keys.end(), [&](const auto& e) {
                                            const size_t dot = e.first.find(L'.');
                                            return e.first.compare(dot + 1, std::wstring::npos, k.key) == 0;
                                        })))))
            continue;
        hint->kind = k.name;
        hint->dll = path;
        hint->text = std::string(k.name) + " " + narrow(path) + " (";
        if (k.ini > 0) hint->text += narrow(ini) + ": ";
        for (const KnownWiper::Out& o : k.outs) {
            if (o.panel < 0) continue;
            WiperOutput w;
            w.panel = o.panel;
            w.minimum = o.minimum;
            w.maximum = o.maximum;
            if (o.panelKey && keys.count(o.panelKey) && !keys.at(o.panelKey).empty()) w.panel = _wtoi(keys.at(o.panelKey).c_str());
            if (o.maximumKey && keys.count(o.maximumKey) && !keys.at(o.maximumKey).empty()) w.maximum = _wtof(keys.at(o.maximumKey).c_str());
            char buf[96];
            if (w.panel < 0 || w.panel > 255) {
                snprintf(buf, sizeof buf, "%spanel %d is no panel index", hint->outputs.empty() ? "" : ", ", w.panel);
            } else {
                if (w.maximum != w.minimum) snprintf(buf, sizeof buf, "%sats%d %g..%g", hint->outputs.empty() ? "" : ", ", w.panel, w.minimum, w.maximum);
                else snprintf(buf, sizeof buf, "%sats%d, range not given", hint->outputs.empty() ? "" : ", ", w.panel);
                hint->outputs.push_back(w);
            }
            hint->text += buf;
        }
        hint->text += ")";
        return true;
    }
    return false;
}
}  // namespace

// The vehicle's panel file and its needles: see scenario.h.
VehiclePanel readVehiclePanel(const ScenarioInfo& scn) {
    VehiclePanel out;
    if (scn.vehiclePath.empty()) {
        out.note = "the vehicle file is not known (" + scn.vehicleFrom + ")";
        return out;
    }
    std::wstring vtext;
    if (!readText(scn.vehiclePath, &vtext, 1 << 20)) {
        out.note = "the vehicle file " + narrow(scn.vehiclePath) + " could not be read";
        return out;
    }
    for (const std::wstring& raw : lines(vtext)) {
        std::wstring code, comment;
        splitComment(raw, &code, &comment);
        const size_t eq = code.find(L'=');
        if (eq == std::wstring::npos || lower(trim(code.substr(0, eq))) != L"panel") continue;
        const std::wstring v = trim(code.substr(eq + 1));
        if (!v.empty()) out.path = resolveFrom(dirOf(scn.vehiclePath), v);  // (the last one counts)
    }
    if (out.path.empty()) {
        out.note = "the vehicle file " + narrow(scn.vehiclePath) + " names no panel file";
        return out;
    }
    std::wstring ptext;
    if (!fileExists(out.path) || !readText(out.path, &ptext, 4 << 20)) {
        out.note = "the panel file " + narrow(out.path) + " could not be read";
        return out;
    }
    out.read = true;
    out.needles = parsePanelNeedles(ptext);
    out.panelThis = parsePanelThis(ptext);
    out.sections = parsePanelSections(ptext);
    size_t named = 0;
    for (const PanelNeedle& n : out.needles) named += n.named.empty() ? 0 : 1;
    char buf[160];
    snprintf(buf, sizeof buf, "%zu needles with an ats subject, %zu of them named the wiper", out.needles.size(), named);
    out.note = buf;
    return out;
}

std::wstring panelImagePath(const VehiclePanel& vp, const std::wstring& written) {
    if (trim(written).empty() || vp.path.empty()) return L"";
    return resolveFrom(dirOf(vp.path), written);
}

WiperHints findWiperPlugins(const ScenarioInfo& scn) {
    WiperHints out;
    if (scn.vehiclePath.empty()) {
        out.note = "no plug-in looked for: the vehicle file is not known";
        return out;
    }
    const std::wstring vdir = normalizePath(dirOf(scn.vehiclePath));
    // (1) the DLLs the vehicle file names (Ats, Ats32, Ats64) and, one level down, what loaders next to them list
    std::vector<std::wstring> cand;
    std::wstring vtext;
    if (!readText(scn.vehiclePath, &vtext, 1 << 20)) {
        out.note = "no plug-in looked for: the vehicle file could not be read";
        return out;
    }
    for (const std::wstring& raw : lines(vtext)) {
        const std::wstring l = trim(raw);
        const size_t eq = l.find(L'=');
        if (eq == std::wstring::npos) continue;
        const std::wstring key = lower(trim(l.substr(0, eq)));
        if (key != L"ats" && key != L"ats32" && key != L"ats64") continue;
        std::wstring v = trim(l.substr(eq + 1));
        const size_t sc = v.find(L';');
        if (sc != std::wstring::npos) v = trim(v.substr(0, sc));
        if (v.empty()) continue;
        const std::wstring dll = resolveFrom(dirOf(scn.vehiclePath), v);
        cand.push_back(dll);
        loaderListed(dll, cand);
    }
    const size_t named = cand.size();
    // (2) modules loaded in this process whose file lies in the vehicle's folder tree (a plugin of the last
    // vehicle that is still loaded is not in it)
    HMODULE mods[1024];
    DWORD bytes = 0;
    if (K32EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &bytes)) {
        for (DWORD i = 0; i < bytes / sizeof(HMODULE) && i < 1024; ++i) {
            wchar_t path[MAX_PATH] = L"";
            if (!GetModuleFileNameW(mods[i], path, MAX_PATH)) continue;
            const std::wstring full = normalizePath(path);
            if (full.size() > vdir.size() && full.compare(0, vdir.size(), vdir) == 0 && full[vdir.size()] == L'\\') cand.push_back(full);
        }
    }
    std::sort(cand.begin(), cand.end());
    cand.erase(std::unique(cand.begin(), cand.end()), cand.end());
    for (const std::wstring& c : cand) {
        WiperHint h;
        if (endsWithDll(c) && fileExists(c) && matchKnown(c, &h)) out.found.push_back(std::move(h));
    }
    char counts[96];
    snprintf(counts, sizeof counts, "%zu DLLs of the vehicle looked at (%zu named by it or its loaders)", cand.size(), named);
    out.note = counts;
    return out;
}

// The sign of a scenario load - of another scenario or of the same one again: BVE has read a map
// file and, after it, models. A map file alone is not: the window that lists the scenarios reads the
// maps of the scenarios it shows (measured 2026-12-03: opening it and closing it again read one, and
// so did every folder looked at). It loads no models. A station jump, a view change and "start the
// scenario over" read no file at all.
//
// The files noted since the last look are taken in the order BVE read them, and the newest complete
// pair "a map, models after it" counts - not only the newest map: while the picture is paused BVE may
// load a scenario and then open the list window, and the record "map, models, the window's map" is
// still a load (review 2026-12-04, F3). Only the files from the end back to the map before the
// newest model run are looked into. Cheap while nothing was opened: called every frame.
namespace {
void takeFresh() {
    std::vector<std::pair<uint64_t, std::wstring>> fresh;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_fresh.empty()) return;
        fresh.swap(g_fresh);
    }
    uint64_t newestMap = 0;  // the newest map of these
    uint64_t pairMap = 0;    // the newest map of these before the newest model run
    bool runSeen = false;    // a model run was passed (walking back from the newest)
    for (auto f = fresh.rbegin(); f != fresh.rend(); ++f) {
        if (f->second.empty()) {
            runSeen = true;
            continue;
        }
        if ((runSeen || !newestMap) && kindOf(f->second) == K_MAP) {
            if (!newestMap) newestMap = f->first;
            if (runSeen) {
                pairMap = f->first;
                break;
            }
        }
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    // a run with no map of these before it: its map is the newest one looked at earlier
    if (runSeen) g_pairSeq = std::max(g_pairSeq, pairMap ? pairMap : g_mapSeq);
    g_mapSeq = std::max(g_mapSeq, newestMap);
}

// The date not given (month or day 0): today's, the computer's own date.
void setToday(ScenarioInfo& s) {
    if (s.month >= 1 && s.day >= 1) return;
    SYSTEMTIME st;
    GetLocalTime(&st);
    s.month = st.wMonth, s.day = st.wDay;
}

// BveLightUE's settings file next to a scenario or map file: its path up to the last '.' (the extension), then
// ".bvelightue.ini" (the whole path when it has no '.').
std::wstring iniBeside(const std::wstring& path) { return path.substr(0, path.find_last_of(L'.')) + L".bvelightue.ini"; }
}  // namespace

bool scenarioLoadSeen() {
    takeFresh();
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_pairSeq > g_loadSeenSeq;
}

ScenarioInfo loadScenarioInfo() {
    takeFresh();
    // The files read up to the newest model run: what BVE read after its models began is not of
    // the scenario it loaded (the list window opened after the load reads maps and scenarios again,
    // the loaded one's among them: their opens before the run count).
    std::vector<std::pair<uint64_t, std::wstring>> files;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        // this load is taken: the next one shows by models read after a map newer than it
        g_loadSeenSeq = g_pairSeq;
        files.reserve(g_opened.size());
        for (const auto& kv : g_opened) {
            const uint64_t seq = (g_runStart == 0 || kv.second.last < g_runStart) ? kv.second.last : kv.second.beforeRun;
            if (seq) files.push_back({seq, kv.first});
        }
    }
    std::sort(files.begin(), files.end());

    struct Scn {
        uint64_t seq;
        std::wstring path, text;
        std::vector<std::wstring> routes;
    };
    std::vector<Scn> scenarios;
    std::vector<std::pair<uint64_t, std::wstring>> maps, stations;
    for (const auto& f : files) {
        switch (kindOf(f.second)) {
        case K_SCENARIO: {
            Scn s{f.first, f.second, {}, {}};
            if (readText(f.second, &s.text, 1 << 20)) {
                s.routes = routesOf(f.second, s.text);
                scenarios.push_back(std::move(s));
            }
            break;
        }
        case K_MAP: maps.push_back(f); break;  // (sorted: the last one is the newest)
        case K_STATIONS: stations.push_back(f); break;
        default: break;
        }
    }
    ScenarioInfo info;
    setToday(info);  // BveLightUE.Date, when the scenario has one, replaces it below
    // The map in use: the newest map file that a scenario names as its route. (Map files that
    // are only included by others are not named by any scenario.)
    const Scn* scn = nullptr;
    uint64_t mapSeq = 0;  // when the map in use was opened
    for (auto m = maps.rbegin(); m != maps.rend() && !info.found; ++m) {
        for (auto s = scenarios.rbegin(); s != scenarios.rend(); ++s) {
            if (std::find(s->routes.begin(), s->routes.end(), m->second) == s->routes.end()) continue;
            if (!info.found) {
                info.found = true;
                info.mapPath = m->second;
                mapSeq = m->first;
                scn = &*s;
            } else if (scn && s->seq > scn->seq) {
                scn = &*s;  // several scenarios share this map: the one read last
            }
        }
    }
    if (!info.found && !maps.empty()) {
        // no scenario file seen (or none names it): the first map file opened after the last scenario
        info.found = true;
        info.mapPath = maps.front().second;
        mapSeq = maps.front().first;
        for (const auto& m : maps)
            if (!scenarios.empty() && m.first > scenarios.back().seq) {
                info.mapPath = m.second;
                mapSeq = m.first;
                break;
            }
    }
    if (!info.found) return info;
    // The vehicle in use (its panel and plugins: the vehicle's wiper, readVehiclePanel): the scenario's Vehicle file;
    // of several (chosen by weight), the one BVE opened last after the scenario file.
    if (!scn) {
        info.vehicleFrom = "the scenario file is not known";
    } else {
        const std::vector<std::wstring> vehicles = routesOf(scn->path, scn->text, L"vehicle");
        if (vehicles.empty()) {
            info.vehicleFrom = "the scenario names no vehicle file";
        } else if (vehicles.size() == 1) {
            info.vehiclePath = vehicles[0];
            info.vehicleFrom = "the scenario's vehicle file";
        } else {
            uint64_t best = 0;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                for (const std::wstring& v : vehicles) {
                    const auto it = g_opened.find(v);
                    if (it != g_opened.end() && it->second.last > scn->seq && it->second.last > best) best = it->second.last, info.vehiclePath = v;
                }
            }
            info.vehicleFrom = best ? "the one of the scenario's " + std::to_string(vehicles.size()) + " vehicle files BVE opened"
                                    : "the scenario names " + std::to_string(vehicles.size()) + " vehicle files and none was seen opened";
        }
    }
    if (scn) {
        info.scenarioPath = scn->path;
        for (const std::wstring& raw : lines(scn->text)) {
            const std::wstring l = trim(raw);
            const size_t eq = l.find(L'=');
            if (eq != std::wstring::npos && lower(trim(l.substr(0, eq))) == L"title") {
                info.title = trim(l.substr(eq + 1));
                break;
            }
        }
    }

    // The map and the files it includes, read once: its curves and the lists it loads.
    MapWalk walk;
    walk.rootDir = dirOf(info.mapPath);
    bool walked = true;
    try {
        walkMap(info.mapPath, 0, walk);
    } catch (...) {  // out of memory on an absurd file: no signal lights and no turns rather than a crash on BVE's thread
        walked = false;
    }

    // start time: the first row with a time of the station list the map loads. When its Station.Load
    // could not be read, the newest station list BVE opened after the map (one opened before it
    // belongs to a scenario run earlier).
    std::wstring stationList = walked ? walk.stationList : std::wstring();
    if (stationList.empty() && !stations.empty() && stations.back().first > mapSeq) stationList = stations.back().second;
    if (!stationList.empty()) {
        for (const auto& row : listRows(stationList)) {
            double t;
            if ((row.size() > 2 && parseTime(row[2], &t)) || (row.size() > 3 && parseTime(row[3], &t))) {
                info.startSec = t;
                info.hasStart = info.startFromStations = true;
                if (row.size() > 1) info.firstStation = trim(row[1]);
                break;
            }
            // rows without a time (spreadsheet padding, stations passed without a time): look further
        }
    }

    // The VR instrument HUD's stops and speed limits (docs/VR.md): the map's Station[key].Put
    // joined with the station lists' rows (key, name, arrival, departure, ...), both in distance
    // order. Every Station.Load the walk met is merged (a map may load one list for the times
    // and another included file a second one; the last row of a key wins), and the list BVE
    // opened is merged too when the walk found none of it. A Put whose key has no row keeps an
    // empty name (the HUD shows "--", not the internal key like "sta1") and no times.
    if (walked) {
        std::unordered_map<std::wstring, std::vector<std::wstring>> rows;
        std::vector<std::wstring> lists = walk.stationLists;
        if (!stationList.empty() && std::find(lists.begin(), lists.end(), stationList) == lists.end())
            lists.push_back(stationList);
        for (const std::wstring& list : lists)
            for (const auto& row : listRows(list))
                if (row.size() > 1) rows[lower(trim(row[0]))] = row;
        size_t named = 0;
        for (const auto& put : walk.stationPuts) {
            StationStop stop;
            stop.dist = put.first;
            stop.key = put.second;
            const auto row = rows.find(lower(trim(put.second)));
            if (row != rows.end()) {
                if (row->second.size() > 1 && !trim(row->second[1]).empty()) stop.name = trim(row->second[1]), ++named;
                double t;
                if (row->second.size() > 2 && parseTime(row->second[2], &t)) stop.arrSec = t;
                if (row->second.size() > 3 && parseTime(row->second[3], &t)) stop.depSec = t;
            }
            info.stops.push_back(std::move(stop));
        }
        std::stable_sort(info.stops.begin(), info.stops.end(),
                         [](const StationStop& a, const StationStop& b) { return a.dist < b.dist; });
        info.speedLimits = walk.speedLimits;
        std::stable_sort(info.speedLimits.begin(), info.speedLimits.end(),
                         [](const SpeedLimitMark& a, const SpeedLimitMark& b) { return a.dist < b.dist; });
        char buf[320];
        snprintf(buf, sizeof buf, "%zu stops (%zu named from %zu station list(s), %zu rows), %zu speed limit marks (VR HUD)",
                 info.stops.size(), named, lists.size(), rows.size(), info.speedLimits.size());
        info.hudFrom = buf;
        if (!lists.empty()) info.hudFrom += ", station list " + narrow(lists.back());
    }

    // BveLightUE's settings, each key from the first place that has it: the scenario file's comment lines,
    // the file next to it, the file the heading window writes when that folder cannot be written to, the
    // file next to the map. (Until 2026-12-06 only the first place with any setting counted: a scenario
    // file with only ;BveLightUE.Date hid a heading next to it.) Read from the last place to the first,
    // each one overwriting what the one before gave.
    {
        const std::wstring mapSide = iniBeside(info.mapPath);
        std::wstring scnSide, fallback, bveFallback;
        if (scn) {
            const std::wstring side = scn->path + L".bvelightue.ini", side2 = iniBeside(scn->path);
            scnSide = fileExists(side2) || !fileExists(side) ? side2 : side;
        }
        {
            // BveLightUEScenarios\<name>_<hash of the full path>.bvelightue.ini: the name for people, the hash
            // tells apart scenarios of the same name in different folders (FNV-1a of the lower-case path)
            const std::wstring& of = scn ? scn->path : info.mapPath;
            uint32_t h = 2166136261u;
            for (wchar_t c : lower(of)) h = (h ^ (uint32_t)c) * 16777619u;
            const size_t slash = of.find_last_of(L"\\/"), dot = of.find_last_of(L'.');
            const std::wstring name = of.substr(slash + 1, dot != std::wstring::npos && dot > slash + 1 ? dot - slash - 1 : std::wstring::npos);
            wchar_t hex[16];
            swprintf(hex, 16, L"_%08x", h);
            // in writeDir: next to BVE, or the user's folder when BVE's cannot be written to (main.cpp chooseWriteDir)
            fallback = config().writeDir + L"BveLightUEScenarios\\" + name + hex + L".bvelightue.ini";
            if (config().writeDir != config().dir) bveFallback = config().dir + L"BveLightUEScenarios\\" + name + hex + L".bvelightue.ini";
        }
        info.headingFile = scn ? scnSide : mapSide;
        info.routeFile = mapSide;
        info.headingFallback = fallback;
        std::string from;
        auto readFile = [&](const std::wstring& path) {
            std::wstring text;
            if (path.empty() || !fileExists(path) || !readText(path, &text, 1 << 20)) return;
            if (readSettings(info, text, false)) from = narrow(path) + (from.empty() ? "" : ", ") + from;
        };
        readFile(mapSide);
        readFile(bveFallback);  // (one put next to BVE before; the user's file wins over it)
        readFile(fallback);
        if (scn) {
            readFile(scnSide);
            if (readSettings(info, scn->text, true)) from = narrow(scn->path) + (from.empty() ? "" : ", ") + from;
        }
        info.settingsFrom = from;
    }
    // rules for lights and materials: the scenario's file, the map's file, then the general one
    {
        std::vector<std::wstring> sources;
        if (scn) {
            sources.push_back(iniBeside(scn->path));
            sources.push_back(scn->path + L".bvelightue.ini");
        }
        sources.push_back(iniBeside(info.mapPath));
        sources.push_back(config().dir + L"bvelightue-rules.ini");
        for (const std::wstring& src : sources) {
            std::wstring text;
            if (!fileExists(src) || !readText(src, &text, 1 << 20)) continue;
            const size_t had = info.rules.lights.size();
            if (readRules(info.rules, text)) info.rulesFrom += (info.rulesFrom.empty() ? "" : ", ") + narrow(src);
            if (&src == &sources.back())
                for (size_t k = had; k < info.rules.lights.size(); ++k) info.rules.lights[k].general = true;
        }
    }
    if (walked) {
        // the structure lists are read when something asks for their keys: a signal list or train files
        StructureFiles structures;
        int listCount = 0;
        const bool wanted = !walk.signalList.empty() || !walk.trainFiles.empty();
        if (!wanted || structureFilesFrom(walk, structures, &listCount)) {
            signalModelsFrom(walk, structures, listCount, info);
            trainModelsFrom(walk, structures, listCount, info);
        } else {
            info.signalsFrom = "signal list could not be read";
            info.trainsFrom = "the train files could not be read";
        }
        trackTurnsFrom(walk, info);
    } else {
        info.signalsFrom = "signal list could not be read";
        info.trainsFrom = "the train files could not be read";
        info.turnsFrom = "the map's curves could not be read";
    }
    return info;
}

bool parseMonthDay(const std::wstring& text, int* month, int* day) {
    int a = 0, b = 0, c = 0;
    const int n = swscanf(text.c_str(), L"%d%*[-/.]%d%*[-/.]%d", &a, &b, &c);
    if (n == 3) a = b, b = c;  // year-month-day
    else if (n != 2) return false;
    if (a < 1 || a > 12 || b < 1 || b > 31) return false;
    *month = a, *day = b;
    return true;
}

void sunPosition(const ScenarioInfo& s, double timeOfDaySec, double* elevationDeg, double* azimuthDeg, int monthOver, int dayOver) {
    static const int kDaysBefore[12] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
    const double kPi = 3.14159265358979323846, rad = kPi / 180.0;
    const double hours = timeOfDaySec / 3600.0;
    // the date: the settings' when given, else the scenario's (today's when it names none)
    int month = s.month, day = s.day;
    if (monthOver >= 1 && dayOver >= 1) {
        month = monthOver, day = dayOver;
    } else if (month < 1 || day < 1) {  // no scenario read yet
        ScenarioInfo dated;
        setToday(dated);
        month = dated.month, day = dated.day;
    }
    const double dayOfYear = kDaysBefore[std::clamp(month, 1, 12) - 1] + day;
    const double g = 2.0 * kPi / 365.0 * (dayOfYear - 1 + (hours - 12.0) / 24.0);
    const double eqTime = 229.18 * (0.000075 + 0.001868 * cos(g) - 0.032077 * sin(g) - 0.014615 * cos(2 * g) - 0.040849 * sin(2 * g));  // minutes
    const double decl = 0.006918 - 0.399912 * cos(g) + 0.070257 * sin(g) - 0.006758 * cos(2 * g) + 0.000907 * sin(2 * g) -
                        0.002697 * cos(3 * g) + 0.00148 * sin(3 * g);
    const double solarMinutes = hours * 60.0 + eqTime + 4.0 * s.longitudeDeg - 60.0 * s.zoneHours();
    const double ha = (solarMinutes / 4.0 - 180.0) * rad;  // hour angle, 0 at solar noon
    const double lat = s.latitudeDeg * rad;
    const double sinEl = sin(lat) * sin(decl) + cos(lat) * cos(decl) * cos(ha);
    *elevationDeg = asin(std::clamp(sinEl, -1.0, 1.0)) / rad;
    double az = atan2(sin(ha), cos(ha) * sin(lat) - tan(decl) * cos(lat)) / rad + 180.0;
    az = fmod(az + 360.0, 360.0);
    *azimuthDeg = az;
}

}  // namespace bl
