param(
    [string]$ButtonText = '启动服务'
)

# Qt widgets are not native child windows, so we drive the app through UI
# Automation (Qt ships a UIA accessibility bridge).
Add-Type -AssemblyName UIAutomationClient
Add-Type -AssemblyName UIAutomationTypes

$root = [System.Windows.Automation.AutomationElement]::RootElement
$cond = New-Object System.Windows.Automation.PropertyCondition(
    [System.Windows.Automation.AutomationElement]::NameProperty,
    'MultiNode Gateway — 多节点中转')
$win = $root.FindFirst([System.Windows.Automation.TreeScope]::Children, $cond)
if (-not $win) { throw 'main window not found via UIA' }
Write-Host "window: $($win.Current.Name)"

$btnCond = New-Object System.Windows.Automation.PropertyCondition(
    [System.Windows.Automation.AutomationElement]::ControlTypeProperty,
    [System.Windows.Automation.ControlType]::Button)

$buttons = $win.FindAll([System.Windows.Automation.TreeScope]::Descendants, $btnCond)
Write-Host "buttons found: $($buttons.Count)"
foreach ($b in $buttons) {
    $n = $b.Current.Name
    Write-Host "  button: '$n'"
}

$target = $null
foreach ($b in $buttons) {
    if ($b.Current.Name -like "*$ButtonText*") { $target = $b; break }
}
if (-not $target) { throw "no button matching '$ButtonText'" }

$pattern = $target.GetCurrentPattern([System.Windows.Automation.InvokePattern]::Pattern)
$pattern.Invoke()
Write-Host "invoked: '$($target.Current.Name)'"
