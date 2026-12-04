/* w2_net.h - the smallest TCP layer the network game needs: non-blocking stream sockets.
 *
 * Amiga / AROS / MorphOS: bsdsocket.library (net_amiga.c; Roadshow, AmiTCP, Miami, AROSTCP, MorphOS
 * NetStack, WinUAE bsdsocket emulation). Host test build: Winsock or POSIX sockets (net_host.c).
 * Every socket is non-blocking and has TCP_NODELAY; nothing here ever waits.
 * Handles are small integers >= 0; -1 = error / nothing. */
#ifndef W2_NET_H
#define W2_NET_H

int  wnet_init(void);                          /* 0 = a TCP/IP stack is there (opens bsdsocket.library) */
void wnet_shutdown(void);                      /* closes every socket and the library */
int  wnet_listen(int port);                    /* listening socket on all interfaces, or -1 */
int  wnet_accept(int lsock);                   /* a new connection, or -1 when none is waiting */
int  wnet_connect(const char *host, int port); /* starts a connection (name or dotted address), or -1 */
int  wnet_connected(int sock);                 /* 1 connected, 0 still trying, -1 failed */
int  wnet_send(int sock, const void *buf, int n);   /* bytes taken (0 = buffer full), -1 = connection lost */
int  wnet_recv(int sock, void *buf, int n);    /* bytes read (0 = nothing now), -1 = closed or lost */
void wnet_close(int sock);
const char *wnet_error(void);                  /* text of the last failure, for the log and the screen */

#endif
