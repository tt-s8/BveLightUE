// The clock of the running scenario and the test keys, through the vehicle's ATS plugin (scenario.h).
#include "common.h"
#include "scenario.h"

#include <atomic>
#include <cmath>
#include <mutex>
#include <vector>

namespace bl {

// ---- the clock of the scenario, from the ATS plugin interface --------------------------------
//
// BVE calls Elapse() of the vehicle's ATS plugin every frame with the state of the vehicle: the
// time of day in milliseconds, the position along the track, the speed. BVE (managed code) gets
// the plugin's functions through kernel32!GetProcAddress, which is a jump stub like CreateFileW:
// its slot is redirected in memory, and a request for "Elapse" of an ATS plugin is answered with
// one of our functions, which notes the state and calls the plugin's own. Nothing on disk is
// changed, neither BVE nor the plugin. A vehicle without an ATS plugin gives no clock. "Initialize"
// is answered the same way: BVE calls it when it sets the vehicle anew - at the start and on every
// jump, where its clock jumps - and the glass must not count that jump as time (GlassBladeIn::resets).
namespace {
struct AtsVehicleState {
    double Location;
    float Speed;
    int Time;
    float BcPressure, MrPressure, ErPressure, BpPressure, SapPressure, Current;
};
struct AtsHandles {
    int Brake, Power, Reverser, ConstantSpeed;
};
using PFN_Elapse = AtsHandles(WINAPI*)(AtsVehicleState, int*, int*);
using PFN_Initialize = void(WINAPI*)(int);  // (the brake position BVE starts the vehicle with)
using PFN_SetNotch = void(WINAPI*)(int);    // SetPower / SetBrake / SetReverser: the mascon's notch
// what kernel32!GetProcAddress jumps to: the same with the caller's address as a third argument
using PFN_GetProcAddress = FARPROC(WINAPI*)(HMODULE, LPCSTR, void*);
PFN_GetProcAddress g_realGetProcAddress;
// one function of ours per plugin BVE loads (a few, in case BVE keeps an old one while loading the next)
constexpr int kElapseSlots = 8;
PFN_Elapse g_elapseReal[kElapseSlots];
PFN_Initialize g_initReal[kElapseSlots];
PFN_SetNotch g_powerReal[kElapseSlots], g_brakeReal[kElapseSlots], g_reverserReal[kElapseSlots];
HMODULE g_elapseModule[kElapseSlots];
int g_elapseNext;
std::mutex g_atsMutex;
std::atomic<int> g_atsTimeMs{0};
std::atomic<double> g_atsLocation{0};
std::atomic<float> g_atsSpeed{0};
std::atomic<double> g_atsSeenAt{-1e9};
std::atomic<uint32_t> g_atsCalls{0};
std::atomic<uint32_t> g_atsInits{0};
// The mascon's notches as BVE tells them to the plugin (SetPower / SetBrake / SetReverser, and
// Initialize's brake position): for the VR instrument HUD's "P0 B1" (docs/VR.md). -1 / -2: not
// told yet (a vehicle without a plugin, or BVE has not called them since the load).
std::atomic<int> g_atsPower{-1}, g_atsBrake{-1}, g_atsReverser{-2};

// Test aid ([Test] AtsKeys = 14@20-20.3,14@45-45.3): ATS keys for the vehicle's plugin without the keyboard,
// so that a test can switch something of the vehicle (its wiper) while BVE's window stays behind the user's
// windows. Each item is <ATS key 0..15>@<press>-<release>, in seconds after the first Elapse of the plugin
// BVE has loaded last. The keys go to that plugin alone, through its own KeyDown / KeyUp of the ATS plugin
// interface, on BVE's thread, right before one of its Elapse calls - as BVE itself calls them (a plugin of
// the scenario before, which BVE may still call while it loads the next, gets none). BVE's own key handling
// (which key of the keyboard is which ATS key) is not part of such a test. (BVE loads a plugin and calls it
// on one thread; the key states below are that thread's.)
using PFN_AtsKey = void(WINAPI*)(int);
struct AtsTestKey {
    int key;
    double down, up;
    int state;  // 0 to come, 1 held, 2 done
};
std::vector<AtsTestKey> g_testKeys;  // filled once, with the first plugin (before any Elapse of ours can run)
bool g_testKeysRead;
std::atomic<int> g_testKeysArm{-1};  // the slot of a plugin just loaded: the times count from its first Elapse (-1: none)
int g_testKeysSlot = -1;             // the slot of the plugin the keys go to
double g_testKeysStart;
PFN_AtsKey g_keyDownReal[kElapseSlots], g_keyUpReal[kElapseSlots];

void readAtsTestKeys() {
    if (g_testKeysRead) return;
    g_testKeysRead = true;
    const std::wstring all = iniSetting(L"Test", L"AtsKeys", L"");
    for (size_t at = 0; at < all.size();) {
        const size_t comma = all.find(L',', at);
        const std::wstring item = all.substr(at, comma == std::wstring::npos ? std::wstring::npos : comma - at);
        AtsTestKey k{};
        int used = 0;  // (the whole item must be read: text after the release time is a mistake, not a key)
        if (swscanf_s(item.c_str(), L" %d @ %lf - %lf %n", &k.key, &k.down, &k.up, &used) == 3 && (size_t)used == item.size() && k.key >= 0 &&
            k.key < 16 && std::isfinite(k.down) && std::isfinite(k.up) && k.down >= 0 && k.up > k.down)
            g_testKeys.push_back(k);
        else if (!item.empty()) log("ats test keys: '%s' is not <key 0..15>@<press s>-<release s> - left out", narrow(item).c_str());
        if (comma == std::wstring::npos) break;
        at = comma + 1;
    }
    if (!g_testKeys.empty()) log("ats test keys: %zu key presses will go to the vehicle's plugin ([Test] AtsKeys)", g_testKeys.size());
}

void sendAtsTestKeys(int slot) {
    const double now = nowSec();
    int armed = slot;
    if (g_testKeysArm.compare_exchange_strong(armed, -1)) {
        // the first Elapse of the plugin loaded last: the keys are its own from here on, their times from now
        for (auto& k : g_testKeys) {
            if (k.state == 1) log("ats test keys: key %d was still held when the next plugin took the keys - it is not released", k.key);
            k.state = 0;
        }
        g_testKeysSlot = slot;
        g_testKeysStart = now;
        if (!g_keyDownReal[slot] || !g_keyUpReal[slot]) log("ats test keys: the plugin has no KeyDown / KeyUp - nothing will be sent");
    }
    if (slot != g_testKeysSlot || !g_keyDownReal[slot] || !g_keyUpReal[slot]) return;
    const double t = now - g_testKeysStart;
    for (auto& k : g_testKeys) {
        if (k.state == 0 && t >= k.down) {
            k.state = 1;
            g_keyDownReal[slot](k.key);
            log("ats test keys: KeyDown(%d) at %.2f s", k.key, t);
        } else if (k.state == 1 && t >= k.up) {
            k.state = 2;
            g_keyUpReal[slot](k.key);
            log("ats test keys: KeyUp(%d) at %.2f s", k.key, t);
        }
    }
}

template <int N> AtsHandles WINAPI elapseThunk(AtsVehicleState vs, int* panel, int* sound) {
    if (!g_testKeys.empty()) sendAtsTestKeys(N);
    g_atsTimeMs.store(vs.Time, std::memory_order_relaxed);
    g_atsLocation.store(vs.Location, std::memory_order_relaxed);
    g_atsSpeed.store(vs.Speed, std::memory_order_relaxed);
    g_atsSeenAt.store(nowSec(), std::memory_order_relaxed);
    g_atsCalls.fetch_add(1, std::memory_order_relaxed);
    return g_elapseReal[N](vs, panel, sound);
}
const PFN_Elapse g_elapseThunks[kElapseSlots] = {&elapseThunk<0>, &elapseThunk<1>, &elapseThunk<2>, &elapseThunk<3>,
                                                 &elapseThunk<4>, &elapseThunk<5>, &elapseThunk<6>, &elapseThunk<7>};

template <int N> void WINAPI setPowerThunk(int notch) {
    g_atsPower.store(notch, std::memory_order_relaxed);
    g_powerReal[N](notch);
}
template <int N> void WINAPI setBrakeThunk(int notch) {
    g_atsBrake.store(notch, std::memory_order_relaxed);
    g_brakeReal[N](notch);
}
template <int N> void WINAPI setReverserThunk(int notch) {
    g_atsReverser.store(notch, std::memory_order_relaxed);
    g_reverserReal[N](notch);
}
const PFN_SetNotch g_powerThunks[kElapseSlots] = {&setPowerThunk<0>, &setPowerThunk<1>, &setPowerThunk<2>, &setPowerThunk<3>,
                                                  &setPowerThunk<4>, &setPowerThunk<5>, &setPowerThunk<6>, &setPowerThunk<7>};
const PFN_SetNotch g_brakeThunks[kElapseSlots] = {&setBrakeThunk<0>, &setBrakeThunk<1>, &setBrakeThunk<2>, &setBrakeThunk<3>,
                                                  &setBrakeThunk<4>, &setBrakeThunk<5>, &setBrakeThunk<6>, &setBrakeThunk<7>};
const PFN_SetNotch g_reverserThunks[kElapseSlots] = {&setReverserThunk<0>, &setReverserThunk<1>, &setReverserThunk<2>, &setReverserThunk<3>,
                                                     &setReverserThunk<4>, &setReverserThunk<5>, &setReverserThunk<6>, &setReverserThunk<7>};

template <int N> void WINAPI initializeThunk(int brake) {
    g_atsBrake.store(brake, std::memory_order_relaxed);  // where BVE sets the vehicle anew
    const uint32_t n = g_atsInits.fetch_add(1, std::memory_order_relaxed) + 1;
    log("ats: Initialize(%d) of slot %d, call %u (the vehicle set anew: a start or a jump)", brake, N, n);
    g_initReal[N](brake);
}
const PFN_Initialize g_initThunks[kElapseSlots] = {&initializeThunk<0>, &initializeThunk<1>, &initializeThunk<2>, &initializeThunk<3>,
                                                   &initializeThunk<4>, &initializeThunk<5>, &initializeThunk<6>, &initializeThunk<7>};

// Whether the plugin watched in slot k is still loaded (g_atsMutex held): the plugin itself or the code its
// Elapse or Initialize points at is still mapped (an export forwarded to another DLL points outside the
// plugin: looking only at the code's module took such a slot for free while in use - review 2026-11-30).
bool elapseSlotLoaded(int k) {
    HMODULE still = nullptr;
    const DWORD fromAddr = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT;
    return g_elapseModule[k] && (g_elapseReal[k] || g_initReal[k] || g_powerReal[k] || g_brakeReal[k] || g_reverserReal[k]) &&
           ((GetModuleHandleExW(fromAddr, (LPCWSTR)g_elapseModule[k], &still) && still == g_elapseModule[k]) ||
            (g_elapseReal[k] && GetModuleHandleExW(fromAddr, (LPCWSTR)g_elapseReal[k], &still)) ||
            (g_initReal[k] && GetModuleHandleExW(fromAddr, (LPCWSTR)g_initReal[k], &still)));
}

FARPROC WINAPI Hook_GetProcAddress(HMODULE mod, LPCSTR name, void* caller) {
    const FARPROC real = g_realGetProcAddress(mod, name, caller);
    if (!real || (ULONG_PTR)name <= 0xFFFF) return real;
    const bool elapse = strcmp(name, "Elapse") == 0, initialize = !elapse && strcmp(name, "Initialize") == 0;
    const bool setPower = !elapse && !initialize && strcmp(name, "SetPower") == 0;
    const bool setBrake = !elapse && !initialize && !setPower && strcmp(name, "SetBrake") == 0;
    const bool setReverser = !elapse && !initialize && !setPower && !setBrake && strcmp(name, "SetReverser") == 0;
    if (!elapse && !initialize && !setPower && !setBrake && !setReverser) return real;
    // only modules that are ATS plugins (they export these as well)
    if (!g_realGetProcAddress(mod, "SetVehicleSpec", caller) || !g_realGetProcAddress(mod, "GetPluginVersion", caller)) return real;
    // Only the plugin BVE itself calls. A plugin that loads further plugins asks for their Elapse
    // the same way; those are left alone - one clock is enough, and with many plugins on one train
    // our small pool of functions would be re-used, making the loader call itself without end.
    HMODULE from = nullptr;
    if (caller && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)caller, &from) && from &&
        g_realGetProcAddress(from, "SetVehicleSpec", caller) && g_realGetProcAddress(from, "Elapse", caller))
        return real;
    std::lock_guard<std::mutex> lock(g_atsMutex);
    int slot = -1;
    for (int i = 0; i < kElapseSlots; ++i)
        if (g_elapseModule[i] == mod) slot = i;
    if (slot < 0) {
        // a free one: never one whose plugin is still loaded - its Elapse would then run the wrong
        // plugin (or itself, without end). With none free the plugin is simply not watched.
        for (int i = 0; i < kElapseSlots && slot < 0; ++i) {
            const int k = (g_elapseNext + i) % kElapseSlots;
            if (!elapseSlotLoaded(k)) slot = k;
        }
        if (slot < 0) {
            log("ats: no free function for another plugin - it is not watched");
            return real;
        }
        g_elapseNext = slot + 1;
        g_elapseReal[slot] = nullptr, g_initReal[slot] = nullptr;  // (BVE may ask for them in any order)
        g_powerReal[slot] = g_brakeReal[slot] = g_reverserReal[slot] = nullptr;
    }
    g_elapseModule[slot] = mod;
    wchar_t path[MAX_PATH] = L"";
    GetModuleFileNameW(mod, path, MAX_PATH);
    if (setPower || setBrake || setReverser) {
        (setPower ? g_powerReal : setBrake ? g_brakeReal : g_reverserReal)[slot] = (PFN_SetNotch)real;
        return (FARPROC)(setPower ? g_powerThunks : setBrake ? g_brakeThunks : g_reverserThunks)[slot];
    }
    if (initialize) {
        g_initReal[slot] = (PFN_Initialize)real;
        log("ats: Initialize of %s is watched (a jump of the scenario's clock), slot %d, real %p, caller %p", narrow(path).c_str(), slot, (void*)real, caller);
        logFlush();
        return (FARPROC)g_initThunks[slot];
    }
    g_elapseReal[slot] = (PFN_Elapse)real;
    readAtsTestKeys();
    if (!g_testKeys.empty()) {
        g_keyDownReal[slot] = (PFN_AtsKey)g_realGetProcAddress(mod, "KeyDown", caller);
        g_keyUpReal[slot] = (PFN_AtsKey)g_realGetProcAddress(mod, "KeyUp", caller);
        g_testKeysArm = slot;
    }
    log("ats: Elapse of %s is watched (the scenario's clock), slot %d, real %p, caller %p", narrow(path).c_str(), slot, (void*)real, caller);
    logFlush();
    return (FARPROC)g_elapseThunks[slot];
}
}  // namespace

