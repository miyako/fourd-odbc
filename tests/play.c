/*
 * fourd-odbc tests - the stand-in server as a program, for real clients.
 *
 *   play FILE COMMAND [ARGUMENT...]                    plays FILE to the command
 *   play --record HOST:PORT FILE COMMAND [ARGUMENT...]  records FILE
 *
 * The command finds the port in the environment variable FOURD_PORT. The exit
 * code is that of the command, or 1 if it did not send what was recorded.
 *
 * Copyright (c) 2026 Keisuke Miyako
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
# include <process.h>
# define putenv _putenv
#else
# include <sys/wait.h>
# include <unistd.h>
#endif

#include "player.h"

int main(int argc, char **argv)
{
	int port, status = 1, at = 1;
	static char variable[40];
	char *host = NULL;

	if (argc > 4 && strcmp(argv[1], "--record") == 0) {
		host = argv[2];
		at = 3;
	}
	if (argc < at + 2) {
		fprintf(stderr, "usage: play [--record HOST:PORT] FILE COMMAND [ARGUMENT...]\n");
		return 2;
	}
	if (host) {
		char *colon = strchr(host, ':');
		int to = colon ? atoi(colon + 1) : 19812;

		if (colon) {
			*colon = '\0';
		}
		port = player_record(argv[at], host, to);
	} else {
		port = player_replay(argv[at], TLS_NONE);
	}
	if (!port) {
		return 1;
	}
	snprintf(variable, sizeof(variable), "FOURD_PORT=%d", port);
	putenv(variable);
#ifdef _WIN32
	status = (int)_spawnvp(_P_WAIT, argv[at + 1], (const char *const *)argv + at + 1);
#else
	{
		pid_t child = fork();

		if (child == 0) {
			execvp(argv[at + 1], argv + at + 1);
			perror(argv[at + 1]);
			_exit(127);
		}
		waitpid(child, &status, 0);
		status = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
	}
#endif
	if (!player_stop() && status == 0) {
		status = 1;
	}
	return status;
}
