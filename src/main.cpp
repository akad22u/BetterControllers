// BetterControllers: a Quick Settings style flyout for game controllers.
//
// Speed rules: the window is created once and stays hidden, opening paints from cached state,
// and everything that touches a device happens on the worker thread. Nothing polls while idle.
#include "devices.h"
#include "engine.h"
#include <initguid.h>
#include <windowsx.h>
#include <shellapi.h>
#include <shlobj_core.h>
#include <dbt.h>
#include <cfgmgr32.h>
#include <hidsdi.h>
#include <bthdef.h>
#include <bluetoothapis.h>
#include <d2d1.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <uiautomation.h>
#include <wrl/client.h>
#include <winrt/base.h>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <set>
#include <mutex>
#include <thread>
#ifdef TESTING
#include <cstdio>
#include <xinput.h>
#endif

using Microsoft::WRL::ComPtr;
#ifdef TESTING
inline namespace takeover { HANDLE OpenHidHide(); bool GetNames(HANDLE, DWORD, std::vector<std::wstring>&); }
#endif

namespace {

constexpr UINT WM_TRAY = WM_APP + 1, WM_SNAPSHOT = WM_APP + 2, WM_FOUND = WM_APP + 3, WM_PAIRED = WM_APP + 4,
               WM_ACTION_DONE = WM_APP + 5, WM_OPEN = WM_APP + 6, WM_HID_CHANGED = WM_APP + 7, WM_DOCKPOS = WM_APP + 8, WM_QUICK_GONE = WM_APP + 9,
               WM_COMBO = WM_APP + 10, WM_PADBUTTON = WM_APP + 11, WM_SLIDE = WM_APP + 12;
constexpr UINT_PTR TIMER_SETTLE = 1, TIMER_LIVE = 2, TIMER_IDLE = 3, TIMER_RESCAN = 4, TIMER_DOCK = 5, TIMER_FINDQUICK = 6, TIMER_CLOSING = 7;
constexpr wchar_t kClass[] = L"ControllersFlyout";
constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr float PADX = 24, HEADER = 52, ROW = 64, FOOTER = 48;

// ---------------------------------------------------------------- state (UI thread only)
enum class Page { List, Pad, Map, Haptics, Motion, Pair, AddKbm, Settings };
enum class Act {
    None, OpenPad, Disconnect, AskRemove, Remove, OpenPair, Back, PairItem, BtSettings,
    LightMode, Hue, Bright, PlayerLights, OpenMap, MapButton, MapClear, MapMouse, MapReset,
    TakeOver, OpenSettings, OptQuick, OptStart, OptGameBar, OpenKbm, PickKeyboard, PickMouse, AddKbm,
    OptVirtual, MapSwap, KbmPlay, KbmSpeed, Center, CenterUndo,
    AskRepair, Repair, Rename, Rejoin, OpenHaptics, OpenMotion, Vib, VibAccurate, VibTriggers, VibTest, TrigMode, TrigPower,
    TouchMouse, GyroMode, GyroAim, GyroSpeed, Dead, Idle, OptHotkey
};
struct Hit { D2D1_RECT_F r; Act act; std::wstring id; int n; };

// The two windows: the flyout by the tray (or docked into Quick Settings), and the settings window.
struct View {
    HWND wnd = nullptr;
    bool window = false;
    UINT dpi = 96;
    float w = 360;                               // width of the page being drawn
    float cw = 0, ch = 0;                        // settings window: client size
    float ox = 0, oy = 0, scroll = 0;            // where the page being drawn sits, for hit testing
    std::vector<Hit> hits;
    int hover = -1, focus = -1;
    bool focusVisible = false, tracking = false;
    HDC dc = nullptr;                            // finished pixels
    HBITMAP frame = nullptr;
    SIZE size{};
    UINT drawnDpi = 0;
    bool dirty = true;
} g_fly, g_win;
View* V = &g_fly;                                // the one being drawn or handling input
struct Use { View* old = V; Use(View& v) { V = &v; } ~Use() { V = old; } };
constexpr float SIDE = 268;                      // sidebar of the settings window
ULONGLONG g_winOpened = 0;

HWND g_wnd;                                      // the flyout, which also receives all background messages
Page g_page = Page::Settings;                    // the settings window's page; the flyout always shows the list
std::wstring g_padId;                           // the controller shown on the Pad and Map pages
bool g_swap = false;                            // the two buttons trade places, instead of only g_capture becoming the other
int g_capture = -1;                             // button waiting for a key on the Map page
constexpr int COMBO_PAD = 0x1000;               // added to controller buttons, to tell them from keys
struct Combo {                                  // everything pressed since g_capture was picked
    std::vector<int> keys;
    uint32_t mods = 0, pads = 0;
    std::set<int> held;
} g_combo;
int g_comboFor = -1;
bool g_winActive = false;
Snapshot g_snap;
bool g_haveSnap = false;
std::vector<Found> g_found;
std::map<std::wstring, std::wstring> g_busy;    // id -> status text while an action runs
std::map<std::wstring, std::wstring> g_note;    // id -> result worth telling the user
bool g_confirmRemove = false, g_confirmRepair = false;
Pad g_repair;                                    // being paired again; no id = none
bool g_repairTried = false;                      // found and paired automatically once, after that it's up to the user
std::wstring g_repaired;                         // paired, waiting for Windows to list it
// Does a pairing id ("Bluetooth#Bluetooth<radio>-98:b6:ea:00:00:01") belong to this address ("98B6EA000001")?
bool SameAddress(const std::wstring& found, const std::wstring& address) {
    std::wstring hex;
    for (wchar_t c : found.substr(found.rfind(L'-') + 1)) if (iswxdigit(c)) hex += (wchar_t)towupper(c);
    return address.size() == 12 && hex == address;
}
bool SubPage(Page p) { return p == Page::Map || p == Page::Haptics || p == Page::Motion; }     // reached from a controller's page
bool IsSlider(Act a) { return a == Act::Hue || a == Act::Bright || a == Act::Vib || a == Act::TrigPower || a == Act::GyroSpeed || a == Act::Dead; }
float g_pageH = 0;                               // height of the settings page as last drawn
HWND g_edit = nullptr;                           // the name being typed
std::wstring g_editId;
uint32_t g_hotkey = 'C' | MAP_CTRL | MAP_ALT;    // opens the settings window; 0 = none
bool g_hotOk = true, g_hotCapture = false;
ULONGLONG g_hiddenAt = 0;
HANDLE g_radio = nullptr;
HDEVNOTIFY g_radioNotify = nullptr;
HCMNOTIFICATION g_hidNotify = nullptr;
UINT g_taskbarCreated;
HICON g_trayIcon = nullptr;

// Keyboard & mouse players
struct KbmPlayer { std::wstring id, keyboard, mouse, keyboardName, mouseName; };
std::vector<KbmPlayer> g_players;               // guarded by g_cfgLock
std::atomic<bool> g_wantInputs = false;         // the worker lists keyboards and mice while this is set
std::wstring g_pickKeyboard, g_pickMouse, g_lastUsed;   // choices on the add page, and the device used last

// Docking into Quick Settings
RECT g_dockSeen{};                              // previous reading, used to tell when the shell has settled
ULONGLONG g_dockOpened = 0;
int g_dockTicks = 0;
bool g_docked = false;                          // shown as a card in the Quick Settings stack
RECT g_dockCard{};                              // topmost Quick Settings card, screen pixels
HWND g_quick = nullptr;                         // the shell's Quick Settings window
HWINEVENTHOOK g_quickHook = nullptr;
HANDLE g_shell = nullptr, g_shellWait = nullptr;

// Pointer drags: sliders and reordering
struct { Act act = Act::None; std::wstring id; float startY = 0, dy = 0; bool moved = false; D2D1_RECT_F r{}; } g_drag;

// Shared with the worker thread
std::mutex g_cfgLock;
std::map<std::wstring, PadConfig> g_cfg;
std::vector<std::wstring> g_order;              // the user's player order

std::set<std::wstring> g_benched;                // on, but taken out of play by the user

std::atomic<bool> g_virtualOn = true, g_virtualOk = false;   // the setting, and whether the driver answers
bool Virtual() { return g_virtualOn && g_virtualOk; }

PadConfig ConfigOf(const std::wstring& id) {
    std::lock_guard l(g_cfgLock);
    auto it = g_cfg.find(id);
    if (it == g_cfg.end()) it = g_cfg.emplace(id, LoadConfig(id)).first;
    return it->second;
}
void LoadOrder() {
    wchar_t buf[4096] = {};
    DWORD n = sizeof buf - 4;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Controllers", L"Order", RRF_RT_REG_MULTI_SZ, nullptr, buf, &n)) return;
    for (wchar_t* p = buf; *p; p += wcslen(p) + 1) g_order.emplace_back(p);
}
void SaveOrder() {
#ifdef TESTING
    return;                                      // tests must not touch the user's settings
#else
    std::wstring all;
    { std::lock_guard l(g_cfgLock); for (auto& id : g_order) { all += id; all += L'\0'; } }
    all += L'\0';
    RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\Controllers", L"Order", REG_MULTI_SZ, all.data(), (DWORD)(all.size() * sizeof(wchar_t)));
#endif
}
const std::wstring kPlayers = L"Software\\Controllers\\Players";
void LoadPlayers() {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kPlayers.c_str(), 0, KEY_READ, &k)) return;
    wchar_t name[128];
    for (DWORD i = 0, n = 128; !RegEnumKeyExW(k, i, name, &n, nullptr, nullptr, nullptr, nullptr); i++, n = 128) {
        auto text = [&](const wchar_t* v) { wchar_t b[256] = {}; DWORD c = sizeof b; RegGetValueW(k, name, v, RRF_RT_REG_SZ, nullptr, b, &c); return std::wstring(b); };
        g_players.push_back({ name, text(L"Keyboard"), text(L"Mouse"), text(L"KeyboardName"), text(L"MouseName") });
    }
    RegCloseKey(k);
}
void SavePlayer([[maybe_unused]] const KbmPlayer& p) {
#ifndef TESTING
    const std::wstring key = kPlayers + L"\\" + p.id;
    for (auto& [n, v] : { std::pair{ L"Keyboard", p.keyboard }, { L"Mouse", p.mouse }, { L"KeyboardName", p.keyboardName }, { L"MouseName", p.mouseName } })
        RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), n, REG_SZ, v.c_str(), (DWORD)((v.size() + 1) * sizeof(wchar_t)));
#endif
}
// Adds keyboard & mouse players to a snapshot. One counts as connected while both devices are there.
void AddPlayers(Snapshot& s) {
    std::vector<KbmPlayer> players;
    { std::lock_guard l(g_cfgLock); players = g_players; }
    if (players.empty() && !g_wantInputs) return;
    s.inputs = ListInputDevices();
    for (auto& k : players) {
        Pad p;
        p.kbm = true;
        p.id = k.id; p.name = L"Keyboard & Mouse";
        p.keyboard = k.keyboard; p.mouse = k.mouse; p.keyboardName = k.keyboardName; p.mouseName = k.mouseName;
        bool kb = false, mouse = false;
        for (auto& d : s.inputs) {
            if (d.isKeyboard && d.id == k.keyboard) { kb = true; p.battery = d.battery; }
            if (d.isMouse && d.id == k.mouse) mouse = true;
        }
        p.connected = kb && mouse;
        s.pads.push_back(std::move(p));
    }
}

// Connected pads first, each group in the user's order. A connected pad's position is its player number.
void Arrange(std::vector<Pad>& pads) {
    std::lock_guard l(g_cfgLock);
    for (auto& p : pads) if (std::find(g_order.begin(), g_order.end(), p.id) == g_order.end()) g_order.push_back(p.id);
    auto rank = [&](const Pad& p) { return std::find(g_order.begin(), g_order.end(), p.id) - g_order.begin() + (p.connected ? 0 : 100000); };
    std::stable_sort(pads.begin(), pads.end(), [&](const Pad& a, const Pad& b) { return rank(a) < rank(b); });
}

// ---------------------------------------------------------------- worker
std::mutex g_jobLock;
std::condition_variable g_jobCv;
std::deque<std::function<void()>> g_jobs;
bool g_refreshQueued = false, g_refreshBattery = false, g_quit = false;
struct SonyBattery { int percent = -1; bool charging = false, full = false, cable = false; };
// PlayStation pads only report their charge in steps, and many never reach the top one: they say "full" at step 8.
// So the step seen at "full" is remembered per pad and counts as the top. Shown to the nearest 5, there is nothing finer.
struct Gauge {
    int level = -1, state = 0;
    int top = 9;
};
SonyBattery ReadGauge(Gauge& g, const SonyPower& w) {
    const bool charge = w.state == 1;
    int level = w.level;
    // The step follows the voltage, which wobbles with load: a single step the wrong way isn't real.
    if (g.level >= 0 && g.state == w.state && level == g.level + (charge ? -1 : 1)) level = g.level;
    g.level = level; g.state = w.state;
    SonyBattery b{ 100, charge, w.state == 2, w.cable };
    if (w.state == 2) g.top = std::clamp(w.level, 5, 9);
    else if (level <= g.top) b.percent = std::clamp((int)std::lround((level + 0.5) * 20 / (g.top + 1)) * 5, 5, 95);
    else if (charge) b.percent = 95;
    return b;
}
std::map<std::wstring, Gauge> g_gauges;         // worker thread only
std::map<std::wstring, SonyBattery> g_sony;     // worker thread only

void Post(UINT msg, void* p) { if (!PostMessageW(g_wnd, msg, 0, (LPARAM)p)) { /* window is gone, process is exiting */ } }

void PublishSnapshot(Snapshot s) {
    for (auto& p : s.pads)
        if (auto it = g_sony.find(p.id); it != g_sony.end() && p.battery < 0) {
            const auto& b = it->second;
            p.battery = b.percent;
            if (p.connected) { p.charging = b.charging; p.full = b.full; p.cable |= b.cable; }
        }
    Post(WM_SNAPSHOT, new Snapshot(std::move(s)));
}

// Sends light changes only when the wanted state differs from what the pad was last told.
// Windows has four Xbox controller places. A real Xbox pad always takes one, and its virtual copy another, so
// when that doesn't fit games get the real pads instead. All of them: XInput can't tell us which is which.
bool IsXInput(const Pad& p) { return IsXbox(p) && p.hidPath.empty(); }
bool CanPlay(const Pad& p) { return p.kbm || !p.hidPath.empty() || IsXInput(p); }
// A keyboard & mouse player that isn't playing keeps its place in the order only while there is room.
bool Idle(const Pad& p) { return p.kbm && !ConfigOf(p.id).play; }
struct Places { int players = 0, idle = 0, xbox = 0; };
Places CountPlaces(const std::vector<Pad>& pads, const Pad* joining = nullptr) {
    Places n;
    for (auto& p : pads) if ((p.connected || &p == joining) && CanPlay(p)) { if (Idle(p)) n.idle++; else n.players++; n.xbox += IsXInput(p); }
    return n;
}
bool XboxDirect(const std::vector<Pad>& pads, const Pad* joining = nullptr) {
    const Places n = CountPlaces(pads, joining);
    return n.xbox && n.players + n.xbox > 4;
}
std::map<std::wstring, int> AssignSlots(const std::vector<Pad>& pads, bool stayDirect = false) {      // in player order
    const bool direct = stayDirect || XboxDirect(pads);
    const Places n = CountPlaces(pads);
    std::map<std::wstring, int> slots;
    int places = 4 - n.xbox;                     // real Xbox pads take one each, hidden or not
    int spare = places - (direct ? n.players - n.xbox : n.players);
    for (auto& p : pads) {
        if (!p.connected || !CanPlay(p) || (direct && IsXInput(p)) || (int)slots.size() >= places) continue;
        if (Idle(p) && spare-- <= 0) continue;
        const int k = (int)slots.size();
        slots[p.id] = k;
    }
    return slots;
}

// A game that has seen the real pad keeps seeing it even after it is hidden, and a copy would then be a second
// controller. So once direct, Xbox pads stay direct until they have been off.
std::atomic<bool> g_direct = false;

void QueueRefresh(bool battery);
void ApplyFeatures(Snapshot& s) {
    static std::map<std::wstring, std::wstring> applied;
    static std::map<std::wstring, std::vector<std::wstring>> instances;
    static std::map<std::wstring, Haptics> triggers;
    std::vector<Animated> rainbow;
    auto nodes = [](const Pad& p) {
        std::vector<std::wstring> v;
        if (!p.instance.empty()) v.push_back(p.instance);
        if (!p.instance2.empty()) v.push_back(p.instance2);
        if (IsXbox(p) && p.link == Link::Usb) v.push_back(p.id);
        return v;
    };
    Arrange(s.pads);

    // Virtual controllers, one per player that can feed one, in player order.
    std::map<std::wstring, int> slots;
    const bool driver = VirtualAvailable();
    if (driver != g_virtualOk) { g_virtualOk = driver; Post(WM_SNAPSHOT, nullptr); }
    const bool anyXbox = std::any_of(s.pads.begin(), s.pads.end(), [](const Pad& p) { return p.connected && IsXInput(p); });
    const bool direct = Virtual() && anyXbox && (g_direct || XboxDirect(s.pads));
    if (direct != g_direct) { g_direct = direct; Post(WM_SNAPSHOT, nullptr); }
    if (Virtual()) slots = AssignSlots(s.pads, direct);
    if (!SetVirtualCount((int)slots.size())) { slots.clear(); SetVirtualCount(0); }
    std::vector<KbmInput> kbm;
    std::map<std::wstring, PadConfig> cfg;
    std::vector<std::wstring> hide;
    int player = 0;
    for (auto& p : s.pads) {
        if (!p.connected) {
            applied.erase(p.id);
            triggers.erase(p.id);
            if (p.benched) { auto v = nodes(p); hide.insert(hide.end(), v.begin(), v.end()); continue; }
            // Stay hidden while off, so that nothing else can grab the pad as it reconnects.
            if (auto it = instances.find(p.id); it != instances.end() && ((Virtual() && !(IsXInput(p) && XboxDirect(s.pads, &p))) || ConfigOf(p.id).takeOver)) hide.insert(hide.end(), it->second.begin(), it->second.end());
            continue;
        }
        player++;
        PadConfig c = cfg[p.id] = ConfigOf(p.id);
        const auto slot = slots.find(p.id);
        if (p.kbm) { if (c.play && slot != slots.end()) kbm.push_back({ p.id, p.keyboard, p.mouse, slot->second, c.speed }); continue; }
        if ((slot != slots.end() || (c.takeOver && !p.hidPath.empty())) && !p.instance.empty()) {     // games should see one controller, not two
            auto& v = instances[p.id] = nodes(p);
            hide.insert(hide.end(), v.begin(), v.end());
        }
        if (p.hidPath.empty()) continue;
        auto b = g_sony.find(p.id);
        Rgb rgb = LightColor(c, b == g_sony.end() ? -1 : b->second.percent);
        std::wstring& last = applied[p.id];
        const bool custom = c.light != 0, restore = !custom && !last.empty() && last[0] == L'c';
        const int lights = c.playerLights ? std::min(player, 4) : 0;
        std::wstring want = (custom ? L"c" + std::to_wstring(rgb.r << 16 | rgb.g << 8 | rgb.b) : std::wstring(L"d")) + L"/" + std::to_wstring(lights) + (c.light == 3 ? L"/r" : L"");
        if (want != last && SendLights(p, custom || restore, rgb, lights, custom && (last.empty() || last[0] == L'd'))) last = want;
        if (c.light == 3) rainbow.push_back({ p, c.bright, lights });
        Haptics& told = triggers[p.id];
        if ((c.haptics.trigger[0] != told.trigger[0] || c.haptics.trigger[1] != told.trigger[1] || c.haptics.power != told.power) && SendTriggers(p, c.haptics)) told = c.haptics;
    }
    SyncRainbow(rainbow);
    SyncTakeOver(hide);
    SyncMappings(s.pads, cfg, slots);
    SyncKbm(kbm);
    // A controller nobody feeds would otherwise keep the last thing it was sent, held forever.
    for (auto& p : s.pads) if (auto it = slots.find(p.id); it != slots.end() && p.kbm && !cfg[p.id].play) SubmitVirtual(it->second, {});
}

