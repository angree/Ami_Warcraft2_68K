/* net_host.c - w2_net.h for the host test build (build/build-host*.{sh,ps1}): Winsock on Windows,
 * POSIX sockets elsewhere. Same behaviour as net_amiga.c: non-blocking, TCP_NODELAY, never waits.
 * W2_NOSTACK=1 makes wnet_init fail (tests the "no TCP/IP stack" path). */
#include <stdlib.h>
#include <string.h>
#include "w2_net.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET sock_t;
#define SOCK_BAD INVALID_SOCKET
#define closesock closesocket
static int would_block(void) { int e = WSAGetLastError(); return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS || e == WSAEALREADY; }
static void nonblock(sock_t s) { u_long one = 1; ioctlsocket(s, FIONBIO, &one); }
#else
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
typedef int sock_t;
#define SOCK_BAD (-1)
#define closesock close
static int would_block(void) { return errno == EWOULDBLOCK || errno == EAGAIN || errno == EINPROGRESS || errno == EALREADY; }
static void nonblock(sock_t s) { fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK); }
#endif

/* handles are indices into this table (a Winsock SOCKET does not fit an int) */
#define MAXS 16
static sock_t g_s[MAXS];
static int g_used[MAXS], g_up;
static const char *g_err = "";

const char *wnet_error(void) { return g_err; }

static int add(sock_t s)
{
	int i;
	for (i = 0; i < MAXS; i++) if (!g_used[i]) { g_used[i] = 1; g_s[i] = s; return i; }
	closesock(s);
	g_err = "Too many sockets.";
	return -1;
}

static int ok(int h) { return g_up && h >= 0 && h < MAXS && g_used[h]; }

int wnet_init(void)
{
	const char *ns = getenv("W2_NOSTACK");
	if (ns && atoi(ns)) { g_err = "No TCP/IP stack (bsdsocket.library) is running."; return -1; }
	if (g_up) return 0;
#ifdef _WIN32
	{ WSADATA d; if (WSAStartup(MAKEWORD(2, 2), &d)) { g_err = "Winsock failed."; return -1; } }
#endif
	memset(g_used, 0, sizeof g_used);
	g_up = 1;
	return 0;
}

void wnet_shutdown(void)
{
	int i;
	if (!g_up) return;
	for (i = 0; i < MAXS; i++) if (g_used[i]) { closesock(g_s[i]); g_used[i] = 0; }
#ifdef _WIN32
	WSACleanup();
#endif
	g_up = 0;
}

static sock_t new_socket(void)
{
	int one = 1;
	sock_t s = socket(AF_INET, SOCK_STREAM, 0);
	if (s == SOCK_BAD) { g_err = "Cannot create a socket."; return SOCK_BAD; }
	nonblock(s);
	setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
	return s;
}

int wnet_listen(int port)
{
	struct sockaddr_in a;
	int one = 1;
	sock_t s;
	if (!g_up) return -1;
	s = new_socket();
	if (s == SOCK_BAD) return -1;
#ifndef _WIN32
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
#else
	(void)one;
#endif
	memset(&a, 0, sizeof a);
	a.sin_family = AF_INET;
	a.sin_port = htons((unsigned short)port);
	a.sin_addr.s_addr = htonl(INADDR_ANY);
	if (bind(s, (struct sockaddr *)&a, sizeof a) < 0) { g_err = "The port is in use."; closesock(s); return -1; }
	if (listen(s, 4) < 0) { g_err = "Cannot listen on the port."; closesock(s); return -1; }
	return add(s);
}

int wnet_accept(int ls)
{
	struct sockaddr_in a;
	socklen_t al = sizeof a;
	int one = 1;
	sock_t s;
	if (!ok(ls)) return -1;
	s = accept(g_s[ls], (struct sockaddr *)&a, &al);
	if (s == SOCK_BAD) return -1;
	nonblock(s);
	setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
	return add(s);
}

int wnet_connect(const char *host, int port)
{
	struct sockaddr_in a;
	sock_t s;
	if (!g_up) return -1;
	memset(&a, 0, sizeof a);
	a.sin_family = AF_INET;
	a.sin_port = htons((unsigned short)port);
	a.sin_addr.s_addr = inet_addr(host);
	if (a.sin_addr.s_addr == INADDR_NONE) {
		struct hostent *h = gethostbyname(host);
		if (!h || !h->h_addr_list[0]) { g_err = "Unknown host name."; return -1; }
		memcpy(&a.sin_addr, h->h_addr_list[0], 4);
	}
	s = new_socket();
	if (s == SOCK_BAD) return -1;
	if (connect(s, (struct sockaddr *)&a, sizeof a) < 0 && !would_block()) { g_err = "Connection refused."; closesock(s); return -1; }
	return add(s);
}

int wnet_connected(int h)
{
	fd_set w, x;
	struct timeval tv;
	int err = 0, r;
	socklen_t el = sizeof err;
	if (!ok(h)) return -1;
	FD_ZERO(&w); FD_ZERO(&x);
	FD_SET(g_s[h], &w); FD_SET(g_s[h], &x);
	tv.tv_sec = 0; tv.tv_usec = 0;
	r = select((int)g_s[h] + 1, NULL, &w, &x, &tv);
	if (r < 0) { g_err = "Connection failed."; return -1; }
	if (r == 0) return 0;
	if (getsockopt(g_s[h], SOL_SOCKET, SO_ERROR, (char *)&err, &el) < 0 || err != 0 || FD_ISSET(g_s[h], &x)) {
		g_err = "Connection refused.";
		return -1;
	}
	return FD_ISSET(g_s[h], &w) ? 1 : 0;
}

int wnet_send(int h, const void *buf, int n)
{
	int r;
	if (!ok(h)) return -1;
	if (n <= 0) return 0;
	r = (int)send(g_s[h], (const char *)buf, n, 0);
	if (r < 0) { if (would_block()) return 0; g_err = "Connection lost."; return -1; }
	return r;
}

int wnet_recv(int h, void *buf, int n)
{
	int r;
	if (!ok(h)) return -1;
	r = (int)recv(g_s[h], (char *)buf, n, 0);
	if (r == 0) { g_err = "The other side closed the connection."; return -1; }
	if (r < 0) { if (would_block()) return 0; g_err = "Connection lost."; return -1; }
	return r;
}

void wnet_close(int h)
{
	if (!ok(h)) return;
	closesock(g_s[h]);
	g_used[h] = 0;
}
