/* Copyright (c) 2026 Lukas Brinias
 * SPDX-License-Identifier: MIT
 *
 * What the exchange files cannot show. No assert(): release builds drop it. */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lokprogrammer.h"

static int failures;

static void expect(bool ok, const char *what) {
    if (!ok) {
        printf("FAILED: %s\n", what);
        failures++;
    }
}

/* "7F 00" into bytes; returns the count. */
static size_t from_hex(const char *text, uint8_t *bytes) {
    size_t n = 0;
    char *end;
    for (;;) {
        unsigned long value = strtoul(text, &end, 16);
        if (end == text) {
            return n;
        }
        bytes[n++] = (uint8_t)value;
        text = end;
    }
}

static void input(lok_session *s, const char *text) {
    uint8_t bytes[128];
    lok_input(s, bytes, from_hex(text, bytes));
}

/* A simulated LokProgrammer and decoder. */

typedef struct {
    uint8_t cv[1025];               /* by CV number */
    uint8_t queue[2048];            /* replies not yet read */
    size_t head, tail;
    uint8_t last[LOK_PAYLOAD_MAX];  /* the last payload received */
    size_t last_length;
    size_t frames;                  /* how many were received */
    bool mute;                      /* it answers nothing */
} device;

static void push(device *d, uint8_t byte) {
    if (d->tail < sizeof d->queue) {
        d->queue[d->tail++] = byte;
    }
}

/* Does the decoder acknowledge this RCN-216 packet? */
static bool decoder(device *d, const uint8_t *packet, size_t length) {
    if (length != 4 || (packet[0] & 0xF0) != 0x70) {
        return false;
    }
    int cv = ((packet[0] & 0x03) << 8 | packet[1]) + 1;
    switch (packet[0] & 0x0C) {
    case 0x04:                                          /* verify byte */
        return d->cv[cv] == packet[2];
    case 0x08:                                          /* verify bit */
        return (d->cv[cv] >> (packet[2] & 7) & 1) == (packet[2] >> 3 & 1);
    case 0x0C:                                          /* write byte */
        d->cv[cv] = packet[2];
        return true;
    default:
        return false;
    }
}

static void answer(device *d, uint8_t number) {
    const uint8_t *payload = d->last;
    uint8_t reply[8];
    size_t n = 0;

    reply[n++] = payload[0] == 0x34 || payload[0] == 0x30 ? 0x07 : 0x05;     /* status */
    reply[n++] = 0x00;                                                       /* result */
    if (payload[0] == 0x02) {
        reply[n++] = payload[1];
        reply[n++] = 0;
        reply[n++] = 0;
        reply[n++] = 0;
    }
    if (payload[0] == 0x34 && payload[6] != 0) {
        reply[n++] = decoder(d, payload + 7, d->last_length - 7) ? 0x06 : 0x00;
    }
    push(d, 0x7F);
    push(d, 0x7F);
    push(d, 0x02);
    push(d, number);
    for (size_t i = 0; i < n; i++) {
        if (reply[i] >= 0x7F && reply[i] <= 0x81) {
            push(d, 0x80);
        }
        push(d, reply[i]);
    }
    push(d, 0x81);
}

static void device_write(device *d, const uint8_t *bytes, size_t length) {
    size_t i = 0;

    while (i < length) {
        if (length - i < 6 || bytes[i] != 0x7F || bytes[i + 1] != 0x7F || bytes[i + 2] != 0x01) {
            expect(false, "the library sends frames only");
            return;
        }
        uint8_t number = bytes[i + 3];
        d->last_length = 0;
        for (i += 4; i < length && bytes[i] != 0x81; i++) {
            if (bytes[i] == 0x80) {
                i++;
            }
            if (i < length && d->last_length < sizeof d->last) {
                d->last[d->last_length++] = bytes[i];
            }
        }
        i++;                        /* the 81 */
        d->frames++;
        if (!d->mute) {
            answer(d, number);
        }
    }
}

