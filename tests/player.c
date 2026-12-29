/*
 * fourd-odbc tests - a stand-in for the 4D SQL server.
 *
 * Records conversations with a real server, and plays the server's part from
 * such a recording. The format is that of PDO_4D: "C " and "S " lines hold what
 * client and server sent, with C-style escapes; "--" separates connections; "X"
 * is where the server hangs up by itself; "#" starts a comment. One addition:
 * \{count:text} is text repeated, so that a megabyte stays readable.
 *
 * In a replay the client has to send exactly the recorded bytes. Where the
 * recording ends, the server falls silent.
 *
 * Copyright (c) 2026 Keisuke Miyako
 * SPDX-License-Identifier: MIT
 */
#ifdef _WIN32
# define WIN32_LEAN_AND_MEAN
# include <winsock2.h>
# include <ws2tcpip.h>
# include <process.h>
typedef SOCKET Socket;
# define close_socket closesocket
#else
# include <arpa/inet.h>
# include <netinet/in.h>
# include <pthread.h>
# include <signal.h>
# include <sys/select.h>
# include <sys/socket.h>
# include <unistd.h>
typedef int Socket;
# define INVALID_SOCKET (-1)
# define close_socket close
#endif

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "player.h"

typedef struct {
	char kind;
	char *data;
	size_t length, capacity;
} Step;

typedef struct {
	Step *steps;
	int count;
} Conversation;

typedef struct {
	Socket client, server; /* server only when recording */
	SSL *ssl;
	int conversation, at;
	size_t seen; /* of the bytes of the present step */
	bool open;
} Link;

#define MAX_LINKS 64
static struct {
	Socket listener;
	volatile bool stop;
	bool recording, failed;
	char file[1024], host[256];
	int port;
	SSL_CTX *tls;
	Conversation conversations[MAX_LINKS];
	int conversation_count;
	Link links[MAX_LINKS];
	int link_count;
#ifdef _WIN32
	HANDLE thread;
#else
	pthread_t thread;
#endif
} P;

void player_sleep(int milliseconds)
{
#ifdef _WIN32
	Sleep((DWORD)milliseconds);
#else
	struct timespec t = {milliseconds / 1000, milliseconds % 1000 * 1000000L};
	nanosleep(&t, NULL);
#endif
}

/* ---- recordings ---- */

static void add(Step *step, const char *data, size_t length)
{
	if (step->length + length + 1 > step->capacity) {
		step->capacity = (step->length + length + 1) * 2;
		step->data = realloc(step->data, step->capacity);
	}
	memcpy(step->data + step->length, data, length);
	step->length += length;
}

static Step *new_step(Conversation *c, char kind)
{
	c->steps = realloc(c->steps, (size_t)(c->count + 1) * sizeof(Step));
	memset(&c->steps[c->count], 0, sizeof(Step));
	c->steps[c->count].kind = kind;
	return &c->steps[c->count++];
}

static const char *unescape_one(const char *p, char *out)
{
	static const char letters[] = "abtnvfr", values[] = "\a\b\t\n\v\f\r";
	const char *found;

	if (*p != '\\') {
		*out = *p;
		return p + 1;
	}
	p++;
	if (*p >= '0' && *p <= '7') {
		int value = 0, i;

		for (i = 0; i < 3 && *p >= '0' && *p <= '7'; i++) {
			value = value * 8 + (*p++ - '0');
		}
		*out = (char)value;
		return p;
	}
	found = *p ? strchr(letters, *p) : NULL;
	*out = found ? values[found - letters] : *p;
	return p + 1;
}

static void unescape(Step *step, const char *p)
{
	size_t capacity = strlen(p) + 1, n = 0;
	char *buffer = malloc(capacity);

	while (*p) {
		if (p[0] == '\\' && p[1] == '{') {
			char *end, *unit;
			size_t length = 0;
			long i, count = strtol(p + 2, &end, 10);

			add(step, buffer, n);
			n = 0;
			unit = malloc(strlen(end));
			for (p = end + 1; *p != '}'; length++) {
				p = unescape_one(p, &unit[length]);
			}
			p++;
			for (i = 0; i < count; i++) {
				add(step, unit, length);
			}
			free(unit);
			continue;
		}
		p = unescape_one(p, &buffer[n++]);
	}
	add(step, buffer, n);
	free(buffer);
}

