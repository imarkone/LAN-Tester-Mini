[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidatePattern('^\d{1,3}(\.\d{1,3}){3}$')][string]$Address,
    [string]$OutputPath = (Join-Path (Get-Location) ("battery-{0:yyyyMMdd-HHmmss}.csv" -f (Get-Date))),
    [ValidateRange(5, 3600)][int]$IntervalSeconds = 60,
    [ValidateRange(0, 100000)][int]$Samples = 0
)

$ErrorActionPreference = 'Stop'
if (Test-Path -LiteralPath $OutputPath) { throw "Choose a new CSV file: $OutputPath" }
$secret = Read-Host 'LAN Tester web password (foton)' -AsSecureString
$credential = [PSCredential]::new('foton', $secret)
$timer = [Diagnostics.Stopwatch]::StartNew()
Write-Host "Recording to $OutputPath. Press Ctrl+C to stop."

for ($sample = 0; $Samples -eq 0 -or $sample -lt $Samples; $sample++) {
    $recordedAt = [DateTimeOffset]::UtcNow
    $elapsed = [int][Math]::Floor($timer.Elapsed.TotalSeconds)
    $data = $null
    $status = 'unreachable'
    $login = $credential.GetNetworkCredential().Password.Replace('\', '\\').Replace('"', '\"')
    try {
        $response = "user = `"foton:$login`"" |
            & curl.exe --config - --digest --silent --fail --max-time 8 "http://$Address/battery.json"
        if ($LASTEXITCODE -eq 0) {
            $data = $response | ConvertFrom-Json
            $status = if ($null -eq $data.voltage_v) { 'no_battery_sample' } else { 'ok' }
        }
    } finally {
        $login = $null
    }
    $voltage = if ($null -ne $data.voltage_v) { ([double]$data.voltage_v).ToString('F3', [Globalization.CultureInfo]::InvariantCulture) }
    [pscustomobject]@{
        utc = $recordedAt.ToString('o')
        elapsed_s = $elapsed
        uptime_ms = $data.uptime_ms
        voltage_v = $voltage
        estimated_percent = $data.estimated_percent
        wifi_rssi_dbm = $data.wifi_rssi_dbm
        status = $status
    } | Export-Csv -LiteralPath $OutputPath -Append -NoTypeInformation -Encoding UTF8
    if ($Samples -eq 0 -or $sample + 1 -lt $Samples) { Start-Sleep -Seconds $IntervalSeconds }
}
