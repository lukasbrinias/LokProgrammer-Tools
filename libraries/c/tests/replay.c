/* Copyright (c) 2026 Lukas Brinias
 * SPDX-License-Identifier: MIT
 *
 * Plays exchange files (exchanges/README.md), each 3 ways: a line per read, byte by byte, lines merged.
 *
 *     replay FILE...
 *     replay --must-fail FILE...      each must mismatch */
#define _CRT_SECURE_NO_WARNINGS
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lokprogrammer.h"

#define TEXT_MAX     256
#define BYTES_MAX    64
#define STEPS_MAX    1024
#define REQUESTS_MAX 64
#define REFUSED_CALL (-1)       /* beside the values of lok_state */

enum { LINE_PER_READ, BYTE_BY_BYTE, LINES_JOINED, WAYS };
static const char *const way_names[WAYS] = { "a line per read", "byte by byte", "lines joined" };

typedef struct {
    char kind;                  /* '>' sent, '<' answered, 's' silence */
    uint8_t bytes[BYTES_MAX];
    size_t length;
    uint32_t ms;
    int line;
} step;

typedef struct {
    char text[TEXT_MAX];        /* what follows "request" */
    char result[TEXT_MAX];
    int count;                  /* the next frame's number, or -1 */
    size_t first, steps;        /* its steps in exchange.steps */
} request;

typedef struct {
    step steps[STEPS_MAX];
    request requests[REQUESTS_MAX];
    size_t step_count, request_count;
} exchange;

/* empty while passing */
static char failure[1024];
static bool unusable;           /* the replayer could not play it: no mismatch */

static void note(bool replayer, const char *format, ...) {
    if (failure[0]) {
        return;                 /* the first failure counts */
    }
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(failure, sizeof failure, format, arguments);
    va_end(arguments);
    unusable = replayer;
}

/* Reading a file. */

/* Moves text past the number; false if there is none, or it is over most. */
static bool parse_number(const char **text, int base, unsigned long most, unsigned long *value) {
    char *end;

    *value = strtoul(*text, &end, base);
    if (end == *text || *value > most) {
        return false;
    }
    *text = end;
    return true;
}

static bool parse_hex(const char *text, uint8_t *bytes, size_t *length) {
    size_t n = 0;
    char *end;

    for (;;) {
        unsigned long value = strtoul(text, &end, 16);
        if (end == text) {
            break;
        }
        if (value > 0xFF || n == BYTES_MAX) {
            return false;
        }
        bytes[n++] = (uint8_t)value;
        text = end;
    }
    *length = n;
    return n > 0 && text[strspn(text, " ")] == '\0';
}

static bool load(const char *path, exchange *file) {
    char line[512];
    int number = 0;
    int count = -1;
    FILE *in = fopen(path, "r");

    if (!in) {
        note(true, "cannot open it");
        return false;
    }
    file->step_count = 0;
    file->request_count = 0;
    while (fgets(line, sizeof line, in)) {
        number++;
        line[strcspn(line, "#\r\n")] = '\0';        /* comments, and CRLF */
        size_t length = strlen(line);
        while (length > 0 && line[length - 1] == ' ') {
            line[--length] = '\0';
        }
        char *word = line + strspn(line, " ");
        if (!*word) {
            continue;
        }
        char *rest = word + strcspn(word, " ");
        if (*rest) {
            *rest++ = '\0';
            rest += strspn(rest, " ");
        }
        const char *digits = rest;
        unsigned long value;
        request *last = file->request_count ? &file->requests[file->request_count - 1] : NULL;

        if (strcmp(word, "source") == 0) {
            continue;
        } else if (strcmp(word, "count") == 0 && parse_number(&digits, 16, 0x7E, &value)) {
            count = (int)value;
        } else if (strcmp(word, "request") == 0 && file->request_count < REQUESTS_MAX) {
            request *next = &file->requests[file->request_count++];
            snprintf(next->text, sizeof next->text, "%s", rest);
            next->result[0] = '\0';
            next->count = count;
            next->first = file->step_count;
            next->steps = 0;
            count = -1;
        } else if (strcmp(word, "result") == 0 && last) {
            snprintf(last->result, sizeof last->result, "%s", rest);
        } else if (last && file->step_count < STEPS_MAX) {
            step *next = &file->steps[file->step_count];
            next->line = number;
            next->length = 0;
            next->ms = 0;
            if (strcmp(word, "silence") == 0 && parse_number(&digits, 10, UINT32_MAX, &value)) {
                next->kind = 's';
                next->ms = (uint32_t)value;
            } else if ((strcmp(word, ">") == 0 || strcmp(word, "<") == 0) && parse_hex(rest, next->bytes, &next->length)) {
                next->kind = word[0];
            } else {
                note(true, "line %d: cannot read it", number);
                break;
            }
            file->step_count++;
            last->steps++;
        } else {
            note(true, "line %d: cannot read it", number);
            break;
        }
    }
    fclose(in);
    if (file->request_count == 0) {
        note(true, "it holds no request");
    }
    return !failure[0];
}

