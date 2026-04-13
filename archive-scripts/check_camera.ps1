# Check recent system events 
$events = Get-WinEvent -FilterHashtable @{LogName='System'; StartTime=(Get-Date).AddHours(-1)} -MaxEvents 100 -ErrorAction SilentlyContinue
foreach ($e in $events) {
    if ($e.Message -match 'camera|ipu|avstream|frame|int34|video|ov08|sensor') {
        Write-Output "$($e.TimeCreated) [$($e.ProviderName)] $($e.LevelDisplayName): $($e.Message.Substring(0, [Math]::Min(200, $e.Message.Length)))"
    }
}

# Check if Windows Camera app is installed
Write-Output "`n=== Camera App ==="
Get-AppxPackage *WindowsCamera* | Select-Object Name, Version, Status | Format-List

# Check camera driver details
Write-Output "`n=== INT3480 Driver ==="
Get-PnpDevice -InstanceId 'DISPLAY\INT3480\*' | Get-PnpDeviceProperty -KeyName 'DEVPKEY_Device_DriverVersion','DEVPKEY_Device_DriverDate','DEVPKEY_Device_DriverInfPath','DEVPKEY_Device_Service','DEVPKEY_Device_Problem','DEVPKEY_Device_ProblemCode' | Format-Table KeyName, Data -AutoSize

# Check if any camera device has problems
Write-Output "`n=== Camera Devices Status ==="
Get-PnpDevice | Where-Object { $_.Class -eq 'Camera' -or $_.Class -eq 'Image' -or $_.FriendlyName -match 'camera|webcam|sensor' } | Select-Object Status, Class, FriendlyName, InstanceId | Format-Table -AutoSize

# Check FrameServer related services
Write-Output "`n=== Frame Server ==="
Get-Service -Name 'FrameServer*' -ErrorAction SilentlyContinue | Select-Object Name, Status, StartType | Format-Table -AutoSize

# Check if intel IPU6 firmware is loaded
Write-Output "`n=== IPU6 Driver Files ==="
Get-PnpDevice -InstanceId 'DISPLAY\INT3480\*' | Get-PnpDeviceProperty -KeyName 'DEVPKEY_Device_DriverInfPath' -ErrorAction SilentlyContinue
$drvQuery = driverquery /v /fo csv 2>&1 | ConvertFrom-Csv | Where-Object { $_.'Display Name' -match 'camera|ipu|avstream|int3480' -or $_.'Module Name' -match 'camera|ipu|int3480' }
$drvQuery | Format-Table 'Display Name', 'Module Name', 'Driver Type', State -AutoSize
