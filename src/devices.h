// Controller discovery, battery, disconnect, remove and pairing. No UI in here.
#pragma once
#include <winsock2.h>
#include <windows.h>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

enum class Link { Classic, LowEnergy, Usb };

struct Pad {
    std::wstring id;         // Bluetooth address (12 hex digits, upper case) or USB instance id
    std::wstring name;
    Link link = Link::Usb;
    uint64_t addr = 0;
    bool connected = false;
    int battery = -1;        // percent, -1 = unknown. When !connected this is the last known value.
    bool charging = false;
    std::wstring hidPath;    // set for Sony pads that are connected
    std::wstring model;      // what it really is, when known; otherwise use name
    bool cable = false;      // power cable plugged in (also while playing over Bluetooth)
    bool full = false;       // plugged in and fully charged
    bool benched = false;    // still on, but taken out of play by the user
    std::wstring instance2;  // the USB side of a pad that is also connected over Bluetooth
    std::wstring instance;   // HID device instance id while connected, any controller
    bool kbm = false;        // a keyboard & mouse player rather than a controller
    std::wstring keyboard, mouse, keyboardName, mouseName;   // container ids and names, kbm only
};

struct InputDevice {         // one physical keyboard or mouse, however many interfaces it has
    std::wstring id, name;   // id = container id
    bool isKeyboard = false, isMouse = false;
    int battery = -1;
};

struct Snapshot {
    std::vector<InputDevice> inputs;   // filled by ListInputDevices when needed
    std::vector<Pad> pads;
    bool radioOn = false;
};

struct Found {               // an unpaired controller seen while pairing
    std::wstring id, name;
};

// Fast: configuration manager properties only, never opens a device.
Snapshot TakeSnapshot();
std::vector<InputDevice> ListInputDevices();
// The physical device behind a raw input handle, or empty.
std::wstring InputDeviceId(HANDLE rawDevice);
std::wstring DeviceInstanceOf(const std::wstring& interfacePath);
// Forget cached "this LE device is not a controller" answers (call when HID devices change).
void InvalidateDeviceCache();
// Sony pads only report battery inside their input reports. Blocks up to ~1 s, call off the UI thread.
struct SonyPower { int level = 0, state = 0; bool cable = false; };   // level 0..10, state 0 on battery, 1 charging, 2 full
bool ReadSonyPower(const Pad& p, SonyPower& out);
bool ReadSonyBattery(const Pad& p, int& percent, bool& charging);
std::wstring ModelName(uint16_t vid, uint16_t pid, const std::wstring& address);

// Returns true once Windows reports the pad as disconnected.
bool DisconnectPad(const Pad& p);
bool RemovePad(const Pad& p);

// Pairing. Callbacks arrive on thread-pool threads.
void StartPairScan(std::function<void(std::vector<Found>)> onChange);
void StopPairScan();
bool PairDevice(const std::wstring& id, std::wstring& error);