/* Stands in for the port, over one request's steps. */

typedef struct {
    const step *steps;
    size_t count, at;
    size_t position;            /* bytes of steps[at] already read */
    uint32_t waited;            /* ms of steps[at], a silence, already passed */
    int way;
} port;

static bool port_write(port *p, const uint8_t *bytes, size_t length) {
    while (length > 0) {
        const step *next = p->at < p->count ? &p->steps[p->at] : NULL;

        if (!next || next->kind != '>' || next->length > length || memcmp(next->bytes, bytes, next->length) != 0) {
            char sent[3 * LOK_OUTPUT_MAX + 1] = "";
            for (size_t i = 0; i < length; i++) {
                sprintf(sent + 3 * i, " %02X", (unsigned)bytes[i]);
            }
            note(false, "line %d: sent%s", next ? next->line : 0, sent);
            return false;
        }
        bytes += next->length;
        length -= next->length;
        p->at++;
    }
    return true;
}

/* Returns the bytes read, 0 for a timeout, -1 if the file has no answer. */
static int port_read(port *p, uint8_t *bytes, size_t capacity, uint32_t wait_ms) {
    if (p->at < p->count && p->steps[p->at].kind == 's') {
        uint32_t left = p->steps[p->at].ms - p->waited;
        if (wait_ms <= left) {
            p->waited += wait_ms;
            if (p->waited == p->steps[p->at].ms) {
                p->at++;
                p->waited = 0;
            }
            return 0;
        }
        p->at++;                /* a wait past the silence gets what follows it */
        p->waited = 0;
    }
    if (p->at == p->count || p->steps[p->at].kind != '<') {
        note(false, "line %d: waited %u ms for bytes the file does not have", p->at < p->count ? p->steps[p->at].line : 0, (unsigned)wait_ms);
        return -1;
    }

    size_t n = 0;
    while (p->at < p->count && p->steps[p->at].kind == '<') {
        const step *next = &p->steps[p->at];
        size_t take = p->way == BYTE_BY_BYTE ? 1 : next->length - p->position;

        if (n + take > capacity) {
            break;
        }
        memcpy(bytes + n, next->bytes + p->position, take);
        n += take;
        p->position += take;
        if (p->position == next->length) {
            p->at++;
            p->position = 0;
        }
        if (p->way != LINES_JOINED) {
            break;
        }
    }
    return (int)n;
}

/* A program's loop. */
static void run(lok_session *session, port *p) {
    uint8_t out[LOK_OUTPUT_MAX];
    uint8_t in[1024];

    for (int turns = 0; session->state == LOK_BUSY; turns++) {
        if (turns == 10000) {
            note(false, "the job did not end");
            return;
        }
        size_t length = lok_output(session, out);
        if (!port_write(p, out, length)) {
            return;
        }
        int n = port_read(p, in, sizeof in, lok_wait(session));
        if (n < 0) {
            return;
        }
        if (n == 0) {
            lok_timeout(session);
        } else {
            lok_input(session, in, (size_t)n);
        }
    }
}

