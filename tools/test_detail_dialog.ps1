param([string]$Out = 'shot_detail.png')

# Double-clicks the first row of the request-log grid and captures the detail
# dialog. Qt grids are not native windows, so drive them through UI Automation.
Add-Type -AssemblyName UIAutomationClient
Add-Type -AssemblyName UIAutomationTypes

$AE = [System.Windows.Automation.AutomationElement]
$TS = [System.Windows.Automation.TreeScope]
$CT = [System.Windows.Automation.ControlType]

$appPid = (Get-Process -Name MultiNodeGateway -ErrorAction Stop).Id
$root = $AE::RootElement

$main = $null
foreach ($w in $root.FindAll($TS::Children, [System.Windows.Automation.Condition]::TrueCondition)) {
    try {
        if ($w.Current.ProcessId -eq $appPid -and $w.Current.ControlType -eq $CT::Window) { $main = $w; break }
    } catch {}
}
if (-not $main) { throw 'main window not found' }

Add-Type @"
using System;using System.Runtime.InteropServices;
public class W {
  [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h,IntPtr a,int x,int y,int cx,int cy,uint f);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h,int c);
}
"@

# Make the window tall enough that the request-log rows are actually on screen
# (default 750px puts the log table below the visible desktop area here).
$hwnd = [IntPtr]$main.Current.NativeWindowHandle
if ($hwnd -ne [IntPtr]::Zero) {
    [void][W]::ShowWindow($hwnd, 3)   # maximize
    [void][W]::SetForegroundWindow($hwnd)
    Start-Sleep -Milliseconds 1500
    Write-Host "window maximized"
}

# Qt's UIA bridge caches geometry; re-acquire the window so the bounding boxes
# reflect the maximized layout.
$main = $null
foreach ($w in $root.FindAll($TS::Children, [System.Windows.Automation.Condition]::TrueCondition)) {
    try {
        if ($w.Current.ProcessId -eq $appPid -and $w.Current.ControlType -eq $CT::Window) { $main = $w; break }
    } catch {}
}
if (-not $main) { throw 'main window lost after resize' }

$gridCond = New-Object System.Windows.Automation.PropertyCondition($AE::ControlTypeProperty, $CT::Table)
$grids = $main.FindAll($TS::Descendants, $gridCond)
Write-Host "tables: $($grids.Count)"
if ($grids.Count -lt 2) { throw 'expected 2 tables (nodes + logs)' }

# Pick the first row of the LOG table (the last Table in the tree), then
# double-click it at its real screen position. Qt does not expose the
# SelectionItem pattern for its item views, so click with the mouse instead.
$logGrid = $grids[$grids.Count - 1]
$itemCond = New-Object System.Windows.Automation.PropertyCondition($AE::ControlTypeProperty, $CT::DataItem)
$items = $logGrid.FindAll($TS::Descendants, $itemCond)
Write-Host "log table cells: $($items.Count)"
if ($items.Count -eq 0) { throw 'no log rows' }

# Group cells into rows by their bounding-box Y, then take the topmost row.
$rows = @{}
foreach ($it in $items) {
    $r = $it.Current.BoundingRectangle
    if ($r.Width -le 0 -or $r.Height -le 0) { continue }
    $key = [int][Math]::Round($r.Y)
    if (-not $rows.ContainsKey($key)) { $rows[$key] = @() }
    $rows[$key] += ,@($r, $it)
}
if ($rows.Count -eq 0) { throw 'no visible log rows' }
$topY = ($rows.Keys | Sort-Object)[0]
$cells = $rows[$topY]
Write-Host "row at y=$topY with $($cells.Count) cells"

$rect = $cells[0][0]
$x = [int]($rect.X + 30)
$y = [int]($rect.Y + $rect.Height / 2)
Write-Host "log row 0 cell0 at ($x,$y)"

# Use the last cell of the row ("详情"), which opens the viewer on a single
# click. Qt does not surface a native double-click through UIA, and two rapid
# Invoke() calls arrive as two separate clicks.
$inv = $null
$detailCell = $cells[$cells.Count - 1][1]
foreach ($p in $detailCell.GetSupportedPatterns()) {
    if ($p.ProgrammaticName -match 'Invoke') { $inv = $detailCell.GetCurrentPattern($p); break }
}
if (-not $inv) { throw 'no InvokePattern on the detail cell' }
Write-Host "  invoking 详情 cell"
$inv.Invoke()
Start-Sleep -Milliseconds 1800

# The dialog is a child window of the app process, not a separate top-level
# UIA child, so search the whole process subtree for it.
$dlg = $null
$dlgCond = New-Object System.Windows.Automation.PropertyCondition($AE::NameProperty, '请求详情')
$dlg = $main.FindFirst($TS::Descendants, $dlgCond)
if (-not $dlg) {
    foreach ($w in $AE::RootElement.FindAll($TS::Children, [System.Windows.Automation.Condition]::TrueCondition)) {
        try {
            if ($w.Current.ProcessId -eq $appPid -and $w.Current.Name -match '详情') { $dlg = $w; break }
        } catch {}
    }
}
if (-not $dlg) { throw 'detail dialog did not open' }
Write-Host "dialog: '$($dlg.Current.Name)'"

$texts = $dlg.FindAll($TS::Descendants,
    (New-Object System.Windows.Automation.PropertyCondition($AE::ControlTypeProperty, $CT::Text)))
Write-Host "text elements: $($texts.Count)"
$n = 0
foreach ($t in $texts) {
    if ($n -ge 14) { break }
    $v = $t.Current.Name
    if ($v) { Write-Host ("   * " + $v.Substring(0, [Math]::Min(110, $v.Length))); $n++ }
}

& "$PSScriptRoot\screenshot.ps1" -Out $Out | Out-Null
Write-Host "screenshot saved: $Out"
