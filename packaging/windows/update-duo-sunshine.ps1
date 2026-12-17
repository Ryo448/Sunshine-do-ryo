#Requires -RunAsAdministrator

$ErrorActionPreference = 'Stop'

$service = Get-Service -Name 'DuoService' -ErrorAction SilentlyContinue
if ($null -eq $service) {
    throw 'Install Duo before applying this Sunshine update.'
}

$imagePath = Get-ItemPropertyValue -LiteralPath 'HKLM:\SYSTEM\CurrentControlSet\Services\DuoService' -Name ImagePath
if ($imagePath -notmatch '^(?:"(?<binary>[^"]+)"|(?<binary>.+?\.exe))(?=\s|$)') {
    throw 'The executable path for DuoService could not be read.'
}
$serviceBinary = [Environment]::ExpandEnvironmentVariables($Matches.binary)
$duoPath = Split-Path -Parent (Get-Item -LiteralPath $serviceBinary).FullName
$installedExe = Join-Path $duoPath 'sunshine.exe'
$installedDll = Join-Path $duoPath 'sunshine_webrtc_mic.dll'
$installedWeb = Join-Path $duoPath 'assets\web'
$payloadExe = Join-Path $PSScriptRoot 'sunshine.exe'
$payloadDll = Join-Path $PSScriptRoot 'sunshine_webrtc_mic.dll'
$payloadWeb = Join-Path $PSScriptRoot 'web'
if (!(Test-Path -LiteralPath $installedExe -PathType Leaf) -or !(Test-Path -LiteralPath $installedWeb -PathType Container)) {
    throw "Sunshine is missing from the Duo installation at $duoPath. Repair Duo before updating."
}
if (!(Test-Path -LiteralPath $payloadDll -PathType Leaf)) {
    throw 'The installer is missing sunshine_webrtc_mic.dll.'
}
if (!(Test-Path -LiteralPath (Join-Path $payloadWeb 'index.html') -PathType Leaf)) {
    throw 'The installer is missing the Sunshine web interface.'
}
$payloadHash = (Get-FileHash -LiteralPath $payloadExe -Algorithm SHA256).Hash
$payloadDllHash = (Get-FileHash -LiteralPath $payloadDll -Algorithm SHA256).Hash

$timeout = [TimeSpan]::FromSeconds(30)
$updateLock = [Threading.Mutex]::new($false, 'Global\SunshineForDuoUpdate')
if (!$updateLock.WaitOne(0)) {
    $updateLock.Dispose()
    throw 'A Sunshine for Duo update is already running.'
}

try {
    $service.Refresh()
    if ($service.Status -notin @('Running', 'Stopped')) {
        throw "DuoService is $($service.Status). Wait for the service to finish changing state and try again."
    }
    $wasRunning = $service.Status -eq 'Running'
    $updatePath = Join-Path $duoPath ('sunshine-update-' + [guid]::NewGuid().ToString('N'))
    $stagedExe = Join-Path $updatePath 'new-sunshine.exe'
    $stagedDll = Join-Path $updatePath 'new-sunshine_webrtc_mic.dll'
    $stagedWeb = Join-Path $updatePath 'new-web'
    $backupExe = Join-Path $updatePath 'sunshine.exe'
    $backupDll = Join-Path $updatePath 'sunshine_webrtc_mic.dll'
    $backupWeb = Join-Path $updatePath 'web'
    $replacedExe = $false
    $replacedDll = $false
    $installedNewDll = $false
    $replacedWeb = $false

    New-Item -ItemType Directory -Path $updatePath | Out-Null
    Copy-Item -LiteralPath $payloadExe -Destination $stagedExe
    Copy-Item -LiteralPath $payloadDll -Destination $stagedDll
    Copy-Item -LiteralPath $payloadWeb -Destination $stagedWeb -Recurse

    try {
        if ($wasRunning) {
            Stop-Service -InputObject $service
            $service.WaitForStatus('Stopped', $timeout)
        }

        $duoWebAssets = Join-Path $installedWeb 'duo'
        if (Test-Path -LiteralPath $duoWebAssets -PathType Container) {
            Copy-Item -LiteralPath $duoWebAssets -Destination (Join-Path $stagedWeb 'duo') -Recurse
        }

        [IO.File]::Replace($stagedExe, $installedExe, $backupExe)
        $replacedExe = $true
        if (Test-Path -LiteralPath $installedDll -PathType Leaf) {
            [IO.File]::Replace($stagedDll, $installedDll, $backupDll)
            $replacedDll = $true
        } else {
            Copy-Item -LiteralPath $stagedDll -Destination $installedDll
            $installedNewDll = $true
        }
        [IO.Directory]::Move($installedWeb, $backupWeb)
        [IO.Directory]::Move($stagedWeb, $installedWeb)
        $replacedWeb = $true

        if ((Get-FileHash -LiteralPath $installedExe -Algorithm SHA256).Hash -ne $payloadHash) {
            throw 'The installed Sunshine executable failed verification.'
        }
        if ((Get-FileHash -LiteralPath $installedDll -Algorithm SHA256).Hash -ne $payloadDllHash) {
            throw 'The installed WebRTC microphone DLL failed verification.'
        }
        if ($wasRunning) {
            Start-Service -InputObject $service
            $service.WaitForStatus('Running', $timeout)
        }
        Write-Output "Sunshine for Duo was updated. Previous files were saved in $updatePath."
    } catch {
        $installError = $_
        Write-Warning "Update failed. Restoring previous files from $updatePath."

        try {
            if ($replacedExe) {
                $service.Refresh()
                if ($service.Status -ne 'Stopped') {
                    Stop-Service -InputObject $service
                    $service.WaitForStatus('Stopped', $timeout)
                }
                [IO.File]::Replace($backupExe, $installedExe, $stagedExe)
            }
            if ($replacedDll) {
                [IO.File]::Replace($backupDll, $installedDll, $stagedDll)
            } elseif ($installedNewDll) {
                Remove-Item -LiteralPath $installedDll -Force -ErrorAction SilentlyContinue
            }
            if ($replacedWeb) {
                [IO.Directory]::Move($installedWeb, $stagedWeb)
            }
            if ([IO.Directory]::Exists($backupWeb)) {
                [IO.Directory]::Move($backupWeb, $installedWeb)
            }
        } finally {
            if ($wasRunning) {
                Start-Service -InputObject $service
                $service.WaitForStatus('Running', $timeout)
            }
        }
        throw $installError
    }
} finally {
    $updateLock.ReleaseMutex()
    $updateLock.Dispose()
}
