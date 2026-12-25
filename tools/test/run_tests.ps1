<#
.SYNOPSIS
  Captures the test apps with every Godot renderer and checks the pixels that arrive.
.DESCRIPTION
  Each case starts its own test app and its own Godot, one case after the other. The windows do not
  take the focus. Results, logs and test app measurements go to -Out. Exit code 1 if a case failed.
.EXAMPLE
  ./tools/test/run_tests.ps1 -Godot C:/Godot/godot_console.exe
  ./tools/test/run_tests.ps1 -Godot ... -Filter "ex_*" -Renderers gl,d3d12
  ./tools/test/run_tests.ps1 -Godot ... -Filter fullscreen -Fullscreen   # takes over the screen
#>
param(
    [Parameter(Mandatory)][string]$Godot,
    [string]$Filter = "*",
    [string[]]$Renderers = @("gl", "d3d12", "vulkan"),
    [string]$Out = "$PSScriptRoot/../../build/test_results",
    [switch]$Fullscreen
)
$ErrorActionPreference = "Stop"
$root = (Resolve-Path "$PSScriptRoot/../..").Path
New-Item -ItemType Directory -Force $Out | Out-Null
$Out = (Resolve-Path $Out).Path

$apps = @{
    d3d9    = "$root/build/gpu_capture_test_app_d3d9.exe"
    d3d9_32 = "$root/build/x86/gpu_capture_test_app_d3d9_32.exe"
    d3d11    = "$root/build/gpu_capture_test_app.exe"
    d3d11_32 = "$root/build/x86/gpu_capture_test_app_32.exe"
}
$rendererArgs = @{
    gl     = @("--rendering-method", "gl_compatibility", "--rendering-driver", "opengl3")
    d3d12  = @("--rendering-method", "forward_plus", "--rendering-driver", "d3d12")
    vulkan = @("--rendering-method", "forward_plus", "--rendering-driver", "vulkan")
}
$every = @("gl", "d3d12", "vulkan")
$cases = @(
    @{ name = "d3d11";              app = "d3d11";    args = "--vsync";                                   on = $every }
    @{ name = "d3d11_32bit";        app = "d3d11_32"; args = "--vsync";                                   on = $every }
    @{ name = "ex";                 app = "d3d9";     args = "--ex --fps=90";                             on = $every }
    @{ name = "plain";              app = "d3d9";     args = "--fps=90";                                  on = $every }
    @{ name = "ex_32bit";           app = "d3d9_32";  args = "--ex --fps=90";                             on = $every }
    @{ name = "plain_32bit";        app = "d3d9_32";  args = "--fps=90";                                  on = $every }
    @{ name = "ex_msaa";            app = "d3d9";     args = "--ex --fps=90 --msaa=4";                    on = $every }
    @{ name = "plain_msaa";         app = "d3d9";     args = "--fps=90 --msaa=4";                         on = $every }
    @{ name = "ex_alpha";           app = "d3d9";     args = "--ex --fps=90 --format=a8";                 on = $every }
    @{ name = "plain_alpha";        app = "d3d9";     args = "--fps=90 --format=a8";                      on = $every }
    @{ name = "ex_16bit";           app = "d3d9";     args = "--ex --fps=90 --format=r5";                 on = @("gl"); tolerance = 8 }
    @{ name = "plain_16bit";        app = "d3d9";     args = "--fps=90 --format=r5";                      on = @("gl"); tolerance = 8 }
    @{ name = "ex_resize";          app = "d3d9";     args = "--ex --fps=90 --resize-every=1.5";          on = $every; seconds = 12 }
    @{ name = "plain_resize";       app = "d3d9";     args = "--fps=90 --resize-every=1.5 --msaa=2";      on = $every; seconds = 12 }
    @{ name = "ex_recreate";        app = "d3d9";     args = "--ex --fps=90 --recreate-every=1.5";        on = @("gl"); seconds = 10 }
    @{ name = "plain_recreate";     app = "d3d9";     args = "--fps=90 --recreate-every=1.5";             on = @("gl"); seconds = 10 }
    @{ name = "ex_two_chains";      app = "d3d9";     args = "--ex --fps=90 --chains=2";                  on = @("gl") }
    @{ name = "plain_two_chains";   app = "d3d9";     args = "--fps=90 --chains=2 --resize-every=2";      on = @("gl"); seconds = 10 }
    @{ name = "ex_chain_present";   app = "d3d9";     args = "--ex --fps=90 --chain-present";             on = @("gl") }
    @{ name = "ex_load_later";      app = "d3d9";     args = "--ex --fps=90 --load-after=6";              on = @("gl"); seconds = 10 }
    @{ name = "ex_restart";         app = "d3d9";     args = "--ex --fps=90";                             on = $every; seconds = 12; godot = @("--restarts=4") }
    @{ name = "plain_restart";      app = "d3d9_32";  args = "--fps=90";                                  on = $every; seconds = 12; godot = @("--restarts=4") }
    @{ name = "ex_fps_limit";       app = "d3d9";     args = "--ex";                                      on = @("gl"); godot = @("--fps-limit=60") }
    @{ name = "plain_spout";        app = "d3d9";     args = "--fps=90";                                  on = @("gl"); godot = @("--spout") }
    @{ name = "ex_uncapped_1440p";    app = "d3d9";   args = "--ex --size=2560x1440";                     on = $every }
    @{ name = "plain_uncapped_1440p"; app = "d3d9";   args = "--size=2560x1440";                          on = $every }
    @{ name = "ex_target_ends";     app = "d3d9";     args = "--ex --fps=90 --seconds=8";                 on = $every; seconds = 8; godot = @("--expect-end") }
    @{ name = "plain_target_ends";  app = "d3d9_32";  args = "--fps=90 --seconds=8";                      on = $every; seconds = 8; godot = @("--expect-end") }
    @{ name = "ex_receiver_killed";    app = "d3d9";  args = "--ex --fps=90";                             on = $every; kills = 3 }
    @{ name = "plain_receiver_killed"; app = "d3d9";  args = "--fps=90";                                  on = $every; kills = 3 }
    @{ name = "ex_vsync";           app = "d3d9";     args = "--ex --vsync --load=100";                   on = @("gl") }
    @{ name = "plain_vsync";        app = "d3d9";     args = "--vsync --load=100";                        on = @("gl") }
)
if ($Fullscreen) {
    $cases += @{ name = "fullscreen_ex";    app = "d3d9"; args = "--ex --fps=60 --size=1920x1080 --fullscreen-every=3"; on = @("gl"); seconds = 10 }
    $cases += @{ name = "fullscreen_plain"; app = "d3d9"; args = "--fps=60 --size=1920x1080 --fullscreen-every=3";      on = @("gl"); seconds = 10 }
}

