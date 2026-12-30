# Run this in an Administrator PowerShell window to allow NothingCast Receiver through Windows Firewall
param(
    [string]$ExePath = "$PSScriptRoot\build\Release\NothingCastReceiver.exe"
)

Remove-NetFirewallRule -DisplayName "NothingCast*" -ErrorAction SilentlyContinue

New-NetFirewallRule -DisplayName "NothingCast Receiver (TCP Control & Media)" `
    -Direction Inbound -Protocol TCP -LocalPort 47820,47821 -Program $ExePath -Action Allow -Profile Private,Public

New-NetFirewallRule -DisplayName "NothingCast Receiver (UDP Discovery)" `
    -Direction Inbound -Protocol UDP -LocalPort 47819 -Program $ExePath -Action Allow -Profile Private,Public

Write-Host "NothingCast Receiver firewall rules added for: $ExePath" -ForegroundColor Green