// Takes the sticks' current position as their centre. Runs on the worker.
void CenterSticks(const std::wstring& id) {
    std::array<int16_t, 4> at{}, lo, hi;
    std::array<int, 4> sum{};
    lo.fill(32767); hi.fill(-32768);
    std::wstring problem;
    for (int n = 0; n < 12 && problem.empty(); n++, Sleep(30)) {
        if (!ReadSticks(id, at)) problem = L"Couldn't read the sticks";
        for (int i = 0; i < 4; i++) { sum[i] += at[i]; lo[i] = std::min(lo[i], at[i]); hi[i] = std::max(hi[i], at[i]); }
    }
    for (int i = 0; i < 4; i++) {
        if (problem.empty() && hi[i] - lo[i] > 5000) problem = L"Let go of the sticks and try again";
        if (problem.empty() && std::abs(sum[i] / 12) > 24000) problem = L"A stick is pushed too far";
    }
    if (problem.empty()) {
        PadConfig c = ConfigOf(id);
        for (int i = 0; i < 4; i++) c.center[i] = (int16_t)(sum[i] / 12);
        { std::lock_guard l(g_cfgLock); g_cfg[id] = c; }
#ifndef TESTING
        SaveConfig(id, c);
#endif
        QueueRefresh(false);
    }
    Post(WM_ACTION_DONE, new std::pair<std::wstring, std::wstring>(id, problem));
}

void DoRefresh(bool battery) {
    Snapshot s = TakeSnapshot();
    AddPlayers(s);
    {
        std::lock_guard l(g_cfgLock);
        for (auto& p : s.pads) if (g_benched.count(p.id)) {
            if (p.connected) { p.connected = false; p.benched = true; }
            else if (!p.kbm) g_benched.erase(p.id);                     // really off now, so it may join again when it's next turned on
        }
    }
    for (auto& p : s.pads) if (!p.connected) g_gauges.erase(p.id);
    PublishSnapshot(s);                          // connection state first, slower battery reads after
    bool changed = false;
    for (auto& p : s.pads) {
        if (p.hidPath.empty() || (!battery && g_sony.count(p.id))) continue;
        SonyPower w;
        if (!ReadSonyPower(p, w)) continue;
        const std::wstring key = L"Software\\Controllers\\Power\\" + p.id;
        auto [it, fresh] = g_gauges.try_emplace(p.id);
        Gauge& g = it->second;
        if (fresh) { DWORD n = 4; RegGetValueW(HKEY_CURRENT_USER, key.c_str(), L"Top", RRF_RT_REG_DWORD, nullptr, &g.top, &n); g.top = std::clamp(g.top, 5, 9); }
        const int before = g.top;
        g_sony[p.id] = ReadGauge(g, w);
#ifndef TESTING
        if (g.top != before) RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), L"Top", REG_DWORD, &g.top, 4);
#else
        (void)before;
#endif
        changed = true;
    }
    if (changed) PublishSnapshot(s);
    ApplyFeatures(s);
}

void QueueRefresh(bool battery) {                // bursts of device events collapse into one refresh
    { std::lock_guard l(g_jobLock); g_refreshQueued = true; g_refreshBattery |= battery; }
    g_jobCv.notify_one();
}
void QueueJob(std::function<void()> f) {
    { std::lock_guard l(g_jobLock); g_jobs.push_back(std::move(f)); }
    g_jobCv.notify_one();
}
void WorkerMain() {
    winrt::init_apartment();
    for (;;) {
        std::function<void()> job;
        bool battery = false;
        {
            std::unique_lock l(g_jobLock);
            g_jobCv.wait(l, [] { return g_quit || g_refreshQueued || !g_jobs.empty(); });
            if (g_quit) break;
            if (!g_jobs.empty()) { job = std::move(g_jobs.front()); g_jobs.pop_front(); }
            else { battery = g_refreshBattery; g_refreshQueued = g_refreshBattery = false; }
        }
        if (job) job(); else DoRefresh(battery);
    }
    for (auto& p : TakeSnapshot().pads) {         // leave the triggers as they were
        const Haptics h = ConfigOf(p.id).haptics;
        if (p.connected && !p.hidPath.empty() && (h.trigger[0] || h.trigger[1])) SendTriggers(p, {});
    }
    StopMappings();
    SyncKbm({});
    SetVirtualCount(0);
    SyncTakeOver({});                            // never leave a controller hidden when the app isn't running
}

// ---------------------------------------------------------------- theme
struct Theme { D2D1_COLOR_F bg, footer, line, text, dim, card, cardHover, accent, onAccent, bad, good; bool dark; } g_theme;

DWORD RegDword(const wchar_t* key, const wchar_t* name, DWORD fallback) {
    DWORD v = fallback, n = sizeof v;
    RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_DWORD, nullptr, &v, &n);
    return v;
}
void LoadTheme() {
    const wchar_t* key = L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize";
    bool dark = !RegDword(key, L"SystemUsesLightTheme", 0);
    BYTE pal[32] = {};
    DWORD n = sizeof pal;
    bool havePal = !RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Accent", L"AccentPalette", RRF_RT_REG_BINARY, nullptr, pal, &n) && n == 32;
    auto hex = [](UINT c, float a = 1) { return D2D1::ColorF(c, a); };
    const BYTE* a = pal + (dark ? 4 : 16);       // light 2 on dark, dark 1 on light, like the shell
    g_theme.dark = dark;
    g_theme.accent = havePal ? D2D1::ColorF(a[0] / 255.f, a[1] / 255.f, a[2] / 255.f) : hex(dark ? 0x4CC2FF : 0x005FB8);
    if (dark) {
        g_theme.bg = hex(0x242424); g_theme.footer = hex(0x1C1C1C); g_theme.line = hex(0x3A3A3A);
        g_theme.text = hex(0xFFFFFF); g_theme.dim = hex(0xB4B4B4); g_theme.card = hex(0x323232); g_theme.cardHover = hex(0x3C3C3C);
        g_theme.onAccent = hex(0x000000); g_theme.bad = hex(0xFF99A4); g_theme.good = hex(0x6CCB5F);
    } else {
        g_theme.bg = hex(0xF2F2F2); g_theme.footer = hex(0xE8E8E8); g_theme.line = hex(0xD4D4D4);
        g_theme.text = hex(0x1A1A1A); g_theme.dim = hex(0x5C5C5C); g_theme.card = hex(0xFBFBFB); g_theme.cardHover = hex(0xE6E6E6);
        g_theme.onAccent = hex(0xFFFFFF); g_theme.bad = hex(0xC42B1C); g_theme.good = hex(0x0F7B0F);
    }
    for (HWND w : { g_wnd, g_win.wnd }) {
        if (!w) continue;
        BOOL d = dark;
        DwmSetWindowAttribute(w, DWMWA_USE_IMMERSIVE_DARK_MODE, &d, sizeof d);
        COLORREF b = dark ? RGB(0x3E, 0x3E, 0x3E) : RGB(0xC8, 0xC8, 0xC8), c = dark ? RGB(0x1C, 0x1C, 0x1C) : RGB(0xE8, 0xE8, 0xE8);
        DwmSetWindowAttribute(w, DWMWA_BORDER_COLOR, &b, sizeof b);
        if (w == g_win.wnd) DwmSetWindowAttribute(w, DWMWA_CAPTION_COLOR, &c, sizeof c);   // one surface with the sidebar
    }
}

// ---------------------------------------------------------------- start with Windows
std::wstring ExePath() { wchar_t p[MAX_PATH * 4]; GetModuleFileNameW(nullptr, p, ARRAYSIZE(p)); return p; }
constexpr wchar_t kRunName[] = L"BetterControllers";
bool AutoStart() { return !RegGetValueW(HKEY_CURRENT_USER, kRunKey, kRunName, RRF_RT_REG_SZ, nullptr, nullptr, nullptr); }
void SetAutoStart(bool on) {
    if (on) { std::wstring v = L"\"" + ExePath() + L"\" --hidden"; RegSetKeyValueW(HKEY_CURRENT_USER, kRunKey, kRunName, REG_SZ, v.c_str(), (DWORD)((v.size() + 1) * 2)); }
    else RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, kRunName);
}

