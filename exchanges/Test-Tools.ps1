<#
.SYNOPSIS
    Tests the tools against a simulated LokProgrammer and decoder. Needs no LokProgrammer.

.DESCRIPTION
    The exchange files (Test-Reference.ps1) check every byte of short jobs; a read of 256 CVs would be unreadable
    that way. This script runs the tools against a stand-in that behaves as protocol.md says, with a decoder on its
    tracks: it keeps the track's state, answers service-mode packets from a CV memory, records what goes out on the
    main track, and fails on anything it does not know. What it cannot show is how a real device and decoder behave.

    The tools are run with -Port TEST; a test that opens any other port fails, so no test can reach a real device.
    Start-Sleep does nothing here: the simulator needs no time.

.OUTPUTS
    One line per check. Exit code 1 if any failed.

.EXAMPLE
    .\exchanges\Test-Tools.ps1
#>
[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'

# The module as it was imported at the prompt, if it was: this script loads it anew and removes it, so it is put back at the end.
$imported = (Get-Command Invoke-LokProgrammer -ErrorAction Ignore).Module

Import-Module $PSScriptRoot/../scripts/LokProgrammer.psm1 -Force

# The stand-in: the device with its track and a decoder, and one port per opening. In C#, as in Test-Reference.ps1.
if (-not ('LokSimDevice' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Threading;

public class LokSimDevice {
    // The decoder: CV 1 to 256, and pages of CV 257 to 512 behind CV 31 and 32.
    public Dictionary<int, byte> Cv = new Dictionary<int, byte>();
    public Dictionary<string, Dictionary<int, byte>> Pages = new Dictionary<string, Dictionary<int, byte>>();
    public HashSet<int> ReadOnly = new HashSet<int>();    // a write leaves them as they are
    public HashSet<int> Silent = new HashSet<int>();      // they never answer
    public bool Present = true;                           // false: nothing on either track
    public bool Cv1ClearsLong;                            // writing CV 1 clears CV 29 bit 5
    public List<string> Writes = new List<string>();      // every write: "3=10", paged "16/0:300=1"
    Dictionary<int, byte> factory;

    // The track.
    public int Mode;                  // 0 off, 1 main, 2 programming
    public int Limit;                 // mA
    public bool Tripped;              // overcurrent
    public bool AckDetection;
    public int IdleLoad = 10;         // mA a decoder at rest draws: only a limit of 0 trips
    public int MotorLoad = 10;        // mA while a speed step drives it
    public int TripAfter;             // packet frames carried above the limit before the trip
    bool packetSent, moving;
    int overloaded;

    // The record.
    public List<string> Sent = new List<string>();        // each main-track frame: repeat count and packet
    public string Repeating;                              // the main-track packet left on the track
    public string Fault;                                  // the first thing no tool should do
    public int Opens;

    // For interruption tests: at this main-track frame, counted from 1, Write waits for Release.
    public int HoldAt;
    public int HoldAtFrame;                               // the same, at this frame of any kind, as Frames counts
    bool hold;
    public ManualResetEvent Held = new ManualResetEvent(false);
    public ManualResetEvent Release = new ManualResetEvent(false);

    // Frames written; from UnplugAfter on, writing fails, as when the cable comes out.
    public int Frames;
    public int UnplugAfter = -1;

    // Only half of this frame goes out, without an error, as when a SerialPort write times out. The device takes the next frame as its rest.
    public int TornAt;
    public bool Torn;
    public bool CloseFails;                               // closing the port throws

    // Time, moved on by the Start-Sleep stand-in: the tools keep the track off at least 1 s before switching it on.
    public int Clock;
    int offAt = -100000;
    int stoppedAt = -100000;
    public List<int> OffTimes = new List<int>();          // at each switch-on, how long the track had been off
    public void Advance(int ms) { Clock += ms; }
    public static LokSimDevice Current;

    LokSimPort port;
    public bool PortOpen { get { return port != null && !port.Closed; } }

    public LokSimDevice() {
        for (int n = 1; n <= 256; n++) { Cv[n] = (byte)(n * 7 % 251); }

        Cv[1] = 3; Cv[7] = 105; Cv[8] = 151; Cv[15] = 0; Cv[16] = 0; Cv[17] = 195; Cv[18] = 232; Cv[19] = 0; Cv[20] = 0;
        Cv[29] = 14; Cv[31] = 16; Cv[32] = 0;

        for (int page = 0; page <= 1; page++) {
            Dictionary<int, byte> cvs = new Dictionary<int, byte>();

            for (int n = 257; n <= 512; n++) { cvs[n] = (byte)((n + page * 3) % 253); }

            Pages["16/" + page] = cvs;
        }

        factory = new Dictionary<int, byte>(Cv);
    }

    // One opening at a time, as a serial port allows.
    public LokSimPort Open() {
        if (PortOpen) { Report("the port was opened while it was open"); }
        Opens++;
        port = new LokSimPort(this);
        return port;
    }

    public void Report(string problem) {
        // Empty as well as null: PowerShell stores a $null as an empty string, and a cleared Fault must record again.
        if (String.IsNullOrEmpty(Fault)) { Fault = problem; }
        throw new InvalidOperationException(problem);
    }

    public static string Hex(byte[] bytes) { return BitConverter.ToString(bytes).Replace('-', ' '); }

    // Carries out one frame's payload; returns the reply's: status, result, data (protocol.md, section 6).
    public byte[] Execute(byte[] p) {
        if (p.Length == 0) { Report("an empty frame"); }

        switch (p[0]) {
            case 0x02: return Query(p);
            case 0x10: return Track(p);
            case 0x14: return Detection(p);
            case 0x34: return Packet(p);
            default: Report("command " + p[0].ToString("X2") + " is not simulated"); return null;
        }
    }

    // After a frame's reply is queued: the hold for interruption tests.
    public void AfterExecute() {
        if (HoldAt > 0 && Sent.Count == HoldAt) { HoldAt = 0; hold = true; }
        if (HoldAtFrame > 0 && Frames == HoldAtFrame) { HoldAtFrame = 0; hold = true; }

        if (hold) {
            hold = false;
            Held.Set();
            Release.WaitOne(20000);
        }
    }

    // Section 6.2. Bit 04 is clear on an empty main track (unknowns.md, section 2.1). 0D has not been seen: it is
    // here so that a test finds code that compares the whole byte instead of its bits.
    byte Status() {
        if (Mode == 0) { return 0x05; }
        if (Tripped) { return (byte)(Present ? 0x0D : 0x09); }
        if (Mode == 1 && !Present) { return (byte)(packetSent ? 0x03 : 0x01); }
        return (byte)(packetSent ? 0x07 : 0x05);
    }

    byte[] Reply(byte result) { return new byte[] { Status(), result }; }

    byte[] Query(byte[] p) {
        if (p.Length != 2 || p[1] > 8) { return Reply(0x03); }

        return new byte[] { Status(), 0x00, (byte)(p[1] == 0 ? 0x97 : 0x00), 0x00, 0x00, 0x00 };
    }

    // Section 6.3.3.
    byte[] Track(byte[] p) {
        if (p.Length != 5) { return Reply(0x03); }

        if (p[1] == 0 && p[2] == 0 && p[3] == 0 && p[4] == 0) {
            if (Mode != 0) { stoppedAt = Clock; }
            Mode = 0; Tripped = false; AckDetection = false; packetSent = false; moving = false; overloaded = 0; Repeating = null;
            offAt = Clock;
            return Reply(0x00);
        }

        if ((p[1] != 1 && p[1] != 2) || p[2] != 0 || p[4] != 0x19) { Report("an unknown 10: " + Hex(p)); }
        if (Mode != 0) { return Reply(0x04); }
        if (Clock - offAt < 1000) { Report("the track went on less than 1 s after off"); }
        if (p[3] > (p[1] == 1 ? 112 : 40)) { return Reply(0x03); }

        Mode = p[1]; Limit = p[3] * 10;
        OffTimes.Add(Clock - stoppedAt);
        return Reply(0x00);
    }

    // Section 6.3.4.
    byte[] Detection(byte[] p) {
        if (Hex(p) != "14 01 0C 05") { Report("an unknown 14: " + Hex(p)); }
        AckDetection = true;
        return Reply(0x00);
    }

    // Section 6.5.
    byte[] Packet(byte[] p) {
        if (p.Length < 10) { Report("a 34 without a packet: " + Hex(p)); }

        byte mode = p[4];

        if ((mode != 1 && mode != 2) || p[1] != 0x3A || p[2] != (mode == 1 ? 0x74 : 0x64) || p[3] != (mode == 1 ? 0x14 : 0x12)) {
            Report("unknown 34 settings: " + Hex(p));
        }

        byte[] packet = new byte[p.Length - 7];
        Array.Copy(p, 7, packet, 0, packet.Length);

        byte check = 0;
        foreach (byte b in packet) { check ^= b; }
        if (check != 0) { Report("a packet with a wrong checksum: " + Hex(packet)); }
        if (p[5] == 0) { Report("a packet with repeat count 0"); }

        if (Mode == 0 || Tripped) { return Refused(p[6]); }
        if (Mode != mode) { Report(mode == 2 ? "a service-mode packet on the main track" : "a main-track packet on the programming track"); }

        return mode == 1 ? Main(p[5], p[6], packet) : Service(p[6], packet);
    }

    byte[] Refused(byte window) {
        return window == 0 ? Reply(0x04) : new byte[] { Status(), 0x04, 0x00 };
    }

    byte[] Main(byte repeat, byte window, byte[] packet) {
        // The load: a decoder at rest, or driving after a speed packet with a step (2 to 127, RCN-212).
        int at = packet[0] >= 0xC0 && packet[0] <= 0xE7 ? 2 : 1;

        if (packet[0] != 0xFF && (packet[0] < 0x80 || packet[0] >= 0xC0) && packet.Length > at + 2 && packet[at] == 0x3F) {
            moving = (packet[at + 1] & 0x7F) >= 2;
        }

        if (Limit < (moving ? MotorLoad : IdleLoad)) {
            if (overloaded >= TripAfter) { Tripped = true; Repeating = null; return Refused(window); }
            overloaded++;
        }

        packetSent = true;
        Sent.Add(repeat + " " + Hex(packet));
        Repeating = Hex(packet);
        return window == 0 ? Reply(0x00) : new byte[] { Status(), 0x00, 0x00 };
    }

    byte[] Service(byte window, byte[] packet) {
        packetSent = true;
        bool ack = false;

        if (packet.Length == 4 && (packet[0] & 0xF0) == 0x70) { ack = Command(packet); }
        else if (Hex(packet) != "00 00 00") { Report("a service-mode packet that is not simulated: " + Hex(packet)); }

        if (window == 0) { return Reply(0x00); }
        return new byte[] { Status(), 0x00, (byte)(ack && AckDetection ? 0x06 : 0x00) };
    }

    // A direct-mode command, 0111 CCAA: verify byte (01), verify bit (10) or write byte (11).
    bool Command(byte[] packet) {
        int kind = (packet[0] >> 2) & 3;
        int cv = (((packet[0] & 3) << 8) | packet[1]) + 1;
        byte data = packet[2];

        if (!Present) { return false; }

        // The lock, CV 15 and 16: while they differ, only writing CV 15 gets through.
        if (Cv[15] != Cv[16] && !(kind == 3 && cv == 15)) { return false; }

        Dictionary<int, byte> store;
        int index;

        if (!Find(cv, out store, out index) || Silent.Contains(cv)) { return false; }

        byte value = store[index];

        if (kind == 1) { return value == data; }

        if (kind == 2) {
            if ((data & 0xF0) != 0xE0) { Report("a bit write is not simulated"); }
            return ((value >> (data & 7)) & 1) == ((data >> 3) & 1);
        }

        if (kind != 3) { Report("a CV command that is not simulated: " + Hex(packet)); }

        Writes.Add((cv > 256 ? Cv[31] + "/" + Cv[32] + ":" : "") + cv + "=" + data);

        if (ReadOnly.Contains(cv)) { return false; }

        // CV 7 and 8 keep their value; writing 8 to CV 8 resets the decoder.
        if (store == Cv && (index == 7 || index == 8)) {
            if (index == 8 && data == 8) { Cv = new Dictionary<int, byte>(factory); }
            return true;
        }

        store[index] = data;

        if (store == Cv && index == 1 && Cv1ClearsLong) { Cv[29] = (byte)(Cv[29] & ~0x20); }

        return true;
    }

    // Where a CV lives: CV 1 to 256, or a page of CV 257 to 512 chosen by CV 31 and 32. Page 0/0 is CV 1 to 256 again.
    bool Find(int cv, out Dictionary<int, byte> store, out int index) {
        store = Cv;
        index = cv;

        if (cv <= 256) { return Cv.ContainsKey(cv); }
        if (cv > 512) { return false; }

        if (Cv[31] == 0 && Cv[32] == 0) { index = cv - 256; return Cv.ContainsKey(index); }

        return Pages.TryGetValue(Cv[31] + "/" + Cv[32], out store) && store.ContainsKey(cv);
    }
}

// One opening of the port: the replies wait here until read, and are gone with the close.
public class LokSimPort {
    public int ReadTimeout = 3000;
    public bool Closed;
    LokSimDevice device;
    Queue<byte> input = new Queue<byte>();

    public LokSimPort(LokSimDevice owner) { device = owner; }

    public void Write(byte[] buffer, int offset, int count) {
        if (Closed) { device.Report("written to a closed port"); }

        device.Frames++;

        if (device.UnplugAfter >= 0 && device.Frames > device.UnplugAfter) {
            throw new System.IO.IOException("The device is unplugged (frame " + device.Frames + ").");
        }

        if (device.Torn) { device.Torn = false; return; }
        if (device.TornAt > 0 && device.Frames == device.TornAt) { device.Torn = true; return; }

        // Send-LokFrame writes one frame per call: 7F 7F 01, sequence, payload, 81.
        if (count < 6 || buffer[offset] != 0x7F || buffer[offset + 1] != 0x7F || buffer[offset + 2] != 0x01 || buffer[offset + count - 1] != 0x81) {
            device.Report("not a frame from the host");
        }

        List<byte> payload = new List<byte>();

        for (int i = offset + 4; i < offset + count - 1; i++) {
            if (buffer[i] == 0x80) { i++; }
            else if (buffer[i] == 0x7F || buffer[i] == 0x81) { device.Report("an unescaped 7F or 81"); }

            payload.Add(buffer[i]);
        }

        Answer(buffer[offset + 3], device.Execute(payload.ToArray()));
        device.AfterExecute();
    }

    void Answer(byte sequence, byte[] reply) {
        input.Enqueue(0x7F); input.Enqueue(0x7F); input.Enqueue(0x02); input.Enqueue(sequence);

        foreach (byte b in reply) {
            if (b >= 0x7F && b <= 0x81) { input.Enqueue(0x80); }
            input.Enqueue(b);
        }

        input.Enqueue(0x81);
    }

    public int ReadByte() {
        if (Closed) { device.Report("read from a closed port"); }
        if (input.Count == 0) { throw new TimeoutException("Nothing arrived."); }
        return input.Dequeue();
    }

    public void Close() {
        Closed = true;
        if (device.CloseFails) { throw new System.IO.IOException("The port did not close."); }
    }
}
'@
}

$tools = Join-Path $PSScriptRoot ../tools

# The tools wait for the track; the simulator only counts the time.
function Start-Sleep {
    param($Seconds, $Milliseconds)

    [LokSimDevice]::Current.Advance([int] (1000 * $Seconds + $Milliseconds))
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

# Nothing, or what differs.
function Get-Difference {
    param($Actual, $Expected, [string] $What)

    if ("$Actual" -cne "$Expected") {
        "${What}: '$Actual', not '$Expected'"
    }
}

# Every CV of the device, outside pages and on them.
function Get-Memory {
    param($Device)

    $cvs = foreach ($cv in $Device.Cv.Keys | Sort-Object) { "$cv=$($Device.Cv[$cv])" }
    $pages = foreach ($page in $Device.Pages.Keys | Sort-Object) {
        foreach ($cv in $Device.Pages[$page].Keys | Sort-Object) { "${page}:$cv=$($Device.Pages[$page][$cv])" }
    }

    return (@($cvs) + @($pages)) -join ' '
}

# The error a script block ends in, or nothing.
function Get-Failure {
    param([scriptblock] $Block)

    try {
        $null = & $Block
    } catch {
        return $_.Exception
    }
}

# One test on a fresh device. The test returns what is wrong, or nothing.
function Test-Case {
    param([string] $Name, [scriptblock] $Test)

    $device = [LokSimDevice]::new()
    [LokSimDevice]::Current = $device

    & (Get-Module LokProgrammer) { param($Device) $script:TestDevice = $Device } $device

    $problem = $null

    try {
        $problem = & $Test $device
    } catch {
        $problem = "error: $($_.Exception.Message) at $($_.InvocationInfo.PositionMessage -replace '\s+', ' ')"
    }

    if ($device.PortOpen) {
        $problem = @($problem) + 'the port was left open'
    }

    if ($device.Fault) {
        $problem = @("the simulator: $($device.Fault)") + @($problem)
    }

    Write-Check $Name (@($problem) -join '; ')
}

# The stand-in takes the place of the real port for the tools. Any port but TEST is an error. Run in the module's scope.
$override = @'
function script:Connect-LokPort {
    param([string] $Port)

    if ($Port -ne 'TEST') {
        $script:TestDevice.Fault = "a test opened the port $Port"
        throw "A test opens the port TEST only, not $Port."
    }

    [pscustomobject] @{ Serial = $script:TestDevice.Open(); Sequence = 0 }
}
'@

# A host that answers every question and keeps the questions and lines, for the tools' -Confirm and -WhatIf.
if (-not ('LokTestHost' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Globalization;
using System.Management.Automation;
using System.Management.Automation.Host;
using System.Security;

public class LokTestHost : PSHost {
    Guid id = Guid.NewGuid();
    public LokTestUI Answers = new LokTestUI();

    public override CultureInfo CurrentCulture { get { return CultureInfo.CurrentCulture; } }
    public override CultureInfo CurrentUICulture { get { return CultureInfo.CurrentUICulture; } }
    public override Guid InstanceId { get { return id; } }
    public override string Name { get { return "LokTestHost"; } }
    public override Version Version { get { return new Version(1, 0); } }
    public override PSHostUserInterface UI { get { return Answers; } }
    public override void EnterNestedPrompt() { throw new NotSupportedException(); }
    public override void ExitNestedPrompt() { throw new NotSupportedException(); }
    public override void NotifyBeginApplication() { }
    public override void NotifyEndApplication() { }
    public override void SetShouldExit(int exitCode) { }
}

public class LokTestUI : PSHostUserInterface {
    // ShouldProcess offers Yes (0), Yes to All, No (2), No to All and Suspend.
    public int Choice;
    public List<string> Questions = new List<string>();
    public List<string> Lines = new List<string>();

    public override int PromptForChoice(string caption, string message, Collection<ChoiceDescription> choices, int defaultChoice) {
        Questions.Add(message);
        return Choice;
    }

    public override void Write(string value) { Lines.Add(value); }
    public override void Write(ConsoleColor foreground, ConsoleColor background, string value) { Lines.Add(value); }
    public override void WriteLine(string value) { Lines.Add(value); }
    public override void WriteErrorLine(string value) { Lines.Add(value); }
    public override void WriteWarningLine(string message) { Lines.Add(message); }
    public override void WriteDebugLine(string message) { }
    public override void WriteVerboseLine(string message) { }
    public override void WriteProgress(long sourceId, ProgressRecord record) { }
    public override PSHostRawUserInterface RawUI { get { return null; } }
    public override string ReadLine() { throw new NotSupportedException(); }
    public override SecureString ReadLineAsSecureString() { throw new NotSupportedException(); }
    public override Dictionary<string, PSObject> Prompt(string caption, string message, Collection<FieldDescription> descriptions) { throw new NotSupportedException(); }
    public override PSCredential PromptForCredential(string caption, string message, string userName, string targetName) { throw new NotSupportedException(); }
    public override PSCredential PromptForCredential(string caption, string message, string userName, string targetName, PSCredentialTypes allowedCredentialTypes, PSCredentialUIOptions options) { throw new NotSupportedException(); }
}
'@
}

# A PowerShell of its own, set up to run a tool against the device: the module's port override and the sleep stand-in.
# With a host, its questions and lines go there.
function New-ToolRun {
    param($Device, [string] $Tool, [hashtable] $Arguments, $TestHost)

    $run = {
        param($Module, $Override, $Device, $Tool, $Arguments)

        $ErrorActionPreference = 'Stop'
        Import-Module $Module
        & (Get-Module LokProgrammer) ([scriptblock]::Create($Override))
        & (Get-Module LokProgrammer) { param($Device) $script:TestDevice = $Device } $Device

        function Start-Sleep { param($Seconds, $Milliseconds) [LokSimDevice]::Current.Advance([int] (1000 * $Seconds + $Milliseconds)) }

        & $Tool @Arguments
    }

    $ps = [powershell]::Create()

    if ($TestHost) {
        $ps.Runspace = [runspacefactory]::CreateRunspace($TestHost)
        $ps.Runspace.Open()
    }

    $null = $ps.AddScript($run.ToString())

    foreach ($argument in (Get-Module LokProgrammer).Path, $override, $Device, (Join-Path $tools $Tool), $Arguments) {
        $null = $ps.AddArgument($argument)
    }

    return $ps
}

# Runs a tool whose questions are all answered with one choice: what it returned, asked, printed and warned of, and its error.
function Invoke-Answered {
    param($Device, [string] $Tool, [hashtable] $Arguments, [int] $Choice = 0)

    $testHost = [LokTestHost]::new()
    $testHost.Answers.Choice = $Choice

    $ps = New-ToolRun $Device $Tool $Arguments $testHost
    $failure = $null
    $output = @()

    try {
        try {
            $output = @($ps.Invoke())
        } catch {
            $failure = $_.Exception.Message
        }

        return [pscustomobject] @{
            Output    = $output
            Questions = @($testHost.Answers.Questions)
            Lines     = $testHost.Answers.Lines -join ' '
            Warnings  = @($ps.Streams.Warning) -join ' '
            Failure   = $failure
        }
    } finally {
        $ps.Runspace.Dispose()
        $ps.Dispose()
    }
}

# Runs a tool in a PowerShell of its own, stops it while the device holds, as Ctrl+C would, and lets it finish.
# Returns what went wrong, its warnings included, or nothing.
function Invoke-Interrupted {
    param($Device, [string] $Tool, [hashtable] $Arguments)

    $ps = New-ToolRun $Device $Tool $Arguments

    try {
        $null = $ps.BeginInvoke()

        if (-not $Device.Held.WaitOne(20000)) {
            "the tool ended before the hold: $($ps.Streams.Error)"
            return
        }

        $stop = $ps.BeginStop($null, $null)

        while ($ps.InvocationStateInfo.State -eq 'Running') {
            [System.Threading.Thread]::Sleep(10)
        }

        $null = $Device.Release.Set()

        if (-not $stop.AsyncWaitHandle.WaitOne(20000)) {
            'the tool did not stop'
        }

        foreach ($record in $ps.Streams.Error) { "error: $record" }
        foreach ($record in $ps.Streams.Warning) { "warning: $record" }
    } finally {
        $null = $Device.Release.Set()
        $ps.Dispose()
    }
}

# A folder of its own for the CSV file a test writes, removed at the end.
$temp = Join-Path ([System.IO.Path]::GetTempPath()) "lok-tools-test-$([guid]::NewGuid().ToString('N'))"
$null = New-Item -ItemType Directory -Path $temp

try {
    & (Get-Module LokProgrammer) ([scriptblock]::Create($override))

    Test-Case 'a test can open the port TEST only' {
        param($Device)

        $failure = Get-Failure { & $tools/Get-DccDecoder.ps1 -Port NONE -Cv 1 }

        # The guard's own error is rewrapped on its way out (no serial port NONE), so look at what it recorded.
        if (-not $failure -or $Device.Fault -ne 'a test opened the port NONE') {
            "no refusal: $failure $($Device.Fault)"
        }

        $Device.Fault = $null
    }

    Test-Case 'Get-DccDecoder.ps1 -Cv reads the simulated decoder' {
        param($Device)

        $rows = & $tools/Get-DccDecoder.ps1 -Port TEST -Cv 1, 8, 29

        Get-Difference ($rows | ForEach-Object { '{0}={1} {2}' -f $_.CV, $_.Value, $_.Confirmed }) '1=3 True 8=151 True 29=14 True' 'rows'
        Get-Difference $Device.Mode 0 'track mode after'
        Get-Difference $Device.Opens 1 'opens'
    }

    Test-Case 'a CV that never answers reads as 255, unconfirmed' {
        param($Device)

        $null = $Device.Silent.Add(5)
        $row = & $tools/Get-DccDecoder.ps1 -Port TEST -Cv 5

        Get-Difference "$($row.Value) $($row.Confirmed)" '255 False' 'CV 5'
    }

    Test-Case 'an empty programming track reads as 255, unconfirmed' {
        param($Device)

        $Device.Present = $false
        $row = & $tools/Get-DccDecoder.ps1 -Port TEST -Cv 8

        Get-Difference "$($row.Value) $($row.Confirmed)" '255 False' 'CV 8'
    }

    Test-Case 'Set-DccDecoder.ps1 -Cv writes, and a read-only CV is not confirmed' {
        param($Device)

        $null = $Device.ReadOnly.Add(5)
        $rows = & $tools/Set-DccDecoder.ps1 -Port TEST -Cv 3, 5 -Value 127, 1

        Get-Difference ($rows | ForEach-Object { '{0} {1}' -f $_.CV, $_.Confirmed }) '3 True 5 False' 'rows'
        Get-Difference "$($Device.Cv[3]) $($Device.Cv[5])" "127 $(5 * 7 % 251)" 'memory'
        Get-Difference $Device.Writes '3=127 5=1' 'writes'
        Get-Difference $Device.Mode 0 'track mode after'
    }

    Test-Case 'CV 31 and 32 choose the page behind CV 257 to 512' {
        $null = & $tools/Set-DccDecoder.ps1 -Port TEST -Cv 31, 32 -Value 16, 1
        $row = & $tools/Get-DccDecoder.ps1 -Port TEST -Cv 300

        Get-Difference "$($row.Value) $($row.Confirmed)" "$((300 + 3) % 253) True" 'CV 300 of page 16/1'
    }

    Test-Case 'page 0/0 is CV 1 to 256 again' {
        $null = & $tools/Set-DccDecoder.ps1 -Port TEST -Cv 31, 32 -Value 0, 0
        $row = & $tools/Get-DccDecoder.ps1 -Port TEST -Cv 264

        Get-Difference "$($row.Value) $($row.Confirmed)" '151 True' 'CV 264 on page 0/0'
    }

    Test-Case 'CV 15 and 16 lock the decoder until they match' {
        param($Device)

        $Device.Cv[16] = 1
        $locked = & $tools/Get-DccDecoder.ps1 -Port TEST -Cv 1
        $null = & $tools/Set-DccDecoder.ps1 -Port TEST -Cv 15 -Value 1
        $open = & $tools/Get-DccDecoder.ps1 -Port TEST -Cv 1

        Get-Difference "$($locked.Confirmed) $($open.Confirmed) $($open.Value)" 'False True 3' 'CV 1, locked and not'
    }

    Test-Case 'writing CV 1 can clear the long-address bit' {
        param($Device)

        $Device.Cv1ClearsLong = $true
        $Device.Cv[29] = 38
        $null = & $tools/Set-DccDecoder.ps1 -Port TEST -Cv 1 -Value 5

        Get-Difference "$($Device.Cv[1]) $($Device.Cv[29])" '5 6' 'CV 1 and 29'
    }

    # With bit 04 set (a decoder on the track) and clear (nothing on the main track).
    foreach ($present in $true, $false) {
        $kind = if ($present) { 'with a decoder' } else { 'on an empty track' }

        Test-Case "a main-track packet names the track off and an overcurrent, $kind" {
            param($Device)

            $Device.Present = $present
            $stop = @{ Repeat = 4; Packet = 0x03, 0x3F, 0x80, 0xBC }
            $session = Invoke-LokProgrammer -Port TEST

            try {
                $failure = Get-Failure { Invoke-LokProgrammer -Session $session -MainPacket $stop }

                if (-not $failure -or $failure.Message -notlike 'The track is off.*' -or ($failure.Data['Status'] -band 0x0A)) {
                    "track off: $failure $($failure.Data['Status'])"
                }

                Invoke-LokProgrammer -Session $session -Track Main -Current 0
                $failure = Get-Failure { Invoke-LokProgrammer -Session $session -MainPacket $stop }

                if (-not $failure -or $failure.Message -notlike '*overcurrent*' -or -not ($failure.Data['Status'] -band 0x08)) {
                    "overcurrent: $failure $($failure.Data['Status'])"
                }

                Invoke-LokProgrammer -Session $session -Track Off
                $Device.Advance(1000)
                Invoke-LokProgrammer -Session $session -Track Main -Current 500
                Invoke-LokProgrammer -Session $session -MainPacket $stop
                Get-Difference $Device.Repeating '03 3F 80 BC' 'repeating'
            } finally {
                Invoke-LokProgrammer -Session $session -Close
            }
        }
    }

    Test-Case 'the simulator rejects a second open and a track back on too soon' {
        param($Device)

        $session = Invoke-LokProgrammer -Port TEST

        try {
            $failure = Get-Failure { Invoke-LokProgrammer -Port TEST }
            Get-Difference "$([bool] $failure) $($Device.Fault)" 'True the port was opened while it was open' 'second open'
            $Device.Fault = $null

            Invoke-LokProgrammer -Session $session -Track Off
            $failure = Get-Failure { Invoke-LokProgrammer -Session $session -Track Main -Current 500 }
            Get-Difference "$([bool] $failure) $($Device.Fault)" 'True the track went on less than 1 s after off' 'on too soon'
            $Device.Fault = $null
        } finally {
            Invoke-LokProgrammer -Session $session -Close
        }
    }

    Test-Case 'a main-track packet with repeat count 0 is refused before anything is sent' {
        param($Device)

        $session = Invoke-LokProgrammer -Port TEST

        try {
            $frames = $Device.Frames
            $failure = Get-Failure { Invoke-LokProgrammer -Session $session -MainPacket @{ Repeat = 0; Packet = 0xFF, 0x00, 0xFF } }
            Get-Difference "$($failure.Message -like '*Repeat of 1 to 255*') $($Device.Frames - $frames)" 'True 0' "error '$($failure.Message)', frames"
        } finally {
            Invoke-LokProgrammer -Session $session -Close
        }
    }

    Test-Case 'the simulator rejects a service-mode packet on the main track' {
        param($Device)

        $session = Invoke-LokProgrammer -Port TEST

        try {
            Invoke-LokProgrammer -Session $session -Track Main -Current 500
            $failure = Get-Failure { Invoke-LokProgrammer -Session $session -Reset 3 }

            if (-not $failure -or $Device.Fault -ne 'a service-mode packet on the main track') {
                "no fault: $failure $($Device.Fault)"
            }

            $Device.Fault = $null
        } finally {
            Invoke-LokProgrammer -Session $session -Close
        }
    }

    Test-Case 'the commands drive and switch, and the track stays on until Set-DccTrack.ps1 Off' {
        param($Device)

        & $tools/Set-DccTrack.ps1 Main -Port TEST
        Get-Difference "$($Device.Mode) $($Device.Limit) $($Device.Repeating)" '1 500 FF 00 FF' 'after Main'
        & $tools/Set-DccDecoder.ps1 -Port TEST -MultiFunction 3 -Speed 10 -Function 0
        Get-Difference "$($Device.Mode) $($Device.Repeating)" '1 03 3F 8B B7' 'after the locomotive'
        & $tools/Set-DccDecoder.ps1 -Port TEST -Accessory 5 -Position Diverging
        Get-Difference "$($Device.Mode) $($Device.Repeating)" '1 82 F0 72' 'after the switch'
        & $tools/Set-DccTrack.ps1 Off -Port TEST
        Get-Difference $Device.Mode 0 'after Off'
    }

    Test-Case 'with the track off, both kinds of Set-DccDecoder.ps1 fail, leave it off and warn of nothing' {
        param($Device)

        try { & $tools/Set-DccDecoder.ps1 -Port TEST -MultiFunction 3 -Speed 20 -WarningVariable fromLoco } catch { $loco = $_.Exception.Message }
        try { & $tools/Set-DccDecoder.ps1 -Port TEST -Accessory 1 -Position Straight -WarningVariable fromSwitch } catch { $switched = $_.Exception.Message }

        Get-Difference "$($loco -like 'The track is off.*') $($switched -like 'The track is off.*')" 'True True' 'errors'
        Get-Difference "$($Device.Mode) $($Device.Sent.Count)$fromLoco$fromSwitch" '0 0' 'track, packets and warnings'
    }

    foreach ($present in $true, $false) {
        $loaded = if ($present) { 'with a decoder' } else { 'on an empty track' }

        Test-Case "Set-DccTrack.ps1 Main switches off again after an overcurrent, $loaded" {
            param($Device)

            $Device.Present = $present
            try { & $tools/Set-DccTrack.ps1 Main -Port TEST -Current 0 } catch { $message = $_.Exception.Message }

            Get-Difference ($message -like '*overcurrent*') $true "the error '$message'"
            Get-Difference $Device.Mode 0 'track after'
        }

        Test-Case "an overcurrent during Set-DccDecoder.ps1 -Accessory ends without a warning, $loaded" {
            param($Device)

            $Device.Present = $present
            & $tools/Set-DccTrack.ps1 Main -Port TEST
            $Device.IdleLoad = 600
            try { & $tools/Set-DccDecoder.ps1 -Port TEST -Accessory 1 -Position Straight -WarningVariable fromSwitch } catch { $message = $_.Exception.Message }

            Get-Difference ($message -like '*overcurrent*') $true "the error '$message'"
            Get-Difference "$($Device.Tripped)$fromSwitch" 'True' 'tripped, and warnings'
        }
    }

    Test-Case 'Set-DccDecoder.ps1 -Accessory sends "deactivate" at once when it is interrupted' {
        param($Device)

        & $tools/Set-DccTrack.ps1 Main -Port TEST

        # The next main-track frame is "activate".
        $Device.HoldAt = $Device.Sent.Count + 1
        Invoke-Interrupted $Device 'Set-DccDecoder.ps1' @{ Port = 'TEST'; Accessory = 1; Position = 'Straight' }

        # Once: the replies to the interrupted call are skipped.
        Get-Difference ($Device.Sent -join ', ') '20 FF 00 FF, 28 81 F9 78, 4 81 F1 70' 'packets'
        Get-Difference $Device.Repeating '81 F1 70' 'left on the track'
    }

    Test-Case 'Set-DccTrack.ps1 Main switches off again when it is interrupted' {
        param($Device)

        $Device.HoldAt = 1
        Invoke-Interrupted $Device 'Set-DccTrack.ps1' @{ Port = 'TEST'; Track = 'Main' }

        Get-Difference "$($Device.Mode) $($Device.Sent -join ', ')" '0 20 FF 00 FF' 'track and packets'
    }

    Test-Case 'Set-DccDecoder.ps1 -Accessory warns when "deactivate" cannot go out, and keeps the first error' {
        param($Device)

        & $tools/Set-DccTrack.ps1 Main -Port TEST

        # The query and "activate" get through, nothing after them.
        $Device.UnplugAfter = $Device.Frames + 2
        try { & $tools/Set-DccDecoder.ps1 -Port TEST -Accessory 1 -Position Straight -WarningVariable fromSwitch -WarningAction SilentlyContinue } catch { $message = $_.Exception.Message }

        Get-Difference ($message -like "*(frame $($Device.UnplugAfter + 1))*") $true "the first error '$message'"
        Get-Difference ("$fromSwitch" -like '*may still be powered*') $true "warnings '$fromSwitch'"
    }

    Test-Case 'Set-DccDecoder.ps1 warns when the port does not close, but of power first' {
        param($Device)

        # Nothing else wrong: the write counts.
        $Device.CloseFails = $true
        $row = & $tools/Set-DccDecoder.ps1 -Port TEST -Cv 3 -Value 10 -WarningVariable fromClose -WarningAction SilentlyContinue
        Get-Difference "$($row.Confirmed) $("$fromClose" -like 'Failed to close*')" 'True True' "confirmed, and warnings '$fromClose'"

        # Unplugged after the query, off and on.
        $Device.UnplugAfter = $Device.Frames + 3
        try { & $tools/Set-DccDecoder.ps1 -Port TEST -Cv 3 -Value 10 -WarningVariable fromCv -WarningAction SilentlyContinue } catch { $message = $_.Exception.Message }
        Get-Difference ($message -like "*(frame $($Device.UnplugAfter + 1))*") $true "-Cv: the first error '$message'"
        Get-Difference ("$fromCv" -like '*track may still be on*') $true "-Cv: warnings '$fromCv'"

        # Unplugged after the query and "activate".
        $Device.UnplugAfter = -1
        $Device.CloseFails = $false
        & $tools/Set-DccTrack.ps1 Off -Port TEST
        & $tools/Set-DccTrack.ps1 Main -Port TEST
        $Device.CloseFails = $true
        $Device.UnplugAfter = $Device.Frames + 2
        try { & $tools/Set-DccDecoder.ps1 -Port TEST -Accessory 1 -Position Straight -WarningVariable fromSwitch -WarningAction SilentlyContinue } catch { $message = $_.Exception.Message }
        Get-Difference ($message -like "*(frame $($Device.UnplugAfter + 1))*") $true "-Accessory: the first error '$message'"
        Get-Difference ("$fromSwitch" -like '*may still be powered*') $true "-Accessory: warnings '$fromSwitch'"
    }

    Test-Case 'Set-DccTrack.ps1 warns when it cannot switch off again' {
        param($Device)

        # The query, off and on get through, not the idle packets.
        $Device.UnplugAfter = 3
        try { & $tools/Set-DccTrack.ps1 Main -Port TEST -WarningVariable fromTrack -WarningAction SilentlyContinue } catch { $message = $_.Exception.Message }

        Get-Difference ($message -like '*(frame 4)*') $true "the first error '$message'"
        Get-Difference ("$fromTrack" -like '*may still be on*') $true "warnings '$fromTrack'"
    }

    Test-Case 'Get-DccDecoder.ps1 and Set-DccTrack.ps1 warn when the port does not close, but of power first' {
        param($Device)

        # Nothing else wrong: the result counts.
        $Device.CloseFails = $true
        $row = & $tools/Get-DccDecoder.ps1 -Port TEST -Cv 1 -WarningVariable fromGet -WarningAction SilentlyContinue
        Get-Difference "$($row.Value) $("$fromGet" -like 'Failed to close*')" '3 True' "CV 1, and warnings '$fromGet'"
        & $tools/Set-DccTrack.ps1 Main -Port TEST -WarningVariable fromTrack -WarningAction SilentlyContinue
        Get-Difference "$($Device.Mode) $("$fromTrack" -like 'Failed to close*')" '1 True' "track, and warnings '$fromTrack'"

        # Unplugged after the query, off and on.
        foreach ($call in @{ Tool = 'Get-DccDecoder.ps1'; With = @{ Cv = 1 } }, @{ Tool = 'Set-DccTrack.ps1'; With = @{ Track = 'Main' } }) {
            $with = $call.With
            $message = $null
            $warnings = $null
            $Device.UnplugAfter = $Device.Frames + 3
            try { $null = & $tools/$($call.Tool) -Port TEST @with -WarningVariable warnings -WarningAction SilentlyContinue } catch { $message = $_.Exception.Message }
            Get-Difference ($message -like "*(frame $($Device.UnplugAfter + 1))*") $true "$($call.Tool): the first error '$message'"
            Get-Difference ("$warnings" -like '*track may still be on*') $true "$($call.Tool): warnings '$warnings'"
        }
    }

    Test-Case 'Get-DccDecoder.ps1 switches off when it is interrupted' {
        param($Device)

        # The 6th frame is the first bit's.
        $Device.HoldAtFrame = 6
        Invoke-Interrupted $Device 'Get-DccDecoder.ps1' @{ Port = 'TEST'; Cv = 1..8 }
        Get-Difference "$($Device.Mode) $($Device.PortOpen) $($Device.Frames)" '0 False 7' 'track, port open, frames'
    }

    # Frame 4 is the first after the track came on; the 1st off is lost with it, the 2nd gets through.
    foreach ($call in @{ Tool = 'Get-DccDecoder.ps1'; With = @{ Cv = 1 } }, @{ Tool = 'Set-DccDecoder.ps1'; With = @{ Cv = 1; Value = 3 } }, @{ Tool = 'Set-DccTrack.ps1'; With = @{ Track = 'Main' } }) {
        Test-Case "$($call.Tool) switches off after a frame that went out only in part" {
            param($Device)

            $with = $call.With
            $Device.TornAt = 4
            $failure = Get-Failure { & $tools/$($call.Tool) -Port TEST @with -WarningVariable script:warnings -WarningAction SilentlyContinue }
            Get-Difference "$($failure.Message -like '*Nothing arrived*') $($Device.OffTimes.Count) $($Device.Mode) $($Device.Frames)$warnings" 'True 1 0 6' "error '$($failure.Message)', times on, track, frames and warnings"
        }
    }

    Test-Case 'Set-DccDecoder.ps1 -Accessory sends "deactivate" again after one that went out only in part' {
        param($Device)

        & $tools/Set-DccTrack.ps1 Main -Port TEST

        # The query and "activate" get through.
        $Device.TornAt = $Device.Frames + 3
        $failure = Get-Failure { & $tools/Set-DccDecoder.ps1 -Port TEST -Accessory 1 -Position Straight -WarningVariable script:warnings -WarningAction SilentlyContinue }
        Get-Difference "$($failure.Message -like '*Nothing arrived*') $($Device.Sent -join ', ')$warnings" 'True 20 FF 00 FF, 28 81 F9 78, 4 81 F1 70' "error '$($failure.Message)', packets and warnings"
    }

    # -WarningAction Stop turns a warning into an error, which must not keep the port open.
    foreach ($call in @{ Tool = 'Get-DccDecoder.ps1'; With = @{ Cv = 1 } }, @{ Tool = 'Set-DccDecoder.ps1'; With = @{ Cv = 1; Value = 3 } }, @{ Tool = 'Set-DccTrack.ps1'; With = @{ Track = 'Main' } }) {
        Test-Case "$($call.Tool) closes the port before it warns" {
            param($Device)

            $with = $call.With
            $Device.UnplugAfter = 3
            $failure = Get-Failure { & $tools/$($call.Tool) -Port TEST @with -WarningAction Stop 3>$null }
            Get-Difference "$($failure.Message -like '*track may still be on*') $($Device.PortOpen)" 'True False' "error '$($failure.Message)', and port open"
        }
    }

    # The route docs/tools.md gives: read into a CSV file, and write the confirmed rows back without CV 7, 8, 15 and 16.
    Test-Case 'a CSV file from Get-DccDecoder.ps1 goes back with Set-DccDecoder.ps1' {
        param($Device)

        $Device.Cv[29] = 38
        $null = $Device.Silent.Add(10)
        $file = Join-Path $temp 'cvs.csv'
        & $tools/Get-DccDecoder.ps1 -Port TEST -Cv (1..32) | Export-Csv -LiteralPath $file -NoTypeInformation
        $null = $Device.Silent.Remove(10)
        $memory = Get-Memory $Device

        $Device.Cv[1] = 5
        $Device.Cv[3] = 100
        $Device.Cv[29] = 6
        $Device.Cv1ClearsLong = $true

        $rows = Import-Csv -LiteralPath $file | Where-Object { $_.Confirmed -eq 'True' -and $_.CV -notin 7, 8, 15, 16 }
        $null = & $tools/Set-DccDecoder.ps1 -Port TEST -Cv $rows.CV -Value $rows.Value

        Get-Difference (Get-Memory $Device) $memory 'memory'
        Get-Difference @($Device.Writes | Where-Object { $_ -match '^(7|8|10|15|16)=' }).Count 0 'writes to CV 7, 8, 10, 15 or 16'
    }

    Test-Case 'Get-DccDecoder.ps1 names the maker, the address and the consist' {
        param($Device)

        $decoder = & $tools/Get-DccDecoder.ps1 -Port TEST
        Get-Difference "$($decoder.ManufacturerId) $($decoder.Manufacturer) $($decoder.Version)" '151 Electronic Solutions Ulm GmbH 105' 'maker and version'
        $state = "$($decoder.Address) $($decoder.LongAddress) $($null -eq $decoder.ConsistAddress) $($decoder.Accessory)"
        Get-Difference $state '3 False True False' 'short address, consist and accessory'

        # CV 19 and 20 with bit 7 set, which is not part of the address.
        $Device.Cv[8] = 78
        $Device.Cv[29] = 46
        $Device.Cv[19] = 141
        $Device.Cv[20] = 138
        $decoder = & $tools/Get-DccDecoder.ps1 -Port TEST
        $state = "$($decoder.Manufacturer) $($decoder.Address) $($decoder.LongAddress) $($decoder.ConsistAddress)"
        Get-Difference $state 'Tehnologistic (train-O-matic) 1000 True 1013' 'long address and consist'
        Get-Difference $Device.Writes.Count 0 'writes'
    }

    Test-Case 'Get-DccDecoder.ps1 leaves what it cannot confirm empty' {
        param($Device)

        foreach ($cv in 8, 20, 29) {
            $null = $Device.Silent.Add($cv)
        }

        $Device.Cv[19] = 13
        $decoder = & $tools/Get-DccDecoder.ps1 -Port TEST -WarningVariable warnings -WarningAction SilentlyContinue
        $empty = @($decoder.PSObject.Properties | Where-Object { $null -eq $_.Value } | ForEach-Object Name)
        Get-Difference $empty 'ManufacturerId Manufacturer Address LongAddress Accessory' 'empty fields'
        Get-Difference "$($decoder.ConsistAddress) $($decoder.Version)" '13 105' 'consist from CV 19 alone, and version'
        Get-Difference ("$warnings" -like '*CV 20 is not confirmed*') $true "warnings '$warnings'"

        $Device.Present = $false
        $decoder = & $tools/Get-DccDecoder.ps1 -Port TEST -WarningVariable warnings -WarningAction SilentlyContinue
        Get-Difference @($decoder.PSObject.Properties | Where-Object { $null -ne $_.Value }).Count 0 'no decoder: filled fields'
        Get-Difference ("$warnings" -like '*No CV was confirmed*') $true "no decoder: warnings '$warnings'"
    }

    Test-Case 'Get-DccDecoder.ps1 holds no address for an accessory decoder or an invalid one' {
        param($Device)

        $Device.Cv[29] = 142
        $Device.Cv[19] = 5
        $decoder = & $tools/Get-DccDecoder.ps1 -Port TEST
        $state = "$($decoder.Accessory) $($null -eq $decoder.Address) $($null -eq $decoder.LongAddress) $($null -eq $decoder.ConsistAddress)"
        Get-Difference $state 'True True True True' 'accessory decoder: accessory, then empty address, long and consist'

        $Device.Cv[29] = 14
        $Device.Cv[1] = 0
        $Device.Cv[19] = 0
        $decoder = & $tools/Get-DccDecoder.ps1 -Port TEST
        Get-Difference "$($null -eq $decoder.Address) $($decoder.LongAddress) $($null -eq $decoder.ConsistAddress)" 'True False True' 'CV 1 is 0'

        # A long address needs CV 17 from 192 to 231, and 0 is not one.
        $Device.Cv[29] = 46

        foreach ($pair in @(@(3, 232), @(232, 0), @(192, 0))) {
            $Device.Cv[17], $Device.Cv[18] = $pair
            $decoder = & $tools/Get-DccDecoder.ps1 -Port TEST
            Get-Difference "$($null -eq $decoder.Address) $($decoder.LongAddress)" 'True True' "CV 17 and 18 = $pair"
        }
    }

    Test-Case 'Get-DccDecoder.ps1 reads an extended maker number from CV 107 and 108' {
        param($Device)

        $Device.Cv[8] = 238
        $Device.Cv[107] = 17
        $Device.Cv[108] = 4
        $decoder = & $tools/Get-DccDecoder.ps1 -Port TEST
        Get-Difference "$($decoder.ManufacturerId) $($null -eq $decoder.Manufacturer)" '260 True' 'maker, from bits 0 to 3 of CV 107'
        Get-Difference $Device.Opens 1 'opens'
    }

    # The recipe docs/tools.md gives for an address, there and back.
    Test-Case 'an address goes in with Set-DccDecoder.ps1 -Cv' {
        param($Device)

        $address = 1013
        $configuration = (& $tools/Get-DccDecoder.ps1 -Port TEST -Cv 29).Value
        $null = & $tools/Set-DccDecoder.ps1 -Port TEST -Cv 17, 18, 29 -Value (192 + ($address -shr 8)), ($address -band 255), ($configuration -bor 32)
        $decoder = & $tools/Get-DccDecoder.ps1 -Port TEST
        Get-Difference "$($decoder.Address) $($decoder.LongAddress) $($Device.Writes)" '1013 True 17=195 18=245 29=46' 'long address and writes'

        $address = 5
        $configuration = (& $tools/Get-DccDecoder.ps1 -Port TEST -Cv 29).Value
        $null = & $tools/Set-DccDecoder.ps1 -Port TEST -Cv 1, 29 -Value $address, ($configuration -band 223)
        $decoder = & $tools/Get-DccDecoder.ps1 -Port TEST
        Get-Difference "$($decoder.Address) $($decoder.LongAddress)" '5 False' 'short address'
    }

    Test-Case 'Set-DccDecoder.ps1 -MultiFunction sends functions without a speed, and refuses a call with neither' {
        param($Device)

        & $tools/Set-DccTrack.ps1 Main -Port TEST
        $Device.Sent.Clear()
        & $tools/Set-DccDecoder.ps1 -Port TEST -MultiFunction 3 -Function 1
        Get-Difference ($Device.Sent -join ', ') '4 03 81 82, 4 03 B0 B3, 4 03 A0 A3, 4 03 DE 00 DD, 4 03 DF 00 DC' 'packets'

        $opens = $Device.Opens

        foreach ($arguments in @{}, @{ Direction = 'Reverse' }, @{ Function = 0; Direction = 'Reverse' }) {
            $failure = Get-Failure { & $tools/Set-DccDecoder.ps1 -Port TEST -MultiFunction 3 @arguments }
            Get-Difference ($failure.Message -like '*needs -Speed or -Function*') $true "$($arguments.Keys): '$($failure.Message)'"
        }

        # PowerShell itself keeps the two kinds apart.
        $failure = Get-Failure { & $tools/Set-DccDecoder.ps1 -Port TEST -MultiFunction 1 -Position Diverging }
        Get-Difference "$($failure -is [System.Management.Automation.ParameterBindingException]) $($Device.Opens - $opens)" 'True 0' 'mixed kinds: refused, opens'
    }

    Test-Case 'Set-DccDecoder.ps1 asks once for a decoder and once for each CV, before the port opens' {
        param($Device)

        $cases = @(
            @(@{ MultiFunction = 3; Speed = 30; Function = 0, 2 }, 1, 'multi-function decoder at address 3', 'speed step 30, forward; functions on: 0, 2'),
            @(@{ Accessory = 7; Position = 'Diverging' }, 1, 'accessory decoder at address 7', 'Set diverging'),
            @(@{ Cv = 3, 4; Value = 10, 12 }, 2, 'CV 3', 'Write 10')
        )

        foreach ($case in $cases) {
            $arguments = $case[0] + @{ Port = 'TEST' }
            $whatIf = Invoke-Answered $Device 'Set-DccDecoder.ps1' ($arguments + @{ WhatIf = $true })
            Get-Difference ($whatIf.Lines -like "*What if:*$($case[3])*$($case[2])*") $true "lines '$($whatIf.Lines)'"

            $no = Invoke-Answered $Device 'Set-DccDecoder.ps1' ($arguments + @{ Confirm = $true }) -Choice 2
            Get-Difference "$($no.Questions.Count) $($Device.Opens) $($whatIf.Failure)$($no.Failure)" "$($case[1]) 0 " "No to $($case[2]): questions, opens and errors"
        }

        $yes = Invoke-Answered $Device 'Set-DccDecoder.ps1' @{ Port = 'TEST'; Cv = 3, 4; Value = 10, 12; Confirm = $true }
        Get-Difference "$($yes.Questions.Count) $($Device.Writes) $($yes.Failure)" '2 3=10 4=12 ' 'Yes: questions, writes and error'
    }
    Test-Case 'Test-DccDecoder.ps1 runs the functions and both directions, then switches off' {
        param($Device)

        $printed = & $tools/Test-DccDecoder.ps1 -Port TEST -MultiFunction 3 -Function 0, 2 -Speed 10 -Seconds 1 6>&1
        $speeds = @($Device.Sent | Where-Object { $_ -like '4 03 3F*' })
        $expected = '4 03 3F 80 BC', '4 03 3F 80 BC', '4 03 3F 80 BC', '4 03 3F 80 BC',
            '4 03 3F 8B B7', '4 03 3F 80 BC', '4 03 3F 0B 37', '4 03 3F 00 3C'
        Get-Difference ($speeds -join ', ') ($expected -join ', ') 'speed packets'
        $groups = @($Device.Sent | Where-Object { $_ -match '^4 03 [89]' })
        Get-Difference ($groups -join ', ') '4 03 90 93, 4 03 80 83, 4 03 82 81, 4 03 80 83' 'F0 to F4 packets'
        $steps = 'Track on, limit 500 mA.', 'F0 on.', 'F0 off.', 'F2 on.', 'F2 off.',
            'Forward, speed step 10.', 'Stop.', 'Reverse, speed step 10.', 'Stop.', 'Track off.'
        Get-Difference (@($printed | ForEach-Object { "$_" }) -join ' | ') ($steps -join ' | ') 'printed'
        Get-Difference "$($Device.Mode) $($Device.Clock)" '0 10000' 'track, and ms waited'
    }

    Test-Case 'Test-DccDecoder.ps1 switches off when it is interrupted or trips' {
        param($Device)

        $Device.HoldAt = 2
        Invoke-Interrupted $Device 'Test-DccDecoder.ps1' @{ Port = 'TEST'; MultiFunction = 3 }
        Get-Difference "$($Device.Mode) $($Device.Sent.Count)" '0 2' 'interrupted: track, frames'

        $Device.Sent.Clear()
        $Device.MotorLoad = 600
        $failure = Get-Failure { & $tools/Test-DccDecoder.ps1 -Port TEST -MultiFunction 3 -Seconds 1 6>$null }
        Get-Difference "$($failure.Message -like '*overcurrent*') $($Device.Mode)" 'True 0' "trip: '$($failure.Message)', track"

        $failure = Get-Failure { & $tools/Test-DccDecoder.ps1 -Port TEST -MultiFunction 3 -Current 505 }
        Get-Difference ($failure.Message -like '*steps of 10 mA*') $true "-Current 505: '$($failure.Message)'"
    }

    Test-Case 'Test-DccDecoder.ps1 -MeasureCurrent finds the lowest limit in steps of 10 mA' {
        param($Device)

        # A load of 20 ends the search 10 mA above a limit that trips.
        foreach ($case in @(@(10, 500, 10), @(20, 500, 20), @(375, 500, 380), @(380, 500, 380), @(500, 500, 500), @(1000, 1000, 1000))) {
            $Device.MotorLoad = $case[0]
            $result = & $tools/Test-DccDecoder.ps1 -Port TEST -MultiFunction 3 -Current $case[1] -MeasureCurrent 6>$null
            Get-Difference "$($result.Current) $($result.Speed) $($Device.Mode)" "$($case[2]) 40 0" "load $($case[0]) from $($case[1])"
        }

        # Forward and reverse take turns, one try after the other. A light load, so that every try gets its packets out.
        $Device.MotorLoad = 10
        $Device.Sent.Clear()
        $Device.OffTimes.Clear()
        $clock = $Device.Clock
        $null = & $tools/Test-DccDecoder.ps1 -Port TEST -MultiFunction 3 -Function @() -Seconds 2 -MeasureCurrent 6>$null

        # The test itself: idle, forward, stop, reverse, stop.
        $turns = @($Device.Sent | Get-Unique | Select-Object -Skip 5 -First 6) -join ', '
        Get-Difference $turns '20 FF 00 FF, 4 03 3F A9 95, 20 FF 00 FF, 4 03 3F 29 15, 20 FF 00 FF, 4 03 3F A9 95' 'turns'

        # The test: 1 s off, then 5 steps of 2 s. 5 tries: 2 s off and the 1 s of Set-DccTrack.ps1 before each, and 0,8 s between the speed packets.
        $short = @($Device.OffTimes | Select-Object -Last 5 | Where-Object { $_ -lt 3000 })
        Get-Difference "$($Device.OffTimes.Count) $($short.Count) $($Device.Clock - $clock)" '6 0 30000' 'times on, short off times, ms waited'
    }

    Test-Case 'Test-DccDecoder.ps1 -MeasureCurrent counts a trip that only the last speed packet sees' {
        param($Device)

        # 5 speed packets to a try of 2 s: the 5th trips.
        $Device.MotorLoad = 300
        $Device.TripAfter = 4
        $result = & $tools/Test-DccDecoder.ps1 -Port TEST -MultiFunction 3 -Seconds 2 -MeasureCurrent 6>$null
        Get-Difference $result.Current 300 'current'
    }

    Test-Case 'Test-DccDecoder.ps1 -MeasureCurrent switches off when it is interrupted, and ends on any other error' {
        param($Device)

        # Without functions, the test sends 5 frames: the 7th is the first try's speed.
        $Device.HoldAt = 7
        Invoke-Interrupted $Device 'Test-DccDecoder.ps1' @{ Port = 'TEST'; MultiFunction = 3; Function = @(); MeasureCurrent = $true }
        Get-Difference "$($Device.Mode) $($Device.Sent.Count)" '0 7' 'track, frames'

        # Unplugged in the middle of the first try: 2 frames after its first speed packet's.
        $frames = $Device.Frames
        $Device.Sent.Clear()
        $Device.MotorLoad = 10
        $null = & $tools/Test-DccDecoder.ps1 -Port TEST -MultiFunction 3 -Function @() -Seconds 1 6>$null
        $Device.UnplugAfter = $Device.Frames + ($Device.Frames - $frames) + 6
        $message = $null
        $printed = $null

        try {
            & $tools/Test-DccDecoder.ps1 -Port TEST -MultiFunction 3 -Function @() -Seconds 1 -MeasureCurrent -InformationVariable printed -WarningVariable fromTest -WarningAction SilentlyContinue 6>$null
        } catch {
            $message = $_.Exception.Message
        }

        Get-Difference ($message -like '*unplugged*') $true "the error '$message'"
        Get-Difference "$(@($printed)[-1])" 'Trying 250 mA, forward.' 'last line'
        Get-Difference ("$fromTest" -like '*may still be on*') $true "warnings '$fromTest'"
    }
} finally {
    Remove-Item -LiteralPath $temp -Recurse -Force
    Remove-Module LokProgrammer

    if ($imported) {
        Import-Module $imported.Path -Global
    }
}

exit [int] ($failed -gt 0)
