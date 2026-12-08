# Exercise the shipped EXE on a Windows desktop. Some service sessions have no Explorer tray.
$ErrorActionPreference = 'Stop'
Add-Type @'
using System;
using System.Runtime.InteropServices;
public static class Window {
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr window);
    [DllImport("user32.dll")] public static extern IntPtr GetDlgItem(IntPtr window, int id);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    public static extern IntPtr FindWindow(string className, string title);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    public static extern IntPtr SendMessage(IntPtr window, uint msg, IntPtr w, IntPtr l);
}
'@

$app = Start-Process .\audio-loopback.exe -PassThru
try {
    $window = [IntPtr]::Zero
    for ($i = 0; $i -lt 100; $i++) {
        Start-Sleep -Milliseconds 100
        $app.Refresh()
        if ($app.HasExited) { throw 'Recorder exited during startup' }
        if ($app.MainWindowTitle -eq '会議録音') { $window = $app.MainWindowHandle; break }
    }
    if ($window -eq [IntPtr]::Zero) { throw 'Recorder window did not open' }
    $exitButton = [Window]::GetDlgItem($window, 115)
    if ($exitButton -eq [IntPtr]::Zero) { throw 'Missing explicit Exit button' }

    $null = [Window]::SendMessage($window, 0x10, 0, 0) # WM_CLOSE
    if ($app.HasExited) { throw 'Close terminated the recorder' }
    if ([Window]::IsWindowVisible($window)) {
        if ([Window]::FindWindow('Shell_TrayWnd', $null) -ne [IntPtr]::Zero) {
            throw 'Close failed to hide the window on a desktop with a tray'
        }
        Write-Host 'No notification area in this session. Verified visible fallback.'
    } else {
        # Send the notification area's keyboard activation to the original hidden HWND.
        $null = [Window]::SendMessage($window, 0x8001, 0, 0x10401) # NIN_KEYSELECT, icon 1
        if (![Window]::IsWindowVisible($window)) { throw 'Tray activation did not restore the window' }
        $null = [Window]::SendMessage($window, 0x10, 0, 0)
        if ([Window]::IsWindowVisible($window)) { throw 'Could not return to the tray' }
    }
    $null = [Window]::SendMessage($window, 0x111, 115, $exitButton) # WM_COMMAND, Exit
    if (!$app.WaitForExit(10000) -or $app.ExitCode -ne 0) { throw 'Explicit exit did not finish cleanly' }
} finally {
    if (!$app.HasExited) { $app.Kill() }
}
