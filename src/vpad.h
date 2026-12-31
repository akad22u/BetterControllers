// Virtual Xbox controllers (ViGEmBus driver). Slot 0 is player 1, slot 1 player 2, and so on.
// Slots stay plugged in while the player order changes; only the routing behind them moves.
#pragma once
#include <windows.h>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

struct XReport {                 // same layout as XINPUT_GAMEPAD
    uint16_t buttons = 0;
    uint8_t lt = 0, rt = 0;
    int16_t lx = 0, ly = 0, rx = 0, ry = 0;
    bool operator==(const XReport&) const = default;
};
enum : uint16_t {
    X_UP = 0x0001, X_DOWN = 0x0002, X_LEFT = 0x0004, X_RIGHT = 0x0008, X_MENU = 0x0010, X_VIEW = 0x0020,
    X_LS = 0x0040, X_RS = 0x0080, X_LB = 0x0100, X_RB = 0x0200, X_GUIDE = 0x0400, X_A = 0x1000, X_B = 0x2000, X_X = 0x4000, X_Y = 0x8000
};

bool VirtualAvailable();                        // is the driver there and speaking our version?
bool SetVirtualCount(int n);                    // plugs or unplugs so that exactly n controllers exist (0..4)
int VirtualCount();
int VirtualIndex(int slot);                     // XInput user index Windows gave it, -1 if unknown
void SubmitVirtual(int slot, const XReport& r); // cheap when nothing changed; safe from any thread
// Called from a driver thread when a game changes the vibration of a slot.
void OnVirtualRumble(std::function<void(int slot, uint8_t large, uint8_t small_)> f);

// Keyboard & mouse as a controller
struct KbmInput {
    std::wstring id, keyboard, mouse;           // player id and device container ids
    int slot = -1, speed = 50;
    bool operator==(const KbmInput&) const = default;
};
void SyncKbm(const std::vector<KbmInput>& players);
void KbmReregister();                           // raw input has one owner per process; call after borrowing it

// Pure logic, exposed for tests.
struct KbmState { bool keys[256] = {}; bool left = false, right = false, middle = false; float mx = 0, my = 0; };
XReport KbmToReport(const KbmState& s);
