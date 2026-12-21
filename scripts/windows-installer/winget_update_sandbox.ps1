# Runs only inside the disposable Windows Sandbox created by
# scripts/test_winget_update.ps1. Windows PowerShell 5.1 compatible; never runs
# on the owner PC. It installs the older OkuFlow MSI, lets OkuFlow find the
# newer version through a local WinGet manifest, clicks Update available and
# Update now through UI Automation, and checks that WinGet upgraded OkuFlow,
# that OkuFlow opened again with a one-time "OkuFlow updated" notice, and that
# the next start shows no notice.
param([string]$InputDirectory = 'C:\OkuFlowFixture', [string]$WingetDirectory = 'C:\OkuFlowWinget',
      [string]$EvidenceDirectory = 'C:\OkuFlowEvidence')
$ErrorActionPreference = 'Stop'
if ($env:USERNAME -ne 'WDAGUtilityAccount') { throw 'Update acceptance requires the Windows Sandbox account.' }
$result = [ordered]@{ pass = $false; checks = @(); failure = $null; screenshots = @(); smartScreen = @(); network = $null }
function Write-Log([string]$Message) {
    Add-Content -LiteralPath (Join-Path $EvidenceDirectory 'guest.log') -Value ("{0:o} {1}" -f [DateTime]::UtcNow, $Message) -Encoding UTF8
}
function Assert-Update([bool]$Condition, [string]$Message) {
    if (-not $Condition) { Write-Log "FAIL $Message"; throw $Message }
    $result.checks += $Message
    Write-Log "PASS $Message"
}

Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes, System.Windows.Forms, System.Drawing
$uia = [System.Windows.Automation.AutomationElement]
$scope = [System.Windows.Automation.TreeScope]

function Save-Screenshot([string]$Name) {
    try {
        $bounds = [System.Windows.Forms.SystemInformation]::VirtualScreen
        $bitmap = New-Object System.Drawing.Bitmap $bounds.Width, $bounds.Height
        $graphics = [System.Drawing.Graphics]::FromImage($bitmap)
        $graphics.CopyFromScreen($bounds.Left, $bounds.Top, 0, 0, $bitmap.Size)
        $path = Join-Path $EvidenceDirectory "$Name.png"
        $bitmap.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
        $graphics.Dispose(); $bitmap.Dispose()
        $result.screenshots += "$Name.png"
    } catch { Write-Log "screenshot $Name failed: $($_.Exception.Message)" }
}

function Get-OkuFlowProcesses { @(Get-Process -Name OkuFlowApp -ErrorAction SilentlyContinue) }

# Elements of OkuFlow's own windows whose name matches; Qt corner controls are
# separate top-level windows, so every window of the process is searched.
function Find-OkuFlowElement([string]$Pattern, [System.Windows.Automation.ControlType]$Type) {
    foreach ($process in Get-OkuFlowProcesses) {
        $owned = New-Object System.Windows.Automation.PropertyCondition($uia::ProcessIdProperty, $process.Id)
        foreach ($window in $uia::RootElement.FindAll($scope::Children, $owned)) {
            $candidates = @($window) + @($window.FindAll($scope::Descendants,
                (New-Object System.Windows.Automation.PropertyCondition($uia::ControlTypeProperty, $Type))))
            foreach ($element in $candidates) {
                try {
                    if ($element.Current.ControlType -eq $Type -and $element.Current.Name -like $Pattern) { return $element }
                } catch { }
            }
        }
    }
    return $null
}

function Wait-OkuFlowElement([string]$Pattern, [System.Windows.Automation.ControlType]$Type, [int]$Seconds) {
    $deadline = [DateTime]::UtcNow.AddSeconds($Seconds)
    while ([DateTime]::UtcNow -lt $deadline) {
        $element = Find-OkuFlowElement $Pattern $Type
        if ($element) { return $element }
        Start-Sleep -Milliseconds 500
    }
    return $null
}

function Invoke-Element($Element) {
    $Element.GetCurrentPattern([System.Windows.Automation.InvokePattern]::Pattern).Invoke()
}

function Get-InstalledVersion([string]$UpgradeCode) {
    $installer = New-Object -ComObject WindowsInstaller.Installer
    $versions = @()
    foreach ($product in $installer.RelatedProducts($UpgradeCode)) { $versions += $installer.ProductInfo($product, 'VersionString') }
    return $versions
}

