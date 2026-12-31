/* Copyright (c) 2026 Lukas Brinias
 * SPDX-License-Identifier: MIT
 *
 * port.h on Windows. */
#include <stdio.h>
#include <stdlib.h>
#include <windows.h>

#include "port.h"

#define SLICE_MS 50     /* how often port_read looks for Ctrl+C */

struct port {
    HANDLE handle;
};

static volatile LONG interrupted;

static BOOL WINAPI on_control(DWORD event) {
    if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT) {
        return FALSE;               /* a closed window ends the program */
    }
    InterlockedExchange(&interrupted, 1);
    return TRUE;
}

bool port_interrupted(void) {
    return interrupted != 0;
}

void port_clear_interrupt(void) {
    InterlockedExchange(&interrupted, 0);
}

static bool configure(HANDLE handle) {
    DCB dcb = { 0 };

    dcb.DCBlength = sizeof dcb;
    if (!GetCommState(handle, &dcb)) {
        return false;
    }
    /* The last program may have left anything set. */
    dcb.BaudRate = CBR_115200;
    dcb.ByteSize = 8;
    dcb.Parity = NOPARITY;
    dcb.StopBits = ONESTOPBIT;
    dcb.fBinary = TRUE;
    dcb.fParity = FALSE;
    dcb.fOutxCtsFlow = FALSE;
    dcb.fOutxDsrFlow = FALSE;
    dcb.fDtrControl = DTR_CONTROL_DISABLE;
    dcb.fRtsControl = RTS_CONTROL_ENABLE;
    dcb.fDsrSensitivity = FALSE;
    dcb.fTXContinueOnXoff = TRUE;
    dcb.fOutX = FALSE;
    dcb.fInX = FALSE;
    dcb.fErrorChar = FALSE;
    dcb.fNull = FALSE;              /* 00 is data */
    dcb.fAbortOnError = FALSE;

    /* A read returns with what is there or after a slice; a write gives up after 1 s. */
    COMMTIMEOUTS timeouts = { MAXDWORD, MAXDWORD, SLICE_MS, 0, 1000 };

    return SetCommState(handle, &dcb) && SetCommTimeouts(handle, &timeouts);
}

static const char *why(DWORD error) {
    switch (error) {
    case ERROR_FILE_NOT_FOUND: return "there is no such port";
    case ERROR_ACCESS_DENIED:  return "another program has it";
    default:                   return "Windows refused";
    }
}

port *port_open(const char *name) {
    char path[64];

    snprintf(path, sizeof path, "\\\\.\\%s", name);     /* COM10 and up need the prefix */
    HANDLE handle = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (handle == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        fprintf(stderr, "cannot open %s: %s (error %lu)\n", name, why(error), error);
        return NULL;
    }
    port *p = malloc(sizeof *p);
    if (!p || !configure(handle) || !SetConsoleCtrlHandler(on_control, TRUE)) {
        fprintf(stderr, "cannot set up %s (error %lu)\n", name, GetLastError());
        CloseHandle(handle);
        free(p);
        return NULL;
    }
    p->handle = handle;
    return p;
}

bool port_write(port *p, const uint8_t *bytes, size_t length) {
    DWORD written = 0;

    return length == 0 || (WriteFile(p->handle, bytes, (DWORD)length, &written, NULL) && written == length);
}

int port_read(port *p, uint8_t *bytes, size_t capacity, uint32_t wait_ms) {
    for (uint32_t waited = 0; waited < wait_ms && !port_interrupted(); waited += SLICE_MS) {
        DWORD got = 0;
        if (!ReadFile(p->handle, bytes, (DWORD)capacity, &got, NULL)) {
            return -1;
        }
        if (got > 0) {
            return (int)got;
        }
    }
    return 0;
}

void port_close(port *p) {
    CloseHandle(p->handle);
    SetConsoleCtrlHandler(on_control, FALSE);
    free(p);
}
