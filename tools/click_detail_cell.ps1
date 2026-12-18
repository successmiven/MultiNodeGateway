Add-Type -AssemblyName UIAutomationClient
Add-Type -AssemblyName UIAutomationTypes
Add-Type @"
using System;using System.Runtime.InteropServices;
public class M {
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x,int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint f,uint dx,uint dy,uint d,IntPtr e);
  [DllImport("user32.dll")] public static extern IntPtr WindowFromPoint(POINT p);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h,int c);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X,Y; }
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L,T,R,B; }
  public static void Click(int x,int y){
    SetCursorPos(x,y);
    System.Threading.Thread.Sleep(200);
    mouse_event(0x0002,0,0,0,IntPtr.Zero);
    System.Threading.Thread.Sleep(60);
    mouse_event(0x0004,0,0,0,IntPtr.Zero);
  }
  public static string At(int x,int y){
    var p = new POINT{X=x,Y=y};
    IntPtr h = WindowFromPoint(p);
    var r = new RECT(); GetWindowRect(h, out r);
    return string.Format("hwnd={0} rect=({1},{2})-({3},{4})", h, r.L, r.T, r.R, r.B);
  }
}
"@

$AE = [System.Windows.Automation.AutomationElement]
$TS = [System.Windows.Automation.TreeScope]
$CT = [System.Windows.Automation.ControlType]
$appPid = (Get-Process -Name MultiNodeGateway -ErrorAction Stop).Id

$main = $null
foreach ($w in $AE::RootElement.FindAll($TS::Children, [System.Windows.Automation.Condition]::TrueCondition)) {
    try { if ($w.Current.ProcessId -eq $appPid -and $w.Current.ControlType -eq $CT::Window) { $main = $w; break } } catch {}
}
$hwnd = [IntPtr]$main.Current.NativeWindowHandle
[void][M]::ShowWindow($hwnd, 3)
[void][M]::SetForegroundWindow($hwnd)
Start-Sleep -Milliseconds 1200

$tables = $main.FindAll($TS::Descendants,
    (New-Object System.Windows.Automation.PropertyCondition($AE::ControlTypeProperty, $CT::Table)))
$log = $tables[$tables.Count - 1]
$cells = $log.FindAll($TS::Descendants,
    (New-Object System.Windows.Automation.PropertyCondition($AE::ControlTypeProperty, $CT::DataItem)))

# Find the cell whose text starts with "json" or "stream" (the 详情 column).
$target = $null
foreach ($c in $cells) {
    $n = $c.Current.Name
    if ($n -match '双击看详情') { $target = $c; break }
}
if (-not $target) { throw 'detail cell not found' }
$r = $target.Current.BoundingRectangle
$x = [int]($r.X + $r.Width / 2); $y = [int]($r.Y + $r.Height / 2)
Write-Host "detail cell text='$($target.Current.Name)' center=($x,$y)"
Write-Host "  window under point: $([M]::At($x,$y))"

[M]::Click($x, $y)
Start-Sleep -Milliseconds 2000

$dlg = $null
foreach ($w in $AE::RootElement.FindAll($TS::Children, [System.Windows.Automation.Condition]::TrueCondition)) {
    try { if ($w.Current.ProcessId -eq $appPid -and $w.Current.Name -match '详情') { $dlg = $w; break } } catch {}
}
if (-not $dlg) {
    Write-Host "RESULT: dialog not opened"
} else {
    Write-Host "RESULT: dialog opened: '$($dlg.Current.Name)'"
}
