# Installs the freshly built BetterControllers for the current user, then reports what is in place.
$setup = Start-Process -FilePath (Join-Path $PSScriptRoot 'BetterControllers.exe') -ArgumentList '--install' -PassThru -Wait:$false
[void]$setup.WaitForExit(15000)
Start-Sleep -Seconds 1
$exe = Join-Path $env:LOCALAPPDATA 'Programs\BetterControllers\BetterControllers.exe'
$run = (Get-ItemProperty 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run').BetterControllers
$panel = (New-Object -ComObject Shell.Application).NameSpace('shell:::{26EE0668-A00A-44D7-9371-BEB064C98683}\2').Items() | Where-Object { $_.Name -eq 'BetterControllers' }
"Setup exit code:     $($setup.ExitCode)"
"Installed file:      $(Test-Path $exe)"
"Running in tray:     $([bool](Get-Process BetterControllers -ErrorAction SilentlyContinue | Where-Object Path -eq $exe))"
"Starts with Windows: $([bool]$run)"
"In Control Panel:    $([bool]$panel)"
"Done"