bool DockEnabled() { return RegDword(L"Software\\Controllers", L"InQuickSettings", 1) != 0; }
void SetDockEnabled(DWORD on) { RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\Controllers", L"InQuickSettings", REG_DWORD, &on, sizeof on); }
// Windows' own switch for "open Game Bar using this button on a controller"
constexpr wchar_t kGameBar[] = L"Software\\Microsoft\\GameBar";
bool GameBarButton() { return RegDword(kGameBar, L"UseNexusForGameBarEnabled", 1) != 0; }
void SetGameBarButton(DWORD on) { RegSetKeyValueW(HKEY_CURRENT_USER, kGameBar, L"UseNexusForGameBarEnabled", REG_DWORD, &on, sizeof on); }

// ---------------------------------------------------------------- drawing
// The software rasteriser is deliberate: for a window this small it is quicker than waking the
// GPU, and it keeps a laptop's discrete GPU asleep.
ComPtr<ID2D1Factory> g_d2d;
ComPtr<IDWriteFactory> g_dw;
ComPtr<ID2D1DCRenderTarget> g_rt;
ComPtr<ID2D1SolidColorBrush> g_br;
ComPtr<IDWriteTextFormat> g_fTitle, g_fBody, g_fSmall, g_fIcon, g_fTiny, g_fChevron, g_fBig;

ComPtr<IDWriteTextFormat> Font(const wchar_t* fam, float size, DWRITE_FONT_WEIGHT w) {
    ComPtr<IDWriteTextFormat> f;
    g_dw->CreateTextFormat(fam, nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"", &f);
    if (!f) return f;
    f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    DWRITE_TRIMMING t{ DWRITE_TRIMMING_GRANULARITY_CHARACTER };
    ComPtr<IDWriteInlineObject> dots;
    g_dw->CreateEllipsisTrimmingSign(f.Get(), &dots);
    f->SetTrimming(&t, dots.Get());
    return f;
}

// Controller artwork, drawn as vectors in a 100 x 70 box. Only M, L, C and Z are needed.
ComPtr<ID2D1PathGeometry> Shape(const char* d) {
    ComPtr<ID2D1PathGeometry> g;
    ComPtr<ID2D1GeometrySink> s;
    if (FAILED(g_d2d->CreatePathGeometry(&g)) || FAILED(g->Open(&s))) return nullptr;
    auto num = [&] { while (*d == ' ' || *d == ',') d++; char* e; float v = strtof(d, &e); d = e; return v; };
    auto pt = [&] { float x = num(); return D2D1::Point2F(x, num()); };
    bool open = false;
    while (*d) {
        char c = *d++;
        if (c == 'M') { if (open) s->EndFigure(D2D1_FIGURE_END_CLOSED); s->BeginFigure(pt(), D2D1_FIGURE_BEGIN_FILLED); open = true; }
        else if (c == 'L') s->AddLine(pt());
        else if (c == 'C') { auto a = pt(), b = pt(); s->AddBezier({ a, b, pt() }); }
    }
    if (open) s->EndFigure(D2D1_FIGURE_END_CLOSED);
    s->Close();
    return g;
}
ComPtr<ID2D1PathGeometry> g_dsBody, g_dsCore, g_dsPad, g_xbBody;

bool InitGraphics() {
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, g_d2d.GetAddressOf()))) return false;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)g_dw.GetAddressOf()))) return false;
    g_fTitle = Font(L"Segoe UI Variable Text", 14, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    g_fBody = Font(L"Segoe UI Variable Text", 14, DWRITE_FONT_WEIGHT_NORMAL);
    g_fSmall = Font(L"Segoe UI Variable Small", 12, DWRITE_FONT_WEIGHT_NORMAL);
    g_fTiny = Font(L"Segoe UI Variable Small", 11, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    g_fBig = Font(L"Segoe UI Variable Display", 22, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    g_fIcon = Font(L"Segoe Fluent Icons", 16, DWRITE_FONT_WEIGHT_NORMAL);
    g_fChevron = Font(L"Segoe Fluent Icons", 10, DWRITE_FONT_WEIGHT_NORMAL);
    g_dsBody = Shape("M50 9 L70 9 C74 4 83 4 87 10 C94 22 100 45 98 57 C96 68 87 69 82 60 L76 49 C74 46 71 45 68 45 L32 45 C29 45 26 46 24 49 L18 60 C13 69 4 68 2 57 C0 45 6 22 13 10 C17 4 26 4 30 9 Z");
    g_dsCore = Shape("M34 9 L66 9 C68 18 69 24 73 29 C77 35 76 41 71 45 L29 45 C24 41 23 35 27 29 C31 24 32 18 34 9 Z");
    g_dsPad = Shape("M36 8 L64 8 C65 8 66 9 66 10 L63 25 C62.6 27 61.5 28 60 28 L40 28 C38.5 28 37.4 27 37 25 L34 10 C34 9 35 8 36 8 Z");
    g_xbBody = Shape("M50 10 L62 10 C68 5 80 6 85 13 C93 25 100 46 98 57 C96 68 86 68 79 58 C75 52 71 49 65 49 L35 49 C29 49 25 52 21 58 C14 68 4 68 2 57 C0 46 7 25 15 13 C20 6 32 5 38 10 Z");
    return g_fBig && g_fTitle && g_fBody && g_fSmall && g_fTiny && g_fIcon && g_fChevron && g_dsBody && g_dsCore && g_dsPad && g_xbBody;
}
bool EnsureTarget() {
    if (g_rt) return true;
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
    if (FAILED(g_d2d->CreateDCRenderTarget(&props, &g_rt))) return false;
    return SUCCEEDED(g_rt->CreateSolidColorBrush(D2D1::ColorF(0), &g_br));
}
void Fill(D2D1_RECT_F r, D2D1_COLOR_F c, float radius = 0) {
    g_br->SetColor(c);
    if (radius) g_rt->FillRoundedRectangle({ r, radius, radius }, g_br.Get()); else g_rt->FillRectangle(r, g_br.Get());
}
void Stroke(D2D1_RECT_F r, D2D1_COLOR_F c, float radius, float width = 1) {
    g_br->SetColor(c);
    g_rt->DrawRoundedRectangle({ r, radius, radius }, g_br.Get(), width);
}
void Dot(float x, float y, float r, D2D1_COLOR_F c) {
    g_br->SetColor(c);
    g_rt->FillEllipse({ { x, y }, r, r }, g_br.Get());
}
void Text(const std::wstring& s, D2D1_RECT_F r, IDWriteTextFormat* f, D2D1_COLOR_F c, DWRITE_TEXT_ALIGNMENT al = DWRITE_TEXT_ALIGNMENT_LEADING) {
    f->SetTextAlignment(al);
    g_br->SetColor(c);
    g_rt->DrawTextW(s.c_str(), (UINT32)s.size(), f, r, g_br.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}
float TextWidth(const std::wstring& s, IDWriteTextFormat* f) {
    ComPtr<IDWriteTextLayout> l;
    DWRITE_TEXT_METRICS m{};
    if (SUCCEEDED(g_dw->CreateTextLayout(s.c_str(), (UINT32)s.size(), f, 1000, 40, &l))) l->GetMetrics(&m);
    return m.widthIncludingTrailingWhitespace;
}
constexpr auto CENTER = DWRITE_TEXT_ALIGNMENT_CENTER;
constexpr auto RIGHT = DWRITE_TEXT_ALIGNMENT_TRAILING;

// Registers a clickable area and returns whether it is hovered.
bool Clickable(D2D1_RECT_F r, Act act, const std::wstring& id = {}, int n = 0) {
    int i = (int)V->hits.size();
    V->hits.push_back({ { r.left + V->ox, r.top + V->oy, r.right + V->ox, r.bottom + V->oy }, act, id, n });
    if (V->focusVisible && V->focus == i) Stroke({ r.left - 2, r.top - 2, r.right + 2, r.bottom + 2 }, g_theme.text, 6, 2);
    return V->hover == i && g_drag.act == Act::None;
}
enum class Look { Normal, Primary, Danger };
void Button(D2D1_RECT_F r, const std::wstring& label, Act act, const std::wstring& id = {}, Look look = Look::Normal, int n = 0) {
    bool hot = Clickable(r, act, id, n), primary = look == Look::Primary;
    D2D1_COLOR_F bg = primary ? g_theme.accent : hot ? g_theme.cardHover : g_theme.card;
    if (primary && hot) bg.a = 0.88f;
    Fill(r, bg, 4);
    if (!primary) Stroke({ r.left + .5f, r.top + .5f, r.right - .5f, r.bottom - .5f }, g_theme.line, 4);
    Text(label, { r.left + 6, r.top, r.right - 6, r.bottom }, g_fSmall.Get(), primary ? g_theme.onAccent : look == Look::Danger ? g_theme.bad : g_theme.text, CENTER);
}
void IconButton(D2D1_RECT_F r, const wchar_t* glyph, Act act, const std::wstring& id = {}) {
    if (Clickable(r, act, id)) Fill(r, g_theme.cardHover, 4);
    Text(glyph, r, g_fIcon.Get(), g_theme.text, CENTER);
}
void Switch(float right, float cy, bool on, Act act) {
    D2D1_RECT_F r{ right - 40, cy - 10, right, cy + 10 };
    bool hot = Clickable(r, act);
    if (on) Fill(r, g_theme.accent, 10); else { if (hot) Fill(r, g_theme.cardHover, 10); Stroke({ r.left + .5f, r.top + .5f, r.right - .5f, r.bottom - .5f }, g_theme.dim, 10); }
    Dot(on ? right - 10 : right - 30, cy, hot ? 7.f : 6.f, on ? g_theme.onAccent : g_theme.dim);
}
void Battery(float x, float cy, int pct, bool charging, bool faded) {
    D2D1_COLOR_F edge = faded ? g_theme.dim : g_theme.text;
    D2D1_COLOR_F fill = faded ? g_theme.dim : charging ? g_theme.good : pct <= 20 ? g_theme.bad : g_theme.text;
    Stroke({ x + .5f, cy - 4.5f, x + 18.5f, cy + 4.5f }, edge, 2.5f);
    Fill({ x + 19.5f, cy - 1.5f, x + 21, cy + 1.5f }, edge, .75f);
    Fill({ x + 2.5f, cy - 2.5f, x + 2.5f + std::max(1.f, 14.f * pct / 100), cy + 2.5f }, fill, 1);
}
void Slider(float x, float right, float cy, float t, Act act, bool rainbow, D2D1_COLOR_F knob) {
    Clickable({ x, cy - 14, right, cy + 14 }, act);
    if (rainbow) {
        const float whiteFrom = right - 22;           // the last stretch of the track is white
        for (float px = x; px < whiteFrom; px += 2) { Rgb c = HueColor((int)((px - x) / (whiteFrom - x) * 359), 100); Fill({ px, cy - 3, std::min(px + 2.5f, whiteFrom), cy + 3 }, D2D1::ColorF(c.r / 255.f, c.g / 255.f, c.b / 255.f)); }
        Fill({ whiteFrom, cy - 3, right, cy + 3 }, D2D1::ColorF(1, 1, 1));
        Stroke({ x, cy - 3, right, cy + 3 }, g_theme.line, 1);
    } else {
        Fill({ x, cy - 2, right, cy + 2 }, g_theme.dim, 2);
        Fill({ x, cy - 2, x + (right - x) * t, cy + 2 }, g_theme.accent, 2);
    }
    const float kx = x + 8 + (right - x - 16) * t;
    Dot(kx, cy, 10, g_theme.dark ? D2D1::ColorF(0x454545) : D2D1::ColorF(0xFFFFFF));
    Dot(kx, cy, 6, knob);
}

// In the settings window every row sits on a card, like in Windows' own Settings.
void Card(float y, float h) {
    if (!V->window) return;
    Fill({ 12, y, V->w - 12, y + h }, g_theme.card, 5);
}
// A row of the settings page: label, optional second line, switch on the right.
void SwitchRow(float y, const std::wstring& label, const std::wstring& hint, bool on, Act act) {
    Card(y, hint.empty() ? 44.f : 48.f);
    Text(label, { PADX, y + (hint.empty() ? 0 : 4), V->w - 80, y + (hint.empty() ? 44 : 26) }, g_fBody.Get(), g_theme.text);
    if (!hint.empty()) Text(hint, { PADX, y + 25, V->w - 72, y + 43 }, g_fSmall.Get(), g_theme.dim);
    Switch(V->w - PADX, y + 23, on, act);
}
void LinkRow(float y, const std::wstring& label, const std::wstring& value, Act act) {
    D2D1_RECT_F r{ 12, y, V->w - 12, y + 44 };
    Card(y, 44);
    if (Clickable(r, act)) Fill(r, V->window ? g_theme.cardHover : g_theme.card, 5);
    Text(label, { PADX, y, V->w - 120, y + 44 }, g_fBody.Get(), g_theme.text);
    Text(value, { V->w - 120, y, V->w - PADX - 20, y + 44 }, g_fSmall.Get(), g_theme.dim, RIGHT);
    Text(L"\uE76C", { V->w - PADX - 12, y, V->w - PADX, y + 44 }, g_fChevron.Get(), g_theme.dim, RIGHT);
}

void KbmIcon(bool on) {                           // in the same 100 x 70 box as the controllers
    const UINT body = 0x3B3E42, edge = 0x9A9EA5, key = 0xB9BDC4;
    Fill({ 2, 18, 70, 56 }, D2D1::ColorF(body), 6); Stroke({ 2, 18, 70, 56 }, D2D1::ColorF(edge), 6, 1.8f);
    for (int row = 0; row < 2; row++) for (int i = 0; i < 6; i++) Fill({ 8.f + i * 10, 24.f + row * 10, 15.f + i * 10, 31.f + row * 10 }, D2D1::ColorF(key), 1.5f);
    Fill({ 18, 45, 54, 51 }, D2D1::ColorF(key), 1.5f);
    Fill({ 76, 20, 98, 56 }, D2D1::ColorF(body), 11); Stroke({ 76, 20, 98, 56 }, D2D1::ColorF(edge), 11, 1.8f);
    Fill({ 85.5f, 26, 88.5f, 35 }, on ? g_theme.accent : D2D1::ColorF(key), 1.5f);
}

const wchar_t* ButtonName(const Pad& p, int b) {
    static const wchar_t* const xbox[B_COUNT] = { L"A", L"B", L"X", L"Y", L"LB", L"RB", L"LT", L"RT", L"LS", L"RS", L"View", L"Menu", L"Up", L"Down", L"Left", L"Right", L"", L"Xbox", L"" };
    return IsXbox(p) ? xbox[b] : b == B_CREATE && p.name.find(L"DualShock") != std::wstring::npos ? L"Share" : kButtonNames[b];
}
bool HasButton(const Pad& p, int b) { return IsXbox(p) ? b != B_TOUCHPAD && b != B_MUTE : b != B_MUTE || p.name.find(L"DualShock") == std::wstring::npos; }

// Draws the controller itself. The DualSense's light bar shows the colour set in its settings.
void PadIcon(const Pad& p, float x, float y, float w) {
    const float s = w / 100;
    D2D1_MATRIX_3X2_F old;
    g_rt->GetTransform(&old);
    g_rt->SetTransform(D2D1::Matrix3x2F::Scale(s, s) * D2D1::Matrix3x2F::Translation(x, y) * *D2D1::Matrix3x2F::ReinterpretBaseType(&old));
    g_br->SetOpacity(p.connected ? 1.f : 0.45f);
    auto shape = [](ID2D1Geometry* g, UINT fill, UINT edge, float width) {
        g_br->SetColor(D2D1::ColorF(fill)); g_rt->FillGeometry(g, g_br.Get());
        if (width) { g_br->SetColor(D2D1::ColorF(edge)); g_rt->DrawGeometry(g, g_br.Get(), width); }
    };
    auto cross = [](float cx, float cy, float r, float t, UINT c) { Fill({ cx - r, cy - t, cx + r, cy + t }, D2D1::ColorF(c), 1); Fill({ cx - t, cy - r, cx + t, cy + r }, D2D1::ColorF(c), 1); };
    if (p.kbm) KbmIcon(p.connected);
    else if (IsSony(p)) {
        shape(g_dsBody.Get(), 0xF1F2F4, 0xA9ADB3, 1.4f);
        shape(g_dsCore.Get(), 0x1B1C20, 0, 0);
        if (p.connected) {
            PadConfig c = ConfigOf(p.id);
            c.bright = 100;
            Rgb l = c.light ? LightColor(c, p.battery) : Rgb{ 40, 120, 255 };
            Fill({ 31, 8, 69, 28.5f }, D2D1::ColorF(l.r / 255.f, l.g / 255.f, l.b / 255.f), 3);
        }
        shape(g_dsPad.Get(), 0xF1F2F4, 0xC3C7CC, .8f);
        for (float cx : { 37.f, 63.f }) { Dot(cx, 38, 7.6f, D2D1::ColorF(0x4A4D54)); Dot(cx, 38, 5, D2D1::ColorF(0x26282D)); }
        cross(20, 23, 6.5f, 2.2f, 0x6A6E76);
        for (auto [dx, dy] : { std::pair{ 0.f, -5.5f }, { 5.5f, 0.f }, { 0.f, 5.5f }, { -5.5f, 0.f } }) Dot(80 + dx, 23 + dy, 2.5f, D2D1::ColorF(0x6A6E76));
    } else {
        const bool xbox = IsXbox(p);
        shape(g_xbBody.Get(), xbox ? 0x3B3E42 : 0x55585E, 0x9A9EA5, 1.8f);
        if (xbox) { Dot(50, 18, 5.2f, D2D1::ColorF(0xF4F4F4)); g_br->SetColor(D2D1::ColorF(0x3B3E42)); g_rt->DrawLine({ 47, 15 }, { 53, 21 }, g_br.Get(), 1.4f); g_rt->DrawLine({ 53, 15 }, { 47, 21 }, g_br.Get(), 1.4f); }
        for (auto [cx, cy] : { std::pair{ 26.f, 24.f }, { 62.f, 38.f } }) { Dot(cx, cy, 7.8f, D2D1::ColorF(0x8B8F96)); Dot(cx, cy, 5.4f, D2D1::ColorF(0x1D1E21)); }
        cross(38, 38, 6.5f, 2.2f, 0xB9BDC4);
        const UINT face[] = { 0xF2C230, 0xE5484D, 0x55B948, 0x3D8BFF };    // Y B A X, clockwise from the top
        const float off[][2] = { { 0, -6 }, { 6, 0 }, { 0, 6 }, { -6, 0 } };
        for (int i = 0; i < 4; i++) Dot(75 + off[i][0], 24 + off[i][1], 2.8f, D2D1::ColorF(xbox ? face[i] : 0xB9BDC4));
    }
    g_br->SetOpacity(1);
    g_rt->SetTransform(old);
}

std::wstring ShortName(std::wstring n) {           // "DualSense Wireless Controller" -> "DualSense Controller"
    if (size_t at = n.find(L" Wireless Controller"); at != std::wstring::npos) n.erase(at, 9);
    return n;
}
std::wstring DisplayName(const Pad& p) {
    if (auto n = ConfigOf(p.id).name; !n.empty()) return n;
    return p.model.empty() ? ShortName(p.name) : p.model;
}
const wchar_t* MainButton(const Pad& p) { return IsXbox(p) ? L"Xbox" : IsSony(p) ? L"PS" : L"power"; }
std::wstring Percent(const Pad& p) { return (IsSony(p) && p.battery < 100 ? L"~" : L"") + std::to_wstring(p.battery) + L"%"; }
std::wstring StatusText(const Pad& p) {
    if (auto it = g_busy.find(p.id); it != g_busy.end()) return it->second;
    if (auto it = g_note.find(p.id); it != g_note.end()) return it->second;
    if (p.kbm) {
        auto has = [&](const std::wstring& id) { return std::any_of(g_snap.inputs.begin(), g_snap.inputs.end(), [&](auto& d) { return d.id == id; }); };
        if (p.benched) return L"Out of play";
        return p.connected ? p.keyboardName + L" + " + p.mouseName : !has(p.keyboard) ? p.keyboardName + L" is off" : p.mouseName + L" is off";
    }
    if (p.benched) return L"Out of play, still on";
    if (p.connected) {
        std::wstring t = p.link == Link::Usb || p.cable || p.charging || p.full ? L"Wired" : L"Connected";
        if (p.charging) t += L", charging"; else if (p.full) t += L", fully charged";
        return t;
    }
    return std::wstring(L"Press ") + MainButton(p) + L" to connect";
}
int PlayerOf(const std::wstring& id) {
    int n = 0;
    for (auto& p : g_snap.pads) { if (!p.connected) break; n++; if (p.id == id) return n; }
    return 0;
}
const Pad* FindPad(const std::wstring& id) { for (auto& p : g_snap.pads) if (p.id == id) return &p; return nullptr; }

void DrawStatus(const Pad& p, float x, float right, float top) {
    if (p.battery >= 0) {
        Battery(x, top + 9, p.battery, p.charging, !p.connected);
        std::wstring pct = Percent(p);
        Text(pct, { x + 27, top, x + 62, top + 18 }, g_fSmall.Get(), p.connected ? g_theme.text : g_theme.dim);
        x += 33 + TextWidth(pct, g_fSmall.Get());
    }
    Text(StatusText(p), { x, top, right, top + 18 }, g_fSmall.Get(), g_theme.dim);
}

std::vector<const InputDevice*> Choices(bool keyboards) {     // devices not taken by another player
    std::vector<const InputDevice*> out;
    for (auto& d : g_snap.inputs) {
        if (keyboards ? !d.isKeyboard : !d.isMouse) continue;
        if (std::any_of(g_snap.pads.begin(), g_snap.pads.end(), [&](const Pad& p) { return p.kbm && (keyboards ? p.keyboard : p.mouse) == d.id; })) continue;
        if (out.size() < 6) out.push_back(&d);
    }
    return out;
}
int NextPlayer() { return 1 + (int)std::count_if(g_snap.pads.begin(), g_snap.pads.end(), [](const Pad& p) { return p.connected; }); }

// Do games get this pad's virtual copy, so that mapping and drift correction apply?
bool Copied(const Pad& p) { return Virtual() && !(IsXInput(p) && (p.connected ? g_direct || XboxDirect(g_snap.pads) : XboxDirect(g_snap.pads, &p))); }

float RowsTop() { return HEADER + (g_haveSnap && !g_snap.radioOn ? 48 : 0); }

float ContentHeight() {
    switch (V->window ? g_page : Page::List) {
    case Page::List: return RowsTop() + (g_snap.pads.empty() ? 76 : g_snap.pads.size() * ROW + 8) + FOOTER;
    case Page::Pair: return HEADER + 60 + (g_found.empty() ? 76 : g_found.size() * ROW + 8);
    case Page::Map: return HEADER + 10 * 38 + 76;
    case Page::Settings: case Page::Pad: case Page::Haptics: case Page::Motion: return g_pageH;
    case Page::AddKbm: return HEADER + 28 + 2 * 30 + (std::max<size_t>(1, Choices(true).size()) + std::max<size_t>(1, Choices(false).size())) * 40 + 8 + 60;
    }
    return HEADER;
}

void DrawRow(const Pad& p, float y, bool lifted) {
    D2D1_RECT_F r{ 12, y + 2, V->w - 12, y + ROW - 2 };
    bool hot = Clickable(r, Act::OpenPad, p.id);
    if (lifted) { Fill(r, g_theme.cardHover, 6); Stroke(r, g_theme.line, 6); }
    else if (hot) Fill(r, g_theme.card, 6);

    PadIcon(p, PADX, y + 13, 54);
    const float x = PADX + 68;
    float right = V->w - PADX;
    Text(L"\uE76C", { right - 12, y, right, y + ROW }, g_fChevron.Get(), g_theme.dim, RIGHT);
    right -= 20;
    if (p.connected && !g_busy.count(p.id)) { IconButton({ right - 32, y + 16, right, y + 48 }, L"\uE7E8", Act::Disconnect, p.id); right -= 38; }
    std::wstring name = DisplayName(p);
    const int player = PlayerOf(p.id);
    const float nameRight = std::min(right - (player ? 28 : 0), x + TextWidth(name, g_fTitle.Get()) + 2);
    Text(name, { x, y + 12, nameRight, y + 32 }, g_fTitle.Get(), p.connected ? g_theme.text : g_theme.dim);
    if (player) {
        D2D1_RECT_F b{ nameRight + 5, y + 15, nameRight + 27, y + 30 };
        Fill(b, g_theme.accent, 7.5f);
        Text(L"P" + std::to_wstring(player), b, g_fTiny.Get(), g_theme.onAccent, CENTER);
    }
    DrawStatus(p, x, right, y + 34);
}

void Header(const std::wstring& title) {
    if (SubPage(g_page)) IconButton({ PADX - 12, 12, PADX + 20, 44 }, L"\uE72B", Act::Back);
    Text(title, { SubPage(g_page) ? PADX + 30 : PADX - 12, 4, V->w - PADX, HEADER - 4 }, g_fBig.Get(), g_theme.text);
}

void DrawList(float H) {
    Text(L"BetterControllers", { PADX, 8, V->w - PADX, HEADER - 4 }, g_fTitle.Get(), g_theme.text);
    if (PlayerOf(L"") == 0 && std::count_if(g_snap.pads.begin(), g_snap.pads.end(), [](const Pad& p) { return p.connected; }) > 1)
        Text(L"Drag to change player order", { PADX + 90, 8, V->w - PADX, HEADER - 4 }, g_fSmall.Get(), g_theme.dim, RIGHT);
    if (g_haveSnap && !g_snap.radioOn) {
        Text(L"Bluetooth is off", { PADX, HEADER, V->w - 120, HEADER + 36 }, g_fBody.Get(), g_theme.text);
        Button({ V->w - PADX - 86, HEADER + 3, V->w - PADX, HEADER + 33 }, L"Turn on", Act::BtSettings, {}, Look::Primary);
    }
    float y = RowsTop();
    if (g_snap.pads.empty()) Text(g_haveSnap ? L"No controllers yet" : L"", { PADX, y, V->w - PADX, y + 68 }, g_fBody.Get(), g_theme.dim, CENTER);
    const Pad* lifted = nullptr;
    float liftedY = 0;
    for (auto& p : g_snap.pads) {
        if (g_drag.moved && g_drag.id == p.id) { lifted = &p; liftedY = y + g_drag.dy; } else DrawRow(p, y, false);
        y += ROW;
    }
    if (lifted) DrawRow(*lifted, std::clamp(liftedY, RowsTop(), y - ROW), true);
    const float fy = H - FOOTER;
    Fill({ 0, fy, V->w, H }, g_theme.footer);
    Fill({ 0, fy, V->w, fy + 1 }, g_theme.line);
    Button({ PADX, fy + 9, PADX + 112, fy + 39 }, L"Pair a controller", Act::OpenPair);
    Button({ PADX + 118, fy + 9, PADX + 272, fy + 39 }, L"Add keyboard & mouse", Act::OpenKbm);
    IconButton({ V->w - PADX - 23, fy + 8, V->w - PADX + 9, fy + 40 }, L"\uE713", Act::OpenSettings);
}

// A row of equal buttons, one of them chosen.
void Choice(float y, std::initializer_list<const wchar_t*> labels, int chosen, Act act, int base = 0) {
    const float w = std::min(110.f, (V->w - 2 * PADX - 6 * (labels.size() - 1)) / labels.size());
    int i = 0;
    for (auto* l : labels) { const float x = PADX + i * (w + 6); Button({ x, y, x + w, y + 30 }, l, act, {}, chosen == i ? Look::Primary : Look::Normal, base + i); i++; }
}
void SliderRow(float y, const std::wstring& label, const std::wstring& value, float t, Act act) {
    Text(label, { PADX, y, PADX + 130, y + 36 }, g_fBody.Get(), g_theme.text);
    Slider(PADX + 134, V->w - PADX - 50, y + 18, t, act, false, g_theme.accent);
    Text(value, { V->w - PADX - 46, y, V->w - PADX, y + 36 }, g_fSmall.Get(), g_theme.dim, RIGHT);
}

void DrawHapticsPage(const Pad& p) {
    const Haptics h = ConfigOf(p.id).haptics;
    const bool ds = IsSony(p) && p.name.find(L"DualShock") == std::wstring::npos;
    Header(ds ? L"Vibration and triggers" : L"Vibration");
    float y = HEADER;
    SliderRow(y, L"Strength", std::to_wstring(h.strength) + L"%", h.strength / 100.f, Act::Vib);
    y += 42;
    Button({ PADX, y, PADX + 140, y + 30 }, L"Test vibration", p.connected ? Act::VibTest : Act::None, p.id);
    y += 44;
    if (ds) {
        Text(L"Experimental", { PADX, y, V->w - PADX, y + 28 }, g_fTitle.Get(), g_theme.text);
        y += 32;
        SwitchRow(y, L"Finer vibration", L"The DualSense's newer, softer motor mode", h.accurate, Act::VibAccurate); y += 52;
        SwitchRow(y, L"Vibrate the triggers", L"Game vibration is felt in L2 and R2 too", h.triggers, Act::VibTriggers); y += 60;
        for (int i = 0; i < 2; i++) {
            Text(i ? L"R2 trigger" : L"L2 trigger", { PADX, y, V->w - PADX, y + 26 }, g_fBody.Get(), g_theme.text);
            Choice(y + 28, { L"Normal", L"Resistance", L"Click", L"Buzz" }, h.trigger[i], Act::TrigMode, i * 10);
            y += 66;
        }
        SliderRow(y, L"Trigger strength", std::to_wstring(h.power), (h.power - 1) / 7.f, Act::TrigPower);
        y += 44;
    }
    if (!Virtual()) { Text(L"Game vibration needs \"Players as Xbox controllers\" in General", { PADX, y, V->w - 8, y + 22 }, g_fSmall.Get(), g_theme.dim); y += 28; }
    g_pageH = y;
}

void DrawMotionPage(const Pad& p) {
    const Extras x = ConfigOf(p.id).extra;
    Header(IsSony(p) ? L"Touchpad, motion and sticks" : L"Sticks and power");
    float y = HEADER;
    if (IsSony(p)) {
        SwitchRow(y, L"Touchpad moves the mouse", L"Press to click, two fingers for right click", x.touchMouse, Act::TouchMouse); y += 60;
        Text(L"Tilt to aim (gyro)", { PADX, y, V->w - PADX, y + 26 }, g_fBody.Get(), g_theme.text);
        if (Virtual()) Choice(y + 28, { L"Off", L"Mouse", L"Right stick" }, x.gyro, Act::GyroMode); else Choice(y + 28, { L"Off", L"Mouse" }, x.gyro, Act::GyroMode);
        y += 68;
        if (x.gyro) {
            SliderRow(y, L"Speed", std::to_wstring(x.gyroSpeed), x.gyroSpeed / 100.f, Act::GyroSpeed); y += 42;
            SwitchRow(y, L"Only while holding L2", L"", x.gyroAim, Act::GyroAim); y += 52;
        }
    }
    if (Copied(p)) { SliderRow(y, L"Stick dead zone", std::to_wstring(x.dead) + L"%", x.dead / 40.f, Act::Dead); y += 44; }
    if (p.link != Link::Usb) {
        Text(L"Turn off when not used", { PADX, y, V->w - PADX, y + 26 }, g_fBody.Get(), g_theme.text);
        const int values[] = { 0, 10, 30, 60 };
        int at = -1;
        for (int i = 0; i < 4; i++) if (values[i] == x.idle) at = i;
        Choice(y + 28, { L"Never", L"10 min", L"30 min", L"1 hour" }, at, Act::Idle);
        y += 68;
    }
    g_pageH = y;
}

void DrawPadPage(const Pad& p) {
    const std::wstring shown = DisplayName(p);
    if (!g_edit) {
        Header(shown);
        const float at = std::min(V->w - PADX - 32, PADX - 12 + TextWidth(shown, g_fBig.Get()) + 8);
        IconButton({ at, 12, at + 32, 44 }, L"\uE70F", Act::Rename);
    }
    float y = HEADER;
    PadIcon(p, PADX, y + 8, 72);
    const int player = PlayerOf(p.id);
    Text(player ? L"Player " + std::to_wstring(player) : p.benched ? L"Out of play" : L"Not connected", { PADX + 88, y + 10, V->w - 120, y + 30 }, g_fBody.Get(), g_theme.text);
    DrawStatus(p, PADX + 88, V->w - (p.connected || p.benched ? 116.f : PADX), y + 33);
    if ((p.connected || p.benched) && !g_busy.count(p.id)) Button({ V->w - PADX - 86, y + 16, V->w - PADX, y + 46 }, p.benched ? L"Use again" : L"Disconnect", p.benched ? Act::Rejoin : Act::Disconnect, p.id, p.benched ? Look::Primary : Look::Normal);
    y += 76;
    Fill({ 0, y - 6, V->w, y - 5 }, g_theme.line);

    if (IsSony(p)) {
        PadConfig c = ConfigOf(p.id);
        Text(L"Light bar", { PADX, y, V->w - PADX, y + 28 }, g_fBody.Get(), g_theme.text);
        Choice(y + 32, { L"Default", L"Color", L"Battery", L"Rainbow" }, c.light, Act::LightMode);
        y += 76;
        PadConfig full = c; full.bright = 100;
        Rgb k = LightColor(full, p.battery);
        D2D1_COLOR_F knob = D2D1::ColorF(k.r / 255.f, k.g / 255.f, k.b / 255.f);
        if (c.light == 1) {
            Text(L"\uE790", { PADX, y, PADX + 20, y + 36 }, g_fIcon.Get(), g_theme.text, CENTER);
            Slider(PADX + 34, V->w - PADX, y + 18, c.hue / 360.f, Act::Hue, true, knob);
            y += 40;
        }
        if (c.light) {
            Text(L"\uE706", { PADX, y, PADX + 20, y + 36 }, g_fIcon.Get(), g_theme.text, CENTER);
            Slider(PADX + 34, V->w - PADX, y + 18, c.bright / 100.f, Act::Bright, false, g_theme.accent);
            y += 40;
        }
        SwitchRow(y, L"Show player number on lights", L"", c.playerLights, Act::PlayerLights);
        y += 48;
        static const bool available = TakeOverAvailable();
        if (Virtual()) SwitchRow(y, L"Take over from Windows", L"Games get your virtual controller instead", true, Act::None);
        else SwitchRow(y, L"Take over from Windows", available ? L"Hidden from games, only mapped keys work" : L"Needs the HidHide driver", c.takeOver && available, available ? Act::TakeOver : Act::None);
        y += 56;
        int n = 0;
        for (auto m : c.map) n += m != 0;
        LinkRow(y, L"Button mapping", n ? std::to_wstring(n) + L" mapped" : L"Off", Act::OpenMap);
        y += 48;
        LinkRow(y, p.name.find(L"DualShock") == std::wstring::npos ? L"Vibration and triggers" : L"Vibration", std::to_wstring(c.haptics.strength) + L"%", Act::OpenHaptics);
        y += 48;
        LinkRow(y, L"Touchpad, motion and sticks", c.extra.Any() || c.extra.dead ? L"On" : L"Off", Act::OpenMotion);
        y += 52;
    } else if (p.kbm) {
        Text(L"Keyboard: " + p.keyboardName, { PADX, y + 2, V->w - PADX, y + 24 }, g_fSmall.Get(), g_theme.text);
        Text(L"Mouse: " + p.mouseName, { PADX, y + 26, V->w - PADX, y + 48 }, g_fSmall.Get(), g_theme.text);
        y += 60;
        if (Virtual()) {
            PadConfig c = ConfigOf(p.id);
            SwitchRow(y, L"Play as a controller", L"Turn on while you're in a game", c.play, Act::KbmPlay);
            y += 54;
            const wchar_t* speeds[] = { L"Slow aim", L"Normal", L"Fast aim" };
            const int values[] = { 25, 50, 100 };
            for (int i = 0; i < 3; i++) Button({ PADX + i * 106.f, y, PADX + i * 106.f + 100, y + 30 }, speeds[i], Act::KbmSpeed, {}, c.speed == values[i] ? Look::Primary : Look::Normal, values[i]);
            y += 38;
            const wchar_t* help[] = { L"WASD and mouse: sticks.  Clicks: RT and LT", L"Space A   C B   R X   F Y   Q LB   E RB", L"Shift LS   V RS   Tab View   Esc Menu" };
            for (auto* t : help) { Text(t, { PADX, y, V->w - 8, y + 20 }, g_fSmall.Get(), g_theme.dim); y += 20; }
            y += 8;
        }
    } else {
        const bool xbox = IsXbox(p);
        if (p.benched || (p.connected && p.link == Link::LowEnergy) || !xbox) {
            Text(p.benched || p.link == Link::LowEnergy ? std::wstring(L"To turn it fully off, hold the ") + MainButton(p) + L" button" : L"This controller has no extra settings", { PADX, y, V->w - PADX, y + 28 }, g_fSmall.Get(), g_theme.dim);
            y += 34;
        }
        if (IsXbox(p) && Virtual() && !Copied(p)) {
            Text(L"Games use this controller directly", { PADX, y, V->w - PADX, y + 22 }, g_fBody.Get(), g_theme.text);
            Text(XboxDirect(g_snap.pads, &p) ? L"Mapping and drift fix are paused to fit everyone" : L"Turn it off and on for mapping and drift fix", { PADX, y + 22, V->w - 8, y + 42 }, g_fSmall.Get(), g_theme.dim);
            y += 52;
        } else if (IsXbox(p) && Virtual()) {
            PadConfig c = ConfigOf(p.id);
            int n = 0;
            for (auto m : c.map) n += m != 0;
            LinkRow(y, L"Button mapping", n ? std::to_wstring(n) + L" mapped" : L"Off", Act::OpenMap);
            y += 48;
            LinkRow(y, L"Vibration", std::to_wstring(c.haptics.strength) + L"%", Act::OpenHaptics);
            y += 48;
            LinkRow(y, L"Sticks and power", c.extra.dead || c.extra.idle ? L"On" : L"Off", Act::OpenMotion);
            y += 48;
        }
    }
    if (Copied(p) && p.connected && (IsSony(p) || IsXbox(p))) {
        const auto c = ConfigOf(p.id).center;
        const bool set = c != decltype(c){};
        Card(y, 46);
        Text(L"Stick drift", { PADX, y + 2, V->w - 180, y + 24 }, g_fBody.Get(), g_theme.text);
        Text(set ? L"Corrected" : L"Let go of sticks first", { PADX, y + 23, V->w - 170, y + 41 }, g_fSmall.Get(), g_theme.dim);
        if (set) Button({ V->w - PADX - 170, y + 6, V->w - PADX - 106, y + 36 }, L"Undo", Act::CenterUndo);
        Button({ V->w - PADX - 100, y + 6, V->w - PADX, y + 36 }, L"Recenter", Act::Center, p.id);
        y += 52;
    }
    if (p.link != Link::Usb || p.kbm) {
        if (g_confirmRepair) {
            Text(L"Unpairs it, then pairs it again", { PADX, y + 8, V->w - 120, y + 38 }, g_fSmall.Get(), g_theme.dim);
            Button({ V->w - PADX - 86, y + 8, V->w - PADX, y + 38 }, L"Start", Act::Repair, p.id, Look::Primary);
        } else if (!g_confirmRemove) {
            Button({ PADX, y + 8, PADX + 140, y + 38 }, p.kbm ? L"Remove player" : L"Remove controller", Act::AskRemove);
            if (!p.kbm) Button({ PADX + 146, y + 8, PADX + 246, y + 38 }, L"Re-pair", Act::AskRepair);
        }
        else {
            Text(p.kbm ? L"Your devices keep working" : L"You'll need to pair it again", { PADX, y + 8, V->w - 120, y + 38 }, g_fSmall.Get(), g_theme.dim);
            Button({ V->w - PADX - 86, y + 8, V->w - PADX, y + 38 }, L"Remove", Act::Remove, p.id, Look::Danger);
        }
        y += 52;
    }
    g_pageH = y;
}

uint32_t ComboMap() {
    if (g_combo.pads) {
        if (g_combo.pads & (g_combo.pads - 1)) return MAP_PADS | g_combo.pads;
        for (uint32_t b = 0; b < B_COUNT; b++) if (g_combo.pads >> b & 1) return MAP_PAD | b;
    }
    const WORD vk[] = { VK_CONTROL, VK_SHIFT, VK_MENU, VK_LWIN };
    if (g_combo.keys.empty()) for (int i = 0; i < 4; i++) if (g_combo.mods == 1u << i) return vk[i];          // a modifier by itself
    if (g_combo.keys.empty() && !g_combo.mods) return 0;
    if (g_combo.keys.size() == 1 && !(g_combo.mods & 8)) return g_combo.keys[0] | (g_combo.mods & 1 ? MAP_CTRL : 0) | (g_combo.mods & 2 ? MAP_SHIFT : 0) | (g_combo.mods & 4 ? MAP_ALT : 0);
    uint32_t m = MAP_KEYS | g_combo.mods << 24;
    for (size_t i = 0; i < g_combo.keys.size(); i++) m |= (uint32_t)g_combo.keys[i] << 8 * i;
    return m;
}
std::wstring MapText(const Pad& p, uint32_t m) {
    const uint32_t pads = PadsOf(m);
    if (!pads) return MappingName(m);
    std::wstring s;
    for (int b = 0; b < B_COUNT; b++) if (pads >> b & 1) s += (s.empty() ? L"\u2192 " : L"+") + std::wstring(ButtonName(p, b));
    return s;
}
void DrawMapPage(const Pad& p, float H) {
    Header(L"Button mapping");
    PadConfig c = ConfigOf(p.id);
    const float cw = (V->w - 2 * PADX - 8) / 2;
    for (int i = 0; i < B_COUNT; i++) {
        if (!HasButton(p, i)) continue;
        float x = PADX + (i % 2) * (cw + 8), y = HEADER + (i / 2) * 38;
        D2D1_RECT_F r{ x, y, x + cw, y + 34 };
        bool hot = Clickable(r, Act::MapButton, {}, i), sel = g_capture == i;
        Fill(r, hot ? g_theme.cardHover : g_theme.card, 4);
        if (sel) Stroke({ r.left + 1, r.top + 1, r.right - 1, r.bottom - 1 }, g_theme.accent, 4, 2);
        Text(ButtonName(p, i), { x + 10, y, x + 72, y + 34 }, g_fSmall.Get(), g_theme.text);
        Text(c.map[i] ? MapText(p, c.map[i]) : L"\u2013", { x + 62, y, x + cw - 10, y + 34 }, g_fSmall.Get(), c.map[i] ? g_theme.accent : g_theme.dim, RIGHT);
    }
    float y = H - 72;
    if (g_capture >= 0) {
        const std::wstring name = ButtonName(p, g_capture);
        Text(ComboMap() ? name + L" becomes " + MapText(p, ComboMap()) + L". Let go to save" : !Virtual() ? L"Press a key for " + name + L", or choose:" : g_swap ? L"Press or click the button to swap with " + name : L"Now press a key or controller button for " + name, { PADX, y, V->w - PADX, y + 22 }, g_fSmall.Get(), g_theme.text);
        float x = PADX;
        auto add = [&](const wchar_t* label, float w, Act act, int n, Look look = Look::Normal) { Button({ x, y + 28, x + w, y + 58 }, label, act, {}, look, n); x += w + 6; };
        add(L"Left click", 76, Act::MapMouse, VK_LBUTTON);
        add(L"Right click", 82, Act::MapMouse, VK_RBUTTON);
        if (Virtual()) add(L"Swap both", 78, Act::MapSwap, 0, g_swap ? Look::Primary : Look::Normal);
        add(L"Clear", 54, Act::MapClear, 0);
    } else {
        Text(Virtual() ? L"Pick a button, then press what it becomes." : L"Pick a button, then press a key. Games also", { PADX, y, V->w - PADX, y + 18 }, g_fSmall.Get(), g_theme.dim);
        Text(Virtual() ? L"Hold several for a combo: Ctrl+C, L1+R1" : L"still see the original button.", { PADX, y + 18, V->w - PADX - 90, y + 36 }, g_fSmall.Get(), g_theme.dim);
        if (c.AnyMapping()) Button({ V->w - PADX - 86, y + 28, V->w - PADX, y + 58 }, L"Reset all", Act::MapReset);
    }
}

void DrawSettingsPage() {
    Header(L"General");
    float y = HEADER;
    SwitchRow(y, L"Show in Quick Settings", L"", DockEnabled(), Act::OptQuick);
    SwitchRow(y + 52, L"Start with Windows", L"", AutoStart(), Act::OptStart);
    SwitchRow(y + 104, L"Xbox button opens Game Bar", L"Turn off to keep Windows out of games", GameBarButton(), Act::OptGameBar);
    SwitchRow(y + 156, L"Players as Xbox controllers", g_virtualOk ? L"Games follow your player order" : L"Needs the ViGEmBus driver", Virtual(), g_virtualOk ? Act::OptVirtual : Act::None);
    y += 208;
    const std::wstring keys = g_hotCapture ? L"Press keys\u2026" : g_hotkey ? MappingName(g_hotkey) : L"Off";
    Card(y, 48);
    Text(L"Shortcut to open this window", { PADX, y + 4, V->w - 170, y + 26 }, g_fBody.Get(), g_theme.text);
    Text(g_hotCapture ? L"Backspace turns it off, Esc cancels" : g_hotOk ? L"Works anywhere in Windows" : L"Another app uses these keys, pick others", { PADX, y + 25, V->w - 166, y + 43 }, g_fSmall.Get(), g_hotOk || g_hotCapture ? g_theme.dim : g_theme.bad);
    Button({ V->w - PADX - 136, y + 9, V->w - PADX, y + 39 }, keys, Act::OptHotkey, {}, g_hotCapture ? Look::Primary : Look::Normal);
    LinkRow(y + 52, L"Bluetooth devices", L"Windows", Act::BtSettings);
    g_pageH = y + 108;
}

void DrawKbmPage(float H) {
    Header(L"Add keyboard & mouse");
    float y = HEADER - 4;
    Text(L"Choose one of each. The one you're using lights up.", { PADX, y, V->w - 8, y + 22 }, g_fSmall.Get(), g_theme.dim);
    y += 32;
    for (bool keyboards : { true, false }) {
        Text(keyboards ? L"Keyboard" : L"Mouse", { PADX, y, V->w - PADX, y + 28 }, g_fTitle.Get(), g_theme.text);
        y += 30;
        auto list = Choices(keyboards);
        if (list.empty()) { Text(keyboards ? L"No free keyboard found" : L"No free mouse found", { PADX, y, V->w - PADX, y + 36 }, g_fSmall.Get(), g_theme.dim); y += 40; }
        for (auto* d : list) {
            D2D1_RECT_F r{ PADX - 12, y, V->w - PADX + 12, y + 36 };
            const bool sel = (keyboards ? g_pickKeyboard : g_pickMouse) == d->id, used = g_lastUsed == (keyboards ? L"K" : L"M") + d->id;
            bool hot = Clickable(r, keyboards ? Act::PickKeyboard : Act::PickMouse, d->id);
            Fill(r, hot || used ? g_theme.cardHover : g_theme.card, 4);
            if (sel) { Dot(PADX + 6, y + 18, 8, g_theme.accent); Dot(PADX + 6, y + 18, 3.5f, g_theme.onAccent); }
            else { g_br->SetColor(g_theme.dim); g_rt->DrawEllipse({ { PADX + 6, y + 18 }, 7.5f, 7.5f }, g_br.Get(), 1); }
            Text(d->name, { PADX + 26, y, V->w - PADX - 70, y + 36 }, g_fSmall.Get(), g_theme.text);
            Text(used ? L"In use" : d->battery >= 0 ? std::to_wstring(d->battery) + L"%" : L"", { V->w - PADX - 66, y, V->w - PADX, y + 36 }, g_fSmall.Get(), used ? g_theme.accent : g_theme.dim, RIGHT);
            y += 40;
        }
    }
    const bool ready = !g_pickKeyboard.empty() && !g_pickMouse.empty();
    Button({ PADX, H - 48, V->w - PADX - 108, H - 14 }, ready ? L"Add as Player " + std::to_wstring(NextPlayer()) : std::wstring(L"Choose a keyboard and mouse"), ready ? Act::AddKbm : Act::None, {}, ready ? Look::Primary : Look::Normal);
    Button({ V->w - PADX - 100, H - 48, V->w - PADX, H - 14 }, L"Pair new", Act::BtSettings);
}

void DrawPairPage() {
    const bool again = !g_repair.id.empty();
    Header(again ? L"Re-pair " + DisplayName(g_repair) : std::wstring(L"Pair a controller"));
    float y = HEADER;
    if (again) {
        const bool clone = g_repair.model.rfind(L"PLUS", 0) == 0;
        Text(IsSony(g_repair) ? L"Hold Create (Share) + PS until it flashes" : IsXbox(g_repair) && !clone ? L"Hold the pair button on top until the logo flashes" : L"Put it in pairing mode now", { PADX, y, V->w - 8, y + 22 }, g_fSmall.Get(), g_theme.text);
        Text(L"It then pairs by itself. Your settings are kept.", { PADX, y + 22, V->w - 8, y + 44 }, g_fSmall.Get(), g_theme.dim);
    } else {
        Text(L"PlayStation: hold Create (Share) + PS until it flashes", { PADX, y, V->w - 8, y + 22 }, g_fSmall.Get(), g_theme.dim);
        Text(L"Xbox: hold the pair button on top until the logo flashes", { PADX, y + 22, V->w - 8, y + 44 }, g_fSmall.Get(), g_theme.dim);
    }
    y += 60;
    if (g_found.empty()) Text(!g_snap.radioOn ? L"Turn on Bluetooth to pair" : !g_repaired.empty() ? L"Paired, connecting\u2026" : g_note.count(L"repair") ? g_note[L"repair"] : L"Looking for " + (again ? DisplayName(g_repair) : std::wstring(L"controllers")) + L"\u2026", { PADX, y, V->w - PADX, y + 68 }, g_fBody.Get(), g_theme.dim, CENTER);
    for (auto& f : g_found) {
        Pad look; look.name = f.name; look.connected = true;
        PadIcon(look, PADX, y + 13, 54);
        auto busy = g_busy.find(f.id);
        auto note = g_note.find(f.id);
        float right = V->w - PADX;
        if (busy == g_busy.end()) { Button({ right - 70, y + 17, right, y + 47 }, L"Pair", Act::PairItem, f.id, Look::Primary); right -= 78; }
        Text(ShortName(f.name), { PADX + 68, y + 12, right, y + 32 }, g_fTitle.Get(), g_theme.text);
        Text(busy != g_busy.end() ? busy->second : note != g_note.end() ? note->second : L"Ready to pair", { PADX + 68, y + 33, right, y + 51 }, g_fSmall.Get(), g_theme.dim);
        y += ROW;
    }
}

void SideItem(float y, float h, bool selected, Act act, const std::wstring& id) {
    D2D1_RECT_F r{ 8, y, SIDE - 8, y + h };
    const bool hot = Clickable(r, act, id);
    if (selected || hot) Fill(r, selected ? g_theme.card : g_theme.cardHover, 5);
    if (selected) Fill({ 8, y + h / 2 - 8, 11, y + h / 2 + 8 }, g_theme.accent, 1.5f);
}
void DrawSidebar() {
    Fill({ 0, 0, SIDE, V->ch }, g_theme.footer);
    float y = 8;
    for (auto& p : g_snap.pads) {
        SideItem(y, 52, (g_page == Page::Pad || SubPage(g_page)) && g_padId == p.id, Act::OpenPad, p.id);
        PadIcon(p, 20, y + 12, 40);
        const int player = PlayerOf(p.id);
        const std::wstring name = DisplayName(p);
        const float x = 72, right = std::min(SIDE - (player ? 44 : 14), x + TextWidth(name, g_fBody.Get()) + 2);
        Text(name, { x, y + 7, right, y + 27 }, g_fBody.Get(), p.connected ? g_theme.text : g_theme.dim);
        if (player) { D2D1_RECT_F b{ right + 5, y + 10, right + 27, y + 25 }; Fill(b, g_theme.accent, 7.5f); Text(L"P" + std::to_wstring(player), b, g_fTiny.Get(), g_theme.onAccent, CENTER); }
        DrawStatus(p, x, SIDE - 14, y + 27);
        y += 56;
    }
    if (!g_snap.pads.empty()) { Fill({ 20, y + 4, SIDE - 20, y + 5 }, g_theme.line); y += 12; }
    const struct { const wchar_t* glyph; const wchar_t* label; Act act; Page page; } items[] = {
        { L"\uE710", L"Pair a controller", Act::OpenPair, Page::Pair }, { L"\uE765", L"Add keyboard & mouse", Act::OpenKbm, Page::AddKbm }, { L"\uE713", L"General", Act::OpenSettings, Page::Settings } };
    for (auto& i : items) {
        SideItem(y, 38, g_page == i.page, i.act, {});
        Text(i.glyph, { 20, y, 40, y + 38 }, g_fIcon.Get(), g_theme.text, CENTER);
        Text(i.label, { 52, y, SIDE - 14, y + 38 }, g_fBody.Get(), g_theme.text);
        y += 42;
    }
}

void Draw(bool again = false) {
    V->hits.clear();
    V->ox = V->oy = 0;
    if (!V->window) { const float H = ContentHeight(); Fill({ 0, 0, V->w, H }, g_theme.bg); DrawList(H); }
    else {
        Fill({ 0, 0, V->cw, V->ch }, g_theme.bg);
        V->w = std::clamp(V->cw - SIDE - 24, 360.f, 640.f);
        DrawSidebar();
        const float H = ContentHeight();
        V->scroll = std::clamp(V->scroll, 0.f, std::max(0.f, H + 28 - V->ch));
        V->ox = SIDE + 12;
        V->oy = 8 - V->scroll;
        g_rt->PushAxisAlignedClip({ SIDE, 0, V->cw, V->ch }, D2D1_ANTIALIAS_MODE_ALIASED);
        g_rt->SetTransform(D2D1::Matrix3x2F::Translation(V->ox, V->oy));
        const Pad* p = FindPad(g_padId);
        if (g_page == Page::Pair) DrawPairPage();
        else if (g_page == Page::AddKbm) DrawKbmPage(H);
        else if (g_page == Page::Pad && p) DrawPadPage(*p);
        else if (g_page == Page::Map && p) DrawMapPage(*p, H);
        else if (g_page == Page::Haptics && p) DrawHapticsPage(*p);
        else if (g_page == Page::Motion && p) DrawMotionPage(*p);
        else if (g_page == Page::Settings) DrawSettingsPage();
        g_rt->SetTransform(D2D1::Matrix3x2F::Identity());
        g_rt->PopAxisAlignedClip();
        if (!again && ContentHeight() != H) { Draw(true); return; }     // the page's height was only known after drawing it
        if (H + 28 > V->ch) {                     // scroll position
            const float len = V->ch * V->ch / (H + 28), top = V->scroll / (H + 28) * V->ch;
            Fill({ V->cw - 5, top + 2, V->cw - 2, top + len - 2 }, g_theme.dim, 1.5f);
        }
    }
    if (V->focus >= (int)V->hits.size()) V->focus = -1;
}

// The flyout is drawn into a bitmap whenever its state changes, even while hidden, so that
// opening it only has to copy finished pixels.
int Px(float v) { return (int)(v * V->dpi / 96 + .5f); }

void RenderFrame() {
    SIZE want{ 1, 1 };
    if (V->window) {
        RECT c{};
        GetClientRect(V->wnd, &c);
        want = { std::max(1L, c.right), std::max(1L, c.bottom) };
        V->cw = want.cx * 96.f / V->dpi; V->ch = want.cy * 96.f / V->dpi;
    } else want = { Px(V->w), Px(ContentHeight()) };
    if (!V->dirty && V->drawnDpi == V->dpi && V->size.cx == want.cx && V->size.cy == want.cy) return;
    if (!V->dc) V->dc = CreateCompatibleDC(nullptr);
    if (!V->frame || V->size.cx != want.cx || V->size.cy != want.cy) {
        BITMAPINFO bi{ { sizeof(BITMAPINFOHEADER), want.cx, -want.cy, 1, 32, BI_RGB } };
        void* px;
        HBITMAP b = CreateDIBSection(V->dc, &bi, DIB_RGB_COLORS, &px, nullptr, 0);
        if (!b) return;
        SelectObject(V->dc, b);
        if (V->frame) DeleteObject(V->frame);
        V->frame = b;
        V->size = want;
    }
    RECT rc{ 0, 0, want.cx, want.cy };
    if (!EnsureTarget() || FAILED(g_rt->BindDC(V->dc, &rc))) return;
    g_rt->SetDpi((float)V->dpi, (float)V->dpi);
    g_rt->BeginDraw();
    Draw();
    HRESULT hr = g_rt->EndDraw();
    if (FAILED(hr)) { g_br.Reset(); g_rt.Reset(); return; }   // rebuilt on the next paint
    V->drawnDpi = V->dpi;
    V->dirty = false;
}
void Repaint() { V->dirty = true; InvalidateRect(V->wnd, nullptr, FALSE); }

void Paint() {
    RenderFrame();
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(V->wnd, &ps);
    BitBlt(dc, 0, 0, V->size.cx, V->size.cy, V->dc, 0, 0, SRCCOPY);
    EndPaint(V->wnd, &ps);
}

// ---------------------------------------------------------------- tray icon
void AddOrUpdateTray(DWORD msg) {
    NOTIFYICONDATAW n{ sizeof n };
    n.hWnd = g_wnd;
    n.uID = 1;
    n.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
    n.uCallbackMessage = WM_TRAY;
    n.hIcon = g_trayIcon;
    std::wstring tip;
    for (auto& p : g_snap.pads) {
        if (!p.connected) continue;
        std::wstring line = (tip.empty() ? L"" : L"\n") + DisplayName(p).substr(0, 40) + (p.battery >= 0 ? L": " + Percent(p) + (p.charging ? L" (charging)" : L"") : L"");
        if (tip.size() + line.size() > 126) break;
        tip += line;
    }
    if (tip.empty()) tip = L"No controllers connected";
    static std::wstring last;
    if (msg == NIM_MODIFY && tip == last) return;
    last = tip;
    wcscpy_s(n.szTip, tip.c_str());
    Shell_NotifyIconW(msg, &n);
    if (msg == NIM_ADD) { n.uVersion = NOTIFYICON_VERSION_4; Shell_NotifyIconW(NIM_SETVERSION, &n); }
}
// Draws the gamepad glyph in the taskbar's text colour.
HICON MakeTrayIcon() {
    int s = GetSystemMetricsForDpi(SM_CXSMICON, GetDpiForSystem());
    BITMAPINFO bi{ { sizeof(BITMAPINFOHEADER), s, -s, 1, 32, BI_RGB } };
    uint32_t* px = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void**)&px, nullptr, 0);
    if (!bmp) { DeleteDC(dc); return LoadIconW(nullptr, IDI_APPLICATION); }
    HGDIOBJ oldB = SelectObject(dc, bmp);
    HFONT f = CreateFontW(-s, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe Fluent Icons");
    HGDIOBJ oldF = SelectObject(dc, f);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    RECT r{ 0, 0, s, s };
    DrawTextW(dc, L"\uE7FC", 1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOCLIP);
    GdiFlush();
    for (int i = 0; i < s * s; i++) {            // white-on-black coverage becomes alpha
        uint32_t a = px[i] & 0xFF;
        px[i] = a << 24 | (g_theme.dark ? a * 0x010101 : 0);
    }
    SelectObject(dc, oldF); SelectObject(dc, oldB);
    HBITMAP mask = CreateBitmap(s, s, 1, 1, nullptr);
    ICONINFO ii{ TRUE, 0, 0, mask, bmp };
    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(mask); DeleteObject(bmp); DeleteObject(f); DeleteDC(dc);
    return icon;
}
void RebuildTrayIcon(DWORD msg) {
    HICON old = g_trayIcon;
    g_trayIcon = MakeTrayIcon();
    AddOrUpdateTray(msg);
    if (old) DestroyIcon(old);
}

// ---------------------------------------------------------------- window
// The card slides with Quick Settings, on the curves and times measured from Windows itself: in over 250 ms, out over 167.
struct Slide {
    double start = 0;                            // of the way in or out
    bool in = false, out = false;
    double glideStart = 0;
    int glide = 0;                               // pixels left over from a move, worked off smoothly
} g_slide;
POINT g_home{};                                  // where the card belongs, and how far below that it starts
int g_travel = 0;
constexpr double SLIDE_IN = 250, SLIDE_OUT = 167;
double Clock() { static LARGE_INTEGER f{}; LARGE_INTEGER n; if (!f.QuadPart) QueryPerformanceFrequency(&f); QueryPerformanceCounter(&n); return n.QuadPart * 1000.0 / f.QuadPart; }
double SlideIn(double x) { const double t = std::cbrt(std::clamp(x, 0.0, 1.0)); return 1 - t * t * (3 - 2 * t); }      // 1 = away, 0 = in place; cubic-bezier(0,0,0,1)
double SlideOut(double x) { return SlideIn(1 - std::clamp(x, 0.0, 1.0)); }                                             // cubic-bezier(1,0,1,1)
double SlideAway(double now) { return g_slide.in ? SlideIn((now - g_slide.start) / SLIDE_IN) : g_slide.out ? SlideOut((now - g_slide.start) / SLIDE_OUT) : 0; }
int SlideOffset(double now) { return (int)std::lround(g_travel * SlideAway(now) + g_slide.glide * SlideIn((now - g_slide.glideStart) / SLIDE_IN)); }
void SlideAlpha(double away) { SetLayeredWindowAttributes(g_wnd, 0, (BYTE)std::lround(255 * std::clamp((1 - away) / 0.5, 0.0, 1.0)), LWA_ALPHA); }
std::mutex g_slideLock;
std::condition_variable g_slideCv;
bool g_slideRun = false, g_slideQuit = false;
void SlideMain() {                               // one step per screen refresh, and asleep when nothing moves
    for (;;) {
        { std::unique_lock l(g_slideLock); g_slideCv.wait(l, [] { return g_slideRun || g_slideQuit; }); if (g_slideQuit) return; }
        if (FAILED(DwmFlush())) Sleep(10);
        SendMessageTimeoutW(g_wnd, WM_SLIDE, 0, 0, SMTO_NORMAL, 100, nullptr);
    }
}
void RunSlide(bool on) { { std::lock_guard l(g_slideLock); g_slideRun = on; } if (on) g_slideCv.notify_one(); }
bool Animations() { BOOL on = TRUE; SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &on, 0); return on; }
void BeginSlide(bool in, double start) {
    g_slide.in = in; g_slide.out = !in; g_slide.start = Animations() ? start : -1e9;
    if (in) g_slide.glide = 0;
    SlideAlpha(SlideAway(Clock()));
    RunSlide(true);
}
void Hide();
void StepSlide() {
    const double now = Clock();
    SlideAlpha(SlideAway(now));
    SetWindowPos(g_wnd, nullptr, g_home.x, g_home.y + SlideOffset(now), 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    const bool moving = (g_slide.in && now < g_slide.start + SLIDE_IN) || (g_slide.out && now < g_slide.start + SLIDE_OUT);
    if (moving || (g_slide.glide && now < g_slide.glideStart + SLIDE_IN)) return;
    RunSlide(false);
    g_slide.in = false; g_slide.glide = 0;
    if (g_slide.out && !g_docked) Hide();        // docked: Windows says when Quick Settings is gone
}

void Place(bool show) {
    RECT work{};
    HMONITOR mon;
    if (g_docked) mon = MonitorFromRect(&g_dockCard, MONITOR_DEFAULTTOPRIMARY);
    else {
        NOTIFYICONIDENTIFIER id{ sizeof id, g_wnd, 1 };
        RECT icon{};
        mon = SUCCEEDED(Shell_NotifyIconGetRect(&id, &icon)) ? MonitorFromRect(&icon, MONITOR_DEFAULTTOPRIMARY) : MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    }
    MONITORINFO mi{ sizeof mi };
    GetMonitorInfoW(mon, &mi);
    work = mi.rcWork;
    // Move first when hidden so that the DPI is the target monitor's.
    if (show && MonitorFromWindow(g_wnd, MONITOR_DEFAULTTONULL) != mon)
        SetWindowPos(g_wnd, nullptr, work.left, work.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    if (show) V->dpi = GetDpiForWindow(g_wnd);
    const int w = Px(V->w), m = Px(12), h = std::min(Px(ContentHeight()), (int)(work.bottom - work.top) - 2 * m);
    int x = work.right - w - m, y = work.bottom - h - m;
    if (g_docked) {                              // on top of the stack, or beside it when the screen is too short
        x = g_dockCard.left;
        y = g_dockCard.top - m - h;
        if (y < work.top) { x -= m + w; y = work.bottom - h - m; }
    }
    g_home = { x, y };
    g_travel = g_docked ? std::max(0, (int)work.bottom - m - (y + h)) : Px(60);
    y += SlideOffset(Clock());
    RECT now, want{ x, y, x + w, y + h };
    GetWindowRect(g_wnd, &now);
    if (EqualRect(&now, &want)) { if (show) ShowWindow(g_wnd, SW_SHOWNA); return; }
    SetWindowPos(g_wnd, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE | (show ? SWP_SHOWWINDOW : 0));
}
void SyncCapture();
void Changed() {
    SyncCapture();
    if (IsWindowVisible(g_win.wnd)) { g_win.dirty = true; InvalidateRect(g_win.wnd, nullptr, FALSE); }
    Use u(g_fly);
    V->dirty = true;
    if (!IsWindowVisible(g_wnd)) { RenderFrame(); return; }
    Place(false);
    InvalidateRect(g_wnd, nullptr, FALSE);
}
void ListenForInput(bool on) {                   // raw input tells which keyboard or mouse is being used
    if (on == g_wantInputs) return;
    g_wantInputs = on;
    const DWORD f = on ? 0 : RIDEV_REMOVE;
    RAWINPUTDEVICE d[2] = { { 1, 6, f, on ? g_win.wnd : nullptr }, { 1, 2, f, on ? g_win.wnd : nullptr } };
    RegisterRawInputDevices(d, 2, sizeof d[0]);
    if (!on) KbmReregister();                    // players get their input back
    g_pickKeyboard.clear(); g_pickMouse.clear(); g_lastUsed.clear();
}
void OnRawInput(HRAWINPUT h) {
    RAWINPUT in{};
    UINT n = sizeof in;
    if (GetRawInputData(h, RID_INPUT, &in, &n, sizeof(RAWINPUTHEADER)) == (UINT)-1 || !in.header.hDevice) return;
    static HANDLE lastDevice = nullptr;
    static std::wstring lastId;
    if (in.header.hDevice != lastDevice || lastId.empty()) { lastDevice = in.header.hDevice; lastId = InputDeviceId(lastDevice); }
    std::wstring used = (in.header.dwType == RIM_TYPEKEYBOARD ? L"K" : L"M") + lastId;
    if (used != g_lastUsed) { g_lastUsed = used; Repaint(); }
}
void QueueRefresh(bool battery);
// The name is typed into a real edit box, so selection, clipboard and other languages all work.
void EndRename(bool keep) {
    if (!g_edit) return;
    HWND e = g_edit;
    g_edit = nullptr;
    wchar_t t[33] = {};
    GetWindowTextW(e, t, 33);
    if (keep) {
        std::wstring n = t;
        while (!n.empty() && iswspace(n.back())) n.pop_back();
        while (!n.empty() && iswspace(n.front())) n.erase(0, 1);
        PadConfig c = ConfigOf(g_editId);
        const Pad* p = FindPad(g_editId);
        if (p && n == (p->model.empty() ? ShortName(p->name) : p->model)) n.clear();     // back to the detected name
        c.name = n;
        { std::lock_guard l(g_cfgLock); g_cfg[g_editId] = c; }
#ifndef TESTING
        SaveConfig(g_editId, c);
#endif
        AddOrUpdateTray(NIM_MODIFY);
    }
    const bool had = GetFocus() == e;
    ShowWindow(e, SW_HIDE);
    PostMessageW(e, WM_CLOSE, 0, 0);
    if (had) SetFocus(g_win.wnd);
    Changed();
}
WNDPROC g_editProc;
LRESULT CALLBACK EditProc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_KEYDOWN && (wp == VK_RETURN || wp == VK_ESCAPE)) { EndRename(wp == VK_RETURN); return 0; }
    if (m == WM_CHAR && (wp == L'\r' || wp == 27)) return 0;
    if (m == WM_KILLFOCUS && w == g_edit) { const LRESULT r = CallWindowProcW(g_editProc, w, m, wp, lp); EndRename(true); return r; }
    return CallWindowProcW(g_editProc, w, m, wp, lp);
}
void BeginRename() {
    const Pad* p = FindPad(g_padId);
    if (!p || g_edit) return;
    g_editId = g_padId;
    g_win.scroll = 0;
    auto px = [](float v) { return (int)(v * g_win.dpi / 96 + .5f); };
    static HFONT font = nullptr;
    if (font) DeleteObject(font);
    font = CreateFontW(-px(20), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI Variable Display");
    g_edit = CreateWindowExW(0, L"EDIT", DisplayName(*p).c_str(), WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL, px(SIDE + 12 + PADX - 12), px(18), px(330), px(32), g_win.wnd, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!g_edit) return;
    g_editProc = (WNDPROC)SetWindowLongPtrW(g_edit, GWLP_WNDPROC, (LONG_PTR)EditProc);
    SendMessageW(g_edit, WM_SETFONT, (WPARAM)font, TRUE);
    SendMessageW(g_edit, EM_LIMITTEXT, 32, 0);
    SendMessageW(g_edit, EM_SETSEL, 0, -1);
    SetFocus(g_edit);
}
void ApplyHotkey() {
    UnregisterHotKey(g_wnd, 1);
    g_hotOk = !g_hotkey || RegisterHotKey(g_wnd, 1, MOD_NOREPEAT | (g_hotkey & MAP_CTRL ? MOD_CONTROL : 0) | (g_hotkey & MAP_ALT ? MOD_ALT : 0) | (g_hotkey & MAP_SHIFT ? MOD_SHIFT : 0), g_hotkey & 0xFF);
}
void EndHotkey() { if (g_hotCapture) { g_hotCapture = false; ApplyHotkey(); Changed(); } }
bool HotkeyDown(WPARAM vk) {                     // true = used up
    if (!g_hotCapture || vk == VK_LWIN || vk == VK_RWIN) return g_hotCapture;
    const bool ctrl = GetKeyState(VK_CONTROL) < 0, alt = GetKeyState(VK_MENU) < 0, shift = GetKeyState(VK_SHIFT) < 0;
    if (vk == VK_CONTROL || vk == VK_SHIFT || vk == VK_MENU) return true;
    if (vk == VK_F4 && alt) return false;
    if (vk == VK_ESCAPE) { EndHotkey(); return true; }
    const bool off = (vk == VK_BACK || vk == VK_DELETE) && !ctrl && !alt;
    if (!off && !ctrl && !alt && !(vk >= VK_F1 && vk <= VK_F24)) return true;       // a plain key would stop working everywhere else
    g_hotkey = off ? 0 : (uint32_t)vk | (ctrl ? MAP_CTRL : 0) | (alt ? MAP_ALT : 0) | (shift ? MAP_SHIFT : 0);
    DWORD v = g_hotkey;
    RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\Controllers", L"Hotkey", REG_DWORD, &v, sizeof v);
    EndHotkey();
    return true;
}
void GoTo(Page p) {
    EndRename(true);
    EndHotkey();
    if (g_page == Page::Pair) { g_repair = {}; g_repaired.clear(); g_repairTried = false; g_note.erase(L"repair"); }
    if (g_page == Page::Pair && p != Page::Pair) {
        g_found.clear();
        KillTimer(g_wnd, TIMER_RESCAN);
        QueueJob([] { StopPairScan(); });
    }
    ListenForInput(p == Page::AddKbm);
    g_page = p;
    g_capture = g_win.focus = g_win.hover = -1;
    g_win.scroll = 0;
    g_swap = false;
    g_confirmRemove = g_confirmRepair = false;
}
void LeavePage(const std::wstring& except = {}) {  // where to go when a page has nothing left to show
    for (auto& p : g_snap.pads) if (p.id != except) { g_padId = p.id; GoTo(Page::Pad); return; }
    GoTo(Page::Settings);
}
void Scan() {
    QueueJob([] { StartPairScan([](std::vector<Found> f) { Post(WM_FOUND, new std::vector<Found>(std::move(f))); }); });
}
void Hide() {
    if (!IsWindowVisible(g_wnd)) return;
    Use u(g_fly);
    ShowWindow(g_wnd, SW_HIDE);
    RunSlide(false);
    g_slide = {};
    SlideAlpha(0);
    KillTimer(g_wnd, TIMER_CLOSING);
    g_hiddenAt = GetTickCount64();
    if (!IsWindowVisible(g_win.wnd)) KillTimer(g_wnd, TIMER_LIVE);
    KillTimer(g_wnd, TIMER_DOCK);
    g_drag = {};
    g_docked = false;
    V->hover = V->focus = -1;
    V->focusVisible = false;
    if (!IsWindowVisible(g_win.wnd)) g_note.clear();
    Changed();                                   // have the next open ready
}
void Present(double start) {
    Use u(g_fly);
    BeginSlide(true, start);
    // Quick Settings closes on a click in any window that could take focus, even one that then declines it.
    const LONG_PTR ex = GetWindowLongPtrW(g_wnd, GWL_EXSTYLE), want = g_docked ? ex | WS_EX_NOACTIVATE : ex & ~(LONG_PTR)WS_EX_NOACTIVATE;
    if (ex != want) SetWindowLongPtrW(g_wnd, GWL_EXSTYLE, want);
    Place(true);
    InvalidateRect(g_wnd, nullptr, FALSE);
    UpdateWindow(g_wnd);                         // painted from cache before anything else happens
    SetTimer(g_wnd, TIMER_LIVE, 15000, nullptr); // battery only, and only while open
    QueueRefresh(true);
}
void Show() {
    g_docked = false;
    Present(Clock());
    SetForegroundWindow(g_wnd);
}
void BringToFront(HWND w) {
    SetForegroundWindow(w);
    if (GetForegroundWindow() == w) return;      // refused: at least put it on top
    SetWindowPos(w, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(w, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}
LRESULT CALLBACK WinProc(HWND w, UINT m, WPARAM wp, LPARAM lp);
bool CreateSettingsWindow() {
    if (g_win.wnd) return true;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSW wc{};
    wc.lpfnWndProc = WinProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.lpszClassName = L"ControllersSettings";
    RegisterClassW(&wc);
    // On the monitor being used, centred.
    POINT at{};
    GetCursorPos(&at);
    MONITORINFO mi{ sizeof mi };
    GetMonitorInfoW(MonitorFromPoint(at, MONITOR_DEFAULTTOPRIMARY), &mi);
    g_win.window = true;
    g_win.wnd = CreateWindowExW(0, wc.lpszClassName, L"BetterControllers", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, mi.rcWork.left, mi.rcWork.top, 100, 100, nullptr, nullptr, inst, nullptr);
    if (!g_win.wnd) return false;
    g_win.dpi = GetDpiForWindow(g_win.wnd);
    const int ww = mi.rcWork.right - mi.rcWork.left, wh = mi.rcWork.bottom - mi.rcWork.top;
    const int cx = std::min(MulDiv(940, g_win.dpi, 96), ww), cy = std::min(MulDiv(680, g_win.dpi, 96), wh);
    SetWindowPos(g_win.wnd, nullptr, mi.rcWork.left + (ww - cx) / 2, mi.rcWork.top + (wh - cy) / 2, cx, cy, SWP_NOZORDER | SWP_NOACTIVATE);
    LoadTheme();
    return true;
}
// Opens the settings window on a page. The flyout closes by itself once this takes focus.
void OpenWindow(Page page, const std::wstring& id = {}) {
    if (!CreateSettingsWindow()) return;
    if (page == Page::Pad) g_padId = id;
    GoTo(page);
    if (page == Page::Pair) { g_found.clear(); Scan(); SetTimer(g_wnd, TIMER_RESCAN, 30000, nullptr); }
    g_win.dirty = true;
    if (IsIconic(g_win.wnd)) ShowWindow(g_win.wnd, SW_RESTORE);
    else if (!IsWindowVisible(g_win.wnd)) { ShowWindow(g_win.wnd, SW_SHOWNORMAL); g_winOpened = GetTickCount64(); }
    if (GetForegroundWindow() != g_win.wnd) {
        g_winOpened = GetTickCount64();
        if (g_docked) BeginSlide(false, Clock() + 10);
        if (g_quick && GetForegroundWindow() == g_quick) {      // close Quick Settings the way a person would; QuickClosed then raises the window
            INPUT esc[2]{};
            esc[0].type = esc[1].type = INPUT_KEYBOARD;
            esc[0].ki.wVk = esc[1].ki.wVk = VK_ESCAPE;
            esc[1].ki.dwFlags = KEYEVENTF_KEYUP;
            SendInput(2, esc, sizeof(INPUT));
        } else BringToFront(g_win.wnd);
    }
    InvalidateRect(g_win.wnd, nullptr, FALSE);
    SetTimer(g_wnd, TIMER_LIVE, 15000, nullptr);
    QueueRefresh(page != Page::AddKbm);
}
void OpenDefault() { if (g_snap.pads.empty()) OpenWindow(Page::Settings); else OpenWindow(Page::Pad, g_snap.pads[0].id); }
void CloseWindowView() {
    g_winActive = false;
    ShowWindow(g_win.wnd, SW_HIDE);
    GoTo(Page::Settings);                        // stops pairing scans and input listening
    g_note.clear();
    g_win.focusVisible = false;
    if (!IsWindowVisible(g_wnd)) KillTimer(g_wnd, TIMER_LIVE);
}

// ---------------------------------------------------------------- docking into Quick Settings
// Windows has no way for an app to add a tile, but its Quick Settings is a stack of separate cards
// (media player on top of the tiles). This shows ours as one more card, and never touches the shell.
std::mutex g_dockLock;
std::condition_variable g_dockCv;
bool g_dockAsk = false, g_dockQuit = false;

void DockMain() {                                // UI Automation can take tens of ms, so it has its own thread
    winrt::init_apartment();
    ComPtr<IUIAutomation> ui;
    ComPtr<IUIAutomationCondition> any;
    if (SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&ui)))) {
        VARIANT a, b;
        a.vt = b.vt = VT_BSTR;
        a.bstrVal = SysAllocString(L"MediaTransportControls");
        b.bstrVal = SysAllocString(L"ControlCenterRegion");
        ComPtr<IUIAutomationCondition> ca, cb;
        ui->CreatePropertyCondition(UIA_AutomationIdPropertyId, a, &ca);
        ui->CreatePropertyCondition(UIA_AutomationIdPropertyId, b, &cb);
        ui->CreateOrCondition(ca.Get(), cb.Get(), &any);
        VariantClear(&a);
        VariantClear(&b);
    }
    for (;;) {
        {
            std::unique_lock l(g_dockLock);
            g_dockCv.wait(l, [] { return g_dockAsk || g_dockQuit; });
            if (g_dockQuit) break;
            g_dockAsk = false;
        }
        HWND q = FindWindowW(L"ControlCenterWindow", nullptr);
        ComPtr<IUIAutomationElement> root;
        ComPtr<IUIAutomationElementArray> found;
        if (!q || !any || FAILED(ui->ElementFromHandle(q, &root)) || !root || FAILED(root->FindAll(TreeScope_Descendants, any.Get(), &found)) || !found) continue;
        int n = 0;
        found->get_Length(&n);
        RECT top{};
        for (int i = 0; i < n; i++) {
            ComPtr<IUIAutomationElement> e;
            RECT r{};
            if (FAILED(found->GetElement(i, &e)) || FAILED(e->get_CurrentBoundingRectangle(&r)) || r.right - r.left < 100 || r.bottom - r.top < 60) continue;
            if (!top.right || r.top < top.top) top = r;
        }
        if (top.right && IsWindowVisible(q)) Post(WM_DOCKPOS, new RECT(top));
    }
}
void AskDockPosition() { { std::lock_guard l(g_dockLock); g_dockAsk = true; } g_dockCv.notify_one(); }

// Quick Settings only says it closed once its slide has ended, so what makes it close is watched for instead,
// and only while the card is open. A wrong guess is undone when Quick Settings turns out to still be there.
bool g_watchHeld[4];
bool g_pressTaskbar = false;
bool OutsideStack() {
    POINT c; GetCursorPos(&c);
    RECT a, q; GetWindowRect(g_wnd, &a); GetWindowRect(g_quick, &q);
    q.top = g_dockCard.top;
    return !PtInRect(&a, c) && !PtInRect(&q, c);
}
void WatchClosing() {
    if (!g_docked || !IsWindowVisible(g_wnd)) { KillTimer(g_wnd, TIMER_CLOSING); return; }
    const double now = Clock();
    if (g_slide.out) {
        if (now > g_slide.start + SLIDE_OUT + 200 && IsWindowVisible(g_quick)) BeginSlide(true, now);
        return;
    }
    auto down = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
    const bool held[4] = { down(VK_ESCAPE), down('A') && (down(VK_LWIN) || down(VK_RWIN)), down(VK_LBUTTON), down(VK_RBUTTON) };
    bool close = false;
    for (int i = 0; i < 4; i++) {
        const bool pressed = held[i] && !g_watchHeld[i], released = !held[i] && g_watchHeld[i];
        if (i < 2) close |= pressed;
        else {
            if (pressed) {
                POINT c; GetCursorPos(&c);
                wchar_t k[40] = {}; GetClassNameW(GetAncestor(WindowFromPoint(c), GA_ROOT), k, 40);
                g_pressTaskbar = !wcscmp(k, L"Shell_TrayWnd") || !wcscmp(k, L"Shell_SecondaryTrayWnd");
                if (!g_pressTaskbar) close |= OutsideStack();
            }
            if (released && g_pressTaskbar) { close = true; g_pressTaskbar = false; }               // the taskbar acts when let go
        }
        g_watchHeld[i] = held[i];
    }
    if (close) BeginSlide(false, now - 4);
}

void QuickOpened(double at) {
    if (!DockEnabled()) return;
    g_dockOpened = GetTickCount64();
    g_dockTicks = 0;
    g_dockSeen = {};
    AskDockPosition();
    SetTimer(g_wnd, TIMER_DOCK, 120, nullptr);   // follows the open animation and media card changes
    if (!g_dockCard.right) return;               // first time ever: wait for the position
    if (IsWindowVisible(g_wnd) && !g_docked) Hide();
    SetTimer(g_wnd, TIMER_DOCK, 120, nullptr);
    g_docked = true;
    g_pressTaskbar = false;
    for (bool& b : g_watchHeld) b = true;        // whatever opened it may still be held
    Present(at + 32);                            // Windows starts moving its cards about this long after showing them
    SetTimer(g_wnd, TIMER_CLOSING, 10, nullptr);
}
void QuickClosed() { KillTimer(g_wnd, TIMER_DOCK); if (g_docked) Hide();
    // The shell now returns focus to whatever was in front before Quick Settings, which would bury a window just opened from our card.
    if (g_win.wnd && IsWindowVisible(g_win.wnd) && GetTickCount64() - g_winOpened < 1500) BringToFront(g_win.wnd);
}

void CALLBACK OnQuickEvent(HWINEVENTHOOK, DWORD event, HWND h, LONG obj, LONG, DWORD, DWORD ms) {
    if (h != g_quick || obj != OBJID_WINDOW) return;
    if (event == EVENT_OBJECT_SHOW) QuickOpened(Clock() - std::min<DWORD>(GetTickCount() - ms, 200));
    else if (event == EVENT_OBJECT_HIDE) QuickClosed();
}
void CALLBACK OnShellExit(PVOID, BOOLEAN) { PostMessageW(g_wnd, WM_QUICK_GONE, 0, 0); }
void ReleaseQuick() {
    if (g_quickHook) UnhookWinEvent(g_quickHook);
    if (g_shellWait) UnregisterWait(g_shellWait);
    if (g_shell) CloseHandle(g_shell);
    g_quickHook = nullptr; g_shellWait = g_shell = nullptr; g_quick = nullptr;
}
void FindQuick() {                               // the window is created once per shell process, hidden until used
    if (g_quick) return;
    g_quick = FindWindowW(L"ControlCenterWindow", nullptr);
    if (!g_quick) { SetTimer(g_wnd, TIMER_FINDQUICK, 3000, nullptr); return; }
    KillTimer(g_wnd, TIMER_FINDQUICK);
    DWORD pid = 0;
    GetWindowThreadProcessId(g_quick, &pid);
    g_quickHook = SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_HIDE, nullptr, OnQuickEvent, pid, 0, WINEVENT_OUTOFCONTEXT);
    g_shell = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (g_shell) RegisterWaitForSingleObject(&g_shellWait, g_shell, OnShellExit, nullptr, INFINITE, WT_EXECUTEONLYONCE);
}

