#include "devices.h"
#include <initguid.h>
#include <devpkey.h>
#include <cfgmgr32.h>
#include <hidsdi.h>
#include <hidclass.h>
#include <bluetoothapis.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Enumeration.h>
#include <winrt/Windows.Devices.Bluetooth.h>
#include <algorithm>
#include <map>
#include <mutex>

DEFINE_DEVPROPKEY(kConnected, 0x83DA6326, 0x97A6, 0x4088, 0x94, 0x53, 0xA1, 0x92, 0x3F, 0x57, 0x3B, 0x29, 15);
DEFINE_DEVPROPKEY(kBattery, 0x104EA319, 0x6EE2, 0x4701, 0xBD, 0x47, 0x8D, 0xDB, 0xF4, 0x25, 0xBB, 0xE5, 2);
DEFINE_DEVPROPKEY(kClassOfDevice, 0x2BD67D8B, 0x8BEB, 0x48D5, 0x87, 0xE0, 0x6C, 0xDA, 0x34, 0x28, 0x04, 0x0A, 10);

#define IOCTL_BTH_DISCONNECT CTL_CODE(0x41, 0x03, METHOD_BUFFERED, FILE_ANY_ACCESS)

namespace {

struct Handle {
    HANDLE h;
    explicit Handle(HANDLE x) : h(x) {}
    ~Handle() { if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); }
    Handle(const Handle&) = delete;
    explicit operator bool() const { return h && h != INVALID_HANDLE_VALUE; }
};

std::wstring Upper(std::wstring s) {
    CharUpperBuffW(s.data(), (DWORD)s.size());
    return s;
}
bool Has(const std::wstring& s, const wchar_t* what) { return s.find(what) != std::wstring::npos; }

// ---- configuration manager helpers ----
std::vector<std::wstring> SplitMulti(const wchar_t* p) {
    std::vector<std::wstring> out;
    for (; *p; p += wcslen(p) + 1) out.emplace_back(p);
    return out;
}

std::vector<std::wstring> InstanceIds(const wchar_t* enumerator) {
    for (int attempt = 0; attempt < 3; attempt++) {   // the list can grow between the two calls
        ULONG n = 0;
        if (CM_Get_Device_ID_List_SizeW(&n, enumerator, CM_GETIDLIST_FILTER_ENUMERATOR) || !n) return {};
        std::vector<wchar_t> buf(n + 1);
        CONFIGRET r = CM_Get_Device_ID_ListW(enumerator, buf.data(), n, CM_GETIDLIST_FILTER_ENUMERATOR);
        if (r == CR_SUCCESS) return SplitMulti(buf.data());
        if (r != CR_BUFFER_SMALL) return {};
    }
    return {};
}

