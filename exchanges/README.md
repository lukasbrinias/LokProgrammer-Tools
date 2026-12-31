# Exchanges

The tests. Each `.txt` file holds what passes between a host and the _LokProgrammer_: what the host is asked to do, the bytes it sends, the device's replies, and the result. The files name no language, so an implementation in any other can replay them too. The tools are tested against [a simulated decoder](#the-simulated-decoder).

```text
source derived          # or recorded

request track off
> 7F 7F 01 00 10 00 00 00 00 81
< 7F 7F 02 00 05 00 81
result done
```

| Line | Meaning |
| --- | --- |
| `source derived` | Where the bytes come from: `derived` is composed from [`protocol.md`](../docs/protocol.md), `recorded` is logged from a real device |
| `request query` | The queries `02 00` to `02 08`; the result is their answers |
| `request track off`, `main MA`, `programming MA` | The track, with its current in mA |
| `request acknowledgement` | Acknowledgement detection on |
| `request dcc MODE R W HH …, …` | DCC packets for the `main` or `programming` track, each with its repeat count and listening window, all sent before the first reply is read. The result has one word for each: `yes`, `no`, or `none` without a window |
| `request motorola HH HH HH` | One Motorola packet |
| `request main-packet R HH …, …` | Main-track packets through the entry point, each with its repeat count, all sent before the first reply is read |
| `request read-cv CV` | A whole read on the programming track, from opening the port to closing it: the value, then `confirmed` or `unconfirmed` |
| `request write-cv CV VALUE, …` | A whole write of one or more CVs; for each, `acknowledged` or `unacknowledged`, then `confirmed`, `unconfirmed` or `unchecked` |
| `request set-track MODE [MA]` | `Set-DccTrack.ps1`: `main`, with an optional current, or `off` |
| `request set-multi-function ADDRESS SPEED [DIRECTION] [functions N …]` | `Set-DccDecoder.ps1 -MultiFunction`: `forward` or `reverse`; after `functions`, the ones that are on, none for all off |
| `request set-accessory ADDRESS POSITION` | `Set-DccDecoder.ps1 -Accessory`: `straight` or `diverging` |
| `request open` | Opening the port, starting the session and closing the port |
| `count HH` | The next request's first frame has this sequence number |
| `> HH …` | The host sends this frame |
| `< HH …` | These bytes arrive: a frame, or a piece of one |
| `silence MS` | Nothing arrives for `MS` milliseconds. The host waits at least that long before it sends again or gives up; a wait no line mentions is a mistake |
| `result error TEXT` | The request ends in an error whose message contains `TEXT`. The wording is the PowerShell reference's; another implementation only has to end in an error |

Sequence numbers run on through a file, except that each `open`, `read-cv`, `write-cv` and `set-` request opens the port anew and starts at `00`. The files in [`broken/`](broken/) are wrong on purpose, and their replay must fail.

## Running them

From the project folder, with no _LokProgrammer_ connected:

```powershell
.\exchanges\Test-Reference.ps1
```

It also checks that `Set-DccDecoder.ps1 -WhatIf` opens no port, that an error at the prompt ends a routine, and that the tools call no routine but `Invoke-LokProgrammer`. What it cannot show is how a real device behaves.

The [C library](../libraries/c/README.md) replays the same files, but for the `set-` ones. The `.txt` files are MIT-licensed, as each says, so that an implementation under another license can carry them.

## The simulated decoder

A CV read is hundreds of bytes, too long to write out in a file. [`Test-Tools.ps1`](Test-Tools.ps1) therefore runs the tools against a stand-in for the port that behaves as [`protocol.md`](../docs/protocol.md) says. It keeps the track's state, the decoder's CVs with their pages and lock, and every main-track packet with its repeat count, and it fails on anything it does not know. No _LokProgrammer_ is needed: the stand-in takes the port's place, and the script opens no real one.

```powershell
.\exchanges\Test-Tools.ps1
```
