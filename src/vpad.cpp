#include "devices.h"                             // first: it brings in winsock2 ahead of windows.h
#include "vpad.h"
#include <cfgmgr32.h>
#include <xinput.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

namespace {
// Public interface of the ViGEmBus driver, version 1.
const GUID kBus = { 0x96E42B22, 0xF5E9, 0x42F8, { 0xB0, 0x43, 0xED, 0x0F, 0x93, 0x2F, 0x01, 0x4F } };
constexpr DWORD WriteCode(DWORD fn) { return (DWORD)CTL_CODE(0x2A, 0x801 + fn, METHOD_BUFFERED, FILE_WRITE_DATA); }
constexpr DWORD BothCode(DWORD fn) { return (DWORD)CTL_CODE(0x2A, 0x801 + fn, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA); }
constexpr DWORD PLUG = WriteCode(0), UNPLUG = WriteCode(1), VERSION = WriteCode(2), NOTIFY = BothCode(0x200), SUBMIT = WriteCode(0x201);

struct VersionReq { ULONG size = sizeof(VersionReq), version = 1; };
struct PlugReq { ULONG size = sizeof(PlugReq), serial = 0, type = 0; USHORT vid = 0x045E, pid = 0x028E; };
struct SerialReq { ULONG size = sizeof(SerialReq), serial = 0; };
struct SubmitReq { ULONG size = sizeof(SubmitReq), serial = 0; XReport report; };
struct NotifyReq { ULONG size = sizeof(NotifyReq), serial = 0; UCHAR large = 0, small_ = 0, led = 0; };
static_assert(sizeof(XReport) == 12 && sizeof(PlugReq) == 16 && sizeof(SubmitReq) == 20 && sizeof(NotifyReq) == 12);

HANDLE g_bus = INVALID_HANDLE_VALUE;

// Every call has its own event, so slots can be driven from several threads at once.
bool Call(DWORD code, void* data, DWORD size, bool reads = false, HANDLE cancel = nullptr, DWORD timeout = 2000) {
    thread_local struct Ev { HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr); ~Ev() { CloseHandle(h); } } ev;
    OVERLAPPED o{};
    o.hEvent = ev.h;
    DWORD got = 0;
    if (DeviceIoControl(g_bus, code, data, size, reads ? data : nullptr, reads ? size : 0, &got, &o)) return true;
    if (GetLastError() != ERROR_IO_PENDING) return false;
    HANDLE waits[2] = { o.hEvent, cancel };
    if (WaitForMultipleObjects(cancel ? 2 : 1, waits, FALSE, timeout) != WAIT_OBJECT_0) CancelIoEx(g_bus, &o);
    return GetOverlappedResult(g_bus, &o, &got, TRUE);
}