std::vector<std::wstring> PresentHidInterfaces() {
    GUID g;
    HidD_GetHidGuid(&g);
    for (int attempt = 0; attempt < 3; attempt++) {
        ULONG n = 0;
        if (CM_Get_Device_Interface_List_SizeW(&n, &g, nullptr, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) || !n) return {};
        std::vector<wchar_t> buf(n + 1);
        CONFIGRET r = CM_Get_Device_Interface_ListW(&g, nullptr, buf.data(), n, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
        if (r == CR_SUCCESS) return SplitMulti(buf.data());
        if (r != CR_BUFFER_SMALL) return {};
    }
    return {};
}

std::wstring PropString(DEVINST d, const DEVPROPKEY& key) {
    wchar_t buf[1024] = {};
    ULONG size = sizeof buf - 2 * sizeof(wchar_t);
    DEVPROPTYPE t;
    if (CM_Get_DevNode_PropertyW(d, &key, &t, (BYTE*)buf, &size, 0)) return {};
    if (t == DEVPROP_TYPE_STRING_LIST) {              // flatten so that substring checks see every entry
        size_t n = size / sizeof(wchar_t);
        std::wstring all(buf, n);
        std::replace(all.begin(), all.end(), L'\0', L'\n');
        return all;
    }
    return buf;
}
int PropByte(DEVINST d, const DEVPROPKEY& key) {
    BYTE v = 0;
    ULONG size = 1;
    DEVPROPTYPE t;
    return CM_Get_DevNode_PropertyW(d, &key, &t, &v, &size, 0) ? -1 : v;
}
uint32_t PropU32(DEVINST d, const DEVPROPKEY& key) {
    uint32_t v = 0;
    ULONG size = 4;
    DEVPROPTYPE t;
    return CM_Get_DevNode_PropertyW(d, &key, &t, (BYTE*)&v, &size, 0) ? 0 : v;
}
std::wstring InstanceId(DEVINST d) {
    wchar_t buf[MAX_DEVICE_ID_LEN + 1] = {};
    return CM_Get_Device_IDW(d, buf, MAX_DEVICE_ID_LEN, 0) ? L"" : Upper(buf);
}

bool IsGamepadNode(DEVINST d) {
    std::wstring ids = Upper(PropString(d, DEVPKEY_Device_HardwareIds));
    return Has(ids, L"UP:0001_U:0005") || Has(ids, L"UP:0001_U:0004");
}

// "...\DEV_A1B2C3D4E5F6\..." -> "A1B2C3D4E5F6"
std::wstring AddressFromId(const std::wstring& upperId) {
    size_t p = upperId.find(L"\\DEV_");
    if (p == std::wstring::npos || upperId.size() < p + 17) return {};
    std::wstring a = upperId.substr(p + 5, 12);
    return a.find_first_not_of(L"0123456789ABCDEF") == std::wstring::npos ? a : L"";
}

bool IsControllerCod(uint32_t cod) {                  // major class "peripheral", minor "joystick"/"gamepad"
    uint32_t minor = (cod >> 2) & 0x0F;
    return ((cod >> 8) & 0x1F) == 5 && (minor == 1 || minor == 2);
}

std::mutex g_cacheLock;
std::map<std::wstring, bool> g_leIsPad;               // LE address -> is it a controller?

bool LeIsController(const std::wstring& addr, std::vector<std::wstring>& hidIds) {
    {
        std::lock_guard l(g_cacheLock);
        if (auto it = g_leIsPad.find(addr); it != g_leIsPad.end()) return it->second;
    }
    if (hidIds.empty()) hidIds = InstanceIds(L"HID"); // only read when an unknown device shows up
    bool yes = false;
    for (auto& id : hidIds) {
        std::wstring u = Upper(id);
        if (!Has(u, L"{00001812") || !Has(u, addr.c_str())) continue;
        DEVINST d;
        if (CM_Locate_DevNodeW(&d, id.data(), CM_LOCATE_DEVNODE_PHANTOM) == CR_SUCCESS && IsGamepadNode(d)) { yes = true; break; }
    }
    std::lock_guard l(g_cacheLock);
    return g_leIsPad[addr] = yes;
}

struct SonyModel { const wchar_t* pid; const wchar_t* name; bool ds4; };
const SonyModel kSony[] = {
    { L"0CE6", L"DualSense Wireless Controller", false },
    { L"0DF2", L"DualSense Edge Wireless Controller", false },
    { L"05C4", L"DualShock 4 Wireless Controller", true },
    { L"09CC", L"DualShock 4 Wireless Controller", true },
};
const SonyModel* SonyFromPath(const std::wstring& path) {
    std::wstring u = Upper(path);
    if (!Has(u, L"054C")) return nullptr;
    for (auto& m : kSony) if (Has(u, (std::wstring(L"PID_") + m.pid).c_str()) || Has(u, (std::wstring(L"PID&") + m.pid).c_str())) return &m;
    return nullptr;
}

void AddBluetooth(std::vector<Pad>& pads, const wchar_t* enumerator, Link link, std::vector<std::wstring>& hidIds) {
    for (auto& id : InstanceIds(enumerator)) {
        std::wstring addr = AddressFromId(Upper(id));
        if (addr.empty()) continue;
        DEVINST d;
        if (CM_Locate_DevNodeW(&d, id.data(), CM_LOCATE_DEVNODE_NORMAL)) continue;   // phantom = no longer paired
        if (link == Link::Classic ? !IsControllerCod(PropU32(d, kClassOfDevice)) : !LeIsController(addr, hidIds)) continue;
        if (std::any_of(pads.begin(), pads.end(), [&](const Pad& p) { return p.id == addr; })) continue;
        Pad p;
        p.id = addr;
        p.link = link;
        p.addr = _wcstoui64(addr.c_str(), nullptr, 16);
        p.name = PropString(d, DEVPKEY_Device_FriendlyName);
        if (p.name.empty()) p.name = L"Wireless controller";
        p.connected = PropByte(d, kConnected) > 0;
        int b = PropByte(d, kBattery);
        p.battery = b >= 0 && b <= 100 ? b : -1;
        pads.push_back(std::move(p));
    }
}

// "...VID&0002054c_PID&0ce6...", "...VID_045E&PID_0B20..." -> the two numbers
bool ParseIds(const std::wstring& upper, uint16_t& vid, uint16_t& pid) {
    auto read = [&](const wchar_t* tag, uint16_t& out) {
        size_t at = upper.find(tag);
        if (at == std::wstring::npos) return false;
        size_t from = at + 4, to = from;
        while (to < upper.size() && iswxdigit(upper[to])) to++;
        if (to - from < 4) return false;
        out = (uint16_t)wcstoul(upper.substr(to - 4, 4).c_str(), nullptr, 16);
        return true;
    };
    return read(L"VID", vid) && read(L"PID", pid);
}
// The Bluetooth address of a PlayStation pad on a cable, to recognise it as the one already paired.
std::wstring SonyAddress(const std::wstring& path, const std::wstring& inst, bool ds4) {
    static std::map<std::wstring, std::wstring> known;
    std::lock_guard l(g_cacheLock);
    if (auto it = known.find(inst); it != known.end()) return it->second;
    std::wstring addr;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};    // may work later
    BYTE f[64] = { (BYTE)(ds4 ? 0x12 : 0x09) };
    if (HidD_GetFeature(h, f, ds4 ? 16 : 20)) {
        wchar_t a[13];
        swprintf_s(a, L"%02X%02X%02X%02X%02X%02X", f[6], f[5], f[4], f[3], f[2], f[1]);
        addr = a;
    }
    CloseHandle(h);
    return known[inst] = addr;
}

