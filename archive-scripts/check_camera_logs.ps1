Get-WinEvent -LogName 'Microsoft-Windows-Camera/Analytic' -MaxEvents 10 2>$null
Get-WinEvent -LogName 'Microsoft-Windows-Camera/Operational' -MaxEvents 10 2>$null

# Check general system errors
Get-WinEvent -LogName System -MaxEvents 20 | Where-Object {
    $_.ProviderName -match 'Camera|FrameServer|IPU|AVStream' 
} | Format-List TimeCreated, ProviderName, Id, Message
