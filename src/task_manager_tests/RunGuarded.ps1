# Runs an Exec test carrier repeatedly and proves that no crash dialog ever reaches
# the desktop: it samples the window table between runs and looks for the processes
# that actually raise those dialogs (werfault, vsjitdebugger) as well as any window
# title that belongs to a crash prompt. An exit code of 0 is not the claim being
# tested here — a hung run and a dialog-raising run are both failures, and both are
# counted rather than trusted to the operator's attention.
#
#   powershell -NoProfile -File RunGuarded.ps1                     # default exe, 8 runs
#   powershell -NoProfile -File RunGuarded.ps1 -Runs 25            # the shutdown-race sweep
#   powershell -NoProfile -File RunGuarded.ps1 -Exe <path>.exe     # any built carrier
param(
    [string]$Exe = '',
    [int]$Runs = 8,
    [int]$TimeoutMs = 60000
)

if (-not $Exe) {
    # Default to the Debug output of whichever build tree this checkout lives in.
    $candidates = @(
        (Join-Path $PSScriptRoot '..\..\..\..\bin\Debug\exec_smoke.exe'), # parent project: <build>/bin/Debug
        (Join-Path $PSScriptRoot '..\..\build\bin\Debug\exec_smoke.exe')  # standalone utilpp: build/bin/Debug
    )
    $Exe = $candidates | Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $Exe) {
        Write-Error 'exec_smoke.exe not built or not where this checkout expects it; pass -Exe <absolute path>.'
        exit 2
    }
}

$exeDir = Split-Path $Exe -Parent
$exeName = (Get-Item $Exe).BaseName
# Reports stay in the build tree, which is disposable; nothing lands in the repository.
$outLog = Join-Path $exeDir "guard-$exeName.out"
$errLog = Join-Path $exeDir "guard-$exeName.err"
$report = Join-Path $exeDir "guard-$exeName.txt"

$dialogTitles = 'Runtime Error|Visual C\+\+|Just-In-Time|未响应|Program has stopped|停止工作|崩溃|Assertion'

Remove-Item $report -ErrorAction SilentlyContinue
$dialogs = 0
$hangs   = 0
$asserts = 0
$failed  = 0

for ($i = 1; $i -le $Runs; $i++) {
    Remove-Item $outLog, $errLog -ErrorAction SilentlyContinue

    # System.Diagnostics.Process, not Start-Process: the object Start-Process returns
    # publishes an empty ExitCode for a child that finished on its own, so every run
    # would be reported without an exit status and a real non-zero code would go unseen.
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $Exe
    $psi.WorkingDirectory = $exeDir
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true

    $p = [System.Diagnostics.Process]::Start($psi)
    # Both streams are drained asynchronously: a synchronous read of one while the
    # other fills its pipe is a deadlock, and a deadlocked test reads as a hang.
    $outTask = $p.StandardOutput.ReadToEndAsync()
    $errTask = $p.StandardError.ReadToEndAsync()

    if (-not $p.WaitForExit($TimeoutMs)) {
        $hangs++
        try { $p.Kill() } catch {}
        "run $i : TIMEOUT (hung for more than $TimeoutMs ms)" | Add-Content $report
        continue
    }

    $p.WaitForExit()          # publishes ExitCode
    $rc = $p.ExitCode
    $out = $outTask.Result
    $err = $errTask.Result
    Set-Content -Path $outLog -Value $out -Encoding UTF8
    Set-Content -Path $errLog -Value $err -Encoding UTF8
    $text = "$err`n$out"

    if ($rc -ne 0) { $failed++ }
    if ($text -match 'Assertion failed') { $asserts++ }

    # Anything that raises a crash dialog shows up as one of these.
    $ui = Get-Process -ErrorAction SilentlyContinue |
          Where-Object {
              $_.ProcessName -match 'werfault|vsjitdebugger|WerFault' -or
              ($_.MainWindowTitle -and $_.MainWindowTitle -match $dialogTitles)
          }
    if ($ui) {
        $dialogs++
        "run $i : DIALOG -> " + (($ui | ForEach-Object { $_.ProcessName + '/' + $_.MainWindowTitle }) -join ', ') |
            Add-Content $report
    }

    $notes = ($text -split "`r?`n" | Where-Object { $_ -match '\[exec\]|Assertion failed|SMOKE_|SCHED_|FAIL' }) -join ' | '
    "run $i : rc=$rc  $notes" | Add-Content $report
}

'' | Add-Content $report
"exe=$exeName  dialogs=$dialogs  hangs=$hangs  assertions=$asserts  nonzero=$failed  runs=$Runs" | Add-Content $report
Get-Content $report
if ($dialogs -or $hangs -or $asserts -or $failed) { exit 1 }
