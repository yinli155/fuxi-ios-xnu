#Requires -Version 5.1
<#
.SYNOPSIS
    Record fuxi USB enumeration and, optionally, bytes from one USB serial port.
.DESCRIPTION
    Select a COM port or pair -UsbId with -UsbSerial to wait for a specific
    USB device without knowing its COM number. A timed serial capture fails
    if it records no bytes, while still saving USB events.
.EXAMPLE
    .\usb-serial-log.ps1 -List
.EXAMPLE
    .\usb-serial-log.ps1 -PortName COM9 -BaudRate 115200 -DurationSeconds 60
#>
[CmdletBinding(DefaultParameterSetName = 'Capture')]
param(
    [Parameter(ParameterSetName = 'List', Mandatory = $true)][switch]$List,
    [Parameter(ParameterSetName = 'Capture')][ValidatePattern('^COM[1-9][0-9]{0,4}$')][string]$PortName,
    [Parameter(ParameterSetName = 'Capture')][ValidatePattern('^[0-9a-fA-F]{4}:[0-9a-fA-F]{4}$')][string]$UsbId,
    [Parameter(ParameterSetName = 'Capture')][ValidatePattern('^[A-Za-z0-9_-]{1,64}$')][string]$UsbSerial,
    [Parameter(ParameterSetName = 'Capture')][ValidateRange(50, 4000000)][int]$BaudRate = 115200,
    [Parameter(ParameterSetName = 'Capture')][ValidateRange(0, 86400)][int]$DurationSeconds = 0,
    [Parameter(ParameterSetName = 'Capture')][switch]$Dtr,
    [Parameter(ParameterSetName = 'Capture')][ValidatePattern('^fuxi-r(?:[0-9]{2}|[1-9][0-9]{2})-physical-[0-9a-f]{12}$')]
    [string]$ProbeRun
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
if ([bool]$UsbId -ne [bool]$UsbSerial -or ($UsbId -and $PortName)) {
    throw 'Select -PortName or the pair -UsbId and -UsbSerial.'
}
$serialRequested = [bool]($PortName -or $UsbId)
if ($Dtr -and -not $serialRequested) { throw '-Dtr requires a serial selector.' }
$serialLabel = if ($PortName) { $PortName } else { $UsbId }
$usbParentHint = if ($UsbId) { 'USB\VID_{0}&PID_{1}\{2}' -f ($UsbId.Split(':') + $UsbSerial) }
# After the log, the loader sends the memory-saved data as a second device, HKFVAR-<same id>, with its own COM.
$varParentHint = if ($UsbId -eq '1209:0001' -and $UsbSerial -cmatch '^HKFUXI-[0-9a-f]{32}$') {
    'USB\VID_1209&PID_0001\HKFVAR-' + $UsbSerial.Substring(7) } else { $null }

function Get-UsbSnapshot {
    $found = @{}
    foreach ($device in Get-PnpDevice -PresentOnly) {
        $id = $device.InstanceId
        $hardware = [regex]::Match($id, '(?i)^(?:USB|FTDIBUS)\\VID_([0-9a-f]{4})[&+]PID_([0-9a-f]{4})')
        if (-not $hardware.Success) { continue }
        $vid = $hardware.Groups[1].Value.ToUpperInvariant()
        $pidCode = $hardware.Groups[2].Value.ToUpperInvariant()
        $port = ''
        if ($device.Class -eq 'Ports') {
            $key = "HKLM:\SYSTEM\CurrentControlSet\Enum\$id\Device Parameters"
            $configuredPort = Get-ItemPropertyValue -LiteralPath $key -Name PortName -ErrorAction SilentlyContinue
            if ($configuredPort -match '^COM[1-9][0-9]{0,4}$') { $port = $configuredPort.ToUpperInvariant() }
        }
        $identity = "${vid}:${pidCode}"
        if (-not $port -and $vid -notin @('18D1', '2717', '05C6') -and $identity -ne $UsbId -and
            -not ($ProbeRun -and $serialRequested -and $identity -eq '0000:0002')) { continue }
        $found[$id] = [pscustomobject]@{
            Vid = $vid; Pid = $pidCode; Class = $device.Class; Name = $device.FriendlyName
            Port = $port; Status = $device.Status
            CanOpen = [bool]$port -and -not ($vid -eq '05C6' -and $pidCode -eq '9008')
        }
    }
    return $found
}

function Close-SerialReader($Reader) {
    if ($null -ne $Reader) {
        try { $Reader.Dispose() } catch {}
    }
}

function Open-SerialReader([string]$Port) {
    $reader = [System.IO.Ports.SerialPort]::new($Port, $BaudRate, 'None', 8, 'One')
    try {
        $reader.ReadTimeout = 100
        $reader.WriteTimeout = 8000
        $reader.ReadBufferSize = 65536
        $reader.DtrEnable = $Dtr.IsPresent
        $reader.RtsEnable = $false
        $reader.Open()
        return $reader
    } catch {
        Close-SerialReader $reader
        throw
    }
}

function Test-UsbSerialSelection([string]$InstanceId, $Device, [string]$ParentHint = $usbParentHint) {
    if (-not $Device.CanOpen) { return $false }
    if ($PortName) { return $Device.Port -eq $PortName }
    if (('{0}:{1}' -f $Device.Vid, $Device.Pid) -ne $UsbId) { return $false }
    if ($InstanceId -eq $ParentHint) { return $true }
    # A composite CDC port can have a generated interface ID instead of a USB serial.
    if ($InstanceId -notmatch '^USB\\VID_[0-9A-F]{4}&PID_[0-9A-F]{4}&MI_[0-9A-F]{2}\\') { return $false }
    $parent = Get-PnpDeviceProperty -InstanceId $InstanceId -KeyName 'DEVPKEY_Device_Parent' -ErrorAction SilentlyContinue
    return $null -ne $parent -and $parent.Data -eq $ParentHint
}

if ($List) {
    (Get-UsbSnapshot).Values | Sort-Object Vid, Pid, Port | Format-Table Vid, Pid, Class, Port, Status, Name -AutoSize
    return
}

$project = Split-Path -Parent $PSScriptRoot
$evidence = Join-Path $project 'evidence'
$nonce = $null
$deviceBinding = $null
$usbRoot = $null
$rootFile = $null
$rootAttempted = $false
$uploadParentHint = $null
if ($ProbeRun) {
    if ($PortName -or $DurationSeconds -eq 0) { throw '-ProbeRun requires a bounded capture without a fixed COM.' }
    . (Join-Path $PSScriptRoot 'fuxi-probe-common.ps1')
    $run = Join-Path $evidence $ProbeRun
    $preflight = Read-Evidence (Join-Path $run 'preflight-refreshed.json')
    $nonce = $preflight.run_nonce
    $deviceBinding = $preflight.usb_serial_binding_sha256
    if ($nonce -cnotmatch '^[0-9a-f]{32}$' -or $deviceBinding -cnotmatch '^[0-9a-f]{64}$') {
        throw 'Invalid probe nonce or device binding.'
    }
    if ($UsbId -and ($UsbId -ne '1209:0001' -or $UsbSerial -cne $preflight.usb_log_tag -or -not $Dtr)) {
        throw 'USB logger identity does not match the probe.'
    }
    if ($preflight.Contains('usb_root')) {
        $usbRoot = $preflight.usb_root
        if (-not $UsbId -or -not $Dtr -or $UsbSerial -cnotmatch '^HKFUXI-[0-9a-f]{32}$' -or
            $usbRoot.sha256 -cnotmatch '^[0-9a-f]{64}$' -or $usbRoot.bytes -le 0 -or $usbRoot.bytes -gt 4GB) {
            throw 'Invalid USB RAM upload specification.'
        }
        $uploadParentHint = 'USB\VID_1209&PID_0001\HKFRAM-' + $UsbSerial.Substring(7)
        . (Join-Path $PSScriptRoot 'fuxi-resident-serial.ps1')
    }
    $session = Join-Path $run 'usb'
} else {
    $sessionName = 'usb-serial-{0}-{1}' -f [DateTime]::Now.ToString('yyyyMMdd-HHmmss-fff'), $PID
    $session = Join-Path $evidence $sessionName
}
$null = New-Item -Path $session -ItemType Directory
$events = [IO.StreamWriter]::new((Join-Path $session 'events.jsonl'), $false, [Text.UTF8Encoding]::new($false))
$events.AutoFlush = $true
$clock = [Diagnostics.Stopwatch]::StartNew()

function Write-CaptureEvent([string]$Kind, [System.Collections.IDictionary]$Data) {
    $event = [ordered]@{ at = [DateTimeOffset]::Now.ToString('o'); elapsed_ms = $clock.ElapsedMilliseconds; event = $Kind }
    if ($nonce) { $event.run_nonce = $nonce }
    foreach ($key in $Data.Keys) { $event[$key] = $Data[$key] }
    $events.WriteLine(($event | ConvertTo-Json -Compress))
}

function Get-Sha256Bytes([string]$Text) {
    $hash = [Security.Cryptography.SHA256]::Create()
    try { return ,$hash.ComputeHash([Text.Encoding]::UTF8.GetBytes($Text)) } finally { $hash.Dispose() }
}

function Test-BoundUsbInterface([string]$InstanceId) {
    if ($InstanceId -notmatch '^USB\\VID_[0-9a-f]{4}&PID_[0-9a-f]{4}\\([A-Za-z0-9_-]+)$') { return $false }
    return [BitConverter]::ToString((Get-Sha256Bytes $Matches[1].ToUpperInvariant())).Replace('-', '').ToLowerInvariant() -ceq $deviceBinding
}

function Write-UsbEvent([string]$Kind, [string]$InstanceId, $Device) {
    $reference = [BitConverter]::ToString((Get-Sha256Bytes $InstanceId.ToUpperInvariant()), 0, 8).Replace('-', '')
    $usb = '{0}:{1}' -f $Device.Vid, $Device.Pid
    $physical = $null
    if ($ProbeRun -and $serialRequested -and ($usb -eq '0000:0002' -or $usb -eq $UsbId -or (Test-BoundUsbInterface $InstanceId))) {
        $location = Get-PnpDeviceProperty -InstanceId $InstanceId -KeyName 'DEVPKEY_Device_LocationInfo' -ErrorAction SilentlyContinue
        if ($null -ne $location) { $physical = $location.Data }
    }
    Write-CaptureEvent $Kind @{ usb = $usb; device_ref = $reference; class = $Device.Class; location = $physical
        name = $Device.Name; status = $Device.Status; port = $Device.Port }
    Write-Host ('{0} {1} {2} {3}' -f $Kind, $usb, $Device.Class, $Device.Port)
}

$known = @{}
$boundId = ''
$varReader = $null
$varRaw = $null
$varId = ''
$varPort = ''
$varReceived = 0
$lastVarError = ''
$reader = $null
$raw = $null
$buffer = [byte[]]::new(8192)
$received = 0L
$nextPoll = 0L
$lastScanError = ''
$lastOpenError = ''
$connectedPort = ''
$snapshotRecorded = $false
try {
    if ($usbRoot) {
        $revision = ($ProbeRun -replace '^fuxi-(r[0-9]+)-physical-.*$', '$1')
        $residentFile = Get-FuxiResidentPath $project $revision $usbRoot
        $rootFile = [IO.File]::Open($residentFile, 'Open', 'Read', 'Read')
        if ($rootFile.Length -ne $usbRoot.bytes -or
            (Get-FileHash -Algorithm SHA256 -InputStream $rootFile).Hash.ToLowerInvariant() -cne $usbRoot.sha256) {
            throw 'The USB root does not match the qualified image.'
        }
    }
    Write-CaptureEvent 'start' @{ requested_port = $PortName; requested_usb = $UsbId; baud = $BaudRate; dtr = $Dtr.IsPresent }
    Write-Host "Recording: $session (Ctrl+C to stop)"
    if ($serialRequested) { Write-Host "Waiting for USB-backed $serialLabel ($BaudRate, 8N1)." }
    else { Write-Host 'USB enumeration only; no port will be opened.' }
    while ($DurationSeconds -eq 0 -or $clock.Elapsed.TotalSeconds -lt $DurationSeconds) {
        if ($ProbeRun -and $serialRequested -and (Test-Path -LiteralPath (Join-Path $run 'recovery.json'))) { break }
        if ($clock.ElapsedMilliseconds -ge $nextPoll) {
            $snapshot = $null
            try {
                $snapshot = Get-UsbSnapshot
                $lastScanError = ''
            } catch {
                $reason = $_.Exception.GetBaseException().Message
                if ($reason -ne $lastScanError) {
                    Write-CaptureEvent 'usb_scan_error' @{ reason = $reason }
                    Write-Warning "USB enumeration failed: $reason"
                }
                $lastScanError = $reason
            }
            $nextPoll = $clock.ElapsedMilliseconds + 500

            if ($null -ne $snapshot) {
                foreach ($id in $known.Keys) {
                    if (-not $snapshot.ContainsKey($id)) { Write-UsbEvent 'usb_removed' $id $known[$id] }
                }
                foreach ($id in $snapshot.Keys) {
                    $row = $snapshot[$id]
                    if (-not $known.ContainsKey($id)) { Write-UsbEvent 'usb_present' $id $row }
                    elseif ($row.Port -ne $known[$id].Port -or $row.Status -ne $known[$id].Status -or
                        $row.Class -ne $known[$id].Class) { Write-UsbEvent 'usb_changed' $id $row }
                }
                $known = $snapshot
                if ($nonce -and -not $snapshotRecorded -and @($known.Keys | Where-Object { Test-BoundUsbInterface $_ }).Count) {
                    Write-CaptureEvent 'snapshot_ready' @{ interfaces_seen = $known.Count; bound_usb_seen = $true }
                    $snapshotRecorded = $true
                }

                if ($usbRoot -and -not $rootAttempted -and (Test-Path -LiteralPath (Join-Path $run 'boot-issued.json'))) {
                    $ports = @($known.Keys | Where-Object { $known[$_].Status -eq 'OK' -and
                        (Test-UsbSerialSelection $_ $known[$_] $uploadParentHint) })
                    if ($ports.Count -eq 1) {
                        $issued = Get-Content -LiteralPath (Join-Path $run 'boot-issued.json') -Raw | ConvertFrom-Json
                        if ($issued.run_nonce -cne $nonce -or $issued.image_sha256 -cne $preflight.image_sha256) {
                            throw 'USB root did not match the boot request.'
                        }
                        $port = $known[$ports[0]].Port
                        $writer = $null
                        try { $writer = Open-SerialReader $port }
                        catch {
                            $reason = $_.Exception.GetBaseException().Message
                            if ($reason -ne $lastOpenError) { Write-CaptureEvent 'ram_open_error' @{ port = $port; reason = $reason } }
                            $lastOpenError = $reason
                        }
                        if ($null -ne $writer) {
                            $rootAttempted = $true
                            try {
                                Write-CaptureEvent 'ram_open' @{ port = $port }
                                Send-FuxiRoot $writer $rootFile $usbRoot.bytes $usbRoot.sha256 $session
                            } catch {
                                $reason = $_.Exception.GetBaseException().Message
                                Write-CaptureEvent 'ram_upload_error' @{ reason = $reason }
                                Write-Warning $reason
                            } finally { Close-SerialReader $writer }
                        }
                    }
                }

                if ($null -ne $reader -and (-not $known.ContainsKey($boundId) -or
                    $known[$boundId].Port -ne $connectedPort -or $known[$boundId].Status -ne 'OK')) {
                    Write-CaptureEvent 'serial_closed' @{ port = $connectedPort; reason = 'USB port changed or disappeared' }
                    Close-SerialReader $reader
                    $reader = $null
                }
                if ($serialRequested -and $null -eq $reader) {
                    # Never follow a COM number if Windows later assigns it to another device.
                    if (-not $boundId) {
                        $matches = @($known.Keys | Where-Object { Test-UsbSerialSelection $_ $known[$_] })
                        if ($matches.Count -eq 1) { $boundId = $matches[0] }
                    }
                    if ($boundId -and $known.ContainsKey($boundId)) {
                        $candidate = $known[$boundId]
                        if ($candidate.CanOpen -and $candidate.Status -eq 'OK') {
                            try {
                                $reader = Open-SerialReader $candidate.Port
                            } catch {
                                $reason = $_.Exception.GetBaseException().Message
                                if ($reason -ne $lastOpenError) {
                                    Write-CaptureEvent 'serial_open_error' @{ port = $candidate.Port; reason = $reason }
                                    Write-Warning "$($candidate.Port): $reason"
                                }
                                $lastOpenError = $reason
                            }
                            if ($null -ne $reader) {
                                $lastOpenError = ''
                                $connectedPort = $candidate.Port
                                Write-UsbEvent 'serial_open' $boundId $candidate
                            }
                        }
                    }
                }
                if ($varParentHint) {
                    if ($null -ne $varReader -and (-not $known.ContainsKey($varId) -or
                        $known[$varId].Port -ne $varPort -or $known[$varId].Status -ne 'OK')) {
                        Write-CaptureEvent 'var_closed' @{ port = $varPort; reason = 'USB port changed or disappeared' }
                        Close-SerialReader $varReader
                        $varReader = $null
                    }
                    if ($null -eq $varReader) {
                        $varMatches = @($known.Keys | Where-Object { $known[$_].Status -eq 'OK' -and
                            (Test-UsbSerialSelection $_ $known[$_] $varParentHint) })
                        if ($varMatches.Count -eq 1) {
                            try {
                                $varReader = Open-SerialReader $known[$varMatches[0]].Port
                                $varId = $varMatches[0]
                                $varPort = $known[$varId].Port
                                $lastVarError = ''
                                Write-UsbEvent 'var_open' $varId $known[$varId]
                            } catch {
                                $reason = $_.Exception.GetBaseException().Message
                                if ($reason -ne $lastVarError) {
                                    Write-CaptureEvent 'var_open_error' @{ port = $known[$varMatches[0]].Port; reason = $reason }
                                }
                                $lastVarError = $reason
                            }
                        }
                    }
                }
            }
        }

        if ($null -ne $varReader) {
            $varCount = 0
            try {
                $varCount = $varReader.Read($buffer, 0, $buffer.Length)
            } catch [TimeoutException] {
            } catch [System.Management.Automation.PipelineStoppedException] {
                throw
            } catch {
                Write-CaptureEvent 'var_closed' @{ port = $varPort; reason = $_.Exception.GetBaseException().Message }
                Close-SerialReader $varReader
                $varReader = $null
            }
            if ($varCount -gt 0) {
                if ($null -eq $varRaw) {
                    $varRaw = [IO.File]::Open((Join-Path $session 'var-serial.log'), 'CreateNew', 'Write', 'Read')
                }
                $varRaw.Write($buffer, 0, $varCount)
                $varRaw.Flush()
                Write-CaptureEvent 'var_rx' @{ port = $varPort; offset = $varReceived; length = $varCount }
                $varReceived += $varCount
            }
        }
        if ($null -eq $reader) { if ($null -eq $varReader) { Start-Sleep -Milliseconds 100 }; continue }
        try {
            $count = $reader.Read($buffer, 0, $buffer.Length)
        } catch [TimeoutException] {
            continue
        } catch [System.Management.Automation.PipelineStoppedException] {
            throw
        } catch {
            Write-CaptureEvent 'serial_closed' @{ port = $connectedPort; reason = $_.Exception.GetBaseException().Message }
            Close-SerialReader $reader
            $reader = $null
            continue
        }
        if ($count -eq 0) { Start-Sleep -Milliseconds 30; continue }
        if ($null -eq $raw) {
            $raw = [IO.File]::Open((Join-Path $session 'serial.log'), 'CreateNew', 'Write', 'Read')
        }
        $raw.Write($buffer, 0, $count)
        $raw.Flush()
        Write-CaptureEvent 'serial_rx' @{ port = $connectedPort; offset = $received; length = $count }
        $received += $count
    }
} finally {
    Close-SerialReader $reader
    Close-SerialReader $varReader
    if ($null -ne $rootFile) { $rootFile.Dispose() }
    if ($null -ne $raw) { $raw.Dispose() }
    if ($null -ne $varRaw) { $varRaw.Dispose() }
    try { Write-CaptureEvent 'stop' @{ bytes_received = $received; var_bytes_received = $varReceived } } finally { $events.Dispose() }
}

if ($serialRequested -and $DurationSeconds -gt 0 -and $received -eq 0) {
    $reason = if (-not $boundId) { "USB serial port $serialLabel was not detected." }
        elseif (-not $connectedPort) { "Could not open USB serial port $serialLabel." }
        else { "No bytes received from USB serial port $connectedPort." }
    throw "$reason See $(Join-Path $session 'events.jsonl')"
}
