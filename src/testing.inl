// Test build only (build.bat test). Fake data goes into the UI; TakeSnapshot timings use real devices.
double Now() { LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return 1000.0 * c.QuadPart / f.QuadPart; }

void SaveBmp(const std::wstring& path) {              // draws the window's content into a bitmap file
    if (V->window) { V->cw = 900; V->ch = 640; }
    RECT rc{ 0, 0, Px(V->window ? V->cw : V->w), Px(V->window ? V->ch : ContentHeight()) };
    BITMAPINFO bi{ { sizeof(BITMAPINFOHEADER), rc.right, -rc.bottom, 1, 32, BI_RGB } };
    void* px; HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP b = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &px, nullptr, 0);
    SelectObject(dc, b);
    EnsureTarget(); g_rt->BindDC(dc, &rc); g_rt->SetDpi((float)V->dpi, (float)V->dpi); g_rt->BeginDraw(); Draw(); g_rt->EndDraw(); GdiFlush();
    DWORD n = rc.right * rc.bottom * 4;
    BITMAPFILEHEADER fh{ 0x4D42, 54 + n, 0, 0, 54 };
    FILE* f; _wfopen_s(&f, path.c_str(), L"wb");
    fwrite(&fh, 14, 1, f); fwrite(&bi.bmiHeader, 40, 1, f); fwrite(px, n, 1, f); fclose(f);
    DeleteDC(dc); DeleteObject(b);
}

// "live <file>" reads real pads; "drop <file> <name part>" disconnects the matching one.
int RunLive(const std::wstring& cmd) {
    std::wstring rest = cmd.substr(5), want;
    if (size_t bar = rest.find(L'|'); bar != std::wstring::npos) { want = rest.substr(bar + 1); rest.resize(bar); }
    FILE* out; _wfopen_s(&out, rest.c_str(), L"w");
    if (!out) return 1;
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    for (auto& p : TakeSnapshot().pads) {
        fprintf(out, "%ls | link=%d connected=%d battery=%d hid=%d\n", p.name.c_str(), (int)p.link, p.connected, p.battery, !p.hidPath.empty());
        if (want.empty()) {
            if (p.hidPath.empty()) continue;
            for (int i = 0; i < 3; i++) {
                int pct = -1; bool chg = false; double t = Now();
                bool ok = ReadSonyBattery(p, pct, chg);
                DWORD e = GetLastError();
                fprintf(out, "  sony battery ok=%d %d%% charging=%d in %.1f ms (last error %lu)\n", ok, pct, chg, Now() - t, e);
            }
        } else if (p.connected && p.name.find(want) != std::wstring::npos) {
            double t = Now();
            bool ok = DisconnectPad(p);
            fprintf(out, "  disconnect ok=%d in %.0f ms\n", ok, Now() - t);
        }
    }
    fclose(out);
    return 0;
}

