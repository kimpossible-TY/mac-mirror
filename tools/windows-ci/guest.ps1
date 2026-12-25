$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$meta = 'http://metadata.google.internal/computeMetadata/v1/instance'
$headers = @{'Metadata-Flavor'='Google'}
$result = @{passed=$false; os=[Environment]::OSVersion.VersionString}
try {
    $root = Join-Path $env:TEMP 'mirror-ci'
    New-Item -ItemType Directory -Path $root -Force | Out-Null
    Set-Location $root
    $token = Invoke-RestMethod "$meta/service-accounts/default/token" -Headers $headers
    foreach ($name in 'mac-mirror-viewer.exe','test_rfb_core.exe') {
        $url = "https://storage.googleapis.com/__BUCKET__/__RUN__/$name"
        Invoke-WebRequest -UseBasicParsing -Uri $url -Headers @{Authorization="Bearer $($token.access_token)"} -OutFile $name
        $hash = (Get-FileHash $name -Algorithm SHA256).Hash
        if ($hash -ne @{'mac-mirror-viewer.exe'='__VIEWER__';'test_rfb_core.exe'='__CORE__'}[$name]) {
            throw "Hash mismatch for $name"
        }
    }
    foreach ($feature in 'scroll','switch') {
        foreach ($mode in 'auto','off','invalid') {
            $viewer = Start-Process -FilePath "$root\mac-mirror-viewer.exe" -ArgumentList "--predictive-$feature $mode --help" -RedirectStandardOutput help.txt -RedirectStandardError cli-errors.txt -Wait -PassThru
            $result["${feature}_$mode"] = $viewer.ExitCode
            if ($mode -eq 'invalid') {
                if ($viewer.ExitCode -ne 2 -or !(Select-String -Path cli-errors.txt -SimpleMatch "Invalid --predictive-$feature")) { throw "Invalid $feature mode accepted" }
            } else {
                $result.viewerExit = $viewer.ExitCode
                if ($viewer.ExitCode -ne 0 -or !(Select-String -Path help.txt -SimpleMatch '--socks5') -or !(Select-String -Path help.txt -SimpleMatch "--predictive-$feature")) { throw "Viewer CLI failed for $mode" }
            }
        }
    }
    $pluginViewer = Start-Process -FilePath "$root\mac-mirror-viewer.exe" -ArgumentList "--no-plugins --help" -RedirectStandardOutput help-plugins.txt -RedirectStandardError cli-errors-plugins.txt -Wait -PassThru
    $result["plugins_off"] = $pluginViewer.ExitCode
    if ($pluginViewer.ExitCode -ne 0 -or !(Select-String -Path help-plugins.txt -SimpleMatch '--no-plugins')) { throw 'Viewer CLI failed for --no-plugins' }
    $env:MAC_MIRROR_TEST_WARP = "1"
    $core = Start-Process -FilePath "$root\test_rfb_core.exe" -RedirectStandardOutput core.txt -RedirectStandardError errors.txt -Wait -PassThru
    $result.coreExit = $core.ExitCode
    $result.output = (Get-Content core.txt -Tail 25) -join "`n"
    $result.errors = (Get-Content errors.txt -Tail 12) -join "`n"
    if ($core.ExitCode -ne 0 -or $result.output -notmatch 'ALL [1-9][0-9]* CHECKS PASSED!') { throw 'Core tests failed' }
    $result.passed = $true
} catch {
    $result.failure = "$($_.Exception.Message) at line $($_.InvocationInfo.ScriptLineNumber)"
}
$json = $result | ConvertTo-Json -Compress
Write-Output $json
Invoke-RestMethod "$meta/guest-attributes/mirror/result" -Method Put -Headers $headers -Body $json -ContentType 'application/json'