# WinGet marks the downloaded installer as coming from the internet, so
# SmartScreen checks it before it runs. The test MSI is unsigned and new:
# online, SmartScreen shows "Windows protected your PC" (More info, then Run
# anyway); offline it asks "Run" or "Don't Run". Users of an unsigned release
# see the same prompt. Answer as such a user would and record what appeared.
$script:smartScreenSteps = @()
# The prompt is web content inside a frame window that belongs to
# explorer.exe, not to smartscreen.exe, so it is found by its text.
function Find-SmartScreenPrompt {
    $okuflow = @(Get-OkuFlowProcesses | ForEach-Object { $_.Id })
    foreach ($window in $uia::RootElement.FindAll($scope::Children, [System.Windows.Automation.Condition]::TrueCondition)) {
        try { if ($okuflow -contains $window.Current.ProcessId) { continue } } catch { continue }
        $elements = @()
        try { $elements = @($window.FindAll($scope::Descendants, [System.Windows.Automation.Condition]::TrueCondition)) } catch { continue }
        $names = @($elements | ForEach-Object { try { $_.Current.Name } catch { } } | Where-Object { $_ })
        if ($names | Where-Object { $_ -match 'SmartScreen' }) {
            return [pscustomobject]@{ Elements = $elements; Text = $names -join ' | ' }
        }
    }
    return $null
}
function Approve-SmartScreen {
    $prompt = Find-SmartScreenPrompt
    if (-not $prompt) { return }
    $invoke = [System.Windows.Automation.InvokePattern]::Pattern.Id
    foreach ($name in 'Run anyway', 'Run', 'More info') {
        $element = $prompt.Elements | Where-Object {
            try { $_.Current.Name -eq $name -and (@($_.GetSupportedPatterns() | ForEach-Object { $_.Id }) -contains $invoke) } catch { $false }
        } | Select-Object -First 1
        if (-not $element) { continue }
        $script:smartScreenSteps += $name
        Save-Screenshot ("smartscreen-{0}" -f $script:smartScreenSteps.Count)
        Write-Log "SmartScreen: $($prompt.Text); selecting $name"
        Invoke-Element $element
        Start-Sleep -Seconds 1
        return
    }
}

function Wait-Until([scriptblock]$Condition, [int]$Seconds) {
    $deadline = [DateTime]::UtcNow.AddSeconds($Seconds)
    while ([DateTime]::UtcNow -lt $deadline) {
        if (& $Condition) { return $true }
        Start-Sleep -Milliseconds 500
    }
    return [bool](& $Condition)
}