// ---------------------------------------------------------------- actions
void Edit(const std::function<void(PadConfig&)>& change, bool save = true) {
    PadConfig c = ConfigOf(g_padId);
    change(c);
    { std::lock_guard l(g_cfgLock); g_cfg[g_padId] = c; }
#ifndef TESTING
    if (save) SaveConfig(g_padId, c);
#else
    (void)save;
#endif
    QueueRefresh(false);                         // the worker sends whatever changed to the pad
}
// Changing one half of a swap also releases the other half.
void ClearMapping(PadConfig& c, int b) {
    if (const uint32_t m = c.map[b]; PadsOf(m) && !(m & MAP_PADS)) { const uint32_t o = m & 0xFF; if (o < B_COUNT && c.map[o] == (MAP_PAD | (uint32_t)b)) c.map[o] = 0; }
    c.map[b] = 0;
}
// Button a acts as button b. Button b itself stays as it was.
void TurnInto(PadConfig& c, int a, int b) {
    if (a == b || b == B_TOUCHPAD || b == B_MUTE) return;       // these have no Xbox twin
    ClearMapping(c, a);
    c.map[a] = MAP_PAD | (uint32_t)b;
}
void SwapButtons(PadConfig& c, int a, int b) {
    const bool noEqual = b == B_TOUCHPAD || b == B_MUTE, oneWay = a == B_TOUCHPAD || a == B_MUTE;    // these have no Xbox twin
    if (a == b || noEqual) return;
    ClearMapping(c, a);
    if (!oneWay) ClearMapping(c, b);
    c.map[a] = MAP_PAD | (uint32_t)b;
    if (!oneWay) c.map[b] = MAP_PAD | (uint32_t)a;
}
void SetMapping(uint32_t m) {
    if (g_capture < 0) return;
    Edit([&](PadConfig& c) { ClearMapping(c, g_capture); c.map[g_capture] = m; });
    g_capture = -1;
    g_swap = false;
    Changed();
}

