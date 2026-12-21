<#
Smoke-test one Remora installer end to end on a clean profile (bd remora-26w7.2): the exact
artifact, its installed CLI and QEMU, and Remora's Linux guest up to real Docker, then a stop, a
warm start, a cold restart that keeps its data, and an uninstall that leaves the machine as it was.

    powershell -NoProfile -ExecutionPolicy Bypass -File windows-installer-smoke.ps1 `
        -Installer Remora-setup.exe -Out smoke-results [-Accel tcg|whpx] [-NegativeControls]

Run it as an administrator (the installer asks for one), in ONE session: a Windows job object ends
the guest's QEMU when the session that started it ends, so the start, the checks and the stop all
happen inside this script.

Writes <Out>\receipt.json (what was tested, on what, and every stage's outcome), summary.txt and
bounded logs. A stage that did not run is recorded as skipped, never as passed, and any failed or
skipped required stage fails the run. Exit code: 0 passed, 1 failed, 2 usage.

-Android goes on from Docker to the default runner a new user Connects to: `remora up` with no
profile, which fetches and verifies the public Android image, boots it, and must report
sys.boot_completed=1 over ADB and open Settings. Whether a mirror window appears is recorded but
not required: it needs a desktop session and, under TCG, cannot show the screen at all.

-NegativeControls copies the installed qemu\ folder once per runtime DLL it must not run without
(SDL, OpenSSL 3) with that DLL removed, and requires each copy to fail its load check before the
deadline. An earlier QEMU archive passed its integrity checks while missing both; only running it
on Windows caught that. It does the same for remora.exe without libssl-3, which must still load
but refuse to let phones in.
#>
param(
    [Parameter(Mandatory = $true)] [string]$Installer,
    [string]$Out = 'smoke-results',
    [string]$InstallDir = (Join-Path $env:SystemDrive 'RemoraSmoke'),
    [ValidateSet('tcg', 'whpx')] [string]$Accel = 'tcg',
    # Boot to Docker is ~10 s on a hypervisor and minutes under TCG; Remora's own wait under TCG
    # is 15 minutes, so the harness allows a little more and lets Remora's message win.
    [int]$GuestBudgetSec = 1080,
    [int]$LoadBudgetSec = 60,
    [switch]$NegativeControls,
    # Android on the default runner: the first Connect a new user makes, through image fetch and
    # boot to an app. Minutes on a hypervisor; impractical under TCG.
    [switch]$Android,
    [int]$AndroidBudgetSec = 2400,
    [switch]$KeepInstalled
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2

if (-not (Test-Path -LiteralPath $Installer -PathType Leaf)) {
    Write-Error "no installer at $Installer"
    exit 2
}
$Installer = (Resolve-Path -LiteralPath $Installer).Path
New-Item -ItemType Directory -Force -Path $Out | Out-Null
$Out = (Resolve-Path -LiteralPath $Out).Path
$Logs = Join-Path $Out 'logs'
New-Item -ItemType Directory -Force -Path $Logs | Out-Null
# Where programs write their output while they run. Not under $Out: QEMU, which `guest start`
# leaves running, can inherit these files and hold them open, and what is uploaded must be bounded.
$Raw = Join-Path ([IO.Path]::GetTempPath()) "remora-smoke-raw-$(Get-Date -Format yyyyMMddHHmmss)"
New-Item -ItemType Directory -Force -Path $Raw | Out-Null

# A program that cannot load a DLL normally raises a "system error" dialog and waits for someone
# to close it, which in a headless session is forever: the silent DLL failure this harness exists
# to catch. With critical-error boxes off — inherited by every child — the loader fails the
# process at once with STATUS_DLL_NOT_FOUND instead. The deadlines below remain for anything else.
Add-Type -Namespace RemoraSmoke -Name Native -MemberDefinition @'
[DllImport("kernel32.dll")] public static extern uint SetErrorMode(uint mode);
'@
[void][RemoraSmoke.Native]::SetErrorMode(0x0001 -bor 0x0002) # SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX

# NTSTATUS exit codes as the signed 32-bit values a process reports (hex literals this large parse
# differently in Windows PowerShell and PowerShell 7).
$StatusNames = @{
    -1073741515 = 'a DLL was not found (STATUS_DLL_NOT_FOUND, 0xC0000135)'
    -1073741511 = 'a DLL lacks an entry point (STATUS_ENTRYPOINT_NOT_FOUND, 0xC0000139)'
    -1073741502 = 'a DLL failed to initialise (STATUS_DLL_INIT_FAILED, 0xC0000142)'
    -1073741701 = 'an image is invalid or of the wrong architecture (STATUS_INVALID_IMAGE_FORMAT, 0xC000007B)'
    -1073741819 = 'an access violation (STATUS_ACCESS_VIOLATION, 0xC0000005)'
}

# Read a file another process may still hold open for writing.
function Read-Shared([string]$Path) {
    if (-not (Test-Path -LiteralPath $Path)) { return '' }
    $fs = [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]'ReadWrite, Delete')
    try { (New-Object IO.StreamReader($fs)).ReadToEnd() } finally { $fs.Dispose() }
}

function Save-Bounded([string]$Text, [string]$Path, [int]$Max = 262144) {
    # Head and tail of anything longer than Max bytes: what started and how it ended.
    if ($null -eq $Text) { $Text = '' }
    if ($Text.Length -gt $Max) {
        $head = [int]($Max / 4)
        $Text = $Text.Substring(0, $head) + "`n[... $($Text.Length - $Max) characters cut ...]`n" +
            $Text.Substring($Text.Length - ($Max - $head))
    }
    [IO.File]::WriteAllText($Path, $Text)
}

# Run a program with a deadline. Its output goes to FILES, not pipes: `guest start` leaves QEMU
# running, and a child that inherited a pipe would keep it open, so a pipe reader would wait for
# QEMU to exit rather than for the command. Past the deadline the whole tree is killed.
function Invoke-Timed([string]$Name, [string]$File, [string[]]$Arguments, [int]$TimeoutSec) {
    $stdout = Join-Path $Raw "$Name.out.txt"
    $stderr = Join-Path $Raw "$Name.err.txt"
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $start = @{
        FilePath = $File; PassThru = $true; NoNewWindow = $true
        RedirectStandardOutput = $stdout; RedirectStandardError = $stderr
    }
    if ($Arguments -and $Arguments.Count) { $start.ArgumentList = $Arguments }
    try {
        $p = Start-Process @start
    } catch {
        return [pscustomobject]@{ ExitCode = $null; TimedOut = $false; Seconds = 0.0
            Out = ''; Err = "could not start: $($_.Exception.Message)"; Status = 'not started' }
    }
    $null = $p.Handle # without a handle taken now, ExitCode can come back empty after exit
    $timedOut = -not $p.WaitForExit($TimeoutSec * 1000)
    if ($timedOut) {
        & taskkill.exe /T /F /PID $p.Id 2>&1 | Out-Null
        $null = $p.WaitForExit(15000)
    }
    $sw.Stop()
    $code = if ($timedOut) { $null } else { $p.ExitCode }
    $o = Read-Shared $stdout
    $e = Read-Shared $stderr
    Save-Bounded $o (Join-Path $Logs "$Name.out.txt")
    Save-Bounded $e (Join-Path $Logs "$Name.err.txt")
    $status = if ($timedOut) { "no exit within $TimeoutSec s" }
        elseif ($StatusNames.ContainsKey([int]$code)) { $StatusNames[[int]$code] }
        else { "exit $code" }
    [pscustomobject]@{ ExitCode = $code; TimedOut = $timedOut; Seconds = [math]::Round($sw.Elapsed.TotalSeconds, 1)
        Out = $o; Err = $e; Status = $status }
}

$receipt = [ordered]@{
    schema = 1
    harness = 'tools/windows-installer-smoke.ps1'
    startedAt = (Get-Date).ToUniversalTime().ToString('o')
    accel = $Accel
    installer = [ordered]@{}
    host = [ordered]@{}
    digests = [ordered]@{}
    versions = [ordered]@{}
    stages = New-Object System.Collections.ArrayList
    negativeControls = New-Object System.Collections.ArrayList
    result = 'failed'
}
$failed = $false

# One stage: its outcome, time and detail go in the receipt. A required stage that fails, or is
# skipped because one before it failed, fails the run.
function Invoke-Stage([string]$Name, [scriptblock]$Body, [switch]$Optional, [switch]$Always) {
    $entry = [ordered]@{ name = $Name; required = (-not $Optional); status = 'skipped'; seconds = 0.0; detail = '' }
    if ($script:failed -and -not $Always) {
        $entry.detail = 'not run: an earlier required stage failed'
        [void]$script:receipt.stages.Add($entry)
        if (-not $Optional) { Write-Host "[skip] $Name" }
        return
    }
    Write-Host "[....] $Name"
    $sw = [Diagnostics.Stopwatch]::StartNew()
    try {
        $detail = & $Body
        $entry.status = 'passed'
        $entry.detail = [string]($detail -join ' ')
    } catch {
        $entry.status = 'failed'
        $entry.detail = $_.Exception.Message
        if (-not $Optional) { $script:failed = $true }
    }
    $sw.Stop()
    $entry.seconds = [math]::Round($sw.Elapsed.TotalSeconds, 1)
    [void]$script:receipt.stages.Add($entry)
    Write-Host ("[{0}] {1} ({2} s) {3}" -f $entry.status, $Name, $entry.seconds, $entry.detail)
}

function Assert-Ok($r, [string]$What) {
    if ($r.TimedOut -or $r.ExitCode -ne 0) {
        # Progress goes to stderr and the verdict to stdout, so stdout's end is the reason.
        $last = (($r.Err + "`n" + $r.Out).Trim() -split "`n" | Where-Object { $_.Trim() } |
                 Select-Object -Last 3 | ForEach-Object { $_.Trim() }) -join ' | '
        throw "$What failed: $($r.Status). $last"
    }
}

# A field of a receipt-adjacent JSON object, or $null: older Remoras write fewer fields, and
# strict mode would otherwise turn an absent one into a crash outside any stage.
function Get-Field($Object, [string]$Name) {
    if ($null -eq $Object) { return $null }
    $p = $Object.PSObject.Properties[$Name]
    if ($p) { $p.Value } else { $null }
}

$Remora = Join-Path $InstallDir 'remora.exe'
$QemuDir = Join-Path $InstallDir 'qemu'
$QemuSystem = Join-Path $QemuDir 'qemu-system-x86_64.exe'
$QemuImg = Join-Path $QemuDir 'qemu-img.exe'
$RemoraHome = Join-Path $env:LOCALAPPDATA 'remora'
$Backup = "$RemoraHome.smoke-backup-$(Get-Date -Format yyyyMMddHHmmss)"
$profileMoved = $false

Invoke-Stage 'host' {
    $os = Get-CimInstance Win32_OperatingSystem
    $cpu = Get-CimInstance Win32_Processor | Select-Object -First 1
    $cs = Get-CimInstance Win32_ComputerSystem
    $whpx = try { (Get-WindowsOptionalFeature -Online -FeatureName HypervisorPlatform).State.ToString() } catch { 'unknown' }
    $receipt.host = [ordered]@{
        windows = $os.Caption; version = $os.Version; build = [int]$os.BuildNumber
        architecture = $os.OSArchitecture; cpu = $cpu.Name.Trim(); logicalProcessors = $cs.NumberOfLogicalProcessors
        memoryGiB = [math]::Round($cs.TotalPhysicalMemory / 1GB, 1)
        hypervisorPresent = [bool]$cs.HypervisorPresent
        virtualizationFirmwareEnabled = [bool]$cpu.VirtualizationFirmwareEnabled
        hypervisorPlatformFeature = $whpx
        powershell = $PSVersionTable.PSVersion.ToString()
    }
    "$($os.Caption) $($os.Version) on $($cpu.Name.Trim()), accel $Accel"
}

Invoke-Stage 'installer' {
    $f = Get-Item -LiteralPath $Installer
    $sig = Get-AuthenticodeSignature -LiteralPath $Installer
    $receipt.installer = [ordered]@{
        name = $f.Name; bytes = $f.Length
        sha256 = (Get-FileHash -Algorithm SHA256 -LiteralPath $Installer).Hash.ToLowerInvariant()
        signature = $sig.Status.ToString()
    }
    "$($f.Name) sha256 $($receipt.installer.sha256)"
}

# A clean profile: whatever Remora state this account has is set aside and put back at the end.
Invoke-Stage 'clean-profile' {
    if (Test-Path -LiteralPath $RemoraHome) {
        Move-Item -LiteralPath $RemoraHome -Destination $Backup
        $script:profileMoved = $true
    }
    New-Item -ItemType Directory -Force -Path $RemoraHome | Out-Null
    # WHPX is what Remora picks by itself, and a first run has no remorarc at all — which is also
    # the only case in which the default runner is seeded with the public image. TCG has to be
    # asked for, so a TCG run gives that up.
    $how = if ($Accel -eq 'tcg') {
        [IO.File]::WriteAllText((Join-Path $RemoraHome 'remorarc'), "[Defaults]`r`nguest_accel=tcg`r`n")
        'remorarc asks for TCG'
    } else { 'no remorarc: a first run' }
    if ($script:profileMoved) { "$how; the existing profile is aside at $Backup" } else { "$how; there was no profile" }
}

# What the Virtual Display Driver's install must leave (bd remora-cwgw.8): the device up, its
# settings Remora's, and SignPath Foundation no more a trusted publisher than it was before.
# PowerShell unrolls the array a function returns, to nothing when it is empty, so every caller
# takes it as @(Get-VirtualDisplay): .Count on nothing is an error under strict mode.
function Get-VirtualDisplay {
    @(Get-PnpDevice -Class Display -ErrorAction SilentlyContinue |
      Where-Object { $_.FriendlyName -eq 'Virtual Display Driver' -and $_.Present })
}
function Get-SignPathPublishers {
    @(Get-ChildItem Cert:\LocalMachine\TrustedPublisher | Where-Object Subject -like '*SignPath Foundation*').Count
}
$script:publishersBefore = Get-SignPathPublishers
$script:vddBefore = @(Get-VirtualDisplay).Count

Invoke-Stage 'install' {
    if (Test-Path -LiteralPath $InstallDir) { throw "$InstallDir already exists; refusing to install over it" }
    # /D must be last and unquoted (NSIS).
    $r = Invoke-Timed 'install' $Installer @('/S', "/D=$InstallDir") 900
    Assert-Ok $r 'the silent install'
    if (-not (Test-Path -LiteralPath $Remora)) { throw "the installer exited 0 but $Remora is missing" }
    "installed in $($r.Seconds) s"
}

# Optional while it proves itself on GitHub's runner: a phone's screens are not what the rest of
# Remora needs, and a release must not wait on them before they have been seen to install there.
Invoke-Stage 'virtual-display' -Optional {
    $dev = @(Get-VirtualDisplay)
    if ($dev.Count -lt 1) { throw 'no Virtual Display Driver device after the install' }
    if (@($dev | Where-Object Status -ne 'OK').Count) { throw "the Virtual Display Driver is $($dev[0].Status)" }
    $path = (Get-ItemProperty 'HKLM:\SOFTWARE\MikeTheTech\VirtualDisplayDriver' -ErrorAction SilentlyContinue).VDDPATH
    $expected = Join-Path $InstallDir 'vdd'
    if ($script:vddBefore -eq 0 -and $path -ne $expected) { throw "the driver's settings are at '$path', not $expected" }
    # A driver set up before this install keeps the settings it had, wherever they are.
    if (-not $path) { throw 'the driver names no settings folder (VDDPATH)' }
    $settings = Join-Path $path 'vdd_settings.xml'
    $modes = @(Select-String -LiteralPath $settings -Pattern '<resolution>').Count
    if ($modes -lt 1 -or $modes -gt 48) { throw "$settings holds $modes modes (1 to 48 work)" }
    $after = Get-SignPathPublishers
    if ($after -ne $script:publishersBefore) { throw "SignPath Foundation was left a trusted publisher ($script:publishersBefore before, $after after)" }
    "device $($dev[0].InstanceId) OK, $modes modes in $settings, publisher trust as it was"
}

Invoke-Stage 'digests' {
    $files = @('remora.exe', 'remora-gui.exe', 'qemu\qemu-system-x86_64.exe', 'qemu\qemu-img.exe',
               'guest\vmlinuz', 'guest\system.qcow2', 'guest\cmdline', 'guest\manifest.txt')
    foreach ($rel in $files) {
        $p = Join-Path $InstallDir $rel
        if (-not (Test-Path -LiteralPath $p)) { throw "the package has no $rel" }
        $receipt.digests[$rel.Replace('\', '/')] = (Get-FileHash -Algorithm SHA256 -LiteralPath $p).Hash.ToLowerInvariant()
    }
    # Every installed file, for comparing two runs; the receipt keeps only the ones above.
    $base = (Resolve-Path -LiteralPath $InstallDir).Path.TrimEnd('\') + '\'
    Get-ChildItem -LiteralPath $InstallDir -Recurse -File | ForEach-Object {
        [ordered]@{ path = $_.FullName.Substring($base.Length).Replace('\', '/'); bytes = $_.Length
                    sha256 = (Get-FileHash -Algorithm SHA256 -LiteralPath $_.FullName).Hash.ToLowerInvariant() }
    } | ConvertTo-Json -Depth 3 | Set-Content -Encoding UTF8 -Path (Join-Path $Out 'inventory.json')
    "$($files.Count) recorded, full inventory in inventory.json"
}

# Each program must load and answer within the deadline: a missing or wrong DLL fails here, by
# name, instead of as a guest that never starts.
function Test-Loads([string]$Tag, [string]$Dir) {
    $checks = @(
        @{ n = 'qemu-system-version'; f = (Join-Path $Dir 'qemu-system-x86_64.exe'); a = @('--version') },
        @{ n = 'qemu-system-accel'; f = (Join-Path $Dir 'qemu-system-x86_64.exe'); a = @('-accel', 'help') },
        @{ n = 'qemu-system-display'; f = (Join-Path $Dir 'qemu-system-x86_64.exe'); a = @('-display', 'help') },
        @{ n = 'qemu-img-version'; f = (Join-Path $Dir 'qemu-img.exe'); a = @('--version') }
    )
    # The package's own folder and Windows, nothing else: a DLL the package lacks must not be found
    # on this machine's PATH instead. GitHub's Windows runner has OpenSSL 3 there, so a copy of qemu\
    # without libssl-3 still started on it while it would fail on a PC.
    $savedPath = $env:PATH
    $env:PATH = (@($Dir, "$env:SystemRoot\System32", $env:SystemRoot, "$env:SystemRoot\System32\Wbem") -join ';')
    $results = @()
    try {
        foreach ($c in $checks) {
            $r = Invoke-Timed "$Tag-$($c.n)" $c.f $c.a $LoadBudgetSec
            $ok = (-not $r.TimedOut) -and $r.ExitCode -eq 0 -and $r.Out.Trim().Length -gt 0
            $results += [pscustomobject]@{ check = $c.n; ok = $ok; status = $r.Status; out = $r.Out.Trim() }
        }
    } finally {
        $env:PATH = $savedPath
    }
    $results
}

Invoke-Stage 'loads' {
    $savedPath = $env:PATH
    $env:PATH = (@($InstallDir, "$env:SystemRoot\System32", $env:SystemRoot) -join ';')
    try { $r = Invoke-Timed 'remora-version' $Remora @('--version') $LoadBudgetSec } finally { $env:PATH = $savedPath }
    Assert-Ok $r 'remora --version'
    $receipt.versions.remora = $r.Out.Trim()
    $bad = @()
    foreach ($t in (Test-Loads 'installed' $QemuDir)) {
        if (-not $t.ok) { $bad += "$($t.check): $($t.status)" }
        if ($t.check -eq 'qemu-system-version') { $receipt.versions.qemu = ($t.out -split "`n")[0].Trim() }
        if ($t.check -eq 'qemu-img-version') { $receipt.versions.qemuImg = ($t.out -split "`n")[0].Trim() }
        if ($t.check -eq 'qemu-system-accel') { $receipt.versions.qemuAccelerators = (($t.out -split "`n" | Select-Object -Skip 1 | ForEach-Object { $_.Trim() } | Where-Object { $_ }) -join ',') }
    }
    if ($bad.Count) { throw ($bad -join '; ') }
    "$($receipt.versions.remora); $($receipt.versions.qemu); accelerators $($receipt.versions.qemuAccelerators)"
}

