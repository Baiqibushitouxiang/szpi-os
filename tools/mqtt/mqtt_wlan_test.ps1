# Run only after the test firmware displays a fresh SSID and PSK.
[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [ValidatePattern('^SZPI-MQ-[0-9a-f]{8}$')]
    [string]$TestSsid
)
$ErrorActionPreference = 'Stop'
$wlan = Get-NetAdapter -Name 'WLAN'
if ($wlan.InterfaceDescription -notlike 'Intel(R) Wireless-AC 9560*' -or $wlan.Status -ne 'Disconnected') {
    throw 'The Intel WLAN must be disconnected at entry.'
}
$profiles = & netsh wlan show profiles interface=WLAN
if ($LASTEXITCODE -ne 0 -or ($profiles -match [regex]::Escape($TestSsid))) {
    throw 'Cannot verify that the requested profile is new.'
}
Get-Command uv -ErrorAction Stop | Out-Null
try {
    Write-Host "Join $TestSsid in the Windows Wi-Fi picker within 90 seconds. Uncheck Connect automatically."
    Write-Host 'Enter the PSK from the board in the Windows password field only.'
    $deadline = (Get-Date).AddSeconds(90)
    do {
        $profile = Get-NetConnectionProfile -InterfaceIndex $wlan.ifIndex -ErrorAction SilentlyContinue
        $ipConfig = Get-NetIPConfiguration -InterfaceIndex $wlan.ifIndex
        $usable = @($ipConfig.IPv4Address | Where-Object { $_.IPAddress -like '192.168.4.*' -and $_.PrefixLength -eq 24 })
        if ($profile.Name -ceq $TestSsid -and $ipConfig.IPv4DefaultGateway.NextHop -eq '192.168.4.1' -and $usable.Count -eq 1) {
            break
        }
        Start-Sleep -Milliseconds 500
    } while ((Get-Date) -lt $deadline)
    if ($profile.Name -cne $TestSsid -or $ipConfig.IPv4DefaultGateway.NextHop -ne '192.168.4.1' -or $usable.Count -ne 1) {
        throw 'Expected test SSID and DHCP lease on Intel WLAN were not observed.'
    }
    $requirements = Join-Path $PSScriptRoot 'requirements.txt'
    $harness = Join-Path $PSScriptRoot 'mqtt_lan.py'
    & uv run --offline --no-project --python 3.12 --with-requirements $requirements python -B $harness --bind $usable[0].IPAddress --board 192.168.4.1
    if ($LASTEXITCODE -ne 0) { throw "MQTT harness exited with code $LASTEXITCODE." }
}
finally {
    # Delete only the fresh test profile on this interface. Leave other associations alone.
    $saved = & netsh wlan show profiles interface=WLAN
    if ($LASTEXITCODE -ne 0) {
        Write-Warning "Profile cleanup could not be verified. Forget $TestSsid on WLAN."
    } elseif ($saved -match [regex]::Escape($TestSsid)) {
        & netsh wlan delete profile "name=$TestSsid" interface=WLAN
        if ($LASTEXITCODE -ne 0) { Write-Warning "Forget $TestSsid on WLAN." }
    }
}