// Button b was clicked or pressed as the target for g_capture, or to be picked.
void PickButton(int b) {
    if (Virtual() && g_capture >= 0 && b != g_capture) {
        const bool noTwin = b == B_TOUCHPAD || b == B_MUTE;
        if (noTwin && !g_swap) { g_capture = b; return; }            // can't be a target, so it's picked instead
        Edit([&](PadConfig& c) { if (!g_swap) TurnInto(c, g_capture, b); else SwapButtons(c, noTwin ? b : g_capture, noTwin ? g_capture : b); });
        g_capture = -1;
    } else g_capture = g_capture == b ? -1 : b;
    g_swap = false;
}
// Records keys and controller buttons while any is held; letting go of the last one saves them.
void ComboStep(int code, bool down) {
    if (g_capture < 0) return;
    if (g_comboFor != g_capture) { g_combo = {}; g_comboFor = g_capture; }
    if (code == VK_LCONTROL || code == VK_RCONTROL) code = VK_CONTROL;
    if (code == VK_LSHIFT || code == VK_RSHIFT) code = VK_SHIFT;
    if (code == VK_LMENU || code == VK_RMENU) code = VK_MENU;
    if (code == VK_RWIN) code = VK_LWIN;
    if (down) {
        if (!g_combo.held.insert(code).second) return;
        const int mod = code == VK_CONTROL ? 1 : code == VK_SHIFT ? 2 : code == VK_MENU ? 4 : code == VK_LWIN ? 8 : 0;
        if (code >= COMBO_PAD) { const int b = code - COMBO_PAD; if (b != B_TOUCHPAD && b != B_MUTE) g_combo.pads |= 1u << b; }
        else if (mod) g_combo.mods |= mod;
        else if (g_combo.keys.size() < 3 && code < 0xFF && std::find(g_combo.keys.begin(), g_combo.keys.end(), code) == g_combo.keys.end()) g_combo.keys.push_back(code);
        Changed();
    } else if (g_combo.held.erase(code) && g_combo.held.empty()) {
        const uint32_t m = ComboMap(), pads = g_combo.pads;
        g_combo = {};
        if (!m) return;
        if (pads && !(pads & (pads - 1))) PickButton(m & 0xFF); else SetMapping(m);
        Changed();
    }
}
// While a button waits for its mapping, every key goes to the recorder: Esc, Tab, Win and Alt+Tab included.
HHOOK g_keyHook = nullptr;
std::set<DWORD> g_keysTaken, g_keysBefore;       // swallowed and still down; already down when recording began
LRESULT CALLBACK OnKeyHook(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION) {
        const DWORD vk = ((KBDLLHOOKSTRUCT*)lp)->vkCode;
        const bool down = wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN;
        if (down ? !g_keysBefore.count(vk) : g_keysTaken.erase(vk) != 0) {
            if (down) g_keysTaken.insert(vk);
            PostMessageW(g_wnd, WM_COMBO, vk, down);
            return 1;
        }
        if (!down) g_keysBefore.erase(vk);
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}
void SyncCapture() {
    const bool learn = g_winActive && g_page == Page::Map, keys = learn && g_capture >= 0;
    LearnButtons(learn);
    if (g_capture < 0 || !learn) { if (g_winActive || g_win.wnd) { g_combo = {}; g_comboFor = -1; } }
    if (keys && !g_keyHook) {
        g_keysTaken.clear(); g_keysBefore.clear();
        for (int vk = 8; vk < 255; vk++) if (GetAsyncKeyState(vk) & 0x8000) g_keysBefore.insert(vk);
        g_keyHook = SetWindowsHookExW(WH_KEYBOARD_LL, OnKeyHook, GetModuleHandleW(nullptr), 0);
    } else if (!keys && g_keyHook) { UnhookWindowsHookEx(g_keyHook); g_keyHook = nullptr; }
}

