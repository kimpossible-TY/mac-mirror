# ==============================================================================
# mac-mirror standalone non-admin Windows installer
# ==============================================================================

param(
    [switch]$SkipLaunch,
    [switch]$Update,
    [string]$MacHost,
    [string]$MacPeer,
    [string]$TailscaleAuthKey
)

$ErrorActionPreference = "Stop"

$MacMirrorViewerUrl = "https://github.com/kimpossible-TY/mac-mirror/releases/latest/download/mac-mirror-viewer.exe"
$MacMirrorTunnelUrl = "https://raw.githubusercontent.com/kimpossible-TY/mac-mirror/main/mac_vnc_tunnel.py"
$TigerVncViewerUrl = "https://sourceforge.net/projects/tigervnc/files/stable/1.16.2/vncviewer64-1.16.2.exe/download"
$TailscaleStableMetaUrl = "https://pkgs.tailscale.com/stable/?mode=json"
$TailscaleStableBaseUrl = "https://pkgs.tailscale.com/stable"

function Enable-Tls12 {
    [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
}

function Invoke-Step {
    param(
        [Parameter(Mandatory = $true)][string]$Message,
        [Parameter(Mandatory = $true)][scriptblock]$ScriptBlock
    )

    Write-Host "`n$Message" -ForegroundColor Cyan
    & $ScriptBlock
}

function Update-ProcessPath {
    $PathParts = @(
        [Environment]::GetEnvironmentVariable("Path", "Machine"),
        [Environment]::GetEnvironmentVariable("Path", "User"),
        (Join-Path $env:LOCALAPPDATA "Programs\tailscale"),
        (Join-Path $env:LOCALAPPDATA "Programs\tigervnc"),
        (Join-Path $env:LOCALAPPDATA "Programs\mac-mirror")
    )

    $env:Path = ($PathParts | Where-Object { $_ }) -join [IO.Path]::PathSeparator
}

function Add-UserPathEntry {
    param([Parameter(Mandatory = $true)][string]$Directory)

    $UserPath = [Environment]::GetEnvironmentVariable("Path", "User")
    $UserPathParts = @($UserPath -split [IO.Path]::PathSeparator | Where-Object { $_ })
    if ($UserPathParts -notcontains $Directory) {
        $NewUserPath = (@($UserPathParts) + $Directory) -join [IO.Path]::PathSeparator
        [Environment]::SetEnvironmentVariable("Path", $NewUserPath, "User")
    }
    Update-ProcessPath
}

function Test-PeExecutable {
    param(
        [Parameter(Mandatory = $true)][string]$Path,
        [long]$MinBytes = 1048576
    )

    if (!(Test-Path -LiteralPath $Path -PathType Leaf)) {
        return $false
    }
    $Item = Get-Item -LiteralPath $Path
    if ($Item.Length -lt $MinBytes) {
        return $false
    }
    $Stream = [IO.File]::OpenRead($Path)
    try {
        $Header = New-Object byte[] 2
        $Read = $Stream.Read($Header, 0, 2)
        return ($Read -eq 2 -and $Header[0] -eq 0x4D -and $Header[1] -eq 0x5A)
    }
    finally {
        $Stream.Dispose()
    }
}

function Install-TailscaleUserspace {
    $InstallDir = Join-Path $env:LOCALAPPDATA "Programs\tailscale"
    $StateDir = Join-Path $env:USERPROFILE ".tailscale"
    $TailscaleExe = Join-Path $InstallDir "tailscale.exe"
    $TailscaledExe = Join-Path $InstallDir "tailscaled.exe"

    New-Item -ItemType Directory -Path $InstallDir -Force | Out-Null
    New-Item -ItemType Directory -Path $StateDir -Force | Out-Null

    if ((Test-Path -LiteralPath $TailscaleExe -PathType Leaf) -and (Test-Path -LiteralPath $TailscaledExe -PathType Leaf) -and !$Update) {
        Add-UserPathEntry -Directory $InstallDir
        Write-Host "Tailscale userspace binaries are already installed (skipping download): $InstallDir" -ForegroundColor DarkGray
        return
    }

    Enable-Tls12
    $Meta = Invoke-RestMethod -Uri $TailscaleStableMetaUrl -UseBasicParsing
    $Arch = if ($env:PROCESSOR_ARCHITECTURE -eq "ARM64") { "arm64" } else { "amd64" }
    $MsiName = $Meta.MSIs.$Arch
    if ([string]::IsNullOrWhiteSpace($MsiName)) {
        throw "Could not resolve Tailscale MSI filename for architecture '$Arch'."
    }

    $TempRoot = Join-Path ([IO.Path]::GetTempPath()) ("tailscale-extract-{0}" -f [Guid]::NewGuid().ToString("N"))
    $ExtractDir = Join-Path $TempRoot "extract"
    $MsiPath = Join-Path $TempRoot $MsiName
    New-Item -ItemType Directory -Path $ExtractDir -Force | Out-Null

    try {
        Invoke-WebRequest `
            -Uri "$TailscaleStableBaseUrl/$MsiName" `
            -UseBasicParsing `
            -OutFile $MsiPath

        $MsiProcess = Start-Process -FilePath "msiexec.exe" `
            -ArgumentList "/a `"$MsiPath`" /qn TARGETDIR=`"$ExtractDir`"" `
            -Wait -PassThru -NoNewWindow
        if ($MsiProcess.ExitCode -ne 0) {
            throw "Failed to extract Tailscale MSI without admin privileges (msiexec exit code: $($MsiProcess.ExitCode))."
        }

        $FoundDaemon = Get-ChildItem -LiteralPath $ExtractDir -Recurse -Filter "tailscaled.exe" -File | Select-Object -First 1
        if (!$FoundDaemon) {
            throw "tailscaled.exe was not found in the extracted Tailscale MSI."
        }

        $SourceDir = $FoundDaemon.DirectoryName
        Get-ChildItem -LiteralPath $SourceDir -File | Where-Object { $_.Extension -in @(".exe", ".dll") } | ForEach-Object {
            Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $InstallDir $_.Name) -Force
        }

        if (!(Test-Path -LiteralPath $TailscaleExe -PathType Leaf) -or !(Test-Path -LiteralPath $TailscaledExe -PathType Leaf)) {
            throw "Tailscale binaries were not extracted cleanly into $InstallDir."
        }

        $null = & $TailscaleExe version
        if ($LASTEXITCODE -ne 0) {
            throw "The extracted Tailscale CLI could not be started."
        }
    }
    finally {
        if (Test-Path -LiteralPath $TempRoot) {
            Remove-Item -LiteralPath $TempRoot -Recurse -Force
        }
    }

    Add-UserPathEntry -Directory $InstallDir
    Write-Host "Tailscale userspace binaries installed: $InstallDir" -ForegroundColor DarkGray
}