$failed = $ran = 0
foreach ($case in $cases | Where-Object { $_.name -like $Filter }) {
    foreach ($renderer in $case.on | Where-Object { $_ -in $Renderers }) {
        $ran++
        $id = "$($case.name)_$renderer"
        $seconds = if ($case.seconds) { $case.seconds } else { 6 }
        $files = @{ result = "$Out/$id.json"; hook = "$Out/$id.hook.log"; app = "$Out/$id.app.txt"; godot = "$Out/$id.godot.log" }
        $files.Values | Where-Object { Test-Path $_ } | Remove-Item
        $app = Start-Process $apps[$case.app] -PassThru -ArgumentList "$($case.args) --seconds=90 --report=$($files.app)"
        Start-Sleep -Milliseconds 1500
        $godotArgs = @("--path", "$root/demo", "--xr-mode", "off", "--audio-driver", "Dummy", "--disable-vsync", "--resolution", "320x180", "--position", "60,700") +
            $rendererArgs[$renderer] + @("res://tests/capture_test.tscn", "--", "--pid=$($app.Id)", "--seconds=$seconds",
            "--pattern=$($case.app -replace '_32$')", "--hook-log=$($files.hook)", "--result=$($files.result)") + @($case.godot | Where-Object { $_ })
        if ($case.tolerance) { $godotArgs += "--tolerance=$($case.tolerance)" }
        for ($kill = 0; $kill -lt $case.kills; $kill++) {
            $receiver = Start-Process $Godot -PassThru -NoNewWindow -ArgumentList $godotArgs -RedirectStandardOutput "$($files.godot).killed"
            Start-Sleep -Milliseconds (4000 + 300 * $kill)
            # The console program starts the real one as a child.
            Get-CimInstance Win32_Process -Filter "ParentProcessId=$($receiver.Id)" | ForEach-Object { Stop-Process -Id $_.ProcessId -Force }
            Stop-Process -Id $receiver.Id -Force -ErrorAction SilentlyContinue
        }
        & $Godot @godotArgs *> $files.godot
        $app.Refresh()
        $alive = -not $app.HasExited
        if ($alive) {
            Start-Sleep -Milliseconds 500 # some frames with the hook asleep
            $null = $app.CloseMainWindow()
            if (-not $app.WaitForExit(5000)) { $app.Kill(); $alive = $false }
        }
        $r = if (Test-Path $files.result) { Get-Content $files.result -Raw | ConvertFrom-Json }
        $report = if (Test-Path $files.app) { Get-Content $files.app } else { @() }
        $unhealthy = $report | Select-String "failed_resets=[1-9]|leaked_devices=[1-9]|failed_devices=[1-9]"
        # Median time of the app's own Present calls, without and with the hook.
        $present = @($report | Select-String "median=([0-9.]+)" | ForEach-Object { [double]$_.Matches[0].Groups[1].Value })
        $slower = $case.args -match "--fps=" -and $present.Count -eq 2 -and $present[1] - $present[0] -gt 1000
        $wrong_end = $alive -eq [bool]($case.godot -contains "--expect-end")
        $ok = $r -and $r.passed -and -not $wrong_end -and -not $slower -and -not $unhealthy
        if (-not $ok) { $failed++ }
        if ($r) {
            "{0} {1,-28} {2,4} samples  {3}  hook {4} us  latency {5}/{6} ms  receive {7} us  Godot frame {8} -> {9} ms  {10} fps  Present {11} us" -f
                ($ok ? "PASS" : "FAIL"), $id, $r.samples, $r.path, $r.hook_us, $r.latency_ms_median, $r.latency_ms_p95, $r.receive_us,
                $r.godot_frame_ms_idle, $r.godot_frame_ms_capturing, $r.captured_fps, ($present -join " -> ")
            $r.first_errors | ForEach-Object { "       $_" }
        } else {
            "FAIL $id no result, see $($files.godot)"
        }
        if ($slower) { "       Present got more than 1 ms slower" }
        if ($wrong_end) { "       the test app ended or hung" }
        if ($unhealthy) { "       $unhealthy" }
    }
}
if (-not $ran) { "no case matches"; exit 1 }
if ($failed) { "$failed failed"; exit 1 }
"all passed"
