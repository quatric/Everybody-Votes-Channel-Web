// Sockets for a browser (net_web.h). A socket here is a number from FIRST_FD up with two queues
// of bytes: what it can receive, and, on a connection to a server, the request being built.
//
// A request is sent to the page once its HTTP head and body are all there. The page fetches it
// (args-mii.js, Module.wiiHttp), which is given where the request lies and where the answer goes
// (each request has a place of its own, in memory both share), writes the answer there and sets
// the request's state to DONE with Atomics. Nothing is called back into the program: a call from
// the page is queued for the console's thread, which is busy running the game. The console's
// thread, the only one that touches a socket, picks the answer up the next time the program
// receives or polls (net_update does so about every millisecond), so its clock never waits.
#ifdef __EMSCRIPTEN__
#define NET_WEB_NO_RENAME
#include "net_web.h"

#include <emscripten.h>
#include <emscripten/em_asm.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

enum { FIRST_FD = 4096, MAX_SOCKETS = 64, MAX_REQUESTS = 8, MAX_REQUEST_BYTES = 1 << 16, MAX_ANSWER_BYTES = 1 << 21 };
enum { FREE = 0, PENDING = 1, DONE = 2, ABANDONED = 3 }; // A request's state; the page moves it from PENDING.

typedef struct {
    uint8_t *data;
    size_t length, used, capacity; // `used` bytes at the start have been taken.
} Bytes;

typedef struct {
    int used, stream, nonblocking, connected, bridged;
    int peer, peer_gone; // The other end of a pair, as a table index; -1 if there is none.
    int request;         // The request the page is answering, or -1.
    Bytes in, out;
} Virtual;

// The page reads and writes the first two fields (as 32-bit words), so they stay first.
typedef struct {
    _Atomic int state;
    _Atomic int length; // Of the answer, once the page has put it in `answer`.
    uint8_t sent[MAX_REQUEST_BYTES];
    uint8_t answer[MAX_ANSWER_BYTES];
} Request;

static Virtual sockets[MAX_SOCKETS];
static Request requests[MAX_REQUESTS];

// With WII_RECOMP_IOS_TRACE=all, the first lines of what the sockets do.
#include "ios.h"
static void say(const char *what, int fd, long value)
{
    static int told;
    if (ios_trace_all() && told < 120) told++, fprintf(stderr, "net: %s socket %d: %ld\n", what, fd, value);
}

static void show(const char *what, const uint8_t *data, size_t count)
{
    static int told;
    if (!ios_trace_all() || told >= 40) return;
    told++;
    fprintf(stderr, "net: %s %zu bytes: ", what, count);
    for (size_t i = 0; i < count && i < 400; i++)
        fputc(data[i] == '\r' ? '~' : data[i] == '\n' ? '|' : data[i] >= 32 && data[i] < 127 ? data[i] : '.', stderr);
    fputc('\n', stderr);
}

static Virtual *find(int fd)
{
    int index = fd - FIRST_FD;
    return index >= 0 && index < MAX_SOCKETS && sockets[index].used ? &sockets[index] : 0;
}

static int fail(int code)
{
    errno = code;
    return -1;
}

static int append(Bytes *bytes, const void *data, size_t count)
{
    if (bytes->used == bytes->length) bytes->used = bytes->length = 0;
    if (bytes->length + count > bytes->capacity) {
        size_t capacity = bytes->capacity ? bytes->capacity : 256;
        while (capacity < bytes->length + count)
            capacity *= 2;
        uint8_t *grown = realloc(bytes->data, capacity);
        if (!grown) return 0;
        bytes->data = grown;
        bytes->capacity = capacity;
    }
    memcpy(bytes->data + bytes->length, data, count);
    bytes->length += count;
    return 1;
}

static Virtual *make(int stream)
{
    for (int i = 0; i < MAX_SOCKETS; i++) {
        if (sockets[i].used) continue;
        memset(&sockets[i], 0, sizeof sockets[i]);
        sockets[i].used = 1;
        sockets[i].stream = stream;
        sockets[i].peer = sockets[i].request = -1;
        return &sockets[i];
    }
    return 0;
}

int web_socket(int domain, int type, int protocol)
{
    (void)domain, (void)protocol;
    Virtual *v = make(type == SOCK_STREAM);
    return v ? FIRST_FD + (int)(v - sockets) : fail(EMFILE);
}

int web_socketpair(int domain, int type, int protocol, int fds[2])
{
    (void)domain, (void)protocol;
    Virtual *a = make(type == SOCK_STREAM), *b = a ? make(type == SOCK_STREAM) : 0;
    if (!b) {
        if (a) a->used = 0;
        return fail(EMFILE);
    }
    a->peer = (int)(b - sockets), b->peer = (int)(a - sockets);
    a->connected = b->connected = 1;
    fds[0] = FIRST_FD + (int)(a - sockets), fds[1] = FIRST_FD + (int)(b - sockets);
    return 0;
}