static int finish(bool begun, lok_session *session, port *p) {
    if (!begun) {
        return REFUSED_CALL;
    }
    run(session, p);
    return (int)session->state;
}

/* The requests. */

/* "R W HH ..., ..." or "R HH ..." into packets; returns the count, 0 if unreadable. */
static size_t parse_packets(const char *text, bool windows, lok_packet packets[8]) {
    size_t n = 0;
    unsigned long value;

    while (*text) {
        if (n == 8) {
            return 0;
        }
        lok_packet *packet = &packets[n++];
        if (!parse_number(&text, 10, 255, &value)) {
            return 0;
        }
        packet->repeat = (uint8_t)value;
        packet->window = 0;
        if (windows) {
            if (!parse_number(&text, 10, 255, &value)) {
                return 0;
            }
            packet->window = (uint8_t)value;
        }
        packet->length = 0;
        for (;;) {
            text += strspn(text, " ");
            if (*text == ',' || !*text) {
                break;
            }
            if (packet->length == LOK_PACKET_MAX || !parse_number(&text, 16, 0xFF, &value)) {
                return 0;
            }
            packet->bytes[packet->length++] = (uint8_t)value;
        }
        if (*text == ',') {
            text++;
        }
    }
    return n;
}

/* As the tools do: start, begin, work, end; on failure, track off. */
static int cv_tool(port *p, const char *list, bool write, char *words) {
    lok_session session = {0};
    unsigned long cv, value = 0;
    int state = finish(lok_start(&session), &session, p);

    if (state != LOK_DONE) {
        return state;                   /* nothing is powered */
    }
    state = finish(lok_service_begin(&session), &session, p);
    while (state == LOK_DONE && *list) {
        /* a CV over 1024 is for the library to refuse */
        if (!parse_number(&list, 10, 9999, &cv) || (write && !parse_number(&list, 10, 255, &value))) {
            note(true, "cannot read '%s'", list);
            return REFUSED_CALL;
        }
        state = finish(write ? lok_write_cv(&session, (int)cv, (uint8_t)value) : lok_read_cv(&session, (int)cv), &session, p);
        list += strspn(list, ", ");

        if (state == LOK_DONE) {
            size_t at = strlen(words);
            const char *comma = at ? ", " : "";
            if (write) {
                const char *check = session.cv.confirmed == LOK_NONE ? "unchecked" : session.cv.confirmed == LOK_YES ? "confirmed" : "unconfirmed";
                snprintf(words + at, TEXT_MAX - at, "%s%s %s", comma, session.cv.acknowledged == LOK_YES ? "acknowledged" : "unacknowledged", check);
            } else {
                snprintf(words + at, TEXT_MAX - at, "%s%u %s", comma, (unsigned)session.cv.value, session.cv.confirmed == LOK_YES ? "confirmed" : "unconfirmed");
            }
        }
    }
    if (state == LOK_DONE) {
        state = finish(lok_service_end(&session), &session, p);
    }
    if (state != LOK_DONE) {
        lok_track_off(&session);
        run(&session, p);
    }
    return state;
}

