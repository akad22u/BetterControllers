#include "engine.h"
#include <hidsdi.h>
#include <xinput.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <memory>
#include <mutex>
#include <thread>

const wchar_t* const kButtonNames[B_COUNT] = {
    L"Cross", L"Circle", L"Square", L"Triangle", L"L1", L"R1", L"L2", L"R2", L"L3", L"R3",
    L"Create", L"Options", L"Up", L"Down", L"Left", L"Right", L"Touchpad", L"PS", L"Mute"
};

namespace {
// Windows maps the arrow and navigation keys to their number pad twins, so mark those as extended.
UINT ScanCode(WORD vk) {
    UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX);
    switch (vk) {
    case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN: case VK_PRIOR: case VK_NEXT: case VK_HOME: case VK_END:
    case VK_INSERT: case VK_DELETE: case VK_DIVIDE: case VK_APPS: sc = (sc & 0xFF) | 0xE000;
    }
    return sc;
}
const std::wstring kKey = L"Software\\Controllers\\Pads\\";

std::wstring SafeKey(std::wstring id) { std::replace(id.begin(), id.end(), L'\\', L'#'); return kKey + id; }

struct Model { bool sony = false, ds4 = false; };
Model ModelOf(const Pad& p) {
    std::wstring u = p.hidPath;
    CharUpperBuffW(u.data(), (DWORD)u.size());
    if (u.find(L"054C") == std::wstring::npos) return {};
    return { true, u.find(L"05C4") != std::wstring::npos || u.find(L"09CC") != std::wstring::npos };
}

uint32_t Crc32(const uint8_t* p, size_t n, uint32_t crc) {
    for (size_t i = 0; i < n; i++) {
        crc ^= p[i];
        for (int k = 0; k < 8; k++) crc = crc >> 1 ^ (0xEDB88320u & (0u - (crc & 1)));
    }
    return crc;
}

void Seal(std::vector<uint8_t>& r) {             // Bluetooth reports end in a checksum
    const uint8_t seed = 0xA2;
    uint32_t crc = ~Crc32(r.data(), 74, Crc32(&seed, 1, 0xFFFFFFFFu));
    for (int i = 0; i < 4; i++) r[74 + i] = (uint8_t)(crc >> 8 * i);
}