void AddHid(std::vector<Pad>& pads) {
    for (auto& path : PresentHidInterfaces()) {
        wchar_t inst[MAX_DEVICE_ID_LEN + 1] = {};
        ULONG size = sizeof inst;
        DEVPROPTYPE t;
        if (CM_Get_Device_Interface_PropertyW(path.c_str(), &DEVPKEY_Device_InstanceId, &t, (BYTE*)inst, &size, 0)) continue;
        DEVINST d;
        if (CM_Locate_DevNodeW(&d, inst, CM_LOCATE_DEVNODE_NORMAL) || !IsGamepadNode(d)) continue;
        std::wstring u = Upper(path);

        if (Has(u, L"{00001124") || Has(u, L"{00001812")) {        // Bluetooth: attach to its pad
            DEVINST up = d;
            for (int hop = 0; hop < 4; hop++) {
                std::wstring id = InstanceId(up);
                auto it = std::find_if(pads.begin(), pads.end(), [&](const Pad& p) { return p.link != Link::Usb && Has(id, p.id.c_str()); });
                if (it != pads.end()) {
                    uint16_t vid = 0, pid = 0;
                    if (it->model.empty() && ParseIds(Upper(inst), vid, pid)) it->model = ModelName(vid, pid, it->id);
                    if (it->connected) { it->instance = inst; if (SonyFromPath(path)) it->hidPath = path; } break; }
                if (CM_Get_Parent(&up, up, 0)) break;
            }
            continue;
        }

        bool isVirtual = false;                                    // pads emulated by DS4Windows and similar
        DEVINST up = d;
        for (int hop = 0; hop < 5 && !isVirtual && !CM_Get_Parent(&up, up, 0); hop++)
            isVirtual = Upper(PropString(up, DEVPKEY_Device_Service)) == L"VIGEMBUS";
        if (isVirtual) continue;

        DEVINST parent = 0;                                        // USB: one entry per physical device
        std::wstring key = CM_Get_Parent(&parent, d, 0) ? InstanceId(d) : InstanceId(parent);
        if (std::any_of(pads.begin(), pads.end(), [&](const Pad& p) { return p.id == key; })) continue;
        if (auto* sony = SonyFromPath(path)) {                     // the same pad may be paired, or even connected, over Bluetooth too
            std::wstring addr = SonyAddress(path, inst, sony->ds4);
            auto it = addr.empty() ? pads.end() : std::find_if(pads.begin(), pads.end(), [&](const Pad& p) { return p.id == addr; });
            if (it != pads.end()) {
                if (it->connected) { it->cable = true; it->instance2 = inst; }
                else { it->connected = true; it->link = Link::Usb; it->hidPath = path; it->instance = inst; it->cable = true; }
                continue;
            }
        }
        Pad p;
        p.id = key;
        p.instance = inst;
        p.cable = true;
        if (uint16_t vid = 0, pid = 0; ParseIds(Upper(inst), vid, pid)) p.model = ModelName(vid, pid, {});
        p.connected = true;
        if (auto* sony = SonyFromPath(path)) { p.name = sony->name; p.hidPath = path; }
        else if (Has(u, L"IG_")) p.name = L"Xbox Controller";
        else {
            up = parent;
            for (int hop = 0; hop < 2 && up && p.name.empty(); hop++) {
                p.name = PropString(up, DEVPKEY_Device_BusReportedDeviceDesc);
                if (CM_Get_Parent(&up, up, 0)) break;
            }
            while (!p.name.empty() && p.name.back() == L' ') p.name.pop_back();
            if (p.name.empty()) p.name = L"Game controller";
        }
        pads.push_back(std::move(p));
    }
}

