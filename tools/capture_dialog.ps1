param([string]$Out = 'detail_dialog.png')

# Open the detail dialog with a real double-click on the newest log row, then
# capture just the dialog window.
Add-Type -AssemblyName UIAutomationClient
Add-Type -AssemblyName UIAutomationTypes
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;using System.Text;using System.Runtime.InteropServices;
public class CD {
 public delegate bool EnumProc(IntPtr h, IntPtr l);
 [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, IntPtr p);
 [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
 [DllImport("user32.dll")] public static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
 [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
 [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, uint f);
 [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int c);
 [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
 [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
 [DllImport("user32.dll")] public static extern void mouse_event(uint f, uint dx, uint dy, uint d, IntPtr e);
 [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L,T,R,B; }
 public static void DblClick(int x, int y) {
   SetCursorPos(x, y);
   System.Threading.Thread.Sleep(300);
   for (int i = 0; i < 2; i++) {
     mouse_event(0x0002, 0, 0, 0, IntPtr.Zero);
     System.Threading.Thread.Sleep(40);
     mouse_event(0x0004, 0, 0, 0, IntPtr.Zero);
     System.Threading.Thread.Sleep(90);
   }
 }
}
"@

$AE = [System.Windows.Automation.AutomationElement]
$TS = [System.Windows.Automation.TreeScope]
$CT = [System.Windows.Automation.ControlType]
$gw = (Get-Process -Name MultiNodeGateway -ErrorAction Stop).Id

function Get-Main {
    foreach ($w in $AE::RootElement.FindAll($TS::Children, [System.Windows.Automation.Condition]::TrueCondition)) {
        try { if ($w.Current.ProcessId -eq $gw -and $w.Current.ControlType -eq $CT::Window) { return $w } } catch {}
    }
    return $null
}

$main = Get-Main
if (-not $main) { throw 'main window not found' }
$hwnd = [IntPtr]$main.Current.NativeWindowHandle
[void][CD]::ShowWindow($hwnd, 3)
[void][CD]::SetForegroundWindow($hwnd)
Start-Sleep -Milliseconds 1200
$main = Get-Main

# Newest log row = topmost row of the last table.
$tables = $main.FindAll($TS::Descendants,
    (New-Object System.Windows.Automation.PropertyCondition($AE::ControlTypeProperty, $CT::Table)))
$log = $tables[$tables.Count - 1]
$cells = $log.FindAll($TS::Descendants,
    (New-Object System.Windows.Automation.PropertyCondition($AE::ControlTypeProperty, $CT::DataItem)))
$rows = @{}
foreach ($c in $cells) {
    $r = $c.Current.BoundingRectangle
    if ($r.Width -le 0) { continue }
    $k = [int][Math]::Round($r.Y)
    if (-not $rows.ContainsKey($k)) { $rows[$k] = @() }
    $rows[$k] += ,@($r, $c)
}
$topY = ($rows.Keys | Sort-Object)[0]
$row = $rows[$topY]
$names = ($row | ForEach-Object { $_.GetValue(1).Current.Name }) -join ' | '
Write-Host "newest log row: $names"

$first = $row[0][0]
$x = [int]($first.X + $first.Width / 2)
$y = [int]($first.Y + $first.Height / 2)
Write-Host "double-clicking ($x,$y)"
[CD]::DblClick($x, $y)
Start-Sleep -Milliseconds 2000

$script:dh = [IntPtr]::Zero; $script:dw = 0; $script:dh2 = 0
[void][CD]::EnumWindows({ param($h,$l)
  $p=0; [void][CD]::GetWindowThreadProcessId($h,[ref]$p)
  if ($p -eq $gw) {
    $sb = New-Object System.Text.StringBuilder 256
    [void][CD]::GetWindowText($h,$sb,256)
    $t = $sb.ToString()
    $r = New-Object CD+RECT; [void][CD]::GetWindowRect($h,[ref]$r)
    $w = $r.R-$r.L; $hh = $r.B-$r.T
    if ($w -gt 200 -and $hh -gt 200 -and $t -notmatch 'MultiNode Gateway') {
      Write-Host ("  candidate: '{0}' {1}x{2}" -f $t, $w, $hh)
      $script:dh = $h; $script:dw = $w; $script:dh2 = $hh
    }
  }
  return $true }, [IntPtr]::Zero)

if ($script:dh -eq [IntPtr]::Zero) { throw 'no dialog window appeared' }
$w = $script:dw; $h2 = $script:dh2
$bmp = New-Object System.Drawing.Bitmap($w, $h2)
$g = [System.Drawing.Graphics]::FromImage($bmp)
$dc = $g.GetHdc(); [void][CD]::PrintWindow($script:dh, $dc, 2); $g.ReleaseHdc($dc); $g.Dispose()
$bmp.Save($Out, [System.Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
Write-Host "saved $Out (${w}x${h2})"
