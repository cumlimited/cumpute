@echo off
title Superfast graphics driver
net session >nul 2>&1 || (powershell -noprofile -command "Start-Process '%~f0' -Verb RunAs" & exit /b)
choice /m " Remove the Superfast graphics driver and turn test-signing mode off"
if errorlevel 2 exit /b
rem "Hide Test Mode Text", when this user has it
if exist "%LOCALAPPDATA%\Superfast\sfmark.exe" "%LOCALAPPDATA%\Superfast\sfmark.exe" /off
del /f /q "%LOCALAPPDATA%\Superfast\sfmark*.*" >nul 2>&1
taskkill /f /im sftools.exe >nul 2>&1
schtasks /delete /tn "SuperfastTools" /f >nul 2>&1
del /f /q "%ProgramFiles%\Superfast\sftools.exe" >nul 2>&1
del /f /q "%ProgramFiles%\Superfast\setup.cmd" >nul 2>&1
rmdir "%ProgramFiles%\Superfast" >nul 2>&1
reg delete "HKLM\Software\Microsoft\Windows\CurrentVersion\Run" /v SuperfastClipboard /f >nul 2>&1
reg delete "HKLM\Software\Microsoft\Windows\CurrentVersion\Run" /v Mac /f >nul 2>&1
net use Z: /delete >nul 2>&1
sc config WebClient start= demand >nul 2>&1
reg delete HKLM\SYSTEM\CurrentControlSet\Services\WebClient\Parameters /v FileSizeLimitInBytes /f >nul 2>&1
reg delete HKLM\SYSTEM\CurrentControlSet\Services\WebClient\Parameters /v FileAttributesLimitInBytes /f >nul 2>&1
reg delete "HKLM\Software\Microsoft\Windows\CurrentVersion\Internet Settings" /v AutoDetect /f >nul 2>&1
if exist "%~dp0opengl.cmd" call "%~dp0opengl.cmd" /remove
powershell -noprofile -command "Get-WindowsDriver -Online | ? { $_.OriginalFileName -like '*\sfkm.inf' } | %% { pnputil /delete-driver $_.Driver /uninstall /force }"
for %%s in (Root TrustedPublisher) do powershell -noprofile -command "$t=(New-Object Security.Cryptography.X509Certificates.X509Certificate2('%~dp0sf.cer')).Thumbprint; Remove-Item ('Cert:\LocalMachine\%%s\'+$t) -ErrorAction SilentlyContinue"
reg delete HKLM\System\CurrentControlSet\Control\GraphicsDrivers /v TdrDelay /f >nul 2>&1
reg delete HKLM\System\CurrentControlSet\Control\GraphicsDrivers /v TdrDdiDelay /f >nul 2>&1
bcdedit /set {current} testsigning off
echo removed>\\.\COM1
echo  Done. Windows restarts in 10 seconds.
shutdown /r /t 10