function Install-MacMirrorViewer {
    $InstallDir = Join-Path $env:LOCALAPPDATA "Programs\mac-mirror"
    $Executable = Join-Path $InstallDir "mac-mirror-viewer.exe"
    New-Item -ItemType Directory -Path $InstallDir -Force | Out-Null

    if (![string]::IsNullOrWhiteSpace($PSScriptRoot)) {
        $LocalCandidates = @(
            (Join-Path $PSScriptRoot "mac_mirror_viewer\build\mac-mirror-viewer.exe"),
            (Join-Path $PSScriptRoot "mac-mirror-viewer.exe"),
            (Join-Path $PSScriptRoot "dist\mac-mirror-viewer.exe")
        )
        foreach ($Candidate in $LocalCandidates) {
            if (Test-PeExecutable -Path $Candidate -MinBytes 262144) {
                Copy-Item -LiteralPath $Candidate -Destination $Executable -Force
                Add-UserPathEntry -Directory $InstallDir
                Write-Host "Mac Mirror Viewer installed from local build: $Executable" -ForegroundColor DarkGray
                return $true
            }
        }
    }

    Enable-Tls12
    $ExpectedSha256 = $null
    try {
        $ShaText = Invoke-RestMethod -Uri "$MacMirrorViewerUrl.sha256" -UseBasicParsing
        if ($ShaText -match '([0-9a-fA-F]{64})') {
            $ExpectedSha256 = $Matches[1].ToLowerInvariant()
        }
    }
    catch {
        $ExpectedSha256 = $null
    }

    if ((Test-PeExecutable -Path $Executable -MinBytes 262144) -and !$Update) {
        $LocalSha256 = (Get-FileHash -LiteralPath $Executable -Algorithm SHA256).Hash.ToLowerInvariant()
        if ([string]::IsNullOrWhiteSpace($ExpectedSha256) -or $LocalSha256 -eq $ExpectedSha256) {
            Add-UserPathEntry -Directory $InstallDir
            Write-Host "Mac Mirror Viewer is already up to date: $Executable" -ForegroundColor DarkGray
            return $true
        }
        Write-Host "Updating Mac Mirror Viewer to latest release..." -ForegroundColor Cyan
    }

    $DownloadPath = Join-Path $InstallDir ("mac-mirror-viewer-{0}.exe" -f [Guid]::NewGuid().ToString("N"))
    try {
        Invoke-WebRequest `
            -Uri $MacMirrorViewerUrl `
            -UseBasicParsing `
            -MaximumRedirection 10 `
            -OutFile $DownloadPath
        if (!(Test-PeExecutable -Path $DownloadPath -MinBytes 262144)) {
            throw "Downloaded mac-mirror-viewer.exe failed PE validation."
        }
        if (![string]::IsNullOrWhiteSpace($ExpectedSha256)) {
            $DownloadedSha256 = (Get-FileHash -LiteralPath $DownloadPath -Algorithm SHA256).Hash.ToLowerInvariant()
            if ($DownloadedSha256 -ne $ExpectedSha256) {
                throw "SHA-256 verification failed for mac-mirror-viewer.exe (expected $ExpectedSha256, got $DownloadedSha256)."
            }
        }
        Move-Item -LiteralPath $DownloadPath -Destination $Executable -Force
        Add-UserPathEntry -Directory $InstallDir
        Write-Host "Mac Mirror Viewer (latest release) installed and verified: $Executable" -ForegroundColor DarkGray
        return $true
    }
    catch {
        Write-Warning "Mac Mirror Viewer release download failed ($($_.Exception.Message))."
    }
    finally {
        if (Test-Path -LiteralPath $DownloadPath) {
            Remove-Item -LiteralPath $DownloadPath -Force
        }
    }

    if (![string]::IsNullOrWhiteSpace($PSScriptRoot)) {
        $ViewerSrcRoot = Join-Path $PSScriptRoot "mac_mirror_viewer"
        $GccCmd = Get-Command "gcc.exe" -ErrorAction SilentlyContinue
        $GxxCmd = Get-Command "g++.exe" -ErrorAction SilentlyContinue
        if ((Test-Path -LiteralPath (Join-Path $ViewerSrcRoot "CMakeLists.txt") -PathType Leaf) -and $GccCmd -and $GxxCmd) {
            $BuildTemp = Join-Path ([IO.Path]::GetTempPath()) ("mac-mirror-build-{0}" -f [Guid]::NewGuid().ToString("N"))
            New-Item -ItemType Directory -Path $BuildTemp -Force | Out-Null
            try {
                $MinizObj = Join-Path $BuildTemp "miniz.o"
                $BuiltExe = Join-Path $BuildTemp "mac-mirror-viewer.exe"
                & $GccCmd.Source -O2 -c (Join-Path $ViewerSrcRoot "core_client\miniz.c") -o $MinizObj
                if ($LASTEXITCODE -eq 0) {
                    $CppFiles = @(
                        (Get-ChildItem -LiteralPath (Join-Path $ViewerSrcRoot "core_client") -Filter "*.cpp" -File | Select-Object -ExpandProperty FullName),
                        (Get-ChildItem -LiteralPath (Join-Path $ViewerSrcRoot "win_ui") -Filter "*.cpp" -File | Select-Object -ExpandProperty FullName)
                    ) | ForEach-Object { $_ }
                    $IconObjects = @()
                    $Windres = Get-Command windres.exe -ErrorAction SilentlyContinue
                    if ($Windres -and (Test-Path (Join-Path $ViewerSrcRoot "icon.rc"))) {
                        $IconObj = Join-Path $BuildTemp "icon.o"
                        Push-Location $ViewerSrcRoot
                        try {
                            & $Windres.Source -i icon.rc -O coff -o $IconObj
                            if ($LASTEXITCODE -eq 0) { $IconObjects += $IconObj }
                        } finally { Pop-Location }
                    }
                    & $GxxCmd.Source -std=c++17 -O2 `
                        -DUNICODE -D_UNICODE -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00 `
                        "-I$(Join-Path $ViewerSrcRoot 'include')" `
                        "-I$(Join-Path $ViewerSrcRoot 'core_client')" `
                        "-I$(Join-Path $ViewerSrcRoot 'win_ui')" `
                        @CppFiles $MinizObj @IconObjects `
                        -mwindows -static -static-libgcc -static-libstdc++ -s `
                        -ld3d11 -ldxgi -ld2d1 -ldwrite -lws2_32 -lbcrypt -ldwmapi -limm32 -lole32 -lshell32 -lgdi32 -luser32 -luuid `
                        -o $BuiltExe
                    if ($LASTEXITCODE -eq 0 -and (Test-PeExecutable -Path $BuiltExe -MinBytes 262144)) {
                        Move-Item -LiteralPath $BuiltExe -Destination $Executable -Force
                        Add-UserPathEntry -Directory $InstallDir
                        Write-Host "Mac Mirror Viewer built from local C++17 source: $Executable" -ForegroundColor DarkGray
                        return $true
                    }
                }
            }
            catch {
                Write-Warning "Local Mac Mirror Viewer build skipped: $_"
            }
            finally {
                if (Test-Path -LiteralPath $BuildTemp) {
                    Remove-Item -LiteralPath $BuildTemp -Recurse -Force
                }
            }
        }
    }

    Write-Host "Mac Mirror Viewer binary unavailable; falling back to TigerVNC Viewer 1.16.2." -ForegroundColor Yellow
    return $false
}