int g_f24 = 0;
LRESULT CALLBACK CountF24(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && (((KBDLLHOOKSTRUCT*)lp)->scanCode == (MapVirtualKeyW(VK_F24, MAPVK_VK_TO_VSC) & 0xFF)) && (((KBDLLHOOKSTRUCT*)lp)->flags & LLKHF_INJECTED)) { if (wp == WM_KEYDOWN) g_f24++; return 1; }
    return CallNextHookEx(nullptr, code, wp, lp);
}
// "sense <file>": checks a real DualSense with its own sensors while it vibrates and as trigger effects change.
int RunSense(const std::wstring& file) {
    FILE* out; _wfopen_s(&out, file.c_str(), L"w");
    if (!out) return 1;
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    for (auto& p : TakeSnapshot().pads) {
        if (!p.connected || p.hidPath.empty()) continue;
        SonyPower w;
        const bool okp = ReadSonyPower(p, w);
        fprintf(out, "%ls link=%d cable=%d power ok=%d level=%d state=%d plugged=%d\n", p.name.c_str(), (int)p.link, p.cable, okp, w.level, w.state, w.cable);
        const bool bt = p.link != Link::Usb;
        HANDLE h = CreateFileW(p.hidPath.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) { fprintf(out, "can't open: %lu\n", GetLastError()); continue; }
        std::vector<uint8_t> b(600);
        HIDP_CAPS caps{}; PHIDP_PREPARSED_DATA pp; if (HidD_GetPreparsedData(h, &pp)) { HidP_GetCaps(pp, &caps); HidD_FreePreparsedData(pp); }
        auto measure = [&](const char* what, int ms) {
            HidD_FlushQueue(h);
            double sum[3] = {}, sq[3] = {}; int n = 0; uint8_t l = 0, r = 0, fx = 0; Motion m{};
            for (double e = Now() + ms; Now() < e;) {
                DWORD got = 0;
                if (!ReadFile(h, b.data(), caps.InputReportByteLength, &got, nullptr)) { fprintf(out, "read failed %lu\n", GetLastError()); return; }
                if (b[0] != (bt ? 0x31 : 0x01)) continue;
                const uint8_t* c = b.data() + (bt ? 2 : 1);
                for (int i = 0; i < 3; i++) { const double v = (int16_t)(c[21 + 2 * i] | c[22 + 2 * i] << 8); sum[i] += v; sq[i] += v * v; }
                r = c[41]; l = c[42]; fx = c[47]; m = DecodeMotion(c, false); n++;
            }
            double shake = 0;
            for (int i = 0; i < 3 && n; i++) shake += std::max(0., sq[i] / n - sum[i] / n * sum[i] / n);
            fprintf(out, "%-26s reports=%d shake=%.0f  L2=%02x R2=%02x effect=%02x  gyro %d %d %d\n", what, n, std::sqrt(shake), l, r, fx, m.pitch, m.yaw, m.roll);
        };
        const PadConfig saved = LoadConfig(p.id);
        measure("still", 500);
        for (int mode = 0; mode < 3; mode++) {
            Haptics x; x.accurate = mode == 1; x.strength = mode == 2 ? 30 : 100;
            bool ok = false;
            std::thread t([&] { ok = TestVibration(p, x); });
            measure(mode == 0 ? "vibration" : mode == 1 ? "finer vibration" : "vibration at 30%", 480);
            t.join();
            fprintf(out, "   sent=%d\n", ok);
            Sleep(300);
            measure("  after it stops", 300);
        }
        for (int mode : { 1, 2, 3, 0 }) {
            Haptics x; x.trigger[0] = x.trigger[1] = mode;
            const bool ok = SendTriggers(p, x);
            Sleep(150);
            char t[40]; sprintf_s(t, "triggers mode %d sent=%d", mode, ok);
            measure(t, 200);
        }
        SendTriggers(p, saved.haptics);
        CloseHandle(h);
    }
    fclose(out);
    return 0;
}
// "power <file>": the raw bytes around a DualSense's battery status, only listening.
int RunPower(const std::wstring& file) {
    FILE* out; _wfopen_s(&out, file.c_str(), L"w");
    if (!out) return 1;
    for (auto& p : TakeSnapshot().pads) {
        fprintf(out, "%ls link=%d connected=%d cable=%d hid=%d\n", p.name.c_str(), (int)p.link, p.connected, p.cable, !p.hidPath.empty());
        SonyPower w;
        if (p.hidPath.empty() || !ReadSonyPower(p, w)) continue;
        fprintf(out, "  level=%d state=%d plugged=%d\n", w.level, w.state, w.cable);
        const bool bt = p.link != Link::Usb;
        HANDLE h = CreateFileW(p.hidPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        HIDP_CAPS caps{}; PHIDP_PREPARSED_DATA pp; if (HidD_GetPreparsedData(h, &pp)) { HidP_GetCaps(pp, &caps); HidD_FreePreparsedData(pp); }
        std::vector<uint8_t> b(std::max<size_t>(caps.InputReportByteLength, 64));
        std::map<std::string, int> seen;
        for (double e = Now() + 4000; Now() < e;) {
            DWORD got = 0;
            if (!ReadFile(h, b.data(), caps.InputReportByteLength, &got, nullptr)) break;
            if (b[0] != (bt ? 0x31 : 0x01)) continue;
            const uint8_t* c = b.data() + (bt ? 2 : 1);
            char t[64]; sprintf_s(t, "power=%02x plug=%02x next=%02x", c[52], c[53], c[54]); seen[t]++;
        }
        for (auto& [t, n] : seen) fprintf(out, "  %s  x%d\n", t.c_str(), n);
        CloseHandle(h);
    }
    fclose(out);
    return 0;
}
// "feat <file>": cycles the lights of a real DualSense while every button is mapped to F24.
int RunFeatures(const std::wstring& file) {
    FILE* out; _wfopen_s(&out, file.c_str(), L"w");
    if (!out) return 1;
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    LoadOrder();
    auto pads = TakeSnapshot().pads;
    Arrange(pads);
    HHOOK hook = SetWindowsHookExW(WH_KEYBOARD_LL, CountF24, GetModuleHandleW(nullptr), 0);
    auto pump = [](int ms) { MSG m; for (double e = Now() + ms; Now() < e; MsgWaitForMultipleObjects(0, nullptr, FALSE, 10, QS_ALLINPUT)) while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m); };
    Fire(VK_F24, true); Fire(VK_F24, false); pump(200);
    fprintf(out, "key output reaches Windows: %d\n", g_f24);
    g_f24 = 0;
    int player = 0;
    for (auto& p : pads) {
        if (!p.connected) continue;
        player++;
        fprintf(out, "P%d %ls battery=%d hid=%d\n", player, p.name.c_str(), p.battery, !p.hidPath.empty());
        if (p.hidPath.empty()) continue;
        PadConfig saved = LoadConfig(p.id), all;
        fprintf(out, "  saved: light=%d hue=%d bright=%d player=%d mapped=%d\n", saved.light, saved.hue, saved.bright, saved.playerLights, saved.AnyMapping());
        all.map.fill(VK_F24);
        SyncMappings({ p }, { { p.id, all } }, {});
        const Rgb c[] = { { 255, 0, 0 }, { 0, 255, 0 }, { 0, 0, 255 }, { 255, 255, 255 } };
        for (int round = 0; round < 2; round++) for (int i = 0; i < 4; i++) {
            double t = Now(); bool ok = SendLights(p, true, c[i], i + 1, !round && !i);
            fprintf(out, "  light %d,%d,%d + player %d: sent=%d in %.1f ms\n", c[i].r, c[i].g, c[i].b, i + 1, ok, Now() - t);
            pump(2500);
        }
        fprintf(out, "  mapped presses seen: %d\n", g_f24);
        // Raw look at the input reports, to check the decoder against a real pad
        HANDLE h = CreateFileW(p.hidPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            BYTE r[1024]; DWORD got; int n = 0; double t = Now();
            while (n < 100 && Now() - t < 2000 && ReadFile(h, r, 78, &got, nullptr)) n++;
            fprintf(out, "  %d reports in %.0f ms, id %02X, buttons now %05X\n", n, Now() - t, r[0], DecodeButtons(r + (p.link == Link::Usb ? 1 : 2), false));
            CloseHandle(h);
        }
        StopMappings();
        bool ok = SendLights(p, true, LightColor(saved, p.battery), saved.playerLights ? std::min(player, 4) : 0, false);
        fprintf(out, "  restored=%d\n", ok);
    }
    UnhookWindowsHookEx(hook);
    fclose(out);
    return 0;
}

// "drag <file>": reorders two fake pads through the real message handling.
int RunDrag(const std::wstring& file) {
    FILE* out; _wfopen_s(&out, file.c_str(), L"w");
    if (!out) return 1;
    Pad a; a.id = L"A"; a.name = L"DualSense Wireless Controller"; a.connected = true;
    Pad b; b.id = L"B"; b.name = L"Xbox Wireless Controller"; b.connected = true;
    g_snap.pads = { a, b }; g_snap.radioOn = true; g_haveSnap = true; g_order = { L"A", L"B" };
    Place(true); UpdateWindow(g_wnd);
    float s = V->dpi / 96.f;
    auto at = [&](float y) { return MAKELPARAM((int)(150 * s), (int)(y * s)); };
    auto say = [&](const char* w) { fprintf(out, "%s: act=%d moved=%d dy=%.0f capture=%d hits=%zu order=%ls%ls\n", w, (int)g_drag.act, g_drag.moved, g_drag.dy, GetCapture() == g_wnd, V->hits.size(), g_snap.pads[0].id.c_str(), g_snap.pads[1].id.c_str()); };
    fprintf(out, "hit at row 1: %d\n", HitTest(at(84)));
    SendMessageW(g_wnd, WM_LBUTTONDOWN, MK_LBUTTON, at(84)); say("down");
    for (float y : { 88.f, 100.f, 120.f, 148.f }) { SendMessageW(g_wnd, WM_MOUSEMOVE, MK_LBUTTON, at(y)); UpdateWindow(g_wnd); say("move"); }
    SendMessageW(g_wnd, WM_LBUTTONUP, 0, at(148)); say("up");
    fprintf(out, "page=%d (0 = still on the list)\n", (int)g_page);
    fclose(out);
    return 0;
}

