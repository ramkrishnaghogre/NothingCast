# Run this in an Administrator PowerShell window to allow NothingCast Receiver through Windows Firewall
$exe = "E:\Projects\NothingCast\windows\build\Release\NothingCastReceiver.exe"

Remove-NetFirewallRule -DisplayName "NothingCast Receiver*" -ErrorAction SilentlyContinue

New-NetFirewallRule -DisplayName "NothingCast Receiver (TCP Control)" `
    -Direction Inbound -Protocol TCP -LocalPort 47820 -Program $exe -Action Allow -Profile Private,Public

New-NetFirewallRule -DisplayName "NothingCast Receiver (UDP Discovery)" `
    -Direction Inbound -Protocol UDP -LocalPort 47819 -Program $exe -Action Allow -Profile Private,Public

New-NetFirewallRule -DisplayName "NothingCast Receiver (UDP Media)" `
    -Direction Inbound -Protocol UDP -LocalPort 47821 -Program $exe -Action Allow -Profile Private,Public

Write-Host "NothingCast Receiver firewall rules added." -ForegroundColor Green
