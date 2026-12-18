param([string]$Out = 'shot.png')

# Capture the app window via PrintWindow so we can confirm UI state (status dot,
# node table, log table) without a human looking at the screen.
Add-Type @"
using System;using System.Text;using System.Drawing;using System.Runtime.InteropServices;
public class Cap {
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, IntPtr p);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, uint flags);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L,T,R,B; }
}
"@ -ReferencedAssemblies System.Drawing

$targetPid = (Get-Process -Name MultiNodeGateway -ErrorAction Stop).Id
$script:top = [IntPtr]::Zero
[void][Cap]::EnumWindows([Cap+EnumProc]{
  param($h,$l)
  $p2 = 0
  [void][Cap]::GetWindowThreadProcessId($h,[ref]$p2)
  if ($p2 -eq $targetPid -and [Cap]::IsWindowVisible($h)) {
    $r = New-Object Cap+RECT
    [void][Cap]::GetWindowRect($h,[ref]$r)
    if (($r.R - $r.L) -gt 400) { $script:top = $h }
  }
  return $true
}, [IntPtr]::Zero)

if ($script:top -eq [IntPtr]::Zero) { throw 'window not found' }
[void][Cap]::SetForegroundWindow($script:top)
Start-Sleep -Milliseconds 400

$r = New-Object Cap+RECT
[void][Cap]::GetWindowRect($script:top, [ref]$r)
$w = $r.R - $r.L; $h = $r.B - $r.T
Write-Host "window ${w}x${h}"

$bmp = New-Object System.Drawing.Bitmap($w, $h)
$g = [System.Drawing.Graphics]::FromImage($bmp)
$dc = $g.GetHdc()
[void][Cap]::PrintWindow($script:top, $dc, 2)
$g.ReleaseHdc($dc)
$g.Dispose()
$bmp.Save($Out, [System.Drawing.Imaging.ImageFormat]::Png)
$bmp.Dispose()
Write-Host "saved $Out"
