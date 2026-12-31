# BetterControllers

Game controller settings that feel like part of Windows 11: battery, pairing, player order, button mapping and more, in a card above Quick Settings and next to the clock.

**[Download the installer](https://github.com/akad22u/BetterControllers/releases/latest)**

<img src="docs/images/quick-card.png" width="360" alt="The BetterControllers card listing controllers, batteries and player numbers">

## Features

**Everyday**
- A card that slides in with Windows 11 Quick Settings, plus an icon in the notification area
- Battery level, charging and wired status
- Pair, disconnect, remove, and one-click **Re-pair**
- Rename controllers
- Drag to change player order
- A shortcut to open the settings (Ctrl+Alt+C, changeable)

**Button mapping**
- Map a button to a key, a key combination (Ctrl+C, Alt+Tab, Win+Shift+S) or a mouse click
- Map a button to another button, to several at once (L1+R1), or swap two
- Press the controller button you want instead of finding it in a list

**PlayStation extras**
- Light bar colour: default, custom, battery level or rainbow; player number lights
- Vibration strength, and experimental finer vibration and trigger vibration (DualSense)
- Trigger resistance, click and buzz effects (DualSense)
- Touchpad as a mouse
- Gyro aiming with the mouse or right stick, optionally only while holding L2

**Players**
- Players appear to games as Xbox controllers, in your order
- A keyboard and mouse can be a player
- Stick dead zone and drift recentering
- Turn a controller off after it has been idle

## Requirements

- Windows 11 (64-bit)
- Optional, for players as Xbox controllers: [ViGEmBus](https://github.com/nefarius/ViGEmBus/releases)
- Optional, so games don't also see the real controller: [HidHide](https://github.com/nefarius/HidHide/releases)

Both drivers are by Nefarius, are installed separately and are not included here. Without them, battery, pairing, lights and key mapping still work.

## Install

1. Download `BetterControllers-Setup.exe` from the [latest release](https://github.com/akad22u/BetterControllers/releases/latest).
2. Run it and click **OK**. No administrator rights are needed.

The installer is not code-signed, so Windows SmartScreen may say "Windows protected your PC". Choose **More info > Run anyway** if you trust this download. You can check it against the published SHA-256:

```powershell
Get-FileHash .\BetterControllers-Setup.exe
```

To update, run the newer installer. To uninstall, use **Settings > Apps > Installed apps > BetterControllers**. Uninstalling also removes your BetterControllers settings.

## Documentation

- [User guide](docs/guide.md)
- [Building from source](docs/building.md)
- [Changelog](CHANGELOG.md)

## Supported controllers

| Controller | Status |
|---|---|
| DualSense | Tested |
| Xbox One S (Bluetooth) | Tested, fewer checks than DualSense |
| PLUS Wireless 6118 | Recognised by name, lightly tested |
| DualShock 4, DualSense Edge | Supported in code, not tested on hardware |
| Other Xbox (XInput) controllers | Expected to work, not tested |
| Generic non-XInput gamepads | Listed, but cannot be used as players |

## Known limits

- The DualSense reports its battery only in 10% steps, so the percentage (shown with `~`) is an estimate.
- Windows cannot disconnect some Bluetooth Low Energy pads. BetterControllers takes them out of play instead.
- Windows has four Xbox controller places. When real Xbox pads and copies don't fit, games get the real Xbox pads and mapping pauses for them.
- A game that was already open may keep seeing a real controller until it is restarted.
- Ctrl+Alt+Del cannot be mapped.
- Windows does not let apps add an icon inside the network, volume and battery group.

## Privacy

BetterControllers makes no network connections. Settings are stored in your registry under `HKCU\Software\Controllers`. It reads the keyboard while you record a mapping or shortcut, and reads keyboard and mouse input for a keyboard and mouse player.

## License

BetterControllers is source-available under the [PolyForm Noncommercial License 1.0.0](LICENSE.md). This applies to all releases, including 1.0.0.

It is free for personal and other noncommercial use. Charities, schools, public research, public safety and health organizations and government bodies also count as noncommercial.

## Commercial use

Commercial use needs a separate paid license. To ask for one, [open an issue](https://github.com/akad22u/BetterControllers/issues/new) titled "Commercial license". Issues are public, so leave out private details; we can continue privately from there.

---

BetterControllers is not affiliated with Microsoft or Sony. Xbox, PlayStation, DualSense and DualShock are trademarks of their owners.
