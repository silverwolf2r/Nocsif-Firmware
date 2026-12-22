param([ValidateSet('on','off','status')][string]$Action = 'status')
# Windows Mobile Hotspot via WinRT. Never prints the passphrase.
Add-Type -AssemblyName System.Runtime.WindowsRuntime
$asTaskGeneric = ([System.WindowsRuntimeSystemExtensions].GetMethods() | Where-Object {
    $_.Name -eq 'AsTask' -and $_.GetParameters().Count -eq 1 -and
    $_.GetParameters()[0].ParameterType.Name -eq 'IAsyncOperation`1' })[0]
function Wait-WinRt($op, $type) {
    $t = $asTaskGeneric.MakeGenericMethod($type).Invoke($null, @($op))
    $t.Wait(-1) | Out-Null
    $t.Result
}
$prof = [Windows.Networking.Connectivity.NetworkInformation, Windows.Networking.Connectivity, ContentType = WindowsRuntime]::GetInternetConnectionProfile()
$tm = [Windows.Networking.NetworkOperators.NetworkOperatorTetheringManager, Windows.Networking.NetworkOperators, ContentType = WindowsRuntime]::CreateFromConnectionProfile($prof)
$resType = [Windows.Networking.NetworkOperators.NetworkOperatorTetheringOperationResult]
if ($Action -eq 'on' -and $tm.TetheringOperationalState -ne 'On') {
    $r = Wait-WinRt ($tm.StartTetheringAsync()) $resType
    "start: $($r.Status) $($r.AdditionalErrorMessage)"
} elseif ($Action -eq 'off' -and $tm.TetheringOperationalState -eq 'On') {
    $r = Wait-WinRt ($tm.StopTetheringAsync()) $resType
    "stop: $($r.Status) $($r.AdditionalErrorMessage)"
}
$cfg = $tm.GetCurrentAccessPointConfiguration()
"state=$($tm.TetheringOperationalState) ssid=$($cfg.Ssid) clients=$($tm.ClientCount)/$($tm.MaxClientCount) uplink=$($prof.ProfileName)"