static int perform(const char *text, lok_session *session, port *p, char *words) {
    char job[TEXT_MAX];
    const char *rest = text + strcspn(text, " ");
    lok_packet packets[8];
    size_t count;

    snprintf(job, sizeof job, "%.*s", (int)(rest - text), text);
    rest += strspn(rest, " ");

    if (strcmp(job, "open") == 0) {
        lok_session fresh = {0};
        snprintf(words, TEXT_MAX, "done");
        return finish(lok_start(&fresh), &fresh, p);
    }
    if (strcmp(job, "read-cv") == 0 || strcmp(job, "write-cv") == 0) {
        return cv_tool(p, rest, job[0] == 'w', words);
    }
    if (strcmp(job, "query") == 0) {
        int state = finish(lok_query(session), session, p);
        for (int i = 0; i < 9 && state == LOK_DONE; i++) {
            const uint8_t *a = session->answers[i];
            size_t at = strlen(words);
            snprintf(words + at, TEXT_MAX - at, "%s%02X %02X %02X %02X", i ? ", " : "", (unsigned)a[0], (unsigned)a[1], (unsigned)a[2], (unsigned)a[3]);
        }
        return state;
    }
    snprintf(words, TEXT_MAX, "done");
    if (strcmp(job, "track") == 0) {
        /* not expressible in C */
        const char *current = rest + strcspn(rest, " ");
        current += strspn(current, " ");
        if (strncmp(rest, "off", 3) == 0) {
            if (*current) {
                return REFUSED_CALL;
            }
            lok_track_off(session);
            return finish(true, session, p);
        }
        if (strncmp(rest, "main", 4) != 0 && strncmp(rest, "programming", 11) != 0) {
            note(true, "unknown track mode in '%s'", text);
            return REFUSED_CALL;
        }
        if (!*current) {
            return REFUSED_CALL;
        }
        lok_mode mode = rest[0] == 'm' ? LOK_MAIN : LOK_PROGRAMMING;
        unsigned long milliamps;
        if (!parse_number(&current, 10, 9999, &milliamps)) {
            note(true, "cannot read '%s'", text);
            return REFUSED_CALL;
        }
        return finish(lok_track(session, mode, (int)milliamps), session, p);
    }
    if (strcmp(job, "acknowledgement") == 0) {
        return finish(lok_acknowledgement(session), session, p);
    }
    if (strcmp(job, "motorola") == 0) {
        uint8_t bytes[BYTES_MAX];
        if (!parse_hex(rest, bytes, &count) || count != 3) {
            note(true, "cannot read '%s'", text);
            return REFUSED_CALL;
        }
        return finish(lok_motorola(session, bytes), session, p);
    }
    if (strcmp(job, "dcc") == 0) {
        lok_mode mode = rest[0] == 'm' ? LOK_MAIN : LOK_PROGRAMMING;
        rest += strcspn(rest, " ");
        count = parse_packets(rest, true, packets);
        if (!count) {
            note(true, "cannot read '%s'", text);
            return REFUSED_CALL;
        }
        int state = finish(lok_dcc(session, mode, packets, count), session, p);
        words[0] = '\0';
        for (size_t i = 0; i < count && state == LOK_DONE; i++) {
            size_t at = strlen(words);
            const char *word = session->acks[i] == LOK_NONE ? "none" : session->acks[i] == LOK_YES ? "yes" : "no";
            snprintf(words + at, TEXT_MAX - at, "%s%s", i ? " " : "", word);
        }
        return state;
    }
    if (strcmp(job, "main-packet") == 0) {
        count = parse_packets(rest, false, packets);
        if (!count) {
            note(true, "cannot read '%s'", text);
            return REFUSED_CALL;
        }
        return finish(lok_dcc(session, LOK_MAIN, packets, count), session, p);
    }
    note(true, "unknown request '%s'", text);
    return REFUSED_CALL;
}

/* The files' "result error" values. */
static const struct {
    const char *text;
    int state;
} errors[] = {
    { "10 answered", LOK_ERROR_REFUSED },
    { "02 00 answered", LOK_ERROR_REPLY },
    { "34 answered", LOK_ERROR_TRACK_OFF },
    { "The track is off.", LOK_ERROR_TRACK_OFF },
    { "overcurrent", LOK_ERROR_OVERCURRENT },
    { "Nothing arrived", LOK_ERROR_TIMEOUT },
    { "in 10 tries", LOK_ERROR_TIMEOUT },
    { "no acknowledgement byte", LOK_ERROR_REPLY },
    { "not from the device", LOK_ERROR_REPLY },
    { "up to 400 mA", REFUSED_CALL },
    { "steps of 10 mA", REFUSED_CALL },
    { "1130", REFUSED_CALL },
    { "needs a current", REFUSED_CALL },
    { "Off takes no current", REFUSED_CALL },
};