$server = $null
try {
    $inputData = Get-Content (Join-Path $InputDirectory 'input.json') -Raw | ConvertFrom-Json
    $older = $inputData.olderVersion
    $newer = $inputData.newerVersion
    $install = Join-Path $env:ProgramFiles 'OkuFlow'
    $settings = Join-Path $env:APPDATA 'OkuFlow\OkuFlow\settings.json'
    Write-Log "update acceptance $older -> $newer"
    $result.network = [bool](Get-NetAdapter -ErrorAction SilentlyContinue | Where-Object { $_.Status -eq 'Up' })
    Write-Log "network adapter up: $($result.network)"

    # WinGet is not part of Windows Sandbox; add App Installer from the
    # offline release packages the host verified.
    $packages = $WingetDirectory
    foreach ($dependency in Get-ChildItem -LiteralPath (Join-Path $packages 'dependencies') -Recurse -Include *.appx, *.msix |
             Where-Object { $_.FullName -match '\\x64\\' }) {
        Add-AppxPackage -Path $dependency.FullName
    }
    Add-AppxPackage -Path (Join-Path $packages 'Microsoft.DesktopAppInstaller_8wekyb3d8bbwe.msixbundle')
    $winget = Join-Path $env:LOCALAPPDATA 'Microsoft\WindowsApps\winget.exe'
    Assert-Update (Wait-Until { Test-Path -LiteralPath $winget } 120) 'WinGet is installed in the sandbox'
    Write-Log ("winget " + (& $winget --version))
    & $winget settings --enable LocalManifestFiles | Out-Null
    Assert-Update ($LASTEXITCODE -eq 0) 'WinGet allows the local test manifest'

    # Serve the newer MSI on loopback for the manifest's InstallerUrl.
    $server = Start-Job -ArgumentList (Join-Path $InputDirectory 'newer.msi'), $inputData.port, $inputData.installerPath -ScriptBlock {
        param($Path, $Port, $UrlPath)
        $listener = New-Object System.Net.HttpListener
        $listener.Prefixes.Add("http://127.0.0.1:$Port/")
        $listener.Start()
        while ($listener.IsListening) {
            # Wait in short slices so Stop-Job can end the server promptly.
            $pending = $listener.GetContextAsync()
            while (-not $pending.Wait(500)) { }
            $context = $pending.Result
            try {
                if ($context.Request.Url.AbsolutePath -ne $UrlPath) { $context.Response.StatusCode = 404; continue }
                $file = [IO.File]::OpenRead($Path)
                $context.Response.ContentType = 'application/octet-stream'
                $context.Response.ContentLength64 = $file.Length
                if ($context.Request.HttpMethod -ne 'HEAD') { $file.CopyTo($context.Response.OutputStream) }
                $file.Dispose()
            } catch { } finally { try { $context.Response.Close() } catch { } }
        }
    }
    $url = "http://127.0.0.1:$($inputData.port)$($inputData.installerPath)"
    Assert-Update (Wait-Until { try { (Invoke-WebRequest -Uri $url -Method Head -UseBasicParsing).StatusCode -eq 200 } catch { $false } } 30) 'Loopback installer source answers'

    $log = Join-Path $EvidenceDirectory 'install-older.log'
    $process = Start-Process msiexec.exe -ArgumentList @('/i', "`"$(Join-Path $InputDirectory 'older.msi')`"", '/qn', '/norestart', '/l*v', "`"$log`"") -Wait -PassThru
    Assert-Update ($process.ExitCode -eq 0) "OkuFlow $older installs"
    Assert-Update ((Get-InstalledVersion $inputData.upgradeCode) -contains $older) "Windows Installer reports OkuFlow $older"
    $runtime = Start-Process (Join-Path $install 'app\vc_redist.x64.exe') -ArgumentList '/install', '/quiet', '/norestart' -Wait -PassThru
    Assert-Update ($runtime.ExitCode -in 0, 1638, 3010) 'Microsoft runtime is present for OkuFlow'

    # The first start of the older version records it and shows no notice.
    $env:OKUFLOW_TEST_UPDATE_MANIFEST = Join-Path $InputDirectory 'manifest'
    Start-Process (Join-Path $install 'oku_flow.exe') -WorkingDirectory $install
    Assert-Update (Wait-Until { (Get-OkuFlowProcesses).Count -gt 0 } 60) "OkuFlow $older starts"
    $first = (Get-OkuFlowProcesses)[0].Id
    # The first automatic check runs a minute after start, long after the
    # Simple chrome has faded. The pointer stays still: finding the update
    # must reveal the chrome by itself.
    $update = Wait-OkuFlowElement "Update OkuFlow to $newer" ([System.Windows.Automation.ControlType]::Button) 240
    Save-Screenshot '1-update-available'
    Assert-Update ($null -ne $update) "OkuFlow $older shows Update available for $newer without the pointer moving"
    Assert-Update ($null -eq (Find-OkuFlowElement 'OkuFlow updated' ([System.Windows.Automation.ControlType]::Window))) 'A fresh installation shows no update notice'
    Invoke-Element $update
    $confirm = Wait-OkuFlowElement 'Update now' ([System.Windows.Automation.ControlType]::Button) 30
    Save-Screenshot '2-confirm'
    Assert-Update ($null -ne $confirm) 'Selecting Update available asks for confirmation'
    Invoke-Element $confirm

    Assert-Update (Wait-Until { -not (Get-Process -Id $first -ErrorAction SilentlyContinue) } 120) 'OkuFlow closes for the update'
    Assert-Update (Wait-Until { Approve-SmartScreen; (Get-InstalledVersion $inputData.upgradeCode) -contains $newer } 900) "WinGet installs OkuFlow $newer"
    if ($script:smartScreenSteps.Count) {
        $result.checks += "SmartScreen asked about the unsigned installer; $($script:smartScreenSteps -join ', then ') continued the update"
    }
    $result.smartScreen = @($script:smartScreenSteps)
    Assert-Update (@(Get-InstalledVersion $inputData.upgradeCode).Count -eq 1) 'The older version is replaced, not installed side by side'
    Assert-Update ((Test-Path -LiteralPath (Join-Path $install 'oku_flow.exe')) -and (Test-Path -LiteralPath (Join-Path $install 'app\OkuFlowApp.exe'))) 'The upgraded installation is complete'
    Assert-Update (Wait-Until { @(Get-OkuFlowProcesses | Where-Object { $_.Id -ne $first }).Count -gt 0 } 120) 'OkuFlow opens again after the update'
    $notice = Wait-OkuFlowElement 'OkuFlow updated' ([System.Windows.Automation.ControlType]::Window) 60
    Save-Screenshot '3-updated-notice'
    Assert-Update ($null -ne $notice) 'The first start of the new version announces the update'
    $text = @($notice.FindAll($scope::Descendants, [System.Windows.Automation.Condition]::TrueCondition) | ForEach-Object { $_.Current.Name }) -join ' | '
    Write-Log "notice: $text"
    Assert-Update ($text -like "*OkuFlow was updated to version $newer.*") 'The notice names the new version'
    $ok = $notice.FindFirst($scope::Descendants, (New-Object System.Windows.Automation.AndCondition(
        (New-Object System.Windows.Automation.PropertyCondition($uia::ControlTypeProperty, [System.Windows.Automation.ControlType]::Button)),
        (New-Object System.Windows.Automation.PropertyCondition($uia::NameProperty, 'OK')))))
    Assert-Update ($null -ne $ok) 'The notice can be dismissed'
    Invoke-Element $ok
    Assert-Update (Wait-Until { $null -eq (Find-OkuFlowElement 'OkuFlow updated' ([System.Windows.Automation.ControlType]::Window)) } 15) 'The notice closes'
    Start-Sleep -Seconds 3
    $stored = Get-Content -LiteralPath $settings -Raw | ConvertFrom-Json
    Assert-Update ($stored.ui.lastRunVersion -eq $newer) 'Settings record the new version as seen'

    foreach ($process in Get-OkuFlowProcesses) { [void]$process.CloseMainWindow() }
    if (-not (Wait-Until { (Get-OkuFlowProcesses).Count -eq 0 } 60)) {
        Write-Log 'OkuFlow did not close on request; stopping it'
        Get-OkuFlowProcesses | Stop-Process -Force
    }
    Start-Process (Join-Path $install 'oku_flow.exe') -WorkingDirectory $install
    Assert-Update (Wait-Until { (Get-OkuFlowProcesses).Count -gt 0 } 60) 'OkuFlow starts again'
    Start-Sleep -Seconds 20
    Assert-Update ($null -eq (Find-OkuFlowElement 'OkuFlow updated' ([System.Windows.Automation.ControlType]::Window))) 'The second start shows no update notice'
    # The first automatic check runs a minute after start, and a found update
    # reveals the faded chrome by itself (checked on the first start), so no
    # button by then means nothing was offered.
    $offered = Wait-OkuFlowElement 'Update OkuFlow to*' ([System.Windows.Automation.ControlType]::Button) 90
    Save-Screenshot '4-second-start'
    Assert-Update ($null -eq $offered) 'No update is offered once current, after the first automatic check'
    $result.pass = $true
} catch {
    $result.failure = $_.Exception.Message
    Save-Screenshot 'failure'
    try {
        $lines = foreach ($process in Get-OkuFlowProcesses) {
            "process $($process.Id) responding=$($process.Responding)"
            $owned = New-Object System.Windows.Automation.PropertyCondition($uia::ProcessIdProperty, $process.Id)
            foreach ($window in $uia::RootElement.FindAll($scope::Children, $owned)) {
                "window '$($window.Current.Name)' $($window.Current.BoundingRectangle) offscreen=$($window.Current.IsOffscreen)"
                foreach ($element in $window.FindAll($scope::Descendants, [System.Windows.Automation.Condition]::TrueCondition)) {
                    try { "  $($element.Current.ControlType.ProgrammaticName) '$($element.Current.Name)' offscreen=$($element.Current.IsOffscreen)" } catch { }
                }
            }
        }
        $lines | Set-Content (Join-Path $EvidenceDirectory 'failure-uia.txt') -Encoding UTF8
    } catch { Write-Log "UI Automation dump failed: $($_.Exception.Message)" }
} finally {
    foreach ($process in Get-OkuFlowProcesses) { try { [void]$process.CloseMainWindow() } catch { } }
    if ($server) { Stop-Job $server -ErrorAction SilentlyContinue }
    # OkuFlow's Debug folder (Documents\OkuFlow\Debug) holds the update
    # helper's update.log next to the application logs.
    $debug = Join-Path ([Environment]::GetFolderPath('MyDocuments')) 'OkuFlow\Debug'
    if (Test-Path -LiteralPath $debug) { Copy-Item -LiteralPath $debug -Destination (Join-Path $EvidenceDirectory 'okuflow-debug') -Recurse -ErrorAction SilentlyContinue }
    $diagnostics = Join-Path $env:LOCALAPPDATA 'Packages\Microsoft.DesktopAppInstaller_8wekyb3d8bbwe\LocalState\DiagOutputDir'
    if (Test-Path $diagnostics) { Copy-Item -LiteralPath $diagnostics -Destination (Join-Path $EvidenceDirectory 'winget-logs') -Recurse -ErrorAction SilentlyContinue }
    Copy-Item -LiteralPath $settings -Destination (Join-Path $EvidenceDirectory 'settings.json') -ErrorAction SilentlyContinue
    $result | ConvertTo-Json -Depth 5 | Set-Content (Join-Path $EvidenceDirectory 'result.tmp') -Encoding UTF8
    Move-Item -LiteralPath (Join-Path $EvidenceDirectory 'result.tmp') -Destination (Join-Path $EvidenceDirectory 'result.json')
    # This shuts down only the disposable guest, ending its owned Sandbox session.
    Start-Process shutdown.exe -ArgumentList '/s /t 0' -WindowStyle Hidden
}