void PairFound(const std::wstring& found) {
    g_note.erase(found);
    g_busy[found] = L"Pairing\u2026";
    // Own thread: pairing can take many seconds and must not hold up connection updates.
    std::thread([id = found] {
        winrt::init_apartment();
        std::wstring err;
        PairDevice(id, err);
        Post(WM_PAIRED, new std::pair<std::wstring, std::wstring>(id, err));
    }).detach();
}
void Do(const Hit& h) {
    const Pad* p = FindPad(h.id);
    switch (h.act) {
    case Act::OpenPad: OpenWindow(Page::Pad, h.id); break;
    case Act::Disconnect:
        if (p) {
            g_note.erase(p->id);
            g_busy[p->id] = L"Disconnecting\u2026";
            QueueJob([p = *p] {
                // A cable, or a pad that ignores the request, leaves it on. It is then taken out of play instead.
                if (p.kbm || !DisconnectPad(p)) { std::lock_guard l(g_cfgLock); g_benched.insert(p.id); }
                Post(WM_ACTION_DONE, new std::pair<std::wstring, std::wstring>(p.id, L""));
            });
        }
        break;
    case Act::Rejoin: { std::lock_guard l(g_cfgLock); g_benched.erase(h.id); } QueueRefresh(true); break;
    case Act::Rename: BeginRename(); break;
    case Act::OpenHaptics: GoTo(Page::Haptics); break;
    case Act::OpenMotion: GoTo(Page::Motion); break;
    case Act::VibTest: if (p) QueueJob([p = *p] { TestVibration(p, ConfigOf(p.id).haptics); }); break;
    case Act::VibAccurate: Edit([](PadConfig& c) { c.haptics.accurate = !c.haptics.accurate; }); break;
    case Act::VibTriggers: Edit([](PadConfig& c) { c.haptics.triggers = !c.haptics.triggers; }); break;
    case Act::TrigMode: Edit([&](PadConfig& c) { c.haptics.trigger[h.n / 10 & 1] = h.n % 10; }); break;
    case Act::TouchMouse: Edit([](PadConfig& c) { c.extra.touchMouse = !c.extra.touchMouse; }); break;
    case Act::GyroMode: Edit([&](PadConfig& c) { c.extra.gyro = h.n; }); break;
    case Act::GyroAim: Edit([](PadConfig& c) { c.extra.gyroAim = !c.extra.gyroAim; }); break;
    case Act::Idle: { const int v[] = { 0, 10, 30, 60 }; Edit([&](PadConfig& c) { c.extra.idle = v[h.n & 3]; }); break; }
    case Act::OptHotkey: if (g_hotCapture) EndHotkey(); else { g_hotCapture = true; UnregisterHotKey(g_wnd, 1); } break;
    case Act::AskRepair: g_confirmRepair = true; break;
    case Act::Repair:
        if (p && g_confirmRepair && p->addr) {
            const Pad pad = *p;
            // Queued before the search starts, because paired controllers don't show up in it.
            QueueJob([pad] {
                { std::lock_guard l(g_cfgLock); g_benched.erase(pad.id); }
                if (!RemovePad(pad)) for (auto& q : TakeSnapshot().pads) if (q.id == pad.id) Post(WM_ACTION_DONE, new std::pair<std::wstring, std::wstring>(L"repair", L"Couldn't unpair it, go back and try again"));
                QueueRefresh(false);
            });
            OpenWindow(Page::Pair);
            g_repair = pad;
        }
        break;
    case Act::AskRemove: g_confirmRemove = true; break;
    case Act::Remove:
        if (p && g_confirmRemove && p->kbm) {
            { std::lock_guard l(g_cfgLock); std::erase_if(g_players, [&](auto& x) { return x.id == p->id; }); }
            RegDeleteTreeW(HKEY_CURRENT_USER, (kPlayers + L"\\" + p->id).c_str());
            LeavePage(p->id);
            QueueRefresh(false);
        } else if (p && g_confirmRemove) {
            g_busy[p->id] = L"Removing\u2026";
            QueueJob([p = *p] {
                bool ok = RemovePad(p);
                Post(WM_ACTION_DONE, new std::pair<std::wstring, std::wstring>(p.id, ok ? L"" : L"Couldn't remove it"));
            });
            LeavePage(p->id);
        }
        break;
    case Act::OpenPair: OpenWindow(Page::Pair); break;
    case Act::TakeOver: Edit([](PadConfig& c) { c.takeOver = !c.takeOver; }); break;
    case Act::OpenSettings: OpenWindow(Page::Settings); break;
    case Act::OptQuick: SetDockEnabled(!DockEnabled()); break;
    case Act::OptStart: SetAutoStart(!AutoStart()); break;
    case Act::OptGameBar: SetGameBarButton(!GameBarButton()); break;
    case Act::OpenKbm: OpenWindow(Page::AddKbm); break;
    case Act::PickKeyboard: g_pickKeyboard = h.id; break;
    case Act::PickMouse: g_pickMouse = h.id; break;
    case Act::AddKbm: {
        KbmPlayer k;
        k.keyboard = g_pickKeyboard; k.mouse = g_pickMouse;
        for (auto& d : g_snap.inputs) { if (d.isKeyboard && d.id == k.keyboard) k.keyboardName = d.name; if (d.isMouse && d.id == k.mouse) k.mouseName = d.name; }
        if (k.keyboardName.empty() || k.mouseName.empty()) break;
        k.id = L"KBM-" + k.keyboard.substr(1, 8) + L"-" + k.mouse.substr(1, 8);
        { std::lock_guard l(g_cfgLock); std::erase_if(g_players, [&](auto& x) { return x.id == k.id; }); g_players.push_back(k); std::erase(g_order, k.id); g_order.push_back(k.id); }
        SavePlayer(k);
        SaveOrder();
        g_padId = k.id;
        GoTo(Page::Pad);
        QueueRefresh(false);
        break;
    }
    case Act::Back: GoTo(Page::Pad); break;
    case Act::PairItem: PairFound(h.id); break;
    case Act::BtSettings: ShellExecuteW(nullptr, L"open", L"ms-settings:bluetooth", nullptr, nullptr, SW_SHOWNORMAL); Hide(); break;
    case Act::LightMode: Edit([&](PadConfig& c) { c.light = h.n; }); break;
    case Act::PlayerLights: Edit([](PadConfig& c) { c.playerLights = !c.playerLights; }); break;
    case Act::OpenMap: GoTo(Page::Map); break;
    case Act::MapButton:
        PickButton(h.n);
        break;
    case Act::Center: g_note.erase(h.id); QueueJob([id = h.id] { CenterSticks(id); }); break;
    case Act::CenterUndo: Edit([](PadConfig& c) { c.center = {}; }); break;
    case Act::MapSwap: g_swap = !g_swap; break;
    case Act::KbmPlay: Edit([](PadConfig& c) { c.play = !c.play; }); break;
    case Act::KbmSpeed: Edit([&](PadConfig& c) { c.speed = h.n; }); break;
    case Act::OptVirtual: {
        g_virtualOn = !g_virtualOn;
        DWORD v = g_virtualOn;
        RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\Controllers", L"VirtualPads", REG_DWORD, &v, sizeof v);
        QueueRefresh(false);
        break;
    }
    case Act::MapMouse: { const uint32_t k = g_combo.mods; SetMapping(k & 8 ? MAP_KEYS | k << 24 | (uint32_t)h.n : (uint32_t)h.n | (k & 1 ? MAP_CTRL : 0) | (k & 2 ? MAP_SHIFT : 0) | (k & 4 ? MAP_ALT : 0)); break; }
    case Act::MapClear: SetMapping(0); break;
    case Act::MapReset: Edit([](PadConfig& c) { c.map = {}; }); break;
    default: break;
    }
    V->hover = -1;
    Changed();
}
float DipX(LPARAM lp) { return GET_X_LPARAM(lp) * 96.f / V->dpi; }
float DipY(LPARAM lp) { return GET_Y_LPARAM(lp) * 96.f / V->dpi; }
int HitTest(LPARAM lp) {                         // later items are drawn on top
    float x = DipX(lp), y = DipY(lp);
    for (int i = (int)V->hits.size() - 1; i >= 0; i--) { auto& r = V->hits[i].r; if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) return i; }
    return -1;
}