HANDLE OpenRadio() {
    BLUETOOTH_FIND_RADIO_PARAMS fp{ sizeof fp };
    HANDLE radio = nullptr;
    if (HBLUETOOTH_RADIO_FIND f = BluetoothFindFirstRadio(&fp, &radio)) BluetoothFindRadioClose(f);
    return radio;
}

bool StillConnected(const Pad& p) {
    for (auto& q : TakeSnapshot().pads) if (q.id == p.id) return q.connected;
    return false;
}
bool WaitDisconnected(const Pad& p, int ms) {
    for (ULONGLONG end = GetTickCount64() + ms; GetTickCount64() < end; Sleep(40)) if (!StillConnected(p)) return true;
    return !StillConnected(p);
}

// ---- keyboards and mice ----
std::wstring RawPath(HANDLE raw) {
    wchar_t path[512] = {};
    UINT n = 511;
    return GetRawInputDeviceInfoW(raw, RIDI_DEVICENAME, path, &n) == (UINT)-1 ? L"" : path;
}
std::wstring ContainerId(DEVINST d) {
    GUID g{};
    ULONG n = sizeof g;
    DEVPROPTYPE t;
    if (CM_Get_DevNode_PropertyW(d, &DEVPKEY_Device_ContainerId, &t, (BYTE*)&g, &n, 0)) return {};
    wchar_t s[40] = {};
    return StringFromGUID2(g, s, 40) ? s : L"";
}
constexpr wchar_t kThisComputer[] = L"{00000000-0000-0000-FFFF-FFFFFFFFFFFF}";   // built-in devices share this container

} // namespace

std::wstring DeviceInstanceOf(const std::wstring& path) {
    wchar_t inst[MAX_DEVICE_ID_LEN + 1] = {};
    ULONG n = sizeof inst;
    DEVPROPTYPE t;
    return path.empty() || CM_Get_Device_Interface_PropertyW(path.c_str(), &DEVPKEY_Device_InstanceId, &t, (BYTE*)inst, &n, 0) ? L"" : inst;
}
std::wstring InputDeviceId(HANDLE raw) {
    std::wstring inst = raw ? DeviceInstanceOf(RawPath(raw)) : L"";
    DEVINST d;
    return inst.empty() || CM_Locate_DevNodeW(&d, inst.data(), CM_LOCATE_DEVNODE_NORMAL) ? L"" : ContainerId(d);
}

