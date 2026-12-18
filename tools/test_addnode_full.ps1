param(
    [string]$Name = 'probe-node',
    [string]$Url  = 'http://127.0.0.1:18200/v1',
    [string]$PublicName = 'alt-qwen'
)

# Drives the whole add-node flow: fill URL -> auto-probe models -> pick the
# first model -> set a client-visible name -> save. Proves the dialog wiring.
Add-Type -AssemblyName UIAutomationClient
Add-Type -AssemblyName UIAutomationTypes

$AE = [System.Windows.Automation.AutomationElement]
$TS = [System.Windows.Automation.TreeScope]
$CT = [System.Windows.Automation.ControlType]

$appPid = (Get-Process -Name MultiNodeGateway -ErrorAction Stop).Id
$root = $AE::RootElement

function TopWins {
    $root.FindAll($TS::Children, [System.Windows.Automation.Condition]::TrueCondition)
}

function Find-MainWin {
    foreach ($w in (TopWins)) {
        try {
            if ($w.Current.ProcessId -eq $appPid -and $w.Current.ControlType -eq $CT::Window) { return $w }
        } catch {}
    }
    return $null
}

function Desc($el, $ctype) {
    $c = New-Object System.Windows.Automation.PropertyCondition($AE::ControlTypeProperty, $ctype)
    $el.FindAll($TS::Descendants, $c)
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

$main = Find-MainWin
if (-not $main) { throw 'main window not found' }
Write-Host "main pid=$appPid"

if (-not (Invoke-Btn $main '+ 新增节点')) { throw 'add button not found' }
Start-Sleep -Milliseconds 1500

# After opening, the modal's controls are descendants of the app window subtree.
$edits = Desc $main $CT::Edit
Write-Host "edit fields visible: $($edits.Count)"
$list = $edits | Where-Object { $_.Current.IsEnabled }
for ($i = 0; $i -lt $edits.Count; $i++) {
    Write-Host ("  [{0}] '{1}'" -f $i, $edits[$i].Current.Name)
}

# Playwright-style: set Name and URL. Index order follows creation order in the
# dialog: 0=name, 1=url, 2=key, 3=extra headers, 4=model text, 5=public name.
function SetVal($el, [string]$v) {
    $el.GetCurrentPattern([System.Windows.Automation.ValuePattern]::Pattern).SetValue($v)
}
SetVal $edits[0] $Name
SetVal $edits[1] $Url
Write-Host "  set name/url"

Start-Sleep -Milliseconds 300
if (-not (Invoke-Btn $main '自动探测模型')) { throw 'probe button not found' }

# Wait for the probe to finish (it is synchronous inside the dialog).
for ($i = 0; $i -lt 30; $i++) {
    Start-Sleep -Milliseconds 500
    $lists = Desc $main $CT::List
    if ($lists.Count -gt 0) {
        $itemC = New-Object System.Windows.Automation.PropertyCondition($AE::ControlTypeProperty, $CT::ListItem)
        $items = $lists[0].FindAll($TS::Descendants, $itemC)
        if ($items.Count -gt 0) {
            Write-Host "  probe returned $($items.Count) model(s):"
            foreach ($it in $items) { Write-Host "     - $($it.Current.Name)" }
            $items[0].GetCurrentPattern([System.Windows.Automation.SelectionItemPattern]::Pattern).Select()
            Write-Host "  selected first model"
            break
        }
    }
}

Start-Sleep -Milliseconds 400
$edits2 = Desc $main $CT::Edit
if ($edits2.Count -ge 6) {
    SetVal $edits2[5] $PublicName
    Write-Host "  set public name = $PublicName (model field now '$($edits2[4].Current.Value)')"
}

Start-Sleep -Milliseconds 300
if (-not (Invoke-Btn $main '保存')) { throw 'save button not found' }
Start-Sleep -Milliseconds 1800
Write-Host "saved"
