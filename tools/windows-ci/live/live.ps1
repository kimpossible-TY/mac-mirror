$ErrorActionPreference = 'Stop'
$base = 'http://metadata.google.internal/computeMetadata/v1/instance'
$headers = @{'Metadata-Flavor'='Google'}
function Report($key,$value) {
    Invoke-RestMethod "$base/guest-attributes/bench/$key" -Headers $headers -Method Put -Body ([string]$value)
}
try {
    if (!(Test-Path C:\grid-ready.txt)) { throw 'Driver installation incomplete' }
    Set-Location C:\
    $gpu = & nvidia-smi.exe --query-gpu=name,driver_version --format=csv,noheader
    if ($gpu -notmatch 'L4') { throw "GPU $gpu" }
    $license = & nvidia-smi.exe -q | Select-String 'License Status'
    Report gpu "$gpu $license"
    $token = Invoke-RestMethod "$base/service-accounts/default/token" -Headers $headers
    $web = New-Object Net.WebClient
    $web.Headers.Add('Authorization',"Bearer $($token.access_token)")
    $web.DownloadFile('https://storage.googleapis.com/__OBJECT__','C:\bench.exe')
    if ((Get-FileHash C:\bench.exe).Hash -ne '__HASH__') {throw 'bench checksum'}
    New-NetFirewallRule -DisplayName MirrorIAP -Direction Inbound -Action Allow -Protocol TCP -LocalPort 45900 -RemoteAddress 35.235.240.0/20 | Out-Null
    $iap = [Net.Sockets.TcpListener]::new([Net.IPAddress]::Any,45900)
    $local = [Net.Sockets.TcpListener]::new([Net.IPAddress]::Loopback,45901)
    $iap.Start()
    $local.Start()
    $switchMode = '__MODE__' -in 'switch','desktop'
    if ($switchMode) {
        $helper = [Net.Sockets.TcpListener]::new([Net.IPAddress]::Loopback,45902)
        $helper.Start()
    }
    Report ready yes
    $mac = $iap.AcceptTcpClient()
    $p = [Diagnostics.Process]::new()
    $p.StartInfo.FileName = 'C:\bench.exe'
    $p.StartInfo.UseShellExecute = $false
    $p.StartInfo.RedirectStandardOutput = $true
    $p.StartInfo.RedirectStandardError = $true
    [void]$p.Start()
    $stdout = $p.StandardOutput.ReadToEndAsync()
    $stderr = $p.StandardError.ReadToEndAsync()
    $wait = $local.AcceptTcpClientAsync()
    for ($i=0; !$wait.IsCompleted -and !$p.HasExited -and $i -lt 300; $i++) {Start-Sleep -Milliseconds 100}
    if ($wait.IsCompleted) {
        $client = $wait.Result
        $up = $mac.GetStream().CopyToAsync($client.GetStream())
        $down = $client.GetStream().CopyToAsync($mac.GetStream())
    }
    if ($switchMode) {
        $macWait = $iap.AcceptTcpClientAsync()
        $helperWait = $helper.AcceptTcpClientAsync()
        for ($i=0; !($macWait.IsCompleted -and $helperWait.IsCompleted) -and !$p.HasExited -and $i -lt 300; $i++) {Start-Sleep -Milliseconds 100}
        if (!($macWait.IsCompleted -and $helperWait.IsCompleted)) {throw 'Helper tunnel timeout'}
        $macCtx = $macWait.Result
        $clientCtx = $helperWait.Result
        $macCtx.NoDelay = $clientCtx.NoDelay = $true
        $side = $macCtx.GetStream().CopyToAsync($clientCtx.GetStream())
        $helper.Stop()
    }
    $iap.Stop()
    if (!$p.WaitForExit(240000)) {throw 'Benchmark timeout'}
    if ($switchMode) { $macCtx.Close(); $clientCtx.Close() }
    $mac.Close()
    if ($p.ExitCode -ne 0) {
        if ($stdout.Result) { Report partial $stdout.Result }
        throw "Exit $($p.ExitCode) $($stderr.Result)"
    }
    Report csv $stdout.Result
} catch {
    Report error "$_ at $($_.InvocationInfo.ScriptLineNumber)"
}