std::vector<InputDevice> ListInputDevices() {
    UINT n = 0;
    GetRawInputDeviceList(nullptr, &n, sizeof(RAWINPUTDEVICELIST));
    std::vector<RAWINPUTDEVICELIST> raw(n + 8);
    n = (UINT)raw.size();
    n = GetRawInputDeviceList(raw.data(), &n, sizeof(RAWINPUTDEVICELIST));
    std::vector<InputDevice> out;
    if (n == (UINT)-1) return out;
    for (UINT i = 0; i < n; i++) {
        const bool keyboard = raw[i].dwType == RIM_TYPEKEYBOARD;
        if (!keyboard && raw[i].dwType != RIM_TYPEMOUSE) continue;
        std::wstring inst = DeviceInstanceOf(RawPath(raw[i].hDevice));
        DEVINST d;
        if (inst.empty() || CM_Locate_DevNodeW(&d, inst.data(), CM_LOCATE_DEVNODE_NORMAL)) continue;
        std::wstring id = ContainerId(d);
        if (id.empty()) continue;
        const bool builtIn = !_wcsicmp(id.c_str(), kThisComputer);
        auto it = std::find_if(out.begin(), out.end(), [&](const InputDevice& x) { return x.id == id && (!builtIn || x.isKeyboard == keyboard); });
        if (it == out.end()) {
            InputDevice x;
            x.id = id;
            if (builtIn) x.name = keyboard ? L"Built-in keyboard" : L"Built-in touchpad";
            DEVINST up = d;
            for (int hop = 0; hop < 4 && !builtIn && !CM_Get_Parent(&up, up, 0) && ContainerId(up) == id; hop++) {
                std::wstring node = InstanceId(up);
                std::wstring name = PropString(up, Has(node, L"BTH") ? DEVPKEY_Device_FriendlyName : DEVPKEY_Device_BusReportedDeviceDesc);
                if (Has(node, L"\\DEV_") || !Has(node, L"BTH")) if (!name.empty()) x.name = name;   // the outermost name wins
                int b = PropByte(up, kBattery);
                if (b >= 0 && b <= 100) x.battery = b;
            }
            if (x.name.empty()) x.name = keyboard ? L"Keyboard" : L"Mouse";
            out.push_back(std::move(x));
            it = out.end() - 1;
        }
        (keyboard ? it->isKeyboard : it->isMouse) = true;
    }
    for (auto& x : out) {                         // gaming mice pose as keyboards too, and the other way round
        if (!x.isKeyboard || !x.isMouse) continue;
        std::wstring u = Upper(x.name);
        if (Has(u, L"MOUSE")) x.isKeyboard = false;
        else if (Has(u, L"KEYBOARD") || Has(u, L" KB")) x.isMouse = false;
    }
    return out;
}

std::wstring ModelName(uint16_t vid, uint16_t pid, const std::wstring& address) {
    // Clones that copy a Microsoft id and name; only their Bluetooth address range gives them away.
    static const struct { uint16_t vid, pid; const wchar_t* prefix; const wchar_t* name; } clones[] = {
        { 0x045E, 0x02FD, L"98B6EA", L"PLUS 6118 Controller" },
    };
    for (auto& c : clones) if (c.vid == vid && c.pid == pid && address.rfind(c.prefix, 0) == 0) return c.name;
    static const struct { uint16_t vid, pid; const wchar_t* name; } models[] = {
        { 0x054C, 0x0CE6, L"DualSense Controller" }, { 0x054C, 0x0DF2, L"DualSense Edge" }, { 0x054C, 0x05C4, L"DualShock 4" }, { 0x054C, 0x09CC, L"DualShock 4" },
        { 0x054C, 0x0268, L"DualShock 3" },
        { 0x045E, 0x028E, L"Xbox 360 Controller" }, { 0x045E, 0x02A1, L"Xbox 360 Wireless" }, { 0x045E, 0x0719, L"Xbox 360 Wireless" },
        { 0x045E, 0x02D1, L"Xbox One Controller" }, { 0x045E, 0x02DD, L"Xbox One Controller" }, { 0x045E, 0x02E3, L"Xbox Elite Controller" },
        { 0x045E, 0x02E0, L"Xbox One S Controller" }, { 0x045E, 0x02EA, L"Xbox One S Controller" }, { 0x045E, 0x02FD, L"Xbox One S Controller" }, { 0x045E, 0x0B20, L"Xbox One S Controller" },
        { 0x045E, 0x0B00, L"Xbox Elite Series 2" }, { 0x045E, 0x0B05, L"Xbox Elite Series 2" }, { 0x045E, 0x0B22, L"Xbox Elite Series 2" },
        { 0x045E, 0x0B0A, L"Xbox Adaptive Controller" }, { 0x045E, 0x0B0C, L"Xbox Adaptive Controller" }, { 0x045E, 0x0B21, L"Xbox Adaptive Controller" },
        { 0x045E, 0x0B12, L"Xbox Series X|S Controller" }, { 0x045E, 0x0B13, L"Xbox Series X|S Controller" },
        { 0x057E, 0x2009, L"Switch Pro Controller" }, { 0x057E, 0x2006, L"Joy-Con (left)" }, { 0x057E, 0x2007, L"Joy-Con (right)" }, { 0x18D1, 0x9400, L"Stadia Controller" },
    };
    for (auto& m : models) if (m.vid == vid && m.pid == pid) return m.name;
    return {};
}