HANDLE OpenPad(const Pad& p, DWORD access) {
    return CreateFileW(p.hidPath.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
}
HIDP_CAPS CapsOf(HANDLE h) {
    HIDP_CAPS c{};
    PHIDP_PREPARSED_DATA pp;
    if (HidD_GetPreparsedData(h, &pp)) { HidP_GetCaps(pp, &c); HidD_FreePreparsedData(pp); }
    return c;
}
bool WriteReport(HANDLE h, std::vector<uint8_t> r, size_t reportLength) {
    r.resize(std::max(r.size(), reportLength));      // Windows wants the full declared length
    OVERLAPPED o{};
    o.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    DWORD got = 0;
    bool ok = WriteFile(h, r.data(), (DWORD)r.size(), nullptr, &o) || GetLastError() == ERROR_IO_PENDING;
    if (ok) {
        if (WaitForSingleObject(o.hEvent, 500) != WAIT_OBJECT_0) CancelIoEx(h, &o);
        ok = GetOverlappedResult(h, &o, &got, TRUE);
    }
    CloseHandle(o.hEvent);
    return ok;
}

// ---- mapping output ----
void AddKey(std::vector<INPUT>& out, WORD vk, bool up) {
    INPUT i{};
    if (vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_MBUTTON) {
        i.type = INPUT_MOUSE;
        i.mi.dwFlags = vk == VK_LBUTTON ? (up ? MOUSEEVENTF_LEFTUP : MOUSEEVENTF_LEFTDOWN)
                     : vk == VK_RBUTTON ? (up ? MOUSEEVENTF_RIGHTUP : MOUSEEVENTF_RIGHTDOWN)
                                        : (up ? MOUSEEVENTF_MIDDLEUP : MOUSEEVENTF_MIDDLEDOWN);
    } else {
        i.type = INPUT_KEYBOARD;
        UINT sc = ScanCode(vk);
        i.ki.wVk = vk;
        i.ki.wScan = (WORD)(sc & 0xFF);
        i.ki.dwFlags = (up ? KEYEVENTF_KEYUP : 0) | ((sc & 0xFF00) ? KEYEVENTF_EXTENDEDKEY : 0);
        if (sc) i.ki.dwFlags |= KEYEVENTF_SCANCODE;  // games read scan codes
    }
    out.push_back(i);
}
// Sends button changes that are mapped to keys.
void FireChanges(uint32_t now, uint32_t held, const std::array<uint32_t, B_COUNT>& map) {
    for (int b = 0; b < B_COUNT; b++)
        if (((now ^ held) >> b & 1) && map[b] && !PadsOf(map[b])) Fire(map[b], now >> b & 1);
}
std::function<void(const std::wstring&)> g_onPower, g_onIdle;
std::function<void(const std::wstring&, int, bool)> g_onButton;
std::atomic<bool> g_learn = false;
struct Reader {
    std::array<uint32_t, B_COUNT> map;
    std::wstring padId;
    Extras extra;                                // guarded by lock
    ULONGLONG lastInput = GetTickCount64();
    int16_t lastSticks[4] = {};
    uint32_t lastButtons = 0;
    bool idleSent = false;
    // Touchpad and gyro
    Touch finger;
    float mouseX = 0, mouseY = 0;
    WORD padClick = 0;
    uint32_t seen = 0;
    bool any = false;
    // fired = the buttons whose mapped keys are down right now
    void Buttons(uint32_t now, uint32_t& fired) {
        const bool learn = g_learn;
        if (any && learn && g_onButton) for (int b = 0; b < B_COUNT; b++) if ((now ^ seen) >> b & 1) g_onButton(padId, b, now >> b & 1);
        seen = now; any = true;
        const uint32_t want = learn ? 0 : now;
        if (want != fired) FireChanges(want, fired, map);
        fired = want;
    }
    int power = -1;
    std::atomic<int> slot = -1;                  // changes live when players are reordered
    std::array<int16_t, 4> center{};
    std::atomic<uint64_t> sticks = 0;            // latest raw position, four int16
    std::mutex lock;                             // held while reporting, so nothing lands in a slot after leaving it
    bool xbox = false;
    void Move(int newSlot, const std::array<int16_t, 4>& c, const Extras& x) { std::lock_guard l(lock); slot = newSlot; center = c; extra = x; }
    void Motions(PadState& s, const Motion& m, const Extras& x);
    void MoveMouse(float dx, float dy);
    void Click(WORD vk) { if (padClick == vk) return; if (padClick) Fire(padClick, false); if (vk) Fire(vk, true); padClick = vk; }
    void Report(PadState s) {
        const int16_t raw[4] = { s.lx, s.ly, s.rx, s.ry };
        uint64_t packed;
        memcpy(&packed, raw, sizeof packed);
        sticks = packed;
        bool moved = s.buttons != lastButtons;
        for (int i = 0; i < 4; i++) moved |= std::abs(raw[i] - lastSticks[i]) > 4000;
        const ULONGLONG now = GetTickCount64();
        if (moved) { lastInput = now; lastButtons = s.buttons; memcpy(lastSticks, raw, sizeof raw); idleSent = false; }
        std::lock_guard l(lock);
        if (extra.idle && !idleSent && now - lastInput > extra.idle * 60000ull) { idleSent = true; if (g_onIdle) g_onIdle(padId); }
        Recenter(s, center);
        ApplyDeadZone(s, extra.dead);
        SubmitVirtual(slot, g_learn ? XReport{} : MapToReport(s, map));
    }
    HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::atomic<bool> ended = false;
    std::thread thread;
    ~Reader() { SetEvent(stop); if (thread.joinable()) thread.join(); CloseHandle(stop); }

    void Run(Pad p) { if (xbox) RunXbox(); else RunSony(p); ended = true; }
    void RunXbox();
    void RunSony(Pad p) {
        const Model m = ModelOf(p);
        const bool bt = p.link != Link::Usb;
        const uint8_t id = !bt ? 0x01 : m.ds4 ? 0x11 : 0x31;
        const size_t at = !bt ? 1 : m.ds4 ? 3 : 2;
        HANDLE h = OpenPad(p, GENERIC_READ);
        if (h == INVALID_HANDLE_VALUE) return;
        HIDP_CAPS caps = CapsOf(h);
        std::vector<uint8_t> buf(std::max<size_t>(caps.InputReportByteLength, 64));
        if (bt && caps.FeatureReportByteLength) {    // ask for full reports
            std::vector<uint8_t> f(caps.FeatureReportByteLength);
            f[0] = 0x05;
            HidD_GetFeature(h, f.data(), (ULONG)f.size());
        }
        uint32_t held = 0;
        OVERLAPPED o{};
        o.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE waits[2] = { stop, o.hEvent };
        for (;;) {
            DWORD got = 0;
            ResetEvent(o.hEvent);
            if (!ReadFile(h, buf.data(), (DWORD)buf.size(), nullptr, &o) && GetLastError() != ERROR_IO_PENDING) break;
            bool stopping = WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_OBJECT_0;
            if (stopping) CancelIoEx(h, &o);
            bool ok = GetOverlappedResult(h, &o, &got, TRUE);
            if (stopping || !ok) break;
            if (got < at + 11 || buf[0] != id) continue;
            const uint8_t* c = buf.data() + at;
            PadState now = DecodeState(c, m.ds4);
            if (const size_t pw = m.ds4 ? 29 : 52; got > at + pw + 1) {
                const int status = c[pw];
                if (power >= 0 && status != power && g_onPower) g_onPower(padId);
                power = status;
            }
            if (got >= at + 42) {
                Extras x;
                { std::lock_guard l(lock); x = extra; }
                Motions(now, DecodeMotion(c, m.ds4), x);
            }
            Buttons(now.buttons, held);
            Report(now);
        }
        FireChanges(0, held, map);               // never leave a key stuck
        Click(0);
        SubmitVirtual(slot, {});
        CloseHandle(o.hEvent);
        CloseHandle(h);
    }
};
std::map<std::wstring, std::unique_ptr<Reader>> g_readers;
std::atomic<uint8_t> g_seq = 0;
} // namespace

std::vector<WORD> KeysOf(uint32_t m) {
    std::vector<WORD> k;
    if (!m || PadsOf(m)) return k;
    const bool combo = m & MAP_KEYS;
    const uint32_t mods = combo ? m >> 24 & 15 : (m & MAP_CTRL ? 1 : 0) | (m & MAP_SHIFT ? 2 : 0) | (m & MAP_ALT ? 4 : 0);
    const WORD vk[] = { VK_CONTROL, VK_SHIFT, VK_MENU, VK_LWIN };
    for (int i = 0; i < 4; i++) if (mods >> i & 1) k.push_back(vk[i]);
    if (!combo) k.push_back((WORD)(m & 0xFFFF));
    else for (int i = 0; i < 3; i++) if (const WORD v = m >> 8 * i & 0xFF) k.push_back(v);
    return k;
}
void OnPadButton(std::function<void(const std::wstring&, int, bool)> f) { g_onButton = std::move(f); }
void LearnButtons(bool on) { g_learn = on; }

void Fire(uint32_t m, bool down) {
    std::vector<INPUT> in;
    std::vector<WORD> keys = KeysOf(m);
    if (!down) std::reverse(keys.begin(), keys.end());
    for (WORD vk : keys) AddKey(in, vk, !down);
    SendInput((UINT)in.size(), in.data(), sizeof(INPUT));
}

