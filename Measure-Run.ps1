param(
    [string]$Log = "$PSScriptRoot/StartupTest.log",
    [int]$FromFrame = 0,
    [int]$ToFrame = [int]::MaxValue
)
# Frame tags come from CREATURE_TRACE. They count host frames and are sampled
# every 120 frames. Only use these to locate a scene, never to infer game speed.
$frame = 0
$culture = [Globalization.CultureInfo]::InvariantCulture
$samples = @(foreach ($line in (Get-Content -LiteralPath $Log -ErrorAction Stop)) {
    if ($line -match '^frame (\d+) pc=') { $frame = [int]$Matches[1] }
    if ($frame -lt $FromFrame -or $frame -gt $ToFrame) { continue }
    if ($line -match 'guest_vps=([\d.]+) host_fps=([\d.]+).*audio_underruns=\+(\d+)') {
        [pscustomobject]@{
            Frame = $frame
            Guest = [double]::Parse($Matches[1], $culture)
            Host = [double]::Parse($Matches[2], $culture)
            Underruns = [int]$Matches[3]
        }
    }
})
if (!$samples.Count) { throw 'No timing samples in range. Enable PS2X_PERF_LOG and CREATURE_TRACE for frame filtering.' }
$stats = $samples | Measure-Object Guest -Minimum -Maximum -Average
[pscustomobject]@{
    FirstFrame = $samples[0].Frame
    LastFrame = $samples[-1].Frame
    Samples = $stats.Count
    MeanGuestVPS = [math]::Round($stats.Average,2)
    MinGuestVPS = $stats.Minimum
    MaxGuestVPS = $stats.Maximum
    MeanHostFPS = [math]::Round(($samples | Measure-Object Host -Average).Average,2)
    AudioUnderruns = ($samples | Measure-Object Underruns -Sum).Sum
}

