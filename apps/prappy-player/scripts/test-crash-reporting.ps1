#Requires -Version 7.0
param([string]$BuildVariant='Debug')
$ErrorActionPreference='Stop'
$app=[IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$build=Join-Path $app "build/$BuildVariant"
$root=Join-Path $app 'build/reporting-validation'
$null=New-Item -ItemType Directory -Force -Path "$root/incidents"
$manifest=Get-Content -LiteralPath "$build/player-build.json" -Raw | ConvertFrom-Json
$symbolRoot=Join-Path $env:LOCALAPPDATA 'Prappy/Reports'
$resultFile=Join-Path $root "results-$BuildVariant.txt"
$results=[Collections.Generic.List[string]]::new()
$artifacts=[ordered]@{}
$activeProbe=$null
try {
    foreach($kind in @('handled','third-party','nested','unknown','device-lost','normal','phase-load','imgui','ui-stall','audio-stall')){
        $before=@(Get-ChildItem -LiteralPath "$root/incidents" -Directory | Select-Object -ExpandProperty Name)
        if($kind -in @('device-lost','ui-stall','audio-stall')){
            $state=Join-Path $root "$kind-$BuildVariant"
            $null=New-Item -ItemType Directory -Force -Path $state
            Set-Content -LiteralPath "$state/player.ini" -Value 'debug_log=false'
            Set-Content -LiteralPath "$state/test-token" -Value 'disposable-test-token'
            @{url='http://127.0.0.1:9';token_file=(Join-Path $state 'test-token')}|ConvertTo-Json|Set-Content -LiteralPath "$state/sampling-connection.json"
            $oldProbe=$env:PRAPPY_TEST_CRASH;$env:PRAPPY_TEST_CRASH=$kind
            try{$activeProbe=Start-Process -FilePath "$build/PrappyPlayer.exe" -ArgumentList '--window-test',('"'+$state+'"') -WindowStyle Hidden -PassThru -RedirectStandardError "$root/$BuildVariant-$kind-stderr.txt"}
            finally{if($null -eq $oldProbe){Remove-Item Env:PRAPPY_TEST_CRASH}else{$env:PRAPPY_TEST_CRASH=$oldProbe}}
        }else{
            $activeProbe=Start-Process -FilePath "$build/tests/prappy_crash_probe.exe" -ArgumentList ('"'+$build+'\PrappyPlayer.exe"'),('"'+$root+'"'),$kind -WindowStyle Hidden -PassThru -RedirectStandardError "$root/$BuildVariant-$kind-stderr.txt"
        }
        $probeHandle=$activeProbe.Handle
        if(!$activeProbe.WaitForExit(20000)){throw "Crash probe timed out: $kind PID $($activeProbe.Id)"}
        $exit=$activeProbe.ExitCode;$activeProbe=$null
        $new=@(Get-ChildItem -LiteralPath "$root/incidents" -Directory | Where-Object {$_.Name -notin $before})
        if($kind -in @('normal','phase-load')){
            if($exit -ne 0 -or $new.Count){throw 'Normal close produced a failure incident or nonzero status.'}
            $results.Add("PASS $kind produces no crash incident");continue
        }
        if($new.Count -ne 1){throw "Expected one incident for $kind, got $($new.Count)"}
        $folder=$new[0].FullName
        $artifacts[$kind]=$folder
        if(!(Test-Path -LiteralPath "$folder/event.json")){throw "Incomplete collected incident: $kind"}
        $event=Get-Content -LiteralPath "$folder/event.json" -Raw | ConvertFrom-Json
        if($event.build_id -ne $manifest.build_id){throw "Build identity missing from $kind event."}
        if($kind -in @('handled','third-party','nested','unknown','device-lost')){
            if($exit -ne 1){throw "Handled failure exit status incorrect: $kind"}
            $fatal=Get-Content -LiteralPath "$folder/fatal.json" -Raw | ConvertFrom-Json
            $source=if($kind -eq 'device-lost'){'player_ui.cpp'}else{'crash_reporting.cpp'}
            if($fatal.stack_origin -ne 'initial throw' -or $fatal.stacktrace -notmatch ($source+':\d+')){throw "Original source location missing for $kind"}
            if($kind -eq 'device-lost' -and $fatal.exceptions[0].message -notmatch 'GetDeviceRemovedReason='){throw 'Device-loss report omitted the actual D3D device reason.'}
            if($kind -eq 'handled' -and $fatal.stacktrace -notmatch 'probeThrowSite'){throw 'Original named throw function missing.'}
            if($kind -eq 'third-party' -and $fatal.exceptions[0].type -notmatch 'nlohmann'){throw 'Third-party exception identity missing.'}
            if($kind -eq 'third-party' -and $manifest.configuration -eq 'Debug' -and $fatal.stacktrace -notmatch 'json.hpp:\d+'){throw 'Third-party source location missing.'}
            if($kind -eq 'nested' -and $fatal.exceptions.Count -ne 2){throw 'Nested exception chain missing.'}
            if($kind -ne 'device-lost' -and $event.breadcrumbs.message -notcontains 'Recorded even with debug_log=false'){throw 'Breadcrumbs were lost with debug logging disabled.'}
        }elseif($kind -in @('ui-stall','audio-stall')){
            if($exit -ne 0 -or $event.category -ne $kind -or !(Test-Path -LiteralPath "$folder/crash.dmp")){
                throw "Missing automatic thread capture for $kind"
            }
            if($kind -eq 'ui-stall'){
                if($event.ui_heartbeat_age_ms -lt 8000 -or (Get-Content "$folder/phase.txt" -Raw) -notmatch 'UI stall probe'){
                    throw 'UI report omitted the stalled phase.'
                }
            }elseif($event.ui_heartbeat_age_ms -gt 2000 -or $event.audio_breadcrumbs.category -notcontains 'audio.stall'){
                throw 'Audio report omitted the stalled stream or fresh UI heartbeat.'
            }
            $analysis=& "$build/PrappyReports.exe" --analyze $folder $symbolRoot | Out-String
            if($LASTEXITCODE -ne 0 -or $analysis -notmatch 'private pdb symbols' -or $analysis -notmatch 'PrappyPlayer!runPlayer'){
                throw "Missing symbolized player threads for $kind"
            }
            $analysis | Set-Content -LiteralPath "$folder/analysis.txt"
        }elseif($event.category -ne 'imgui.error'){throw 'ImGui event category missing.'}
        $results.Add("PASS $kind collected locally with build identity and failure context")
    }
    if(Test-Path -LiteralPath "$root/disabled-debug.log"){throw 'Probe unexpectedly enabled the optional debug log.'}
    # An invalid report destination must fail visibly on stderr without a dialog.
    $blocked=Join-Path $root 'blocked-destination';Set-Content -LiteralPath $blocked -Value 'This file is deliberately not a directory.'
    $activeProbe=Start-Process -FilePath "$build/tests/prappy_crash_probe.exe" -ArgumentList ('"'+$build+'\PrappyPlayer.exe"'),('"'+$blocked+'"'),'handled' -WindowStyle Hidden -PassThru -RedirectStandardError "$root/$BuildVariant-unwritable-stderr.txt"
    $probeHandle=$activeProbe.Handle
    if(!$activeProbe.WaitForExit(10000) -or $activeProbe.ExitCode -ne 1){throw 'Unwritable report destination did not fail cleanly.'}
    $activeProbe=$null
    if(!(Get-Content "$root/$BuildVariant-unwritable-stderr.txt" -Raw)){throw 'Unwritable destination had no visible diagnostic.'}
    $results.Add('PASS unwritable destination fails visibly without hanging')
    $retained=$artifacts.handled
    # Normal restarts must not displace the last failure (old ProcDump behavior).
    for($i=0;$i -lt 3;$i++){
        $activeProbe=Start-Process -FilePath "$build/tests/prappy_crash_probe.exe" -ArgumentList ('"'+$build+'\PrappyPlayer.exe"'),('"'+$root+'"'),'normal' -WindowStyle Hidden -PassThru
        $probeHandle=$activeProbe.Handle
        if(!$activeProbe.WaitForExit(10000) -or $activeProbe.ExitCode -ne 0){throw 'Normal restart failed.'}
        $activeProbe=$null
    }
    if(!(Test-Path -LiteralPath $retained)){throw 'Normal restarts removed the retained failure.'}
    $results.Add('PASS handled failure survives normal restarts')
    $results | Set-Content -LiteralPath $resultFile
    $results
}finally{
    if($activeProbe -and !$activeProbe.HasExited){Stop-Process -Id $activeProbe.Id -Force}
}