# The phone link (bd remora-lmrb): `link pair` makes the link's key in process with libcrypto, and
# `link serve` must find Qt's TLS to be OpenSSL's, which only libssl-3 beside remora.exe gives it
# (Windows' own Schannel cannot use the key, so every phone's handshake would fail). Run with the
# package's folder and Windows alone on PATH, as the load checks are: GitHub's runner has an
# OpenSSL 3 on its PATH that a PC does not.
function Test-PhoneLink([string]$Tag, [string]$Exe, [int]$Port) {
    $savedPath = $env:PATH
    $env:PATH = (@((Split-Path -Parent $Exe), "$env:SystemRoot\System32", $env:SystemRoot) -join ';')
    try {
        $pair = Invoke-Timed "$Tag-link-pair" $Exe @('link', 'pair', '--port', "$Port") $LoadBudgetSec
        $out = Join-Path $Raw "$Tag-link-serve.out.txt"
        $err = Join-Path $Raw "$Tag-link-serve.err.txt"
        $serve = Start-Process -FilePath $Exe -ArgumentList @('link', 'serve', '--port', "$Port") -PassThru `
            -NoNewWindow -RedirectStandardOutput $out -RedirectStandardError $err
    } finally {
        $env:PATH = $savedPath
    }
    $null = $serve.Handle
    $deadline = (Get-Date).AddSeconds($LoadBudgetSec)
    $serving = $false
    while ((Get-Date) -lt $deadline -and -not $serve.HasExited) {
        if ((Read-Shared $out) -match 'serving paired phones') { $serving = $true; break }
        Start-Sleep -Milliseconds 250
    }
    $listening = $false
    if ($serving) {
        $tcp = New-Object Net.Sockets.TcpClient
        try { $tcp.Connect('127.0.0.1', $Port); $listening = $tcp.Connected } catch { } finally { $tcp.Dispose() }
    }
    if (-not $serve.HasExited) { & taskkill.exe /T /F /PID $serve.Id 2>&1 | Out-Null; $null = $serve.WaitForExit(15000) }
    # The link starts this computer's agent beside it, which outlives the link by design: stopped
    # here, or it holds the folder's DLLs (a copy could not be deleted) and the profile's log.
    $dir = Split-Path -Parent $Exe
    Get-Process remora-host-agent -ErrorAction SilentlyContinue |
        Where-Object { $_.Path -and $_.Path.StartsWith($dir, [StringComparison]::OrdinalIgnoreCase) } |
        ForEach-Object { Stop-Process -Id $_.Id -Force -ErrorAction SilentlyContinue; $null = $_.WaitForExit(15000) }
    $serveText = ((Read-Shared $out) + "`n" + (Read-Shared $err)).Trim()
    Save-Bounded $serveText (Join-Path $Logs "$Tag-link-serve.txt")
    [pscustomobject]@{
        pairOk = (-not $pair.TimedOut) -and $pair.ExitCode -eq 0 -and $pair.Out -match 'remora-link://pair\?'
        pairStatus = $pair.Status
        serving = $serving -and $listening
        serve = (($serveText -split "`n" | Where-Object { $_.Trim() } | Select-Object -Last 2) -join ' | ')
    }
}

Invoke-Stage 'phone-link' {
    $t = Test-PhoneLink 'installed' $Remora 27298
    if (-not $t.pairOk) { throw "remora link pair failed: $($t.pairStatus)" }
    if (-not $t.serving) { throw "remora link serve did not let phones in: $($t.serve)" }
    "pairing link made, and the link listens with OpenSSL's TLS: $($t.serve)"
}

if ($NegativeControls) {
    # The same load checks on a copy of qemu\ that lacks one runtime DLL each: every copy must
    # FAIL, inside the deadline. A copy that still passes means these checks cannot see that DLL.
    Invoke-Stage 'negative-controls' {
        # SDL3 is what QEMU 11.2 builds load; the 11.1 pin ships SDL2. Whichever the package has.
        $patterns = [ordered]@{ 'SDL3' = 'SDL3.dll'; 'SDL2' = 'SDL2.dll'
                                'OpenSSL 3 (libssl)' = 'libssl-3*.dll'; 'OpenSSL 3 (libcrypto)' = 'libcrypto-3*.dll' }
        $notes = @()
        foreach ($label in $patterns.Keys) {
            $dll = Get-ChildItem -LiteralPath $QemuDir -Filter $patterns[$label] -File | Select-Object -First 1
            $entry = [ordered]@{ runtime = $label; dll = $null; status = 'not applicable'; detail = '' }
            if (-not $dll) {
                $entry.detail = "the package ships no $($patterns[$label])"
            } else {
                $entry.dll = $dll.Name
                $fixture = Join-Path ([IO.Path]::GetTempPath()) "remora-smoke-no-$($dll.BaseName)"
                if (Test-Path -LiteralPath $fixture) { Remove-Item -Recurse -Force -LiteralPath $fixture }
                Copy-Item -Recurse -LiteralPath $QemuDir -Destination $fixture
                Remove-Item -Force -LiteralPath (Join-Path $fixture $dll.Name)
                $results = Test-Loads "without-$($dll.BaseName)" $fixture
                Remove-Item -Recurse -Force -LiteralPath $fixture
                $caught = @($results | Where-Object { -not $_.ok })
                if ($caught.Count) {
                    $entry.status = 'failed as required'
                    $entry.detail = ($caught | ForEach-Object { "$($_.check): $($_.status)" }) -join '; '
                } else {
                    $entry.status = 'NOT CAUGHT'
                    $entry.detail = "every load check passed without $($dll.Name)"
                }
            }
            [void]$receipt.negativeControls.Add($entry)
            $notes += "$label $($entry.status)"
        }
        # remora.exe without libssl-3 still loads (Qt loads it by name, at run time), so the phone
        # link is the check that must see it: Qt falls back to Schannel and `link serve` refuses.
        $entry = [ordered]@{ runtime = 'OpenSSL 3 (libssl) for remora.exe'; dll = 'libssl-3-x64.dll'; status = ''; detail = '' }
        $fixture = Join-Path ([IO.Path]::GetTempPath()) 'remora-smoke-no-libssl'
        if (Test-Path -LiteralPath $fixture) { Remove-Item -Recurse -Force -LiteralPath $fixture }
        New-Item -ItemType Directory -Path $fixture | Out-Null
        Get-ChildItem -LiteralPath $InstallDir | Where-Object { $_.Name -notin @('qemu', 'guest', 'vendor') } |
            ForEach-Object { Copy-Item -Recurse -LiteralPath $_.FullName -Destination $fixture }
        Remove-Item -Force -LiteralPath (Join-Path $fixture 'libssl-3-x64.dll')
        $t = Test-PhoneLink 'without-libssl' (Join-Path $fixture 'remora.exe') 27297
        Remove-Item -Recurse -Force -LiteralPath $fixture
        if (-not $t.serving -and $t.serve -match 'not OpenSSL') {
            $entry.status = 'failed as required'
        } else {
            $entry.status = 'NOT CAUGHT'
        }
        $entry.detail = $t.serve
        [void]$receipt.negativeControls.Add($entry)
        $notes += "$($entry.runtime) $($entry.status)"
        $missed = @($receipt.negativeControls | Where-Object { $_.status -eq 'NOT CAUGHT' })
        if ($missed.Count) { throw "the load checks cannot see: $(($missed | ForEach-Object { $_.dll }) -join ', ')" }
        $notes -join '; '
    }
}

function Get-GuestState {
    $f = Join-Path $RemoraHome 'guest\state.json'
    if (Test-Path -LiteralPath $f) { Get-Content -Raw -LiteralPath $f | ConvertFrom-Json } else { $null }
}

# Docker in the guest, asked directly over the guest's own SSH endpoint, so "reachable" means a
# Docker server answered and not only that Remora said so.
function Invoke-GuestDocker([string]$Name, [string]$Command) {
    $st = Get-GuestState
    if (-not $st) { throw 'no guest state.json' }
    $g = Join-Path $RemoraHome 'guest'
    $sshArgs = @('-i', (Join-Path $g 'client'), '-p', [string]$st.sshPort,
                 '-o', "UserKnownHostsFile=$(Join-Path $g 'known_hosts')", '-o', 'StrictHostKeyChecking=yes',
                 '-o', 'BatchMode=yes', '-o', 'ConnectTimeout=20', 'remora@127.0.0.1', $Command)
    $r = Invoke-Timed $Name 'ssh.exe' $sshArgs 120
    Assert-Ok $r "docker in the guest ($Command)"
    $r.Out.Trim()
}

function Get-GuestStatusLine {
    $r = Invoke-Timed "status-$(Get-Random)" $Remora @('guest', 'status') 120
    Assert-Ok $r 'remora guest status'
    (($r.Out -split "`n") | Where-Object { $_ -match '^guest:' } | Select-Object -First 1).Trim()
}

$firstPid = $null
$marker = "remora-smoke-$(Get-Date -Format yyyyMMddHHmmss)"

Invoke-Stage 'guest-start' {
    $r = Invoke-Timed 'guest-start' $Remora @('guest', 'start') $GuestBudgetSec
    Assert-Ok $r 'remora guest start'
    if ($r.Out -notmatch "guest running \($Accel\)") { throw "guest start said: $($r.Out.Trim())" }
    $script:firstPid = Get-Field (Get-GuestState) 'pid'
    # Issue #7's recovery: the WHPX boot that panicked in XSAVE setup and was retried without it.
    $receipt.versions.xsaveFallback = [bool]($r.Err -match 'XSAVE disabled')
    # The start WHPX's own interrupt controller did not boot and QEMU's did. Android runs on it
    # and phone sessions are slow, so a host that takes it is one to look at.
    $receipt.versions.qemuIrqchipFallback = [bool]($r.Err -match "Retrying with QEMU's")
    $receipt.versions.guestImage = ((Get-Content -LiteralPath (Join-Path $InstallDir 'guest\manifest.txt') -TotalCount 1)).Trim()
    "running ($Accel) in $($r.Seconds) s, QEMU pid $script:firstPid"
}

Invoke-Stage 'docker' {
    $v = Invoke-GuestDocker 'docker-version' "docker version --format '{{.Server.Version}}'"
    $receipt.versions.docker = $v
    $null = Invoke-GuestDocker 'docker-marker' "docker volume create $marker"
    "Docker $v answered; volume $marker created"
}

$Adb = Join-Path $InstallDir 'adb.exe'
$upProc = $null

function Invoke-Adb([string[]]$AdbArgs) {
    $prev = $ErrorActionPreference
    $ErrorActionPreference = 'SilentlyContinue'
    try { (& $Adb @AdbArgs 2>$null | Out-String).Trim() } finally { $ErrorActionPreference = $prev }
}

if ($Android) {
    Invoke-Stage 'android-connect' {
        $out = Join-Path $Raw 'android-up.out.txt'
        $err = Join-Path $Raw 'android-up.err.txt'
        $script:upProc = Start-Process -FilePath $Remora -ArgumentList @('up') -NoNewWindow -PassThru `
            -RedirectStandardOutput $out -RedirectStandardError $err
        $null = $script:upProc.Handle
        $target = "127.0.0.1:$((Get-GuestState).adbLocalFirst)"
        $sw = [Diagnostics.Stopwatch]::StartNew()
        $booted = $false
        while ($sw.Elapsed.TotalSeconds -lt $AndroidBudgetSec) {
            $null = Invoke-Adb @('connect', $target)
            if ((Invoke-Adb @('-s', $target, 'shell', 'getprop', 'sys.boot_completed')) -eq '1') { $booted = $true; break }
            if ($script:upProc.HasExited -and $script:upProc.ExitCode -ne 0) { break }
            Start-Sleep -Seconds 8
        }
        Save-Bounded (Read-Shared $out) (Join-Path $Logs 'android-up.out.txt')
        Save-Bounded (Read-Shared $err) (Join-Path $Logs 'android-up.err.txt')
        if (-not $booted) {
            $why = if ($script:upProc.HasExited) { "remora up exited $($script:upProc.ExitCode) first" } else { "not within $AndroidBudgetSec s" }
            $last = ((Read-Shared $out).Trim() -split "`n" | Select-Object -Last 3) -join ' | '
            throw "Android did not report sys.boot_completed=1: $why. $last"
        }
        $receipt.versions.android = Invoke-Adb @('-s', $target, 'shell', 'getprop', 'ro.build.version.release')
        $receipt.versions.androidFingerprint = Invoke-Adb @('-s', $target, 'shell', 'getprop', 'ro.build.fingerprint')
        $receipt.versions.androidImageId = Invoke-GuestDocker 'android-image' "docker image inspect --format '{{.Id}}' remora24:x86_64-public"
        "Android $($receipt.versions.android) booted in $([math]::Round($sw.Elapsed.TotalSeconds)) s on $target, image $($receipt.versions.androidImageId)"
    }

    Invoke-Stage 'android-app' {
        $target = "127.0.0.1:$((Get-GuestState).adbLocalFirst)"
        $start = Invoke-Adb @('-s', $target, 'shell', 'am', 'start', '-W', '-n', 'com.android.settings/.Settings')
        if ($start -notmatch 'Status: ok') { throw "Settings did not start: $start" }
        $resumed = Invoke-Adb @('-s', $target, 'shell', 'dumpsys', 'activity', 'activities')
        if ($resumed -notmatch 'ResumedActivity.*com\.android\.settings') { throw 'Settings started but is not the resumed activity' }
        'Settings started and resumed'
    }

    # The window is the user's Connect succeeding; it needs a desktop session and real rendering, so
    # it is reported, not required.
    Invoke-Stage 'mirror' -Optional {
        if (-not $script:upProc) { throw 'remora up was not started' }
        if (-not $script:upProc.WaitForExit(300000)) {
            & taskkill.exe /T /F /PID $script:upProc.Id 2>&1 | Out-Null
            throw 'remora up did not finish within 300 s of the boot'
        }
        $o = Read-Shared (Join-Path $Raw 'android-up.out.txt')
        Save-Bounded $o (Join-Path $Logs 'android-up.out.txt')
        if ($script:upProc.ExitCode -ne 0) { throw "remora up exited $($script:upProc.ExitCode): $((($o.Trim() -split "`n") | Select-Object -Last 2) -join ' | ')" }
        (($o -split "`n") | Where-Object { $_ -match 'connect' } | Select-Object -Last 1).Trim()
    }
    if ($upProc -and -not $upProc.HasExited) { & taskkill.exe /T /F /PID $upProc.Id 2>&1 | Out-Null }
}

Invoke-Stage 'warm-start' {
    $r = Invoke-Timed 'guest-warm-start' $Remora @('guest', 'start') 300
    Assert-Ok $r 'a second remora guest start'
    $now = (Get-GuestState).pid
    if ($now -ne $script:firstPid) { throw "a running guest was started again: pid $script:firstPid became $now" }
    "reused QEMU pid $now in $($r.Seconds) s"
}

Invoke-Stage 'stop' {
    $r = Invoke-Timed 'guest-stop' $Remora @('guest', 'stop') 420
    Assert-Ok $r 'remora guest stop'
    $line = Get-GuestStatusLine
    if ($line -notmatch 'stopped') { throw "after the stop, status says: $line" }
    "$($r.Out.Trim()) in $($r.Seconds) s"
}

Invoke-Stage 'restart-keeps-data' {
    $r = Invoke-Timed 'guest-restart' $Remora @('guest', 'start') $GuestBudgetSec
    Assert-Ok $r 'remora guest start after a stop'
    $null = Invoke-GuestDocker 'docker-marker-check' "docker volume inspect $marker"
    if ($Android) { $null = Invoke-GuestDocker 'android-image-kept' 'docker image inspect remora24:x86_64-public' }
    $null = Invoke-GuestDocker 'docker-marker-remove' "docker volume rm $marker"
    "cold start in $($r.Seconds) s; volume $marker survived it"
}

Invoke-Stage 'final-stop' -Always {
    $st = Get-GuestState
    if (-not $st) { return 'no guest was provisioned' }
    $r = Invoke-Timed 'guest-final-stop' $Remora @('guest', 'stop') 420
    Assert-Ok $r 'the final remora guest stop'
    $r.Out.Trim()
}

# The guest's own last words, whatever happened above. Never allowed to stop the run: the
# uninstall and the profile's return come after it.
try {
    $p = Join-Path $RemoraHome 'guest\console.log'
    if (Test-Path -LiteralPath $p) { Save-Bounded (Read-Shared $p) (Join-Path $Logs 'guest-console.log') }
    $qemuLog = Get-Field (Get-GuestState) 'qemuLog'
    if ($qemuLog -and (Test-Path -LiteralPath $qemuLog)) { Save-Bounded (Read-Shared $qemuLog) (Join-Path $Logs 'qemu.log') }
} catch {
    Write-Warning "could not collect the guest logs: $($_.Exception.Message)"
}

# adb's server outlives every adb call and holds the install folder open.
if (Test-Path -LiteralPath $Adb) { $null = Invoke-Adb @('kill-server') }

if (-not $KeepInstalled) {
    Invoke-Stage 'uninstall' -Always {
        $u = Join-Path $InstallDir 'uninstall.exe'
        if (-not (Test-Path -LiteralPath $u)) { return 'nothing installed' }
        # _?= runs the uninstaller in place and synchronously; without it NSIS relaunches itself
        # from %TEMP% and returns at once.
        $r = Invoke-Timed 'uninstall' $u @('/S', "_?=$InstallDir") 600
        Assert-Ok $r 'the silent uninstall'
        Remove-Item -Force -LiteralPath $u -ErrorAction SilentlyContinue
        if (Test-Path -LiteralPath $InstallDir) { Remove-Item -Recurse -Force -LiteralPath $InstallDir }
        if (Test-Path -LiteralPath $InstallDir) { throw "$InstallDir is still there" }
        # The driver Remora installed goes with it; one that was here before stays. Said, not yet
        # required, as virtual-display is not.
        $left = @(Get-VirtualDisplay).Count
        $vdd = if ($script:vddBefore -eq 0 -and $left -ne 0) { '; the Virtual Display Driver device is STILL THERE' } else { '' }
        "removed in $($r.Seconds) s$vdd"
    }
}

Invoke-Stage 'restore-profile' -Always {
    if (Test-Path -LiteralPath $RemoraHome) { Remove-Item -Recurse -Force -LiteralPath $RemoraHome }
    if ($script:profileMoved) { Move-Item -LiteralPath $Backup -Destination $RemoraHome; 'the original profile is back' }
    else { 'the smoke profile is gone' }
}

Remove-Item -Recurse -Force -LiteralPath $Raw -ErrorAction SilentlyContinue
# The receipt is evidence that gets published (as a release asset), so it names no account or
# machine: the profile path and the computer name are written as the variables that hold them.
function Hide-Identity([string]$Text) {
    if (-not $Text) { return $Text }
    foreach ($pair in @(@($env:USERPROFILE, '%USERPROFILE%'), @($env:COMPUTERNAME, '%COMPUTERNAME%'), @($env:USERNAME, '%USERNAME%'))) {
        if ($pair[0]) { $Text = $Text -replace [regex]::Escape($pair[0]), $pair[1] }
    }
    $Text
}
foreach ($s in $receipt.stages) { $s.detail = Hide-Identity $s.detail }
foreach ($c in $receipt.negativeControls) { $c.detail = Hide-Identity $c.detail }
$receipt.finishedAt = (Get-Date).ToUniversalTime().ToString('o')
$required = @($receipt.stages | Where-Object { $_.required })
$receipt.result = if (@($required | Where-Object { $_.status -ne 'passed' }).Count -eq 0) { 'passed' } else { 'failed' }
$receipt | ConvertTo-Json -Depth 6 | Set-Content -Encoding UTF8 -Path (Join-Path $Out 'receipt.json')

$summary = @("Remora installer smoke: $($receipt.result)",
             "installer: $($receipt.installer.name) sha256 $($receipt.installer.sha256)",
             "host: $($receipt.host.windows) build $($receipt.host.build), $($receipt.host.cpu), accel $Accel") +
           ($receipt.stages | ForEach-Object { "  {0,-20} {1,-8} {2,7} s  {3}" -f $_.name, $_.status, $_.seconds, $_.detail })
$summary | Set-Content -Encoding UTF8 -Path (Join-Path $Out 'summary.txt')
$summary | Write-Host
if ($receipt.result -eq 'passed') { exit 0 } else { exit 1 }
