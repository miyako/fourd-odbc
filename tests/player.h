/* fourd-odbc tests - a stand-in for the 4D SQL server.
 * Copyright (c) 2026 Keisuke Miyako. SPDX-License-Identifier: MIT */
#ifndef PLAYER_H
#define PLAYER_H

#include <stdbool.h>

typedef enum { TLS_NONE, TLS_GOOD, TLS_WRONG_NAME, TLS_EXPIRED } TlsKind;

/* Both return the port to connect to. */
int player_replay(const char *file, TlsKind tls);
int player_record(const char *file, const char *host, int port);
/* False if the client did not send what it sent when recorded; says so. */
bool player_stop(void);
/* Writes the certificate of the authority that signed the test certificates. */
bool player_write_ca(const char *file);
void player_sleep(int milliseconds);

#endif