// ---- Xbox controllers, read through XInput ----
namespace {
constexpr uint16_t kXbox[B_COUNT] = { X_A, X_B, X_X, X_Y, X_LB, X_RB, 0, 0, X_LS, X_RS, X_VIEW, X_MENU, X_UP, X_DOWN, X_LEFT, X_RIGHT, 0, X_GUIDE, 0 };
std::mutex g_xboxLock;
int g_xboxOwner[4] = { -1, -1, -1, -1 };         // XInput index -> slot that reads it

void Reader::RunXbox() {
    using GetEx = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
    auto get = (GetEx)GetProcAddress(LoadLibraryExW(L"xinput1_4.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32), (LPCSTR)100);     // like XInputGetState, plus the Xbox button
    if (!get) get = XInputGetState;
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    HANDLE waits[2] = { stop, timer };
    int index = -1;
    uint32_t held = 0;
    auto wait = [&](int ms) { LARGE_INTEGER due; due.QuadPart = -10000LL * ms; SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE); return WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0; };
    auto release = [&] { std::lock_guard l(g_xboxLock); if (index >= 0) g_xboxOwner[index] = -1; index = -1; };
    XINPUT_STATE st{};
    do {
        // The first real controller nobody reads yet. Ours are checked after a candidate answers, because
        // VirtualIndex waits for a plug in progress; and never while holding g_xboxLock, which vibration needs.
        for (int i = 0; i < 4 && index < 0; i++) {
            if (get(i, &st) != ERROR_SUCCESS) continue;
            bool ours = false;
            for (int k = 0, n = VirtualCount(); k < n; k++) { const int v = VirtualIndex(k); ours |= v == i || v < 0; }
            if (ours) continue;
            std::lock_guard l(g_xboxLock);
            if (g_xboxOwner[i] < 0) { index = i; g_xboxOwner[i] = std::max(0, slot.load()); }
        }
        if (index < 0) { if (!wait(500)) break; continue; }
        if (get(index, &st) != ERROR_SUCCESS) { FireChanges(0, held, map); held = 0; SubmitVirtual(slot, {}); release(); continue; }
        { std::lock_guard l(g_xboxLock); g_xboxOwner[index] = std::max(0, slot.load()); }
        PadState now;
        for (int b = 0; b < B_COUNT; b++) if (kXbox[b] & st.Gamepad.wButtons) now.buttons |= 1u << b;
        if (st.Gamepad.bLeftTrigger > 30) now.buttons |= 1u << B_L2;
        if (st.Gamepad.bRightTrigger > 30) now.buttons |= 1u << B_R2;
        now.lt = st.Gamepad.bLeftTrigger; now.rt = st.Gamepad.bRightTrigger;
        now.lx = st.Gamepad.sThumbLX; now.ly = st.Gamepad.sThumbLY; now.rx = st.Gamepad.sThumbRX; now.ry = st.Gamepad.sThumbRY;
        Buttons(now.buttons, held);
        Report(now);
        if (!wait(4)) break;
    } while (WaitForSingleObject(stop, 0) != WAIT_OBJECT_0);
    FireChanges(0, held, map);
    SubmitVirtual(slot, {});
    release();
    CloseHandle(timer);
}

// ---- vibration, from the game back to the real controller ----
struct Target { Pad pad; Haptics h; bool set = false, xbox = false, on = false; };
std::mutex g_targetLock;
Target g_targets[4];
std::atomic<int> g_vibrations = 0;

std::vector<uint8_t> BuildTriggerReport(bool bt, const uint8_t* left, const uint8_t* right, uint8_t seq) {
    std::vector<uint8_t> r(bt ? 78 : 63);
    r[0] = bt ? 0x31 : 0x02;
    if (bt) { r[1] = (uint8_t)(seq << 4); r[2] = 0x10; }
    uint8_t* p = r.data() + (bt ? 3 : 1);
    p[0] = 0x0C;                                 // both trigger effects are valid, nothing else changes
    memcpy(p + 10, right, 11);
    memcpy(p + 21, left, 11);
    if (bt) Seal(r);
    return r;
}
void Vibrate(int slot, const Target& t, uint8_t large, uint8_t small_) {
    auto scale = [&](uint8_t v) { return (uint8_t)std::min(255, v * t.h.strength / 100); };
    large = scale(large); small_ = scale(small_);
    if (t.xbox) {
        int index = -1;
        { std::lock_guard l(g_xboxLock); for (int i = 0; i < 4; i++) if (g_xboxOwner[i] == slot) index = i; }
        XINPUT_VIBRATION v{ (WORD)(large * 257), (WORD)(small_ * 257) };
        if (index >= 0) XInputSetState(index, &v);
        return;
    }
    const Model m = ModelOf(t.pad);
    HANDLE h = OpenPad(t.pad, GENERIC_READ | GENERIC_WRITE);
    if (h == INVALID_HANDLE_VALUE) return;
    if (WriteReport(h, BuildRumbleReport(m.ds4, t.pad.link != Link::Usb, large, small_, g_seq++ & 15, t.h.accurate), CapsOf(h).OutputReportByteLength)) g_vibrations++;
    if (t.h.triggers && !m.ds4) {                // big motor on the left trigger, small one on the right, like the pad itself
        uint8_t l[11], rt[11];
        TriggerEffect(l, large ? 3 : t.h.trigger[0], large ? 1 + large / 37 : t.h.power);
        TriggerEffect(rt, small_ ? 3 : t.h.trigger[1], small_ ? 1 + small_ / 37 : t.h.power);
        WriteReport(h, BuildTriggerReport(t.pad.link != Link::Usb, l, rt, g_seq++ & 15), CapsOf(h).OutputReportByteLength);
    }
    CloseHandle(h);
}
void OnRumble(int slot, uint8_t large, uint8_t small_) {
    Target t;
    { std::lock_guard l(g_targetLock); g_targets[slot].on = large || small_; t = g_targets[slot]; }
    if (t.set) Vibrate(slot, t, large, small_);
}
void SetTarget(int slot, const Pad* p, bool xbox, const Haptics& h = {}) {
    Target old;
    {
        std::lock_guard l(g_targetLock);
        Target& t = g_targets[slot];
        t.h = h;
        if (p ? t.set && t.pad.id == p->id && t.pad.hidPath == p->hidPath : !t.set) return;
        old = t;
        t = {};
        if (p) { t.pad = *p; t.h = h; t.set = true; t.xbox = xbox; }
    }
    if (old.set && old.on) Vibrate(slot, old, 0, 0);        // don't leave it buzzing
}
} // namespace

// ---- touchpad and motion ----
void Reader::MoveMouse(float dx, float dy) {
    mouseX += dx; mouseY += dy;
    const long x = (long)mouseX, y = (long)mouseY;
    if (!x && !y) return;
    mouseX -= x; mouseY -= y;
    INPUT i{};
    i.type = INPUT_MOUSE;
    i.mi.dx = x; i.mi.dy = y;
    i.mi.dwFlags = MOUSEEVENTF_MOVE;
    SendInput(1, &i, sizeof i);
}
void Reader::Motions(PadState& s, const Motion& m, const Extras& x) {
    if (x.touchMouse) {
        const Touch& t = m.touch[0];
        if (t.down && finger.down && t.id == finger.id) MoveMouse((t.x - finger.x) * .8f, (t.y - finger.y) * .8f);
        finger = t;
        const bool pressed = s.buttons >> B_TOUCHPAD & 1;
        if (!map[B_TOUCHPAD]) Click(!pressed ? 0 : padClick ? padClick : m.touch[1].down ? VK_RBUTTON : VK_LBUTTON);   // two fingers = right click
    } else { finger = {}; Click(0); }
    if (x.gyro && (!x.gyroAim || s.lt > 40)) {
        auto still = [](int v) { return std::abs(v) < 24 ? 0.f : (float)v; };                  // about 1.5 degrees a second
        const float yaw = -still(m.yaw), pitch = -still(m.pitch), k = x.gyroSpeed / 50.f;
        if (x.gyro == 1) MoveMouse(yaw * k * .006f, pitch * k * .006f);
        else {
            auto add = [&](int16_t& a, float v) { a = (int16_t)std::clamp(a + v, -32767.f, 32767.f); };
            add(s.rx, yaw * k * 9);
            add(s.ry, -pitch * k * 9);
        }
    }
}
void OnPadEvents(std::function<void(const std::wstring&)> power, std::function<void(const std::wstring&)> idle) { g_onPower = std::move(power); g_onIdle = std::move(idle); }

Motion DecodeMotion(const uint8_t* c, bool ds4) {
    Motion m;
    const uint8_t* g = c + (ds4 ? 12 : 15);
    auto i16 = [](const uint8_t* p) { return (int16_t)(p[0] | p[1] << 8); };
    m.pitch = i16(g); m.yaw = i16(g + 2); m.roll = i16(g + 4);
    const uint8_t* t = c + (ds4 ? 34 : 32);
    for (int i = 0; i < 2; i++, t += 4) m.touch[i] = { !(t[0] & 0x80), (uint8_t)(t[0] & 0x7F), t[1] | (t[2] & 0x0F) << 8, t[2] >> 4 | t[3] << 4 };
    return m;
}
void ApplyDeadZone(PadState& s, int percent) {
    if (percent <= 0) return;
    const float dead = percent / 100.f;
    auto stick = [&](int16_t& x, int16_t& y) {
        const float fx = x / 32767.f, fy = y / 32767.f, len = std::hypot(fx, fy);
        const float k = len <= dead ? 0 : std::min(1.f, (len - dead) / (1 - dead)) / len;
        x = (int16_t)std::clamp(fx * k * 32767, -32767.f, 32767.f);
        y = (int16_t)std::clamp(fy * k * 32767, -32767.f, 32767.f);
    };
    stick(s.lx, s.ly);
    stick(s.rx, s.ry);
}

// ---- adaptive triggers ---- (effect formats as documented by Nielk1's TriggerEffectGenerator)
void TriggerEffect(uint8_t* o, int mode, int power) {
    memset(o, 0, 11);
    power = std::clamp(power, 1, 8);
    auto zones = [&](int from) {                 // every tenth of the travel from here on, 3 bits of strength each
        uint32_t active = 0, force = 0;
        for (int z = from; z < 10; z++) { active |= 1u << z; force |= (uint32_t)(power - 1) << 3 * z; }
        o[1] = (uint8_t)active; o[2] = (uint8_t)(active >> 8);
        for (int i = 0; i < 4; i++) o[3 + i] = (uint8_t)(force >> 8 * i);
    };
    if (mode == 1) { o[0] = 0x21; zones(2); }
    else if (mode == 2) { o[0] = 0x25; o[1] = 1 << 3 | 1 << 5; o[3] = (uint8_t)(power - 1); }        // gives way between 30 and 50 %
    else if (mode == 3) { o[0] = 0x26; zones(1); o[9] = 30; }                                          // 30 Hz
    else o[0] = 0x05;
}
bool SendTriggers(const Pad& p, const Haptics& cfg) {
    const Model m = ModelOf(p);
    if (!m.sony || m.ds4) return false;
    HANDLE h = OpenPad(p, GENERIC_READ | GENERIC_WRITE);
    if (h == INVALID_HANDLE_VALUE) return false;
    uint8_t l[11], r[11];
    TriggerEffect(l, cfg.trigger[0], cfg.power);
    TriggerEffect(r, cfg.trigger[1], cfg.power);
    bool ok = WriteReport(h, BuildTriggerReport(p.link != Link::Usb, l, r, g_seq++ & 15), CapsOf(h).OutputReportByteLength);
    CloseHandle(h);
    return ok;
}
bool TestVibration(const Pad& p, const Haptics& h) {
    Target t;
    int slot = -1;
    { std::lock_guard l(g_targetLock); for (int i = 0; i < 4; i++) if (g_targets[i].set && g_targets[i].pad.id == p.id) { slot = i; t = g_targets[i]; } }
    if (slot < 0) { if (p.hidPath.empty()) return false; t.pad = p; }
    t.h = h;
    Vibrate(slot, t, 255, 0); Sleep(250);
    Vibrate(slot, t, 0, 255); Sleep(250);
    Vibrate(slot, t, 0, 0);
    return true;
}

// ---- rainbow light bar ----
namespace {
struct Rainbow {
    std::mutex lock;
    std::vector<Animated> pads;
    HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread thread;
} g_rainbow;
}
void SyncRainbow(const std::vector<Animated>& pads) {
    { std::lock_guard l(g_rainbow.lock); g_rainbow.pads = pads; }
    if (!pads.empty() && !g_rainbow.thread.joinable()) {
        ResetEvent(g_rainbow.stop);
        g_rainbow.thread = std::thread([] {
            while (WaitForSingleObject(g_rainbow.stop, 66) != WAIT_OBJECT_0) {
                std::vector<Animated> v;
                { std::lock_guard l(g_rainbow.lock); v = g_rainbow.pads; }
                const int hue = (int)(GetTickCount64() / 20 % 360);                             // once round in 7 seconds
                for (auto& a : v) SendLights(a.pad, true, HueColor(hue, a.bright), a.player, false);
            }
        });
    } else if (pads.empty() && g_rainbow.thread.joinable()) {
        SetEvent(g_rainbow.stop);
        g_rainbow.thread.join();
    }
}

int VibrationsSent() { return g_vibrations; }

PadState DecodeState(const uint8_t* c, bool ds4) {
    auto axis = [](uint8_t v, bool flip) { int x = v >= 128 ? (v - 128) * 32767 / 127 : (v - 128) * 256; return (int16_t)std::clamp(flip ? -x : x, -32768, 32767); };
    return { DecodeButtons(c, ds4), c[ds4 ? 7 : 4], c[ds4 ? 8 : 5], axis(c[0], false), axis(c[1], true), axis(c[2], false), axis(c[3], true) };
}

// Moves the resting position back to the middle while keeping the full range, with a small dead zone because
// a drifting stick never rests in exactly the same place twice.
void Recenter(PadState& s, const std::array<int16_t, 4>& c) {
    auto stick = [](int16_t& x, int16_t& y, int cx, int cy) {
        if (!cx && !cy) return;
        auto axis = [](int v, int mid) { v -= mid; return v > 0 ? v / float(32767 - mid) : v / float(32768 + mid); };
        float fx = axis(x, cx), fy = axis(y, cy);
        const float len = std::hypot(fx, fy), dead = 0.15f;
        const float k = len <= dead ? 0 : std::min(1.f, (len - dead) / (1 - dead)) / len;
        x = (int16_t)std::clamp(fx * k * 32767, -32767.f, 32767.f);
        y = (int16_t)std::clamp(fy * k * 32767, -32767.f, 32767.f);
    };
    stick(s.lx, s.ly, c[0], c[1]);
    stick(s.rx, s.ry, c[2], c[3]);
}

XReport MapToReport(const PadState& s, const std::array<uint32_t, B_COUNT>& map) {
    XReport r;
    r.lx = s.lx; r.ly = s.ly; r.rx = s.rx; r.ry = s.ry;
    for (int b = 0; b < B_COUNT; b++) {
        const uint32_t m = map[b];
        if (m && !PadsOf(m)) continue;           // this one types a key instead
        const bool down = s.buttons >> b & 1;
        const uint32_t targets = m ? PadsOf(m) : 1u << b;
        for (int to = 0; to < B_COUNT; to++) {
            if (!(targets >> to & 1)) continue;
            if (to == B_L2 || to == B_R2) {
                const uint8_t v = b == B_L2 ? s.lt : b == B_R2 ? s.rt : down ? 255 : 0;
                uint8_t& t = to == B_L2 ? r.lt : r.rt;
                t = std::max(t, v);
            } else if (down) r.buttons |= kXbox[to];
        }
    }
    return r;
}

uint32_t DecodeButtons(const uint8_t* c, bool ds4) {
    const uint8_t* b = c + (ds4 ? 4 : 7);
    uint32_t r = 0;
    auto set = [&](bool on, int bit) { if (on) r |= 1u << bit; };
    set(b[0] & 0x20, B_CROSS); set(b[0] & 0x40, B_CIRCLE); set(b[0] & 0x10, B_SQUARE); set(b[0] & 0x80, B_TRIANGLE);
    set(b[1] & 0x01, B_L1); set(b[1] & 0x02, B_R1); set(b[1] & 0x04, B_L2); set(b[1] & 0x08, B_R2);
    set(b[1] & 0x10, B_CREATE); set(b[1] & 0x20, B_OPTIONS); set(b[1] & 0x40, B_L3); set(b[1] & 0x80, B_R3);
    set(b[2] & 0x01, B_PS); set(b[2] & 0x02, B_TOUCHPAD); set(!ds4 && (b[2] & 0x04), B_MUTE);
    int hat = b[0] & 0x0F;                           // 0 = up, clockwise, 8 = centred
    set(hat == 7 || hat == 0 || hat == 1, B_UP); set(hat >= 1 && hat <= 3, B_RIGHT);
    set(hat >= 3 && hat <= 5, B_DOWN); set(hat >= 5 && hat <= 7, B_LEFT);
    return r;
}

// Layouts follow the Linux hid-playstation driver.
std::vector<uint8_t> BuildLightReport(bool ds4, bool bt, bool setup, bool setLight, Rgb c, int player, uint8_t seq) {
    std::vector<uint8_t> r(bt ? 78 : ds4 ? 32 : 63);
    if (ds4) {
        r[0] = bt ? 0x11 : 0x05;
        if (bt) r[1] = 0xC0;
        uint8_t* p = r.data() + (bt ? 3 : 1);
        if (setLight) { p[0] = 0x02; p[5] = c.r; p[6] = c.g; p[7] = c.b; }
    } else {
        r[0] = bt ? 0x31 : 0x02;
        if (bt) { r[1] = (uint8_t)(seq << 4); r[2] = 0x10; }
        uint8_t* p = r.data() + (bt ? 3 : 1);
        if (setup) { p[38] = 0x02; p[41] = 0x02; }   // end the pad's own start-up light animation
        else {
            static const uint8_t pattern[] = { 0x00, 0x04, 0x0A, 0x15, 0x1B };
            p[1] = 0x10;
            p[43] = pattern[std::clamp(player, 0, 4)];
            if (setLight) { p[1] |= 0x04; p[44] = c.r; p[45] = c.g; p[46] = c.b; }
        }
    }
    if (bt) Seal(r);
    return r;
}
std::vector<uint8_t> BuildRumbleReport(bool ds4, bool bt, uint8_t large, uint8_t small_, uint8_t seq, bool accurate) {
    std::vector<uint8_t> r(bt ? 78 : ds4 ? 32 : 63);
    uint8_t* p = r.data() + (bt ? 3 : 1);
    if (ds4) {
        r[0] = bt ? 0x11 : 0x05;
        if (bt) r[1] = 0xC0;
        p[0] = 0x01; p[3] = small_; p[4] = large;
    } else {
        r[0] = bt ? 0x31 : 0x02;
        if (bt) { r[1] = (uint8_t)(seq << 4); r[2] = 0x10; }
        p[0] = accurate ? 0x02 : 0x03;           // the newer emulation is asked for in the second flag byte instead
        if (accurate) p[38] = 0x04;
        p[2] = small_; p[3] = large;
    }
    if (bt) Seal(r);
    return r;
}

bool IsSony(const Pad& p) {
    return ModelOf(p).sony || p.name.find(L"DualSense") != std::wstring::npos || p.name.find(L"DualShock") != std::wstring::npos;
}

bool IsXbox(const Pad& p) { return !p.kbm && (p.name.find(L"Xbox") != std::wstring::npos || p.name.find(L"XBOX") != std::wstring::npos); }

bool SendLights(const Pad& p, bool setLight, Rgb c, int player, bool firstTime) {
    const Model m = ModelOf(p);
    if (!m.sony || (m.ds4 && !setLight)) return false;
    HANDLE h = OpenPad(p, GENERIC_READ | GENERIC_WRITE);
    if (h == INVALID_HANDLE_VALUE) return false;
    const bool bt = p.link != Link::Usb;
    const size_t len = CapsOf(h).OutputReportByteLength;
    bool ok = true;
    if (!m.ds4 && setLight && firstTime) ok = WriteReport(h, BuildLightReport(false, bt, true, false, {}, 0, g_seq++ & 15), len);
    ok = WriteReport(h, BuildLightReport(m.ds4, bt, false, setLight, c, player, g_seq++ & 15), len) && ok;
    CloseHandle(h);
    return ok;
}

Rgb HueColor(int hue, int bright) {
    float v = std::clamp(bright, 0, 100) / 100.f;
    auto ch = [&](float x) { return (uint8_t)std::lround(std::clamp(x, 0.f, 1.f) * v * 255); };
    if (hue >= 360) return { ch(1), ch(1), ch(1) };
    float h = hue / 60.f;
    return { ch(std::fabs(h - 3) - 1), ch(2 - std::fabs(h - 2)), ch(2 - std::fabs(h - 4)) };
}
Rgb LightColor(const PadConfig& c, int battery) {
    if (c.light == 2) return HueColor(battery < 0 ? 210 : std::clamp(battery, 0, 100) * 120 / 100, c.bright);   // red to green
    if (c.light == 1) return HueColor(c.hue, c.bright);
    if (c.light == 3) return HueColor(0, c.bright);
    return { 0, 0, 64 };                             // the pad's usual blue
}

std::wstring MappingName(uint32_t m) {
    std::wstring s;
    auto add = [&](const std::wstring& t) { if (!s.empty()) s += L"+"; s += t; };
    for (int b = 0; b < B_COUNT; b++) if (PadsOf(m) >> b & 1) add(kButtonNames[b]);
    for (WORD vk : KeysOf(m)) {
        const std::pair<int, const wchar_t*> fixed[] = { { VK_CONTROL, L"Ctrl" }, { VK_SHIFT, L"Shift" }, { VK_MENU, L"Alt" }, { VK_LWIN, L"Win" }, { VK_ESCAPE, L"Esc" },
            { VK_LBUTTON, L"Left click" }, { VK_RBUTTON, L"Right click" }, { VK_MBUTTON, L"Middle click" } };
        const wchar_t* name = nullptr;
        for (auto& [k, n] : fixed) if (k == vk) name = n;
        const UINT sc = ScanCode(vk);
        wchar_t n[64] = {};
        if (name) add(name);
        else if (sc && GetKeyNameTextW((sc & 0xFF) << 16 | ((sc & 0xFF00) ? 1 << 24 : 0), n, 64)) add(n);
        else add(L"Key " + std::to_wstring(vk));
    }
    return s;
}

PadConfig LoadConfig(const std::wstring& id) {
    PadConfig c;
    const std::wstring key = SafeKey(id);
    auto num = [&](const wchar_t* name, int fallback, int lo, int hi) {
        DWORD v = 0, n = sizeof v;
        return RegGetValueW(HKEY_CURRENT_USER, key.c_str(), name, RRF_RT_REG_DWORD, nullptr, &v, &n) ? fallback : std::clamp((int)v, lo, hi);
    };
    c.light = num(L"Light", c.light, 0, 3);
    c.hue = num(L"Hue", c.hue, 0, 360);
    c.bright = num(L"Brightness", c.bright, 0, 100);
    c.playerLights = num(L"PlayerLights", 1, 0, 1) != 0;
    c.takeOver = num(L"TakeOver", 0, 0, 1) != 0;
    c.play = num(L"Play", 0, 0, 1) != 0;
    c.speed = num(L"MouseSpeed", c.speed, 10, 200);
    auto& x = c.extra;
    auto& h = c.haptics;
    x.touchMouse = num(L"TouchMouse", 0, 0, 1) != 0; x.gyro = num(L"Gyro", 0, 0, 2); x.gyroAim = num(L"GyroAim", 1, 0, 1) != 0;
    x.gyroSpeed = num(L"GyroSpeed", 50, 1, 100); x.dead = num(L"DeadZone", 0, 0, 40); x.idle = num(L"IdleMinutes", 0, 0, 240);
    h.strength = num(L"Vibration", 100, 0, 100); h.accurate = num(L"VibrationAccurate", 0, 0, 1) != 0; h.triggers = num(L"VibrationTriggers", 0, 0, 1) != 0;
    h.trigger[0] = num(L"TriggerL2", 0, 0, 3); h.trigger[1] = num(L"TriggerR2", 0, 0, 3); h.power = num(L"TriggerPower", 5, 1, 8);
    wchar_t text[64] = {};
    DWORD tn = sizeof text;
    if (!RegGetValueW(HKEY_CURRENT_USER, key.c_str(), L"Name", RRF_RT_REG_SZ, nullptr, text, &tn)) c.name = text;
    DWORD cn = sizeof c.center;
    std::array<int16_t, 4> center{};
    if (!RegGetValueW(HKEY_CURRENT_USER, key.c_str(), L"Center", RRF_RT_REG_BINARY, nullptr, center.data(), &cn) && cn == sizeof center)
        for (int i = 0; i < 4; i++) c.center[i] = std::clamp<int16_t>(center[i], -24000, 24000);
    DWORD n = sizeof c.map;
    std::array<uint32_t, B_COUNT> map{};
    if (!RegGetValueW(HKEY_CURRENT_USER, key.c_str(), L"Buttons", RRF_RT_REG_BINARY, nullptr, map.data(), &n) && n == sizeof c.map) c.map = map;
    return c;
}
void SaveConfig(const std::wstring& id, const PadConfig& c) {
    const std::wstring key = SafeKey(id);
    auto num = [&](const wchar_t* name, DWORD v) { RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), name, REG_DWORD, &v, sizeof v); };
    num(L"Light", c.light); num(L"Hue", c.hue); num(L"Brightness", c.bright); num(L"PlayerLights", c.playerLights);
    num(L"TakeOver", c.takeOver); num(L"Play", c.play); num(L"MouseSpeed", c.speed);
    num(L"TouchMouse", c.extra.touchMouse); num(L"Gyro", c.extra.gyro); num(L"GyroAim", c.extra.gyroAim); num(L"GyroSpeed", c.extra.gyroSpeed);
    num(L"DeadZone", c.extra.dead); num(L"IdleMinutes", c.extra.idle);
    num(L"Vibration", c.haptics.strength); num(L"VibrationAccurate", c.haptics.accurate); num(L"VibrationTriggers", c.haptics.triggers);
    num(L"TriggerL2", c.haptics.trigger[0]); num(L"TriggerR2", c.haptics.trigger[1]); num(L"TriggerPower", c.haptics.power);
    RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), L"Name", REG_SZ, c.name.c_str(), (DWORD)((c.name.size() + 1) * sizeof(wchar_t)));
    RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), L"Buttons", REG_BINARY, c.map.data(), sizeof c.map);
    RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), L"Center", REG_BINARY, c.center.data(), sizeof c.center);
}