function Install-TigerVncViewer {
    $InstallDir = Join-Path $env:LOCALAPPDATA "Programs\tigervnc"
    $Executable = Join-Path $InstallDir "vncviewer.exe"
    New-Item -ItemType Directory -Path $InstallDir -Force | Out-Null

    if ((Test-PeExecutable -Path $Executable) -and !$Update) {
        Add-UserPathEntry -Directory $InstallDir
        Write-Host "TigerVNC Viewer is already installed: $Executable" -ForegroundColor DarkGray
        return
    }

    Enable-Tls12
    $DownloadPath = Join-Path $InstallDir ("vncviewer-{0}.exe" -f [Guid]::NewGuid().ToString("N"))
    try {
        Invoke-WebRequest `
            -Uri $TigerVncViewerUrl `
            -UseBasicParsing `
            -UserAgent "curl/8.0" `
            -MaximumRedirection 10 `
            -OutFile $DownloadPath
        if (!(Test-PeExecutable -Path $DownloadPath)) {
            throw "The downloaded TigerVNC Viewer file is not a valid Windows executable. Check $TigerVncViewerUrl."
        }
        Move-Item -LiteralPath $DownloadPath -Destination $Executable -Force
    }
    finally {
        if (Test-Path -LiteralPath $DownloadPath) {
            Remove-Item -LiteralPath $DownloadPath -Force
        }
    }

    Add-UserPathEntry -Directory $InstallDir
    Write-Host "TigerVNC Viewer 1.16.2 installed: $Executable" -ForegroundColor DarkGray
}

function Install-MacMirrorTool {
    $InstallDir = Join-Path $env:LOCALAPPDATA "Programs\mac-mirror"
    $TargetScript = Join-Path $InstallDir "mac_vnc_tunnel.py"
    New-Item -ItemType Directory -Path $InstallDir -Force | Out-Null

    $LocalScript = $null
    if (![string]::IsNullOrWhiteSpace($PSScriptRoot)) {
        $Candidate = Join-Path $PSScriptRoot "mac_vnc_tunnel.py"
        if (Test-Path -LiteralPath $Candidate -PathType Leaf) {
            $LocalScript = $Candidate
        }
    }

    if ($LocalScript) {
        $SameLocal = (Test-Path -LiteralPath $TargetScript -PathType Leaf) -and
            ((Get-FileHash -LiteralPath $LocalScript -Algorithm SHA256).Hash -eq (Get-FileHash -LiteralPath $TargetScript -Algorithm SHA256).Hash)
        if ($SameLocal) {
            Write-Host "Mac VNC tunnel launcher is already up to date: $TargetScript" -ForegroundColor DarkGray
        }
        else {
            Copy-Item -LiteralPath $LocalScript -Destination $TargetScript -Force
            Write-Host "Mac VNC tunnel launcher installed from local repo: $TargetScript" -ForegroundColor DarkGray
        }
    }
    elseif ((Test-Path -LiteralPath $TargetScript -PathType Leaf) -and !$Update -and ([IO.File]::ReadAllText($TargetScript, [Text.Encoding]::UTF8).Contains("def socks5_connect("))) {
        Write-Host "Mac VNC tunnel launcher is already installed (skipping download): $TargetScript" -ForegroundColor DarkGray
    }
    else {
        Enable-Tls12
        $DownloadPath = Join-Path $InstallDir ("mac_vnc_tunnel-{0}.py" -f [Guid]::NewGuid().ToString("N"))
        try {
            Invoke-WebRequest `
                -Uri $MacMirrorTunnelUrl `
                -UseBasicParsing `
                -OutFile $DownloadPath
            $ScriptText = [IO.File]::ReadAllText($DownloadPath, [Text.Encoding]::UTF8)
            if ([string]::IsNullOrWhiteSpace($ScriptText) -or !$ScriptText.Contains("def socks5_connect(")) {
                throw "The downloaded mac_vnc_tunnel.py file failed validation."
            }
            Move-Item -LiteralPath $DownloadPath -Destination $TargetScript -Force
        }
        finally {
            if (Test-Path -LiteralPath $DownloadPath) {
                Remove-Item -LiteralPath $DownloadPath -Force
            }
        }
        Write-Host "Mac VNC tunnel launcher installed: $TargetScript" -ForegroundColor DarkGray
    }

    $Utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    $VideoWorker = Join-Path $InstallDir "mac_mirror_video.py"
    try {
        if ($PSScriptRoot -and (Test-Path -LiteralPath (Join-Path $PSScriptRoot "mac_mirror_video.py"))) {
            Copy-Item -LiteralPath (Join-Path $PSScriptRoot "mac_mirror_video.py") -Destination $VideoWorker -Force
        } elseif ($Update -or !(Test-Path -LiteralPath $VideoWorker)) {
            Invoke-WebRequest -UseBasicParsing -Uri ($MacMirrorTunnelUrl.Replace("mac_vnc_tunnel.py","mac_mirror_video.py")) -OutFile "$VideoWorker.download"
            Move-Item -LiteralPath "$VideoWorker.download" -Destination $VideoWorker -Force
        }
    } catch { Write-Warning "Optional H.264 worker unavailable. RFB remains available." }
    $ConnectCmd = "@echo off`r`nsetlocal`r`nwhere python >nul 2>nul && (python `"%~dp0mac_vnc_tunnel.py`" --connect %* & exit /b %ERRORLEVEL%)`r`nwhere py >nul 2>nul && (py -3 `"%~dp0mac_vnc_tunnel.py`" --connect %* & exit /b %ERRORLEVEL%)`r`necho Python 3 is required for the Tailscale launcher. Install Python 3 or run mac-mirror-viewer.exe directly.>&2`r`nexit /b 1`r`n"
    $StopCmd = "@echo off`r`nsetlocal`r`nwhere python >nul 2>nul && (python `"%~dp0mac_vnc_tunnel.py`" --stop %* & exit /b %ERRORLEVEL%)`r`nwhere py >nul 2>nul && (py -3 `"%~dp0mac_vnc_tunnel.py`" --stop %* & exit /b %ERRORLEVEL%)`r`necho Python 3 is required for mac-mirror-stop.>&2`r`nexit /b 1`r`n"
    [IO.File]::WriteAllText((Join-Path $InstallDir "mac-mirror.cmd"), $ConnectCmd, $Utf8NoBom)
    [IO.File]::WriteAllText((Join-Path $InstallDir "mac-mirror-stop.cmd"), $StopCmd, $Utf8NoBom)

    Add-UserPathEntry -Directory $InstallDir
}