static size_t device_read(device *d, uint8_t *bytes, size_t capacity) {
    size_t n = 0;

    while (n < capacity && d->head < d->tail) {
        bytes[n++] = d->queue[d->head++];
    }
    if (d->head == d->tail) {
        d->head = 0;
        d->tail = 0;
    }
    return n;
}

static bool last_was_off(const device *d) {
    static const uint8_t off[] = { 0x10, 0x00, 0x00, 0x00, 0x00 };

    return d->last_length == sizeof off && memcmp(d->last, off, sizeof off) == 0;
}

/* A program's loop. */
static void run(lok_session *s, device *d) {
    uint8_t out[LOK_OUTPUT_MAX];
    uint8_t in[64];

    for (int i = 0; i < 10000 && s->state == LOK_BUSY; i++) {
        device_write(d, out, lok_output(s, out));
        size_t n = device_read(d, in, sizeof in);
        if (n == 0) {
            lok_timeout(s);
        } else {
            lok_input(s, in, n);
        }
    }
    expect(s->state != LOK_BUSY, "the job ends");
}

static void test_frames(void) {
    uint8_t got[64], want[64];
    const uint8_t neighbours[] = { 0x7E, 0x82 };    /* of the 3 escaped bytes */
    size_t n = lok_frame_build(got, sizeof got, 0x00, neighbours, sizeof neighbours);

    expect(n == from_hex("7F 7F 01 00 7E 82 81", want) && memcmp(got, want, n) == 0, "7E and 82 go out as they are");

    /* 1 byte of payload that needs an escape: 7 bytes as a frame. */
    const uint8_t escaped[] = { 0x7F };
    uint8_t buffer[8];
    memset(buffer, 0xAA, sizeof buffer);
    expect(lok_frame_build(buffer, 6, 0x00, escaped, 1) == 0, "6 bytes: refused");
    expect(buffer[6] == 0xAA, "6 bytes: nothing written past them");
    expect(lok_frame_build(buffer, 7, 0x00, escaped, 1) == 7, "7 bytes: fits");
    expect(buffer[7] == 0xAA, "7 bytes: nothing written past them");

    memset(buffer, 0xAA, sizeof buffer);
    expect(lok_frame_build(buffer, sizeof buffer, 0x7F, neighbours, 1) == 0, "sequence 7F: refused");
    expect(lok_frame_build(buffer, sizeof buffer, 0xFF, neighbours, 1) == 0, "sequence FF: refused");
    expect(lok_frame_build(buffer, sizeof buffer, 0x00, neighbours, 0) == 0, "no payload: refused");
    expect(buffer[0] == 0xAA, "a refused frame leaves the buffer alone");
    expect(lok_frame_build(buffer, sizeof buffer, 0x7E, neighbours, 1) == 6, "sequence 7E: the last one");
}

static void test_cv_work(void) {
    lok_session s = {0};
    device d = {0};

    d.cv[8] = 151;
    expect(lok_service_begin(&s), "begin");
    run(&s, &d);
    expect(lok_read_cv(&s, 8), "read");
    run(&s, &d);
    expect(s.state == LOK_DONE && s.cv.value == 151 && s.cv.confirmed == LOK_YES, "CV 8 reads as 151, confirmed");
    expect(lok_write_cv(&s, 1024, 42), "write");
    run(&s, &d);
    expect(d.cv[1024] == 42 && s.cv.acknowledged == LOK_YES && s.cv.confirmed == LOK_YES, "CV 1024 is written");
    expect(lok_write_cv(&s, 8, 8), "write CV 8");
    run(&s, &d);
    expect(s.cv.confirmed == LOK_NONE, "CV 8 is not read back");
    expect(!lok_read_cv(&s, 0) && !lok_read_cv(&s, 1025), "CVs are 1 to 1024");
    expect(s.cv.value == 8 && s.cv.confirmed == LOK_NONE, "a refused call keeps the results");
    expect(lok_service_end(&s), "end");
    run(&s, &d);
    expect(s.state == LOK_DONE && last_was_off(&d), "the end switches the track off");
}