void SyncMappings(const std::vector<Pad>& pads, const std::map<std::wstring, PadConfig>& configs, const std::map<std::wstring, int>& slots) {
    static const bool once = [] { OnVirtualRumble(OnRumble); return true; }();
    (void)once;
    struct Want { const Pad* pad; const PadConfig* cfg; int slot; bool xbox; };
    std::map<std::wstring, Want> want;
    const Pad* owner[4] = {};
    for (auto& p : pads) {
        auto it = configs.find(p.id);
        auto s = slots.find(p.id);
        const int slot = s == slots.end() ? -1 : s->second;
        const bool xbox = IsXbox(p) && p.hidPath.empty();
        if (!p.connected || p.kbm || it == configs.end() || (xbox ? slot < 0 : p.hidPath.empty())) continue;
        if (slot < 0 && !it->second.AnyMapping() && !it->second.extra.Any()) continue;
        want[p.id] = { &p, &it->second, slot, xbox };
        if (slot >= 0) owner[slot] = &p;
    }
    std::erase_if(g_readers, [&](auto& kv) {
        auto it = want.find(kv.first);
        return it == want.end() || kv.second->ended || kv.second->map != it->second.cfg->map;
    });
    for (int i = 0; i < 4; i++) SetTarget(i, owner[i], owner[i] && owner[i]->hidPath.empty(), owner[i] ? configs.at(owner[i]->id).haptics : Haptics{});
    for (auto& [id, w] : want) {
        if (auto it = g_readers.find(id); it != g_readers.end()) { it->second->Move(w.slot, w.cfg->center, w.cfg->extra); continue; }
        auto r = std::make_unique<Reader>();
        r->map = w.cfg->map;
        r->slot = w.slot;
        r->center = w.cfg->center;
        r->extra = w.cfg->extra;
        r->padId = id;
        r->xbox = w.xbox;
        r->thread = std::thread([raw = r.get(), pad = *w.pad] { raw->Run(pad); });
        g_readers[id] = std::move(r);
    }
}
bool ReadSticks(const std::wstring& id, std::array<int16_t, 4>& at) {
    auto it = g_readers.find(id);
    if (it == g_readers.end() || it->second->ended) return false;
    const uint64_t v = it->second->sticks;
    memcpy(at.data(), &v, sizeof v);
    return true;
}
void StopMappings() {
    g_readers.clear();
    SyncRainbow({});
    for (int i = 0; i < 4; i++) SetTarget(i, nullptr, false);
}

