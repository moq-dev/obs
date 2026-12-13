# Average CPU and GPU use of OBS's processes over a window, split into the main process (native
# MoQ Source decode) and its CEF Browser Source pages, as percentages of the whole machine.
# Usage: powershell -ExecutionPolicy Bypass -File usage.ps1 [-Seconds 60]
param([int]$Seconds = 60)
$ErrorActionPreference = 'Stop'

function Group-Name([string]$name) {
	if ($name -like 'obs-browser-page*') { 'cef' } elseif ($name -like 'obs64*') { 'obs64' } else { $null }
}

$cores = [Environment]::ProcessorCount
$counters = @('\Process(obs*)\% Processor Time', '\Process(obs*)\ID Process', '\GPU Engine(*)\Utilization Percentage')
$samples = Get-Counter -Counter $counters -SampleInterval 1 -MaxSamples $Seconds

$cpu = @{}
$gpu = @{}
foreach ($sample in $samples) {
	# GPU engine instances carry the owning pid; map it through this sample's process ids.
	$names = @{}
	foreach ($c in $sample.CounterSamples | Where-Object { $_.Path -like '*\id process' }) {
		$names[[int]$c.CookedValue] = $c.InstanceName
	}
	foreach ($c in $sample.CounterSamples) {
		if ($c.Path -like '*\% processor time') {
			$group = Group-Name $c.InstanceName
			if ($group) { $cpu[$group] += $c.CookedValue / $cores }
		} elseif ($c.Path -like '*\utilization percentage' -and $c.InstanceName -match 'pid_(\d+)_.*engtype_(.+)$') {
			$group = if ($names.ContainsKey([int]$Matches[1])) { Group-Name $names[[int]$Matches[1]] } else { $null }
			if ($group) { $gpu["$group $($Matches[2])"] += $c.CookedValue }
		}
	}
}

"CPU % of machine (average over $Seconds s, $cores logical cores):"
foreach ($k in $cpu.Keys | Sort-Object) { '  {0,-24} {1,6:N1}' -f $k, ($cpu[$k] / $Seconds) }
"GPU engine % (average over $Seconds s):"
foreach ($k in $gpu.Keys | Sort-Object) { '  {0,-24} {1,6:N1}' -f $k, ($gpu[$k] / $Seconds) }
