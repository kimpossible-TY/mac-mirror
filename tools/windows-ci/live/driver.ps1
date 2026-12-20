$ErrorActionPreference = 'Stop'
$meta = 'http://metadata.google.internal/computeMetadata/v1/instance/guest-attributes/bench'
$headers = @{'Metadata-Flavor'='Google'}
try {
    $uri = 'https://storage.googleapis.com/nvidia-drivers-us-public/GRID/vGPU21.1/621.40_grid_win10_win11_server2022_server_2025_dch_64bit_international.exe?generation=1795589692675001'
    (New-Object Net.WebClient).DownloadFile($uri,'C:\grid.exe')
    if ((Get-FileHash C:\grid.exe -Algorithm MD5).Hash -ne '4604f7699beba55ac15f039a36c73c45') { throw 'driver checksum' }
    $p = Start-Process C:\grid.exe -ArgumentList '-s -noreboot' -PassThru -Wait
    if ($p.ExitCode -notin 0,1,3010) {throw "NVIDIA installer $($p.ExitCode)"}
    Set-Content C:\grid-ready.txt $p.ExitCode
} catch {
    Invoke-RestMethod "$meta/error" -Headers $headers -Method Put -Body "$_"
}