// Moves a pad one step within its group (connected or not) and saves the order.
bool MovePad(const std::wstring& id, int step) {
    auto& v = g_snap.pads;
    int i = -1;
    for (int k = 0; k < (int)v.size(); k++) if (v[k].id == id) i = k;
    int j = i + step;
    if (i < 0 || j < 0 || j >= (int)v.size() || v[i].connected != v[j].connected) return false;
    {
        std::lock_guard l(g_cfgLock);
        auto a = std::find(g_order.begin(), g_order.end(), v[i].id), b = std::find(g_order.begin(), g_order.end(), v[j].id);
        if (a != g_order.end() && b != g_order.end()) std::iter_swap(a, b);
    }
    std::swap(v[i], v[j]);
    return true;
}
void DragSlider(float x, bool save) {
    float t = std::clamp((x - g_drag.r.left - 8) / (g_drag.r.right - g_drag.r.left - 16), 0.f, 1.f);
    Edit([&](PadConfig& c) {
        const int pct = (int)(t * 100 + .5f);
        switch (g_drag.act) {
        case Act::Hue: c.hue = t > .94f ? 360 : (int)(t / .94f * 359); break;
        case Act::Bright: c.bright = pct; break;
        case Act::Vib: c.haptics.strength = pct; break;
        case Act::TrigPower: c.haptics.power = 1 + (int)(t * 7 + .5f); break;
        case Act::GyroSpeed: c.extra.gyroSpeed = std::max(1, pct); break;
        case Act::Dead: c.extra.dead = (int)(t * 40 + .5f); break;
        default: break;
        }
    }, save);
    Repaint();
}
void DragRow(float y) {
    g_drag.dy = y - g_drag.startY;
    if (!g_drag.moved && std::abs(g_drag.dy) < 6) return;
    g_drag.moved = true;
    while (std::abs(g_drag.dy) > ROW / 2) {
        int step = g_drag.dy > 0 ? 1 : -1;
        if (!MovePad(g_drag.id, step)) break;
        g_drag.startY += step * ROW;
        g_drag.dy -= step * ROW;
    }
    Repaint();
}

// ---------------------------------------------------------------- Bluetooth events
void CloseRadio() {
    if (g_radioNotify) UnregisterDeviceNotification(g_radioNotify);
    if (g_radio) CloseHandle(g_radio);
    g_radioNotify = nullptr;
    g_radio = nullptr;
}
void OpenRadioEvents() {                          // connect/disconnect events straight from the radio
    if (g_radio) return;
    BLUETOOTH_FIND_RADIO_PARAMS fp{ sizeof fp };
    if (HBLUETOOTH_RADIO_FIND f = BluetoothFindFirstRadio(&fp, &g_radio)) BluetoothFindRadioClose(f);
    if (!g_radio) return;
    DEV_BROADCAST_HANDLE h{ sizeof h };
    h.dbch_devicetype = DBT_DEVTYP_HANDLE;
    h.dbch_handle = g_radio;
    g_radioNotify = RegisterDeviceNotificationW(g_wnd, &h, DEVICE_NOTIFY_WINDOW_HANDLE);
}
DWORD CALLBACK OnHidChange(HCMNOTIFICATION, PVOID, CM_NOTIFY_ACTION, PCM_NOTIFY_EVENT_DATA, DWORD) {
    PostMessageW(g_wnd, WM_HID_CHANGED, 0, 0);
    return ERROR_SUCCESS;
}
void DeviceEvent() {
    QueueRefresh(false);
    SetTimer(g_wnd, TIMER_SETTLE, 400, nullptr);  // Windows can publish the new state a moment after the event
}


// ---------------------------------------------------------------- install as a Windows feature
// Per user, no administrator rights: a copy in %LOCALAPPDATA%\Programs, start at sign-in,
// a Control Panel item under Hardware and Sound, and an entry in Settings > Installed apps.
constexpr wchar_t kItem[] = L"{7C0B6B0E-5B1F-4B64-9B0C-2E6D1C5A9F37}";
const std::wstring kClsid = std::wstring(L"Software\\Classes\\CLSID\\") + kItem;
const std::wstring kNamespace = std::wstring(L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\ControlPanel\\NameSpace\\") + kItem;
const std::wstring kUninstall = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\ControllersFlyout";

bool RegText(const std::wstring& key, const wchar_t* name, const std::wstring& v) {
    return !RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), name, REG_SZ, v.c_str(), (DWORD)((v.size() + 1) * sizeof(wchar_t)));
}
std::wstring InstallDir() {
    wchar_t p[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", p, MAX_PATH);
    return n && n < MAX_PATH ? std::wstring(p) + L"\\Programs\\BetterControllers" : L"";
}
void CloseRunning() {
    HWND w = FindWindowW(kClass, nullptr);
    if (!w) return;
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
    PostMessageW(w, WM_CLOSE, 0, 0);
    if (h) { WaitForSingleObject(h, 5000); CloseHandle(h); }
}
// Before 1.0.0 the app was installed as "Controllers". Only its own two items are removed; settings stay.
void RemoveOldName(const std::wstring& dir) {
    if (DeleteFileW((dir + L"\\Controllers.exe").c_str())) RemoveDirectoryW(dir.c_str());     // only if now empty
    RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, L"Controllers");
}
int Install() {
    std::wstring dir = InstallDir(), exe = dir + L"\\BetterControllers.exe", self = ExePath();
    if (dir.empty()) return 1;
    CloseRunning();
    RemoveOldName(dir.substr(0, dir.rfind(L'\\')) + L"\\Controllers");
    CreateDirectoryW(dir.substr(0, dir.rfind(L'\\')).c_str(), nullptr);
    CreateDirectoryW(dir.c_str(), nullptr);
    if (_wcsicmp(self.c_str(), exe.c_str()) && !CopyFileW(self.c_str(), exe.c_str(), FALSE)) return 2;
    const std::wstring q = L"\"" + exe + L"\"";
    bool ok = RegText(kClsid, nullptr, L"BetterControllers")
        && RegText(kClsid, L"InfoTip", L"Battery, disconnect and pairing for game controllers")
        && RegText(kClsid, L"System.ApplicationName", L"Local.BetterControllers")
        && RegText(kClsid, L"System.ControlPanel.Category", L"2")          // Hardware and Sound
        && RegText(kClsid + L"\\DefaultIcon", nullptr, exe + L",-1")
        && RegText(kClsid + L"\\Shell\\Open\\Command", nullptr, q)
        && RegText(kNamespace, nullptr, L"BetterControllers")
        && RegText(kUninstall, L"DisplayName", L"BetterControllers")
        && RegText(kUninstall, L"DisplayVersion", L"1.0.0")
        && RegText(kUninstall, L"Publisher", L"akad22u")
        && RegText(kUninstall, L"DisplayIcon", exe)
        && RegText(kUninstall, L"InstallLocation", dir)
        && RegText(kUninstall, L"UninstallString", q + L" --uninstall")
        && RegText(kRunKey, kRunName, q + L" --hidden");
    if (!ok) return 3;
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return (INT_PTR)ShellExecuteW(nullptr, L"open", exe.c_str(), L"--hidden", dir.c_str(), SW_SHOWNORMAL) > 32 ? 0 : 4;
}
int Uninstall() {
    CloseRunning();
    SyncTakeOver({});
    RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, kRunName);
    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Controllers");
    for (auto* k : { &kClsid, &kNamespace, &kUninstall }) RegDeleteTreeW(HKEY_CURRENT_USER, k->c_str());
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    std::wstring dir = InstallDir();
    if (dir.empty()) return 1;
    // This may be the installed copy, which can't delete itself while running, so a helper waits for it
    // to exit. The folder is only removed when it is empty.
    wchar_t sys[MAX_PATH] = {};
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring lit;
    for (wchar_t c : dir) { lit += c; if (c == L'\'') lit += c; }
    std::wstring shell = std::wstring(sys) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
    std::wstring args = L"powershell.exe -NoProfile -NonInteractive -Command \"$d='" + lit + L"'; Wait-Process -Id "
        + std::to_wstring(GetCurrentProcessId()) + L" -Timeout 10 -ErrorAction SilentlyContinue; "
        L"Remove-Item -LiteralPath $d\\BetterControllers.exe -Force; [IO.Directory]::Delete($d)\"";
    STARTUPINFOW si{ sizeof si };
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(shell.c_str(), args.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, sys, &si, &pi)) return 2;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 0;
}
int Setup() {
    const wchar_t* title = L"BetterControllers Setup";
    if (MessageBoxW(nullptr, L"Install BetterControllers 1.0.0 for your Windows account?\n\nIt starts with Windows and lives next to the clock. No administrator rights are needed.",
                    title, MB_OKCANCEL | MB_ICONINFORMATION | MB_SETFOREGROUND) != IDOK) return 0;
    const int r = Install();
    MessageBoxW(nullptr, r ? L"BetterControllers couldn't be installed. Close it if it is running and try again."
                           : L"BetterControllers is installed.\n\nIt is in Quick Settings and next to the clock. Ctrl+Alt+C opens its settings.",
                title, (r ? MB_ICONERROR : MB_ICONINFORMATION) | MB_SETFOREGROUND);
    return r;
}
void Menu(int x, int y) {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, 5, L"Settings");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (AutoStart() ? MF_CHECKED : 0), 1, L"Start with Windows");
    AppendMenuW(m, MF_STRING | (DockEnabled() ? MF_CHECKED : 0), 4, L"Show in Quick Settings");
    AppendMenuW(m, MF_STRING, 2, L"Bluetooth settings");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 3, L"Exit");
    SetForegroundWindow(g_wnd);
    int c = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, x, y, 0, g_wnd, nullptr);
    DestroyMenu(m);
    if (c == 5) OpenDefault();
    if (c == 1) SetAutoStart(!AutoStart());
    if (c == 2) ShellExecuteW(nullptr, L"open", L"ms-settings:bluetooth", nullptr, nullptr, SW_SHOWNORMAL);
    if (c == 4) SetDockEnabled(!DockEnabled());
    if (c == 3) DestroyWindow(g_wnd);
}

