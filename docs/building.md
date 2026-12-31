# Building from source

Needs Visual Studio 2022 or Build Tools with the C++ x64 tools and a Windows 11 SDK.

```powershell
.\build.bat
```

This makes `BetterControllers.exe`. To install your build for the current user:

```powershell
.\install.ps1
```

The installer offered in releases is the same program, renamed to `BetterControllers-Setup.exe`.

## Tests

```powershell
.\build.bat test
```

```powershell
.\build\test\BetterControllersTest.exe "$PWD\build\test"
```

Results are written to `results.txt` in that folder. Some checks read the controllers connected to the PC.
