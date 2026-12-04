/* net_amiga.c - w2_net.h on bsdsocket.library: AmigaOS 3.x (Roadshow, AmiTCP, Miami, Genesis, WinUAE
 * bsdsocket emulation), AROS (AROSTCP) and MorphOS (NetStack) - the same calls everywhere.
 * The library is opened only when the player opens the network screen (wnet_init), never at start-up:
 * the game runs on machines without any TCP/IP stack. Every socket is non-blocking + TCP_NODELAY. */
#include <string.h>
#include <exec/types.h>
#include <proto/exec.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/filio.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <netdb.h>
#include <proto/socket.h>
#include "w2_net.h"

#ifndef EWOULDBLOCK
#define EWOULDBLOCK 35
#endif
#ifndef EINPROGRESS
#define EINPROGRESS 36
#endif
#ifndef EALREADY
#define EALREADY 37
#endif
#ifndef EISCONN
#define EISCONN 56
#endif

#ifdef __MORPHOS__
typedef LONG w2_socklen;      /* the MorphOS SDK has no socklen_t: lengths are LONG */
#else
typedef socklen_t w2_socklen;
#endif

struct Library *SocketBase;

#define MAXS 16
static long g_open[MAXS];     /* our sockets (closed by wnet_shutdown), -1 = free */
static int g_nopen;
static const char *g_err = "";

static void track(long s)
{
	int i;
	for (i = 0; i < g_nopen; i++) if (g_open[i] < 0) { g_open[i] = s; return; }
	if (g_nopen < MAXS) g_open[g_nopen++] = s;
}

static void untrack(long s)
{
	int i;
	for (i = 0; i < g_nopen; i++) if (g_open[i] == s) g_open[i] = -1;
}

const char *wnet_error(void) { return g_err; }

int wnet_init(void)
{
	if (SocketBase) return 0;
	SocketBase = OpenLibrary((CONST_STRPTR)"bsdsocket.library", 4);
	if (!SocketBase) { g_err = "No TCP/IP stack (bsdsocket.library) is running."; return -1; }
	g_nopen = 0;
	return 0;
}

void wnet_shutdown(void)
{
	int i;
	if (!SocketBase) return;
	for (i = 0; i < g_nopen; i++) if (g_open[i] >= 0) CloseSocket(g_open[i]);
	g_nopen = 0;
	CloseLibrary(SocketBase);
	SocketBase = NULL;
}

static long new_socket(void)
{
	long s, one = 1;
	s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0) { g_err = "Cannot create a socket."; return -1; }
	IoctlSocket(s, FIONBIO, (APTR)&one);
	one = 1;
	setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (APTR)&one, sizeof one);
	track(s);
	return s;
}

int wnet_listen(int port)
{
	struct sockaddr_in a;
	long s, one = 1;
	if (!SocketBase) return -1;
	s = new_socket();
	if (s < 0) return -1;
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (APTR)&one, sizeof one);
	memset(&a, 0, sizeof a);
	a.sin_len = sizeof a;
	a.sin_family = AF_INET;
	a.sin_port = htons((unsigned short)port);
	a.sin_addr.s_addr = htonl(INADDR_ANY);
	if (bind(s, (struct sockaddr *)&a, sizeof a) < 0) { g_err = "The port is in use."; wnet_close((int)s); return -1; }
	if (listen(s, 4) < 0) { g_err = "Cannot listen on the port."; wnet_close((int)s); return -1; }
	return (int)s;
}

int wnet_accept(int ls)
{
	struct sockaddr_in a;
	w2_socklen al = sizeof a;
	long s, one = 1;
	if (!SocketBase || ls < 0) return -1;
	s = accept(ls, (struct sockaddr *)&a, &al);
	if (s < 0) return -1;
	IoctlSocket(s, FIONBIO, (APTR)&one);
	one = 1;
	setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (APTR)&one, sizeof one);
	track(s);
	return (int)s;
}

int wnet_connect(const char *host, int port)
{
	struct sockaddr_in a;
	long s;
	unsigned long ip;
	if (!SocketBase) return -1;
	memset(&a, 0, sizeof a);
	a.sin_len = sizeof a;
	a.sin_family = AF_INET;
	a.sin_port = htons((unsigned short)port);
	ip = inet_addr((STRPTR)host);
	if (ip == 0xFFFFFFFFUL) {
		struct hostent *h = gethostbyname((STRPTR)host);
		if (!h || !h->h_addr_list || !h->h_addr_list[0]) { g_err = "Unknown host name."; return -1; }
		memcpy(&a.sin_addr, h->h_addr_list[0], 4);
	} else a.sin_addr.s_addr = ip;
	s = new_socket();
	if (s < 0) return -1;
	if (connect(s, (struct sockaddr *)&a, sizeof a) < 0) {
		long e = Errno();
		if (e != EINPROGRESS && e != EWOULDBLOCK && e != EALREADY) { g_err = "Connection refused."; wnet_close((int)s); return -1; }
	}
	return (int)s;
}

int wnet_connected(int s)
{
	fd_set w, x;
	struct timeval tv;
	long r, err = 0;
	w2_socklen el = sizeof err;
	if (!SocketBase || s < 0) return -1;
	FD_ZERO(&w); FD_ZERO(&x);
	FD_SET(s, &w); FD_SET(s, &x);
	tv.tv_sec = 0; tv.tv_usec = 0;
	r = WaitSelect(s + 1, NULL, &w, &x, &tv, NULL);
	if (r < 0) { g_err = "Connection failed."; return -1; }
	if (r == 0) return 0;
	if (getsockopt(s, SOL_SOCKET, SO_ERROR, (APTR)&err, &el) < 0 || err != 0 || FD_ISSET(s, &x)) {
		g_err = "Connection refused.";
		return -1;
	}
	return FD_ISSET(s, &w) ? 1 : 0;
}

int wnet_send(int s, const void *buf, int n)
{
	long r;
	if (!SocketBase || s < 0) return -1;
	if (n <= 0) return 0;
	r = send(s, (APTR)buf, n, 0);
	if (r < 0) {
		long e = Errno();
		if (e == EWOULDBLOCK) return 0;
		g_err = "Connection lost.";
		return -1;
	}
	return (int)r;
}

int wnet_recv(int s, void *buf, int n)
{
	long r;
	if (!SocketBase || s < 0) return -1;
	r = recv(s, buf, n, 0);
	if (r == 0) { g_err = "The other side closed the connection."; return -1; }
	if (r < 0) {
		long e = Errno();
		if (e == EWOULDBLOCK) return 0;
		g_err = "Connection lost.";
		return -1;
	}
	return (int)r;
}

void wnet_close(int s)
{
	if (!SocketBase || s < 0) return;
	untrack(s);
	CloseSocket(s);
}