function Set-MacMirrorPowerShellProfile {
    $ProfileBlock = @'
# BEGIN mac-mirror PowerShell settings
$MacMirrorPaths = @(
    (Join-Path $env:LOCALAPPDATA 'Programs\tailscale'),
    (Join-Path $env:LOCALAPPDATA 'Programs\tigervnc'),
    (Join-Path $env:LOCALAPPDATA 'Programs\mac-mirror')
)
foreach ($Path in $MacMirrorPaths) {
    if ((Test-Path -LiteralPath $Path) -and ($env:Path -split [IO.Path]::PathSeparator -notcontains $Path)) {
        $env:Path = "$Path$([IO.Path]::PathSeparator)$env:Path"
    }
}

function global:mac-mirror {
    $TunnelScript = Join-Path $env:LOCALAPPDATA 'Programs\mac-mirror\mac_vnc_tunnel.py'
    if (Get-Command 'python' -ErrorAction SilentlyContinue) {
        & python $TunnelScript --connect @args
    }
    elseif (Get-Command 'py' -ErrorAction SilentlyContinue) {
        & py -3 $TunnelScript --connect @args
    }
    else {
        throw 'Python 3 was not found on PATH. Install Python 3 or launch mac-mirror-viewer.exe directly.'
    }
}

function global:mac-mirror-stop {
    $TunnelScript = Join-Path $env:LOCALAPPDATA 'Programs\mac-mirror\mac_vnc_tunnel.py'
    if (Get-Command 'python' -ErrorAction SilentlyContinue) {
        & python $TunnelScript --stop @args
    }
    elseif (Get-Command 'py' -ErrorAction SilentlyContinue) {
        & py -3 $TunnelScript --stop @args
    }
    else {
        throw 'Python 3 was not found on PATH.'
    }
}
# END mac-mirror PowerShell settings
'@

    $DocumentsDir = [Environment]::GetFolderPath('MyDocuments')
    if ([string]::IsNullOrWhiteSpace($DocumentsDir)) {
        throw 'The current-user Documents folder could not be located.'
    }
    $ProfilePaths = @(
        $PROFILE.CurrentUserAllHosts
        (Join-Path $DocumentsDir 'WindowsPowerShell\profile.ps1')
        (Join-Path $DocumentsDir 'PowerShell\profile.ps1')
    ) | Select-Object -Unique
    $Pattern = '(?ms)^# BEGIN mac-mirror PowerShell settings\r?\n.*?^# END mac-mirror PowerShell settings(?:\r?\n|$)'
    foreach ($ProfilePath in $ProfilePaths) {
        New-Item -ItemType Directory -Path (Split-Path -Parent $ProfilePath) -Force | Out-Null
        $Existing = ''
        if (Test-Path -LiteralPath $ProfilePath) {
            $Existing = [IO.File]::ReadAllText($ProfilePath)
        }
        if ($Existing.Contains('# BEGIN mac-mirror PowerShell settings') -or $Existing.Contains('# END mac-mirror PowerShell settings')) {
            if ([regex]::Matches($Existing, $Pattern).Count -ne 1 -or
                [regex]::Matches($Existing, [regex]::Escape('# BEGIN mac-mirror PowerShell settings')).Count -ne 1 -or
                [regex]::Matches($Existing, [regex]::Escape('# END mac-mirror PowerShell settings')).Count -ne 1) {
                throw "Invalid managed mac-mirror profile block: $ProfilePath"
            }
            $Existing = [regex]::Replace($Existing, $Pattern, '')
        }
        if ($Existing.Length -gt 0 -and !$Existing.EndsWith("`n")) {
            $Existing += [Environment]::NewLine
        }
        [IO.File]::WriteAllText($ProfilePath, $Existing + $ProfileBlock + [Environment]::NewLine, (New-Object Text.UTF8Encoding($true)))
        Write-Host "PowerShell profile configured: $ProfilePath" -ForegroundColor DarkGray
    }
    . ([scriptblock]::Create($ProfileBlock))
}