static bool load(void)
{
	FILE *f = fopen(P.file, "rb");
	char *text, *line, *next;
	long size;

	if (!f) {
		fprintf(stderr, "  there is no recording %s\n", P.file);
		return false;
	}
	fseek(f, 0, SEEK_END);
	size = ftell(f);
	rewind(f);
	text = calloc((size_t)size + 1, 1);
	if (fread(text, 1, (size_t)size, f) != (size_t)size) {
		size = 0;
	}
	fclose(f);
	P.conversation_count = 1;
	for (line = text; line && *line; line = next) {
		next = strchr(line, '\n');
		if (next) {
			*next++ = '\0';
		}
		line[strcspn(line, "\r")] = '\0';
		if (strcmp(line, "--") == 0) {
			P.conversation_count++;
		} else if (*line == 'C' || *line == 'S' || *line == 'X') {
			Step *step = new_step(&P.conversations[P.conversation_count - 1], *line);

			if (*line != 'X') {
				unescape(step, line + 2);
			}
		}
	}
	free(text);
	return true;
}

static void write_byte(FILE *f, unsigned char c)
{
	static const char letters[] = "abtnvfr", values[] = "\a\b\t\n\v\f\r";
	const char *found = c ? strchr(values, c) : NULL;

	if (found) {
		fprintf(f, "\\%c", letters[found - values]);
	} else if (c < 32 || c >= 127) {
		fprintf(f, "\\%03o", c);
	} else if (c == '\\' || c == '}') {
		fprintf(f, "\\%c", c);
	} else {
		fputc(c, f);
	}
}

static void write_data(FILE *f, const char *data, size_t length)
{
	size_t i = 0, k;

	while (i < length) {
		size_t period, best = 0, count = 0;

		/* A run of at least 512 bytes with a period of up to 64 */
		for (period = 1; period <= 64 && !best && i + 512 <= length; period++) {
			if (data[i] == data[i + period] && memcmp(data + i, data + i + period, 512 - period) == 0) {
				best = period;
			}
		}
		if (best) {
			for (k = i + best; k < length && data[k] == data[k - best]; k++) {
			}
			count = (k - i) / best;
			fprintf(f, "\\{%lu:", (unsigned long)count);
			for (k = 0; k < best; k++) {
				write_byte(f, (unsigned char)data[i + k]);
			}
			fputc('}', f);
			i += count * best;
		} else {
			write_byte(f, (unsigned char)data[i++]);
		}
	}
}

static void save(void)
{
	FILE *f = fopen(P.file, "wb");
	int i, j;

	if (!f) {
		P.failed = true;
		return;
	}
	for (i = 0; i < P.conversation_count; i++) {
		if (i) {
			fputs("--\n", f);
		}
		for (j = 0; j < P.conversations[i].count; j++) {
			Step *step = &P.conversations[i].steps[j];

			fprintf(f, "%c ", step->kind);
			write_data(f, step->data, step->length);
			fputc('\n', f);
		}
	}
	fclose(f);
}

/* ---- TLS ---- */

static EVP_PKEY *ca_key;
static X509 *ca_cert;

static X509 *make_certificate(EVP_PKEY *key, const char *name, const char *alternative, long from, long to, bool authority)
{
	X509 *cert = X509_new();
	X509_NAME *subject = X509_get_subject_name(cert);
	X509V3_CTX context;
	X509_EXTENSION *extension;

	X509_set_version(cert, 2);
	ASN1_INTEGER_set(X509_get_serialNumber(cert), authority ? 1 : 2);
	X509_gmtime_adj(X509_getm_notBefore(cert), from);
	X509_gmtime_adj(X509_getm_notAfter(cert), to);
	X509_set_pubkey(cert, key);
	X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC, (const unsigned char *)name, -1, -1, 0);
	X509_set_issuer_name(cert, authority ? subject : X509_get_subject_name(ca_cert));
	X509V3_set_ctx(&context, authority ? cert : ca_cert, cert, NULL, NULL, 0);
	extension = X509V3_EXT_conf_nid(NULL, &context, NID_basic_constraints, authority ? "critical,CA:TRUE" : "CA:FALSE");
	X509_add_ext(cert, extension, -1);
	X509_EXTENSION_free(extension);
	extension = X509V3_EXT_conf_nid(NULL, &context, NID_subject_key_identifier, "hash");
	X509_add_ext(cert, extension, -1);
	X509_EXTENSION_free(extension);
	if (alternative) {
		extension = X509V3_EXT_conf_nid(NULL, &context, NID_subject_alt_name, alternative);
		X509_add_ext(cert, extension, -1);
		X509_EXTENSION_free(extension);
	}
	X509_sign(cert, authority ? key : ca_key, EVP_sha256());
	return cert;
}

static void make_authority(void)
{
	if (!ca_cert) {
		ca_key = EVP_EC_gen("P-256");
		ca_cert = make_certificate(ca_key, "fourd-odbc test authority", NULL, -86400, 86400, true);
	}
}

bool player_write_ca(const char *file)
{
	BIO *out = BIO_new_file(file, "wb");
	bool ok;

	make_authority();
	ok = out && PEM_write_bio_X509(out, ca_cert);
	BIO_free(out);
	return ok;
}

