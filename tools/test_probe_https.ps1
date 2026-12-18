param(
    [string]$Url = 'https://maas-api.cn-huabei-1.xf-yun.com/v2',
    [string]$Key = 'ak-0d504a70e939f8e9e9c72a84750ce91c'
)

# Open "新增节点", fill Base URL + API Key, click "自动探测模型", and report the
# models the dialog found. This exercises the TLS probe path.
Add-Type -AssemblyName UIAutomationClient
Add-Type -AssemblyName UIAutomationTypes

$AE = [System.Windows.Automation.AutomationElement]
$TS = [System.Windows.Automation.TreeScope]
$CT = [System.Windows.Automation.ControlType]
$appPid = (Get-Process -Name MultiNodeGateway -ErrorAction Stop).Id

function Find-Main {
    foreach ($w in $AE::RootElement.FindAll($TS::Children, [System.Windows.Automation.Condition]::TrueCondition)) {
        try { if ($w.Current.ProcessId -eq $appPid -and $w.Current.ControlType -eq $CT::Window) { return $w } } catch {}
    }
    return $null
}
function Desc($el, $ctype) {
    $el.FindAll($TS::Descendants, (New-Object System.Windows.Automation.PropertyCondition($AE::ControlTypeProperty, $ctype)))
}
function Invoke-Btn($el, [string]$text) {
    foreach ($b in (Desc $el $CT::Button)) {
        if ($b.Current.Name -like "*$text*") {
            $b.GetCurrentPattern([System.Windows.Automation.InvokePattern]::Pattern).Invoke()
            Write-Host "  click: '$($b.Current.Name)'"
            return $true
        }
    }
    return $false
}

$main = Find-Main
if (-not $main) { throw 'main window not found' }
if (-not (Invoke-Btn $main '+ 新增节点')) { throw 'add button not found' }
Start-Sleep -Milliseconds 1500

$edits = Desc $main $CT::Edit
Write-Host "edits: $($edits.Count)"
if ($edits.Count -lt 2) { throw 'dialog fields not found' }
$edits[0].GetCurrentPattern([System.Windows.Automation.ValuePattern]::Pattern).SetValue('https-probe-test')
$edits[1].GetCurrentPattern([System.Windows.Automation.ValuePattern]::Pattern).SetValue($Url)
Write-Host "  set url = $Url"
if ($edits.Count -ge 3) {
    $edits[2].GetCurrentPattern([System.Windows.Automation.ValuePattern]::Pattern).SetValue($Key)
    Write-Host "  set api key"
}

Start-Sleep -Milliseconds 300
if (-not (Invoke-Btn $main '自动探测模型')) { throw 'probe button not found' }

# The probe is synchronous; poll for list items or a status message.
$found = $false
for ($i = 0; $i -lt 40; $i++) {
    Start-Sleep -Milliseconds 500
    $lists = Desc $main $CT::List
    if ($lists.Count -gt 0) {
        $items = $lists[0].FindAll($TS::Descendants,
            (New-Object System.Windows.Automation.PropertyCondition($AE::ControlTypeProperty, $CT::ListItem)))
        if ($items.Count -gt 0) {
            Write-Host "  PROBE FOUND $($items.Count) model(s):"
            foreach ($it in $items) { Write-Host "     - $($it.Current.Name)" }
            $found = $true
            break
        }
    }
    # Surface the status label text if the probe failed.
    $texts = Desc $main $CT::Text
    foreach ($t in $texts) {
        $n = $t.Current.Name
        if ($n -match '未找到|失败|HTTP|探测') { Write-Host "  status: $n" }
    }
}
if (-not $found) { Write-Host "  PROBE RETURNED NO MODELS" }

# Close the dialog without saving.
if (-not (Invoke-Btn $main '取消')) { Invoke-Btn $main '关闭' | Out-Null }
Start-Sleep -Milliseconds 500
Write-Host "done"
