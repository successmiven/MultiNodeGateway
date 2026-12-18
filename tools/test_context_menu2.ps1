# Right-click the log table, then LEFT-CLICK the menu item with the real mouse.
# UIA's InvokePattern on a Qt menu action can trigger the action without
# QMenu::exec() returning it, which would skip our chosen-action branch.
Add-Type -AssemblyName UIAutomationClient
Add-Type -AssemblyName UIAutomationTypes
Add-Type @"
using System;using System.Runtime.InteropServices;
public class MC {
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
$main = Get-Main
$hwnd = [IntPtr]$main.Current.NativeWindowHandle
[void][MC]::ShowWindow($hwnd, 3)
[void][MC]::SetForegroundWindow($hwnd)
Start-Sleep -Milliseconds 1200
$main = Get-Main

$tables = $main.FindAll($TS::Descendants,
    (New-Object System.Windows.Automation.PropertyCondition($AE::ControlTypeProperty, $CT::Table)))
$log = $tables[$tables.Count - 1]
$cells = $log.FindAll($TS::Descendants,
    (New-Object System.Windows.Automation.PropertyCondition($AE::ControlTypeProperty, $CT::DataItem)))
# Find the cell whose text is our target model, then right-click that row.
$target = $null
foreach ($c in $cells) {
    if ($c.Current.Name -eq 'DELETE-ME') { $target = $c; break }
}
if (-not $target) {
    Write-Host "cells visible: $(($cells | ForEach-Object { $_.Current.Name }) -join ', ')"
    throw 'target row cell not found'
}
$r0 = $target.Current.BoundingRectangle
Write-Host "target cell '$($target.Current.Name)' at ($([int]$r0.X),$([int]$r0.Y))"
[MC]::Click([int]($r0.X + $r0.Width/2), [int]($r0.Y + $r0.Height/2), $true)
Start-Sleep -Milliseconds 1200

$name = '删除这条记录'
$item = $AE::RootElement.FindFirst($TS::Descendants,
    (New-Object System.Windows.Automation.PropertyCondition($AE::NameProperty, $name)))
if (-not $item) { throw "menu item '$name' not found" }
$r = $item.Current.BoundingRectangle
Write-Host "menu item rect: ($([int]$r.X),$([int]$r.Y)) $([int]$r.Width)x$([int]$r.Height)"
[MC]::Click([int]($r.X + $r.Width/2), [int]($r.Y + $r.Height/2), $false)
Start-Sleep -Milliseconds 1500
Write-Host "left-clicked '$name'"
