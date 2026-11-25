# capture-wake.ps1 - capture logs from a COM port that comes and goes
# (ESP32 deep sleep turns the USB-Serial/JTAG peripheral off between wakeups).
#
# Examples:
#   .\tools\capture-wake.ps1 -Port COM9 -Seconds 60
#   .\tools\capture-wake.ps1 -Port COM9 -Seconds 60 -LogFile wake.log
#
# The script reopens the port as soon as it disappears, so every wakeup window
# is caught. DTR/RTS stay low: the board is not reset. No ESP-IDF needed.

<#
.SYNOPSIS
    Captures log lines from a port that disappears between deep-sleep wakeups.

.DESCRIPTION
    Opens @Port, prints every received line with a local time stamp, and reopens
    the port when the device drops off the bus (deep sleep). Runs for -Seconds
    and optionally writes the same lines to -LogFile. A line
    "--- session N opened/closed ---" marks each wakeup window.

.PARAMETER Port
    COM port name, for example COM9. List them with
    [System.IO.Ports.SerialPort]::GetPortNames()

.PARAMETER Baud
    Baud rate, 115200 by default (CDC ignores it, UART0 uses it).

.PARAMETER Seconds
    How long to capture, seconds (60 by default).

.PARAMETER PollMs
    How often to try to reopen the port, milliseconds (50 by default).
    Deep-sleep wakeup windows can be 40-250 ms long; lower values catch more,
    higher values are gentler on the USB stack.

.PARAMETER LogFile
    Optional file that receives the same time-stamped lines.

.EXAMPLE
    .\tools\capture-wake.ps1 -Port COM9 -Seconds 60 -LogFile wake.log
#>

[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$Port,

    [int]$Baud = 115200,

    [int]$Seconds = 60,

    [int]$PollMs = 50,

    [string]$LogFile
)

$ErrorActionPreference = 'Stop'

$end = (Get-Date).AddSeconds($Seconds)
$lines = [System.Collections.Generic.List[string]]::new()
$lines.Add(('--- capture start {0:HH:mm:ss.fff}, port {1} ---' -f (Get-Date), $Port))
$sessions = 0
$skipped = 0

while ((Get-Date) -lt $end) {
    $serial = $null
    try {
        $serial = [System.IO.Ports.SerialPort]::new(
            $Port,
            $Baud,
            [System.IO.Ports.Parity]::None,
            8,
            [System.IO.Ports.StopBits]::One)
        $serial.NewLine = "`n"
        $serial.ReadTimeout = 300       # ms; on timeout keep waiting
        $serial.DtrEnable = $false
        $serial.RtsEnable = $false
        $serial.Open()
    } catch {
        if ($serial) { $serial.Dispose() }
        $skipped++
        Start-Sleep -Milliseconds $PollMs
        continue
    }

    $sessions++
    $opened = '--- session {0} opened {1:HH:mm:ss.fff} ---' -f $sessions, (Get-Date)
    $lines.Add($opened)
    Write-Host $opened -ForegroundColor Cyan

    try {
        while ((Get-Date) -lt $end) {
            try {
                # ESP-IDF печатает CRLF, NewLine = LF: убираем хвостовой CR.
                $line = $serial.ReadLine().TrimEnd("`r")
            } catch [System.TimeoutException] {
                continue
            }

            $stamped = '{0:HH:mm:ss.fff}  {1}' -f (Get-Date), $line
            $lines.Add($stamped)
            Write-Host $stamped
        }
    } catch {
        # Device went to deep sleep (or was re-enumerated): reopen below.
    } finally {
        try { if ($serial.IsOpen) { $serial.Close() } } catch { }
        $serial.Dispose()
        $closed = '--- session {0} closed {1:HH:mm:ss.fff} ---' -f $sessions, (Get-Date)
        $lines.Add($closed)
        Write-Host $closed -ForegroundColor Cyan
    }

    Start-Sleep -Milliseconds $PollMs
}

$lines.Add(('--- capture end {0:HH:mm:ss.fff} ---' -f (Get-Date)))
if ($LogFile) {
    $lines | Out-File -Encoding utf8 -LiteralPath $LogFile
}
Write-Host ('sessions: {0}, open failures: {1}, lines: {2}' -f $sessions, $skipped, $lines.Count) -ForegroundColor Yellow