// The page connects every name this console answers to its one server, so where the address
// points makes no difference: the request names the server it wants.
int web_connect(int fd, const struct sockaddr *address, socklen_t length)
{
    (void)address, (void)length;
    Virtual *v = find(fd);
    if (!v) return fail(EBADF);
    if (v->connected) return fail(EISCONN);
    v->connected = 1;
    v->bridged = v->stream;
    return 0;
}

// Whether the bytes sent so far hold one whole request: the head, and as much body as it promises.
static int request_ready(const Bytes *bytes)
{
    const uint8_t *data = bytes->data + bytes->used;
    size_t count = bytes->length - bytes->used, end = 0, body = 0;
    for (size_t i = 0; i + 4 <= count && !end; i++)
        if (!memcmp(data + i, "\r\n\r\n", 4)) end = i + 4;
    if (!end) return 0;
    for (size_t at = 0; at < end;) {
        size_t line = at;
        while (line < end && data[line] != '\n')
            line++;
        if (line - at > 15 && !strncasecmp((const char *)data + at, "content-length:", 15))
            body = strtoul((const char *)data + at + 15, 0, 10);
        at = line + 1;
    }
    return count >= end + body;
}

static void start_request(Virtual *v)
{
    int slot = -1;
    for (int i = 0; i < MAX_REQUESTS && slot < 0; i++) {
        int expected = FREE;
        if (atomic_compare_exchange_strong(&requests[i].state, &expected, PENDING)) slot = i;
    }
    if (slot < 0) return;                       // All busy: tried again the next time the program asks.
    size_t count = v->out.length - v->out.used; // No more than MAX_REQUEST_BYTES: web_send won't take more.
    memcpy(requests[slot].sent, v->out.data + v->out.used, count);
    atomic_store(&requests[slot].length, 0);
    v->request = slot;
    say("request started", (int)(v - sockets), (long)count);
    // The state was set to PENDING when the slot was taken, before the page can answer.
    MAIN_THREAD_ASYNC_EM_ASM(
        {
            if (Module.wiiHttp) Module.wiiHttp($0, $1, $2, $3, $4);
        },
        &requests[slot], requests[slot].sent, (int)count, requests[slot].answer, MAX_ANSWER_BYTES);
}

int web_fetch_begin(const char *host, const char *path)
{
    int slot = -1;
    for (int i = 0; i < MAX_REQUESTS && slot < 0; i++) {
        int expected = FREE;
        if (atomic_compare_exchange_strong(&requests[i].state, &expected, PENDING)) slot = i;
    }
    if (slot < 0) return -1;
    int count = snprintf((char *)requests[slot].sent, MAX_REQUEST_BYTES,
                         "GET %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n", path, host);
    atomic_store(&requests[slot].length, 0);
    say("fetch started", slot, count);
    MAIN_THREAD_ASYNC_EM_ASM(
        {
            if (Module.wiiHttp) Module.wiiHttp($0, $1, $2, $3, $4);
        },
        &requests[slot], requests[slot].sent, count, requests[slot].answer, MAX_ANSWER_BYTES);
    return slot;
}
int web_fetch_poll(int slot, int *status, const uint8_t **body, size_t *length)
{
    Request *r = &requests[slot];
    if (atomic_load(&r->state) != DONE) return 0;
    size_t total = (size_t)atomic_load(&r->length), start = 0;
    for (size_t i = 0; i + 4 <= total && !start; i++)
        if (!memcmp(r->answer + i, "\r\n\r\n", 4)) start = i + 4;
    if (!start || total < 12) return -1;
    *status = atoi((const char *)r->answer + 9);
    *body = r->answer + start;
    *length = total - start;
    return 1;
}
void web_fetch_end(int slot)
{
    atomic_store(&requests[slot].state, FREE);
}
// Starts a request that is complete, and takes in the answer to the one sent.
static void bridge_pump(Virtual *v)
{
    if (v->request >= 0) {
        Request *r = &requests[v->request];
        if (atomic_load(&r->state) != DONE) return;
        say("answer taken", (int)(v - sockets), (long)atomic_load(&r->length));
        append(&v->in, r->answer, (size_t)atomic_load(&r->length));
        atomic_store(&r->state, FREE);
        v->request = -1;
        v->out.used = v->out.length = 0; // The next request starts afresh.
    } else if (request_ready(&v->out)) {
        start_request(v);
    }
}

