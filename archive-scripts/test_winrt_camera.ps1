# Test camera via WinRT MediaCapture API (same API the Windows Camera app uses)
Add-Type -AssemblyName System.Runtime.WindowsRuntime

# Helper to await WinRT async operations
function Await-WinRT {
    param([object]$asyncOp, [Type]$resultType)
    $asTask = [WindowsRuntimeSystemExtensions].GetMethod('AsTask', 
        [Type[]]@($asyncOp.GetType())) 
    if (-not $asTask) {
        # Try generic version
        $methods = [WindowsRuntimeSystemExtensions].GetMethods() | Where-Object { 
            $_.Name -eq 'AsTask' -and $_.GetParameters().Count -eq 1 
        }
        foreach ($m in $methods) {
            try {
                if ($m.IsGenericMethod) {
                    $gm = $m.MakeGenericMethod($resultType)
                    $task = $gm.Invoke($null, @($asyncOp))
                } else {
                    $task = $m.Invoke($null, @($asyncOp))
                }
                $task.Wait()
                if ($task.GetType().GetProperty('Result')) {
                    return $task.Result
                }
                return $null
            } catch { continue }
        }
    }
    $task = $asTask.Invoke($null, @($asyncOp))
    $task.Wait()
    return $task.Result
}

Write-Output "=== WinRT Device Enumeration ==="

# Load WinRT types
[Windows.Devices.Enumeration.DeviceInformation, Windows.Devices.Enumeration, ContentType=WindowsRuntime] | Out-Null
[Windows.Media.Capture.MediaCapture, Windows.Media.Capture, ContentType=WindowsRuntime] | Out-Null
[Windows.Media.Capture.MediaCaptureInitializationSettings, Windows.Media.Capture, ContentType=WindowsRuntime] | Out-Null
[Windows.Media.Capture.Frames.MediaFrameSourceGroup, Windows.Media.Capture.Frames, ContentType=WindowsRuntime] | Out-Null

# Enumerate video capture devices
$selector = [Windows.Media.Capture.Frames.MediaFrameSourceGroup]::GetDeviceSelector()
Write-Output "Device selector: $selector"

$asyncOp = [Windows.Devices.Enumeration.DeviceInformation]::FindAllAsync($selector)
$task = [WindowsRuntimeSystemExtensions].GetMethods() | Where-Object { 
    $_.Name -eq 'AsTask' -and $_.IsGenericMethod -and $_.GetParameters().Count -eq 1 
} | ForEach-Object {
    try {
        $gm = $_.MakeGenericMethod([Windows.Devices.Enumeration.DeviceInformationCollection])
        $gm.Invoke($null, @($asyncOp))
    } catch { $null }
} | Where-Object { $_ -ne $null } | Select-Object -First 1

$task.Wait()
$devices = $task.Result

Write-Output "Found $($devices.Count) frame source group(s):"
foreach ($dev in $devices) {
    Write-Output "  Name: $($dev.Name)"
    Write-Output "  ID:   $($dev.Id)"
    Write-Output "  Enabled: $($dev.IsEnabled)"
    Write-Output ""
}

# Try to initialize MediaCapture with each device 
foreach ($dev in $devices) {
    Write-Output "Trying MediaCapture with '$($dev.Name)'..."
    try {
        $groupOp = [Windows.Media.Capture.Frames.MediaFrameSourceGroup]::FromIdAsync($dev.Id)
        $groupTask = [WindowsRuntimeSystemExtensions].GetMethods() | Where-Object { 
            $_.Name -eq 'AsTask' -and $_.IsGenericMethod -and $_.GetParameters().Count -eq 1 
        } | ForEach-Object {
            try {
                $gm = $_.MakeGenericMethod([Windows.Media.Capture.Frames.MediaFrameSourceGroup])
                $gm.Invoke($null, @($groupOp))
            } catch { $null }
        } | Where-Object { $_ -ne $null } | Select-Object -First 1
        $groupTask.Wait()
        $group = $groupTask.Result
        
        if ($group) {
            Write-Output "  Source group: $($group.DisplayName)"
            Write-Output "  Sources: $($group.SourceInfos.Count)"
            foreach ($src in $group.SourceInfos) {
                Write-Output "    - $($src.Id) (Kind=$($src.SourceKind), Type=$($src.MediaStreamType))"
            }

            $settings = New-Object Windows.Media.Capture.MediaCaptureInitializationSettings
            $settings.SourceGroup = $group
            $settings.SharingMode = [Windows.Media.Capture.MediaCaptureSharingMode]::SharedReadOnly
            $settings.MemoryPreference = [Windows.Media.Capture.MediaCaptureMemoryPreference]::Cpu
            $settings.StreamingCaptureMode = [Windows.Media.Capture.StreamingCaptureMode]::Video

            $capture = New-Object Windows.Media.Capture.MediaCapture
            $initOp = $capture.InitializeAsync($settings)
            $initTask = [WindowsRuntimeSystemExtensions].GetMethods() | Where-Object { 
                $_.Name -eq 'AsTask' -and -not $_.IsGenericMethod -and $_.GetParameters().Count -eq 1 
            } | ForEach-Object {
                try { $_.Invoke($null, @($initOp)) } catch { $null }
            } | Where-Object { $_ -ne $null } | Select-Object -First 1
            $initTask.Wait()
            
            if ($initTask.Status -eq 'RanToCompletion') {
                Write-Output "  MediaCapture initialized OK!"
                $frameSources = $capture.FrameSources
                Write-Output "  Active frame sources: $($frameSources.Count)"
                foreach ($kv in $frameSources) {
                    $fs = $kv.Value
                    Write-Output "    Source: $($fs.Info.Id)"
                    Write-Output "    Formats: $($fs.SupportedFormats.Count)"
                    $count = 0
                    foreach ($fmt in $fs.SupportedFormats) {
                        if ($count -lt 5) {
                            $vf = $fmt.VideoFormat
                            $fps = if ($fmt.FrameRate.Denominator -gt 0) { $fmt.FrameRate.Numerator / $fmt.FrameRate.Denominator } else { 0 }
                            Write-Output "      ${($vf.Width)}x${($vf.Height)} @ ${fps} fps ($($fmt.Subtype))"
                        }
                        $count++
                    }
                    if ($count -gt 5) { Write-Output "      ... +$($count - 5) more" }
                }
                $capture.Dispose()
            } else {
                Write-Output "  FAILED: $($initTask.Exception.InnerException.Message)"
            }
        } else {
            Write-Output "  SKIP (null source group)"
        }
    } catch {
        Write-Output "  ERROR: $_"
    }
    Write-Output ""
}

Write-Output "Done."
