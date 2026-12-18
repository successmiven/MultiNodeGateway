# Right-click -> 清空全部日志 -> confirm "Yes", then check the table is empty.
Add-Type -AssemblyName UIAutomationClient
Add-Type -AssemblyName UIAutomationTypes
Add-Type @"
using System;using System.Runtime.InteropServices;
public class MC2 {
 [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
 [DllImport("user32.dll")] public static extern void mouse_event(uint f, uint dx, uint dy, uint d, IntPtr e);
 [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
 [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int c);
 public static void Click(int x, int y, bool right) {
   SetCursorPos(x, y); System.Threading.Thread.Sleep(350);
   uint down = right ? 0x0008u : 0x0002u;
   uint up   = right ? 0x0010u : 0x0004u;
   mouse_event(down,0,0,0,IntPtr.Zero); System.Threading.Thread.Sleep(90);
   mouse_event(up,0,0,0,IntPtr.Zero);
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
function Click-ByName([string]$name, [bool]$right) {
    $el = $AE::RootElement.FindFirst($TS::Descendants,
        (New-Object System.Windows.Automation.PropertyCondition($AE::NameProperty, $name)))
    if (-not $el) { return $false }
    $r = $el.Current.BoundingRectangle
    if ($r.Width -le 0) { return $false }
    [MC2]::Click([int]($r.X + $r.Width/2), [int]($r.Y + $r.Height/2), $right) | Out-Null
    return $true
}

$main = Get-Main
$hwnd = [IntPtr]$main.Current.NativeWindowHandle
[void][MC2]::ShowWindow($hwnd, 3)
[void][MC2]::SetForegroundWindow($hwnd)
Start-Sleep -Milliseconds 1200
$main = Get-Main

# Right-click any log cell.
$tables = $main.FindAll($TS::Descendants,
    (New-Object System.Windows.Automation.PropertyCondition($AE::ControlTypeProperty, $CT::Table)))
$log = $tables[$tables.Count - 1]
$cells = $log.FindAll($TS::Descendants,
    (New-Object System.Windows.Automation.PropertyCondition($AE::ControlTypeProperty, $CT::DataItem)))
if ($cells.Count -eq 0) { throw 'log table is empty' }
$r0 = $cells[0].Current.BoundingRectangle
[MC2]::Click([int]($r0.X + $r0.Width/2), [int]($r0.Y + $r0.Height/2), $true)
Start-Sleep -Milliseconds 1200

if (-not (Click-ByName '清空全部日志' $false)) { throw 'clear menu item not found' }
Write-Host "clicked 清空全部日志"
Start-Sleep -Milliseconds 1400

# Confirmation dialog: click Yes.
$yes = $AE::RootElement.FindFirst($TS::Descendants,
    (New-Object System.Windows.Automation.PropertyCondition($AE::NameProperty, 'Yes')))
if (-not $yes) {
    $yes = $AE::RootElement.FindFirst($TS::Descendants,
        (New-Object System.Windows.Automation.PropertyCondition($AE::NameProperty, '是')))
}
if (-not $yes) {
    $btns = $AE::RootElement.FindAll($TS::Descendants,
        (New-Object System.Windows.Automation.PropertyCondition($AE::ControlTypeProperty, $CT::Button)))
    Write-Host "buttons on screen: $(($btns | ForEach-Object { $_.Current.Name }) -join ', ')"
    throw 'confirmation button not found'
}
$r = $yes.Current.BoundingRectangle
[MC2]::Click([int]($r.X + $r.Width/2), [int]($r.Y + $r.Height/2), $false) | Out-Null
Write-Host "confirmed clear"
Start-Sleep -Milliseconds 1500