constexpr DWORD GET_APPS = (DWORD)CTL_CODE(0x8001, 2048, METHOD_BUFFERED, FILE_READ_DATA), GET_DEVICES = (DWORD)CTL_CODE(0x8001, 2050, METHOD_BUFFERED, FILE_READ_DATA), GET_ACTIVE = (DWORD)CTL_CODE(0x8001, 2052, METHOD_BUFFERED, FILE_READ_DATA);
using Names = std::vector<std::wstring>;
using takeover::GetNames; using takeover::OpenHidHide;
// "take <file>": hides the real DualSense, asks the probe to open it, then gives it back.
int RunTakeOver(const std::wstring& file) {
    FILE* out; _wfopen_s(&out, file.c_str(), L"w");
    if (!out) return 1;
    auto state = [&](const char* when) {
        HANDLE h = OpenHidHide(); Names d, a; BOOLEAN on = 0; DWORD got;
        if (h == INVALID_HANDLE_VALUE) { fprintf(out, "%s: no driver\n", when); return; }
        GetNames(h, GET_DEVICES, d); GetNames(h, GET_APPS, a); DeviceIoControl(h, GET_ACTIVE, nullptr, 0, &on, 1, &got, nullptr); CloseHandle(h);
        fprintf(out, "%s: active=%d devices=%zu apps=%zu\n", when, on, d.size(), a.size());
        for (auto& x : d) fprintf(out, "   device %ls\n", x.c_str());
        for (auto& x : a) fprintf(out, "   app %ls\n", x.c_str());
        fflush(out);
    };
    state("start");                               // round trip with a device that doesn't exist
    SyncTakeOver({ L"HID\\CONTROLLERS_TEST\\1" }); state("test entry added");
    SyncTakeOver({}); state("test entry removed");
    for (auto& p : TakeSnapshot().pads) {
        if (p.hidPath.empty()) continue;
        auto others = [&](const char* when) {
            wchar_t probe[600]; GetEnvironmentVariableW(L"OPENTEST", probe, 600);
            std::wstring run = std::wstring(L"\"") + probe + L"\" \"" + p.hidPath + L"\"";
            STARTUPINFOW si{ sizeof si }; PROCESS_INFORMATION pi{}; DWORD code = 99;
            if (CreateProcessW(nullptr, run.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) { WaitForSingleObject(pi.hProcess, 5000); GetExitCodeProcess(pi.hProcess, &code); CloseHandle(pi.hProcess); CloseHandle(pi.hThread); }
            int pct = 0; bool chg = false;
            fprintf(out, "%s: another program opening it -> %lu (0 = opened), this app reads battery -> %d\n", when, code, ReadSonyBattery(p, pct, chg));
        };
        state("before"); others("before");
        SyncTakeOver({ DeviceInstanceOf(p.hidPath) }); state("taken over"); others("taken over");
        SyncTakeOver({}); state("given back"); others("given back");
    }
    fclose(out);
    return 0;
}

// "virt <file>": the whole path with a real DualSense, a stand-in Xbox pad plugged by another process (always
// holding A with the left stick at 12345) and a keyboard & mouse player, checked through XInput like a game would.
int RunVirtual(const std::wstring& file) {
    FILE* out; _wfopen_s(&out, file.c_str(), L"w");
    if (!out) return 1;
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    auto show = [&](const char* when) {
        fprintf(out, "%s: %d virtual\n", when, VirtualCount());
        for (DWORD i = 0; i < 4; i++) {
            XINPUT_STATE s{};
            if (XInputGetState(i, &s)) continue;
            int slot = -1; for (int k = 0; k < 4; k++) if (VirtualIndex(k) == (int)i) slot = k;
            fprintf(out, "   XInput %lu = %s%d  buttons=%04X lx=%d ly=%d packet=%lu\n", i, slot < 0 ? "real/other " : "player ", slot + 1, s.Gamepad.wButtons, s.Gamepad.sThumbLX, s.Gamepad.sThumbLY, s.dwPacketNumber);
        }
        fflush(out);
    };
    XINPUT_GAMEPAD ref{};                        // what the one real (or stand-in) Xbox pad is doing
    for (DWORD i = 0; i < 4; i++) { XINPUT_STATE q{}; if (!XInputGetState(i, &q)) { ref = q.Gamepad; break; } }
    fprintf(out, "Xbox pad rests at %d,%d buttons %04X\n", ref.sThumbLX, ref.sThumbLY, ref.wButtons);
    auto stand = [&](int slot) { XINPUT_STATE s{}; return VirtualIndex(slot) >= 0 && !XInputGetState(VirtualIndex(slot), &s) && s.Gamepad.wButtons == ref.wButtons && std::abs(s.Gamepad.sThumbLX - ref.sThumbLX) < 3000 && std::abs(s.Gamepad.sThumbLY - ref.sThumbLY) < 5000; };
    auto check = [&](bool ok, const char* what) { fprintf(out, "%s: %s\n", ok ? "ok    " : "FAILED", what); fflush(out); };
    show("before");
    auto snap = [&] { Snapshot s; for (auto& p : TakeSnapshot().pads) if (!p.hidPath.empty()) s.pads.push_back(p); return s; };
    Snapshot s = snap();
    if (ref.wButtons) check([] { for (auto& p : TakeSnapshot().pads) if (p.link == Link::Usb) return false; return true; }(), "stand-in is recognised as virtual and not listed");
    if (s.pads.empty()) { fprintf(out, "no DualSense connected\n"); fclose(out); return 1; }
    const std::wstring ds = s.pads[0].id;
    g_cfg[ds] = LoadConfig(ds); g_cfg[ds].map = {}; g_cfg[ds].light = 0;
    Pad x; x.id = L"X"; x.name = L"Xbox Wireless Controller"; x.link = Link::LowEnergy; x.connected = true; g_cfg[L"X"] = {};
    Pad k; k.id = L"K"; k.kbm = true; k.connected = true; k.keyboard = k.mouse = L"none"; g_cfg[L"K"] = {}; g_cfg[L"K"].play = true;
    auto apply = [&](std::vector<std::wstring> order) { g_order = order; Snapshot n = snap(); n.pads.push_back(x); n.pads.push_back(k); double t = Now(); ApplyFeatures(n); double took = Now() - t; Sleep(400); return took; };
    fprintf(out, "plug three: %.0f ms\n", apply({ ds, L"X", L"K" })); show("DualSense, Xbox, keyboard");
    check(VirtualCount() == 3 && VirtualIndex(0) < VirtualIndex(1) && VirtualIndex(1) < VirtualIndex(2), "three virtual controllers, numbered in player order");
    { XINPUT_STATE q{}; XInputGetState(VirtualIndex(2), &q); XINPUT_GAMEPAD z{}; check(!memcmp(&q.Gamepad, &z, sizeof z), "an unused player is perfectly still"); }
    check(stand(1) && !stand(0), "Xbox pad drives player 2 only");
    fprintf(out, "reorder: %.0f ms\n", apply({ L"X", ds, L"K" })); show("Xbox first");
    check(stand(0) && !stand(1), "after reordering it drives player 1 only");
    { XINPUT_STATE q{}; XINPUT_GAMEPAD z{};
      apply({ ds, L"K", L"X" }); g_cfg[L"K"].play = false; apply({ ds, L"X", L"K" }); XInputGetState(VirtualIndex(2), &q);
      check(!memcmp(&q.Gamepad, &z, sizeof z) && stand(1), "a paused keyboard player inherits nothing from the pad that left its slot");
      CenterSticks(L"X"); apply({ L"X", ds, L"K" }); XInputGetState(VirtualIndex(0), &q);
      check(q.Gamepad.sThumbLX == 0 && q.Gamepad.sThumbLY == 0 && q.Gamepad.sThumbRY == 0 && q.Gamepad.wButtons == ref.wButtons, "a stick resting off centre is still after recentering");
      g_cfg[L"X"].center = {}; g_cfg[L"K"].play = true; apply({ L"X", ds, L"K" }); check(stand(0), "undo brings the raw stick back"); }
    XINPUT_STATE a{}, b{}; XInputGetState(VirtualIndex(1), &a); Sleep(3000); XInputGetState(VirtualIndex(1), &b);
    fprintf(out, "DualSense report changes seen by a game in 3 s: %lu\n", b.dwPacketNumber - a.dwPacketNumber);
    SwapButtons(g_cfg[L"X"], B_CROSS, B_TRIANGLE); apply({ L"X", ds, L"K" });
    XInputGetState(VirtualIndex(0), &a); if (ref.wButtons) check(a.Gamepad.wButtons == 0x8000, "swap A and Y: the game sees Y");
    g_cfg[L"X"].map = {}; g_cfg[L"X"].map[B_CROSS] = VK_F24; apply({ L"X", ds, L"K" });
    XInputGetState(VirtualIndex(0), &a); if (ref.wButtons) check(a.Gamepad.wButtons == 0, "A mapped to a key: the game sees nothing");
    int sent = VibrationsSent(); XINPUT_VIBRATION v{ 40000, 40000 }; XInputSetState(VirtualIndex(1), &v); Sleep(400); v = {}; XInputSetState(VirtualIndex(1), &v); Sleep(300);
    check(VibrationsSent() >= sent + 2, "vibration reaches the DualSense");
    wchar_t probe[600] = {}; GetEnvironmentVariableW(L"OPENTEST", probe, 600);
    auto others = [&] {
        std::wstring run = std::wstring(L"\"") + probe + L"\" \"" + s.pads[0].hidPath + L"\"";
        STARTUPINFOW si{ sizeof si }; PROCESS_INFORMATION pi{}; DWORD code = 99;
        if (CreateProcessW(nullptr, run.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) { WaitForSingleObject(pi.hProcess, 5000); GetExitCodeProcess(pi.hProcess, &code); CloseHandle(pi.hProcess); CloseHandle(pi.hThread); }
        return code;
    };
    DWORD hidden = others(); fprintf(out, "another program opening the DualSense: %lu\n", hidden); check(hidden != 0 && hidden != 99, "real DualSense is hidden from other programs");
    double lat[200]; int n = 0;                  // submit to XInput, as a game reads it
    StopMappings();
    for (int i = 0; i < 200; i++) { XReport r; r.lx = (int16_t)(1000 + i); double t = Now(); SubmitVirtual(0, r); XINPUT_STATE q{}; do XInputGetState(VirtualIndex(0), &q); while (q.Gamepad.sThumbLX != r.lx && Now() - t < 100); lat[n++] = Now() - t; }
    std::sort(lat, lat + n); fprintf(out, "input to game: median %.2f ms, worst %.2f ms\n", lat[n / 2], lat[n - 1]);
    SyncKbm({}); double t = Now(); SetVirtualCount(0); SyncTakeOver({}); fprintf(out, "unplug all: %.0f ms\n", Now() - t); Sleep(500); show("after");
    check(others() == 0, "DualSense is given back");
    fclose(out);
    return 0;
}

// "rest <file>": lets this program see hidden pads for a moment and logs every controller's sticks for 12 s.
int RunRest(const std::wstring& file) {
    FILE* out; _wfopen_s(&out, file.c_str(), L"w");
    if (!out) return 1;
    SyncTakeOver({ L"HID\\CONTROLLERS_TEST\\1" });
    struct CapsEx { XINPUT_CAPABILITIES c; WORD vid, pid, ver, pad; DWORD x; };
    auto cap = (DWORD(WINAPI*)(DWORD, DWORD, DWORD, CapsEx*))GetProcAddress(LoadLibraryW(L"xinput1_4.dll"), (LPCSTR)108);
    Sleep(300);
    for (DWORD i = 0; i < 4; i++) { CapsEx c{}; if (cap && !cap(1, i, 0, &c)) fprintf(out, "XInput %lu = %04X:%04X\n", i, c.vid, c.pid); }
    for (int k = 0; k < 12; k++) {
        for (DWORD i = 0; i < 4; i++) { XINPUT_STATE s; if (!XInputGetState(i, &s)) fprintf(out, "%lu[%6lu b%04X L %6d %6d R %6d %6d]  ", i, s.dwPacketNumber, s.Gamepad.wButtons, s.Gamepad.sThumbLX, s.Gamepad.sThumbLY, s.Gamepad.sThumbRX, s.Gamepad.sThumbRY); }
        fprintf(out, "\n"); Sleep(1000);
    }
    SyncTakeOver({});
    fclose(out);
    return 0;
}

// "four <file>": 3 players, then 4, then 3 again, with the real pads. Another program watches meanwhile.
int RunFour(const std::wstring& file) {
    FILE* out; _wfopen_s(&out, file.c_str(), L"w");
    if (!out) return 1;
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    auto step = [&](int players) {
        Snapshot s = TakeSnapshot();
        while ((int)std::count_if(s.pads.begin(), s.pads.end(), [](auto& p) { return p.connected; }) < players) { Pad k; k.kbm = k.connected = true; k.id = L"K" + std::to_wstring(s.pads.size()); k.keyboard = k.mouse = L"none"; g_cfg[k.id] = {}; g_cfg[k.id].play = true; s.pads.push_back(k); }
        ApplyFeatures(s);
        fprintf(out, "%d players: direct=%d virtual=%d\n", players, g_direct.load(), VirtualCount());
        for (auto& p : s.pads) fprintf(out, "   %ls connected=%d\n", p.name.c_str(), p.connected);
        fflush(out);
        Sleep(5000);
    };
    step(3); step(4); step(3);
    { Snapshot s = TakeSnapshot(); for (auto& p : s.pads) if (IsXbox(p)) p.connected = false; ApplyFeatures(s); fprintf(out, "Xbox off: direct=%d virtual=%d\n", g_direct.load(), VirtualCount()); }
    step(3);
    StopMappings(); SetVirtualCount(0); SyncTakeOver({});
    fclose(out);
    return 0;
}

int RunTests(const wchar_t* dir) {
    if (!wcsncmp(dir, L"four ", 5)) return RunFour(dir + 5);
    if (!wcsncmp(dir, L"virt ", 5)) return RunVirtual(dir + 5);
    if (!wcsncmp(dir, L"rest ", 5)) return RunRest(dir + 5);
    if (!wcsncmp(dir, L"take ", 5)) return RunTakeOver(dir + 5);
    if (!wcsncmp(dir, L"drag ", 5)) return RunDrag(dir + 5);
    if (!wcsncmp(dir, L"power ", 6)) return RunPower(dir + 6);
    if (!wcsncmp(dir, L"sense ", 6)) return RunSense(dir + 6);
    if (!wcsncmp(dir, L"feat ", 5)) return RunFeatures(dir + 5);
    if (!wcsncmp(dir, L"live ", 5) || !wcsncmp(dir, L"drop ", 5)) return RunLive(dir);
    std::wstring d = dir;
    FILE* out; _wfopen_s(&out, (d + L"\\results.txt").c_str(), L"w");
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    double t = Now(); Snapshot real = TakeSnapshot();
    fprintf(out, "first snapshot   %.2f ms, radio=%d\n", Now() - t, real.radioOn);
    for (auto& p : real.pads) fprintf(out, "  %ls | link=%d connected=%d battery=%d hid=%d\n", p.name.c_str(), (int)p.link, p.connected, p.battery, !p.hidPath.empty());
    std::vector<double> v;
    for (int i = 0; i < 100; i++) { t = Now(); TakeSnapshot(); v.push_back(Now() - t); }
    std::sort(v.begin(), v.end());
    fprintf(out, "snapshot x100    median %.2f ms, worst %.2f ms\n", v[50], v[99]);

    g_snap = real; g_haveSnap = true;
    g_wnd && SetWindowPos(g_wnd, nullptr, 0, 0, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
    t = Now(); V->dirty = true; RenderFrame(); fprintf(out, "render at start  %.2f ms\n", Now() - t);
    double place = 0, paint = 0;
    v.clear();
    for (int i = 0; i < 40; i++) {
        t = Now(); Place(true); place += Now() - t; double q = Now(); InvalidateRect(g_wnd, nullptr, FALSE); UpdateWindow(g_wnd); paint += Now() - q; v.push_back(Now() - t);
        if (!i) fprintf(out, "first open+paint %.2f ms\n", v[0]);
        DwmFlush(); ShowWindow(g_wnd, SW_HIDE); DwmFlush();
    }
    std::sort(v.begin(), v.end());
    fprintf(out, "open+paint x40   median %.2f ms, worst %.2f ms\n", v[20], v[39]);

    fprintf(out, "  of which       place %.2f ms, paint %.2f ms (mean)\n", place / 40, paint / 40);
    int found = 0; std::mutex lk; std::vector<Found> last;
    StartPairScan([&](std::vector<Found> f) { std::lock_guard l(lk); found++; last = f; });
    Sleep(4000); StopPairScan();
    fprintf(out, "pair scan 4 s    %d updates, %zu controllers\n", found, last.size());

    V->dpi = 192;
    g_win.window = true; g_win.dpi = 192;
    auto shot = [&](const wchar_t* name) { Use u(g_page == Page::List ? g_fly : g_win); SaveBmp(d + L"\\" + name); };
    g_page = Page::List; shot(L"real.bmp");
    Pad a; a.id = L"A"; a.name = L"DualSense Wireless Controller"; a.link = Link::Classic; a.connected = true; a.battery = 75; a.charging = true; a.hidPath = L"vid_054c&pid_0ce6";
    Pad b; b.id = L"B"; b.name = L"Xbox Wireless Controller"; b.link = Link::LowEnergy; b.connected = true; b.battery = 15;
    Pad c = b; c.id = L"C"; c.connected = false; c.battery = 89;
    Pad u; u.id = L"D"; u.name = L"Twin USB Gamepad"; u.connected = true;
    Pad e = a; e.id = L"E"; e.connected = false; e.charging = false; e.battery = 95;
    g_snap.pads = { a, b, u, e, c }; g_snap.radioOn = true;
    PadConfig cfg; cfg.light = 1; cfg.hue = 285; cfg.map[B_CROSS] = VK_SPACE; cfg.map[B_L1] = 'C' | MAP_CTRL; cfg.map[B_TOUCHPAD] = VK_LBUTTON; cfg.map[B_UP] = VK_UP;
    g_cfg[L"A"] = cfg;
    shot(L"list.bmp");
    g_drag.act = Act::OpenPad; g_drag.id = L"B"; g_drag.moved = true; g_drag.dy = -24; g_snap.radioOn = false; g_busy[L"A"] = L"Disconnecting\u2026"; shot(L"states.bmp");
    g_drag = {}; g_busy.clear(); g_snap.radioOn = true; g_page = Page::Pad; g_padId = L"A"; shot(L"pad.bmp");
    g_padId = L"B"; g_confirmRemove = true; shot(L"padx.bmp"); g_confirmRemove = false;
    g_page = Page::Map; g_padId = L"A"; g_capture = B_TRIANGLE; shot(L"map.bmp");
    g_page = Page::Pair; g_found = { { L"x", L"DualSense Wireless Controller" }, { L"y", L"Xbox Wireless Controller" } }; g_busy[L"y"] = L"Pairing\u2026"; shot(L"pair.bmp");

    g_virtualOk = true; g_page = Page::Map; { PadConfig q = g_cfg[L"A"]; SwapButtons(q, B_CROSS, B_CIRCLE); g_cfg[L"A"] = q; } g_capture = B_SQUARE; shot(L"mapv.bmp");
    g_cfg[L"B"] = {}; SwapButtons(g_cfg[L"B"], B_R1, B_R2); g_padId = L"B"; g_capture = -1; shot(L"mapx.bmp"); g_page = Page::Pad; shot(L"padxv.bmp"); { auto keep = g_snap.pads; for (int i = 0; i < 3; i++) { Pad q = a; q.id += (wchar_t)(L'1' + i); g_snap.pads.push_back(q); } shot(L"direct.bmp"); g_snap.pads = keep; } g_padId = L"A"; shot(L"padv.bmp");
    g_page = Page::Haptics; shot(L"haptics.bmp"); { PadConfig q = g_cfg[L"A"], k = q; q.extra.gyro = 1; g_cfg[L"A"] = q; g_page = Page::Motion; shot(L"motion.bmp"); g_cfg[L"A"] = k; }
    g_page = Page::Settings; shot(L"settings.bmp");
    g_snap.inputs = ListInputDevices();
    for (auto& d : g_snap.inputs) fprintf(out, "input: %ls%ls%ls battery=%d\n", d.name.c_str(), d.isKeyboard ? L" [keyboard]" : L"", d.isMouse ? L" [mouse]" : L"", d.battery);
    g_page = Page::AddKbm;
    for (auto& d : g_snap.inputs) { if (d.isKeyboard) g_pickKeyboard = d.id; if (d.isMouse) { g_pickMouse = d.id; g_lastUsed = L"M" + d.id; } }
    shot(L"kbm.bmp");
    KbmPlayer k{ L"KBM-T", g_pickKeyboard, g_pickMouse, L"BT5.0 KB", L"USB Gaming Mouse" };
    g_players = { k };
    Snapshot with; with.pads = { a, b }; with.radioOn = true;
    AddPlayers(with); Arrange(with.pads); g_snap = with; g_page = Page::List; shot(L"listk.bmp");
    fprintf(out, "keyboard & mouse player: connected=%d number=%d\n", with.pads.back().connected || with.pads[2].connected, PlayerOf(L"KBM-T"));
    g_page = Page::Pad; g_padId = L"KBM-T"; shot(L"padk.bmp");

    // Report encoding and decoding
    int bad = 0;
    auto check = [&](bool ok, const char* what) { if (!ok) { bad++; fprintf(out, "FAILED: %s\n", what); } };
    uint8_t in[64] = {}; in[7] = 0x08; check(DecodeButtons(in, false) == 0, "idle pad has no buttons");
    in[7] = 0x21; in[8] = 0x41; in[9] = 0x06;
    check(DecodeButtons(in, false) == (1u << B_UP | 1u << B_RIGHT | 1u << B_CROSS | 1u << B_L1 | 1u << B_L3 | 1u << B_TOUCHPAD | 1u << B_MUTE), "DualSense buttons");
    auto rep = BuildLightReport(false, true, false, true, { 1, 2, 3 }, 2, 5);
    check(rep.size() == 78 && rep[0] == 0x31 && rep[1] == 0x50 && rep[2] == 0x10 && rep[4] == 0x14 && rep[46] == 0x0A && rep[47] == 1 && rep[49] == 3, "DualSense light report");
    uint8_t c5[64] = { 255, 0, 128, 255, 77, 200 }; c5[7] = 0x28;
    PadState ps = DecodeState(c5, false);
    check(ps.lx == 32767 && ps.ly == 32767 && ps.rx == 0 && ps.ry == -32767 && ps.lt == 77 && ps.rt == 200 && ps.buttons == 1u << B_CROSS, "DualSense sticks and triggers");
    { auto mk = [](const wchar_t* id, int kind) { Pad p; p.id = id; p.connected = true; if (kind == 0) p.name = L"Xbox Wireless Controller"; else if (kind == 1) p.hidPath = L"vid_054c"; else p.kbm = true; return p; };
      Pad x1 = mk(L"x1", 0), x2 = mk(L"x2", 0), d1 = mk(L"d1", 1), d2 = mk(L"d2", 1), k1 = mk(L"k1", 2), k2 = mk(L"k2", 2);
      g_cfg[k1.id].play = g_cfg[k2.id].play = true;
      auto t = AssignSlots({ x1, d1, k1 }); check(t.size() == 3 && t[L"x1"] == 0 && t[L"k1"] == 2, "three players: Xbox pad is copied");
      t = AssignSlots({ x1, d1, k1, d2 }); check(t.size() == 3 && !t.count(L"x1") && t[L"d1"] == 0 && t[L"d2"] == 2, "four players: Xbox pad is direct, others keep their order");
      t = AssignSlots({ d1, d2, k1, k2 }); check(t.size() == 4, "four players without an Xbox pad are all virtual");
      t = AssignSlots({ x1, x2, d1, d2 }); check(t.size() == 2 && t[L"d1"] == 0, "two Xbox pads and two others fit");
      t = AssignSlots({ x1, d1, d2, k1, k2 }); check(t.size() == 3, "a fifth player never exceeds four places");
      Pad off = x1; off.connected = false; std::vector<Pad> v{ d1, d2, k1, off }; check(!XboxDirect(v) && XboxDirect(v, &v[3]), "a pad about to be fourth is left visible"); }
    { PadState d; d.ly = 15581; d.lx = 3467; const std::array<int16_t, 4> c{ 3467, 15581, 2040, -2505 }; auto at = [&](int x, int y) { PadState t; t.lx = (int16_t)x; t.ly = (int16_t)y; t.rx = 2040; t.ry = -2505; Recenter(t, c); return t; };
      Recenter(d, c); check(!d.lx && !d.ly, "drifting stick rests at zero");
      check(!at(3467, 12000).ly, "and stays still when the drift wanders");
      check(at(3467, 32767).ly == 32767 && at(3467, -32768).ly == -32767 && at(32767, 15581).lx == 32767, "full range is still reachable"); check(!at(0, 0).rx && !at(0, 0).ry, "right stick centred");
      PadState n; n.lx = 300; Recenter(n, {}); check(n.lx == 300, "an uncorrected stick is untouched"); }
    {
        PadConfig one; TurnInto(one, B_CROSS, B_CIRCLE); TurnInto(one, B_R1, B_R2);
        PadState q{}; q.buttons = 1u << B_CROSS; XReport x = MapToReport(q, one.map); check(x.buttons == X_B, "Cross becomes Circle");
        q.buttons = 1u << B_CIRCLE; x = MapToReport(q, one.map); check(x.buttons == X_B, "Circle stays Circle");
        q.buttons = 1u << B_R1; x = MapToReport(q, one.map); check(x.rt == 255 && !x.buttons, "R1 becomes R2");
        q = {}; q.rt = 90; x = MapToReport(q, one.map); check(x.rt == 90, "R2 stays R2");
        // the same through real clicks on the page
        const auto keep = g_snap; const auto old = g_cfg; const Page page = g_page; const std::wstring id = g_padId; const bool v = g_virtualOk;
        g_snap.pads.clear(); Pad pd; pd.id = L"T"; pd.name = L"DualSense Wireless Controller"; pd.connected = true; g_snap.pads.push_back(pd);
        g_cfg[L"T"] = {}; g_padId = L"T"; g_page = Page::Map; g_virtualOk = true; g_capture = -1; g_swap = false;
        Do({ {}, Act::MapButton, L"", B_CROSS }); const bool asks = g_capture == B_CROSS;
        { Use u(g_win); SaveBmp(d + L"\\mapone.bmp"); }
        Do({ {}, Act::MapButton, L"", B_CIRCLE });
        check(asks && g_capture < 0 && g_cfg[L"T"].map[B_CROSS] == (MAP_PAD | B_CIRCLE) && !g_cfg[L"T"].map[B_CIRCLE], "two clicks: Cross becomes Circle");
        Do({ {}, Act::MapButton, L"", B_R1 }); Do({ {}, Act::MapSwap, L"", 0 }); Do({ {}, Act::MapButton, L"", B_R2 });
        check(g_cfg[L"T"].map[B_R1] == (MAP_PAD | B_R2) && g_cfg[L"T"].map[B_R2] == (MAP_PAD | B_R1), "Swap both still swaps");
        {
            Pad k; k.kbm = true; k.connected = true; k.id = L"KB"; Pad x1; x1.connected = true; x1.name = L"Xbox Wireless Controller"; x1.id = L"X1"; Pad x2 = x1; x2.id = L"X2"; Pad ds = pd; ds.id = L"DS"; ds.hidPath = L"x";
            g_cfg[L"KB"] = {};
            auto one = AssignSlots({ k, x1 }), two = AssignSlots({ k, x1, x2 }), three = AssignSlots({ ds, k, x1 });
            check(one[L"KB"] == 0 && one[L"X1"] == 1, "an idle keyboard player keeps its place while there is room");
            check(!XboxDirect({ k, x1, x2 }) && two.size() == 2 && !two.count(L"KB") && two[L"X1"] == 0 && two[L"X2"] == 1, "an idle keyboard player never pauses mapping");
            check(three.size() == 3 && three[L"X1"] == 2, "three players and one Xbox pad all fit");
            g_cfg[L"KB"].play = true; check(XboxDirect({ k, x1, x2 }) && AssignSlots({ k, x1, x2 }).size() == 1, "a playing keyboard player does count");
        }
        g_cfg[L"T"] = {}; g_win.window = true;
        {   // re-pairing: the message flow, without touching a radio
            check(SameAddress(L"Bluetooth#Bluetooth00:11:22:33:44:55-98:b6:ea:00:00:01", L"98B6EA000001") && !SameAddress(L"Bluetooth#Bluetooth98:b6:ea:00:00:01-00:11:22:33:44:55", L"98B6EA000001"), "re-pair recognises the same controller");
            Pad old1; old1.id = L"98B6EA000001"; old1.name = L"DualSense Wireless Controller"; old1.addr = 1; old1.link = Link::Classic; old1.connected = true;
            const auto pads = g_snap.pads; g_snap.pads = { old1 }; g_snap.radioOn = true; g_padId = old1.id; g_page = Page::Pad; g_cfg[old1.id] = {}; g_cfg[old1.id].map[B_CROSS] = VK_ESCAPE;
            { Use u(g_win); SaveBmp(d + L"\\repair1.bmp"); }
            g_page = Page::Pair; g_repair = old1; g_found.clear(); g_snap.pads.clear(); { Use u(g_win); SaveBmp(d + L"\\repair2.bmp"); }
            const std::wstring fid = L"Bluetooth#Bluetooth00:11:22:33:44:55-98:b6:ea:00:00:01";
            g_repairTried = true; Proc(g_wnd, WM_PAIRED, 0, (LPARAM)new std::pair<std::wstring, std::wstring>(fid, L""));
            const bool waits = g_page == Page::Pair && g_repaired == old1.id;
            Snapshot* back = new Snapshot; back->pads = { old1 }; back->radioOn = true; Proc(g_wnd, WM_SNAPSHOT, 0, (LPARAM)back);
            check(waits && g_page == Page::Pad && g_padId == old1.id && g_repair.id.empty() && g_cfg[old1.id].map[B_CROSS] == VK_ESCAPE, "re-pair returns to the controller with its settings");
            g_snap.pads = pads; g_padId = L"T"; g_page = Page::Map;
        }
        auto rec = [&](std::initializer_list<int> codes) { g_capture = B_SQUARE; for (int k : codes) ComboStep(k, true); for (int k : codes) ComboStep(k, false); return g_cfg[L"T"].map[B_SQUARE]; };
        check(rec({ VK_ESCAPE }) == VK_ESCAPE && g_capture < 0 && MappingName(VK_ESCAPE) == L"Esc", "Esc can be mapped");
        check(rec({ VK_LCONTROL, 'C' }) == ('C' | MAP_CTRL), "Ctrl+C");
        uint32_t w = rec({ VK_LWIN, VK_LSHIFT, 'S' }); check(KeysOf(w) == std::vector<WORD>{ VK_SHIFT, VK_LWIN, 'S' } && MappingName(w) == L"Shift+Win+S", "Win+Shift+S");
        w = rec({ 'W', VK_SPACE, 'E' }); check(KeysOf(w) == std::vector<WORD>{ 'W', VK_SPACE, 'E' } && !PadsOf(w), "three plain keys together");
        w = rec({ VK_MENU, VK_TAB }); check(w == (VK_TAB | MAP_ALT), "Alt+Tab");
        check(rec({ VK_SHIFT }) == VK_SHIFT, "Shift by itself");
        check(rec({ COMBO_PAD + B_CIRCLE }) == (MAP_PAD | B_CIRCLE), "pressing Circle on the controller");
        w = rec({ COMBO_PAD + B_L1, COMBO_PAD + B_R2 }); q = {}; q.buttons = 1u << B_SQUARE; x = MapToReport(q, g_cfg[L"T"].map); check(x.buttons == X_LB && x.rt == 255 && MappingName(w) == L"L1+R2", "one button presses L1 and R2 together");
        g_capture = B_CROSS; ComboStep(VK_CONTROL, true); ComboStep('K', true); { Use u(g_win); SaveBmp(d + L"\\mapcombo.bmp"); }
        g_snap = keep; g_cfg = old; g_page = page; g_padId = id; g_virtualOk = v; g_capture = -1; g_swap = false;
    }
    PadConfig sw; SwapButtons(sw, B_R1, B_R2);
    ps.buttons = 1u << B_R1; XReport xr = MapToReport(ps, sw.map); check(xr.rt == 255 && !(xr.buttons & X_RB), "R1 swapped to R2");
    ps.buttons = 1u << B_R2; xr = MapToReport(ps, sw.map); check(xr.rt == 0 && (xr.buttons & X_RB), "R2 swapped to R1");
    SwapButtons(sw, B_R1, B_CROSS); check(!sw.map[B_R2] && sw.map[B_CROSS] == (MAP_PAD | B_R1), "a new swap releases the old partner");
    {   // slide
        check(SlideIn(0) == 1 && SlideIn(1) == 0 && std::abs(SlideIn(0.216) - 0.352) < 0.001 && SlideOut(0) == 0 && SlideOut(1) == 1, "slide follows the measured curve");
        bool ok = true; for (int i = 1; i <= 100; i++) ok &= SlideIn(i / 100.0) <= SlideIn((i - 1) / 100.0) && SlideOut(i / 100.0) >= SlideOut((i - 1) / 100.0);
        check(ok, "slide never turns back");
    }
    {   // battery steps
        Gauge g;
        auto pct = [&](int level, int state) { return ReadGauge(g, { level, state, state != 0 }).percent; };
        check(pct(7, 0) == 75 && pct(0, 0) == 5 && pct(10, 0) == 100, "battery: middle of a step on an unknown pad");
        g = {}; check(pct(7, 1) == 75 && pct(6, 1) == 75 && pct(8, 1) == 85, "battery: never runs backwards while charging");
        check(pct(8, 2) == 100 && g.top == 8 && pct(8, 0) == 95 && pct(7, 0) == 85 && pct(8, 0) == 85 && pct(4, 0) == 50, "battery: full at step 8 makes that the top");
        check(pct(7, 1) == 85 && pct(9, 1) == 95 && pct(9, 2) == 100, "battery: 100 only when full");
        uint8_t c[64] = {}; c[32] = 0x05; c[33] = 0x34; c[34] = 0x52; c[35] = 0x10; c[36] = 0x80; c[17] = 0xFF; c[18] = 0xFF;
        auto mo = DecodeMotion(c, false); check(mo.touch[0].down && mo.touch[0].id == 5 && mo.touch[0].x == 0x234 && mo.touch[0].y == 0x105 && !mo.touch[1].down && mo.yaw == -1, "touchpad and gyro decoding");
        PadState q{}; q.lx = 2000; q.rx = 32767; ApplyDeadZone(q, 10); check(q.lx == 0 && q.rx >= 32766, "dead zone");
        uint8_t t[11]; TriggerEffect(t, 1, 8); check(t[0] == 0x21 && t[1] == 0xFC && t[2] == 3, "trigger resistance"); TriggerEffect(t, 0, 8); check(t[0] == 5, "trigger off");
        auto fine = BuildRumbleReport(false, false, 9, 7, 0, true); check(fine[1] == 2 && fine[39] == 4, "finer vibration report");
        check(ModelName(0x045E, 0x02FD, L"98B6EA000001") == L"PLUS 6118 Controller" && ModelName(0x045E, 0x02FD, L"0C35260000AA") == L"Xbox One S Controller", "controller names");
    }
    auto rr = BuildRumbleReport(false, true, 9, 7, 3); check(rr.size() == 78 && rr[3] == 3 && rr[5] == 7 && rr[6] == 9, "DualSense vibration report");
    KbmState ks; ks.keys['W'] = ks.keys['D'] = ks.keys[VK_SPACE] = true; ks.left = true; ks.my = -1; xr = KbmToReport(ks);
    check(xr.lx > 23000 && xr.ly > 23000 && xr.buttons == X_A && xr.rt == 255 && xr.ry > 32000 && !xr.rx, "keyboard and mouse as a controller");
    check(MappingName(VK_UP) != MappingName(VK_NUMPAD8), "arrow keys differ from the number pad");
    check(HueColor(0, 100).r == 255 && HueColor(120, 100).g == 255 && HueColor(240, 100).b == 255 && HueColor(120, 100).r == 0, "hue colours");
    fprintf(out, "checks           %d failed\n", bad);
    fprintf(out, "done\n"); fclose(out);
    return 0;
}
