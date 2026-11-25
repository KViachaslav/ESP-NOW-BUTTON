# serial-log.ps1 - view ESP32 logs through a USB-UART adapter (no ESP-IDF needed).
#
# Examples:
#   .\tools\serial-log.ps1 -Port COM9
#   .\tools\serial-log.ps1 -Port COM9 -LogFile uart.log
#   .\tools\serial-log.ps1 -Port COM9 -Send LIST,STATUS      # send commands after open
#
# Exit with Ctrl+C. Lines are printed with local time stamps; 115200 8N1,
# DTR/RTS are kept low so the board is not reset by the adapter.

<#
.SYNOPSIS
    Prints ESP32 UART0 log lines with time stamps (115200 8N1).

.DESCRIPTION
    Opens a COM port (USB-UART adapter), prints every received line prefixed with
    the local time, optionally sends console commands after opening and optionally
    appends the same lines to a log file. DTR/RTS stay low, so the board is not
    reset by the adapter. Works without the ESP-IDF environment.

.PARAMETER Port
    COM port name, for example COM9. List them with
    [System.IO.Ports.SerialPort]::GetPortNames()

.PARAMETER Baud
    Baud rate, 115200 by default (CONFIG_ESP_CONSOLE_UART_BAUDRATE).

.PARAMETER Send
    Commands sent to the board right after the port is opened,
    for example LIST,STATUS or RESET.

.PARAMETER LogFile
    Optional file that receives the same time-stamped lines (appended).

.EXAMPLE
    .\tools\serial-log.ps1 -Port COM9

.EXAMPLE
    .\tools\serial-log.ps1 -Port COM9 -Send STATUS -LogFile uart.log
#>

[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$Port,

    [int]$Baud = 115200,

    [string[]]$Send = @(),

    [string]$LogFile
)

$ErrorActionPreference = 'Stop'

$serial = [System.IO.Ports.SerialPort]::new(
    $Port,
    $Baud,
    [System.IO.Ports.Parity]::None,
    8,
    [System.IO.Ports.StopBits]::One)

$serial.NewLine = "`n"
$serial.ReadTimeout = 1000      # ms; on timeout just keep waiting
$serial.WriteTimeout = 1000
$serial.DtrEnable = $false
$serial.RtsEnable = $false

try {
    $serial.Open()
} catch {
    Write-Error "cannot open $Port : $($_.Exception.Message). Check the port name: [System.IO.Ports.SerialPort]::GetPortNames()"
    return
}

Write-Host "opened $Port @ $Baud 8N1, press Ctrl+C to exit" -ForegroundColor Cyan

try {
    foreach ($command in $Send) {
        Start-Sleep -Milliseconds 300
        $serial.WriteLine($command)
        Write-Host ">> $command" -ForegroundColor Yellow
    }

    while ($true) {
        try {
            # ESP-IDF печатает строки через CRLF, а NewLine = LF: убираем хвостовой CR.
            $line = $serial.ReadLine().TrimEnd("`r")
        } catch [System.TimeoutException] {
            continue
        }

        $stamped = '{0:HH:mm:ss.fff}  {1}' -f (Get-Date), $line
        Write-Host $stamped

        if ($LogFile) {
            Add-Content -LiteralPath $LogFile -Value $stamped
        }
    }
} finally {
    $serial.Close()
    $serial.Dispose()
    Write-Host "port $Port closed" -ForegroundColor Cyan
}