static bool begin_job(lok_session *s, int job, bool write) {
    switch (job) {
    case 0:  return lok_start(s);
    case 1:  return lok_service_begin(s);
    case 3:  return lok_service_end(s);
    default: return write ? lok_write_cv(s, 3, 42) : lok_read_cv(s, 3);
    }
}

/* A CV session with lok_track_off in turn `at` (-1: never); returns the turns taken. */
static int cv_work(bool write, int at, bool after_output) {
    lok_session s = {0};
    device d = {0};
    size_t frames = 0;
    bool off = false;
    int turn = 0;

    for (int job = 0; job < 4 && !off; job++) {
        bool begun = begin_job(&s, job, write);
        if (!begun) {
            expect(false, "each job of the CV work begins");
            return turn;
        }
        while (s.state == LOK_BUSY) {
            uint8_t out[LOK_OUTPUT_MAX];
            uint8_t in[1];                  /* a byte a turn: the most turns */

            if (turn == at && !after_output) {
                lok_track_off(&s);
                off = true;
                frames = d.frames;
            }
            device_write(&d, out, lok_output(&s, out));
            if (turn == at && after_output) {
                lok_track_off(&s);
                off = true;
                frames = d.frames;
            }
            if (device_read(&d, in, 1) == 0) {
                lok_timeout(&s);
            } else {
                lok_input(&s, in, 1);
            }
            turn++;
        }
    }
    if (at >= 0) {
        expect(off, "the off was reached");
        expect(s.state == LOK_DONE, "the off goes through");
        expect(d.frames == frames + 1 && last_was_off(&d), "nothing but the off leaves");
        expect(!lok_read_cv(&s, 3) && !lok_write_cv(&s, 3, 1) && !lok_service_end(&s), "the CV work is over");
    }
    return turn;
}

static void test_track_off_anywhere(void) {
    for (int variant = 0; variant < 4; variant++) {
        bool write = variant & 1;
        bool after_output = variant & 2;
        int turns = cv_work(write, -1, after_output);
        int before = failures;

        for (int at = 0; at < turns && failures == before; at++) {
            cv_work(write, at, after_output);
        }
    }
}

static void test_cv_needs_begin(void) {
    lok_session s = {0};
    device d = {0};
    uint8_t out[LOK_OUTPUT_MAX];
    lok_packet reset = { 1, 0, 3, { 0x00, 0x00, 0x00 } };

    expect(!lok_read_cv(&s, 1) && !lok_write_cv(&s, 1, 1) && !lok_service_end(&s), "no CV work without a begin");
    expect(s.state == LOK_DONE && lok_output(&s, out) == 0, "a refused call sends nothing");

    lok_service_begin(&s);
    expect(!lok_read_cv(&s, 1) && !lok_query(&s) && !lok_dcc(&s, LOK_MAIN, &reset, 1), "one job at a time");
    run(&s, &d);

    lok_dcc(&s, LOK_PROGRAMMING, &reset, 1);
    run(&s, &d);
    expect(lok_read_cv(&s, 1), "lok_dcc keeps the CV work");
    run(&s, &d);

    lok_track(&s, LOK_MAIN, 500);
    run(&s, &d);
    expect(!lok_read_cv(&s, 1), "lok_track ends the CV work");

    lok_service_begin(&s);
    run(&s, &d);
    lok_start(&s);
    run(&s, &d);
    expect(s.state == LOK_DONE && !lok_read_cv(&s, 1), "lok_start ends the CV work");

    lok_service_begin(&s);
    run(&s, &d);
    lok_service_end(&s);
    run(&s, &d);
    expect(!lok_read_cv(&s, 1), "lok_service_end ends the CV work");

    lok_service_begin(&s);
    run(&s, &d);
    d.mute = true;
    lok_read_cv(&s, 1);
    run(&s, &d);
    expect(s.state == LOK_ERROR_TIMEOUT, "a mute device is a timeout");
    d.mute = false;
    expect(!lok_read_cv(&s, 1) && !lok_service_end(&s), "a failed job ends the CV work");
}