// ---- takeover ----
#ifdef TESTING
inline namespace takeover {
#else
namespace {
#endif
// Control codes of the HidHide driver's public interface (\\\\.\\HidHide).
constexpr DWORD HidHideCode(int fn) { return CTL_CODE(0x8001, 2048 + fn, METHOD_BUFFERED, FILE_READ_DATA); }
constexpr DWORD GET_APPS = HidHideCode(0), SET_APPS = HidHideCode(1), GET_DEVICES = HidHideCode(2), SET_DEVICES = HidHideCode(3), GET_ACTIVE = HidHideCode(4), SET_ACTIVE = HidHideCode(5);
using Names = std::vector<std::wstring>;

HANDLE OpenHidHide() { return CreateFileW(L"\\\\.\\HidHide", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr); }
bool GetNames(HANDLE h, DWORD code, Names& out) {
    DWORD need = 0, got = 0;
    if (!DeviceIoControl(h, code, nullptr, 0, nullptr, 0, &need, nullptr)) return false;
    std::vector<wchar_t> buf(need / sizeof(wchar_t) + 2);
    if (need && !DeviceIoControl(h, code, nullptr, 0, buf.data(), need, &got, nullptr)) return false;
    out.clear();
    for (wchar_t* p = buf.data(); *p; p += wcslen(p) + 1) out.emplace_back(p);
    return true;
}
std::wstring Joined(const Names& v) {
    std::wstring all;
    for (auto& s : v) { all += s; all += L'\0'; }
    if (v.empty()) all += L'\0';
    all += L'\0';
    return all;
}
bool SetNames(HANDLE h, DWORD code, const Names& v) {
    std::wstring all = Joined(v);
    DWORD got = 0;
    return DeviceIoControl(h, code, all.data(), (DWORD)(all.size() * sizeof(wchar_t)), nullptr, 0, &got, nullptr);
}
bool Contains(const Names& v, const std::wstring& s) { return std::any_of(v.begin(), v.end(), [&](auto& x) { return !_wcsicmp(x.c_str(), s.c_str()); }); }
void Drop(Names& v, const std::wstring& s) { std::erase_if(v, [&](auto& x) { return !_wcsicmp(x.c_str(), s.c_str()); }); }

constexpr wchar_t kState[] = L"Software\\Controllers\\TakeOver";   // what we changed, so a crash can be undone
Names SavedNames(const wchar_t* name) {
    std::vector<wchar_t> buf(8192);
    DWORD n = (DWORD)(buf.size() - 2) * sizeof(wchar_t);
    Names out;
    if (!RegGetValueW(HKEY_CURRENT_USER, kState, name, RRF_RT_REG_MULTI_SZ, nullptr, buf.data(), &n)) for (wchar_t* p = buf.data(); *p; p += wcslen(p) + 1) out.emplace_back(p);
    return out;
}
void SaveNames(const wchar_t* name, const Names& v) { std::wstring all = Joined(v); RegSetKeyValueW(HKEY_CURRENT_USER, kState, name, REG_MULTI_SZ, all.data(), (DWORD)(all.size() * sizeof(wchar_t))); }
} // namespace

bool TakeOverAvailable() {
    HANDLE h = OpenHidHide();
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    return true;
}

void SyncTakeOver(const Names& want) {
    static bool first = true;
    static Names last;
    if (!first && last == want) return;
    Names ours = SavedNames(L"Devices"), ourApps = SavedNames(L"Apps");
    if (want.empty() && ours.empty() && ourApps.empty()) { first = false; last = want; return; }
    HANDLE h = OpenHidHide();
    if (h == INVALID_HANDLE_VALUE) return;
    Names devices, apps;
    BOOLEAN active = FALSE;
    DWORD got = 0;
    if (GetNames(h, GET_DEVICES, devices) && GetNames(h, GET_APPS, apps) && DeviceIoControl(h, GET_ACTIVE, nullptr, 0, &active, sizeof active, &got, nullptr)) {
        wchar_t self[1024] = {};
        DWORD n = 1024;
        QueryFullProcessImageNameW(GetCurrentProcess(), PROCESS_NAME_NATIVE, self, &n);
        for (auto& d : ours) if (!Contains(want, d)) Drop(devices, d);
        Names added;
        for (auto& d : want) if (Contains(ours, d) || !Contains(devices, d)) { added.push_back(d); if (!Contains(devices, d)) devices.push_back(d); }
        DWORD turnedOn = 0, size = sizeof turnedOn;
        RegGetValueW(HKEY_CURRENT_USER, kState, L"TurnedOn", RRF_RT_REG_DWORD, nullptr, &turnedOn, &size);
        BOOLEAN on = active;
        if (!want.empty()) {
            if (!Contains(apps, self)) { apps.push_back(self); ourApps.push_back(self); }
            if (!active) { on = TRUE; turnedOn = 1; }
        } else {
            for (auto& a : ourApps) Drop(apps, a);
            ourApps.clear();
            if (turnedOn) on = FALSE;
            turnedOn = 0;
        }
        SaveNames(L"Devices", added);             // recorded before the change, never after it
        SaveNames(L"Apps", ourApps);
        RegSetKeyValueW(HKEY_CURRENT_USER, kState, L"TurnedOn", REG_DWORD, &turnedOn, sizeof turnedOn);
        bool ok = SetNames(h, SET_APPS, apps) && SetNames(h, SET_DEVICES, devices);
        if (on != active) ok = DeviceIoControl(h, SET_ACTIVE, &on, sizeof on, nullptr, 0, &got, nullptr) && ok;
        if (ok) { first = false; last = want; }
    }
    CloseHandle(h);
}