ssize_t web_send(int fd, const void *buffer, size_t length, int flags)
{
    (void)flags;
    Virtual *v = find(fd);
    if (!v) return fail(EBADF);
    if (v->peer >= 0) {
        Virtual *other = &sockets[v->peer];
        if (v->peer_gone) return fail(EPIPE);
        int ok = 1;
        if (!v->stream) { // A datagram keeps its edges: two bytes of length first.
            uint8_t prefix[2] = {(uint8_t)(length >> 8), (uint8_t)length};
            ok = append(&other->in, prefix, 2);
        }
        return ok && append(&other->in, buffer, length) ? (ssize_t)length : fail(ENOMEM);
    }
    if (!v->connected) return fail(ENOTCONN);
    if (!v->bridged) return fail(EPIPE);
    if (v->request >= 0) return fail(EAGAIN); // The last request isn't answered yet.
    if (v->out.length - v->out.used + length > MAX_REQUEST_BYTES) return fail(EMSGSIZE);
    if (!append(&v->out, buffer, length)) return fail(ENOMEM);
    show("sent", buffer, length);
    bridge_pump(v);
    return (ssize_t)length;
}

ssize_t web_recv(int fd, void *buffer, size_t length, int flags)
{
    Virtual *v = find(fd);
    if (!v) return fail(EBADF);
    if (v->bridged) bridge_pump(v);
    size_t have = v->in.length - v->in.used;
    static int waited;
    if (have || waited++ < 3) say(have ? "recv has" : "recv waits", (int)(v - sockets), (long)have);
    if (!have) return v->peer_gone ? 0 : fail(v->connected ? EAGAIN : ENOTCONN);
    const uint8_t *data = v->in.data + v->in.used;
    size_t take, step;
    if (!v->stream) {
        size_t size = (size_t)data[0] << 8 | data[1];
        take = size < length ? size : length;
        memcpy(buffer, data + 2, take);
        step = 2 + size;
    } else {
        take = step = have < length ? have : length;
        memcpy(buffer, data, take);
    }
    show(flags & MSG_PEEK ? "peeked" : "received", buffer, take);
    if (!(flags & MSG_PEEK)) v->in.used += step;
    return (ssize_t)take;
}

int web_poll(struct pollfd *fds, nfds_t count, int timeout)
{
    (void)timeout; // Never waits: net_update asks again.
    int ready = 0;
    for (nfds_t i = 0; i < count; i++) {
        Virtual *v = find(fds[i].fd);
        short found = 0;
        if (!v) {
            found = POLLNVAL;
        } else {
            if (v->bridged) bridge_pump(v);
            if ((fds[i].events & POLLIN) && (v->in.length > v->in.used || v->peer_gone)) found |= POLLIN;
            if ((fds[i].events & POLLOUT) && v->connected) found |= POLLOUT;
        }
        fds[i].revents = found;
        ready += found != 0;
    }
    return ready;
}

int web_close(int fd)
{
    Virtual *v = find(fd);
    if (!v) return fail(EBADF);
    say("closed", fd, 0);
    if (v->peer >= 0) sockets[v->peer].peer_gone = 1;
    if (v->request >= 0) {
        Request *r = &requests[v->request];
        int expected = PENDING;
        // Answered already: nobody wants it. Otherwise the page frees the slot when it finishes.
        if (!atomic_compare_exchange_strong(&r->state, &expected, ABANDONED)) atomic_store(&r->state, FREE);
    }
    free(v->in.data);
    free(v->out.data);
    memset(v, 0, sizeof *v);
    return 0;
}

int web_shutdown(int fd, int how)
{
    (void)how;
    Virtual *v = find(fd);
    if (!v) return fail(EBADF);
    if (v->peer >= 0) sockets[v->peer].peer_gone = 1;
    return 0;
}

int web_getsockopt(int fd, int level, int name, void *value, socklen_t *length)
{
    (void)level;
    Virtual *v = find(fd);
    if (!v) return fail(EBADF);
    int result = name == SO_TYPE ? (v->stream ? SOCK_STREAM : SOCK_DGRAM) : 0; // No errors are ever pending.
    if (value && length && *length >= sizeof result) memcpy(value, &result, sizeof result), *length = sizeof result;
    return 0;
}

int web_fcntl(int fd, int command, ...)
{
    Virtual *v = find(fd);
    if (!v) return fail(EBADF);
    if (command == F_GETFL) return v->nonblocking ? O_NONBLOCK : 0;
    if (command == F_SETFL) {
        va_list arguments;
        va_start(arguments, command);
        v->nonblocking = (va_arg(arguments, int) & O_NONBLOCK) != 0;
        va_end(arguments);
    }
    return 0;
}

#endif