void installAtsHook() {
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    auto* stub = k32 ? (const uint8_t*)GetProcAddress(k32, "GetProcAddress") : nullptr;
    // On 64-bit Windows the export is "mov r8, [rsp]; jmp [slot]": it passes its caller's address
    // on to GetProcAddressForCaller in kernelbase. That slot is redirected.
    static const uint8_t kStub[7] = {0x4C, 0x8B, 0x04, 0x24, 0x48, 0xFF, 0x25};
    if (!stub || memcmp(stub, kStub, sizeof kStub) != 0) {
        log("ats hook: kernel32!GetProcAddress has an unknown form (%02X %02X %02X %02X %02X %02X %02X) - the scenario's clock is not available", stub ? stub[0] : 0,
            stub ? stub[1] : 0, stub ? stub[2] : 0, stub ? stub[3] : 0, stub ? stub[4] : 0, stub ? stub[5] : 0, stub ? stub[6] : 0);
        return;
    }
    int32_t disp;
    memcpy(&disp, stub + 7, 4);
    auto* slot = (ULONG_PTR*)(stub + 11 + disp);
    DWORD old;
    if (!VirtualProtect(slot, sizeof *slot, PAGE_READWRITE, &old)) {
        log("ats hook: the jump slot cannot be changed (%lu)", GetLastError());
        return;
    }
    g_realGetProcAddress = (PFN_GetProcAddress)*slot;
    *slot = (ULONG_PTR)&Hook_GetProcAddress;
    VirtualProtect(slot, sizeof *slot, old, &old);
    log("ats hook installed (the scenario's clock is read from what BVE passes to the ATS plugin)");
}

AtsClock atsClock() {
    AtsClock c;
    c.calls = g_atsCalls.load(std::memory_order_relaxed);
    c.valid = c.calls > 0 && nowSec() - g_atsSeenAt.load(std::memory_order_relaxed) < 2.0;
    c.timeMs = g_atsTimeMs.load(std::memory_order_relaxed);
    c.location = g_atsLocation.load(std::memory_order_relaxed);
    c.speed = g_atsSpeed.load(std::memory_order_relaxed);
    c.inits = g_atsInits.load(std::memory_order_relaxed);
    c.powerNotch = g_atsPower.load(std::memory_order_relaxed);
    c.brakeNotch = g_atsBrake.load(std::memory_order_relaxed);
    c.reverser = g_atsReverser.load(std::memory_order_relaxed);
    return c;
}

bool atsPluginLoaded() {
    std::lock_guard<std::mutex> lock(g_atsMutex);
    for (int k = 0; k < kElapseSlots; ++k)
        if (elapseSlotLoaded(k)) return true;
    return false;
}

}  // namespace bl