/* A query, and the bytes that come back to it. */
static void query_answered(lok_session *s, const char *bytes) {
    uint8_t out[LOK_OUTPUT_MAX];

    memset(s, 0, sizeof *s);
    lok_query(s);
    lok_output(s, out);
    input(s, bytes);
}

static void test_replies(void) {
    lok_session s;
    uint8_t out[LOK_OUTPUT_MAX];

    query_answered(&s, "7F 7F 02 00 05 00 01 02 03 04 05 06 07 08 09 0A 0B 0C 0D 0E 81");
    expect(s.state == LOK_ERROR_REPLY, "a reply too long");
    query_answered(&s, "7F 7F 02 00 05 81");
    expect(s.state == LOK_ERROR_REPLY, "a reply with no result byte");
    query_answered(&s, "7F 7F 02 00 81");
    expect(s.state == LOK_ERROR_REPLY, "a reply with a number alone");
    query_answered(&s, "7F 7F 02 81");
    expect(s.state == LOK_BUSY, "a reply with no number is nobody's");

    query_answered(&s, "7F 7F 02 7E 05 00 01 02 03 04 05 06 07 08 09 0A 0B 0C 0D 0E 81");
    input(&s, "7F 7F 02 00 05 00 01 02 03 04 81");
    expect(s.state == LOK_BUSY && s.answers[0][3] == 0x04, "a long reply to an older frame is skipped");

    query_answered(&s, "7F 7F 02 00 09 00 01 02 03 04 81");
    expect(s.state == LOK_BUSY && s.answers[0][0] == 0x01, "status 09 on a query is no error");

    query_answered(&s, "7F 7F 02 00 05 00 01 02 03 04 81 7F 7F 02 01 05 00 05 06 07 08 81");
    expect(s.answers[1][0] == 0 && lok_output(&s, out) > 0, "no reply counts before its frame has left");

    query_answered(&s, "7F 7F 02 00 05");
    lok_timeout(&s);
    expect(s.state == LOK_ERROR_TIMEOUT, "half a reply, then silence");
    lok_query(&s);
    lok_output(&s, out);
    input(&s, "7F 7F 02 01 05 00 01 02 03 04 81");
    expect(s.answers[0][0] == 0x01, "a timeout forgets half a reply");

    memset(&s, 0, sizeof s);
    lok_query(&s);
    lok_timeout(&s);
    expect(s.state == LOK_BUSY && lok_output(&s, out) > 0, "a timeout before the frame left counts for nothing");

    memset(&s, 0, sizeof s);
    lok_start(&s);
    input(&s, "7F 7F 02 03");           /* half a reply owed from before */
    expect(s.state == LOK_BUSY && lok_wait(&s) == 250, "the silence starts over");
    lok_track_off(&s);
    lok_output(&s, out);
    input(&s, "7F 7F 02 00 05 00 81");
    expect(s.state == LOK_DONE, "what a silence discards cannot swallow the off's reply");

    memset(&s, 0, sizeof s);
    lok_start(&s);
    lok_timeout(&s);
    lok_output(&s, out);
    input(&s, "7F 7F 02 00 09 00 97 00 00 00 81");
    expect(s.state == LOK_DONE, "status 09 does not stop a start");

    lok_track(&s, LOK_MAIN, 500);
    lok_output(&s, out);
    input(&s, "7F 7F 02 01 09 00 81");
    expect(s.state == LOK_DONE, "nor a track call");

    memset(&s, 0, sizeof s);
    lok_start(&s);
    lok_timeout(&s);
    lok_output(&s, out);
    input(&s, "7F 7F 02 00 05 02 81");
    expect(s.state == LOK_ERROR_REPLY, "a refused 02 00 does not start a session");

    /* An overcurrent, so the packet behind it finds the track off. */
    lok_packet two[2] = { { 1, 0, 3, { 0 } }, { 1, 0, 3, { 0 } } };
    memset(&s, 0, sizeof s);
    lok_dcc(&s, LOK_MAIN, two, 2);
    lok_output(&s, out);
    input(&s, "7F 7F 02 00 09 00 81 7F 7F 02 01 05 04 81");
    expect(s.state == LOK_ERROR_OVERCURRENT, "the first error is the one reported");

    device d = {0};
    memset(&s, 0, sizeof s);
    lok_query(&s);
    run(&s, &d);
    expect(s.state == LOK_DONE && s.answers[8][0] == 8, "a query fills the answers");
    lok_query(&s);
    expect(s.answers[8][0] == 0, "and the next one starts with none");
}