void InvalidateDeviceCache() {
    std::lock_guard l(g_cacheLock);
    std::erase_if(g_leIsPad, [](auto& kv) { return !kv.second; });
}

// The model of a paired pad from its pairing record, so that it is known while the pad is off.
void AddModels(std::vector<Pad>& pads) {
    static std::map<std::wstring, std::wstring> known;
    static std::mutex lock;
    std::lock_guard l(lock);
    for (auto& p : pads) if (p.model.empty()) if (auto it = known.find(p.id); it != known.end()) p.model = it->second;
    if (std::none_of(pads.begin(), pads.end(), [](auto& p) { return p.addr && !known.count(p.id); })) return;
    for (auto* e : { L"BTHENUM", L"BTHLEDevice" }) {
        ULONG n = 0;
        if (CM_Get_Device_ID_List_SizeW(&n, e, CM_GETIDLIST_FILTER_ENUMERATOR) || !n) continue;
        std::vector<wchar_t> b(n + 1);
        if (CM_Get_Device_ID_ListW(e, b.data(), n, CM_GETIDLIST_FILTER_ENUMERATOR)) continue;
        for (wchar_t* q = b.data(); *q; q += wcslen(q) + 1) {
            const std::wstring id = Upper(q);
            uint16_t vid = 0, pid = 0;
            if ((!Has(id, L"{00001124") && !Has(id, L"{00001812")) || !ParseIds(id, vid, pid)) continue;
            for (auto& p : pads) if (p.addr && Has(id, p.id.c_str())) { known[p.id] = ModelName(vid, pid, p.id); if (p.model.empty()) p.model = known[p.id]; }
        }
    }
    for (auto& p : pads) if (p.addr) known.try_emplace(p.id, p.model);      // looked up once, found or not
}

Snapshot TakeSnapshot() {
    Snapshot s;
    std::vector<std::wstring> hidIds;
    AddBluetooth(s.pads, L"BTHENUM", Link::Classic, hidIds);
    AddBluetooth(s.pads, L"BTHLE", Link::LowEnergy, hidIds);
    AddHid(s.pads);
    AddModels(s.pads);
    s.radioOn = (bool)Handle(OpenRadio());
    std::stable_sort(s.pads.begin(), s.pads.end(), [](const Pad& a, const Pad& b) { return a.connected > b.connected; });
    return s;
}