Write-Host "`nInstalling mac-mirror (no administrator privileges required)..." -ForegroundColor Cyan

Update-ProcessPath

if (![Environment]::Is64BitOperatingSystem) {
    throw "mac-mirror requires 64-bit Windows."
}

Invoke-Step "Installing Tailscale userspace binaries..." {
    Install-TailscaleUserspace
}

Invoke-Step "Installing native Direct3D 11 Mac Mirror Viewer (with TigerVNC fallback)..." {
    if (!(Install-MacMirrorViewer)) {
        Install-TigerVncViewer
    }
}

Invoke-Step "Installing mac-mirror Tailscale launcher (mac_vnc_tunnel.py)..." {
    Install-MacMirrorTool
}

Invoke-Step "Registering PowerShell shortcuts (mac-mirror / mac-mirror-stop)..." {
    Set-MacMirrorPowerShellProfile
}

if (!$SkipLaunch) {
    Invoke-Step "Starting Tailscale userspace daemon and launching mac-mirror..." {
        $MirrorArgs = @()
        if (![string]::IsNullOrWhiteSpace($MacHost)) {
            $MirrorArgs += @("--host", $MacHost)
        }
        if (![string]::IsNullOrWhiteSpace($MacPeer)) {
            $MirrorArgs += @("--peer", $MacPeer)
        }
        if (![string]::IsNullOrWhiteSpace($TailscaleAuthKey)) {
            $MirrorArgs += @("--auth-key", $TailscaleAuthKey)
        }
        try {
            mac-mirror @MirrorArgs
            if ($LASTEXITCODE -ne 0) {
                Write-Warning "mac-mirror did not finish connecting (exit code $LASTEXITCODE). Run 'mac-mirror' once Tailscale sign-in is complete."
            }
        }
        catch {
            Write-Warning "mac-mirror launch warning: $_"
            Write-Warning "Installation succeeded. Run 'mac-mirror' (or 'mac-mirror-viewer.exe') whenever you are ready."
        }
    }
}

Write-Host "`nmac-mirror installed successfully!" -ForegroundColor Green
Write-Host "  Connect            : mac-mirror" -ForegroundColor Green
Write-Host "  Stop & disconnect  : mac-mirror-stop" -ForegroundColor Green
Write-Host "  Shared-PC sign-out : mac-mirror-stop --logout" -ForegroundColor Green