bool OpenBus() {
    if (g_bus != INVALID_HANDLE_VALUE) return true;
    ULONG n = 0;
    if (CM_Get_Device_Interface_List_SizeW(&n, (GUID*)&kBus, nullptr, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) || n < 2) return false;
    std::vector<wchar_t> path(n + 1);
    if (CM_Get_Device_Interface_ListW((GUID*)&kBus, nullptr, path.data(), n, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) || !path[0]) return false;
    g_bus = CreateFileW(path.data(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (g_bus == INVALID_HANDLE_VALUE) return false;
    VersionReq v;
    if (Call(VERSION, &v, sizeof v)) return true;
    CloseHandle(g_bus);
    g_bus = INVALID_HANDLE_VALUE;
    return false;
}

std::function<void(int, uint8_t, uint8_t)> g_rumble;

struct Slot {
    ULONG serial = 0;
    int index = -1;
    std::mutex lock;
    XReport last;
    bool sent = false;                           // a new controller starts with leftover values, so the first report always goes out
    HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread rumble;
    ~Slot() {
        SetEvent(stop);
        if (rumble.joinable()) rumble.join();
        CloseHandle(stop);
    }
};
std::unique_ptr<Slot> g_slots[4];
std::atomic<Slot*> g_live[4];                    // what SubmitVirtual may use
std::atomic<int> g_using[4];
int g_count = 0;
std::mutex g_plugLock;

void RumbleLoop(int slot, Slot* s) {
    while (WaitForSingleObject(s->stop, 0) != WAIT_OBJECT_0) {
        NotifyReq n;
        n.serial = s->serial;
        if (Call(NOTIFY, &n, sizeof n, true, s->stop, INFINITE)) { if (g_rumble) g_rumble(slot, n.large, n.small_); }
        else if (WaitForSingleObject(s->stop, 100) == WAIT_OBJECT_0) return;
    }
}

int XInputPresent() {                            // bit per connected XInput controller
    int bits = 0;
    XINPUT_STATE st;
    for (DWORD i = 0; i < 4; i++) if (XInputGetState(i, &st) == ERROR_SUCCESS) bits |= 1 << i;
    return bits;
}
bool PlugSlot(int i) {
    const int before = XInputPresent();
    auto s = std::make_unique<Slot>();
    for (ULONG serial = 1; serial < 64 && !s->serial; serial++) {     // other programs may hold some serials
        PlugReq p;
        p.serial = serial;
        if (Call(PLUG, &p, sizeof p)) s->serial = serial;
    }
    if (!s->serial) return false;
    for (int t = 0; t < 100 && s->index < 0 && before != 0xF; t++) {                   // wait, so that the next one gets the next number
        if (int fresh = XInputPresent() & ~before) { while (!(fresh >> ++s->index & 1)) {} } else Sleep(20);
    }
    s->rumble = std::thread(RumbleLoop, i, s.get());
    g_slots[i] = std::move(s);
    g_live[i] = g_slots[i].get();
    XReport nudge;                               // the driver also drops reports that look unchanged to it
    nudge.lx = 1;
    SubmitVirtual(i, nudge);
    Sleep(15);
    SubmitVirtual(i, {});
    return true;
}
void UnplugSlot(int i) {
    if (!g_slots[i]) return;
    g_live[i] = nullptr;
    while (g_using[i]) Sleep(0);
    SerialReq r;
    r.serial = g_slots[i]->serial;
    Call(UNPLUG, &r, sizeof r);
    g_slots[i].reset();
}
} // namespace

bool VirtualAvailable() { std::lock_guard l(g_plugLock); return OpenBus(); }
int VirtualCount() { std::lock_guard l(g_plugLock); return g_count; }
int VirtualIndex(int slot) { std::lock_guard l(g_plugLock); return slot >= 0 && slot < 4 && g_slots[slot] ? g_slots[slot]->index : -1; }
void OnVirtualRumble(std::function<void(int, uint8_t, uint8_t)> f) { g_rumble = std::move(f); }

bool SetVirtualCount(int n) {
    std::lock_guard l(g_plugLock);
    n = std::clamp(n, 0, 4);
    if (n == g_count) return true;
    if (n && !OpenBus()) return false;
    while (g_count > n) UnplugSlot(--g_count);
    while (g_count < n) { if (!PlugSlot(g_count)) return false; g_count++; }
    return true;
}

void SubmitVirtual(int slot, const XReport& r) {
    if (slot < 0 || slot > 3) return;
    g_using[slot]++;
    if (Slot* s = g_live[slot]) {
        std::lock_guard l(s->lock);
        if (!s->sent || !(s->last == r)) {
            SubmitReq q;
            q.serial = s->serial;
            q.report = r;
            if (Call(SUBMIT, &q, sizeof q)) { s->last = r; s->sent = true; }
        }
    }
    g_using[slot]--;
}

// ---------------------------------------------------------------- keyboard & mouse as a controller
XReport KbmToReport(const KbmState& s) {
    XReport r;
    const std::pair<int, uint16_t> keys[] = {
        { VK_SPACE, X_A }, { 'C', X_B }, { 'R', X_X }, { 'F', X_Y }, { 'Q', X_LB }, { 'E', X_RB }, { VK_SHIFT, X_LS }, { 'V', X_RS },
        { VK_TAB, X_VIEW }, { VK_ESCAPE, X_MENU }, { VK_UP, X_UP }, { VK_DOWN, X_DOWN }, { VK_LEFT, X_LEFT }, { VK_RIGHT, X_RIGHT } };
    for (auto [vk, b] : keys) if (s.keys[vk]) r.buttons |= b;
    if (s.middle) r.buttons |= X_RS;
    r.rt = s.left ? 255 : 0;
    r.lt = s.right ? 255 : 0;
    float x = (float)s.keys['D'] - s.keys['A'], y = (float)s.keys['W'] - s.keys['S'];
    if (x && y) { x *= .7071f; y *= .7071f; }
    r.lx = (int16_t)(x * 32767);
    r.ly = (int16_t)(y * 32767);
    // Games ignore small stick movements, so any mouse motion starts just outside the usual dead zone.
    float len = std::hypot(s.mx, s.my);
    if (len > 0.001f) {
        float out = 0.27f + 0.73f * std::min(len, 1.f);
        r.rx = (int16_t)(s.mx / len * out * 32767);
        r.ry = (int16_t)(-s.my / len * out * 32767);
    }
    return r;
}

namespace {
struct KbmHub {
    std::mutex lock;
    std::vector<KbmInput> players;
    std::vector<KbmState> state;
    std::map<HANDLE, std::wstring> ids;          // raw handle -> physical device
    std::thread thread;
    std::atomic<HWND> wnd = nullptr;

    static constexpr UINT REREG = WM_APP + 1, QUIT = WM_APP + 2;

    void Register() {
        RAWINPUTDEVICE d[2] = { { 1, 6, RIDEV_INPUTSINK, wnd }, { 1, 2, RIDEV_INPUTSINK, wnd } };
        RegisterRawInputDevices(d, 2, sizeof d[0]);
        ids.clear();
    }
    void OnInput(HRAWINPUT h) {
        RAWINPUT in{};
        UINT n = sizeof in;
        if (GetRawInputData(h, RID_INPUT, &in, &n, sizeof(RAWINPUTHEADER)) == (UINT)-1 || !in.header.hDevice) return;
        auto it = ids.find(in.header.hDevice);
        if (it == ids.end()) it = ids.emplace(in.header.hDevice, InputDeviceId(in.header.hDevice)).first;
        std::lock_guard l(lock);
        for (size_t i = 0; i < players.size(); i++) {
            KbmState& s = state[i];
            if (in.header.dwType == RIM_TYPEKEYBOARD && players[i].keyboard == it->second) {
                if (in.data.keyboard.VKey < 255) s.keys[in.data.keyboard.VKey] = !(in.data.keyboard.Flags & RI_KEY_BREAK);
            } else if (in.header.dwType == RIM_TYPEMOUSE && players[i].mouse == it->second) {
                auto& m = in.data.mouse;
                if (!(m.usFlags & MOUSE_MOVE_ABSOLUTE)) { pending[i].x += m.lLastX; pending[i].y += m.lLastY; }
                const USHORT b = m.usButtonFlags;
                if (b & RI_MOUSE_LEFT_BUTTON_DOWN) s.left = true;
                if (b & RI_MOUSE_LEFT_BUTTON_UP) s.left = false;
                if (b & RI_MOUSE_RIGHT_BUTTON_DOWN) s.right = true;
                if (b & RI_MOUSE_RIGHT_BUTTON_UP) s.right = false;
                if (b & RI_MOUSE_MIDDLE_BUTTON_DOWN) s.middle = true;
                if (b & RI_MOUSE_MIDDLE_BUTTON_UP) s.middle = false;
            } else continue;
            SubmitVirtual(players[i].slot, KbmToReport(s));
        }
    }
    struct Delta { long x = 0, y = 0; };
    std::vector<Delta> pending;

    // Mouse movement is a speed, a stick is a position: every tick turns recent movement into a deflection.
    bool Tick() {
        std::lock_guard l(lock);
        bool moving = false;
        for (size_t i = 0; i < players.size(); i++) {
            KbmState& s = state[i];
            const float k = players[i].speed / 50.f / 18.f;
            s.mx = s.mx * .5f + pending[i].x * k * .5f;
            s.my = s.my * .5f + pending[i].y * k * .5f;
            pending[i] = {};
            if (std::hypot(s.mx, s.my) < 0.02f) s.mx = s.my = 0; else moving = true;
            SubmitVirtual(players[i].slot, KbmToReport(s));
        }
        return moving;
    }
    void Run(HANDLE ready) {
        wnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
        Register();
        SetEvent(ready);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        bool moving = false, armed = false;
        HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        for (;;) {
            if (moving && !armed) { LARGE_INTEGER due; due.QuadPart = -80000; armed = SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE); }   // 8 ms
            if (MsgWaitForMultipleObjects(1, &timer, FALSE, INFINITE, QS_ALLINPUT) == WAIT_OBJECT_0) { armed = false; moving = Tick(); }
            else {
                MSG m;
                while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                    if (m.message == QUIT) {
                        RAWINPUTDEVICE d[2] = { { 1, 6, RIDEV_REMOVE, nullptr }, { 1, 2, RIDEV_REMOVE, nullptr } };
                        RegisterRawInputDevices(d, 2, sizeof d[0]);
                        DestroyWindow(wnd);
                        CloseHandle(timer);
                        wnd = nullptr;
                        return;
                    }
                    if (m.message == REREG) { Register(); continue; }
                    if (m.message == WM_INPUT) { OnInput((HRAWINPUT)m.lParam); if (!moving) for (auto& p : pending) moving |= p.x || p.y; }
                    DispatchMessageW(&m);
                }
            }
        }
    }
};
KbmHub g_hub;
} // namespace

void SyncKbm(const std::vector<KbmInput>& players) {
    {
        std::lock_guard l(g_hub.lock);
        if (players == g_hub.players) return;
        for (auto& p : g_hub.players) SubmitVirtual(p.slot, {});       // let go of everything held
        g_hub.players = players;
        g_hub.state.assign(players.size(), {});
        g_hub.pending.assign(players.size(), {});
        for (auto& p : players) SubmitVirtual(p.slot, {});             // and start from nothing
    }
    if (!players.empty() && !g_hub.thread.joinable()) {
        HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        g_hub.thread = std::thread([ready] { g_hub.Run(ready); });
        WaitForSingleObject(ready, 3000);
        CloseHandle(ready);
    } else if (players.empty() && g_hub.thread.joinable()) {
        PostMessageW(g_hub.wnd, KbmHub::QUIT, 0, 0);
        g_hub.thread.join();
    }
}
void KbmReregister() { if (HWND w = g_hub.wnd) PostMessageW(w, KbmHub::REREG, 0, 0); }