static const char *state_name(int state) {
    static const char *const names[] = {
        "done", "busy", "a timeout", "a reply that cannot be used", "a refusal",
        "the track off", "an overcurrent"
    };
    return state == REFUSED_CALL ? "a refused call" : names[state];
}

static void check(const request *r, int state, const char *words) {
    if (strncmp(r->result, "error ", 6) == 0) {
        for (size_t i = 0; i < sizeof errors / sizeof errors[0]; i++) {
            if (strcmp(r->result + 6, errors[i].text) == 0) {
                if (state != errors[i].state) {
                    note(false, "%s: %s, not %s", r->text, state_name(state), state_name(errors[i].state));
                }
                return;
            }
        }
        note(true, "no meaning here for '%s'", r->result);
    } else if (state != LOK_DONE) {
        note(false, "%s: %s, not '%s'", r->text, state_name(state), r->result);
    } else if (strcmp(words, r->result) != 0) {
        note(false, "%s: '%s', not '%s'", r->text, words, r->result);
    }
}

static bool for_the_tools(const request *r) {
    return strncmp(r->text, "set-", 4) == 0;        /* PowerShell tools' tests */
}

static void play(const exchange *file, int way) {
    lok_session session = {0};

    for (size_t i = 0; i < file->request_count && !failure[0]; i++) {
        const request *r = &file->requests[i];
        port p = {0};
        char words[TEXT_MAX] = "";

        if (for_the_tools(r)) {
            continue;
        }
        p.steps = file->steps + r->first;
        p.count = r->steps;
        p.way = way;
        if (r->count >= 0) {
            session.sequence = (uint8_t)r->count;
        }
        int state = perform(r->text, &session, &p, words);
        if (!failure[0]) {
            check(r, state, words);
        }
        if (!failure[0] && p.at != p.count) {
            note(false, "stopped before line %d", p.steps[p.at].line);
        }
    }
}

static const char *base_name(const char *path) {
    const char *name = path;

    for (const char *c = path; *c; c++) {
        if (*c == '/' || *c == '\\') {
            name = c + 1;
        }
    }
    return name;
}

int main(int argc, char **argv) {
    static exchange file;
    bool must_fail = argc > 1 && strcmp(argv[1], "--must-fail") == 0;
    int first = must_fail ? 2 : 1;
    int failed = 0;

    if (argc <= first) {
        printf("FAILED  no file to play\n");
        return 1;
    }
    for (int f = first; f < argc; f++) {
        const char *name = base_name(argv[f]);
        const char *folder = must_fail ? "broken/" : "";
        size_t tools = 0;
        int way = 0;

        failure[0] = '\0';
        if (!load(argv[f], &file)) {
            printf("FAILED  %s%s: %s\n", folder, name, failure);
            failed++;
            continue;
        }
        for (size_t i = 0; i < file.request_count; i++) {
            tools += for_the_tools(&file.requests[i]);
        }
        if (tools == file.request_count && !must_fail) {
            printf("skipped %s: set- requests test the PowerShell tools\n", name);
            continue;
        }
        for (; way < WAYS; way++) {
            failure[0] = '\0';
            play(&file, way);
            bool as_expected = must_fail ? failure[0] && !unusable : !failure[0];
            if (!as_expected) {
                printf("FAILED  %s%s (%s): %s\n", folder, name, way_names[way], failure[0] ? failure : "it passed");
                break;
            }
        }
        if (way < WAYS) {
            failed++;
        } else if (must_fail) {
            printf("ok      broken/%s is refused\n", name);
        } else if (tools) {
            printf("ok      %s, %u set- requests skipped\n", name, (unsigned)tools);
        } else {
            printf("ok      %s\n", name);
        }
    }
    printf("%d failed\n", failed);
    return failed != 0;
}
