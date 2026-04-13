# Check camera privacy settings
Write-Output "=== Camera Privacy Settings ==="
$regPath = "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\CapabilityAccessManager\ConsentStore\webcam"
$globalValue = (Get-ItemProperty -Path $regPath -Name "Value" -ErrorAction SilentlyContinue).Value
Write-Output "Global camera access: $globalValue"

# Desktop app access
$desktopPath = "$regPath\NonPackaged"
if (Test-Path $desktopPath) {
    $desktopValue = (Get-ItemProperty -Path $desktopPath -Name "Value" -ErrorAction SilentlyContinue).Value
    Write-Output "Desktop app camera access: $desktopValue"
} else {
    Write-Output "Desktop app path not found"
}

# List camera capability entries
Write-Output "`n=== Camera Access Entries ==="
Get-ChildItem -Path $regPath -ErrorAction SilentlyContinue | ForEach-Object {
    $name = $_.PSChildName
    $val = (Get-ItemProperty -Path $_.PSPath -Name "Value" -ErrorAction SilentlyContinue).Value
    Write-Output "  $name = $val"
}

# Also check HKCU
Write-Output "`n=== HKCU Camera Settings ==="
$hkcuPath = "HKCU:\SOFTWARE\Microsoft\Windows\CurrentVersion\CapabilityAccessManager\ConsentStore\webcam"
if (Test-Path $hkcuPath) {
    $hkcuValue = (Get-ItemProperty -Path $hkcuPath -Name "Value" -ErrorAction SilentlyContinue).Value
    Write-Output "HKCU camera access: $hkcuValue"
    Get-ChildItem -Path $hkcuPath -ErrorAction SilentlyContinue | ForEach-Object {
        $name = $_.PSChildName
        $val = (Get-ItemProperty -Path $_.PSPath -Name "Value" -ErrorAction SilentlyContinue).Value
        Write-Output "  $name = $val"
    }
} else {
    Write-Output "HKCU path not found"
}

# Check if FrameServer is running NOW (maybe Camera app left it running)
Write-Output "`n=== FrameServer Status ==="
Get-Service FrameServer, FrameServerMonitor -ErrorAction SilentlyContinue | Select-Object Name, Status | Format-Table -AutoSize

# Check frame server event triggers
Write-Output "`n=== FrameServer Service Config ==="
sc.exe qtriggerinfo FrameServer 2>&1
