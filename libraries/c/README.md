# LokProgrammer C Library

**This is a draft.** It passes its tests on _Windows_ and _Linux_ but has not yet run against a _LokProgrammer_, and the interface may still change.

The _LokProgrammer's_ [serial protocol](../../docs/protocol.md) as a C99 library, with a small program that uses it, `lok-check`. It speaks the same protocol as the [_PowerShell_ scripts](../../docs/how-it-works.md) and is tested against the same [exchanges](../../exchanges/README.md), but its design is its own. The library never opens a port and never waits, has no clock and allocates nothing: the program does the I/O and hands the bytes to and fro.

## Using the library

Compile `src/frame.c`, `src/session.c` and `src/service.c` into your program and include [`lokprogrammer.h`](lokprogrammer.h), which says what each job does. Open the port at 115200 baud, 8N1, without flow control, with DTR off and RTS on ([`protocol.md`, section 4](../../docs/protocol.md#4-physical)). Declare a session, start one job at a time and run this loop until the job is over, with `port_write` and `port_read` of your own:

```c
lok_session session = {0};
uint8_t out[LOK_OUTPUT_MAX], in[256];

lok_start(&session);                                /* the first job after opening the port */
while (session.state == LOK_BUSY) {
    size_t length = lok_output(&session, out);      /* often 0 */
    if (!port_write(port, out, length)) {
        break;                                      /* the port failed */
    }
    int n = port_read(port, in, sizeof in, lok_wait(&session));    /* 0: nothing came in time */
    if (n < 0) {
        break;                                      /* the port failed */
    }
    if (n == 0) {
        lok_timeout(&session);
    } else {
        lok_input(&session, in, (size_t)n);
    }
}
```

In C++, the header works as it is; start the session with `{}`, since `{0}` does not compile there.

Read a session's `state` at any time and its results once the job is over, but write to no field, and do not copy a session in use. The struct shows its private part, `own`, only so that you can declare a session without an allocation: leave it alone, as it may change with any version. Pointers are not checked, so none may be `NULL`.

A job ends in `LOK_DONE` or an error. After an error, switch the track off with `lok_track_off`. It takes over from any job, but the device handles frames in order, so it takes effect after those already sent. If a write failed partway, the device takes the next frame as the rest of the broken one, so switch off once more if the first gets no answer.

A CV job ends in `LOK_DONE` even if no decoder answered. Use a value you read only if `cv.confirmed` is `LOK_YES`: an empty track reads as 255, unconfirmed. CV 7 and 8 cannot be read back, so after a write to them `cv.acknowledged` is the answer.

## `lok-check`

It needs _CMake_ 3.20 or newer and a C compiler: _Visual Studio_ with C++ on _Windows_, _GCC_ or _Clang_ on _Linux_. Build from the repository's root, since the tests replay the files in [`exchanges/`](../../exchanges/):

```sh
cmake -S libraries/c -B build
cmake --build build --config Release
ctest --test-dir build -C Release
```

The program is `build/Release/lok-check.exe` on _Windows_ and `build/lok-check` on _Linux_, where the port also needs the `dialout` group or root.

```text
lok-check PORT read CV
lok-check PORT write CV VALUE
lok-check PORT drive BYTE...
```

`PORT` is a name such as `COM7` or `/dev/ttyUSB0`. `read` and `write` work on the programming track, so put one locomotive on it alone. `drive` sends one finished DCC packet, its checksum included, on the main track at 500 mA for 3 s: `drive 03 3F 9E A2` moves address 3 forward at speed step 29 of 126.

**Every command powers the track.** On any failure and on Ctrl+C, `lok-check` switches it off, or says that the track may still be on. A closed window or a killed program leaves the track as it is, and the device goes on repeating the last packet until a host switches it off or it loses power.

A write to CV 8 resets the decoder; see [Writing CVs](../../docs/tools.md#writing-cvs).

## Tests

- [`tests/replay.c`](tests/replay.c) replays every [exchange](../../exchanges/README.md) file but the `set-` ones, 3 ways: a line per read, byte by byte, and lines joined. The files in `broken/` must fail.
- [`tests/test.c`](tests/test.c) covers what the files cannot show, mostly against a simulated device: the track off at any point, refused calls, odd replies and noise.
- [`tests/cpp.cpp`](tests/cpp.cpp) uses the library from C++. It is left out if there is no C++ compiler.

## License

[MIT](LICENSE).