static void test_limits(void) {
    lok_session s = {0};
    lok_packet packets[9];
    uint8_t out[LOK_OUTPUT_MAX + 8];

    /* Every byte that may be escaped, escaped. */
    for (size_t i = 0; i < 9; i++) {
        packets[i].repeat = 0x7F;
        packets[i].window = 0x81;
        packets[i].length = LOK_PACKET_MAX;
        memset(packets[i].bytes, 0x7F, sizeof packets[i].bytes);
    }
    expect(!lok_dcc(&s, LOK_MAIN, packets, 0) && !lok_dcc(&s, LOK_MAIN, packets, 9), "1 to 8 packets");
    packets[7].length = LOK_PACKET_MAX + 1;
    expect(!lok_dcc(&s, LOK_MAIN, packets, 8), "17 bytes are too many");
    packets[7].length = 0;
    expect(!lok_dcc(&s, LOK_MAIN, packets, 8), "no bytes are too few");
    packets[7].length = LOK_PACKET_MAX;
    packets[7].repeat = 0;
    expect(!lok_dcc(&s, LOK_MAIN, packets, 8), "a repeat of 0");
    packets[7].repeat = 0x7F;
    expect(!lok_dcc(&s, (lok_mode)2, packets, 8), "a mode there is not");
    expect(!lok_track(&s, LOK_PROGRAMMING, 410) && !lok_track(&s, LOK_MAIN, 1130), "currents over the limit");
    expect(!lok_track(&s, LOK_MAIN, 505) && !lok_track(&s, LOK_MAIN, -10), "currents off the steps");
    expect(s.state == LOK_DONE && s.sequence == 0, "nothing was begun");

    expect(lok_dcc(&s, LOK_MAIN, packets, 8), "8 packets of 16 bytes");
    memset(out, 0xAA, sizeof out);
    size_t n = lok_output(&s, out);
    expect(n == 8 * 46 && n <= LOK_OUTPUT_MAX && out[n] == 0xAA, "they fit, and nothing past them");
}

/* The longest frame: 255 times 16 bytes is 9,14 s on the track. */
static void test_long_wait(void) {
    lok_session s = {0};
    uint8_t out[LOK_OUTPUT_MAX];
    lok_packet longest = { 255, 0, LOK_PACKET_MAX, { 0 } };

    lok_dcc(&s, LOK_MAIN, &longest, 1);
    lok_output(&s, out);
    expect(lok_wait(&s) == 10140, "a long packet gets longer");
    lok_track_off(&s);
    lok_output(&s, out);
    expect(lok_wait(&s) == 10140, "the off behind it too");
    input(&s, "7F 7F 02 00 07 00 81");
    expect(s.state == LOK_BUSY, "the packet's reply is skipped");
    input(&s, "7F 7F 02 01 05 00 81");
    expect(s.state == LOK_DONE, "the off's reply ends it");
    lok_query(&s);
    lok_output(&s, out);
    expect(lok_wait(&s) == 3000, "then a reply gets 3 s again");

    memset(&s, 0, sizeof s);
    lok_dcc(&s, LOK_MAIN, &longest, 1);
    lok_output(&s, out);
    lok_timeout(&s);
    lok_track_off(&s);
    lok_output(&s, out);
    expect(lok_wait(&s) == 10140, "an off after a failed job waits as long");

    memset(&s, 0, sizeof s);
    longest.window = 255;           /* 612 ms more per repeat */
    lok_dcc(&s, LOK_MAIN, &longest, 1);
    lok_output(&s, out);
    expect(lok_wait(&s) == 166200, "listening takes time too");
}

