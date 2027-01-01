// SPICE clipboard agent for the generic VirtIO console named-port interface.
#import <Foundation/Foundation.h>
#import <AppKit/NSPasteboard.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VD_PROTOCOL 1u
#define PORT_CLIENT 1u
#define PORT_SERVER 2u
#define MSG_CLIPBOARD 4u
#define MSG_CAPS 6u
#define MSG_GRAB 7u
#define MSG_REQUEST 8u
#define MSG_RELEASE 9u
#define CLIP_UTF8 1u
#define CAP_CLIPBOARD (1u << 3)
#define CAP_CLIPBOARD_BY_DEMAND (1u << 5)
#define MAX_FRAME (4u * 1024u * 1024u)
#define DEFAULT_PORT "/dev/virtio-ports/com.redhat.spice.0"

typedef struct __attribute__((packed)) { uint32_t port, size; } Chunk;
typedef struct __attribute__((packed)) { uint32_t protocol, type; uint64_t opaque; uint32_t size; } Agent;

static int fd = -1;
static int pasteboardCount = -1;
static int suppressNextChange = 0;
static int localHasClipboard = 0;

static int write_all(const void *buf, size_t n) {
    const char *p = buf;
    while (n) {
        ssize_t r = write(fd, p, n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        p += r; n -= (size_t)r;
    }
    return 0;
}
static int send_msg(uint32_t port, uint32_t type, const void *data, uint32_t size) {
    Chunk c = { port, (uint32_t)(sizeof(Agent) + size) };
    Agent a = { VD_PROTOCOL, type, 0, size };
    return write_all(&c, sizeof(c)) || write_all(&a, sizeof(a)) || (size && write_all(data, size));
}
static void announce_caps(int request) {
    uint32_t payload[2] = { (uint32_t)request, CAP_CLIPBOARD | CAP_CLIPBOARD_BY_DEMAND };
    send_msg(PORT_CLIENT, MSG_CAPS, payload, sizeof(payload));
}
static NSString *local_text(void) {
    return [[NSPasteboard generalPasteboard] stringForType:NSPasteboardTypeString];
}
static void send_grab(void) {
    uint32_t type = CLIP_UTF8;
    if (send_msg(PORT_CLIENT, MSG_GRAB, &type, sizeof(type)) == 0) localHasClipboard = 1;
}
static void send_clipboard(uint32_t port) {
    NSString *s = local_text();
    if (!s) return;
    NSData *d = [s dataUsingEncoding:NSUTF8StringEncoding];
    if (!d || [d length] > MAX_FRAME - sizeof(uint32_t)) return;
    uint32_t n = (uint32_t)[d length];
    uint8_t *p = malloc(sizeof(uint32_t) + n);
    if (!p) return;
    uint32_t format = CLIP_UTF8;
    memcpy(p, &format, sizeof(format));
    memcpy(p + sizeof(uint32_t), [d bytes], n);
    send_msg(port, MSG_CLIPBOARD, p, sizeof(uint32_t) + n);
    free(p);
}
static void handle_agent(uint32_t port, const uint8_t *buf, size_t len) {
    if (len < sizeof(Agent)) return;
    const Agent *a = (const Agent *)buf;
    if (a->protocol != VD_PROTOCOL || a->size != len - sizeof(Agent)) return;
    const uint8_t *p = buf + sizeof(Agent);
    size_t n = a->size;
    switch (a->type) {
    case MSG_CAPS:
        if (n >= 4 && *(const uint32_t *)p) announce_caps(0);
        break;
    case MSG_GRAB: {
        uint32_t t = CLIP_UTF8;
        send_msg(port, MSG_REQUEST, &t, sizeof(t));
        break;
    }
    case MSG_REQUEST:
        if (n >= 4 && *(const uint32_t *)p == CLIP_UTF8) send_clipboard(port);
        break;
    case MSG_CLIPBOARD:
        if (n >= 4 && *(const uint32_t *)p == CLIP_UTF8) {
            NSString *s = [[NSString alloc] initWithBytes:p + 4 length:n - 4 encoding:NSUTF8StringEncoding];
            if (s) {
                NSPasteboard *pb = [NSPasteboard generalPasteboard];
                [pb clearContents];
                [pb setString:s forType:NSPasteboardTypeString];
                pasteboardCount = (int)[pb changeCount];
                suppressNextChange = 1;
                localHasClipboard = 0;
                NSLog(@"SPICE: received %lu bytes of text", (unsigned long)(n - 4));
            }
        }
        break;
    case MSG_RELEASE:
        localHasClipboard = 0;
        break;
    default:
        break;
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *path = argc > 1 ? argv[1] : DEFAULT_PORT;
        fd = open(path, O_RDWR | O_NONBLOCK);
        if (fd < 0) {
            fprintf(stderr, "spice-vdagent: cannot open named VirtIO port %s: %s\n", path, strerror(errno));
            fprintf(stderr, "spice-vdagent: check /dev/virtio-ports and the IOVirtIOSerial log\n");
            return 1;
        }
        NSLog(@"SPICE clipboard agent connected to %s", path);
        NSPasteboard *pb = [NSPasteboard generalPasteboard];
        pasteboardCount = (int)[pb changeCount];
        announce_caps(1);
        uint8_t input[MAX_FRAME + sizeof(Chunk) + sizeof(Agent)];
        size_t used = 0;
        for (;;) {
            struct pollfd pfd = { fd, POLLIN, 0 };
            int pr = poll(&pfd, 1, 150);
            if (pr < 0 && errno != EINTR) { perror("poll"); break; }
            if (pr > 0 && (pfd.revents & (POLLIN | POLLHUP))) {
                if (used == sizeof(input)) { NSLog(@"SPICE: input buffer full; resetting"); used = 0; }
                ssize_t r = read(fd, input + used, sizeof(input) - used);
                if (r > 0) used += (size_t)r;
                else if (r == 0) { usleep(100000); continue; }
                else if (errno != EAGAIN && errno != EINTR) { perror("read"); break; }
            }
            while (used >= sizeof(Chunk)) {
                Chunk c; memcpy(&c, input, sizeof(c));
                if (c.size < sizeof(Agent) || c.size > MAX_FRAME) {
                    NSLog(@"SPICE: invalid chunk size %u", c.size); used = 0; break;
                }
                size_t total = sizeof(Chunk) + c.size;
                if (used < total) break;
                handle_agent(c.port, input + sizeof(Chunk), c.size);
                memmove(input, input + total, used - total);
                used -= total;
            }
            int now = (int)[pb changeCount];
            if (now != pasteboardCount) {
                pasteboardCount = now;
                if (suppressNextChange) suppressNextChange = 0;
                else {
                    NSString *s = local_text();
                    if (s && [s length]) { send_grab(); NSLog(@"SPICE: local clipboard claimed"); }
                    else if (localHasClipboard) { send_msg(PORT_CLIENT, MSG_RELEASE, NULL, 0); localHasClipboard = 0; }
                }
            }
        }
        close(fd);
    }
    return 0;
}
