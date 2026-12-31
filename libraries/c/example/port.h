/* Copyright (c) 2026 Lukas Brinias
 * SPDX-License-Identifier: MIT
 *
 * lok-check's serial port (protocol.md, section 4) and Ctrl+C. */
#ifndef PORT_H
#define PORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct port port;

/* Also takes Ctrl+C until port_close; NULL on failure, reason printed. */
port *port_open(const char *name);

/* False if not all was written: it gives up on a port that stalls for 1 s, but not on Ctrl+C. */
bool port_write(port *p, const uint8_t *bytes, size_t length);

/* Returns the bytes read, 0 on timeout or Ctrl+C, -1 if the port failed. */
int port_read(port *p, uint8_t *bytes, size_t capacity, uint32_t wait_ms);

void port_close(port *p);

bool port_interrupted(void);
void port_clear_interrupt(void);

#endif
