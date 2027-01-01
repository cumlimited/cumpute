/* 2>nul
@echo off
rem Run by check.sh (WIN7=1 VISTA=1) inside Windows Vista, which has no PowerShell but a C# compiler: what win7.ps1 does.
rem The compiler sees the batch part as a comment.
"%SystemRoot%\Microsoft.NET\Framework64\v2.0.50727\csc.exe" /nologo /out:"%TEMP%\sfcheck.exe" "%~f0" && "%TEMP%\sfcheck.exe"
del "%~f0"
exit /b
*/
using System;
using System.IO.Ports;
using System.Net;
using System.Runtime.InteropServices;
static class Check {
    [DllImport("winmm.dll")] static extern int waveOutGetNumDevs();
    [DllImport("dwmapi.dll")] static extern int DwmIsCompositionEnabled(out bool on);
    static void Say(string t) {
        using (SerialPort p = new SerialPort("COM1", 115200)) { p.Open(); p.WriteLine(t); }
    }
    static void Main() {
        Say("w7go");
        for (int i = 0; i < 20; i++)
            try {
                WebRequest q = WebRequest.Create("http://www.msftconnecttest.com/connecttest.txt");
                q.Timeout = i == 0 ? 10000 : 3000; // the first one starts .NET's network code: 3.3 to 3.5 s
                using (HttpWebResponse a = (HttpWebResponse)q.GetResponse()) Say(a.StatusCode == HttpStatusCode.OK ? "netok200" : "neterr");
            } catch (WebException) { Say("neterr"); }
        try {
            new System.Media.SoundPlayer(Environment.GetEnvironmentVariable("SystemRoot") + @"\Media\chimes.wav").PlaySync();
            if (waveOutGetNumDevs() > 0) Say("w7sndok");
        } catch (Exception) { Say("w7snderr"); }
        bool on;
        Say(DwmIsCompositionEnabled(out on) == 0 && on ? "w7aero" : "w7basic");
        Say("w7done");
    }
}