static SSL_CTX *make_tls(TlsKind kind)
{
	SSL_CTX *context = SSL_CTX_new(TLS_server_method());
	EVP_PKEY *key = EVP_EC_gen("P-256");
	X509 *cert;

	make_authority();
	cert = make_certificate(key, "server", kind == TLS_WRONG_NAME ? "DNS:other.example" : "DNS:localhost,IP:127.0.0.1",
		-7200, kind == TLS_EXPIRED ? -3600 : 86400, false);
	SSL_CTX_use_certificate(context, cert);
	SSL_CTX_use_PrivateKey(context, key);
	X509_free(cert);
	EVP_PKEY_free(key);
	return context;
}

/* ---- the server ---- */

static void send_all(Link *link, Socket to, const char *data, size_t length)
{
	while (length) {
		int n = link->ssl ? SSL_write(link->ssl, data, (int)length) : (int)send(to, data, (int)(length > 65536 ? 65536 : length), 0);

		if (n <= 0) {
			link->open = false;
			return;
		}
		data += n;
		length -= (size_t)n;
	}
}

static void show(const char *what, const char *data, size_t length)
{
	fprintf(stderr, "  %s ", what);
	write_data(stderr, data, length > 600 ? 600 : length);
	fputc('\n', stderr);
}

/* Everything up to the next thing that the client has to say. */
static void play(Link *link)
{
	Conversation *c = &P.conversations[link->conversation];

	while (link->open && link->at < c->count && c->steps[link->at].kind != 'C') {
		Step *step = &c->steps[link->at++];

		if (step->kind == 'X') {
			link->open = false;
		} else {
			send_all(link, link->client, step->data, step->length);
		}
	}
}

static void hear(Link *link, const char *data, size_t length)
{
	Conversation *c = &P.conversations[link->conversation];

	while (link->open && length) {
		Step *step = link->at < c->count ? &c->steps[link->at] : NULL;
		size_t n = step ? step->length - link->seen : 0;

		n = n < length ? n : length;
		if (!step || memcmp(step->data + link->seen, data, n) != 0) {
			P.failed = true;
			link->open = false;
			show("the client sent    ", data, length);
			show("instead of         ", step ? step->data + link->seen : "", step ? step->length - link->seen : 0);
			return;
		}
		data += n;
		length -= n;
		link->seen += n;
		if (link->seen == step->length) {
			link->seen = 0;
			link->at++;
			play(link);
		}
	}
}

static void note(Link *link, char kind, const char *data, size_t length)
{
	Conversation *c = &P.conversations[link->conversation];
	Step *last = c->count ? &c->steps[c->count - 1] : NULL;

	add(last && last->kind == kind ? last : new_step(c, kind), data, length);
}

static void hang_up(Link *link)
{
	if (link->ssl) {
		SSL_shutdown(link->ssl);
		SSL_free(link->ssl);
		link->ssl = NULL;
	}
	close_socket(link->client);
	if (link->server != INVALID_SOCKET) {
		close_socket(link->server);
	}
	link->client = link->server = INVALID_SOCKET;
	link->open = false;
}

static void welcome(void)
{
	Socket client = accept(P.listener, NULL, NULL);
	Link *link = &P.links[P.link_count];
	struct sockaddr_in address;

	if (client == INVALID_SOCKET) {
		return;
	}
	if (P.link_count == MAX_LINKS) {
		close_socket(client);
		return;
	}
	memset(link, 0, sizeof(*link));
	link->client = client;
	link->server = INVALID_SOCKET;
	link->open = true;
#ifdef __APPLE__
	{
		int on = 1;
		setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
	}
#endif
	if (P.tls) {
		link->ssl = SSL_new(P.tls);
		SSL_set_fd(link->ssl, (int)client);
		if (SSL_accept(link->ssl) != 1) { /* the client refused the certificate, or speaks no TLS */
			SSL_free(link->ssl);
			link->ssl = NULL;
			close_socket(client);
			return;
		}
	}
	link->conversation = P.link_count++;
	if (P.recording) {
		memset(&address, 0, sizeof(address));
		address.sin_family = AF_INET;
		address.sin_port = htons((unsigned short)P.port);
		inet_pton(AF_INET, P.host, &address.sin_addr);
		link->server = socket(AF_INET, SOCK_STREAM, 0);
		P.conversation_count = P.link_count;
		if (connect(link->server, (struct sockaddr *)&address, sizeof(address)) != 0) {
			P.failed = true;
			hang_up(link);
		}
	} else if (link->conversation >= P.conversation_count) {
		fprintf(stderr, "  one connection more than was recorded\n");
		P.failed = true;
		hang_up(link);
	} else {
		play(link);
	}
}

