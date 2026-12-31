// PlayStation controller features: light bar, player lights and button mapping.
#pragma once
#include "devices.h"
#include "vpad.h"
#include <array>
#include <map>

enum PadButton {
    B_CROSS, B_CIRCLE, B_SQUARE, B_TRIANGLE, B_L1, B_R1, B_L2, B_R2, B_L3, B_R3,
    B_CREATE, B_OPTIONS, B_UP, B_DOWN, B_LEFT, B_RIGHT, B_TOUCHPAD, B_PS, B_MUTE, B_COUNT
};
extern const wchar_t* const kButtonNames[B_COUNT];

// A mapping is a virtual key (mouse buttons included) plus modifier bits. 0 = not mapped.
constexpr uint32_t MAP_CTRL = 0x10000, MAP_SHIFT = 0x20000, MAP_ALT = 0x40000;
constexpr uint32_t MAP_PAD = 0x80000;        // the low byte is another PadButton instead of a key
// Combinations: up to three keys in the low bytes with Ctrl 1, Shift 2, Alt 4, Win 8 above them, or a bit per PadButton.
constexpr uint32_t MAP_KEYS = 0x40000000, MAP_PADS = 0x80000000;
constexpr uint32_t PadsOf(uint32_t m) { return m & MAP_PADS ? m & 0x7FFFF : !(m & MAP_KEYS) && m & MAP_PAD ? 1u << (m & 0x1F) : 0; }   // 0 = it types keys
std::vector<WORD> KeysOf(uint32_t m);        // in the order they are pressed
std::wstring MappingName(uint32_t m);

struct Extras {                  // things a running reader does besides buttons
    bool touchMouse = false;     // touchpad moves the pointer, its click clicks
    int gyro = 0;                // 0 off, 1 mouse, 2 right stick
    bool gyroAim = true;         // only while L2 is held
    int gyroSpeed = 50;          // 1..100
    int dead = 0;                // stick dead zone, percent
    int idle = 0;                // disconnect after this many minutes without input
    bool Any() const { return touchMouse || gyro || idle; }
};
struct Haptics {
    int strength = 100;          // vibration, percent
    bool accurate = false;       // DualSense's newer motor emulation
    bool triggers = false;       // vibrate the triggers along with the motors
    int trigger[2] = {};         // L2, R2: 0 off, 1 resistance, 2 click, 3 buzz
    int power = 5;               // 1..8, for the trigger effects
    bool operator==(const Haptics&) const = default;
};
struct PadConfig {
    std::wstring name;           // given by the user
    int light = 0;               // 0 = controller default, 1 = fixed colour, 2 = follows the battery level, 3 = rainbow
    Extras extra;
    Haptics haptics;
    int hue = 210;               // 0..359, 360 = white
    int bright = 60;             // 0..100
    bool playerLights = true;
    bool takeOver = false;       // hide the pad from everything but this app
    bool play = false;           // keyboard & mouse players: currently acting as a controller
    int speed = 50;              // and how far mouse movement pushes the stick
    std::array<int16_t, 4> center{};     // where the sticks rest (lx, ly, rx, ry); all 0 = not corrected
    std::array<uint32_t, B_COUNT> map{};
    bool AnyMapping() const { for (auto m : map) if (m) return true; return false; }
};
PadConfig LoadConfig(const std::wstring& id);
void SaveConfig(const std::wstring& id, const PadConfig& c);

struct Rgb { uint8_t r, g, b; };
Rgb HueColor(int hue, int bright);
Rgb LightColor(const PadConfig& c, int battery);

bool IsSony(const Pad& p);
bool IsXbox(const Pad& p);
// player 0 leaves the player lights dark. setLight=false leaves the light bar alone.
// firstTime ends the pad's start-up light animation; needed once per connection, before the first colour.
bool SendLights(const Pad& p, bool setLight, Rgb c, int player, bool firstTime);

// Starts and stops one reader per connected pad that has mappings or a virtual controller.
// slots: pad id -> virtual controller. Call from one thread only.
void SyncMappings(const std::vector<Pad>& pads, const std::map<std::wstring, PadConfig>& configs, const std::map<std::wstring, int>& slots);
void StopMappings();
// Called from reader threads: battery state changed, or the pad has been idle for as long as the user allows.
// While learning, button presses go to this callback and nowhere else.
void OnPadButton(std::function<void(const std::wstring& id, int button, bool down)> f);
void LearnButtons(bool on);
void OnPadEvents(std::function<void(const std::wstring& id)> power, std::function<void(const std::wstring& id)> idle);
bool SendTriggers(const Pad& p, const Haptics& h);          // DualSense only
bool TestVibration(const Pad& p, const Haptics& h);         // half a second; blocks
struct Animated { Pad pad; int bright; int player; };
void SyncRainbow(const std::vector<Animated>& pads);
// Where the sticks of a pad with a running reader are now, uncorrected. Same thread as SyncMappings.
bool ReadSticks(const std::wstring& id, std::array<int16_t, 4>& at);

// Takeover uses the HidHide driver, when it is installed. Only entries added here are ever removed.
bool TakeOverAvailable();
void SyncTakeOver(const std::vector<std::wstring>& deviceInstances);   // empty = give everything back

// Exposed for tests.
int VibrationsSent();                          // to PlayStation controllers
struct PadState { uint32_t buttons = 0; uint8_t lt = 0, rt = 0; int16_t lx = 0, ly = 0, rx = 0, ry = 0; };
PadState DecodeState(const uint8_t* common, bool ds4);
void Recenter(PadState& s, const std::array<int16_t, 4>& center);
XReport MapToReport(const PadState& s, const std::array<uint32_t, B_COUNT>& map);   // buttons mapped to keys are left out
std::vector<uint8_t> BuildRumbleReport(bool ds4, bool bluetooth, uint8_t large, uint8_t small_, uint8_t seq, bool accurate = false);
void TriggerEffect(uint8_t* out11, int mode, int power);
struct Touch { bool down = false; uint8_t id = 0; int x = 0, y = 0; };
struct Motion { int16_t pitch = 0, yaw = 0, roll = 0; Touch touch[2]; };
Motion DecodeMotion(const uint8_t* common, bool ds4);
void ApplyDeadZone(PadState& s, int percent);
void Fire(uint32_t mapping, bool down);
uint32_t DecodeButtons(const uint8_t* common, bool ds4);
std::vector<uint8_t> BuildLightReport(bool ds4, bool bluetooth, bool setup, bool setLight, Rgb c, int player, uint8_t seq);