LRESULT CALLBACK Proc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    Use u(w == g_win.wnd && w ? g_win : g_fly);
    if (m == g_taskbarCreated && m) { AddOrUpdateTray(NIM_ADD); return 0; }
    switch (m) {
    case WM_PAINT: Paint(); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_TRAY:
        switch (LOWORD(lp)) {
        case NIN_SELECT: case NIN_KEYSELECT:
            // Clicking the icon while open first deactivates (and hides) the flyout; don't reopen it.
            if (g_slide.out) return 0; if (IsWindowVisible(w)) BeginSlide(false, Clock()); else if (GetTickCount64() - g_hiddenAt > 250) Show();
            return 0;
        case WM_CONTEXTMENU: Menu(GET_X_LPARAM(wp), GET_Y_LPARAM(wp)); return 0;
        }
        return 0;
    case WM_OPEN: case WM_HOTKEY: OpenDefault(); return 0;
    case WM_ACTIVATE: if (LOWORD(wp) == WA_INACTIVE && !g_docked && !g_slide.out && IsWindowVisible(w)) BeginSlide(false, Clock()); return 0;
    case WM_SLIDE: StepSlide(); return 0;
    case WM_MOUSEACTIVATE: if (g_docked) return MA_NOACTIVATE; break;   // keeps Quick Settings open
    case WM_DOCKPOS: {
        std::unique_ptr<RECT> r((RECT*)lp);
        // The cards slide while Quick Settings opens. Only move once two readings in a row agree,
        // otherwise the card would chase the animation.
        const bool settled = EqualRect(r.get(), &g_dockSeen) && GetTickCount64() - g_dockOpened > 300;
        g_dockSeen = *r;
        if (!settled || (EqualRect(r.get(), &g_dockCard) && g_docked)) return 0;
        const bool first = !g_dockCard.right;
        g_dockCard = *r;
        RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\Controllers", L"Dock", REG_BINARY, &g_dockCard, sizeof g_dockCard);
        if (g_docked) {                          // a card came or went: glide to the new place
            const double t = Clock();
            const POINT old = g_home;
            const int left = SlideOffset(t);
            Place(false);
            if (g_home.x == old.x && Animations() && !g_slide.in && !g_slide.out) { g_slide.glide = old.y + left - g_home.y; g_slide.glideStart = t; Place(false); RunSlide(true); }
        }
        else if (first && g_quick && IsWindowVisible(g_quick)) QuickOpened(Clock());
        return 0;
    }
    case WM_QUICK_GONE: QuickClosed(); ReleaseQuick(); FindQuick(); return 0;
    case WM_SNAPSHOT: {
        std::unique_ptr<Snapshot> s((Snapshot*)lp);
        if (!s) { Changed(); return 0; }         // only the driver state changed
        if (g_drag.moved) return 0;              // don't reshuffle rows under the pointer; the next refresh catches up
        g_snap = std::move(*s);
        size_t known;
        Arrange(g_snap.pads);
        static size_t saved = 0;                 // remember new pads so that player numbers survive a restart
        { std::lock_guard l(g_cfgLock); known = g_order.size(); }
        if (known != saved) { SaveOrder(); saved = known; }
        g_haveSnap = true;
        bool wireless = false;
        for (auto& p : g_snap.pads) { if (p.connected) wireless |= p.link != Link::Usb; else if (g_note.count(p.id) && !g_busy.count(p.id)) g_note.erase(p.id); }
        if (g_page == Page::Pair && !g_repaired.empty() && FindPad(g_repaired)) { g_padId = g_repaired; GoTo(Page::Pad); }     // back where it started
        if ((g_page == Page::Pad || SubPage(g_page)) && !FindPad(g_padId)) LeavePage();
        // Keep the tooltip's battery fresh, but only while there is a wireless pad to watch.
        if (wireless) SetTimer(w, TIMER_IDLE, 5 * 60 * 1000, nullptr); else KillTimer(w, TIMER_IDLE);
        AddOrUpdateTray(NIM_MODIFY);
        Changed();
        return 0;
    }
    case WM_FOUND: {
        std::unique_ptr<std::vector<Found>> f((std::vector<Found>*)lp);
        if (g_page == Page::Pair) {
            g_found = std::move(*f);
            if (!g_repair.id.empty() && !g_repairTried) for (auto& x : g_found) if (SameAddress(x.id, g_repair.id)) { g_repairTried = true; PairFound(x.id); break; }
            Changed();
        }
        return 0;
    }
    case WM_PAIRED: case WM_ACTION_DONE: {
        std::unique_ptr<std::pair<std::wstring, std::wstring>> r((std::pair<std::wstring, std::wstring>*)lp);
        g_busy.erase(r->first);
        if (!r->second.empty()) g_note[r->first] = r->second;
        else if (m == WM_PAIRED && g_page == Page::Pair) { if (!g_repair.id.empty() && SameAddress(r->first, g_repair.id)) { g_repaired = g_repair.id; g_found.clear(); } else LeavePage(); }
        DeviceEvent();
        Changed();
        return 0;
    }
    case WM_COMBO: ComboStep((int)wp, lp != 0); return 0;
    case WM_PADBUTTON: {
        std::unique_ptr<std::pair<std::wstring, int>> b((std::pair<std::wstring, int>*)lp);
        if (g_page != Page::Map || b->first != g_padId || !g_winActive) return 0;
        const int code = b->second & 0xFF;
        const bool down = b->second & 0x100;
        if (g_capture >= 0) ComboStep(COMBO_PAD + code, down);
        else if (down) { g_capture = code; Changed(); }                // pressing a button picks it
        return 0;
    }
    case WM_INPUT: if (g_wantInputs) OnRawInput((HRAWINPUT)lp); break;
    case WM_HID_CHANGED: InvalidateDeviceCache(); DeviceEvent(); return 0;
    case WM_DEVICECHANGE:
        if (lp && (wp == DBT_CUSTOMEVENT || wp == DBT_DEVICEQUERYREMOVE || wp == DBT_DEVICEREMOVECOMPLETE)) {
            auto* h = (DEV_BROADCAST_HANDLE*)lp;
            if (h->dbch_devicetype == DBT_DEVTYP_HANDLE && h->dbch_hdevnotify == g_radioNotify) {
                if (wp != DBT_CUSTOMEVENT) { CloseRadio(); DeviceEvent(); }
                else if (h->dbch_eventguid == GUID_BLUETOOTH_HCI_EVENT) DeviceEvent();
            }
        } else if (wp == DBT_DEVNODES_CHANGED) { OpenRadioEvents(); DeviceEvent(); }
        return TRUE;
    case WM_TIMER:
        if (wp == TIMER_SETTLE) { KillTimer(w, TIMER_SETTLE); QueueRefresh(false); }
        if (wp == TIMER_LIVE || wp == TIMER_IDLE) QueueRefresh(true);
        if (wp == TIMER_RESCAN && g_page == Page::Pair && g_found.empty()) Scan();
        if (wp == TIMER_FINDQUICK) FindQuick();
        if (wp == TIMER_CLOSING) WatchClosing();
        if (wp == TIMER_DOCK) { if (g_quick && IsWindowVisible(g_quick)) { AskDockPosition(); if (++g_dockTicks == 6) SetTimer(w, TIMER_DOCK, 400, nullptr); } else QuickClosed(); }
        return 0;
    case WM_LBUTTONDOWN: {
        if (V->window) EndRename(true);
        int h = HitTest(lp);
        if (g_hotCapture && (h < 0 || V->hits[h].act != Act::OptHotkey)) EndHotkey();
        if (h < 0) return 0;
        const Hit hit = V->hits[h];
        if (IsSlider(hit.act) || (hit.act == Act::OpenPad && !V->window)) {
            g_drag = {};
            g_drag.act = hit.act; g_drag.id = hit.id; g_drag.startY = DipY(lp); g_drag.r = hit.r;
            SetCapture(w);
            if (hit.act != Act::OpenPad) DragSlider(DipX(lp), false);
        }
        return 0;
    }
    case WM_MOUSEMOVE: {
        if (g_drag.act == Act::OpenPad) { DragRow(DipY(lp)); return 0; }
        if (g_drag.act != Act::None) { DragSlider(DipX(lp), false); return 0; }
        if (!V->tracking) { TRACKMOUSEEVENT t{ sizeof t, TME_LEAVE, w }; V->tracking = TrackMouseEvent(&t); }
        int h = HitTest(lp);
        if (h != V->hover) { V->hover = h; Repaint(); }
        return 0;
    }
    case WM_MOUSELEAVE: V->tracking = false; if (V->hover != -1) { V->hover = -1; Repaint(); } return 0;
    case WM_CAPTURECHANGED: if (g_drag.act != Act::None) { g_drag = {}; Changed(); } return 0;
    case WM_LBUTTONUP: {
        const auto drag = g_drag;
        if (IsSlider(drag.act)) DragSlider(DipX(lp), true);
        g_drag = {};
        if (drag.act != Act::None) ReleaseCapture();
        if (drag.moved) { SaveOrder(); QueueRefresh(false); Changed(); return 0; }
        if (IsSlider(drag.act)) { Changed(); return 0; }
        int h = HitTest(lp);
        if (h >= 0) { Hit hit = V->hits[h]; Do(hit); }
        else if (g_confirmRemove || g_confirmRepair || g_capture >= 0) { g_confirmRemove = g_confirmRepair = g_swap = false; g_capture = -1; Changed(); }
        return 0;
    }
    case WM_KEYDOWN: case WM_SYSKEYDOWN:
        if (V->window && HotkeyDown(wp)) return 0;
        if (g_capture >= 0) { ComboStep((int)wp, true); return 0; }             // only when the keyboard hook was refused
        if (m == WM_SYSKEYDOWN && wp != VK_UP && wp != VK_DOWN) break;
        if (wp == VK_ESCAPE) { if (!V->window) Hide(); else if (SubPage(g_page)) { GoTo(Page::Pad); Changed(); } }
        else if (m == WM_SYSKEYDOWN && V->focus >= 0 && V->focus < (int)V->hits.size() && V->hits[V->focus].act == Act::OpenPad) {
            std::wstring id = V->hits[V->focus].id;                                   // Alt+Up/Down reorders
            if (MovePad(id, wp == VK_UP ? -1 : 1)) {
                SaveOrder(); QueueRefresh(false); V->dirty = true; RenderFrame();
                for (int i = 0; i < (int)V->hits.size(); i++) if (V->hits[i].act == Act::OpenPad && V->hits[i].id == id) V->focus = i;
                Changed();
            }
        }
        else if ((wp == VK_LEFT || wp == VK_RIGHT) && V->focus >= 0 && V->focus < (int)V->hits.size() && IsSlider(V->hits[V->focus].act)) {
            const int d = wp == VK_LEFT ? -5 : 5;
            Edit([&, a = V->hits[V->focus].act](PadConfig& c) {
                auto add = [&](int& v, int by, int lo, int hi) { v = std::clamp(v + by, lo, hi); };
                if (a == Act::Hue) add(c.hue, d, 0, 360); else if (a == Act::Bright) add(c.bright, d, 0, 100); else if (a == Act::Vib) add(c.haptics.strength, d, 0, 100);
                else if (a == Act::TrigPower) add(c.haptics.power, d / 5, 1, 8); else if (a == Act::GyroSpeed) add(c.extra.gyroSpeed, d, 1, 100); else if (a == Act::Dead) add(c.extra.dead, d / 5, 0, 40);
            });
            Repaint();
        }
        else if ((wp == VK_TAB || wp == VK_DOWN || wp == VK_UP) && !V->hits.empty()) {
            int n = (int)V->hits.size(), step = wp == VK_UP || (wp == VK_TAB && GetKeyState(VK_SHIFT) < 0) ? -1 : 1;
            V->focus = V->focus < 0 ? (step > 0 ? 0 : n - 1) : (V->focus + step + n) % n;
            V->focusVisible = true;
            if (const auto& f = V->hits[V->focus].r; V->window && f.left > SIDE) {              // keep it in view
                if (f.top < 8) V->scroll += f.top - 8; else if (f.bottom > V->ch - 8) V->scroll += f.bottom - V->ch + 8;
            }
            Repaint();
        } else if ((wp == VK_RETURN || wp == VK_SPACE) && V->focus >= 0 && V->focus < (int)V->hits.size()) { Hit hit = V->hits[V->focus]; Do(hit); }
        return 0;
    case WM_KEYUP: case WM_SYSKEYUP:             // Ctrl, Shift or Alt pressed on its own
        if (g_capture >= 0) { ComboStep((int)wp, false); return 0; }
        break;
    case WM_SETTINGCHANGE:
        if (lp && !wcscmp((const wchar_t*)lp, L"ImmersiveColorSet")) { bool was = g_theme.dark; LoadTheme(); if (was != g_theme.dark) RebuildTrayIcon(NIM_MODIFY); Changed(); }
        return 0;
    case WM_DPICHANGED: V->dpi = HIWORD(wp); return 0;
    case WM_DESTROY: {
        NOTIFYICONDATAW n{ sizeof n };
        n.hWnd = w; n.uID = 1;
        Shell_NotifyIconW(NIM_DELETE, &n);
        ReleaseQuick();
        CloseRadio();
        PostQuitMessage(0);
        return 0;
    }
    }
    return DefWindowProcW(w, m, wp, lp);
}

// The settings window shares drawing and input with the flyout; everything else is only for the flyout.
LRESULT CALLBACK WinProc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    if (w != g_win.wnd) return DefWindowProcW(w, m, wp, lp);        // still being created
    switch (m) {
    case WM_PAINT: case WM_ERASEBKGND: case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_MOUSEMOVE: case WM_MOUSELEAVE: case WM_CAPTURECHANGED:
    case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP: case WM_INPUT:
        return Proc(w, m, wp, lp);
    case WM_CLOSE: CloseWindowView(); return 0;
    case WM_ACTIVATE: g_winActive = LOWORD(wp) != WA_INACTIVE; if (!g_winActive) EndHotkey(); SyncCapture(); break;
    case WM_CTLCOLOREDIT: {
        auto rgb = [](D2D1_COLOR_F c) { return RGB((int)(c.r * 255 + .5f), (int)(c.g * 255 + .5f), (int)(c.b * 255 + .5f)); };
        static HBRUSH back = nullptr;
        if (back) DeleteObject(back);
        SetTextColor((HDC)wp, rgb(g_theme.text));
        SetBkColor((HDC)wp, rgb(g_theme.card));
        return (LRESULT)(back = CreateSolidBrush(rgb(g_theme.card)));
    }
    case WM_SIZE: g_win.dirty = true; InvalidateRect(w, nullptr, FALSE); return 0;
    case WM_MOUSEWHEEL: { EndRename(true); Use u(g_win); V->scroll -= GET_WHEEL_DELTA_WPARAM(wp) / 120.f * 60; V->hover = -1; Repaint(); return 0; }
    case WM_GETMINMAXINFO: ((MINMAXINFO*)lp)->ptMinTrackSize = { MulDiv(680, g_win.dpi, 96), MulDiv(420, g_win.dpi, 96) }; return 0;
    case WM_DPICHANGED: {
        const RECT& r = *(RECT*)lp;
        g_win.dpi = HIWORD(wp);
        g_win.dirty = true;
        SetWindowPos(w, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    }
    return DefWindowProcW(w, m, wp, lp);
}

#ifdef TESTING
#include "testing.inl"
#endif

} // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR cmd, int) {
#ifndef TESTING
    if (wcsstr(cmd, L"--install")) return Install();
    if (wcsstr(cmd, L"--uninstall")) return Uninstall();
    // The downloaded installer is this same program under a name ending in Setup.
    if (const std::wstring self = ExePath(); !*cmd && self.size() > 9 && !_wcsicmp(self.c_str() + self.size() - 9, L"Setup.exe")) return Setup();
    HANDLE once = CreateMutexW(nullptr, TRUE, L"Local\\ControllersFlyout");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {     // already running: just open it
        if (HWND other = FindWindowW(kClass, nullptr)) {
            DWORD pid;
            GetWindowThreadProcessId(other, &pid);
            AllowSetForegroundWindow(pid);
            PostMessageW(other, WM_OPEN, 0, 0);
        }
        return 0;
    }
#endif
    WNDCLASSW wc{};
    wc.lpfnWndProc = Proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.lpszClassName = kClass;
    RegisterClassW(&wc);
    if (!InitGraphics()) { MessageBoxW(nullptr, L"Couldn't start Direct2D.", L"BetterControllers", MB_ICONERROR); return 1; }
    g_wnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_LAYERED, kClass, L"BetterControllers", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, inst, nullptr);
    if (!g_wnd) return 1;
    g_fly.wnd = g_wnd;
    SlideAlpha(0);
    V->dpi = GetDpiForWindow(g_wnd);
    BOOL off = TRUE;
    DwmSetWindowAttribute(g_wnd, DWMWA_TRANSITIONS_FORCEDISABLED, &off, sizeof off);
    DWM_WINDOW_CORNER_PREFERENCE round = DWMWCP_ROUND;
    DwmSetWindowAttribute(g_wnd, DWMWA_WINDOW_CORNER_PREFERENCE, &round, sizeof round);
    LoadTheme();
#ifdef TESTING
    return RunTests(cmd);
#else
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    RebuildTrayIcon(NIM_ADD);
    LoadOrder();
    LoadPlayers();
    g_virtualOn = RegDword(L"Software\\Controllers", L"VirtualPads", 1) != 0;
    DWORD dockSize = sizeof g_dockCard;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Controllers", L"Dock", RRF_RT_REG_BINARY, nullptr, &g_dockCard, &dockSize) || dockSize != sizeof g_dockCard) g_dockCard = {};
    g_hotkey = RegDword(L"Software\\Controllers", L"Hotkey", g_hotkey);
    ApplyHotkey();
    OnPadEvents([](const std::wstring&) { QueueRefresh(true); },
                [](const std::wstring& id) { QueueJob([id] { for (auto& p : TakeSnapshot().pads) if (p.id == id && p.connected && p.link != Link::Usb) DisconnectPad(p); }); });
    OnPadButton([](const std::wstring& id, int b, bool down) { Post(WM_PADBUTTON, new std::pair<std::wstring, int>(id, b | (down ? 0x100 : 0))); });
    std::thread worker(WorkerMain), dock(DockMain), slider(SlideMain);
    FindQuick();
    OpenRadioEvents();
    CM_NOTIFY_FILTER nf{ sizeof nf };
    nf.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE;
    HidD_GetHidGuid(&nf.u.DeviceInterface.ClassGuid);
    CM_Register_Notification(&nf, nullptr, OnHidChange, &g_hidNotify);
    QueueRefresh(true);
    RenderFrame();
    if (!wcsstr(cmd, L"--hidden")) OpenDefault();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }

    if (g_hidNotify) CM_Unregister_Notification(g_hidNotify);
    { std::lock_guard l(g_jobLock); g_quit = true; }
    g_jobCv.notify_one();
    worker.join();
    { std::lock_guard l(g_slideLock); g_slideQuit = true; }
    g_slideCv.notify_one();
    slider.join();
    { std::lock_guard l(g_dockLock); g_dockQuit = true; }
    g_dockCv.notify_one();
    dock.join();
    ReleaseMutex(once);
    ExitProcess(0);                                   // a pairing thread may still be waiting on a device
#endif
}
