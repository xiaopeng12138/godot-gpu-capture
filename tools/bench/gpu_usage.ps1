# GPU utilisation (%) of one process over N seconds, per engine type and the busiest engine
# (Task Manager's "GPU" column = busiest engine), from Windows' GPU Engine counters.
# Usage: pwsh -File gpu_usage.ps1 -ProcessId 1234 [-Seconds 10]
param([Parameter(Mandatory)][int]$ProcessId, [int]$Seconds = 10)
$acc = @{}
for ($i = 0; $i -lt $Seconds; $i++) {
    $c = Get-Counter "\GPU Engine(pid_$($ProcessId)_*)\Utilization Percentage" -ErrorAction SilentlyContinue
    if (-not $c) { continue }
    foreach ($smp in $c.CounterSamples) {
        if ($smp.InstanceName -match "engtype_(.+)$") {
            $k = $Matches[1]
            if (-not $acc.ContainsKey($k)) { $acc[$k] = 0.0 }
            $acc[$k] += $smp.CookedValue / $Seconds
        }
    }
}
($acc.GetEnumerator() | Where-Object { $_.Value -ge 0.05 } | Sort-Object Value -Descending |
    ForEach-Object { "{0}={1:N2}%" -f $_.Key, $_.Value }) -join " "