static void serve(void)
{
	static char buffer[65536];
	int i, n;

	while (!P.stop) {
		struct timeval timeout = {0, 20000};
		fd_set set;
		Socket highest = P.listener;

		FD_ZERO(&set);
		FD_SET(P.listener, &set);
		for (i = 0; i < P.link_count; i++) {
			if (P.links[i].open) {
				FD_SET(P.links[i].client, &set);
				highest = P.links[i].client > highest ? P.links[i].client : highest;
				if (P.links[i].server != INVALID_SOCKET) {
					FD_SET(P.links[i].server, &set);
					highest = P.links[i].server > highest ? P.links[i].server : highest;
				}
			}
		}
		if (select((int)highest + 1, &set, NULL, NULL, &timeout) <= 0) {
			continue;
		}
		for (i = 0; i < P.link_count; i++) {
			Link *link = &P.links[i];

			if (!link->open) {
				continue;
			}
			if (FD_ISSET(link->client, &set)) {
				do {
					n = link->ssl ? SSL_read(link->ssl, buffer, sizeof(buffer)) : (int)recv(link->client, buffer, sizeof(buffer), 0);
					if (n <= 0) {
						link->open = false;
					} else if (P.recording) {
						note(link, 'C', buffer, (size_t)n);
						send_all(link, link->server, buffer, (size_t)n);
					} else {
						hear(link, buffer, (size_t)n);
					}
				} while (link->open && link->ssl && SSL_pending(link->ssl));
			}
			if (link->open && link->server != INVALID_SOCKET && FD_ISSET(link->server, &set)) {
				n = (int)recv(link->server, buffer, sizeof(buffer), 0);
				if (n <= 0) {
					link->open = false;
				} else {
					note(link, 'S', buffer, (size_t)n);
					send_all(link, link->client, buffer, (size_t)n);
				}
			}
			if (!link->open) {
				hang_up(link);
			}
		}
		if (FD_ISSET(P.listener, &set)) {
			welcome();
		}
	}
	for (i = 0; i < P.link_count; i++) {
		if (P.links[i].client != INVALID_SOCKET) {
			hang_up(&P.links[i]);
		}
	}
}

#ifdef _WIN32
static unsigned __stdcall run(void *unused)
{
	(void)unused;
	serve();
	return 0;
}
#else
static void *run(void *unused)
{
	(void)unused;
	serve();
	return NULL;
}
#endif

static int start(void)
{
	struct sockaddr_in address;
	socklen_t length = sizeof(address);
#ifdef _WIN32
	WSADATA data;
	WSAStartup(MAKEWORD(2, 2), &data);
#else
	sigset_t set, before;
#endif

	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	P.listener = socket(AF_INET, SOCK_STREAM, 0);
	if (bind(P.listener, (struct sockaddr *)&address, sizeof(address)) != 0 || listen(P.listener, 16) != 0
			|| getsockname(P.listener, (struct sockaddr *)&address, &length) != 0) {
		return 0;
	}
#ifdef _WIN32
	P.thread = (HANDLE)_beginthreadex(NULL, 0, run, NULL, 0, NULL);
#else
	/* The player may lose its client; the driver has to look after itself. */
	sigemptyset(&set);
	sigaddset(&set, SIGPIPE);
	pthread_sigmask(SIG_BLOCK, &set, &before);
	pthread_create(&P.thread, NULL, run, NULL);
	pthread_sigmask(SIG_SETMASK, &before, NULL);
#endif
	return ntohs(address.sin_port);
}

int player_replay(const char *file, TlsKind tls)
{
	memset(&P, 0, sizeof(P));
	snprintf(P.file, sizeof(P.file), "%s", file);
	if (tls != TLS_NONE) {
		P.tls = make_tls(tls);
	}
	return load() ? start() : 0;
}

int player_record(const char *file, const char *host, int port)
{
	memset(&P, 0, sizeof(P));
	P.recording = true;
	P.port = port;
	snprintf(P.file, sizeof(P.file), "%s", file);
	snprintf(P.host, sizeof(P.host), "%s", host);
	return start();
}

bool player_stop(void)
{
	int i, j;

	P.stop = true;
#ifdef _WIN32
	WaitForSingleObject(P.thread, INFINITE);
	CloseHandle(P.thread);
#else
	pthread_join(P.thread, NULL);
#endif
	close_socket(P.listener);
	if (P.recording) {
		save();
	}
	for (i = 0; i < MAX_LINKS; i++) {
		for (j = 0; j < P.conversations[i].count; j++) {
			free(P.conversations[i].steps[j].data);
		}
		free(P.conversations[i].steps);
		P.conversations[i].steps = NULL;
		P.conversations[i].count = 0;
	}
	SSL_CTX_free(P.tls);
	P.tls = NULL;
	return !P.failed;
}
