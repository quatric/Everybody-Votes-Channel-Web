// The console's sockets in a browser, which has no sockets of its own to give. net_ip.c and
// net_ssl.c call the computer's socket functions; on the web they call these instead (the
// names are swapped below), which keep every connection inside the program:
//  - a pair of sockets (the console's DNS server is one end) is two queues of bytes;
//  - a connection to one of the made-up addresses (net_routes.c) collects the HTTP request the
//    program sends, hands it to the page, which fetches it through the site's own proxy, and
//    gives the answer back as the bytes the server would have sent (net_web.c).
#pragma once
#ifdef __EMSCRIPTEN__
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/types.h>

int web_socket(int domain, int type, int protocol);
int web_socketpair(int domain, int type, int protocol, int fds[2]);
// One whole GET for the program itself (WiiConnect24's downloads): begun, polled until it is
// done (1; -1 if it failed, 0 while it waits), and let go of. The answer is valid until then.
int web_fetch_begin(const char *host, const char *path);
int web_fetch_poll(int slot, int *status, const uint8_t **body, size_t *length);
void web_fetch_end(int slot);
int web_connect(int fd, const struct sockaddr *address, socklen_t length);
ssize_t web_recv(int fd, void *buffer, size_t length, int flags);
ssize_t web_send(int fd, const void *buffer, size_t length, int flags);
int web_poll(struct pollfd *fds, nfds_t count, int timeout);
int web_close(int fd);
int web_shutdown(int fd, int how);
int web_getsockopt(int fd, int level, int name, void *value, socklen_t *length);
int web_fcntl(int fd, int command, ...);

#ifndef NET_WEB_NO_RENAME
#define socket     web_socket
#define socketpair web_socketpair
#define connect    web_connect
#define recv       web_recv
#define send       web_send
#define poll       web_poll
#define close      web_close
#define shutdown   web_shutdown
#define getsockopt web_getsockopt
#define fcntl      web_fcntl
#endif
#endif