// Report layouts follow the Linux hid-playstation driver.
bool ReadSonyBattery(const Pad& p, int& percent, bool& charging) {
    SonyPower w;
    if (!ReadSonyPower(p, w)) return false;
    charging = w.state == 1;
    percent = w.state == 2 ? 100 : std::min(w.level * 10 + 5, 100);
    return true;
}
bool ReadSonyPower(const Pad& p, SonyPower& out) {
    const SonyModel* model = SonyFromPath(p.hidPath);
    if (!model) return false;
    Handle h(CreateFileW(p.hidPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
    if (!h) return false;

    HIDP_CAPS caps{};
    PHIDP_PREPARSED_DATA pp;
    if (!HidD_GetPreparsedData(h.h, &pp)) return false;
    HidP_GetCaps(pp, &caps);
    HidD_FreePreparsedData(pp);

    const bool bt = p.link != Link::Usb;
    const BYTE wantId = !bt ? 0x01 : model->ds4 ? 0x11 : 0x31;
    const DWORD at = model->ds4 ? (bt ? 32 : 30) : (bt ? 54 : 53);
    std::vector<BYTE> buf(caps.InputReportByteLength);
    if (buf.size() <= at) return false;

    Handle ev(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    bool askedFull = !bt;
    for (ULONGLONG end = GetTickCount64() + 1000; GetTickCount64() < end;) {
        OVERLAPPED o{};
        o.hEvent = ev.h;
        DWORD got = 0;
        bool ok = ReadFile(h.h, buf.data(), (DWORD)buf.size(), nullptr, &o) || GetLastError() == ERROR_IO_PENDING;
        if (!ok) return false;
        if (WaitForSingleObject(ev.h, 150) != WAIT_OBJECT_0) CancelIoEx(h.h, &o);
        ok = GetOverlappedResult(h.h, &o, &got, TRUE);
        if (ok && got > at && buf[0] == wantId) {
            const BYTE st = buf[at], level = st & 0x0F;
            if (model->ds4) {
                out.cable = st & 0x10;
                out.state = !out.cable ? 0 : level < 11 ? 1 : 2;
            } else {
                out.state = st >> 4;                  // above 2 = temperature or voltage problem, not charging
                if (out.state > 2) out.state = 0;
                out.cable = out.state != 0 || (buf.size() > at + 1 && got > at + 1 && buf[at + 1] & 0x10);
            }
            out.level = std::min<int>(level, 10);
            return true;
        }
        if (!askedFull) {
            // Over Bluetooth a Sony pad starts in a reduced mode without battery data.
            // Reading its calibration report switches it to full reports.
            askedFull = true;
            std::vector<BYTE> f(caps.FeatureReportByteLength);
            if (f.empty()) return false;
            f[0] = 0x05;
            HidD_GetFeature(h.h, f.data(), (ULONG)f.size());
        }
    }
    return false;
}

// Classic Bluetooth only. For a Bluetooth LE pad Windows refuses both this request and XInput's
// power-off with ERROR_DEVICE_NOT_CONNECTED (checked with an Xbox pad, model 0B20).
bool DisconnectPad(const Pad& p) {
    if (p.link == Link::Usb || !p.addr) return false;
    Handle radio(OpenRadio());
    if (!radio) return false;
    uint64_t addr = p.addr;
    DWORD got = 0;
    DeviceIoControl(radio.h, IOCTL_BTH_DISCONNECT, &addr, sizeof addr, nullptr, 0, &got, nullptr);
    return WaitDisconnected(p, p.link == Link::Classic ? 2000 : 1200);     // low energy pads may ignore the request
}

namespace wde = winrt::Windows::Devices::Enumeration;

bool RemovePad(const Pad& p) {
    if (p.link == Link::Usb) return false;
    if (p.link == Link::Classic) {
        BLUETOOTH_ADDRESS a{};
        a.ullLong = p.addr;
        return BluetoothRemoveDevice(&a) == ERROR_SUCCESS;
    }
    try {
        auto dev = winrt::Windows::Devices::Bluetooth::BluetoothLEDevice::FromBluetoothAddressAsync(p.addr).get();
        if (!dev) return false;
        auto st = dev.DeviceInformation().Pairing().UnpairAsync().get().Status();
        return st == wde::DeviceUnpairingResultStatus::Unpaired || st == wde::DeviceUnpairingResultStatus::AlreadyUnpaired;
    } catch (...) { return false; }
}

// ---- pairing ----
namespace {
std::mutex g_scanLock;
wde::DeviceWatcher g_watcher{ nullptr };
struct Seen { wde::DeviceInformation info{ nullptr }; };
std::map<std::wstring, Seen> g_seen;
std::function<void(std::vector<Found>)> g_onChange;
uint64_t g_scanGen = 0;

bool LooksLikeController(const wde::DeviceInformation& i) {
    // Major/minor class are published as unsigned shorts/bytes depending on the build, so accept any integer.
    auto num = [&](const wchar_t* key) -> uint32_t {
        auto v = i.Properties().TryLookup(key).try_as<winrt::Windows::Foundation::IPropertyValue>();
        if (!v) return 0;
        try { return v.GetUInt32(); } catch (...) { return 0; }
    };
    uint32_t major = num(L"System.Devices.Aep.Bluetooth.Cod.Major"), minor = num(L"System.Devices.Aep.Bluetooth.Cod.Minor") & 0x0F;
    if (major == 5 && (minor == 1 || minor == 2)) return true;
    uint32_t look = num(L"System.Devices.Aep.Bluetooth.Le.Appearance");
    if (look == 0x03C3 || look == 0x03C4) return true;             // LE joystick / gamepad
    std::wstring n = Upper(std::wstring(i.Name()));
    for (auto* w : { L"CONTROLLER", L"GAMEPAD", L"DUALSENSE", L"DUALSHOCK", L"JOY-CON", L"8BITDO", L"XBOX" }) if (Has(n, w)) return true;
    return false;
}

void Publish(uint64_t gen) {
    std::vector<Found> out;
    std::function<void(std::vector<Found>)> cb;
    {
        std::lock_guard l(g_scanLock);
        if (gen != g_scanGen) return;
        for (auto& [id, s] : g_seen) if (LooksLikeController(s.info)) out.push_back({ id, s.info.Name().empty() ? L"Wireless controller" : std::wstring(s.info.Name()) });
        cb = g_onChange;
    }
    if (cb) cb(std::move(out));
}
} // namespace

void StartPairScan(std::function<void(std::vector<Found>)> onChange) {
    StopPairScan();
    try {
        auto w = wde::DeviceInformation::CreateWatcher(
            L"(System.Devices.Aep.ProtocolId:=\"{e0cbf06c-cd8b-4647-bb8a-263b43f0f974}\" OR "
            L"System.Devices.Aep.ProtocolId:=\"{bb7bb05e-5972-42b5-94fc-76eaa7084d49}\") AND "
            L"System.Devices.Aep.IsPaired:=System.StructuredQueryType.Boolean#False",
            { L"System.Devices.Aep.Bluetooth.Cod.Major", L"System.Devices.Aep.Bluetooth.Cod.Minor",
              L"System.Devices.Aep.Bluetooth.Le.Appearance", L"System.Devices.Aep.IsPaired" },
            wde::DeviceInformationKind::AssociationEndpoint);
        uint64_t gen;
        {
            std::lock_guard l(g_scanLock);
            gen = ++g_scanGen;
            g_seen.clear();
            g_onChange = std::move(onChange);
            g_watcher = w;
        }
        w.Added([gen](auto&&, wde::DeviceInformation const& i) {
            { std::lock_guard l(g_scanLock); if (gen != g_scanGen) return; g_seen[std::wstring(i.Id())] = { i }; }
            Publish(gen);
        });
        w.Updated([gen](auto&&, wde::DeviceInformationUpdate const& u) {
            {
                std::lock_guard l(g_scanLock);
                if (gen != g_scanGen) return;
                auto it = g_seen.find(std::wstring(u.Id()));
                if (it == g_seen.end()) return;
                it->second.info.Update(u);            // names and classes often arrive late
            }
            Publish(gen);
        });
        w.Removed([gen](auto&&, wde::DeviceInformationUpdate const& u) {
            { std::lock_guard l(g_scanLock); if (gen != g_scanGen) return; g_seen.erase(std::wstring(u.Id())); }
            Publish(gen);
        });
        w.Start();
    } catch (...) {}
}

void StopPairScan() {
    wde::DeviceWatcher w{ nullptr };
    {
        std::lock_guard l(g_scanLock);
        g_scanGen++;
        std::swap(w, g_watcher);
        g_onChange = nullptr;
        g_seen.clear();
    }
    try { if (w) w.Stop(); } catch (...) {}
}

bool PairDevice(const std::wstring& id, std::wstring& error) {
    try {
        auto info = wde::DeviceInformation::CreateFromIdAsync(id, nullptr, wde::DeviceInformationKind::AssociationEndpoint).get();
        auto custom = info.Pairing().Custom();
        // Controllers have no display or keys, so "just works" confirmation is the only kind accepted.
        // Anything asking for a PIN is not treated as a controller.
        auto token = custom.PairingRequested([](auto&&, wde::DevicePairingRequestedEventArgs const& a) { a.Accept(); });
        auto st = custom.PairAsync(wde::DevicePairingKinds::ConfirmOnly).get().Status();
        custom.PairingRequested(token);
        using S = wde::DevicePairingResultStatus;
        if (st == S::Paired || st == S::AlreadyPaired) return true;
        error = st == S::ConnectionRejected || st == S::RejectedByHandler ? L"The controller refused the connection"
              : st == S::AuthenticationTimeout || st == S::NotReadyToPair ? L"Not in pairing mode any more, try again"
              : L"Couldn't pair, try again";
    } catch (...) { error = L"The controller went out of range"; }
    return false;
}