/* Noise: changed and cut replies, for the sanitizers; silence must end every job. */

static uint32_t seed = 20261228u;

static uint32_t below(uint32_t n) {
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed % n;
}

static void feed_noise(lok_session *s) {
    const uint8_t alphabet[] = { 0x7F, 0x80, 0x81, 0x02, 0x00, 0x05, s->own.first, s->sequence };
    uint8_t in[32];
    size_t n = 1 + below(sizeof in);

    for (size_t i = 0; i < n; i++) {
        in[i] = alphabet[below(sizeof alphabet)];
    }
    lok_input(s, in, n);
}

static void noisy_turn(lok_session *s, device *d) {
    uint8_t out[LOK_OUTPUT_MAX];
    uint8_t in[32];

    device_write(d, out, lok_output(s, out));
    uint32_t what = below(8);
    if (what == 0) {
        feed_noise(s);
    } else if (what == 1) {
        lok_timeout(s);
    } else {
        size_t n = device_read(d, in, 1 + below(sizeof in));
        if (n > 0 && below(8) == 0) {
            in[below((uint32_t)n)] = (uint8_t)below(256);       /* a byte changed */
        }
        if (n > 1 && below(8) == 0) {
            n--;                                                /* a byte lost */
        }
        if (n > 0) {
            lok_input(s, in, n);
        } else {
            lok_timeout(s);
        }
    }
}

static void test_noise(void) {
    int done = 0;

    for (int round = 0; round < 5000; round++) {
        lok_session s = {0};
        device d = {0};
        lok_packet packets[2] = { { 5, 1, 4, { 0x74, 0x02, 0x00, 0x76 } }, { 3, 0, 3, { 0 } } };
        uint8_t out[LOK_OUTPUT_MAX];

        d.cv[3] = (uint8_t)below(256);
        switch (below(5)) {
        case 0:
            lok_start(&s);
            break;
        case 1:
            lok_query(&s);
            break;
        case 2:
            lok_dcc(&s, LOK_PROGRAMMING, packets, 2);
            break;
        case 3:
            lok_service_begin(&s);
            break;
        default:
            lok_service_begin(&s);
            run(&s, &d);
            lok_read_cv(&s, 3);
            break;
        }
        for (int turns = 0; turns < 500 && s.state == LOK_BUSY; turns++) {
            noisy_turn(&s, &d);
        }
        for (int turns = 0; turns < 100 && s.state == LOK_BUSY; turns++) {
            device_write(&d, out, lok_output(&s, out));
            lok_timeout(&s);
        }
        if (s.state == LOK_BUSY) {
            expect(false, "silence ends every job");
            return;
        }
        done += s.state == LOK_DONE;

        /* Whatever happened, and whatever still arrives, the off goes out. */
        static const uint8_t off[] = { 0x10, 0x00, 0x00, 0x00, 0x00 };
        uint8_t want[16];

        lok_track_off(&s);
        size_t n = lok_frame_build(want, sizeof want, s.sequence, off, sizeof off);
        feed_noise(&s);
        if (lok_output(&s, out) != n || memcmp(out, want, n) != 0) {
            expect(false, "an off goes out after noise");
            return;
        }
    }
    /* both ways out were taken */
    expect(done > 100 && done < 4900, "noise: some jobs succeed, some fail");
}

int main(void) {
    test_frames();
    test_cv_work();
    test_track_off_anywhere();
    test_cv_needs_begin();
    test_replies();
    test_limits();
    test_long_wait();
    test_noise();

    printf("%d failed\n", failures);
    return failures != 0;
}
