<#
.SYNOPSIS
    Replays the exchange files against the PowerShell reference. Needs no LokProgrammer.

.DESCRIPTION
    Each .txt file in this folder is replayed against a stand-in for the serial port, which checks every byte sent and answers with the file's. A wait with Start-Sleep must be a silence in the file.
    Each file in broken/ must fail. The file format is in README.md.

    Two more checks: -WhatIf must open no port, and an error at the prompt must stop a routine instead of repeating forever.

.OUTPUTS
    One line per check. Exit code 1 if any failed.

.EXAMPLE
    .\exchanges\Test-Reference.ps1
#>
[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'

# The module as it was imported at the prompt, if it was: this script loads it anew and removes it, so it is put back at the end.
$imported = (Get-Command Invoke-LokProgrammer -ErrorAction Ignore).Module

Import-Module $PSScriptRoot/../scripts/LokProgrammer.psm1 -Force

# The stand-in for the serial port. In C#, because PowerShell treats an error of a .NET method, which a real port raises, differently from one thrown in PowerShell.
if (-not ('LokExchangePort' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;

public class LokExchangePort {
    // The file's steps: '>' for bytes the host sends, '<' for bytes the device answers, 's' for a silence.
    public List<char> Kinds = new List<char>();
    public List<byte[]> Bytes = new List<byte[]>();
    public List<int> Ms = new List<int>();
    public List<int> Lines = new List<int>();

    public int ReadTimeout = 3000;
    public bool Closed;
    public string Mismatch;
    int step, position;

    // The port of the file being replayed, for the stand-in of Start-Sleep.
    public static LokExchangePort Current;

    public void Add(char kind, byte[] bytes, int ms, int line) { Kinds.Add(kind); Bytes.Add(bytes); Ms.Add(ms); Lines.Add(line); }

    public bool Finished { get { return step == Kinds.Count; } }
    public string Where { get { return Finished ? "the end" : "line " + Lines[step]; } }

    public void Write(byte[] buffer, int offset, int count) {
        string sent = BitConverter.ToString(buffer, offset, count).Replace('-', ' ');

        if (Finished || Kinds[step] != '>' || BitConverter.ToString(Bytes[step]).Replace('-', ' ') != sent) {
            if (Mismatch == null) { Mismatch = Where + ": sent " + sent; }
            throw new InvalidOperationException(Mismatch);
        }

        step++;
    }

    // A real port waits for its timeout; this one only counts the time off the file's silence.
    public int ReadByte() {
        if (!Finished && Kinds[step] == 's') {
            if (ReadTimeout <= Ms[step]) {
                Ms[step] -= ReadTimeout;
                if (Ms[step] == 0) { step++; }
                throw new TimeoutException("Nothing arrived.");
            }

            // The wait is longer than the silence: it gets the bytes after it.
            step++;
        }

        if (Finished || Kinds[step] != '<') {
            if (Mismatch == null) { Mismatch = Where + ": waited " + ReadTimeout + " ms for bytes the file does not have"; }
            throw new TimeoutException(Mismatch);
        }

        int b = Bytes[step][position++];

        if (position == Bytes[step].Length) { step++; position = 0; }

        return b;
    }

    // A tool's own wait, with no read: the file writes it as a silence.
    public void Sleep(int ms) {
        if (!Finished && Kinds[step] == 's' && ms >= Ms[step]) { step++; return; }
        if (Mismatch == null) { Mismatch = Where + ": slept " + ms + " ms, which the file has no silence for"; }
        throw new InvalidOperationException(Mismatch);
    }

    public void Close() { Closed = true; }
}
'@
}

# The tools wait for the track. The stand-in counts that wait off the file's silence.
function Start-Sleep {
    param($Seconds, $Milliseconds)

    [LokExchangePort]::Current.Sleep([int] (1000 * $Seconds + $Milliseconds))
}

# Reads one exchange file: its requests, and the port that plays its bytes.
function Read-Exchange {
    param([string] $Path)

    $port = [LokExchangePort]::new()
    $requests = [System.Collections.Generic.List[object]]::new()
    $number = 0
    $count = $null

    foreach ($text in [System.IO.File]::ReadAllLines($Path)) {
        $number++
        $line = ($text -replace '#.*$', '').Trim()

        if (-not $line) {
            continue
        }

        $word, $rest = $line -split ' ', 2

        switch ($word) {
            'source' { }
            'count' { $count = [Convert]::ToInt32($rest, 16) }
            'request' {
                $requests.Add([pscustomobject] @{ Text = $rest; Count = $count; Result = $null })
                $count = $null
            }
            'result' { $requests[$requests.Count - 1].Result = $rest }
            'silence' { $port.Add('s', $null, $rest, $number) }
            { $_ -eq '>' -or $_ -eq '<' } { $port.Add($word, (ConvertFrom-Hex $rest), 0, $number) }
            default { throw "line ${number}: unknown word '$word'" }
        }
    }

    return [pscustomobject] @{ Port = $port; Requests = $requests }
}

function ConvertFrom-Hex {
    param([string] $Text)

    return , [byte[]] ($Text -split ' ' | ForEach-Object { [Convert]::ToByte($_, 16) })
}

# Carries out one request and puts its answer in the words of a result line.
function Invoke-Request {
    param([string] $Text, $Session)

    $job, $rest = $Text -split ' ', 2

    switch ($job) {
        'open' {
            Invoke-LokProgrammer -Session (Invoke-LokProgrammer -Port TEST) -Close
            return 'done'
        }
        'query' {
            $answers = Invoke-LokProgrammer -Session $Session -Query
            return ($answers | ForEach-Object { [BitConverter]::ToString($_).Replace('-', ' ') }) -join ', '
        }
        'track' {
            $mode, $current = $rest -split ' '

            if ($current) {
                Invoke-LokProgrammer -Session $Session -Track $mode -Current $current
            } else {
                Invoke-LokProgrammer -Session $Session -Track $mode
            }

            return 'done'
        }
        'acknowledgement' {
            Invoke-LokProgrammer -Session $Session -Acknowledgement
            return 'done'
        }
        'dcc' {
            # Mode, then per frame: repeat count, listening window, packet.
            $mode, $list = $rest -split ' ', 2
            $frames = foreach ($entry in $list -split ', ') {
                $repeat, $window, $packet = $entry -split ' ', 3
                @{ Repeat = [int] $repeat; Window = [int] $window; Packet = ConvertFrom-Hex $packet }
            }
            $acks = Write-LokPacket $Session -Dcc -Mode $mode -Frame $frames
            return ($acks | ForEach-Object { if ($null -eq $_) { 'none' } elseif ($_) { 'yes' } else { 'no' } }) -join ' '
        }
        'motorola' {
            Write-LokPacket $Session -Motorola -Packet (ConvertFrom-Hex $rest)
            return 'done'
        }
        'main-packet' {
            # Per packet: repeat count, packet.
            $packets = foreach ($entry in $rest -split ', ') {
                $repeat, $packet = $entry -split ' ', 2
                @{ Repeat = [int] $repeat; Packet = ConvertFrom-Hex $packet }
            }
            Invoke-LokProgrammer -Session $Session -MainPacket $packets
            return 'done'
        }
        'read-cv' {
            $row = & $PSScriptRoot/../tools/Get-DccDecoder.ps1 -Port TEST -Cv $rest
            return '{0} {1}' -f $row.Value, $(if ($row.Confirmed) { 'confirmed' } else { 'unconfirmed' })
        }
        'write-cv' {
            # Pairs of a CV and its value, written in one call.
            $pairs = $rest -split ', '
            $cvs = $pairs | ForEach-Object { ($_ -split ' ')[0] }
            $values = $pairs | ForEach-Object { ($_ -split ' ')[1] }
            $rows = & $PSScriptRoot/../tools/Set-DccDecoder.ps1 -Port TEST -Cv $cvs -Value $values
            $words = foreach ($row in $rows) {
                $check = if ($null -eq $row.Confirmed) { 'unchecked' } elseif ($row.Confirmed) { 'confirmed' } else { 'unconfirmed' }
                '{0} {1}' -f $(if ($row.Acknowledged) { 'acknowledged' } else { 'unacknowledged' }), $check
            }
            return $words -join ', '
        }
        'set-track' {
            $mode, $current = $rest -split ' '

            if ($current) {
                & $PSScriptRoot/../tools/Set-DccTrack.ps1 -Port TEST $mode -Current $current
            } else {
                & $PSScriptRoot/../tools/Set-DccTrack.ps1 -Port TEST $mode
            }

            return 'done'
        }
        'set-multi-function' {
            # Address and speed, then optionally a direction, then optionally "functions" and the ones that are on.
            $words = @($rest -split ' ')
            $arguments = @{ Port = 'TEST'; MultiFunction = [int] $words[0]; Speed = [int] $words[1] }

            if ($words.Count -gt 2 -and $words[2] -ne 'functions') {
                $arguments.Direction = $words[2]
            }

            $list = [array]::IndexOf($words, 'functions')

            if ($list -ge 0) {
                $arguments.Function = [int[]] @($words | Select-Object -Skip ($list + 1))
            }

            & $PSScriptRoot/../tools/Set-DccDecoder.ps1 @arguments
            return 'done'
        }
        'set-accessory' {
            $address, $position = $rest -split ' '
            & $PSScriptRoot/../tools/Set-DccDecoder.ps1 -Port TEST -Accessory $address -Position $position
            return 'done'
        }
        default { throw "Unknown request '$job'." }
    }
}

# Replays one file; returns what went wrong, or nothing.
function Test-Exchange {
    param([string] $Path)

    $exchange = Read-Exchange $Path
    $port = $exchange.Port
    [LokExchangePort]::Current = $port

    # The tools open their port themselves: hand them this one, inside the module.
    & (Get-Module LokProgrammer) { param($Port) $script:TestPort = $Port } $port

    $session = [pscustomobject] @{ Serial = $port; Sequence = 0 }

    foreach ($request in $exchange.Requests) {
        # Closed until a tool opens it, so that a tool refusing before the port opens leaves nothing to close.
        $port.Closed = $true

        if ($null -ne $request.Count) {
            $session.Sequence = $request.Count
        }

        try {
            $result = Invoke-Request $request.Text $session
        } catch {
            $result = "error $($_.Exception.Message)"
        }

        if ($port.Mismatch) {
            return $port.Mismatch
        }

        # An error's result line holds a part of its message; any other result is compared whole.
        $wanted = $request.Result

        if ($wanted -like 'error *') {
            $same = $result -like 'error *' -and $result.Contains($wanted.Substring(6))
        } else {
            $same = $result -eq $wanted
        }

        if (-not $same) {
            return "$($request.Text): '$result', not '$wanted'"
        }

        # Whatever opens the port closes it, however it ends.
        if ($request.Text -match '^(open$|read-cv|write-cv|set-)' -and -not $port.Closed) {
            return "$($request.Text): the port was left open"
        }
    }

    if (-not $port.Finished) {
        return "stopped before $($port.Where)"
    }
}

$failed = 0

function Write-Check {
    param([string] $Name, [string] $Problem)

    if ($Problem) {
        $script:failed++
        "FAILED  ${Name}: $Problem"
    } else {
        "ok      $Name"
    }
}

# A prompt has no try around a call. A port that was never opened must give one error there, and end.
# It runs in a PowerShell of its own, beside the replays, and is stopped after 20 s if it does not end.
$prompt = @"
Import-Module '$((Resolve-Path $PSScriptRoot/../scripts/LokProgrammer.psm1).Path.Replace("'", "''"))'
`$session = [pscustomobject] @{ Serial = [System.IO.Ports.SerialPort]::new('TEST'); Sequence = 0 }
Invoke-LokProgrammer -Session `$session -Track Off
"@
$start = [System.Diagnostics.ProcessStartInfo]::new()
$start.FileName = (Get-Process -Id $PID).Path
$start.Arguments = '-NoProfile -ExecutionPolicy Bypass -EncodedCommand ' + [Convert]::ToBase64String([System.Text.Encoding]::Unicode.GetBytes($prompt))
$start.UseShellExecute = $false
$start.CreateNoWindow = $true
$start.RedirectStandardError = $true
$start.RedirectStandardOutput = $true
$child = [System.Diagnostics.Process]::Start($start)
$childOutput = $child.StandardOutput.ReadToEndAsync()
$childError = $child.StandardError.ReadToEndAsync()

try {
    # The stand-in takes the place of the real port for the tools.
    & (Get-Module LokProgrammer) {
        function script:Connect-LokPort {
            $script:TestPort.Closed = $false
            [pscustomobject] @{ Serial = $script:TestPort; Sequence = 0 }
        }
    }

    foreach ($file in Get-ChildItem $PSScriptRoot -Filter *.txt) {
        Write-Check $file.Name (Test-Exchange $file.FullName)
    }

    foreach ($file in Get-ChildItem $PSScriptRoot/broken -Filter *.txt) {
        $problem = Test-Exchange $file.FullName
        Write-Check "broken/$($file.Name) is refused" $(if (-not $problem) { 'it passed' })
    }

    # -WhatIf: the port has no steps, so any byte sent is an error, and a port opened is closed at the end.
    $port = [LokExchangePort]::new()
    & (Get-Module LokProgrammer) { param($Port) $script:TestPort = $Port } $port

    try {
        $row = & $PSScriptRoot/../tools/Set-DccDecoder.ps1 -Port TEST -Cv 29 -Value 6 -WhatIf
        $problem = if ($row) { 'it returned a row' } elseif ($port.Closed -or $port.Mismatch) { 'it opened the port' }
    } catch {
        $problem = $_.Exception.Message
    }

    Write-Check 'Set-DccDecoder.ps1 -WhatIf opens no port' $problem

    # Every module function a tool calls, by the names the module exports.
    $routines = (Get-Module LokProgrammer).ExportedFunctions.Keys
    $calls = foreach ($tool in Get-ChildItem $PSScriptRoot/../tools/*.ps1) {
        $syntax = [System.Management.Automation.Language.Parser]::ParseFile($tool.FullName, [ref] $null, [ref] $null)

        foreach ($call in $syntax.FindAll({ $args[0] -is [System.Management.Automation.Language.CommandAst] }, $true)) {
            if ($call.GetCommandName() -in $routines) {
                [pscustomobject] @{ Tool = $tool.Name; Name = $call.GetCommandName() }
            }
        }
    }

    $others = @($calls | Where-Object Name -ne 'Invoke-LokProgrammer' | ForEach-Object { "$($_.Tool) calls $($_.Name)" })
    $problem = if (-not $calls) { 'no call was found at all' } else { $others -join ', ' }
    Write-Check 'the tools call no routine but Invoke-LokProgrammer' $problem

    if (-not $child.WaitForExit(20000)) {
        $problem = 'still running after 20 s'
    } elseif ("$($childOutput.Result)$($childError.Result)" -notmatch '"Write"') {
        $problem = "it did not report the closed port: $($childOutput.Result)$($childError.Result)"
    } else {
        $problem = $null
    }

    Write-Check 'an error at the prompt ends the routine' $problem
} finally {
    if (-not $child.HasExited) {
        $child.Kill()
    }

    Remove-Module LokProgrammer

    if ($imported) {
        Import-Module $imported.Path -Global
    }
}

exit [int] ($failed -gt 0)
